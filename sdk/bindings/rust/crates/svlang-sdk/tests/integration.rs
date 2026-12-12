use core::ffi::c_void;
use std::fs;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use svlang_sdk::{
    abi_version, analysis_flags, capabilities, inspect_svdb_json, sys, AtomicChange, Durability, Graph, GraphView,
    Host, PluginDescriptor, Registry, SdkError,
};

const MULTI_DOMAIN_SV: &str = r#"
module sub_a(
  input  logic [7:0] in_a,
  output logic [7:0] out_a
);
  assign out_a = in_a;
endmodule

module sub_b(
  input  logic [7:0] in_b,
  output logic [7:0] out_b
);
  assign out_b = ~in_b;
endmodule

module top(
  input  logic [7:0] a,
  output logic [7:0] y
);
  logic [7:0] mid;
  sub_a u_a(.in_a(a), .out_a(mid));
  sub_b u_b(.in_b(mid), .out_b(y));
endmodule
"#;

const MULTI_DOMAIN_UPF: &str = r#"
upf_version 3.1
create_power_domain PD_TOP -include_scope
create_power_domain PD_A -elements {u_a}
create_power_domain PD_B -elements {u_b}
set_isolation iso_a -domain PD_A -clamp_value 0 -isolation_signal iso_en
"#;

const MULTI_DOMAIN_SC: &str = r#"
SC_MODULE(DmaEngine) {
  sc_in<bool> clk;
  tlm::tlm_initiator_socket<64> dma_m;
  tlm::tlm_target_socket<32> csr_s;
  sc_signal<bool> irq_pending;
  SC_CTOR(DmaEngine) { SC_THREAD(transfer_loop); }
};
"#;

#[test]
fn abi_version_is_1_2() {
    assert_eq!(abi_version(), (1, 2));
    assert_eq!(abi_version(), (sys::SVSDK_ABI_VERSION_MAJOR, sys::SVSDK_ABI_VERSION_MINOR));
}

#[test]
fn nul_byte_inputs_return_invalid_arg_without_panicking() {
    let mut host = Host::new().expect("create host");
    let err = host
        .set_file("rtl/bad\0.sv", "module m; endmodule", Durability::Low)
        .expect_err("interior NUL in path must fail");
    assert!(matches!(err, SdkError::InvalidArg(_)));
    assert_eq!(err.code(), sys::SVSDK_ERR_INVALID_ARG);
    assert!(!err.to_string().is_empty());

    let err = AtomicChange::new("bad\0title").expect_err("interior NUL in title must fail");
    assert!(matches!(err, SdkError::InvalidArg(_)));

    let err = inspect_svdb_json("bad\0path.svdb").expect_err("interior NUL in svdb path must fail");
    assert!(matches!(err, SdkError::InvalidArg(_)));
}

#[test]
fn multi_domain_sv_upf_systemc_graph_queries() {
    let mut host = Host::new().expect("create host");
    assert_eq!(host.revision(), 0);

    host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability::Low).expect("set SV");
    host.set_file("pwr/top.upf", MULTI_DOMAIN_UPF, Durability::High).expect("set UPF");
    host.set_file("ip/dma.sc.h", MULTI_DOMAIN_SC, Durability::Medium).expect("set SystemC");
    assert_eq!(host.revision(), 3);

    let snap = host.take_snapshot().expect("take snapshot");
    assert_eq!(snap.revision(), 3);
    assert!(!snap.is_cancelled());

    let graph = snap.build_graph(Some("top")).expect("build multi-domain graph");
    assert!(graph.entity_count() >= 10);

    // SV entities
    let top_id = graph.find_entity("/top").expect("find /top").expect("/top exists");
    let y_id = graph.find_entity("/top/y").expect("find /top/y").expect("/top/y exists");
    let ua_id = graph.find_entity("/top/u_a").expect("find /top/u_a").expect("/top/u_a exists");
    assert_eq!(graph.find_entity("/top/does_not_exist").expect("missing lookup"), None);

    // SystemC entities ingested into the same multi-domain graph
    let dma_mod = graph.find_entity("/DmaEngine").expect("find /DmaEngine").expect("/DmaEngine exists");
    let dma_sock =
        graph.find_entity("/DmaEngine/dma_m").expect("find /DmaEngine/dma_m").expect("/DmaEngine/dma_m exists");
    assert_ne!(top_id, dma_mod);

    // Export entities JSON
    let entities_json = graph.export_entities_json(256, 65536).expect("export_entities_json");
    assert!(entities_json.contains("/top/y"));
    assert!(entities_json.contains("/DmaEngine/dma_m"));

    // Explain UPF overlay on `/top/u_a`
    let upf_explain = graph.explain_overlay_json(ua_id, "upf.power_domain", "domain").expect("explain UPF overlay");
    assert!(upf_explain.contains("PD_A"), "expected PD_A in UPF explain JSON: {upf_explain}");

    // Explain SystemC overlay on `/DmaEngine/dma_m`
    let sc_explain = graph.explain_overlay_json(dma_sock, "sc.object", "socket_role").expect("explain SystemC overlay");
    assert!(sc_explain.contains("initiator"), "expected initiator in SystemC explain JSON: {sc_explain}");

    // Power crossings JSON
    let crossings_json = graph.power_crossings_json().expect("power_crossings_json");
    assert!(crossings_json.contains("\"crossings\""), "expected crossings JSON: {crossings_json}");

    // Fan-in cone JSON
    let cone_json = graph.fanin_cone_json(y_id, 8, 256, 65536).expect("fanin_cone_json");
    assert!(cone_json.contains("\"nodes\""), "expected nodes in fanin cone JSON: {cone_json}");

    // Out-of-range entity ID maps to SdkError::NotFound
    let bad_cone = graph.fanin_cone_json(999_999, 4, 32, 4096).expect_err("unknown entity must fail");
    assert!(matches!(bad_cone, SdkError::NotFound(_)));
}

