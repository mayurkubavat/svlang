//! Adversarial regression tests for Wave 1 Phase A hardening in `sv-btor2`:
//! - NR-1 & NR-8: real RTL state names for latches & computed-clock flops, `<prefix>_clkdata_<n>`,
//!   and `Model::anyconst_states` separation from `x_sources.uninit_states`.
//! - NR-3: partial-X initializers emit `Init::Free` + lazy `<prefix>_init_step` cycle-0 constraint
//!   when `!zero_init`, and preserve known `1` bits when `zero_init == true`.
//! - NR-4: Btor2 constant-array `init` for `Memory::default_init` (with layered `write` overrides).
//! - NR-9: 2-state registers never enter `x_sources.uninit_states` (even under `HardwareFree`).
//! - SVL-M1: IEEE 1800-2023 §16.9.3 `_past_k` initialization (2-state -> `0`, 4-state `zero_init` -> `0`,
//!   dual-rail 4-state -> `(0, all_1)`).

use std::collections::HashSet;

use sv_btor2::{write, Clock, NonResettableInit, Options};
use sv_netlist::{lower_dual_rail, lower_trees, DualRailConfig, LowerConfig, Netlist, TwoStateInitPolicy};
use sv_syntax::parse_source;

fn netlist_with(src: &str, cfg: &LowerConfig) -> Netlist {
    let tree = parse_source(src, "t.sv", Default::default());
    lower_trees(&[tree], &[], &[], cfg).unwrap_netlist()
}

fn netlist(src: &str) -> Netlist {
    netlist_with(src, &LowerConfig::default())
}

fn well_formed(btor: &str) {
    let mut seen: HashSet<u64> = HashSet::new();
    let mut last = 0;
    for line in btor.lines().filter(|l| !l.is_empty() && !l.starts_with(';')) {
        let w: Vec<&str> = line.split_whitespace().collect();
        let id: u64 = w[0].parse().unwrap_or_else(|_| panic!("no id: {line}"));
        assert!(id > last, "ids must increase: {line}");
        last = id;
        let refs: &[usize] = match w[1] {
            "sort" if w[2] == "array" => &[3, 4],
            "sort" => &[],
            "const" | "constd" | "consth" | "input" | "state" | "zero" | "one" | "ones" => &[2],
            "bad" | "constraint" | "output" | "fair" | "justice" => &[2],
            "slice" | "uext" | "sext" => &[2, 3],
            _ => &[2, 3, 4, 5],
        };
        if w[1] == "init" {
            let (state, value): (u64, u64) = (w[3].parse().unwrap(), w[4].parse().unwrap());
            assert!(value < state, "init value {value} must precede state {state}: {line}");
        }
        for &i in refs {
            let Some(word) = w.get(i) else { continue };
            let Ok(n) = word.trim_start_matches('-').parse::<u64>() else { continue };
            assert!(seen.contains(&n), "{n} used before definition: {line}");
        }
        seen.insert(id);
    }
    assert!(last > 0, "empty model");
}

fn lines<'a>(btor: &'a str, op: &str) -> Vec<&'a str> {
    btor.lines().filter(|l| l.split_whitespace().nth(1) == Some(op)).collect()
}

