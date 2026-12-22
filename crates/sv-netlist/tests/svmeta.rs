use sv_netlist::{extract_svmeta, lower_trees, LowerConfig, PhaseKind, SignalRole, SVMETA_SCHEMA_V1};
use sv_syntax::{parse_source, Options};

#[test]
fn svmeta_extracts_partitions_symmetries_phases_and_taint_from_sv_rtl() {
    let sv = r#"
module fifo_ctrl (
    input logic clk,
    input logic push,
    input logic pop,
    input logic boot_trigger,
    output logic empty_o
);
    logic [15:0] wr_ptr = 16'd0;
    logic [15:0] rd_ptr = 16'd0;
    logic [15:0] cnt    = 16'd0;
    logic        init_done = 1'b0;
    logic        uninit_tag;
    logic        tainted_copy = 1'b0;
    logic [3:0]  slot_out;

    genvar i;
    generate
        for (i = 0; i < 4; i = i + 1) begin : g_slot
            logic valid = 1'b0;
            always_ff @(posedge clk) begin
                valid <= push | valid;
            end
            assign slot_out[i] = valid;
        end
    endgenerate

    always_ff @(posedge clk) begin
        if (push) wr_ptr <= wr_ptr + 16'd1;
        if (pop)  rd_ptr <= rd_ptr + 16'd1;
        cnt <= cnt + (push ? 16'd1 : 16'd0) - (pop ? 16'd1 : 16'd0);
        init_done <= init_done | boot_trigger;
        uninit_tag <= push;
        tainted_copy <= uninit_tag;
    end

    assign empty_o = (wr_ptr == rd_ptr) && init_done && tainted_copy && slot_out[0];
endmodule
"#;

    let tree = parse_source(sv, "fifo_ctrl.sv", Options::default());
    let nl = lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist();
    let meta = extract_svmeta(&nl);

    assert_eq!(meta.schema, SVMETA_SCHEMA_V1);
    assert_eq!(meta.top, "fifo_ctrl");

    // Control vs datapath classification.
    assert!(meta.signals.iter().any(|s| s.path.contains("wr_ptr") && s.role == SignalRole::Pointer));
    assert!(meta.signals.iter().any(|s| s.path.contains("cnt") && s.role == SignalRole::Counter));
    assert!(meta.partitions.datapath_sids.len() >= 3);
    assert!(!meta.partitions.control_sids.is_empty());
    assert!(!meta.partitions.relational_preds.is_empty());

    // Monotone 0->1 phase detection on `init_done`.
    assert!(
        meta.phases.iter().any(|p| p.path.contains("init_done") && p.kind == PhaseKind::Monotone0To1),
        "expected monotone 0->1 phase on init_done, got {:?}",
        meta.phases
    );

    // Indexed symmetry group across `g_slot[0..3]`.
    assert!(
        meta.symmetries.iter().any(|g| g.scope.contains("g_slot") && g.count == 4),
        "expected 4-slot symmetry group on g_slot, got {:?}",
        meta.symmetries
    );

    // Static taint propagation from `uninit_tag` -> `tainted_copy`.
    assert!(!meta.taint_roots.x_sources.is_empty());
    assert!(meta.taint_roots.reachable_latch_ids.len() >= 2);

    // Deterministic svmeta/v1 JSON export in netlist ID space (never emits illegal btor_sid: 0).
    let json = meta.to_json();
    assert!(json.contains("\"schema\": \"svmeta/v1\""));
    assert!(json.contains("\"id_space\": \"netlist\""));
    assert!(json.contains("\"top\": \"fifo_ctrl\""));
    assert!(json.contains("\"relational_preds\":"));
    assert!(json.contains("\"netlist_state_id\":"));
    assert!(json.contains("\"lhs_vid\":"));
    assert!(!json.contains("\"btor_sid\":"), "netlist-space JSON must not claim btor_sid:\n{json}");
}