#[test]
fn lint_and_atomic_change_preview_apply_and_conflicts() {
    let mut host = Host::new().expect("create host");
    let src = "module t(output reg q);\n  assign q = 1'b0;\nendmodule\n";
    host.set_file("rtl/t.sv", src, Durability::Low).expect("set file");

    let snap = host.take_snapshot().expect("take snapshot");

    // Lint file JSON
    let lint_json = snap.lint_file_json("rtl/t.sv").expect("lint_file_json");
    assert!(lint_json.contains("findings"), "expected findings key in lint JSON: {lint_json}");

    let missing_err = snap.lint_file_json("rtl/missing.sv").expect_err("missing file lint should fail");
    assert!(matches!(missing_err, SdkError::NotFound(_)));

    // Safe AtomicChange: `reg` -> `logic`
    let reg_pos = src.find("reg").expect("find reg") as u32;
    let mut change = AtomicChange::new("use-logic").expect("create change");
    change.add_edit("rtl/t.sv", reg_pos, 3, "logic", false, Some("SVL-STY-001")).expect("add_edit");

    let preview = change.preview_json(&snap, false, true).expect("preview_json");
    assert!(preview.contains("\"ok\": true"), "expected ok preview: {preview}");
    assert!(preview.contains("+module t(output logic q);"), "expected diff in preview: {preview}");

    // Apply to host bumps revision and supersedes `snap`.
    let applied = change.apply_to_host(&mut host, false, true).expect("apply_to_host");
    assert!(applied.contains("\"ok\": true"));
    assert_eq!(host.revision(), 2);
    assert!(snap.is_cancelled());

    // Conflicting edit introducing a syntax error is rejected without bumping revision.
    let mut bad_change = AtomicChange::new("broken-syntax").expect("create bad_change");
    bad_change.add_edit("rtl/t.sv", 0, 6, "module(((", false, Some("TEST-001")).expect("add bad edit");
    let conflict = bad_change.apply_to_host(&mut host, false, true).expect_err("broken syntax edit must conflict");
    assert!(matches!(conflict, SdkError::Conflict(_)));
    assert_eq!(host.revision(), 2);

    // Unsafe edit rejected when allow_unsafe == false, accepted when allow_unsafe == true.
    let mut unsafe_change = AtomicChange::new("unsafe-edit").expect("create unsafe_change");
    unsafe_change.add_edit("rtl/t.sv", 0, 0, "/* comment */\n", true, None).expect("add unsafe edit");
    let rejected = unsafe_change
        .apply_to_host(&mut host, false, true)
        .expect_err("unsafe edit must be rejected when allow_unsafe is false");
    assert!(matches!(rejected, SdkError::Conflict(_)));
    assert_eq!(host.revision(), 2);

    unsafe_change.apply_to_host(&mut host, true, true).expect("unsafe edit succeeds when allow_unsafe is true");
    assert_eq!(host.revision(), 3);
}