#[test]
fn nr1_and_nr8_preserve_rtl_names_and_track_anyconst_separately() {
    // 1. Latch preserves real RTL state name (`lat.q`) instead of `<prefix>_latch_0`.
    let m_lat = write(
        &netlist("module lat(input logic en, d, output logic q);\n always_latch if (en) q <= d;\nendmodule\n"),
        &Options::default(),
    )
    .unwrap();
    well_formed(&m_lat.btor2);
    let lat_states = lines(&m_lat.btor2, "state");
    assert_eq!(lat_states.len(), 1, "{}", m_lat.btor2);
    assert!(lat_states[0].ends_with(" lat.q"), "expected lat.q, got:\n{}", m_lat.btor2);
    assert_eq!(m_lat.x_sources.uninit_states.len(), 1);
    assert_eq!(m_lat.x_sources.uninit_states[0].symbol, "lat.q");

    // 2. Computed-clock flop preserves real RTL state name (`dv.q`) and uses `<prefix>_clkdata_0`.
    let nl_div = netlist(
        "module dv(input logic clk, d, output logic q);\n\
           logic half;\n\
           always_ff @(posedge clk) half <= ~half;\n\
           always_ff @(posedge half) q <= d;\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    let m_div = write(&nl_div, &opts).unwrap();
    well_formed(&m_div.btor2);
    let div_states = lines(&m_div.btor2, "state");
    for want in ["dv.half", "dv.q", "svlang_clkdata_0", "svlang_clk_0"] {
        assert!(div_states.iter().any(|l| l.ends_with(&format!(" {want}"))), "missing {want} in:\n{}", m_div.btor2);
    }
    assert!(!div_states.iter().any(|l| l.contains("svlang_reg_")), "{}", m_div.btor2);
    let uninit_syms: Vec<&str> = m_div.x_sources.uninit_states.iter().map(|s| s.symbol.as_str()).collect();
    assert!(uninit_syms.contains(&"dv.q"), "{uninit_syms:?}");
    assert!(uninit_syms.contains(&"dv.half"), "{uninit_syms:?}");
    assert!(
        !uninit_syms.iter().any(|s| s.contains("clkdata")),
        "internal helper must not be uninit X source: {uninit_syms:?}"
    );

    // 3. `(* anyconst *)` is recorded in `model.anyconst_states` and excluded from `x_sources.uninit_states`.
    let nl_ac = netlist(
        "module ac(input logic clk, input logic [3:0] d, output logic [3:0] q);\n\
           (* anyconst *) logic [3:0] k;\n\
           logic [3:0] r;\n\
           always_ff @(posedge clk) r <= d ^ k;\n\
           assign q = r;\n\
         endmodule\n",
    );
    let m_ac = write(&nl_ac, &Options::default()).unwrap();
    well_formed(&m_ac.btor2);
    assert_eq!(m_ac.anyconst_states.len(), 1);
    assert_eq!(m_ac.anyconst_states[0].symbol, "ac.k");
    assert_eq!(m_ac.anyconst_states[0].width, 4);
    assert_eq!(m_ac.x_sources.uninit_states.len(), 1);
    assert_eq!(m_ac.x_sources.uninit_states[0].symbol, "ac.r");
}

#[test]
fn nr3_partial_x_initializer_emits_init_step_constraint_and_preserves_known_ones_under_zero_init() {
    let src = "\
module px(input logic clk, en, input logic [7:0] d, output logic [7:0] q1, q2, ql);
    logic [7:0] r1 = 8'b1010_xxxx;
    logic [7:0] r2 = 8'b01xx_1100;
    logic [7:0] rl = 8'b1100_xxxx;
    always_ff @(posedge clk) begin
        r1 <= d;
        r2 <= d;
    end
    always_latch if (en) rl <= d;
    assign q1 = r1;
    assign q2 = r2;
    assign ql = rl;
endmodule
";
    let nl = netlist(src);

    // 1. Default (`zero_init = false`): states remain `Init::Free`, one shared `svlang_init_step`
    //    state (`init 1`, `next 0`), and 3 `implies` constraints enforcing known bits at cycle 0.
    let m_free = write(&nl, &Options::default()).unwrap();
    well_formed(&m_free.btor2);
    let states = lines(&m_free.btor2, "state");
    let step_lines: Vec<&str> = states.iter().copied().filter(|l| l.ends_with(" svlang_init_step")).collect();
    assert_eq!(step_lines.len(), 1, "expected exactly one lazy init_step latch:\n{}", m_free.btor2);
    let step_id = step_lines[0].split_whitespace().next().unwrap();

    // Only `svlang_init_step` has an `init` line; r1, r2, rl have NO `init` line (Init::Free).
    let inits = lines(&m_free.btor2, "init");
    assert_eq!(inits.len(), 1, "partial-X states must not emit `init` lines:\n{}", m_free.btor2);
    assert_eq!(inits[0].split_whitespace().nth(3), Some(step_id));

    // Three partial-init constraints using `implies`, masks, and known bit patterns.
    let cons = lines(&m_free.btor2, "constraint");
    assert_eq!(cons.len(), 3, "expected 3 partial-init constraints:\n{}", m_free.btor2);
    assert!(lines(&m_free.btor2, "implies").len() >= 3, "{}", m_free.btor2);
    assert!(m_free.btor2.contains(" 11110000\n"), "missing known mask for r1/rl:\n{}", m_free.btor2);
    assert!(m_free.btor2.contains(" 10100000\n"), "missing known vals for r1:\n{}", m_free.btor2);
    assert!(m_free.btor2.contains(" 11001111\n"), "missing known mask for r2:\n{}", m_free.btor2);
    assert!(m_free.btor2.contains(" 01001100\n"), "missing known vals for r2:\n{}", m_free.btor2);
    assert_eq!(m_free.x_sources.uninit_states.len(), 3);

    // 2. With `zero_init = true`: preserve all known `1` bits and zero ONLY unknown bits!
    let mut zopts = Options::default();
    zopts.zero_init = true;
    let m_zero = write(&nl, &zopts).unwrap();
    well_formed(&m_zero.btor2);
    assert!(!m_zero.btor2.contains("svlang_init_step"), "zero_init needs no init_step:\n{}", m_zero.btor2);
    assert!(m_zero.x_sources.uninit_states.is_empty());

    let const_map: std::collections::HashMap<&str, &str> = lines(&m_zero.btor2, "const")
        .into_iter()
        .map(|l| {
            let p: Vec<&str> = l.split_whitespace().collect();
            (p[0], p[3])
        })
        .collect();
    let state_id_by_name = |name: &str| {
        lines(&m_zero.btor2, "state")
            .into_iter()
            .find(|l| l.ends_with(&format!(" {name}")))
            .unwrap()
            .split_whitespace()
            .next()
            .unwrap()
    };
    let init_bits_of = |name: &str| {
        let sid = state_id_by_name(name);
        let init_line =
            lines(&m_zero.btor2, "init").into_iter().find(|l| l.split_whitespace().nth(3) == Some(sid)).unwrap();
        let cid = init_line.split_whitespace().nth(4).unwrap();
        const_map[cid]
    };
    assert_eq!(init_bits_of("px.r1"), "10100000", "known 1 bits in r1 must not be clobbered to 0");
    assert_eq!(init_bits_of("px.r2"), "01001100", "known 1 bits in r2 must not be clobbered to 0");
    assert_eq!(init_bits_of("px.rl"), "11000000", "known 1 bits in rl must not be clobbered to 0");
}

#[test]
fn nr4_btor2_emits_constant_array_init_and_layered_word_overrides() {
    // 1. Unblasted 4-state memory WITHOUT explicit word overrides -> direct constant-array `init`.
    let src_plain = "\
module mplain(
    input  logic       clk, we,
    input  logic [3:0] wa, ra,
    input  logic [7:0] wd,
    output logic [7:0] rd
);
    logic [7:0] mem [0:15];
    always_ff @(posedge clk) if (we) mem[wa] <= wd;
    assign rd = mem[ra];
endmodule
";
    let dr_plain = lower_dual_rail(&netlist(src_plain), &DualRailConfig::default());
    let m_plain = write(&dr_plain, &Options::default()).unwrap();
    well_formed(&m_plain.btor2);
    let plain_inits = lines(&m_plain.btor2, "init");
    assert_eq!(plain_inits.len(), 2, "expected constant-array init on $v and $u:\n{}", m_plain.btor2);
    assert!(m_plain.btor2.contains(" 00000000\n"), "{}", m_plain.btor2);
    assert!(m_plain.btor2.contains(" 11111111\n"), "{}", m_plain.btor2);

    // 2. Unblasted 4-state memory WITH explicit word override (`initial mem[3] = 8'hA5;`) ->
    //    constant-array base + `write` chain init!
    let src_ovr = "\
module movr(
    input  logic       clk, we,
    input  logic [3:0] wa, ra,
    input  logic [7:0] wd,
    output logic [7:0] rd
);
    logic [7:0] mem [0:15];
    initial mem[3] = 8'hA5;
    always_ff @(posedge clk) if (we) mem[wa] <= wd;
    assign rd = mem[ra];
endmodule
";
    let dr_ovr = lower_dual_rail(&netlist(src_ovr), &DualRailConfig::default());
    let m_ovr = write(&dr_ovr, &Options::default()).unwrap();
    well_formed(&m_ovr.btor2);
    assert!(m_ovr.btor2.contains(" 10100101\n"), "missing 8'hA5 override constant:\n{}", m_ovr.btor2);
    assert!(m_ovr.btor2.contains(" 11111111\n"), "missing all-1 X default on $u:\n{}", m_ovr.btor2);
    assert!(lines(&m_ovr.btor2, "write").len() >= 4, "expected init override writes + port writes:\n{}", m_ovr.btor2);
}

