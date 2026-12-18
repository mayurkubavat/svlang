use std::sync::Arc;

use svlang::{
    btor2, build_sec_miter, encrypt_protect_envelope, AbstractionKind, Compilation, CrossingKind, Driver,
    DualRailConfig, LowerConfig, MemoryAbstractMode, MetastabilityConfig, ProtectEncoding, ProtectErrorHandling,
    ProtectRights, RetimingStateMap, SecComparisonMode, SecMiterConfig, StaticKeyStore, REDACTED_PROTECTED_DIAG,
};

#[test]
fn formal_abstraction_cutpoint_blackbox_and_soundness_manifest() {
    let src = r#"
module leaf_mul (
    input  logic [7:0] x,
    input  logic [7:0] y,
    output logic [7:0] p
);
    assign p = x * y;
endmodule

module top (
    input  logic       clk,
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] out_q
);
    logic [7:0] prod;
    logic [7:0] pipe_r;
    leaf_mul u_mul (.x(a), .y(b), .p(prod));
    always_ff @(posedge clk) begin
        pipe_r <= prod + 8'd1;
        out_q  <= pipe_r;
    end
endmodule
"#;

    let comp = Driver::new().add_source("abs_top.sv", src).compile().expect("compile");
    assert!(comp.diagnostics().is_empty(), "unexpected diagnostics: {:?}", comp.diagnostics());

    // Black-box `top.u_mul` at elaboration/lowering time and verify manifest + Btor2 inputs.
    let cfg = LowerConfig { black_box_instances: vec!["top.u_mul".into()], ..Default::default() };
    let mut nl = comp.lower_netlist(&cfg).unwrap_netlist();
    assert!(!nl.abstraction_manifest().is_empty(), "black-box instance must be recorded");
    assert!(nl.abstraction_manifest().is_sound_over_approximation());
    assert!(
        nl.abstraction_manifest().entries_by_kind(AbstractionKind::BlackBoxInstance).count() >= 1,
        "expected BlackBoxInstance entry in manifest"
    );
    nl.verify_abstraction_soundness().expect("black-box abstraction must be sound");

    // Apply a post-lowering cutpoint on internal register `top.pipe_r`.
    let cut_entry = nl.apply_cutpoint("top.pipe_r").expect("apply_cutpoint on register");
    assert_eq!(cut_entry.kind, AbstractionKind::CutPoint);
    assert_eq!(cut_entry.width, 8);
    assert!(cut_entry.sound_over_approx);
    nl.verify_abstraction_soundness().expect("cutpoint + black-box must remain sound");

    let model = btor2::write(&nl, &btor2::Options::default()).expect("btor2 write");
    assert!(
        model.abstraction_inputs.iter().any(|ai| ai.symbol.contains("pipe_r")),
        "expected cutpoint input in Btor2 abstraction_inputs: {:?}",
        model.abstraction_inputs
    );
    assert!(
        model.abstraction_inputs.iter().any(|ai| ai.symbol.contains("u_mul")),
        "expected black-box output input in Btor2 abstraction_inputs: {:?}",
        model.abstraction_inputs
    );

    // Negative tests: cannot cut a primary input or a nonexistent signal.
    assert!(nl.apply_cutpoint("a").is_err(), "cutting primary input must fail");
    assert!(nl.apply_cutpoint("top.does_not_exist").is_err(), "cutting missing signal must fail");

    // Soundness verifier must reject a corrupted/non-over-approximating entry.
    nl.abstractions.entries[0].sound_over_approx = false;
    assert!(nl.verify_abstraction_soundness().is_err(), "tampered soundness flag must be rejected");
}