#[test]
fn pending_write_cancels_snapshot_with_err_cancelled() {
    let mut host = Host::new().expect("create host");
    host.set_file(
        "rtl/top.sv",
        "module top(input logic a, output logic y); assign y = a; endmodule\n",
        Durability::Low,
    )
    .expect("set v1");

    let snap1 = host.take_snapshot().expect("take snap1");
    assert!(!snap1.is_cancelled());

    // PendingWrite supersedes snap1.
    host.set_file(
        "rtl/top.sv",
        "module top(input logic a, output logic y); assign y = ~a; endmodule\n",
        Durability::Medium,
    )
    .expect("set v2");
    assert!(snap1.is_cancelled());

    let build_err = snap1.build_graph(Some("top")).expect_err("build_graph on cancelled snapshot must fail");
    assert!(build_err.is_cancelled());
    assert!(matches!(build_err, SdkError::Cancelled(_)));
    assert_eq!(build_err.code(), sys::SVSDK_ERR_CANCELLED);

    let lint_err = snap1.lint_file_json("rtl/top.sv").expect_err("lint_file_json on cancelled snapshot must fail");
    assert!(lint_err.is_cancelled());
    assert_eq!(lint_err.code(), sys::SVSDK_ERR_CANCELLED);

    host.remove_file("rtl/top.sv").expect("remove_file");
    assert_eq!(host.revision(), 3);
}

#[test]
fn svdb_save_inspect_and_load_round_trip() {
    let mut host = Host::new().expect("create host");
    host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability::Low).expect("set SV");
    host.set_file("pwr/top.upf", MULTI_DOMAIN_UPF, Durability::High).expect("set UPF");
    host.set_file("ip/dma.sc.h", MULTI_DOMAIN_SC, Durability::Medium).expect("set SystemC");

    let snap = host.take_snapshot().expect("take snapshot");
    let mut graph = snap.build_graph(Some("top")).expect("build graph");
    let top_id = graph.find_entity("/top").expect("find /top").expect("/top exists");
    graph
        .apply_overlay_str(top_id, "rust.roundtrip", "audit", "status", "verified")
        .expect("apply overlay before save");

    let nonce = SystemTime::now().duration_since(UNIX_EPOCH).expect("system time").as_nanos();
    let svdb_path = std::env::temp_dir().join(format!("svlang_rust_sdk_test_{}_{}.svdb", std::process::id(), nonce));

    // Save `.svdb`
    graph.save_svdb(&svdb_path).expect("save_svdb");

    // Inspect `.svdb`
    let inspect_json = inspect_svdb_json(&svdb_path).expect("inspect_svdb_json");
    assert!(
        inspect_json.contains("entity_count") || inspect_json.contains("entities"),
        "unexpected svdb inspect JSON: {inspect_json}"
    );

    // Load `.svdb`
    let loaded = Graph::load_svdb(&svdb_path).expect("load_svdb");
    assert_eq!(loaded.entity_count(), graph.entity_count());

    let loaded_top = loaded.find_entity("/top").expect("find /top in loaded").expect("/top exists in loaded");
    let loaded_ua =
        loaded.find_entity("/top/u_a").expect("find /top/u_a in loaded").expect("/top/u_a exists in loaded");
    assert!(loaded.find_entity("/DmaEngine/dma_m").expect("find SystemC entity in loaded").is_some());

    let audit_explain =
        loaded.explain_overlay_json(loaded_top, "audit", "status").expect("explain custom overlay after load");
    assert!(audit_explain.contains("verified"));

    let upf_explain =
        loaded.explain_overlay_json(loaded_ua, "upf.power_domain", "domain").expect("explain UPF overlay after load");
    assert!(upf_explain.contains("PD_A"));

    let _ = fs::remove_file(&svdb_path);
}

struct RustExternPluginState {
    run_count: AtomicUsize,
    seen_entities: AtomicUsize,
}

unsafe extern "C" fn rust_custom_audit_pass(
    graph: *mut sys::svsdk_graph_t,
    user_data: *mut c_void,
) -> sys::svsdk_status_t {
    if user_data.is_null() {
        return sys::SVSDK_ERR_INVALID_ARG;
    }
    // SAFETY: `user_data` points to a live `RustExternPluginState` for the duration of `run_passes`.
    let state = unsafe { &*(user_data as *const RustExternPluginState) };
    // SAFETY: `graph` is exclusively borrowed by the pass runner for this callback.
    let Some(mut view) = (unsafe { GraphView::from_raw(graph) }) else {
        return sys::SVSDK_ERR_INVALID_ARG;
    };

    state.run_count.fetch_add(1, Ordering::SeqCst);
    state.seen_entities.store(view.entity_count(), Ordering::SeqCst);

    if let Ok(Some(top_id)) = view.find_entity("/top") {
        if let Err(err) =
            view.apply_overlay_str(top_id, "plugin:rust.extern_audit", "rust.audit", "verdict", "approved")
        {
            return err.code();
        }
    }
    sys::SVSDK_OK
}