#[test]
fn nr9_two_state_states_never_enter_btor2_uninit_x_sources() {
    let src = "\
module s2(input logic clk, input bit [3:0] d2, input logic [3:0] d4, output bit [3:0] q2, output logic [3:0] q4);
    bit   [3:0] r2;
    logic [3:0] r4;
    always_ff @(posedge clk) begin
        r2 <= d2;
        r4 <= d4;
    end
    assign q2 = r2;
    assign q4 = r4;
endmodule
";
    // IeeeZero: r2 gets `init 0000`, only r4 is in `x_sources.uninit_states`.
    let m_ieee = write(&netlist(src), &Options::default()).unwrap();
    well_formed(&m_ieee.btor2);
    assert_eq!(m_ieee.x_sources.uninit_states.len(), 1);
    assert_eq!(m_ieee.x_sources.uninit_states[0].symbol, "s2.r4");
    assert_eq!(lines(&m_ieee.btor2, "init").len(), 1, "r2 should be zero-initialized:\n{}", m_ieee.btor2);

    // HardwareFree: r2 has NO `init`, yet STILL never enters `x_sources.uninit_states`.
    let nl_hw =
        netlist_with(src, &LowerConfig { two_state_init: TwoStateInitPolicy::HardwareFree, ..Default::default() });
    let m_hw = write(&nl_hw, &Options::default()).unwrap();
    well_formed(&m_hw.btor2);
    assert!(lines(&m_hw.btor2, "init").is_empty(), "HardwareFree leaves r2 uninitialized:\n{}", m_hw.btor2);
    assert_eq!(m_hw.x_sources.uninit_states.len(), 1, "2-state r2 must NEVER enter uninit_states");
    assert_eq!(m_hw.x_sources.uninit_states[0].symbol, "s2.r4");
}

#[test]
fn svl_m1_past_registers_initialize_to_zero_for_two_state_and_zero_init_options() {
    let src = "\
module pst(
    input  logic       clk,
    input  bit   [3:0] d2,
    input  logic [3:0] d4,
    output bit   [3:0] q2,
    output logic [3:0] q4
);
    always_ff @(posedge clk) begin
        q2 <= $past(d2, 1);
        q4 <= $past(d4, 1);
    end
endmodule
";
    let nl = netlist(src);
    let m = write(&nl, &Options::default()).unwrap();
    well_formed(&m.btor2);

    let past_states: Vec<&str> = lines(&m.btor2, "state").into_iter().filter(|l| l.contains("_past_")).collect();
    assert_eq!(past_states.len(), 2, "expected 2 _past_ states:\n{}", m.btor2);
    let init_targets: HashSet<&str> =
        lines(&m.btor2, "init").into_iter().filter_map(|l| l.split_whitespace().nth(3)).collect();
    let inited_past =
        past_states.iter().filter(|l| init_targets.contains(l.split_whitespace().next().unwrap())).count();
    assert_eq!(inited_past, 1, "2-state $past(d2) must have init 0 while 4-state $past(d4) stays free:\n{}", m.btor2);

    // Under `zero_init = true`, BOTH `_past_` states are zero-initialized.
    let mut zopts = Options::default();
    zopts.zero_init = true;
    let m_zero = write(&nl, &zopts).unwrap();
    well_formed(&m_zero.btor2);
    let past_z: Vec<&str> = lines(&m_zero.btor2, "state").into_iter().filter(|l| l.contains("_past_")).collect();
    let init_z: HashSet<&str> =
        lines(&m_zero.btor2, "init").into_iter().filter_map(|l| l.split_whitespace().nth(3)).collect();
    assert!(past_z.iter().all(|l| init_z.contains(l.split_whitespace().next().unwrap())), "{}", m_zero.btor2);

    // Dual-rail 4-state `$past(d4)`: both `$v` and inverted `$u` `_past_` states are zero-initialized.
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    let m_dr = write(&dr, &Options::default()).unwrap();
    well_formed(&m_dr.btor2);
    let past_dr: Vec<&str> = lines(&m_dr.btor2, "state").into_iter().filter(|l| l.contains("_past_")).collect();
    let init_dr: HashSet<&str> =
        lines(&m_dr.btor2, "init").into_iter().filter_map(|l| l.split_whitespace().nth(3)).collect();
    assert_eq!(past_dr.len(), 3, "expected d2, d4$v, and d4$u _past_ states:\n{}", m_dr.btor2);
    assert!(past_dr.iter().all(|l| init_dr.contains(l.split_whitespace().next().unwrap())), "{}", m_dr.btor2);
}

// ============================================================================
// Wave 1 Phase B: Btor2 cycle-by-cycle simulator & MC-1 / MC-2 / MC-4 / SVL-C4
// ============================================================================

/// Compact bit-vector Btor2 interpreter for verifying exact step-by-step formal semantics
/// (waves, computed clocks, `model_step` states, `bad`, `constraint`, `justice`, `fair`).
struct BtorSim {
    lines: Vec<Vec<String>>,
    sorts: std::collections::HashMap<u32, u32>,
    states: std::collections::HashMap<u32, u64>,
    input_syms: std::collections::HashMap<u32, String>,
    inits: Vec<(u32, u32)>,
    nexts: Vec<(u32, u32)>,
    bads: Vec<(u32, String)>,
    constraints: Vec<(u32, String)>,
    justices: Vec<(u32, String)>,
    fairs: Vec<(u32, String)>,
    initialized: bool,
}

fn bmask(w: u32) -> u64 {
    if w >= 64 {
        u64::MAX
    } else {
        (1u64 << w) - 1
    }
}

type StepOut = (Vec<String>, bool, Vec<(String, bool)>, Vec<(String, bool)>);

impl BtorSim {
    fn parse(text: &str) -> Self {
        let mut sorts = std::collections::HashMap::new();
        let mut states = std::collections::HashMap::new();
        let mut input_syms = std::collections::HashMap::new();
        let mut inits = Vec::new();
        let mut nexts = Vec::new();
        let mut bads = Vec::new();
        let mut constraints = Vec::new();
        let mut justices = Vec::new();
        let mut fairs = Vec::new();
        let mut parsed = Vec::new();
        for raw in text.lines() {
            let l = raw.trim();
            if l.is_empty() || l.starts_with(';') {
                continue;
            }
            let tok: Vec<String> = l.split_whitespace().map(str::to_string).collect();
            let id: u32 = tok[0].parse().unwrap();
            match tok[1].as_str() {
                "sort" if tok[2] == "bitvec" => {
                    sorts.insert(id, tok[3].parse::<u32>().unwrap());
                }
                "state" => {
                    states.insert(id, 0);
                }
                "input" => {
                    if let Some(sym) = tok.get(3) {
                        input_syms.insert(id, sym.clone());
                    }
                }
                "init" => {
                    inits.push((tok[3].parse().unwrap(), tok[4].parse().unwrap()));
                }
                "next" => {
                    nexts.push((tok[3].parse().unwrap(), tok[4].parse().unwrap()));
                }
                "bad" => {
                    bads.push((tok[2].parse().unwrap(), tok.get(3).cloned().unwrap_or_default()));
                }
                "constraint" => {
                    constraints.push((tok[2].parse().unwrap(), tok.get(3).cloned().unwrap_or_default()));
                }
                "justice" => {
                    justices.push((tok[3].parse().unwrap(), tok.get(4).cloned().unwrap_or_default()));
                }
                "fair" => {
                    fairs.push((tok[2].parse().unwrap(), tok.get(3).cloned().unwrap_or_default()));
                }
                _ => {}
            }
            parsed.push(tok);
        }
        Self {
            lines: parsed,
            sorts,
            states,
            input_syms,
            inits,
            nexts,
            bads,
            constraints,
            justices,
            fairs,
            initialized: false,
        }
    }

