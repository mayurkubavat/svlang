//! Lowering of IEEE 1800 built-in gate primitives (`and`, `nand`, `or`, `nor`, `xor`,
//! `xnor`, `buf`, `not`, `bufif0/1`, `notif0/1`, `pullup`, `pulldown`) and user-defined
//! primitives (combinational and sequential UDPs).

use sv_semantic::{CVal, ExprArena, ExprBinder, InstanceId};
use sv_syntax::{Child, NodeId, SyntaxKind};

use crate::builder::{BuildKind, NetBuilder};
use crate::drivers::{DriverKind, NetEquiv, TriEnable};
use crate::expr_lower::{extract_lsb_bit0, ObjSlot, ObjVal};
use crate::ir::{AsyncReset, ClockSpec, Edge, NetOp, State, StateId, ValueId};

use super::tristate::TriObjVal;
use super::{own_first_tok, DesignLowerer};

impl<'a> DesignLowerer<'a> {
    pub(super) fn lower_gate_inst(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        let t = &self.trees[item.tree];
        let gate_kw = own_first_tok(t, item.node).unwrap_or("");
        if !matches!(
            gate_kw,
            "and"
                | "nand"
                | "or"
                | "nor"
                | "xor"
                | "xnor"
                | "buf"
                | "not"
                | "bufif0"
                | "bufif1"
                | "notif0"
                | "notif1"
                | "nmos"
                | "pmos"
                | "rnmos"
                | "rpmos"
                | "cmos"
                | "rcmos"
                | "tran"
                | "rtran"
                | "tranif0"
                | "tranif1"
                | "rtranif0"
                | "rtranif1"
                | "pullup"
                | "pulldown"
        ) {
            self.builder.unsup(item.loc, format!("switch gate primitive '{gate_kw}' is not supported"));
            return;
        }
        // Note: gate inertial delays `#(...)` are ignored in cycle-accurate RTL synthesis / formal lowering.
        let instances: Vec<NodeId> = t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::Instance).collect();
        for inst_node in instances {
            let Some(al) = t.child(inst_node, SyntaxKind::ArgList) else { continue };
            let args: Vec<NodeId> = t
                .children(al)
                .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                .filter_map(|c| {
                    if t.kind(c) == SyntaxKind::Arg {
                        t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                    } else {
                        Some(c)
                    }
                })
                .collect();

            // Compute instance-array length (`1` when scalar instance).
            let mut arr_len = 1u32;
            if let Some(dim_node) = t.child(inst_node, SyntaxKind::Dim) {
                let mut d_arena = ExprArena::new();
                let mut d_binder = ExprBinder::new(
                    self.trees,
                    self.design,
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &mut d_arena,
                );
                let dkids: Vec<NodeId> = t.children(dim_node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                if dkids.len() == 2 {
                    let (Some(le), Some(re)) =
                        (d_binder.bind_self(item.tree, dkids[0]), d_binder.bind_self(item.tree, dkids[1]))
                    else {
                        self.flush_expr_diags(d_binder.diags);
                        return;
                    };
                    let (Some(lc), Some(rc)) = (d_arena.get(le).cval.clone(), d_arena.get(re).cval.clone()) else {
                        self.builder.err(item.loc, "gate instance array bounds must be constant");
                        return;
                    };
                    if !lc.known() || !rc.known() {
                        self.builder.err(item.loc, "gate instance array bounds cannot contain x/z");
                        return;
                    }
                    arr_len = (lc.i().abs_diff(rc.i()) + 1) as u32;
                } else {
                    self.builder.unsup(item.loc, "unsized gate instance array is not supported");
                    return;
                }
            }

            let mut arena = ExprArena::new();
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            let loc = binder.loc_of(item.tree, al);

            if matches!(gate_kw, "pullup" | "pulldown") {
                let Some(&net_node) = args.first() else { continue };
                let Some(net_e) = binder.bind_self(item.tree, net_node) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                if let Some((ObjSlot::Packed(sidx), _, _)) = self.resolve_const_lhs_slice(&arena, net_e, loc) {
                    self.slots[sidx].pull = Some(gate_kw == "pullup");
                }
                continue;
            }

            if matches!(gate_kw, "tran" | "rtran") {
                if args.len() != 2 {
                    self.builder.err(loc, format!("switch primitive '{gate_kw}' requires 2 terminals"));
                    continue;
                }
                let (Some(a_e), Some(b_e)) =
                    (binder.bind_self(item.tree, args[0]), binder.bind_self(item.tree, args[1]))
                else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                if let (Some((ObjSlot::Packed(sa), loa, wa)), Some((ObjSlot::Packed(sb), lob, wb))) =
                    (self.resolve_const_lhs_slice(&arena, a_e, loc), self.resolve_const_lhs_slice(&arena, b_e, loc))
                {
                    let w = wa.min(wb).max(1);
                    self.net_equivs.push(NetEquiv { sidx_a: sa, lo_a: loa, sidx_b: sb, lo_b: lob, width: w, loc });
                }
                continue;
            }

            if matches!(gate_kw, "tranif0" | "tranif1" | "rtranif0" | "rtranif1") {
                if args.len() != 3 {
                    self.builder.err(loc, format!("switch primitive '{gate_kw}' requires 3 terminals"));
                    continue;
                }
                let (Some(a_e), Some(b_e), Some(en_e)) = (
                    binder.bind_self(item.tree, args[0]),
                    binder.bind_self(item.tree, args[1]),
                    binder.bind_self(item.tree, args[2]),
                ) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                let (Some(a_v), Some(b_v), Some(en_v)) = (
                    self.eval_comb_expr(&arena, a_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, b_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, en_e).and_then(|o| o.as_packed()),
                ) else {
                    continue;
                };
                let en1 = self.builder.alloc_bool(en_v, loc);
                let cond = if matches!(gate_kw, "tranif0" | "rtranif0") {
                    self.builder.alloc_op(NetOp::Not, vec![en1], 1, false, true, loc)
                } else {
                    en1
                };
                self.drive_bound_lhs_tristate(
                    &arena,
                    a_e,
                    TriObjVal::Packed { en: TriEnable::Bit(cond), data: b_v },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                self.drive_bound_lhs_tristate(
                    &arena,
                    b_e,
                    TriObjVal::Packed { en: TriEnable::Bit(cond), data: a_v },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                continue;
            }

            if matches!(gate_kw, "cmos" | "rcmos") {
                if args.len() != 4 {
                    self.builder.err(loc, format!("switch primitive '{gate_kw}' requires 4 terminals"));
                    continue;
                }
                let (Some(out_e), Some(in_e), Some(nc_e), Some(pc_e)) = (
                    binder.bind_self(item.tree, args[0]),
                    binder.bind_self(item.tree, args[1]),
                    binder.bind_self(item.tree, args[2]),
                    binder.bind_self(item.tree, args[3]),
                ) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                let (Some(in_v), Some(nc_v), Some(pc_v)) = (
                    self.eval_comb_expr(&arena, in_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, nc_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, pc_e).and_then(|o| o.as_packed()),
                ) else {
                    continue;
                };
                let n1 = self.builder.alloc_bool(nc_v, loc);
                let p1 = self.builder.alloc_bool(pc_v, loc);
                let p_act = self.builder.alloc_op(NetOp::Not, vec![p1], 1, false, true, loc);
                let cond = self.builder.alloc_op(NetOp::Or, vec![n1, p_act], 1, false, true, loc);
                self.drive_bound_lhs_tristate(
                    &arena,
                    out_e,
                    TriObjVal::Packed { en: TriEnable::Bit(cond), data: in_v },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                continue;
            }

            if matches!(gate_kw, "bufif0" | "bufif1" | "notif0" | "notif1" | "nmos" | "pmos" | "rnmos" | "rpmos") {
                if args.len() != 3 {
                    self.builder.err(loc, format!("gate primitive '{gate_kw}' requires 3 terminals"));
                    continue;
                }
                let (Some(out_e), Some(in_e), Some(en_e)) = (
                    binder.bind_self(item.tree, args[0]),
                    binder.bind_self(item.tree, args[1]),
                    binder.bind_self(item.tree, args[2]),
                ) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                let (Some(in_v), Some(en_v)) = (
                    self.eval_comb_expr(&arena, in_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, en_e).and_then(|o| o.as_packed()),
                ) else {
                    continue;
                };
                let slice_bit = |b: &mut NetBuilder, v: ValueId, k: u32| -> ValueId {
                    let (w, _, f4) = b.node_shape(v);
                    if w == 1 {
                        v
                    } else {
                        let bit = k.min(w - 1);
                        b.alloc_op(NetOp::Slice { hi: bit, lo: bit }, vec![v], 1, false, f4, loc)
                    }
                };
                let mut data_msb_first = Vec::with_capacity(arr_len as usize);
                let mut cond_msb_first = Vec::with_capacity(arr_len as usize);
                let en_is_scalar = self.builder.node_shape(en_v).0 == 1;
                for k in (0..arr_len).rev() {
                    let ib = slice_bit(&mut self.builder, in_v, k);
                    let eb = slice_bit(&mut self.builder, en_v, k);
                    let data_b = if matches!(gate_kw, "notif0" | "notif1") {
                        self.builder.alloc_op(NetOp::Not, vec![ib], 1, false, true, loc)
                    } else {
                        ib
                    };
                    let cond_b = if matches!(gate_kw, "bufif0" | "notif0" | "pmos" | "rpmos") {
                        self.builder.alloc_op(NetOp::Not, vec![eb], 1, false, true, loc)
                    } else {
                        eb
                    };
                    data_msb_first.push(data_b);
                    cond_msb_first.push(cond_b);
                }
                let out_data = if arr_len == 1 {
                    data_msb_first[0]
                } else {
                    self.builder.alloc_op(NetOp::Concat, data_msb_first, arr_len, false, true, loc)
                };
                let out_en = if arr_len == 1 || en_is_scalar {
                    TriEnable::Bit(cond_msb_first[0])
                } else {
                    let en_mask = self.builder.alloc_op(NetOp::Concat, cond_msb_first, arr_len, false, true, loc);
                    TriEnable::Mask(en_mask)
                };
                self.drive_bound_lhs_tristate(
                    &arena,
                    out_e,
                    TriObjVal::Packed { en: out_en, data: out_data },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                continue;
            }

            if args.len() < 2 {
                self.builder.err(item.loc, format!("gate primitive '{gate_kw}' requires at least 2 terminals"));
                continue;
            }
            if matches!(gate_kw, "buf" | "not") {
                let in_node = *args.last().expect("len >= 2");
                let Some(in_e) = (if arr_len == 1 {
                    binder.bind_condition(item.tree, in_node)
                } else {
                    binder.bind_self(item.tree, in_node)
                }) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                let mut out_es = Vec::new();
                for &on in &args[..args.len() - 1] {
                    if let Some(oe) = binder.bind_self(item.tree, on) {
                        out_es.push(oe);
                    }
                }
                self.flush_expr_diags(binder.diags);
                if out_es.len() != args.len() - 1 {
                    continue;
                }
                let Some(in_v) = self.eval_comb_expr(&arena, in_e).and_then(|o| o.as_packed()) else { continue };
                let in_sized = self.builder.resize_val(in_v, arr_len, false, false, loc);
                let res_v = if gate_kw == "not" {
                    self.builder.alloc_op(NetOp::Not, vec![in_sized], arr_len, false, true, loc)
                } else {
                    in_sized
                };
                for oe in out_es {
                    self.drive_bound_lhs_continuous(
                        &arena,
                        oe,
                        ObjVal::Packed(res_v),
                        DriverKind::ContinuousAssign,
                        loc,
                    );
                }
            } else {
                let Some(out_e) = binder.bind_self(item.tree, args[0]) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                let mut in_es = Vec::new();
                for &inp in &args[1..] {
                    let ie_opt = if arr_len == 1 {
                        binder.bind_condition(item.tree, inp)
                    } else {
                        binder.bind_self(item.tree, inp)
                    };
                    if let Some(ie) = ie_opt {
                        in_es.push(ie);
                    }
                }
                self.flush_expr_diags(binder.diags);
                if in_es.len() != args.len() - 1 {
                    continue;
                }
                let mut acc: Option<ValueId> = None;
                for ie in in_es {
                    let Some(raw_iv) = self.eval_comb_expr(&arena, ie).and_then(|o| o.as_packed()) else { continue };
                    let iv = if arr_len > 1 && self.builder.node_shape(raw_iv).0 == 1 {
                        self.builder.alloc_op(NetOp::Concat, vec![raw_iv; arr_len as usize], arr_len, false, true, loc)
                    } else {
                        self.builder.resize_val(raw_iv, arr_len, false, false, loc)
                    };
                    acc = Some(match acc {
                        None => iv,
                        Some(prev) => {
                            let op = match gate_kw {
                                "and" | "nand" => NetOp::And,
                                "or" | "nor" => NetOp::Or,
                                _ => NetOp::Xor,
                            };
                            self.builder.alloc_op(op, vec![prev, iv], arr_len, false, true, loc)
                        }
                    });
                }
                if let Some(mut v) = acc {
                    if matches!(gate_kw, "nand" | "nor" | "xnor") {
                        v = self.builder.alloc_op(NetOp::Not, vec![v], arr_len, false, true, loc);
                    }
                    self.drive_bound_lhs_continuous(
                        &arena,
                        out_e,
                        ObjVal::Packed(v),
                        DriverKind::ContinuousAssign,
                        loc,
                    );
                }
            }
        }
    }

    pub(super) fn lower_udp_inst(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        use sv_semantic::elab_ir::{UdpInputSym, UdpOutSym};
        let t = &self.trees[item.tree];
        let Some(dt) = t.child(item.node, SyntaxKind::DataType) else { return };
        let udp_name: String =
            t.token_range(dt).into_iter().map(|i| &*t.tokens[i as usize].text).take_while(|&tk| tk != "#").collect();
        let Some(udp) = self.design.udps.get(&udp_name).cloned() else { return };
        let instances: Vec<NodeId> = t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::Instance).collect();

        for (u_idx, inst_node) in instances.into_iter().enumerate() {
            let Some(al) = t.child(inst_node, SyntaxKind::ArgList) else { continue };
            // Extract positional or named arguments (preserving empty slots `(, clk, d)`!).
            let mut port_exprs: Vec<Option<NodeId>> = vec![None; udp.ports.len()];
            let mut pos = 0usize;
            let mut need_arg = true;
            for ch in &t.node(al).children {
                match *ch {
                    Child::Token(ti) => match &*t.tokens[ti as usize].text {
                        "(" => need_arg = true,
                        "," => {
                            if need_arg {
                                pos += 1;
                            }
                            need_arg = true;
                        }
                        _ => {}
                    },
                    Child::Node(an) if t.kind(an) == SyntaxKind::Arg => {
                        need_arg = false;
                        let own: Vec<&str> = t
                            .node(an)
                            .children
                            .iter()
                            .filter_map(|c| match *c {
                                Child::Token(i) => Some(&*t.tokens[i as usize].text),
                                _ => None,
                            })
                            .collect();
                        let expr_n = t.children(an).find(|&c| t.kind(c) != SyntaxKind::Attribute);
                        if own.first() == Some(&".") {
                            if let Some(pname) = own.get(1).map(|s| s.strip_prefix('\\').unwrap_or(s)) {
                                if let Some(pidx) = udp.ports.iter().position(|p| p == pname) {
                                    port_exprs[pidx] = expr_n;
                                }
                            }
                        } else {
                            if pos < port_exprs.len() {
                                port_exprs[pos] = expr_n;
                            }
                            pos += 1;
                        }
                    }
                    _ => {}
                }
            }
            let mut arena = ExprArena::new();
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            let loc = binder.loc_of(item.tree, inst_node);

            let out_eid = port_exprs[0].and_then(|on| binder.bind_self(item.tree, on));
            let mut in_eids = Vec::with_capacity(udp.ports.len() - 1);
            let mut ok_inputs = true;
            for inp_opt in &port_exprs[1..] {
                let Some(in_node) = *inp_opt else {
                    ok_inputs = false;
                    break;
                };
                match binder.bind_self(item.tree, in_node) {
                    Some(ie) => in_eids.push(ie),
                    None => {
                        ok_inputs = false;
                        break;
                    }
                }
            }
            self.flush_expr_diags(binder.diags);
            if !ok_inputs {
                continue;
            }
            let mut in_vals = Vec::with_capacity(in_eids.len());
            for ie in in_eids {
                let Some(iv) = self.eval_comb_expr(&arena, ie).and_then(|o| o.as_packed()) else {
                    ok_inputs = false;
                    break;
                };
                in_vals.push(extract_lsb_bit0(&mut self.builder, iv, loc));
            }
            if !ok_inputs {
                continue;
            }

            let level_match = |b: &mut NetBuilder, sig: ValueId, sym: UdpInputSym| -> Option<ValueId> {
                match sym {
                    UdpInputSym::LevelAny => Some(b.alloc_const(CVal::new(1, false, 1), false, loc)),
                    UdpInputSym::Level0 => {
                        let c0 = b.alloc_const(CVal::new(1, false, 0), true, loc);
                        Some(b.alloc_op(NetOp::CaseEq, vec![sig, c0], 1, false, false, loc))
                    }
                    UdpInputSym::Level1 => {
                        let c1 = b.alloc_const(CVal::new(1, false, 1), true, loc);
                        Some(b.alloc_op(NetOp::CaseEq, vec![sig, c1], 1, false, false, loc))
                    }
                    UdpInputSym::LevelX => {
                        let cx = b.alloc_const(CVal::all_x(1, false), true, loc);
                        Some(b.alloc_op(NetOp::CaseEq, vec![sig, cx], 1, false, false, loc))
                    }
                    UdpInputSym::LevelBit => {
                        let c0 = b.alloc_const(CVal::new(1, false, 0), true, loc);
                        let c1 = b.alloc_const(CVal::new(1, false, 1), true, loc);
                        let m0 = b.alloc_op(NetOp::CaseEq, vec![sig, c0], 1, false, false, loc);
                        let m1 = b.alloc_op(NetOp::CaseEq, vec![sig, c1], 1, false, false, loc);
                        Some(b.alloc_or1(m0, m1, loc))
                    }
                    _ => None,
                }
            };
            let out_const = |b: &mut NetBuilder, o: UdpOutSym, fallback: ValueId| -> ValueId {
                match o {
                    UdpOutSym::Zero => b.alloc_const(CVal::new(1, false, 0), true, loc),
                    UdpOutSym::One => b.alloc_const(CVal::new(1, false, 1), true, loc),
                    UdpOutSym::X => b.alloc_const(CVal::all_x(1, false), true, loc),
                    UdpOutSym::NoChange => fallback,
                }
            };

            if !udp.is_sequential {
                // Combinational UDP: unmatched combinations default to `1'bx` (IEEE 1800 §29.3.5).
                let mut acc = self.builder.alloc_const(CVal::all_x(1, false), true, loc);
                for row in udp.rows.iter().rev() {
                    let mut cond = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let mut valid = true;
                    for (&iv, &sym) in in_vals.iter().zip(&row.inputs) {
                        if let Some(m) = level_match(&mut self.builder, iv, sym) {
                            cond = self.builder.alloc_and1(cond, m, loc);
                        } else {
                            valid = false;
                            break;
                        }
                    }
                    if valid {
                        let rv = out_const(&mut self.builder, row.output, acc);
                        acc = self.builder.alloc_op(NetOp::Mux, vec![cond, rv, acc], 1, false, true, loc);
                    }
                }
                if let Some(oe) = out_eid {
                    self.drive_bound_lhs_continuous(&arena, oe, ObjVal::Packed(acc), DriverKind::ContinuousAssign, loc);
                }
                continue;
            }

            // Sequential UDP: check for active edge column (excluding `NoChange` '-' rows with `? (??)`).
            let mut clk_col: Option<(usize, Edge)> = None;
            for row in &udp.rows {
                if row.output == UdpOutSym::NoChange {
                    continue;
                }
                for (ci, &sym) in row.inputs.iter().enumerate() {
                    let edge_opt = match sym {
                        UdpInputSym::Edge(b'0', b'1') | UdpInputSym::EdgePotPos => Some(Edge::Posedge),
                        UdpInputSym::Edge(b'1', b'0') | UdpInputSym::EdgePotNeg => Some(Edge::Negedge),
                        _ => None,
                    };
                    if let Some(ed) = edge_opt {
                        clk_col = Some((ci, ed));
                        break;
                    }
                }
                if clk_col.is_some() {
                    break;
                }
            }

            let inst_label = t
                .child(inst_node, SyntaxKind::Name)
                .map(|nm| t.bare_text(nm).trim().to_string())
                .unwrap_or_else(|| format!("udp_{udp_name}_{u_idx}"));
            let inst_path = &self.design.instance(inst_id).path;
            let state_name = if item.scope_prefix.is_empty() {
                format!("{inst_path}.{inst_label}.q")
            } else {
                format!("{inst_path}.{}.{inst_label}.q", item.scope_prefix)
            };
            let init_cv = match udp.init {
                Some(b'0') => Some(CVal::new(1, false, 0)),
                Some(b'1') => Some(CVal::new(1, false, 1)),
                Some(b'x') => Some(CVal::all_x(1, false)),
                _ => None,
            };

            let out_val = if let Some((ccol, cedge)) = clk_col {
                // Edge-triggered sequential UDP (`State` clocked by `(in_vals[ccol], cedge)`).
                let is_edge_sym = |sym: UdpInputSym| -> bool {
                    matches!(
                        sym,
                        UdpInputSym::Edge(_, _)
                            | UdpInputSym::EdgeAny
                            | UdpInputSym::EdgePotPos
                            | UdpInputSym::EdgePotNeg
                    )
                };
                let is_wildcard_level =
                    |sym: UdpInputSym| -> bool { matches!(sym, UdpInputSym::LevelAny | UdpInputSym::LevelBit) };
                let matches_0 = |b: u8| matches!(b, b'0' | b'?' | b'b' | b'B');
                let matches_1 = |b: u8| matches!(b, b'1' | b'?' | b'b' | b'B');
                let edge_matches_clk = |sym: UdpInputSym| -> bool {
                    match sym {
                        UdpInputSym::Edge(a, b) => match cedge {
                            Edge::Posedge => matches_0(a) && matches_1(b),
                            Edge::Negedge => matches_1(a) && matches_0(b),
                            Edge::AnyEdge => (matches_0(a) && matches_1(b)) || (matches_1(a) && matches_0(b)),
                        },
                        UdpInputSym::EdgePotPos => cedge == Edge::Posedge,
                        UdpInputSym::EdgePotNeg => cedge == Edge::Negedge,
                        UdpInputSym::EdgeAny => true,
                        _ => false,
                    }
                };
                let is_opposite_real_edge = |sym: UdpInputSym| -> bool {
                    match cedge {
                        Edge::Posedge => {
                            matches!(
                                sym,
                                UdpInputSym::Edge(a, b) if matches_1(a) && matches_0(b)
                            ) || matches!(sym, UdpInputSym::EdgePotNeg)
                        }
                        Edge::Negedge => {
                            matches!(
                                sym,
                                UdpInputSym::Edge(a, b) if matches_0(a) && matches_1(b)
                            ) || matches!(sym, UdpInputSym::EdgePotPos)
                        }
                        Edge::AnyEdge => false,
                    }
                };

                // Inspect non-active-edge rows where `output != NoChange` for a single
                // unambiguous level-sensitive asynchronous reset/preset control.
                let mut async_ctrl: Option<(usize, bool, UdpOutSym)> = None;
                let mut unsupported_non_edge = false;
                for row in &udp.rows {
                    if row.output == UdpOutSym::NoChange {
                        continue;
                    }
                    if is_opposite_real_edge(row.inputs[ccol]) || row.inputs[ccol] == UdpInputSym::EdgeAny {
                        unsupported_non_edge = true;
                        break;
                    }
                    if edge_matches_clk(row.inputs[ccol]) {
                        continue;
                    }
                    let has_any_edge = row.inputs.iter().any(|&s| is_edge_sym(s));
                    if has_any_edge {
                        let non_clk_edge = row.inputs.iter().enumerate().any(|(ci, &s)| ci != ccol && is_edge_sym(s));
                        if non_clk_edge {
                            unsupported_non_edge = true;
                            break;
                        }
                        continue;
                    }
                    if !is_wildcard_level(row.inputs[ccol]) || !row.state.is_none_or(is_wildcard_level) {
                        unsupported_non_edge = true;
                        break;
                    }
                    let constrained: Vec<(usize, UdpInputSym)> = row
                        .inputs
                        .iter()
                        .enumerate()
                        .filter(|&(ci, &s)| ci != ccol && !is_wildcard_level(s))
                        .map(|(ci, &s)| (ci, s))
                        .collect();
                    if constrained.len() == 1 && matches!(constrained[0].1, UdpInputSym::Level0 | UdpInputSym::Level1) {
                        let cand = (constrained[0].0, constrained[0].1 == UdpInputSym::Level1, row.output);
                        match async_ctrl {
                            None => async_ctrl = Some(cand),
                            Some(prev) if prev == cand => {}
                            Some(_) => {
                                unsupported_non_edge = true;
                                break;
                            }
                        }
                    } else {
                        unsupported_non_edge = true;
                        break;
                    }
                }
                if unsupported_non_edge {
                    self.builder.unsup(
                        loc,
                        format!(
                            "sequential UDP '{udp_name}' has multiple or ambiguous asynchronous/non-edge transition rows"
                        ),
                    );
                    continue;
                }

                let state_id = StateId(self.builder.states.len() as u32);
                let out_val = self.builder.alloc_raw(
                    1,
                    false,
                    true,
                    BuildKind::StateOut(state_id),
                    Some(state_name.clone()),
                    loc,
                );
                let async_reset = async_ctrl.map(|(rcol, active_high, rst_out)| {
                    let rst_val = out_const(&mut self.builder, rst_out, out_val);
                    AsyncReset { signal: in_vals[rcol], active_high, value: rst_val }
                });

                // IEEE 1800 §29.3.5: unmatched active-edge input combinations produce `1'bx`
                // unless an explicit `-` hold rule covers them.
                let mut sync_next = self.builder.alloc_const(CVal::all_x(1, false), true, loc);
                for row in udp.rows.iter().rev() {
                    if !edge_matches_clk(row.inputs[ccol]) {
                        continue;
                    }
                    let mut cond = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let mut valid = true;
                    for (ci, (&iv, &sym)) in in_vals.iter().zip(&row.inputs).enumerate() {
                        if ci == ccol {
                            continue;
                        }
                        if let Some(m) = level_match(&mut self.builder, iv, sym) {
                            cond = self.builder.alloc_and1(cond, m, loc);
                        } else {
                            valid = false;
                            break;
                        }
                    }
                    if let Some(st_sym) = row.state {
                        if let Some(sm) = level_match(&mut self.builder, out_val, st_sym) {
                            cond = self.builder.alloc_and1(cond, sm, loc);
                        } else {
                            valid = false;
                        }
                    }
                    if valid {
                        let rv = out_const(&mut self.builder, row.output, out_val);
                        sync_next = self.builder.alloc_op(NetOp::Mux, vec![cond, rv, sync_next], 1, false, true, loc);
                    }
                }
                let clk = ClockSpec::simple(in_vals[ccol], cedge);
                self.builder.states.push(State {
                    id: state_id,
                    name: state_name,
                    width: 1,
                    signed: false,
                    four_state: true,
                    clock: Some(clk),
                    async_reset,
                    latch_enable: None,
                    model_step: false,
                    init: init_cv,
                    next: sync_next,
                    out: out_val,
                    loc,
                });
                out_val
            } else {
                // Level-sensitive sequential UDP (transparent latch).
                let state_id = StateId(self.builder.states.len() as u32);
                let out_val = self.builder.alloc_raw(
                    1,
                    false,
                    true,
                    BuildKind::StateOut(state_id),
                    Some(state_name.clone()),
                    loc,
                );
                let mut next_v = out_val;
                let mut latch_en = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                for row in udp.rows.iter().rev() {
                    if row.output == UdpOutSym::NoChange {
                        continue;
                    }
                    let mut cond = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let mut valid = true;
                    for (&iv, &sym) in in_vals.iter().zip(&row.inputs) {
                        if let Some(m) = level_match(&mut self.builder, iv, sym) {
                            cond = self.builder.alloc_and1(cond, m, loc);
                        } else {
                            valid = false;
                            break;
                        }
                    }
                    if let Some(st_sym) = row.state {
                        if let Some(sm) = level_match(&mut self.builder, out_val, st_sym) {
                            cond = self.builder.alloc_and1(cond, sm, loc);
                        } else {
                            valid = false;
                        }
                    }
                    if valid {
                        let rv = out_const(&mut self.builder, row.output, out_val);
                        next_v = self.builder.alloc_op(NetOp::Mux, vec![cond, rv, next_v], 1, false, true, loc);
                        latch_en = self.builder.alloc_or1(latch_en, cond, loc);
                    }
                }
                self.builder.states.push(State {
                    id: state_id,
                    name: state_name,
                    width: 1,
                    signed: false,
                    four_state: true,
                    clock: None,
                    async_reset: None,
                    latch_enable: Some(latch_en),
                    model_step: false,
                    init: init_cv,
                    next: next_v,
                    out: out_val,
                    loc,
                });
                out_val
            };

            if let Some(oe) = out_eid {
                self.drive_bound_lhs_continuous(&arena, oe, ObjVal::Packed(out_val), DriverKind::ContinuousAssign, loc);
            }
        }
    }
}