#[test]
fn registry_builtins_and_custom_rust_extern_c_plugin_pass() {
    let mut host = Host::new().expect("create host");
    host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability::Low).expect("set SV");
    host.set_file("pwr/top.upf", MULTI_DOMAIN_UPF, Durability::High).expect("set UPF");

    let snap = host.take_snapshot().expect("take snapshot");
    let mut graph = snap.build_graph(Some("top")).expect("build graph");

    let mut reg = Registry::new().expect("create registry");
    reg.register_builtins().expect("register_builtins");

    // Register a custom Rust `extern "C"` plugin pass via `PluginDescriptor`.
    let state = RustExternPluginState { run_count: AtomicUsize::new(0), seen_entities: AtomicUsize::new(0) };
    let desc = PluginDescriptor::new(
        "rust.extern_audit",
        "Rust Extern-C Audit Plugin",
        "1.0.0",
        capabilities::PASS | capabilities::OVERLAY_SCHEMA,
    )
    .with_pass(rust_custom_audit_pass, (&state as *const RustExternPluginState).cast_mut().cast::<c_void>());

    // SAFETY: `state` outlives `reg` (declared before `reg` and dropped after `reg` is used;
    // we also drop `reg` explicitly before `state` exits scope). `rust_custom_audit_pass` does
    // not unwind and only borrows `graph` via `GraphView`.
    unsafe { reg.register_c_plugin(&desc) }.expect("register_c_plugin");

    // Also test safe closure-based pass registration.
    reg.register_pass("rust.closure_tagger", "Rust Closure Tagger", "1.0.0", capabilities::OVERLAY_SCHEMA, |view| {
        if let Some(ua_id) = view.find_entity("/top/u_a")? {
            view.apply_overlay_str(ua_id, "plugin:rust.closure_tagger", "rust.tag", "reviewed", "yes")?;
        }
        Ok(())
    })
    .expect("register_pass");

    // Verify plugin list JSON contains builtins + both custom Rust plugins.
    let list_json = reg.list_json().expect("list_json");
    assert!(list_json.contains("svlang.frontend.sv"));
    assert!(list_json.contains("svlang.frontend.systemc"));
    assert!(list_json.contains("rust.extern_audit"));
    assert!(list_json.contains("rust.closure_tagger"));

    // Run passes and verify overlay mutations persisted.
    reg.run_passes(&mut graph).expect("run_passes");
    assert_eq!(state.run_count.load(Ordering::SeqCst), 1);
    assert_eq!(state.seen_entities.load(Ordering::SeqCst), graph.entity_count());

    let top_id = graph.find_entity("/top").expect("find /top").expect("/top exists");
    let extern_explain =
        graph.explain_overlay_json(top_id, "rust.audit", "verdict").expect("explain extern plugin overlay");
    assert!(extern_explain.contains("\"approved\""), "expected approved verdict: {extern_explain}");

    let ua_id = graph.find_entity("/top/u_a").expect("find /top/u_a").expect("/top/u_a exists");
    let closure_explain =
        graph.explain_overlay_json(ua_id, "rust.tag", "reviewed").expect("explain closure plugin overlay");
    assert!(closure_explain.contains("\"yes\""), "expected yes tag: {closure_explain}");

    // Drop `reg` explicitly while `state` is still alive.
    drop(reg);
}