    fn eval(
        &self,
        inputs: &std::collections::HashMap<&str, u64>,
    ) -> (std::collections::HashMap<u32, u64>, std::collections::HashMap<u32, u32>) {
        let mut vals: std::collections::HashMap<u32, u64> = std::collections::HashMap::new();
        let mut widths: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
        let get = |vals: &std::collections::HashMap<u32, u64>,
                   widths: &std::collections::HashMap<u32, u32>,
                   s: &str|
         -> u64 {
            let n: i64 = s.parse().unwrap();
            let id = n.unsigned_abs() as u32;
            let v = vals[&id];
            if n < 0 {
                (!v) & bmask(widths[&id])
            } else {
                v
            }
        };
        for tok in &self.lines {
            let id: u32 = tok[0].parse().unwrap();
            match tok[1].as_str() {
                "sort" | "init" | "next" | "bad" | "constraint" | "justice" | "fair" | "output" => continue,
                _ => {}
            }
            let w = self.sorts[&tok[2].parse::<u32>().unwrap()];
            let m = bmask(w);
            let v = match tok[1].as_str() {
                "const" => u64::from_str_radix(&tok[3], 2).unwrap() & m,
                "zero" => 0,
                "one" => 1 & m,
                "ones" => m,
                "input" => {
                    let sym = self.input_syms.get(&id).map(String::as_str).unwrap_or("");
                    let exact = inputs.get(sym).copied();
                    let suffix = exact.or_else(|| {
                        inputs
                            .iter()
                            .find(|(k, _)| sym == **k || sym.ends_with(&format!(".{k}")) || sym.contains(*k))
                            .map(|(_, &val)| val)
                    });
                    suffix.unwrap_or(0) & m
                }
                "state" => self.states[&id] & m,
                "not" => (!get(&vals, &widths, &tok[3])) & m,
                "and" => (get(&vals, &widths, &tok[3]) & get(&vals, &widths, &tok[4])) & m,
                "or" => (get(&vals, &widths, &tok[3]) | get(&vals, &widths, &tok[4])) & m,
                "xor" => (get(&vals, &widths, &tok[3]) ^ get(&vals, &widths, &tok[4])) & m,
                "implies" => ((!get(&vals, &widths, &tok[3])) | get(&vals, &widths, &tok[4])) & m,
                "add" => get(&vals, &widths, &tok[3]).wrapping_add(get(&vals, &widths, &tok[4])) & m,
                "sub" => get(&vals, &widths, &tok[3]).wrapping_sub(get(&vals, &widths, &tok[4])) & m,
                "urem" => {
                    let b = get(&vals, &widths, &tok[4]);
                    if b == 0 {
                        0
                    } else {
                        get(&vals, &widths, &tok[3]) % b
                    }
                }
                "eq" => u64::from(get(&vals, &widths, &tok[3]) == get(&vals, &widths, &tok[4])),
                "neq" => u64::from(get(&vals, &widths, &tok[3]) != get(&vals, &widths, &tok[4])),
                "ult" => u64::from(get(&vals, &widths, &tok[3]) < get(&vals, &widths, &tok[4])),
                "ulte" => u64::from(get(&vals, &widths, &tok[3]) <= get(&vals, &widths, &tok[4])),
                "ugte" => u64::from(get(&vals, &widths, &tok[3]) >= get(&vals, &widths, &tok[4])),
                "ugt" => u64::from(get(&vals, &widths, &tok[3]) > get(&vals, &widths, &tok[4])),
                "redor" => u64::from(get(&vals, &widths, &tok[3]) != 0),
                "redand" => {
                    let aid = tok[3].parse::<u32>().unwrap();
                    u64::from(vals[&aid] == bmask(widths[&aid]))
                }
                "uext" => get(&vals, &widths, &tok[3]) & m,
                "slice" => {
                    let hi: u32 = tok[4].parse().unwrap();
                    let lo: u32 = tok[5].parse().unwrap();
                    (get(&vals, &widths, &tok[3]) >> lo) & bmask(hi - lo + 1)
                }
                "ite" => {
                    if get(&vals, &widths, &tok[3]) != 0 {
                        get(&vals, &widths, &tok[4]) & m
                    } else {
                        get(&vals, &widths, &tok[5]) & m
                    }
                }
                other => panic!("unsupported Btor2 op in BtorSim: {other} ({tok:?})"),
            };
            vals.insert(id, v);
            widths.insert(id, w);
        }
        (vals, widths)
    }

    fn init_once(&mut self) {
        if self.initialized {
            return;
        }
        let empty = std::collections::HashMap::new();
        let (vals, _) = self.eval(&empty);
        for &(s, init_v) in &self.inits {
            self.states.insert(s, vals[&init_v]);
        }
        self.initialized = true;
    }

    /// Evaluates one step, automatically matching any wave-constrained clock inputs (`svlang_clock`)
    /// if the caller didn't override them.
    fn step(&mut self, user_inputs: &[(&str, u64)]) -> StepOut {
        self.init_once();
        let mut inputs: std::collections::HashMap<&str, u64> = user_inputs.iter().copied().collect();
        // Auto-solve 1-bit wave-constrained clock inputs (`eq input level` inside `svlang_clock`)
        // by trying level 0/1 if constraint fails.
        let (mut vals, _) = self.eval(&inputs);
        let clk_cons: Vec<u32> =
            self.constraints.iter().filter(|(_, nm)| nm.ends_with("_clock")).map(|(cid, _)| *cid).collect();
        if !clk_cons.is_empty() {
            // Find eq lines referenced by clk_cons: `eq 1 <input_id> <level_id>`.
            for &cid in &clk_cons {
                if let Some(tok) = self.lines.iter().find(|t| t[0].parse::<u32>().unwrap() == cid) {
                    if tok[1] == "eq" {
                        let in_id: u32 = tok[3].parse().unwrap();
                        let lvl_id: u32 = tok[4].parse().unwrap();
                        if let Some(sym) = self.input_syms.get(&in_id) {
                            inputs.insert(sym.as_str(), vals[&lvl_id]);
                        }
                    }
                }
            }
            vals = self.eval(&inputs).0;
        }

        let bad_hits: Vec<String> =
            self.bads.iter().filter(|(bid, _)| vals[bid] != 0).map(|(_, nm)| nm.clone()).collect();
        let cons_ok = self.constraints.iter().all(|(cid, _)| vals[cid] != 0);
        let justs: Vec<(String, bool)> = self.justices.iter().map(|(jid, nm)| (nm.clone(), vals[jid] != 0)).collect();
        let fairs: Vec<(String, bool)> = self.fairs.iter().map(|(fid, nm)| (nm.clone(), vals[fid] != 0)).collect();

        let mut next_states = self.states.clone();
        for &(s, nv) in &self.nexts {
            next_states.insert(s, vals[&nv]);
        }
        self.states = next_states;
        (bad_hits, cons_ok, justs, fairs)
    }
}