#[test]
fn formal_abstraction_memory_unconstrained_and_consistent_rw() {
    let src = r#"
module mem_top (
    input  logic       clk,
    input  logic       we,
    input  logic [3:0] waddr,
    input  logic [7:0] wdata,
    input  logic [3:0] raddr,
    output logic [7:0] rdata
);
    logic [7:0] mem [0:15];
    always_ff @(posedge clk) begin
        if (we) mem[waddr] <= wdata;
    end
    assign rdata = mem[raddr];
endmodule
"#;

    let comp = Compilation::from_source("mem_top.sv", src);
    assert!(comp.diagnostics().is_empty(), "diags: {:?}", comp.diagnostics());
    let base_nl = comp.lower_netlist(&LowerConfig::default()).unwrap_netlist();
    assert_eq!(base_nl.memories.len(), 1);

    // Mode 1: UnconstrainedRead memory abstraction.
    let mut unc_nl = base_nl.clone();
    let unc_entry =
        unc_nl.abstract_memory("mem", MemoryAbstractMode::UnconstrainedRead).expect("unconstrained memory abstraction");
    assert_eq!(unc_entry.kind, AbstractionKind::MemoryAbstract(MemoryAbstractMode::UnconstrainedRead));
    assert!(unc_nl.memories.is_empty(), "abstracted memory must be removed");
    unc_nl.verify_abstraction_soundness().expect("unconstrained memory abstraction must be sound");
    let unc_btor = btor2::write(&unc_nl, &btor2::Options::default()).expect("btor2 unconstrained mem");
    assert!(!unc_btor.abstraction_inputs.is_empty(), "expected free read cutpoint in Btor2");

    // Mode 2: ConsistentReadWrite sound over-approximation with 2 tracked slots.
    let mut crw_nl = base_nl.clone();
    let crw_mode = MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 2 };
    let crw_entry = crw_nl.abstract_memory("mem_top.mem", crw_mode).expect("consistent-rw memory abstraction");
    assert_eq!(crw_entry.kind, AbstractionKind::MemoryAbstract(crw_mode));
    assert!(crw_nl.memories.is_empty());
    // 2 slots * (valid, addr, data) = 6 tracked state registers.
    assert_eq!(crw_nl.states.len(), 6, "expected 6 tracked slot state registers");
    crw_nl.verify_abstraction_soundness().expect("consistent-rw memory abstraction must be sound");
    let crw_btor = btor2::write(&crw_nl, &btor2::Options::default()).expect("btor2 consistent-rw mem");
    assert!(crw_btor.btor2.contains("_abs_slot0_valid"), "expected slot0 valid register in Btor2");
    assert!(crw_btor.btor2.contains("_abs_slot1_data"), "expected slot1 data register in Btor2");
    assert!(!crw_btor.abstraction_inputs.is_empty(), "expected free miss fallback cutpoint in Btor2");

    // Negative tests: zero tracked slots and unknown memory name fail cleanly.
    let mut bad_nl = base_nl;
    assert!(bad_nl.abstract_memory("mem", MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 0 }).is_err());
    assert!(bad_nl.abstract_memory("no_such_mem", MemoryAbstractMode::UnconstrainedRead).is_err());
}