#[test]
fn arrow_entity_table_zero_copy_readback_into_raw_and_safe_drop() {
    let mut host = Host::new().expect("create host");
    host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability::Low).expect("set SV");
    host.set_file("ip/dma.sc.h", MULTI_DOMAIN_SC, Durability::Medium).expect("set SystemC");

    let snap = host.take_snapshot().expect("take snapshot");
    let graph = snap.build_graph(Some("top")).expect("build graph");
    let expected_y_id = graph.find_entity("/top/y").expect("find /top/y").expect("/top/y exists");

    // 1. Safe zero-copy readback + automatic Drop.
    {
        let table = graph.export_entities_arrow().expect("export_entities_arrow");
        assert!(table.is_valid());
        assert_eq!(table.row_count(), graph.entity_count());
        assert_eq!(table.column_count(), 6);

        assert_eq!(table.column_name(0), Some("entity_id"));
        assert_eq!(table.column_format(0), Some("I"));
        assert_eq!(table.column_name(1), Some("parent_id"));
        assert_eq!(table.column_format(1), Some("I"));
        assert_eq!(table.column_name(2), Some("kind"));
        assert_eq!(table.column_format(2), Some("u"));
        assert_eq!(table.column_name(3), Some("name"));
        assert_eq!(table.column_format(3), Some("u"));
        assert_eq!(table.column_name(4), Some("path"));
        assert_eq!(table.column_format(4), Some("u"));
        assert_eq!(table.column_name(5), Some("width"));
        assert_eq!(table.column_format(5), Some("I"));

        // Format-checked accessors reject wrong column type cleanly.
        assert_eq!(table.u32_at(4, 0), None);
        assert_eq!(table.utf8_at(0, 0), None);
        assert_eq!(table.row(table.row_count()), None);

        let mut saw_y = false;
        let mut saw_dma = false;
        for row in table.rows() {
            assert_eq!(table.entity_id_at(row.entity_id as usize), Some(row.entity_id));
            if row.path == "/top/y" {
                saw_y = true;
                assert_eq!(row.entity_id, expected_y_id);
                assert_eq!(row.name, "y");
                assert_eq!(row.width, 8);
            }
            if row.path == "/DmaEngine/dma_m" {
                saw_dma = true;
                assert_eq!(row.name, "dma_m");
            }
        }
        assert!(saw_y, "expected /top/y in ArrowEntityTable");
        assert!(saw_dma, "expected /DmaEngine/dma_m in ArrowEntityTable");
    } // `table` safely drops here, calling `array.release` then `schema.release`.

    // 2. Zero-copy ownership transfer via `into_raw` (as used with `arrow::ffi::from_ffi`).
    let table2 = graph.export_entities_arrow().expect("export_entities_arrow for into_raw");
    let (mut raw_schema, mut raw_array) = table2.into_raw();
    assert_eq!(raw_schema.n_children, 6);
    assert_eq!(raw_array.length as usize, graph.entity_count());
    assert!(raw_schema.release.is_some());
    assert!(raw_array.release.is_some());

    // Manually release moved-out Arrow C Data Interface structs.
    if let Some(release) = raw_array.release {
        // SAFETY: `raw_array` was moved out of `table2` via `into_raw` and not yet released.
        unsafe { release(&mut raw_array) };
    }
    if let Some(release) = raw_schema.release {
        // SAFETY: `raw_schema` was moved out of `table2` via `into_raw` and not yet released.
        unsafe { release(&mut raw_schema) };
    }
    assert!(raw_array.release.is_none());
    assert!(raw_schema.release.is_none());

    // 3. Empty graph Arrow export drops cleanly with 0 rows.
    let empty_host = Host::new().expect("create empty host");
    let empty_snap = empty_host.take_snapshot().expect("empty snap");
    let empty_graph = empty_snap.build_graph(None).expect("empty graph");
    let empty_table = empty_graph.export_entities_arrow().expect("empty arrow export");
    assert!(empty_table.is_valid());
    assert_eq!(empty_table.row_count(), 0);
    assert_eq!(empty_table.column_count(), 6);
    assert_eq!(empty_table.rows().count(), 0);
}

#[test]
fn parse_elab_plugin_abi_validation_and_panic_containment() {
    // Parse error mapping
    let mut host = Host::new().expect("create host");
    host.set_file("bad.sv", "module broken(input ;;; endmodule", Durability::Low).expect("set bad.sv");
    let snap = host.take_snapshot().expect("snap");
    let parse_err = snap.build_graph(None).expect_err("broken SV must return Parse error");
    assert!(matches!(parse_err, SdkError::Parse(_)));
    assert_eq!(parse_err.code(), sys::SVSDK_ERR_PARSE);

    // Elaboration error mapping (missing top module)
    host.set_file("bad.sv", "module existing(input logic a); endmodule\n", Durability::Low).expect("set existing");
    let snap2 = host.take_snapshot().expect("snap2");
    let elab_err = snap2.build_graph(Some("missing_top")).expect_err("missing top module must return Elab error");
    assert!(matches!(elab_err, SdkError::Elab(_)));
    assert_eq!(elab_err.code(), sys::SVSDK_ERR_ELAB);

    // Plugin ABI descriptor validation via register_raw_c_plugin
    let mut reg = Registry::new().expect("create registry");
    let bad_id = std::ffi::CString::new("bad.abi").expect("cstring");
    let mut bad_desc = sys::svsdk_plugin_descriptor_v1::zeroed();
    bad_desc.id = bad_id.as_ptr();
    bad_desc.abi_version = 99;
    // SAFETY: `bad_id` lives for this call; `on_pass` is `None`.
    let err = unsafe { reg.register_raw_c_plugin(&bad_desc) }.expect_err("mismatched abi_version must fail");
    assert!(matches!(err, SdkError::InvalidArg(_)));

    bad_desc.abi_version = sys::SVSDK_PLUGIN_ABI_VERSION;
    bad_desc.reserved[7] = 1;
    // SAFETY: `bad_id` lives for this call; `on_pass` is `None`.
    let err = unsafe { reg.register_raw_c_plugin(&bad_desc) }.expect_err("non-zero reserved padding must fail");
    assert!(matches!(err, SdkError::InvalidArg(_)));

    // Panicking safe Rust closure pass is caught before crossing `extern "C"`.
    reg.register_pass("rust.panicking_pass", "Panicking Pass", "0.1.0", capabilities::PASS, |_view| {
        panic!("simulated pass panic")
    })
    .expect("register panicking pass");

    let mut graph = snap2.build_graph(Some("existing")).expect("build existing");
    let pass_err =
        reg.run_passes(&mut graph).expect_err("panicking pass must map to SdkError::Internal instead of unwinding");
    assert!(matches!(pass_err, SdkError::Internal(_)));
    assert_eq!(pass_err.code(), sys::SVSDK_ERR_INTERNAL);
}