#[test]
fn mc1_liveness_clock_discovery_fair_gating_and_justice_stalled_clock_soundness() {
    // 1. A design with NO RTL registers and ONLY liveness properties on two clocks (`c1`, `c2`)
    //    must discover both clocks in `check_clocks()` and reject when undeclared!
    let mut nl_two = netlist(
        "module m(input logic c1, c2, a, b);\n\
           p1: assert property (@(posedge c1) a |-> s_eventually b);\n\
           p2: assume property (@(posedge c2) s_eventually b);\n\
         endmodule\n",
    );
    nl_two.compile_properties(&Default::default());
    let err = write(&nl_two, &Options::default()).unwrap_err();
    assert!(err.to_string().contains("more than one clock"), "expected undeclared-clock rejection, got: {err}");

    let mut opts = Options::default();
    opts.clocks = vec![
        Clock { input: "c1".into(), half_period: 1, phase: 0 },
        Clock { input: "c2".into(), half_period: 2, phase: 0 },
    ];
    let m_two = write(&nl_two, &opts).unwrap();
    well_formed(&m_two.btor2);
    // Non-coincident edges (`c1` at 0,2,4,...; `c2` at 1,5,9,... -> stride=1) keep HalfCycle (`steps_per_cycle == 2`).
    assert_eq!(m_two.steps_per_cycle, 2);
    // Phase-aligned edges (`c1` at 0,2,4,...; `c2` at 2,6,10,... -> stride=2) compress to `steps_per_cycle == 1`!
    opts.clocks[1].phase = 1;
    let m_two_compressed = write(&nl_two, &opts).unwrap();
    well_formed(&m_two_compressed.btor2);
    assert_eq!(m_two_compressed.steps_per_cycle, 1);
    assert!(
        lines(&m_two_compressed.btor2, "state").iter().any(|l| l.ends_with(" svlang_clock_phase")),
        "{}",
        m_two_compressed.btor2
    );

    // 2. Single-clock gated clock (`gclk = clk & en`) with `assume s_eventually` AND `assert s_eventually`:
    //    When `en = 0` forever (stalled clock!), `fair` MUST stay `0` (cannot vacuously pass!)
    //    while `justice` stays `1` when `watch == 1` (sound stalled-clock CEX!).
    let mut nl_gated = netlist(
        "module gm(input logic clk, en, req, gnt);\n\
           logic gclk;\n\
           assign gclk = clk & en;\n\
           a_live: assert property (@(posedge gclk) req |-> s_eventually gnt);\n\
           f_fair: assume property (@(posedge gclk) s_eventually gnt);\n\
         endmodule\n",
    );
    nl_gated.compile_properties(&Default::default());
    let mut gopts = Options::default();
    gopts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    let m_gated = write(&nl_gated, &gopts).unwrap();
    well_formed(&m_gated.btor2);

    let mut sim = BtorSim::parse(&m_gated.btor2);
    // Step 0 & 1: `en = 1, req = 1, gnt = 0` -> `gclk` rises once, setting `watch = 1`!
    sim.step(&[("en", 1), ("req", 1), ("gnt", 0), ("_sva_pick", 1)]);
    sim.step(&[("en", 1), ("req", 1), ("gnt", 0), ("_sva_pick", 1)]);
    // Steps 2..8: `en = 0` (gclk STALLED!), even with `gnt = 1`:
    // `fair` MUST remain `false` on every stalled step, and `justice` MUST remain `true`!
    for step in 2..8 {
        let (_, cons_ok, justs, fairs) = sim.step(&[("en", 0), ("req", 0), ("gnt", 1), ("_sva_pick", 0)]);
        assert!(cons_ok, "step {step} clock constraint broken");
        assert!(justs[0].1, "step {step}: stalled gclk while waiting must keep justice=1");
        assert!(!fairs[0].1, "step {step}: stalled gclk must NOT satisfy fair assume");
    }
}

