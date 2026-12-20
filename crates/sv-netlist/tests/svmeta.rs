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

    // Deterministic svmeta/v1 JSON export.
    let json = meta.to_json();
    assert!(json.contains("\"schema\": \"svmeta/v1\""));
    assert!(json.contains("\"top\": \"fifo_ctrl\""));
    assert!(json.contains("\"relational_preds\":"));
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