#[test]
fn v12_include_dir_define_and_filelist() {
    // 1. In-memory VFS add_include_dir + add_define.
    let mut host = Host::new().expect("create host");
    host.set_file("inc/defs.svh", "`define DATA_W 12\n", Durability::High).expect("set header");
    host.set_file(
        "rtl/inc_top.sv",
        "`include \"defs.svh\"\n\
         module inc_top(\n\
           input  logic [`DATA_W-1:0] a,\n\
           output logic [`DATA_W-1:0] y\n\
         );\n\
         `ifdef INVERT_OUT\n\
           assign y = ~a;\n\
         `else\n\
           assign y = a;\n\
         `endif\n\
         endmodule\n",
        Durability::Low,
    )
    .expect("set rtl");
    host.add_include_dir("inc").expect("add_include_dir");
    host.add_define("INVERT_OUT", None).expect("add_define bare");
    host.add_define("EXTRA_DEF", Some("1")).expect("add_define value");

    let snap = host.take_snapshot().expect("take snapshot");
    let graph = snap.build_graph(Some("inc_top")).expect("build graph with include + define");
    let table = graph.export_entities_arrow().expect("arrow export");
    let y_row = table.rows().find(|r| r.path == "/inc_top/y").expect("find /inc_top/y");
    assert_eq!(y_row.width, 12);

    // 2. On-disk -F filelist with +incdir+, +define+, and package ordering.
    let nonce = SystemTime::now().duration_since(UNIX_EPOCH).expect("system time").as_nanos();
    let tmp_dir = std::env::temp_dir().join(format!("svlang_rust_v12_fl_{}_{}", std::process::id(), nonce));
    let inc_dir = tmp_dir.join("inc");
    let rtl_dir = tmp_dir.join("rtl");
    fs::create_dir_all(&inc_dir).expect("mkdir inc");
    fs::create_dir_all(&rtl_dir).expect("mkdir rtl");

    fs::write(inc_dir.join("bus_cfg.svh"), "`define BUS_BITS 16\n").expect("write hdr");
    fs::write(
        rtl_dir.join("z_types_pkg.sv"),
        "`include \"bus_cfg.svh\"\n\
         package z_types_pkg;\n\
           typedef logic [`BUS_BITS-1:0] word_t;\n\
         endpackage\n",
    )
    .expect("write pkg");
    fs::write(
        rtl_dir.join("a_top.sv"),
        "module a_top(\n\
           input  z_types_pkg::word_t din,\n\
           output z_types_pkg::word_t dout\n\
         );\n\
         `ifdef ENABLE_ADD\n\
           assign dout = din + 16'd1;\n\
         `else\n\
           assign dout = din;\n\
         `endif\n\
         endmodule\n",
    )
    .expect("write top");
    let fl_path = tmp_dir.join("design.f");
    fs::write(&fl_path, "+incdir+inc\n+define+ENABLE_ADD=1\nrtl/z_types_pkg.sv\nrtl/a_top.sv\n").expect("write .f");

    let mut fl_host = Host::new().expect("create fl_host");
    fl_host.load_filelist(&fl_path, true).expect("load_filelist");
    let fl_snap = fl_host.take_snapshot().expect("fl_snap");
    let fl_graph = fl_snap.build_graph(Some("a_top")).expect("build fl_graph");
    let fl_table = fl_graph.export_entities_arrow().expect("fl arrow");
    let dout_row = fl_table.rows().find(|r| r.path == "/a_top/dout").expect("find /a_top/dout");
    assert_eq!(dout_row.width, 16);

    let missing_err =
        fl_host.load_filelist(tmp_dir.join("no_such.f"), true).expect_err("missing filelist must fail");
    assert!(matches!(missing_err, SdkError::NotFound(_)));

    let _ = fs::remove_dir_all(&tmp_dir);
}