#[test]
fn formal_multiclk_cdc_rdc_analysis_and_metastability_btor2() {
    let src = r#"
module cdc_rdc_top (
    input  logic       clk_a,
    input  logic       clk_b,
    input  logic       rst_a_n,
    input  logic       rst_b_n,
    input  logic       din,
    output logic       sync_out,
    output logic       rdc_out,
    output logic       same_dom_out
);
    logic src_a;
    logic sync1_b;
    logic sync2_b;
    logic same_a;
    logic rdc_src_a;
    logic rdc_dst_a;

    // Domain A (clk_a, rst_a_n)
    always_ff @(posedge clk_a or negedge rst_a_n) begin
        if (!rst_a_n) begin
            src_a     <= 1'b0;
            same_a    <= 1'b0;
            rdc_src_a <= 1'b0;
        end else begin
            src_a     <= din;
            same_a    <= src_a;
            rdc_src_a <= din;
        end
    end

    // Same clock clk_a, DIFFERENT async reset rst_b_n -> pure RDC crossing (rdc_src_a -> rdc_dst_a)
    always_ff @(posedge clk_a or negedge rst_b_n) begin
        if (!rst_b_n) rdc_dst_a <= 1'b0;
        else          rdc_dst_a <= rdc_src_a;
    end

    // Domain B (clk_b, rst_b_n): 2-FF synchronizer -> CDC + RDC crossing (src_a -> sync1_b)
    always_ff @(posedge clk_b or negedge rst_b_n) begin
        if (!rst_b_n) begin
            sync1_b <= 1'b0;
            sync2_b <= 1'b0;
        end else begin
            sync1_b <= src_a;
            sync2_b <= sync1_b;
        end
    end

    assign sync_out     = sync2_b;
    assign rdc_out      = rdc_dst_a;
    assign same_dom_out = same_a;
endmodule
"#;

    let comp = Compilation::from_source("cdc_rdc_top.sv", src);
    assert!(comp.diagnostics().is_empty(), "diags: {:?}", comp.diagnostics());
    let mut nl = comp.lower_netlist(&LowerConfig::default()).unwrap_netlist();

    let analysis = nl.analyze_clock_reset_domains();
    assert_eq!(analysis.clock_domains.len(), 2, "expected 2 clock domains (clk_a, clk_b)");
    assert_eq!(analysis.reset_domains.len(), 2, "expected 2 async reset domains (rst_a_n, rst_b_n)");
    assert_eq!(analysis.cdc_count(), 1, "expected 1 CDC crossing (src_a -> sync1_b)");
    assert_eq!(analysis.rdc_count(), 2, "expected 2 RDC crossings (src_a -> sync1_b and rdc_src_a -> rdc_dst_a)");

    let cdc_cross = analysis
        .crossings
        .iter()
        .find(|c| c.dst_name.ends_with("sync1_b"))
        .expect("missing CDC+RDC crossing to sync1_b");
    assert_eq!(cdc_cross.kind, CrossingKind::CdcAndRdc);
    assert!(cdc_cross.is_synchronized, "sync1_b -> sync2_b must be recognized as 2-FF synchronized");

    let rdc_cross = analysis
        .crossings
        .iter()
        .find(|c| c.dst_name.ends_with("rdc_dst_a"))
        .expect("missing pure RDC crossing to rdc_dst_a");
    assert_eq!(rdc_cross.kind, CrossingKind::Rdc);
    assert!(!rdc_cross.is_synchronized);

    // Emit Btor2 with automatic metastability_injection enabled via btor2::Options.
    let mut btor_opts = btor2::Options::default();
    btor_opts.clocks = vec![
        btor2::Clock { input: "clk_a".into(), half_period: 1, phase: 0 },
        btor2::Clock { input: "clk_b".into(), half_period: 2, phase: 0 },
    ];
    btor_opts.metastability_injection = true;
    let auto_model = btor2::write(&nl, &btor_opts).expect("multi-clock btor2 with auto metastability");
    assert!(auto_model.btor2.contains("._meta_sel_"), "expected non-deterministic metastability selector in Btor2");
    assert!(auto_model.btor2.contains("._meta_prev_"), "expected previous-value shadow register in Btor2");
    assert!(auto_model.notes.iter().any(|n| n.contains("metastability")), "expected note on injected muxes");

    // Direct netlist pass with exclusion waiver skips waived destination while injecting the other.
    let report = nl.inject_cdc_rdc_metastability(&MetastabilityConfig {
        inject_cdc: true,
        inject_rdc: true,
        exclude_states: vec!["rdc_dst_a".into()],
    });
    assert_eq!(report.injected.len(), 1, "waived rdc_dst_a must be skipped, leaving only sync1_b");
    assert!(report.injected[0].crossing.dst_name.ends_with("sync1_b"));
    assert!(report.injected[0].select_name.contains("._meta_sel_"));

    // Same-domain reader `same_a` must still read `src_a` directly without metastability mux.
    let src_a_out = nl.states.iter().find(|s| s.name.ends_with("src_a")).unwrap().out;
    let same_a_next = nl.states.iter().find(|s| s.name.ends_with("same_a")).unwrap().next;
    assert_eq!(same_a_next, src_a_out, "same-domain reader must remain clean");
}

#[test]
fn formal_sec_dual_rail_x_careset_and_strict_four_state_miter() {
    // Spec drives `8'hxx` when `en == 0` (don't-care), and `a + b` when `en == 1`.
    let spec_src = r#"
module alu_spec (
    input  logic       en,
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] y
);
    always_comb begin
        if (en) y = a + b;
        else    y = 8'hxx;
    end
endmodule
"#;

    // Refined implementation drives deterministic `8'd0` when `en == 0`, and `a + b` when `en == 1`.
    let impl_src = r#"
module alu_impl (
    input  logic       en,
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] y
);
    always_comb begin
        if (en) y = a + b;
        else    y = 8'd0;
    end