#[test]
fn svmeta_id_space_netlist_vs_btor_map_rejects_zero_btor_id() {
    let sv = r#"
module m (
    input  logic       clk,
    input  logic [7:0] d,
    output logic       eq_o
);
    logic [7:0] a = 8'd0;
    logic [7:0] b = 8'd0;
    always_ff @(posedge clk) begin
        a <= a + d;
        b <= b + 8'd1;
    end
    assign eq_o = (a == b);
endmodule
"#;
    let tree = parse_source(sv, "m.sv", Options::default());
    let nl = lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist();
    let meta = extract_svmeta(&nl);

    // Netlist-space JSON uses explicit netlist_state_id / lhs_vid and never btor_sid.
    let net_json = meta.to_json();
    assert!(net_json.contains("\"id_space\": \"netlist\""));
    assert!(net_json.contains("\"netlist_state_id\": 0"));
    assert!(!net_json.contains("\"btor_sid\":"));

    // Valid 1-based Btor2 mapping produces btor2-space JSON with strictly >= 1 btor_sids.
    let state_to_btor: Vec<u32> = (0..nl.states.len()).map(|i| (i as u32) + 10).collect();
    let val_to_btor: Vec<u32> = (0..nl.values.len()).map(|i| (i as u32) + 100).collect();
    let btor_json = meta.to_json_with_btor_map(&state_to_btor, &val_to_btor).expect("valid 1-based btor map");
    assert!(btor_json.contains("\"id_space\": \"btor2\""));
    assert!(btor_json.contains("\"btor_sid\": 10"));
    assert!(!btor_json.contains("\"btor_sid\": 0"));
    assert!(btor_json.contains("\"lhs_sid\":"));

    // Illegal 0 Btor2 ID or missing entry must be rejected fail-closed.
    let mut bad_state_map = state_to_btor.clone();
    bad_state_map[0] = 0;
    assert!(meta.to_json_with_btor_map(&bad_state_map, &val_to_btor).is_err());
    assert!(meta.to_json_with_btor_map(&[], &val_to_btor).is_err());
}

#[test]
fn svmeta_undriven_x_taint_heterogeneous_generate_and_leaf_role_classification() {
    let sv = r#"
module sub_valid (
    input  logic clk,
    input  logic d,
    output logic valid
);
    always_ff @(posedge clk) valid <= d;
endmodule

module top (
    input  logic       clk,
    input  logic       d,
    input  logic [1:0] raddr,
    output logic       y
);
    // 1. Leaf role classification: `top.u_counter.valid` must be Control, NOT Counter!
    logic sub_v;
    sub_valid u_counter (.clk(clk), .d(d), .valid(sub_v));

    // 2. Undriven X-source taint & X-const taint & uninit memory taint reaching initialized FFs.
    logic undrv_wire;
    logic dst_undrv = 1'b0;
    logic dst_xconst = 1'b0;
    logic [0:0] uninit_mem [0:3];
    logic dst_uninit_mem = 1'b0;
    always_ff @(posedge clk) begin
        dst_undrv      <= undrv_wire;
        dst_xconst     <= d ^ 1'bx;
        dst_uninit_mem <= uninit_mem[raddr];
    end

    // 3. Heterogeneous generate blocks: differing widths and differing initial values must NOT
    // emit false-positive symmetry groups!
    genvar i;
    generate
        for (i = 0; i < 2; i = i + 1) begin : g_diff_width
            logic [i:0] r = '0;
            always_ff @(posedge clk) r <= {i+1{d}};
        end
        for (i = 0; i < 2; i = i + 1) begin : g_diff_init
            logic [3:0] r = i[3:0];
            always_ff @(posedge clk) r <= r + 4'd1;
        end
        for (i = 0; i < 2; i = i + 1) begin : g_homog
            logic [3:0] r = 4'd0;
            always_ff @(posedge clk) r <= r + 4'd1;
        end
    endgenerate

    assign y = sub_v ^ dst_undrv ^ dst_xconst ^ dst_uninit_mem
               ^ g_diff_width[0].r[0] ^ g_diff_width[1].r[0]
               ^ g_diff_init[0].r[0] ^ g_diff_init[1].r[0]
               ^ g_homog[0].r[0] ^ g_homog[1].r[0];
endmodule
"#;
    let tree = parse_source(sv, "top.sv", Options::default());
    let nl = lower_trees(&[tree], &["top".into()], &[], &LowerConfig::default()).unwrap_netlist();
    let meta = extract_svmeta(&nl);

    // Leaf role classification: `top.u_counter.valid` has leaf `valid` (1-bit) -> Control, NOT Counter!
    let valid_sig = meta.signals.iter().find(|s| s.path == "top.u_counter.valid").expect("top.u_counter.valid");
    assert_eq!(valid_sig.role, SignalRole::Control, "u_counter.valid must classify by leaf name, got {valid_sig:?}");

    // Undriven wire, X-constant, and uninitialized memory read must taint destination states!
    let sid_of = |suffix: &str| nl.states.iter().find(|s| s.name.ends_with(suffix)).expect(suffix).id.0;
    let reachable = &meta.taint_roots.reachable_latch_ids;
    assert!(reachable.contains(&sid_of(".dst_undrv")), "undriven wire must taint dst_undrv: {reachable:?}");
    assert!(reachable.contains(&sid_of(".dst_xconst")), "X constant must taint dst_xconst: {reachable:?}");
    assert!(
        reachable.contains(&sid_of(".dst_uninit_mem")),
        "uninitialized memory read must taint dst_uninit_mem: {reachable:?}"
    );

    // Heterogeneous generates must NOT be reported as symmetric, while homogeneous `g_homog` IS.
    assert!(
        !meta.symmetries.iter().any(|g| g.scope.contains("g_diff_width")),
        "mismatched-width generate slots must not emit symmetry hint: {:?}",
        meta.symmetries
    );
    assert!(
        !meta.symmetries.iter().any(|g| g.scope.contains("g_diff_init")),
        "mismatched-init generate slots must not emit symmetry hint: {:?}",
        meta.symmetries
    );
    assert!(
        meta.symmetries.iter().any(|g| g.scope.contains("g_homog") && g.count == 2),
        "homogeneous generate slots must still emit symmetry hint: {:?}",
        meta.symmetries
    );
}