#[test]
fn v12_run_analysis_json_flags_and_cancellation() {
    const ANALYSIS_SV: &str = r#"
module anl_top(
  input  logic        clk,
  input  logic        sel,
  input  logic [1:0]  mode,
  input  logic [15:0] a,
  output logic [15:0] conflict_bus,
  output logic        latched_y,
  output logic        case_y
);
  always_comb conflict_bus[11:0] = a[11:0];
  always_comb conflict_bus[15:8] = a[15:8];

  always_comb begin
    if (sel) latched_y = a[0];
  end

  always_comb begin
    unique casez (mode)
      2'b1?: case_y = 1'b1;
      2'b10: case_y = 1'b0;
    endcase
  end

  assert property (@(posedge clk) sel == sel);
endmodule
"#;

    let mut host = Host::new().expect("create host");
    host.set_file("rtl/anl_top.sv", ANALYSIS_SV, Durability::Low).expect("set analysis sv");
    let snap = host.take_snapshot().expect("take snapshot");

    let full_json = snap.run_analysis_json(Some("anl_top"), analysis_flags::ALL, 2).expect("run_analysis_json");
    assert!(full_json.contains("\"instances_analyzed\":1"), "unexpected analysis JSON: {full_json}");
    assert!(full_json.contains("\"ANL-DRV-001\""), "missing ANL-DRV-001: {full_json}");
    assert!(full_json.contains("\"ANL-LAT-001\""), "missing ANL-LAT-001: {full_json}");
    assert!(full_json.contains("\"ANL-CAS-001\""), "missing ANL-CAS-001: {full_json}");
    assert!(full_json.contains("\"ANL-CAS-002\""), "missing ANL-CAS-002: {full_json}");
    assert!(full_json.contains("IEEE 1800-2023"), "missing IEEE 1800-2023 clause: {full_json}");

    let drv_only = snap
        .run_analysis_json(Some("anl_top"), analysis_flags::DRIVER_TRACKING, 1)
        .expect("run driver-only analysis");
    assert!(drv_only.contains("\"ANL-DRV-001\""));
    assert!(!drv_only.contains("\"ANL-LAT-001\""));
    assert!(!drv_only.contains("\"ANL-CAS-001\""));

    // Mutating host cancels snapshot and makes run_analysis_json return Cancelled.
    host.set_file("rtl/anl_top.sv", "module anl_top(input logic a); endmodule\n", Durability::Low)
        .expect("supersede snapshot");
    let cancel_err = snap
        .run_analysis_json(Some("anl_top"), analysis_flags::ALL, 0)
        .expect_err("cancelled snapshot must fail");
    assert!(cancel_err.is_cancelled());
    assert_eq!(cancel_err.code(), sys::SVSDK_ERR_CANCELLED);
}