endmodule
"#;

    let lower_cfg = LowerConfig { allow_four_state_ops: true, ..Default::default() };
    let spec_nl = Compilation::from_source("spec.sv", spec_src).lower_netlist(&lower_cfg).unwrap_netlist();
    let impl_nl = Compilation::from_source("impl.sv", impl_src).lower_netlist(&lower_cfg).unwrap_netlist();

    // 1. X-as-don't-care care-set miter: spec X masks mismatch (`~spec$u & (impl$u | (spec$v ^ impl$v))`).
    let careset = build_sec_miter(
        &spec_nl,
        &impl_nl,
        &SecMiterConfig {
            mode: SecComparisonMode::XAsDontCare,
            dual_rail: DualRailConfig::default(),
            constrain_known_inputs: true,
            ..Default::default()
        },
    )
    .expect("build XAsDontCare miter");
    assert_eq!(careset.mode, SecComparisonMode::XAsDontCare);
    assert_eq!(careset.compared_outputs, vec!["y"]);
    assert!(careset.miter.values.iter().all(|v| !v.four_state), "miter must be pure 2-state");
    assert!(careset.miter.checks.iter().any(|c| c.label.as_deref() == Some("sec.eq_y")));
    assert!(careset.miter.checks.iter().any(|c| c.label.as_deref() == Some("sec.equiv")));
    assert!(
        careset.miter.checks.iter().any(|c| c.label.as_deref() == Some("sec.known_in_en")),
        "expected known-input assumption for en$u"
    );
    let careset_btor = btor2::write(&careset.miter, &btor2::Options::default()).expect("btor2 careset miter");
    assert!(careset_btor.btor2.contains("bad ") && careset_btor.btor2.contains("sec.equiv"));

    // 2. Strict 4-state dual-rail miter compares both `(v, u)` planes identically.
    let strict = build_sec_miter(
        &spec_nl,
        &impl_nl,
        &SecMiterConfig { mode: SecComparisonMode::StrictFourState, ..Default::default() },
    )
    .expect("build StrictFourState miter");
    assert_eq!(strict.mode, SecComparisonMode::StrictFourState);
    let strict_btor = btor2::write(&strict.miter, &btor2::Options::default()).expect("btor2 strict miter");
    assert!(strict_btor.btor2.contains("sec.eq_y"));
    assert_ne!(
        careset_btor.btor2, strict_btor.btor2,
        "XAsDontCare and StrictFourState miters must produce distinct comparison logic"
    );
}

#[test]
fn formal_sec_retiming_latency_alignment_and_state_correspondence() {
    let spec_src = r#"
module pipe_spec (
    input  logic       clk,
    input  logic [7:0] d,
    output logic [7:0] q
);
    logic [7:0] s0;
    always_ff @(posedge clk) begin
        s0 <= d + 8'd1;
    end
    assign q = s0;
endmodule
"#;

    let impl_src = r#"
module pipe_impl (
    input  logic       clk,
    input  logic [7:0] d,
    output logic [7:0] q
);
    logic [7:0] r_in;
    logic [7:0] r_out;
    always_ff @(posedge clk) begin
        r_in  <= d;
        r_out <= r_in + 8'd1;
    end
    assign q = r_out;
endmodule
"#;

    let spec_nl =
        Compilation::from_source("pipe_spec.sv", spec_src).lower_netlist(&LowerConfig::default()).unwrap_netlist();
    let impl_nl =
        Compilation::from_source("pipe_impl.sv", impl_src).lower_netlist(&LowerConfig::default()).unwrap_netlist();

    let cfg = SecMiterConfig {
        mode: SecComparisonMode::XAsDontCare,
        impl_latency_offset: 1,
        clock_input: Some("clk".into()),
        state_correspondence: vec![RetimingStateMap {
            spec_state: "pipe_spec.s0".into(),
            impl_state: "pipe_impl.r_out".into(),
            latency_offset: 1,
            across_retiming_boundary: true,
        }],
        ..Default::default()
    };

    let res = build_sec_miter(&spec_nl, &impl_nl, &cfg).expect("build retimed SEC miter");
    assert_eq!(res.warmup_cycles, 1);
    assert_eq!(res.state_map.len(), 1);
    assert!(res.state_map[0].across_retiming_boundary);
    assert_eq!(res.state_map[0].latency_offset, 1);
    assert!(res.miter.states.iter().any(|s| s.name == "sec._warmup_0"), "expected warmup gate state register");
    assert!(
        res.miter.states.iter().any(|s| s.name.starts_with("sec._delay_spec_q_")),
        "expected spec output delay alignment register"
    );
    let btor = btor2::write(&res.miter, &btor2::Options::default()).expect("btor2 retimed miter");
    assert!(btor.btor2.contains("sec._warmup_0"));
    assert!(btor.btor2.contains("sec.equiv"));

    // Negative tests: mismatched output widths and missing clock for latency offset.
    let bad_width_src = r#"
module pipe_bad (
    input  logic       clk,
    input  logic [7:0] d,
    output logic [3:0] q
);
    always_ff @(posedge clk) q <= d[3:0];
endmodule
"#;
    let bad_nl =
        Compilation::from_source("pipe_bad.sv", bad_width_src).lower_netlist(&LowerConfig::default()).unwrap_netlist();
    assert!(build_sec_miter(&spec_nl, &bad_nl, &SecMiterConfig::default()).is_err());

    let comb_src = "module c(input logic [7:0] a, output logic [7:0] y); assign y = a; endmodule\n";
    let comb_nl = Compilation::from_source("c.sv", comb_src).lower_netlist(&LowerConfig::default()).unwrap_netlist();
    assert!(
        build_sec_miter(&comb_nl, &comb_nl, &SecMiterConfig { impl_latency_offset: 2, ..Default::default() }).is_err(),
        "latency offset without clock must fail cleanly"
    );
}