#[test]
fn mc4_btor2_periodic_multiclock_safety_liveness_async_disable_and_dual_rail_svl_c4() {
    // 1. Periodic 1:2 (`c1: hp=1, ph=0`, `c2: hp=2, ph=1` -> simultaneous at steps 2, 6, ...;
    //    `c1`-only at steps 0, 4, ...) with `|->`, `|=>`, `s_eventually`, Miyano-Hayashi `assume`,
    //    `s_eventually [1:3]`, weak `eventually [1:3]`, and async `disable iff`.
    let mut nl = netlist(
        "module mc(input logic c1, c2, rst, req, gnt);\n\
           p_ov:   assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) gnt);\n\
           p_nov:  assert property (@(posedge c1) disable iff (rst) req |=> @(posedge c2) gnt);\n\
           p_live: assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) s_eventually gnt);\n\
           p_ev13: assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) s_eventually [1:3] gnt);\n\
           p_wev:  assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) eventually [1:3] gnt);\n\
           a_mh:   assume property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) s_eventually gnt);\n\
         endmodule\n",
    );
    let out = nl.compile_properties(&Default::default());
    assert!(matches!(out[3], sv_netlist::PropertyOutcome::Compiled { check: _, liveness: Some(_) }), "{out:?}");
    assert!(matches!(out[4], sv_netlist::PropertyOutcome::Compiled { check: _, liveness: None }), "{out:?}");

    let mut opts = Options::default();
    opts.clocks = vec![
        Clock { input: "c1".into(), half_period: 1, phase: 0 },
        Clock { input: "c2".into(), half_period: 2, phase: 1 },
    ];
    // Compressed stride-2 full-period model (`k=0` -> `c1`-only, `k=1` -> `c1 & c2`, `steps_per_cycle == 1`).
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert_eq!(m.steps_per_cycle, 1);

    // Trace B (compressed): Simultaneous edge at Step 1 (`c1` & `c2` both rise!) with `req=1, gnt=0`:
    // `p_ov` MUST fail at Step 1; `p_nov` MUST NOT fail at Step 1 (defers to Step 3!).
    {
        let mut sim = BtorSim::parse(&m.btor2);
        sim.step(&[("rst", 0), ("req", 0), ("gnt", 0)]); // k=0 (c1-only, t=0)
        let (b1, c1, _, _) = sim.step(&[("rst", 0), ("req", 1), ("gnt", 0)]); // k=1 (c1 & c2, t=2)
        assert!(c1);
        assert!(b1.iter().any(|s| s == "mc.p_ov"), "p_ov must fail at simultaneous step k=1: {b1:?}");
        assert!(!b1.iter().any(|s| s == "mc.p_nov"), "p_nov must defer to k=3: {b1:?}");
    }

    // Trace C (compressed): Continuous `req == 1` with periodic `gnt == 1` on `c2`: Miyano-Hayashi `a_mh` witnesses `fair == 1`!
    {
        let mut sim = BtorSim::parse(&m.btor2);
        let mut fair_hits = 0usize;
        for step in 0..8 {
            let gnt = u64::from(step % 2 == 1);
            let (_, cons_ok, _, fairs) = sim.step(&[("rst", 0), ("req", 1), ("gnt", gnt)]);
            assert!(cons_ok);
            if fairs.iter().any(|(nm, v)| nm == "mc.a_mh" && *v) {
                fair_hits += 1;
            }
        }
        assert!(fair_hits >= 3, "Miyano-Hayashi assume must hit fair=1 repeatedly under continuous req=1");
    }

    // Half-cycle equivalence & idle-step async reset (`assign clk_obs = c1;` forces `HalfCycle`, `steps_per_cycle == 2`):
    let mut nl_half = netlist(
        "module mc(input logic c1, c2, rst, req, gnt, output logic clk_obs);\n\
           assign clk_obs = c1;\n\
           p_ov:   assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) gnt);\n\
           p_nov:  assert property (@(posedge c1) disable iff (rst) req |=> @(posedge c2) gnt);\n\
           p_live: assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) s_eventually gnt);\n\
           p_ev13: assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) s_eventually [1:3] gnt);\n\
           p_wev:  assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) eventually [1:3] gnt);\n\
           a_mh:   assume property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) s_eventually gnt);\n\
         endmodule\n",
    );
    nl_half.compile_properties(&Default::default());
    let m_half = write(&nl_half, &opts).unwrap();
    well_formed(&m_half.btor2);
    assert_eq!(m_half.steps_per_cycle, 2);

    // Trace A (HalfCycle): Step 0 (`c1`-only, req=1), Step 1 (idle, rst pulses 1!), Step 2 (`c1&c2`, rst=0, req=0, gnt=0):
    // Async `rst` at idle Step 1 MUST abort Step 0's pending handoff and watch!
    {
        let mut sim = BtorSim::parse(&m_half.btor2);
        let (b0, c0, _, _) = sim.step(&[("rst", 0), ("req", 1), ("gnt", 0), ("pick", 1)]);
        assert!(c0 && b0.is_empty(), "step 0: {b0:?}");
        let (b1, c1, _, _) = sim.step(&[("rst", 1), ("req", 0), ("gnt", 0), ("pick", 0)]);
        assert!(c1 && b1.is_empty(), "step 1: {b1:?}");
        let (b2, c2, j2, _) = sim.step(&[("rst", 0), ("req", 0), ("gnt", 0), ("pick", 0)]);
        assert!(c2 && b2.is_empty(), "step 2: async rst at step 1 must prevent bad: {b2:?}");
        let live_j = j2.iter().find(|(nm, _)| nm == "mc.p_live").unwrap();
        assert!(!live_j.1, "step 2: async rst at step 1 must clear p_live watch");
    }

    // Trace B (HalfCycle): Step 2 (`c1` & `c2` both rise!) matches compressed Step 1 bit-for-bit!
    {
        let mut sim = BtorSim::parse(&m_half.btor2);
        sim.step(&[("rst", 0), ("req", 0), ("gnt", 0)]); // step 0 (c1)
        sim.step(&[("rst", 0), ("req", 0), ("gnt", 0)]); // step 1 (idle)
        let (b2, c2, _, _) = sim.step(&[("rst", 0), ("req", 1), ("gnt", 0)]); // step 2 (c1 & c2!)
        assert!(c2);
        assert!(b2.iter().any(|s| s == "mc.p_ov"), "p_ov must fail at simultaneous step 2: {b2:?}");
        assert!(!b2.iter().any(|s| s == "mc.p_nov"), "p_nov must defer to step 6: {b2:?}");
    }

    // 2. Periodic 2:3 (`c1: hp=2`, `c2: hp=3`) + `AnyEdge` + `iff` + multiclock `cover` + 3-clock chain:
    let mut nl23 = netlist(
        "module mc23(input logic c1, c2, c3, en1, a, b, c);\n\
           p_any: assert property (@(edge c1) a |-> @(posedge c2) b);\n\
           p_iff: assert property (@(posedge c1 iff en1) a |-> @(posedge c2) (b |-> @(posedge c3) c));\n\
           c_mc:  cover property (@(posedge c1) a |-> @(posedge c2) b);\n\
         endmodule\n",
    );
    nl23.compile_properties(&Default::default());
    let mut opts23 = Options::default();
    opts23.covers = true;
    opts23.clocks = vec![
        Clock { input: "c1".into(), half_period: 2, phase: 0 },
        Clock { input: "c2".into(), half_period: 3, phase: 0 },
        Clock { input: "c3".into(), half_period: 5, phase: 0 },
    ];
    let m23 = write(&nl23, &opts23).unwrap();
    well_formed(&m23.btor2);
    assert!(lines(&m23.btor2, "bad").iter().any(|l| l.ends_with(" mc23.c_mc")), "{}", m23.btor2);

    // 3. `SVL-C4` end-to-end in Btor2 via `lower_dual_rail`: `rst = 1'bx` MUST trigger `bad`!
    let mut nl_x = netlist(
        "module sx(input logic clk, rst, a, b);\n\
           p: assert property (@(posedge clk) disable iff (rst) a |-> b);\n\
         endmodule\n",
    );
    nl_x.compile_properties(&Default::default());
    let dr_x = lower_dual_rail(&nl_x, &DualRailConfig::default());
    let m_x = write(&dr_x, &Options::default()).unwrap();
    well_formed(&m_x.btor2);
    let mut sim_x = BtorSim::parse(&m_x.btor2);
    let (bx, _, _, _) = sim_x.step(&[("rst$v", 0), ("rst$u", 1), ("a$v", 1), ("a$u", 0), ("b$v", 0), ("b$u", 0)]);
    assert!(bx.iter().any(|s| s == "sx.p"), "SVL-C4: rst=1'bx must not silence assertion in Btor2: {bx:?}");

    // 4. Multiclock `s_eventually` into an `iff`-gated destination clock `@(posedge c2 iff en)`:
    //    when `en = 0` forever (stalled destination clock, zero phase skew), `assert` keeps
    //    `justice == 1` forever AND `assume` keeps `fair == 0` forever!
    let mut nl_gc = netlist(
        "module mgc(input logic c1, c2, en, req, gnt);\n\
           p_a: assert property (@(posedge c1) req |-> @(posedge c2 iff en) s_eventually gnt);\n\
           p_f: assume property (@(posedge c1) req |-> @(posedge c2 iff en) s_eventually gnt);\n\
         endmodule\n",
    );
    nl_gc.compile_properties(&Default::default());
    let mut gc_opts = Options::default();
    gc_opts.clocks = vec![
        Clock { input: "c1".into(), half_period: 1, phase: 0 },
        Clock { input: "c2".into(), half_period: 2, phase: 0 },
    ];
    let m_gc = write(&nl_gc, &gc_opts).unwrap();
    well_formed(&m_gc.btor2);
    let mut sim_gc = BtorSim::parse(&m_gc.btor2);
    // Step 0: `c1` fires with `req = 1`, `en = 0` (`c2 iff en` stalled!), `pick = 1`.
    sim_gc.step(&[("en", 0), ("req", 1), ("gnt", 1), ("pick", 1)]);
    for step in 1..8 {
        let (_, cons_ok, justs, fairs) = sim_gc.step(&[("en", 0), ("req", 0), ("gnt", 1), ("pick", 0)]);
        assert!(cons_ok, "step {step} clock constraint broken");
        assert!(justs[0].1, "step {step}: stalled c2 iff en must keep assert justice=1");
        assert!(!fairs[0].1, "step {step}: stalled c2 iff en must keep assume fair=0");
    }
    // Now ungate `en = 1` with `gnt = 1`: once `c2` rises, BOTH `justice` clears and `fair` hits `1`!
    let mut cleared_j = false;
    let mut hit_f = false;
    for _ in 0..8 {
        let (_, cons_ok, justs, fairs) = sim_gc.step(&[("en", 1), ("req", 0), ("gnt", 1), ("pick", 0)]);
        assert!(cons_ok);
        if !justs[0].1 {
            cleared_j = true;
        }
        if fairs[0].1 {
            hit_f = true;
        }
    }
    assert!(
        cleared_j && hit_f,
        "ungating c2 iff en with gnt=1 must clear justice ({cleared_j}) and hit fair ({hit_f})"
    );

    // 5. Fail-closed check: multiclock property referencing a computed clock (`gclk = c2 & en`)
    //    must return `Fail::Unsupported` in Btor2 (preventing 1-step phase skew against Wave clocks).
    let mut nl_comp = netlist(
        "module mcomp(input logic c1, c2, en, req, gnt);\n\
           logic gclk;\n\
           assign gclk = c2 & en;\n\
           p_c: assert property (@(posedge c1) req |-> @(posedge gclk) s_eventually gnt);\n\
         endmodule\n",
    );
    nl_comp.compile_properties(&Default::default());
    let comp_err = write(&nl_comp, &gc_opts).expect_err("computed clock in multiclock ClockEdge must fail closed");
    assert!(
        matches!(comp_err, sv_btor2::Fail::Unsupported(ref msg) if msg.contains("computed clock")),
        "expected Fail::Unsupported mentioning computed clock, got {comp_err:?}"
    );

    // 6. Single-clock `AnyEdge` with `both_edges == false` must emit a clean diagnostic (no empty `, )`).
    let mut nl_any = netlist(
        "module many(input logic clk, a);\n\
           p_any: assert property (@(edge clk) a);\n\
         endmodule\n",
    );
    nl_any.compile_properties(&Default::default());
    let any_err = write(&nl_any, &Options::default()).expect_err("AnyEdge with both_edges=false must be rejected");
    let any_msg = format!("{any_err}");
    assert!(
        !any_msg.contains(", )") && any_msg.contains("both edges"),
        "expected clean single-clock AnyEdge error message, got: {any_msg}"
    );

    // 7. Computed-clock `iff` gating in `computed_edge` must sample `iff` pre-edge (`value_before`),
    //    matching `past_computed` so pre-edge `en` (step t-1) gates the edge detected at step t.
    let mut nl_ciff = netlist(
        "module mciff(input logic clk, gate, en, one, d, output logic q);\n\
           logic gclk;\n\
           assign gclk = clk & gate;\n\
           always_ff @(posedge gclk) q <= d;\n\
         endmodule\n",
    );
    let en_val = nl_ciff.inputs.iter().find(|p| p.name == "en").unwrap().value;
    let one_val = nl_ciff.inputs.iter().find(|p| p.name == "one").unwrap().value;
    let d_val = nl_ciff.inputs.iter().find(|p| p.name == "d").unwrap().value;
    let mut gclk_spec = nl_ciff.states[0].clock.expect("gclk clock");
    gclk_spec.iff = Some(en_val);
    nl_ciff.checks.push(sv_netlist::Check {
        kind: sv_netlist::CheckKind::Assert,
        label: Some("mciff.p_ciff".into()),
        immediate: false,
        enable: one_val,
        expr: d_val,
        clock: Some(gclk_spec),
        loc: Default::default(),
    });
    let mut ciff_opts = Options::default();
    ciff_opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    let m_ciff = write(&nl_ciff, &ciff_opts).unwrap();
    well_formed(&m_ciff.btor2);
    let mut sim_ciff = BtorSim::parse(&m_ciff.btor2);
    // Step 0 (`clk=0`, `gclk=0`): pre-edge `en=1`, `d=0` (violating `d` if edge fires!).
    let (b0, _, _, _) = sim_ciff.step(&[("gate", 1), ("en", 1), ("one", 1), ("d", 0)]);
    assert!(b0.is_empty(), "step 0 has no computed edge: {b0:?}");
    // Step 1 (`clk=1`, `gclk=1` -> posedge detected!): NOW flip `en=0` post-edge.
    // Because `iff` is sampled pre-edge (`en_before == 1`) alongside `d_before == 0`,
    // `mciff.p_ciff` MUST fire at step 1!
    let (b1, _, _, _) = sim_ciff.step(&[("gate", 1), ("en", 0), ("one", 1), ("d", 1)]);
    assert!(
        b1.iter().any(|s| s == "mciff.p_ciff"),
        "computed_edge must sample iff pre-edge (en=1 at step 0 -> bad at step 1), got {b1:?}"
    );
    // Step 2 (`clk=0`, `gclk=0`): pre-edge `en=0`, `d=0`.
    let (b2, _, _, _) = sim_ciff.step(&[("gate", 1), ("en", 0), ("one", 1), ("d", 0)]);
    assert!(b2.is_empty(), "step 2 is negedge: {b2:?}");
    // Step 3 (`clk=1`, `gclk=1` -> posedge detected!): NOW flip `en=1` post-edge.
    // Because pre-edge `en_before == 0`, `mciff.p_ciff` must NOT fire at step 3!
    let (b3, _, _, _) = sim_ciff.step(&[("gate", 1), ("en", 1), ("one", 1), ("d", 1)]);
    assert!(
        !b3.iter().any(|s| s == "mciff.p_ciff"),
        "computed_edge with pre-edge en=0 must NOT fire even when post-edge en=1, got {b3:?}"
    );
}

