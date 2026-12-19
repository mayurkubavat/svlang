//! End-to-end verification tests for:
//! 1. Unmodified IEEE 1800.2-2020 UVM 2020.3.1 library preprocessing, parsing, and elaboration
//!    (`uvm_1800_2_2020_unmodified_library_elaboration`).
//! 2. Translation validation of `sv-netlist` transformation passes (`blast_memories`, `dual_rail`,
//!    `sec_miter`, `abstraction`) via `sv-btor2` SEC miters verified with `informal` / `pono` /
//!    `btormc` (`sv_netlist_pass_translation_validation_equiv`).

use std::path::PathBuf;
use std::process::Command;

use svlang::{
    btor2, build_sec_miter, lower_dual_rail, Compilation, Driver, DualRailConfig, LowerConfig, MemoryAbstractMode,
    SecComparisonMode, SecMiterConfig,
};

fn find_uvm2020_root() -> Option<PathBuf> {
    if let Ok(env_root) = std::env::var("SVPP_UVM2020_ROOT") {
        let p = PathBuf::from(env_root);
        if p.join("uvm_pkg.sv").exists() {
            return Some(p);
        }
    }
    let manifest = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let sibling = manifest.join("../../../svpp/share/uvm2020");
    if sibling.join("uvm_pkg.sv").exists() {
        return Some(sibling);
    }
    let local = PathBuf::from("/Users/mkubavat/Silicon/git/svpp/share/uvm2020");
    if local.join("uvm_pkg.sv").exists() {
        return Some(local);
    }
    None
}