#[test]
fn ip_1735_mem_decrypt_aes_and_xor_cbc_with_rights_and_zero_leak() {
    let aes_key: Vec<u8> = (0u8..16u8).map(|i| i.wrapping_mul(11).wrapping_add(3)).collect();
    let xor_key: Vec<u8> = b"svlang-ip-session-key-v2".to_vec();
    let iv: [u8; 16] = [0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f];

    let secret_rtl = r#"
module secret_core (
    input  logic       clk,
    input  logic [7:0] din,
    output logic [7:0] dout
);
    logic [7:0] secret_internal_wire_77;
    assign secret_internal_wire_77 = din ^ 8'hA5;
    always_ff @(posedge clk) dout <= secret_internal_wire_77;
endmodule
"#;

    let rights_locked = ProtectRights {
        error_handling: ProtectErrorHandling::Redacted,
        debug_allowed: false,
        viewports: vec![("dout".into(), "read".into())],
        decrypt_license: Some("ip_crypto_feat".into()),
    };
    let aes_envelope = encrypt_protect_envelope(
        "acme_ip",
        "k_aes_128",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &aes_key,
        &iv,
        &rights_locked,
        secret_rtl,
    )
    .expect("encrypt aes128-cbc envelope");

    let xor_envelope = encrypt_protect_envelope(
        "acme_ip",
        "k_xor_raw",
        "xor-cbc",
        ProtectEncoding::Raw,
        &xor_key,
        &iv,
        &ProtectRights::default(),
        secret_rtl,
    )
    .expect("encrypt xor-cbc raw envelope");

    let key_store = Arc::new(
        StaticKeyStore::new()
            .with_key("acme_ip", "k_aes_128", aes_key.clone())
            .with_key("acme_ip", "k_xor_raw", xor_key.clone())
            .with_licenses(["ip_crypto_feat"]),
    );

    // 1. Positive AES-128-CBC + Base64 in-memory decryption: compiles, elaborates, lowers, and
    // NEVER inserts decrypted plaintext into `Tree::sources`.
    let comp_aes = Driver::new()
        .protect_key_store(key_store.clone())
        .add_source("secret_aes.sv", &aes_envelope)
        .compile()
        .expect("compile AES protected IP");
    assert!(comp_aes.diagnostics().is_empty(), "diags: {:?}", comp_aes.diagnostics());
    assert_eq!(comp_aes.trees()[0].protected_regions.len(), 1);
    let reg = &comp_aes.trees()[0].protected_regions[0];
    assert!(reg.decrypted);
    assert!(reg.rights.has_viewport("dout", "read"));
    assert!(!reg.rights.has_viewport("secret_internal_wire_77", "read"));
    assert!(
        comp_aes.trees()[0].sources.iter().all(|s| !s.contains("secret_internal_wire_77")),
        "decrypted plaintext must NEVER appear in Tree::sources"
    );
    let nl = comp_aes.lower_netlist(&LowerConfig::default()).unwrap_netlist();
    assert_eq!(nl.top, "secret_core");
    assert_eq!(nl.states.len(), 1);

    // 2. Positive XOR-CBC + Raw in-memory decryption.
    let comp_xor = Driver::new()
        .protect_key_store(key_store.clone())
        .add_source("secret_xor.sv", &xor_envelope)
        .compile()
        .expect("compile XOR-CBC protected IP");
    assert!(comp_xor.diagnostics().is_empty(), "diags: {:?}", comp_xor.diagnostics());
    assert_eq!(comp_xor.lower_netlist(&LowerConfig::default()).unwrap_netlist().top, "secret_core");

    // 3. Negative license check: missing `ip_crypto_feat` blocks decryption with redacted diagnostic.
    let unlicensed_store = Arc::new(
        StaticKeyStore::new().with_key("acme_ip", "k_aes_128", aes_key.clone()).with_licenses(["other_feature"]),
    );
    let comp_unlic = Driver::new()
        .protect_key_store(unlicensed_store)
        .add_source("unlicensed.sv", &aes_envelope)
        .compile()
        .expect("compile");
    let unlic_diags = comp_unlic.diagnostics();
    assert!(!unlic_diags.is_empty(), "missing license must produce diagnostic");
    assert!(
        unlic_diags.iter().all(|d| d.message == REDACTED_PROTECTED_DIAG),
        "license denial under redacted rights must not leak internal license details: {unlic_diags:?}"
    );
    assert!(!comp_unlic.trees()[0].protected_regions[0].decrypted);

    // 4. Negative zero-leak diagnostic test: syntax + semantic errors inside protected IP MUST NOT
    // leak internal signal names (`secret_internal_key_reg_42`) or source text.
    let buggy_secret_rtl = r#"
module secret_bug (
    input  logic clk,
    output logic q
);
    assign q = secret_internal_key_reg_42 + undeclared_secret_net_99;
endmodule
"#;
    let buggy_env = encrypt_protect_envelope(
        "acme_ip",
        "k_aes_128",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &aes_key,
        &iv,
        &rights_locked,
        buggy_secret_rtl,
    )
    .expect("encrypt buggy rtl");

    let comp_bug = Driver::new()
        .protect_key_store(key_store.clone())
        .add_source("buggy_ip.sv", &buggy_env)
        .compile()
        .expect("compile buggy IP");
    let bug_diags = comp_bug.diagnostics();
    assert!(!bug_diags.is_empty(), "expected semantic errors inside buggy protected IP");
    for d in &bug_diags {
        assert_eq!(d.message, REDACTED_PROTECTED_DIAG, "diagnostic leaked internal message: {d}");
        assert_eq!(d.column, 0, "redacted diagnostic must not leak internal column offset: {d}");
        assert!(!d.message.contains("secret_internal_key_reg_42"));
        assert!(!d.message.contains("undeclared_secret_net_99"));
    }

    // 5. Explicit debug + plain error_handling rights disclose diagnostic details.
    let rights_plain = ProtectRights {
        error_handling: ProtectErrorHandling::Plain,
        debug_allowed: true,
        viewports: Vec::new(),
        decrypt_license: None,
    };
    let plain_env = encrypt_protect_envelope(
        "acme_ip",
        "k_aes_128",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &aes_key,
        &iv,
        &rights_plain,
        buggy_secret_rtl,
    )
    .expect("encrypt plain-rights rtl");
    let comp_plain = Driver::new()
        .protect_key_store(key_store)
        .add_source("plain_ip.sv", &plain_env)
        .compile()
        .expect("compile plain-rights IP");
    let plain_diags = comp_plain.diagnostics();
    assert!(
        plain_diags.iter().any(|d| d.message.contains("secret_internal_key_reg_42")),
        "plain+debug rights should disclose diagnostic detail: {plain_diags:?}"
    );
}