#[test]
fn non_resettable_init_modes_free_zero_one_partial_x_and_anyconst() {
    let src = "\
module nr_modes(
    input  logic       clk,
    input  logic [3:0] d,
    output logic [3:0] q_uninit,
    output logic [3:0] q_partial,
    output logic [3:0] q_known,
    output logic [3:0] q_any
);
    (* anyconst *) logic [3:0] k;
    logic [3:0] r_uninit;
    logic [3:0] r_partial = 4'b10x0;
    logic [3:0] r_known   = 4'b0101;
    always_ff @(posedge clk) begin
        r_uninit  <= d;
        r_partial <= d;
        r_known   <= d;
    end
    assign q_uninit  = r_uninit;
    assign q_partial = r_partial;
    assign q_known   = r_known;
    assign q_any     = k;
endmodule
";
    let nl = netlist(src);

    let init_const_for = |btor: &str, sym: &str| -> Option<String> {
        let mut consts = std::collections::HashMap::<u64, String>::new();
        let mut state_id = None;
        for line in btor.lines().filter(|l| !l.is_empty() && !l.starts_with(';')) {
            let w: Vec<&str> = line.split_whitespace().collect();
            let id: u64 = w[0].parse().ok()?;
            match w[1] {
                "const" => {
                    consts.insert(id, w[3].to_string());
                }
                "zero" => {
                    consts.insert(id, "0".repeat(4));
                }
                "ones" => {
                    consts.insert(id, "1".repeat(4));
                }
                "state" if w.get(3).copied() == Some(sym) => {
                    state_id = Some(id);
                }
                "init" if state_id == w[3].parse::<u64>().ok() => {
                    let cid: u64 = w[4].parse().ok()?;
                    return consts.get(&cid).cloned();
                }
                _ => {}
            }
        }
        None
    };

    // 1. Free (default): uninit & partial have no `init` line and appear in `x_sources.uninit_states`;
    //    `r_known` is initialized to `0101`; `anyconst` `k` has no `init` and stays in `anyconst_states`.
    let mut opts_free = Options::default();
    opts_free.zero_init = false;
    opts_free.non_resettable_init = NonResettableInit::Free;
    let m_free = write(&nl, &opts_free).unwrap();
    well_formed(&m_free.btor2);
    assert_eq!(init_const_for(&m_free.btor2, "nr_modes.r_uninit"), None);
    assert_eq!(init_const_for(&m_free.btor2, "nr_modes.r_partial"), None);
    assert_eq!(init_const_for(&m_free.btor2, "nr_modes.r_known").as_deref(), Some("0101"));
    assert_eq!(init_const_for(&m_free.btor2, "nr_modes.k"), None);
    assert_eq!(m_free.anyconst_states.len(), 1);
    let free_uninit: Vec<&str> = m_free.x_sources.uninit_states.iter().map(|s| s.symbol.as_str()).collect();
    assert!(free_uninit.contains(&"nr_modes.r_uninit"));
    assert!(free_uninit.contains(&"nr_modes.r_partial"));

    // 2. Zero: uninit -> 0000, partial 4'b10x0 -> 1000, known -> 0101, anyconst `k` stays free.
    let mut opts_zero = Options::default();
    opts_zero.zero_init = false;
    opts_zero.non_resettable_init = NonResettableInit::Zero;
    let m_zero = write(&nl, &opts_zero).unwrap();
    well_formed(&m_zero.btor2);
    assert_eq!(init_const_for(&m_zero.btor2, "nr_modes.r_uninit").as_deref(), Some("0000"));
    assert_eq!(init_const_for(&m_zero.btor2, "nr_modes.r_partial").as_deref(), Some("1000"));
    assert_eq!(init_const_for(&m_zero.btor2, "nr_modes.r_known").as_deref(), Some("0101"));
    assert_eq!(init_const_for(&m_zero.btor2, "nr_modes.k"), None);
    assert!(m_zero.x_sources.uninit_states.is_empty(), "{:?}", m_zero.x_sources.uninit_states);
    assert_eq!(m_zero.anyconst_states.len(), 1);

    // 3. One: uninit -> 1111, partial 4'b10x0 -> 1010 (known 0s preserved, X filled with 1!),
    //    known -> 0101, anyconst `k` stays free.
    let mut opts_one = Options::default();
    opts_one.zero_init = false;
    opts_one.non_resettable_init = NonResettableInit::One;
    let m_one = write(&nl, &opts_one).unwrap();
    well_formed(&m_one.btor2);
    assert_eq!(init_const_for(&m_one.btor2, "nr_modes.r_uninit").as_deref(), Some("1111"));
    assert_eq!(init_const_for(&m_one.btor2, "nr_modes.r_partial").as_deref(), Some("1010"));
    assert_eq!(init_const_for(&m_one.btor2, "nr_modes.r_known").as_deref(), Some("0101"));
    assert_eq!(init_const_for(&m_one.btor2, "nr_modes.k"), None);
    assert!(m_one.x_sources.uninit_states.is_empty(), "{:?}", m_one.x_sources.uninit_states);
    assert_eq!(m_one.anyconst_states.len(), 1);

    // 4. Unblasted 4-state memory (`default_init: None`) respects `NonResettableInit::{Free, Zero, One}`.
    let mem_src = "\
module nr_mem(
    input  logic       clk,
    input  logic       we,
    input  logic [3:0] addr,
    input  logic [7:0] wdata,
    output logic [7:0] rdata
);
    logic [7:0] mem [0:15];
    always_ff @(posedge clk) if (we) mem[addr] <= wdata;
    assign rdata = mem[addr];