#[test]
fn v12_multi_domain_loaders_and_validation_json() {
    const SOC_SV: &str = r#"
module blk_a(
  input  logic [7:0] in_a,
  output logic [7:0] out_a
);
  assign out_a = in_a;
endmodule

module blk_b(
  input  logic [7:0] in_b,
  output logic [7:0] out_b
);
  assign out_b = ~in_b;
endmodule

module md_top(
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] mid;
  blk_a u_a(.in_a(din), .out_a(mid));
  blk_b u_b(.in_b(mid), .out_b(dout));
endmodule
"#;

    const CLEAN_UPF: &str = r#"
upf_version 3.1
create_supply_net VDD
create_supply_net VSS
create_power_domain PD_TOP -include_scope
set_domain_supply_net PD_TOP -primary_power_net VDD -primary_ground_net VSS
create_power_domain PD_A -elements {u_a}
set_domain_supply_net PD_A -primary_power_net VDD -primary_ground_net VSS
create_power_domain PD_B -elements {u_b}
set_domain_supply_net PD_B -primary_power_net VDD -primary_ground_net VSS
set_isolation iso_top -domain PD_TOP -applies_to both -clamp_value 0 -isolation_signal iso_en
set_isolation iso_a -domain PD_A -applies_to both -clamp_value 0 -isolation_signal iso_en
set_isolation iso_b -domain PD_B -applies_to both -clamp_value 0 -isolation_signal iso_en
"#;
    const CLEAN_SDC: &str = "create_clock -name sys_clk -period 4.0 [get_ports clk]\n";
    const CLEAN_RDL: &str = "addrmap csr_a { reg { field { sw = rw; } en[0]; } CTRL @ 0x0; };\n";
    const CLEAN_IPXACT: &str = "<ipxact:memoryMap><ipxact:name>csr_b</ipxact:name>\
        <ipxact:addressBlock><ipxact:name>blk</ipxact:name>\
        <ipxact:baseAddress>0x100</ipxact:baseAddress><ipxact:width>32</ipxact:width>\
        <ipxact:register><ipxact:name>STAT</ipxact:name>\
        <ipxact:addressOffset>0x0</ipxact:addressOffset>\
        <ipxact:field><ipxact:name>busy</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset>\
        <ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>\
        </ipxact:register></ipxact:addressBlock></ipxact:memoryMap>";

    // 1. Clean multi-domain load & validation.
    let mut host = Host::new().expect("create host");
    host.set_file("rtl/md_top.sv", SOC_SV, Durability::Low).expect("set sv");
    let snap = host.take_snapshot().expect("take snap");
    let mut graph = snap.build_graph(Some("md_top")).expect("build graph");

    graph.load_upf(CLEAN_UPF).expect("load_upf");
    graph.load_sdc(CLEAN_SDC, Some("func")).expect("load_sdc");
    graph.load_rdl(CLEAN_RDL).expect("load_rdl");
    graph.load_ipxact(CLEAN_IPXACT).expect("load_ipxact");

    let clk_id = graph.find_entity("/md_top/clk").expect("find clk").expect("/md_top/clk exists");
    let sdc_explain = graph.explain_overlay_json(clk_id, "sdc.clock:func", "period_ns").expect("explain sdc");
    assert!(sdc_explain.contains('4'), "expected period 4 in SDC overlay: {sdc_explain}");

    let clean_val = graph.validate_multi_domain_json().expect("validate_multi_domain_json clean");
    assert!(clean_val.contains("\"ok\":true"), "expected ok:true in clean validation: {clean_val}");
    assert!(clean_val.contains("\"error_count\":0"));
    assert!(clean_val.contains("\"power_intents_loaded\":1"));
    assert!(clean_val.contains("\"sdc_modes_loaded\":1"));
    assert!(clean_val.contains("\"rdl_maps_loaded\":2"));

    // 2. Multi-domain violations across UPF, CPF, SDC, and colliding RDL maps.
    let mut bad_graph = snap.build_graph(Some("md_top")).expect("build bad_graph");
    const BAD_UPF: &str = r#"
upf_version 3.1
create_supply_net VDD
create_supply_net VDD_SW
create_supply_net VSS
create_power_domain PD_TOP -include_scope
set_domain_supply_net PD_TOP -primary_power_net VDD -primary_ground_net VSS
create_power_domain PD_A -elements {u_a}
set_domain_supply_net PD_A -primary_power_net VDD_SW -primary_ground_net VSS
create_power_domain PD_B -elements {u_b}
set_domain_supply_net PD_B -primary_power_net VDD -primary_ground_net VSS
create_power_switch sw_a -domain PD_A -input_supply_port {in VDD} -output_supply_port {out VDD_SW} -control_port {ctrl pwr_en}
add_pst_state S_ORPHAN -pst NO_SUCH_PST -state {ON}
"#;
    const SAMPLE_CPF: &str = "set_cpf_version 2.0\ncreate_power_domain -name PD_CPF_AUX -default\n";
    const BAD_SDC: &str = "create_clock -name ghost_clk -period 10.0 [get_ports no_such_port]\n";
    const RDL_1: &str = "addrmap m1 { reg { field { sw = rw; } f0[0]; } R0 @ 0x0; };\n";
    const RDL_2: &str = "addrmap m2 { reg { field { sw = rw; } f1[0]; } R1 @ 0x0; };\n";

    bad_graph.load_upf(BAD_UPF).expect("load bad UPF");
    bad_graph.load_cpf(SAMPLE_CPF).expect("load CPF");
    bad_graph.load_sdc(BAD_SDC, Some("scan")).expect("load bad SDC");
    bad_graph.load_rdl(RDL_1).expect("load RDL 1");
    bad_graph.load_rdl(RDL_2).expect("load RDL 2");

    let bad_val = bad_graph.validate_multi_domain_json().expect("validate_multi_domain_json bad");
    assert!(bad_val.contains("\"ok\":false"), "expected ok:false: {bad_val}");
    assert!(bad_val.contains("\"LP-ISO-001\""), "missing LP-ISO-001: {bad_val}");
    assert!(bad_val.contains("\"LP-PST-004\""), "missing LP-PST-004: {bad_val}");
    assert!(bad_val.contains("\"MD-PWR-ISO-001\""), "missing MD-PWR-ISO-001: {bad_val}");
    assert!(bad_val.contains("\"MD-SDC-TGT-001\""), "missing MD-SDC-TGT-001: {bad_val}");
    assert!(bad_val.contains("\"MD-RDL-OVL-002\""), "missing MD-RDL-OVL-002: {bad_val}");
}