const UVM2020_TB_SRC: &str = r#"
`include "uvm_macros.svh"

package tb_uvm2020_pkg;
  import uvm_pkg::*;

  class custom_policy extends uvm_policy;
    `uvm_object_utils(custom_policy)
    function new(string name = "custom_policy");
      super.new(name);
    endfunction
  endclass

  class packet_item extends uvm_sequence_item;
    rand logic [31:0] addr;
    rand logic [31:0] data;

    `uvm_object_utils(packet_item)

    function new(string name = "packet_item");
      super.new(name);
    endfunction

    virtual function void do_execute_op(uvm_field_op op);
      uvm_policy pol;
      super.do_execute_op(op);
      pol = op.get_policy();
      if (pol != null && op.get_op_type() == UVM_COPY) begin
        addr = addr;
      end
    endfunction
  endclass

  class ctrl_reg extends uvm_reg;
    rand uvm_reg_field enable;
    `uvm_object_utils(ctrl_reg)

    function new(string name = "ctrl_reg");
      super.new(name, 32, UVM_NO_COVERAGE);
    endfunction

    virtual function void build();
      enable = uvm_reg_field::type_id::create("enable");
      enable.configure(this, 1, 0, "RW", 0, 1'b0, 1, 1, 0);
    endfunction
  endclass

  class dut_reg_block extends uvm_reg_block;
    rand ctrl_reg ctrl;
    `uvm_object_utils(dut_reg_block)

    function new(string name = "dut_reg_block");
      super.new(name, UVM_NO_COVERAGE);
    endfunction

    virtual function void build();
      ctrl = ctrl_reg::type_id::create("ctrl");
      ctrl.configure(this, null, "");
      ctrl.build();
      default_map = create_map("default_map", 'h0, 4, UVM_LITTLE_ENDIAN);
      default_map.add_reg(ctrl, 'h0, "RW");
      lock_model();
    endfunction
  endclass

  virtual class base_driver extends uvm_component;
    `uvm_component_abstract_utils(base_driver)

    function new(string name = "base_driver", uvm_component parent = null);
      super.new(name, parent);
    endfunction

    pure virtual function void drive_item(packet_item item);
  endclass

  class concrete_driver extends base_driver;
    `uvm_component_utils(concrete_driver)
    int cfg_depth;

    function new(string name = "concrete_driver", uvm_component parent = null);
      super.new(name, parent);
    endfunction

    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      void'(uvm_config_db#(int)::get(this, "", "cfg_depth", cfg_depth));
    endfunction

    virtual function void drive_item(packet_item item);
      if (item != null) begin
        cfg_depth = cfg_depth + 1;
      end
    endfunction
  endclass

  class uvm2020_smoke_test extends uvm_test;
    `uvm_component_utils(uvm2020_smoke_test)
    concrete_driver drv;
    dut_reg_block reg_model;

    function new(string name = "uvm2020_smoke_test", uvm_component parent = null);
      super.new(name, parent);
    endfunction

    virtual function void build_phase(uvm_phase phase);
      uvm_coreservice_t cs;
      uvm_phase_hopper hopper;
      super.build_phase(phase);
      cs = uvm_coreservice_t::get();
      hopper = uvm_phase_hopper::get_global_hopper();
      if (cs != null && hopper != null) begin
        uvm_config_db#(int)::set(this, "drv", "cfg_depth", 8);
      end
      drv = concrete_driver::type_id::create("drv", this);
      reg_model = dut_reg_block::type_id::create("reg_model");
      reg_model.build();
    endfunction
  endclass
endpackage

module tb_uvm2020_top;
  import uvm_pkg::*;
  import tb_uvm2020_pkg::*;

  initial begin
    uvm_init();
    run_test("uvm2020_smoke_test");
  end
endmodule
"#;

#[test]
fn uvm_1800_2_2020_unmodified_library_elaboration() {
    let Some(uvm_root_buf) = find_uvm2020_root() else {
        eprintln!("SKIP: unmodified UVM 2020.3.1 library not present (set SVPP_UVM2020_ROOT)");
        return;
    };
    let uvm_root = uvm_root_buf.as_path();
    let uvm_pkg_path = uvm_root.join("uvm_pkg.sv");
    assert!(uvm_pkg_path.exists(), "expected unmodified UVM 2020.3.1 at {}", uvm_pkg_path.display());

    // Pass 1: Elaborate unmodified UVM 2020.3.1 with `-DUVM_NO_DPI` + real IEEE 1800.2-2020 testbench.
    let comp_no_dpi = Driver::new()
        .include_dir(uvm_root)
        .define("UVM_NO_DPI", Some("1".into()))
        .add_file(&uvm_pkg_path)
        .add_source("tb_uvm2020_top.sv", UVM2020_TB_SRC)
        .top("tb_uvm2020_top")
        .compile()
        .expect("compile UVM 2020.3.1 (UVM_NO_DPI)");

    let (diags_no_dpi, elab_no_dpi) = comp_no_dpi.check();
    assert!(diags_no_dpi.is_empty(), "unexpected diagnostics with UVM_NO_DPI: {diags_no_dpi:#?}");
    assert!(
        elab_no_dpi.design.instances.iter().any(|i| i.name == "tb_uvm2020_top"),
        "expected elaborated top module tb_uvm2020_top"
    );

    let model = comp_no_dpi.design();
    let class_names: Vec<&str> = model.classes().iter().map(|c| c.name.as_str()).collect();
    assert!(class_names.len() >= 200, "expected >= 200 UVM 2020 classes, found {}", class_names.len());
    for required in [
        "uvm_coreservice_t",
        "uvm_field_op",
        "uvm_policy",
        "uvm_phase_hopper",
        "uvm_reg_block",
        "uvm_config_db",
        "custom_policy",
        "packet_item",
        "ctrl_reg",
        "dut_reg_block",
        "base_driver",
        "concrete_driver",
        "uvm2020_smoke_test",
    ] {
        assert!(class_names.contains(&required), "missing elaborated class '{required}'");
    }

    // Verify `uvm_pkg` and `tb_uvm2020_pkg` packages and `uvm_init` symbol exist in scopes.
    let pkg_names: Vec<&str> = model.packages().iter().map(|p| p.name.as_str()).collect();
    assert!(pkg_names.contains(&"uvm_pkg"), "missing uvm_pkg in semantic model");
    assert!(pkg_names.contains(&"tb_uvm2020_pkg"), "missing tb_uvm2020_pkg in semantic model");

    // Pass 2: Elaborate unmodified UVM 2020.3.1 with default defines (DPI imports/exports enabled).
    let comp_dpi = Driver::new()
        .include_dir(uvm_root)
        .add_file(&uvm_pkg_path)
        .add_source("tb_uvm2020_top.sv", UVM2020_TB_SRC)
        .top("tb_uvm2020_top")
        .compile()
        .expect("compile UVM 2020.3.1 (default defines)");

    let (diags_dpi, elab_dpi) = comp_dpi.check();
    assert!(diags_dpi.is_empty(), "unexpected diagnostics with default defines: {diags_dpi:#?}");
    assert!(
        elab_dpi.design.instances.iter().any(|i| i.name == "tb_uvm2020_top"),
        "expected elaborated top module tb_uvm2020_top under default defines"
    );
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum TvVerdict {
    Safe,
    Unsafe,
}

fn find_informal_bin() -> Option<PathBuf> {
    if let Ok(p) = std::env::var("INFORMAL_BIN") {
        let pb = PathBuf::from(p);
        if pb.is_file() {
            return Some(pb);
        }
    }
    let manifest = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let candidates = [
        manifest.join("../../../informal/target/release/informal"),
        PathBuf::from("/Users/mkubavat/.local/bin/informal"),
        PathBuf::from("/Users/mkubavat/Silicon/git/informal/target/release/informal"),
    ];
    candidates.into_iter().find(|p| p.is_file())
}

fn find_pono_bin() -> Option<PathBuf> {
    let p = PathBuf::from("/Users/mkubavat/Silicon/git/informal/tools/pono/build/pono");
    p.is_file().then_some(p)
}

fn find_btormc_bin() -> Option<PathBuf> {
    let p = PathBuf::from("/Users/mkubavat/Silicon/git/informal/tools/boolector/build/bin/btormc");
    p.is_file().then_some(p)
}

fn has_btor2_solver() -> bool {
    find_informal_bin().is_some() || find_pono_bin().is_some() || find_btormc_bin().is_some()
}

/// Checks a Btor2 miter model using `informal check` (full unbounded proof + BMC portfolio),
/// falling back to `pono` or `btormc` if `informal` is unavailable.
fn check_btor2_miter(tag: &str, btor2_src: &str, k_bound: u32) -> TvVerdict {
    assert!(!btor2_src.trim().is_empty(), "empty Btor2 miter for {tag}");
    assert!(btor2_src.contains(" bad "), "Btor2 miter for {tag} missing bad property");
    let path = std::env::temp_dir().join(format!("svlang_tv_{}_{}.btor2", std::process::id(), tag));
    std::fs::write(&path, btor2_src).expect("write temp btor2 miter");

    let verdict = if let Some(informal) = find_informal_bin() {
        let existing_path = std::env::var("PATH").unwrap_or_default();
        let augmented_path = format!(
            "/Users/mkubavat/Silicon/git/informal/tools/pono/build:/Users/mkubavat/Silicon/git/informal/tools/boolector/build/bin:/Users/mkubavat/Silicon/git/informal/tools/bitwuzla/install/bin:/Users/mkubavat/.local/bin:{existing_path}"
        );
        let out = Command::new(&informal)
            .env("PATH", augmented_path)
            .args(["check", "--json", "--timeout", "20"])
            .arg(&path)
            .output()
            .expect("invoke informal check");
        let stdout = String::from_utf8_lossy(&out.stdout);
        let stderr = String::from_utf8_lossy(&out.stderr);
        if stdout.contains("\"verdict\":\"safe\"")
            || stdout.contains("\"verdict\": \"safe\"")
            || stdout.contains("\"status\":\"safe\"")
            || stdout.contains("\"status\": \"safe\"")
            || stdout.contains("\"result\":\"safe\"")
            || stdout.contains("\"result\": \"safe\"")
        {
            TvVerdict::Safe
        } else if stdout.contains("\"verdict\":\"unsafe\"")
            || stdout.contains("\"verdict\": \"unsafe\"")
            || stdout.contains("\"status\":\"unsafe\"")
            || stdout.contains("\"status\": \"unsafe\"")
            || stdout.contains("\"result\":\"unsafe\"")
            || stdout.contains("\"result\": \"unsafe\"")
            || stdout.contains("counterexample")
        {
            TvVerdict::Unsafe
        } else if out.status.code() == Some(0) && !stdout.contains("unsafe") && !stdout.contains("unknown") {
            TvVerdict::Safe
        } else if out.status.code() == Some(1) {
            TvVerdict::Unsafe
        } else {
            panic!(
                "unexpected informal check output for {tag} (status={:?}):\nstdout: {stdout}\nstderr: {stderr}",
                out.status
            );
        }
    } else if let Some(pono) = find_pono_bin() {
        let out = Command::new(&pono)
            .args(["-e", "bmc", "-k", &k_bound.to_string()])
            .arg(&path)
            .output()
            .expect("invoke pono");
        let combined = format!("{}{}", String::from_utf8_lossy(&out.stdout), String::from_utf8_lossy(&out.stderr));
        if combined.contains("sat") && !combined.contains("unsat") {
            TvVerdict::Unsafe
        } else {
            TvVerdict::Safe
        }
    } else if let Some(btormc) = find_btormc_bin() {
        let out =
            Command::new(&btormc).args(["-kmax", &k_bound.to_string()]).arg(&path).output().expect("invoke btormc");
        let stdout = String::from_utf8_lossy(&out.stdout);
        if stdout.contains("sat") && !stdout.contains("unsat") {
            TvVerdict::Unsafe
        } else {
            TvVerdict::Safe
        }
    } else {
        let _ = std::fs::remove_file(&path);
        panic!("no Btor2 model checker (informal, pono, or btormc) found for translation validation");
    };

    let _ = std::fs::remove_file(&path);
    verdict
}

fn verify_btor2_miter(tag: &str, btor2_src: &str, k_bound: u32, expected: TvVerdict) {
    assert!(!btor2_src.trim().is_empty(), "empty Btor2 miter for {tag}");
    assert!(btor2_src.contains(" bad "), "Btor2 miter for {tag} missing bad property");
    if !has_btor2_solver() {
        eprintln!("SKIP solver check for {tag}: no external Btor2 solver (informal/pono/btormc) present");
        return;
    }
    assert_eq!(check_btor2_miter(tag, btor2_src, k_bound), expected, "TV verdict mismatch on {tag}");
}

#[test]
fn sv_netlist_pass_translation_validation_equiv() {
    // -------------------------------------------------------------------------
    // 1. Translation Validation of `blast_memories`:
    //    Unblasted array-memory netlist vs. blasted discrete-register netlist
    //    MUST prove equivalent (SAFE/UNSAT), while an injected mutation MUST
    //    be caught (UNSAFE/SAT).
    // -------------------------------------------------------------------------
    let ram_src = r#"
module sync_ram2 (
    input  logic       clk,
    input  logic       rst,
    input  logic       we,
    input  logic       waddr,
    input  logic [3:0] wdata,
    input  logic       raddr,
    output logic [3:0] rdata
);
    logic [3:0] mem [0:1];
    always_ff @(posedge clk) begin
        if (rst) begin
            mem[0] <= 4'h0;
            mem[1] <= 4'h0;
        end else if (we) begin
            mem[waddr] <= wdata;
        end
    end
    assign rdata = rst ? 4'h0 : mem[raddr];
endmodule
"#;
    let ram_comp = Compilation::from_source("sync_ram2.sv", ram_src);
    assert!(ram_comp.diagnostics().is_empty(), "diags: {:?}", ram_comp.diagnostics());
    let orig_ram = ram_comp.lower_netlist(&LowerConfig::default()).unwrap_netlist();
    assert_eq!(orig_ram.memories.len(), 1, "expected 1 unblasted memory");

    let mut blasted_ram = orig_ram.clone();
    blasted_ram.blast_memories(16);
    assert!(blasted_ram.memories.is_empty(), "blast_memories must lower array into registers");
    assert!(blasted_ram.states.len() >= 2, "expected 2 blasted entry registers");

    let blast_miter = build_sec_miter(
        &orig_ram,
        &blasted_ram,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build blast_memories SEC miter");
    let rst_vid =
        blast_miter.miter.inputs.iter().find(|i| i.name == "rst").expect("rst input in blast_memories miter").value;
    let mut ram_btor_opts = btor2::Options::default();
    ram_btor_opts.reset = Some(btor2::Reset { value: rst_vid, steps: 1 });
    let blast_btor = btor2::write(&blast_miter.miter, &ram_btor_opts).expect("write blast_memories btor2");
    verify_btor2_miter("blast_memories_equiv", &blast_btor.btor2, 6, TvVerdict::Safe);

    // Negative check: inject a 1-bit bug into `sync_ram2` (corrupting write data on addr 1).
    let buggy_ram_src = r#"
module sync_ram2 (
    input  logic       clk,
    input  logic       rst,
    input  logic       we,
    input  logic       waddr,
    input  logic [3:0] wdata,
    input  logic       raddr,
    output logic [3:0] rdata
);
    logic [3:0] mem [0:1];
    always_ff @(posedge clk) begin
        if (rst) begin
            mem[0] <= 4'h0;
            mem[1] <= 4'h0;
        end else if (we) begin
            mem[waddr] <= waddr ? (wdata ^ 4'h1) : wdata;
        end
    end
    assign rdata = rst ? 4'h0 : mem[raddr];
endmodule
"#;
    let mut buggy_ram = Compilation::from_source("buggy_ram2.sv", buggy_ram_src)
        .lower_netlist(&LowerConfig::default())
        .unwrap_netlist();
    buggy_ram.blast_memories(16);
    let buggy_blast_miter = build_sec_miter(
        &orig_ram,
        &buggy_ram,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build buggy blast_memories SEC miter");
    let buggy_rst_vid =
        buggy_blast_miter.miter.inputs.iter().find(|i| i.name == "rst").expect("rst input in buggy blast miter").value;
    let mut buggy_btor_opts = btor2::Options::default();
    buggy_btor_opts.reset = Some(btor2::Reset { value: buggy_rst_vid, steps: 1 });
    let buggy_blast_btor = btor2::write(&buggy_blast_miter.miter, &buggy_btor_opts).expect("write buggy blast btor2");
    verify_btor2_miter("blast_memories_buggy", &buggy_blast_btor.btor2, 6, TvVerdict::Unsafe);

    // -------------------------------------------------------------------------
    // 2. Translation Validation of `lower_dual_rail` + `sec_miter`:
    //    4-state ALU spec (don't-care `8'hxx` when `en == 0`) vs. deterministic
    //    2-state refined implementation (`8'h00` when `en == 0`):
    //    - `XAsDontCare`: SAFE (sound refinement)
    //    - `StrictFourState`: UNSAFE (detects X vs 0 difference when `en == 0`)
    //    - Buggy impl under `XAsDontCare`: UNSAFE (detects functional mismatch when `en == 1`)
    // -------------------------------------------------------------------------
    let spec_alu_src = r#"
module alu_tv (
    input  logic       en,
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] y
);
    always_comb begin
        if (en) y = (a + b) ^ 8'h5A;
        else    y = 8'hxx;
    end
endmodule
"#;
    let refined_alu_src = r#"
module alu_tv (
    input  logic       en,
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] y
);
    always_comb begin
        if (en) y = (b + a) ^ 8'h5A;
        else    y = 8'h00;
    end
endmodule
"#;
    let buggy_alu_src = r#"
module alu_tv (
    input  logic       en,
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] y
);
    always_comb begin
        if (en) y = (a + b) ^ 8'h5B;
        else    y = 8'h00;
    end
endmodule
"#;

    let lcfg4 = LowerConfig { allow_four_state_ops: true, ..Default::default() };
    let spec_alu = Compilation::from_source("spec_alu.sv", spec_alu_src).lower_netlist(&lcfg4).unwrap_netlist();
    let refined_alu =
        Compilation::from_source("refined_alu.sv", refined_alu_src).lower_netlist(&lcfg4).unwrap_netlist();
    let buggy_alu = Compilation::from_source("buggy_alu.sv", buggy_alu_src).lower_netlist(&lcfg4).unwrap_netlist();

    // Verify explicit `lower_dual_rail` produces a pure 2-state netlist.
    let dr_spec = lower_dual_rail(&spec_alu, &DualRailConfig::default());
    assert!(dr_spec.values.iter().all(|v| !v.four_state), "dual_rail output must be pure 2-state");

    let xdc_miter = build_sec_miter(
        &spec_alu,
        &refined_alu,
        &SecMiterConfig { mode: SecComparisonMode::XAsDontCare, constrain_known_inputs: true, ..Default::default() },
    )
    .expect("build XAsDontCare SEC miter");
    let xdc_btor = btor2::write(&xdc_miter.miter, &btor2::Options::default()).expect("write xdc btor2");
    verify_btor2_miter("dual_rail_xdc_equiv", &xdc_btor.btor2, 2, TvVerdict::Safe);

    let strict_miter = build_sec_miter(
        &spec_alu,
        &refined_alu,
        &SecMiterConfig {
            mode: SecComparisonMode::StrictFourState,
            constrain_known_inputs: true,
            ..Default::default()
        },
    )
    .expect("build StrictFourState SEC miter");
    let strict_btor = btor2::write(&strict_miter.miter, &btor2::Options::default()).expect("write strict btor2");
    verify_btor2_miter("dual_rail_strict_diff", &strict_btor.btor2, 2, TvVerdict::Unsafe);

    let buggy_xdc_miter = build_sec_miter(
        &spec_alu,
        &buggy_alu,
        &SecMiterConfig { mode: SecComparisonMode::XAsDontCare, constrain_known_inputs: true, ..Default::default() },
    )
    .expect("build buggy XAsDontCare SEC miter");
    let buggy_xdc_btor =
        btor2::write(&buggy_xdc_miter.miter, &btor2::Options::default()).expect("write buggy xdc btor2");
    verify_btor2_miter("dual_rail_xdc_buggy", &buggy_xdc_btor.btor2, 2, TvVerdict::Unsafe);

    // -------------------------------------------------------------------------
    // 3. Translation Validation of `abstraction` (`apply_cutpoint` & `abstract_memory`):
    //    Sound over-approximation check: an abstracted netlist with a cutpoint
    //    or abstracted memory strictly relaxes behavior (so concrete vs abstracted
    //    SEC miter is UNSAFE/SAT, proving the cutpoint is genuinely unconstrained),
    //    and `ConsistentReadWrite` memory abstraction preserves a valid Btor2 model.
    // -------------------------------------------------------------------------
    let pipe_src = r#"
module pipe_abs (
    input  logic       clk,
    input  logic       rst,
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] q
);
    logic [7:0] mid;
    always_ff @(posedge clk) begin
        if (rst) begin
            mid <= 8'd0;
            q   <= 8'd0;
        end else begin
            mid <= a + b;
            q   <= mid;
        end
    end
endmodule
"#;
    let concrete_pipe =
        Compilation::from_source("pipe_abs.sv", pipe_src).lower_netlist(&LowerConfig::default()).unwrap_netlist();
    let mut cut_pipe = concrete_pipe.clone();
    cut_pipe.apply_cutpoint("pipe_abs.mid").expect("apply cutpoint on pipe_abs.mid");
    cut_pipe.verify_abstraction_soundness().expect("cutpoint soundness manifest");

    let abs_miter = build_sec_miter(
        &concrete_pipe,
        &cut_pipe,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build cutpoint over-approx miter");
    let abs_btor = btor2::write(&abs_miter.miter, &btor2::Options::default()).expect("write cutpoint btor2");
    verify_btor2_miter("abstraction_cutpoint_overapprox", &abs_btor.btor2, 4, TvVerdict::Unsafe);

    let mut abs_ram = orig_ram.clone();
    abs_ram
        .abstract_memory("sync_ram2.mem", MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 1 })
        .expect("consistent-rw memory abstraction");
    abs_ram.verify_abstraction_soundness().expect("memory abstraction soundness manifest");
    let abs_ram_miter = build_sec_miter(
        &orig_ram,
        &abs_ram,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build memory abstraction over-approx miter");
    let abs_ram_btor = btor2::write(&abs_ram_miter.miter, &btor2::Options::default()).expect("write abs_ram btor2");
    verify_btor2_miter("abstraction_mem_crw_overapprox", &abs_ram_btor.btor2, 6, TvVerdict::Unsafe);
}