endmodule
";
    let mem_cfg = LowerConfig { blast_memories_up_to: Some(0), ..LowerConfig::default() };
    let nl_mem = netlist_with(mem_src, &mem_cfg);
    assert_eq!(nl_mem.memories.len(), 1, "memory must remain unblasted");

    let mut mem_free = Options::default();
    mem_free.zero_init = false;
    mem_free.non_resettable_init = NonResettableInit::Free;
    let m_mem_free = write(&nl_mem, &mem_free).unwrap();
    well_formed(&m_mem_free.btor2);
    assert!(lines(&m_mem_free.btor2, "init").is_empty(), "Free unblasted memory must not emit init");

    let mut mem_zero = Options::default();
    mem_zero.zero_init = false;
    mem_zero.non_resettable_init = NonResettableInit::Zero;
    let m_mem_zero = write(&nl_mem, &mem_zero).unwrap();
    well_formed(&m_mem_zero.btor2);
    assert_eq!(
        lines(&m_mem_zero.btor2, "init").len(),
        1,
        "Zero unblasted memory must emit init:\n{}",
        m_mem_zero.btor2
    );
    assert!(m_mem_zero.btor2.contains("const 1 00000000") || m_mem_zero.btor2.contains("00000000"));

    let mut mem_one = Options::default();
    mem_one.zero_init = false;
    mem_one.non_resettable_init = NonResettableInit::One;
    let m_mem_one = write(&nl_mem, &mem_one).unwrap();
    well_formed(&m_mem_one.btor2);
    assert_eq!(lines(&m_mem_one.btor2, "init").len(), 1, "One unblasted memory must emit init:\n{}", m_mem_one.btor2);
    assert!(m_mem_one.btor2.contains("11111111"), "{}", m_mem_one.btor2);
}
