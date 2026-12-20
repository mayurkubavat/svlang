//! IEEE 1800-2023 Clause 29 User-Defined Primitive (`primitive ... endprimitive`)
//! collection, truth/state-table parsing, and instantiation.
//!
//! # Responsibilities
//!
//! - Parsing combinational and sequential UDP declarations, `initial` states,
//!   and truth-table input/output rows into [`UdpDef`].
//! - Validating and recording UDP instantiations inside elaborated module bodies.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    pub(super) fn collect_udps(&mut self) {
        for (ti, t) in self.b.trees.iter().enumerate() {
            for n in t.preorder() {
                if t.kind(n) != UdpDecl {
                    continue;
                }
                let r = NodeRef { tree: ti, node: n };
                let Some((name, _)) = self.b.name_of(r) else { continue };
                let loc = self.loc_of(r);
                if let Some(udp) = Self::parse_udp_def(t, n, name.clone(), loc) {
                    self.design.udps.entry(name).or_insert(udp);
                }
            }
        }
    }

    fn parse_udp_def(t: &Tree, n: NodeId, name: String, loc: crate::Loc) -> Option<UdpDef> {
        let toks_of =
            |nd: NodeId| -> Vec<&str> { t.token_range(nd).into_iter().map(|i| &*t.tokens[i as usize].text).collect() };
        let header = t.child(n, ParenList).map(toks_of).unwrap_or_default();
        let ansi = header.iter().any(|&x| matches!(x, "input" | "output"));
        let mut ports: Vec<String> = Vec::new();
        let mut is_sequential = false;
        let mut init: Option<u8> = None;
        let parse_init_lit = |s: &str| -> Option<u8> {
            match s.trim().to_ascii_lowercase().as_str() {
                "0" | "1'b0" | "'b0" | "1'h0" | "'0" => Some(b'0'),
                "1" | "1'b1" | "'b1" | "1'h1" | "'1" => Some(b'1'),
                "1'bx" | "'bx" | "1'hx" | "'x" | "x" => Some(b'x'),
                _ => None,
            }
        };
        if ansi {
            let mut in_val = false;
            let mut val_buf = String::new();
            let mut cur_out = false;
            for &x in &header {
                if in_val {
                    if matches!(x, "," | ")") {
                        if cur_out {
                            init = parse_init_lit(&val_buf);
                        }
                        val_buf.clear();
                        in_val = false;
                    } else {
                        val_buf.push_str(x);
                        continue;
                    }
                }
                match x {
                    "(" | ")" | "," => {}
                    "output" => cur_out = true,
                    "input" => cur_out = false,
                    "reg" => {
                        if cur_out {
                            is_sequential = true;
                        }
                    }
                    "=" => {
                        in_val = true;
                        val_buf.clear();
                    }
                    ident if ident.starts_with(|c: char| c.is_ascii_alphabetic() || c == '_' || c == '\\') => {
                        ports.push(ident.strip_prefix('\\').unwrap_or(ident).to_string());
                    }
                    _ => {}
                }
            }
        } else {
            for &x in &header {
                if !matches!(x, "(" | ")" | "," | "." | "*" | ".*") {
                    ports.push(x.strip_prefix('\\').unwrap_or(x).to_string());
                }
            }
        }
        let header_had_ports = !ports.is_empty();
        let mut table_node = None;
        for c in t.children(n) {
            match t.kind(c) {
                UdpPortDecl => {
                    let tk = toks_of(c);
                    if tk.contains(&"reg") {
                        is_sequential = true;
                    }
                    if tk.contains(&"output") && tk.contains(&"=") {
                        let rhs: String =
                            tk.iter().copied().skip_while(|&x| x != "=").skip(1).take_while(|&x| x != ";").collect();
                        init = parse_init_lit(&rhs);
                    }
                    if !header_had_ports {
                        let mut after_eq = false;
                        for &x in &tk {
                            match x {
                                "input" | "output" | "reg" | ";" => {}
                                "," => after_eq = false,
                                "=" => after_eq = true,
                                nm if !after_eq && nm.starts_with(|ch: char| ch.is_ascii_alphabetic() || ch == '_') => {
                                    let clean = nm.strip_prefix('\\').unwrap_or(nm).to_string();
                                    if !ports.contains(&clean) {
                                        ports.push(clean);
                                    }
                                }
                                _ => {}
                            }
                        }
                    }
                }
                UdpInitial => {
                    let tk = toks_of(c);
                    let rhs: String =
                        tk.iter().copied().skip_while(|&x| x != "=").skip(1).take_while(|&x| x != ";").collect();
                    init = parse_init_lit(&rhs);
                }
                UdpTable => table_node = Some(c),
                _ => {}
            }
        }
        if ports.len() < 2 {
            return None;
        }
        let num_inputs = ports.len() - 1;
        let mut rows = Vec::new();
        if let Some(tb) = table_node {
            let body: String = toks_of(tb).into_iter().filter(|&x| x != "table" && x != "endtable").collect();
            for row_str in body.trim().split(';').filter(|r| !r.is_empty()) {
                let parts: Vec<&str> = row_str.split(':').collect();
                let want = if is_sequential { 3 } else { 2 };
                if parts.len() != want {
                    continue;
                }
                let Some(inputs) = Self::parse_udp_row_inputs(parts[0], num_inputs) else { continue };
                let state = if is_sequential {
                    let sb = parts[1].as_bytes();
                    if sb.len() != 1 {
                        continue;
                    }
                    Some(Self::parse_udp_single_sym(sb[0])?)
                } else {
                    None
                };
                let ob = parts[want - 1].as_bytes();
                if ob.len() != 1 {
                    continue;
                }
                let output = match ob[0].to_ascii_lowercase() {
                    b'0' => UdpOutSym::Zero,
                    b'1' => UdpOutSym::One,
                    b'x' => UdpOutSym::X,
                    b'-' if is_sequential => UdpOutSym::NoChange,
                    _ => continue,
                };
                rows.push(UdpRow { inputs, state, output });
            }
        }
        Some(UdpDef { name, ports, is_sequential, init, rows, loc })
    }

    fn parse_udp_single_sym(c: u8) -> Option<UdpInputSym> {
        Some(match c.to_ascii_lowercase() {
            b'0' => UdpInputSym::Level0,
            b'1' => UdpInputSym::Level1,
            b'x' => UdpInputSym::LevelX,
            b'?' => UdpInputSym::LevelAny,
            b'b' => UdpInputSym::LevelBit,
            b'r' => UdpInputSym::Edge(b'0', b'1'),
            b'f' => UdpInputSym::Edge(b'1', b'0'),
            b'p' => UdpInputSym::EdgePotPos,
            b'n' => UdpInputSym::EdgePotNeg,
            b'*' => UdpInputSym::EdgeAny,
            _ => return None,
        })
    }

    fn parse_udp_row_inputs(s: &str, expected: usize) -> Option<Vec<UdpInputSym>> {
        let b = s.as_bytes();
        let mut out = Vec::with_capacity(expected);
        let mut i = 0;
        while i < b.len() {
            if b[i] == b'(' {
                let (&a, &d, &b')') = (b.get(i + 1)?, b.get(i + 2)?, b.get(i + 3)?) else { return None };
                out.push(UdpInputSym::Edge(a.to_ascii_lowercase(), d.to_ascii_lowercase()));
                i += 4;
            } else {
                out.push(Self::parse_udp_single_sym(b[i])?);
                i += 1;
            }
        }
        (out.len() == expected).then_some(out)
    }

    pub(super) fn instantiate_udp(&mut self, c: NodeRef, udp_name: &str, vals: &Vals) {
        let Some(udp_ports) = self.design.udps.get(udp_name).map(|u| u.ports.clone()) else { return };
        let b = self.b;
        for inst in b.children(c) {
            if b.kind(inst) != Instance {
                continue;
            }
            let conns = self.extract_port_conns(inst, vals);
            let any_named = conns.iter().any(|cn| cn.port_name.is_some() || cn.wildcard);
            if any_named {
                for cn in &conns {
                    if let Some(pn) = &cn.port_name {
                        if !udp_ports.iter().any(|p| p == pn) && self.checked.insert(inst) {
                            self.diags.push(crate::names::Diag {
                                tree: inst.tree,
                                node: inst.node,
                                message: format!("port '{pn}' does not exist in primitive '{udp_name}'"),
                            });
                        }
                    }
                }
            } else if conns.len() != udp_ports.len() && self.checked.insert(inst) {
                self.diags.push(crate::names::Diag {
                    tree: inst.tree,
                    node: inst.node,
                    message: format!(
                        "wrong number of port connections for primitive '{udp_name}' ({} given, expected {})",
                        conns.len(),
                        udp_ports.len()
                    ),
                });
                continue;
            } else {
                // Input ports (`1..`) cannot be left blank on a UDP instance; output port (`0`) may be blank `(, clk, d)`.
                for cn in conns.iter().skip(1) {
                    if cn.expr.is_none() && self.checked.insert(inst) {
                        self.diags.push(crate::names::Diag {
                            tree: inst.tree,
                            node: inst.node,
                            message: format!("input port of primitive '{udp_name}' cannot be unconnected"),
                        });
                        break;
                    }
                }
            }
        }
        self.push_item(ElabItemKind::UdpInst, c, vals);
    }
}