#[test]
fn svmeta_checks_async_reset_monotonicity_and_full_taint_edges() {
    let sv = r#"
module m (
    input  logic       clk,
    input  logic       arst,
    input  logic       trig,
    input  logic [1:0] wa,
    input  logic [1:0] ra,
    output logic       y
);
    logic sticky_ok   = 1'b0;
    logic sticky_arst = 1'b0;
    logic uninit_rst;
    logic uninit_en;
    logic uninit_mem;
    logic dst_arst    = 1'b0;
    logic dst_lat;
    logic dst_mem     = 1'b0;
    logic [0:0] mem [0:3];

    always_ff @(posedge clk) begin
        sticky_ok <= sticky_ok | trig;
        uninit_rst <= trig;
        uninit_en  <= trig;
        uninit_mem <= trig;
        mem[wa]    <= uninit_mem;
        dst_mem    <= mem[ra];
    end

    always_ff @(posedge clk or posedge arst) begin
        if (arst) sticky_arst <= 1'b0;
        else      sticky_arst <= sticky_arst | trig;
    end

    always_ff @(posedge clk or posedge uninit_rst) begin
        if (uninit_rst) dst_arst <= 1'b1;
        else            dst_arst <= dst_arst;
    end

    always_latch begin
        if (uninit_en) dst_lat = 1'b1;
    end

    assign y = sticky_ok ^ sticky_arst ^ dst_arst ^ dst_lat ^ dst_mem;
endmodule
"#;

    let tree = parse_source(sv, "m.sv", Options::default());
    let nl = lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist();
    let meta = extract_svmeta(&nl);

    assert!(
        meta.phases.iter().any(|p| p.path.ends_with(".sticky_ok") && p.kind == PhaseKind::Monotone0To1),
        "expected Monotone0To1 on sticky_ok, got {:?}",
        meta.phases
    );
    assert!(
        !meta.phases.iter().any(|p| p.path.ends_with(".sticky_arst")),
        "async reset to 0 must disqualify sticky_arst from Monotone0To1: {:?}",
        meta.phases
    );

    let sid_of = |suffix: &str| nl.states.iter().find(|s| s.name.ends_with(suffix)).expect(suffix).id.0;
    let reachable = &meta.taint_roots.reachable_latch_ids;
    assert!(reachable.contains(&sid_of(".dst_arst")), "taint should reach dst_arst via async_reset: {reachable:?}");
    assert!(reachable.contains(&sid_of(".dst_lat")), "taint should reach dst_lat via latch_enable: {reachable:?}");
    assert!(
        reachable.contains(&sid_of(".dst_mem")),
        "taint should reach dst_mem via Memory write->read: {reachable:?}"
    );
}
