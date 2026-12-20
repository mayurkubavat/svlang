"""End-to-end test suite for the zero-build-dependency svlang Python SDK."""

from __future__ import annotations

import ctypes
import gc
import tempfile
import unittest
from pathlib import Path

from svlang_sdk import (
    AnalysisFlags,
    ArrowEntityTable,
    AtomicChange,
    Durability,
    Graph,
    Host,
    Registry,
    SdkError,
    StatusCode,
    abi_version,
    inspect_svdb,
)
from svlang_sdk._ffi import (
    BOUND_SYMBOLS,
    ArrowArray,
    ArrowSchema,
    get_lib,
    loaded_library_path,
)

try:
    import pyarrow as pa
except ImportError:  # pragma: no cover
    pa = None


MULTI_DOMAIN_SV = """\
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
"""

MULTI_DOMAIN_UPF = """\
upf_version 3.1
create_power_domain PD_TOP -include_scope
create_power_domain PD_A -elements {u_a}
create_power_domain PD_B -elements {u_b}
set_isolation iso_a -domain PD_A -clamp_value 0 -isolation_signal iso_en
"""

SYSTEMC_HEADER = """\
#pragma once
#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>

SC_MODULE(CpuCore) {
  sc_in<bool> clk{"clk"};
  sc_in<sc_dt::sc_uint<32>> irq_vec;
  sc_out<bool> halted;
  tlm_utils::simple_initiator_socket<CpuCore, 64> axi_m{"axi_m"};
  sc_signal<sc_uint<32>> pc_sig;

  void fetch_thread();

  SC_CTOR(CpuCore) {
    SC_THREAD(fetch_thread);
  }
};
"""


class TestSvlangPythonSdk(unittest.TestCase):
    def test_abi_version_and_all_49_symbols_bound(self) -> None:
        self.assertEqual(abi_version(), (1, 2))
        self.assertEqual(len(BOUND_SYMBOLS), 49)
        lib = get_lib()
        self.assertIsNotNone(loaded_library_path())
        for sym_name in BOUND_SYMBOLS:
            fn = getattr(lib, sym_name)
            self.assertIsNotNone(fn.argtypes, f"{sym_name} missing argtypes")
        # Verify byte-exact Arrow C Data Interface structure sizes on 64-bit platforms.
        ptr_size = ctypes.sizeof(ctypes.c_void_p)
        if ptr_size == 8:
            self.assertEqual(ctypes.sizeof(ArrowSchema), 72)
            self.assertEqual(ctypes.sizeof(ArrowArray), 80)

    def test_multi_domain_graph_sv_upf_systemc(self) -> None:
        with Host() as host:
            self.assertEqual(host.revision, 0)
            host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability.LOW)
            host.set_file("pwr/top.upf", MULTI_DOMAIN_UPF, Durability.HIGH)
            host.set_file("tlm/cpu.sc.h", SYSTEMC_HEADER, Durability.MEDIUM)
            self.assertEqual(host.revision, 3)

            with host.take_snapshot() as snap:
                self.assertEqual(snap.revision, 3)
                self.assertFalse(snap.is_cancelled)

                with snap.build_graph(top_module="top") as graph:
                    self.assertGreaterEqual(graph.entity_count, 8)

                    # Find SV entities and non-existent path.
                    top_id = graph.find_entity("/top")
                    y_id = graph.find_entity("/top/y")
                    ua_id = graph.find_entity("/top/u_a")
                    self.assertIsNotNone(top_id)
                    self.assertIsNotNone(y_id)
                    self.assertIsNotNone(ua_id)
                    self.assertIsNone(graph.find_entity("/top/does_not_exist"))

                    # Export entities JSON and confirm both SV and SystemC entities exist.
                    entities_doc = graph.export_entities(
                        max_entities=512, budget_bytes=131072
                    )
                    entity_paths = [e["path"] for e in entities_doc.get("entities", [])]
                    self.assertIn("/top/y", entity_paths)
                    self.assertTrue(
                        any("CpuCore" in p for p in entity_paths),
                        f"Expected SystemC CpuCore entity in {entity_paths}",
                    )

                    # Fanin cone query around `/top/y`.
                    cone = graph.fanin_cone(y_id, max_depth=8, max_nodes=256)
                    self.assertIn("nodes", cone)
                    self.assertGreaterEqual(len(cone["nodes"]), 1)

                    # Unknown entity_id raises SdkError(NOT_FOUND).
                    with self.assertRaises(SdkError) as not_found_ctx:
                        graph.fanin_cone(999999)
                    self.assertEqual(not_found_ctx.exception.code, StatusCode.NOT_FOUND)

                    # Explain UPF power-domain overlay on `/top/u_a`.
                    upf_explain = graph.explain_overlay(
                        ua_id, "upf.power_domain", "domain"
                    )
                    self.assertIn("PD_A", str(upf_explain))

                    # Apply custom overlay opinion and explain it back.
                    graph.apply_overlay_str(
                        top_id,
                        layer_name="python:audit",
                        schema="qa.signoff",
                        prop="status",
                        value="approved",
                    )
                    custom_explain = graph.explain_overlay(
                        top_id, "qa.signoff", "status"
                    )
                    self.assertIn("approved", str(custom_explain))

                    # Power crossings analysis.
                    crossings = graph.power_crossings()
                    self.assertIn("count", crossings)
                    self.assertIn("crossings", crossings)
                    self.assertIsInstance(crossings["crossings"], list)

    def test_lint_and_atomic_change_preview_and_apply(self) -> None:
        src = "module t(output reg q);\n  assign q = 1'b0;\nendmodule\n"
        with Host() as host:
            host.set_file("rtl/t.sv", src, Durability.LOW)
            with host.take_snapshot() as snap1:
                lint_doc = snap1.lint_file("rtl/t.sv")
                self.assertIn("findings", lint_doc)

                with self.assertRaises(SdkError) as missing_ctx:
                    snap1.lint_file("rtl/missing.sv")
                self.assertEqual(missing_ctx.exception.code, StatusCode.NOT_FOUND)

                reg_offset = src.index("reg")
                with AtomicChange("use-logic") as change:
                    change.add_edit(
                        "rtl/t.sv",
                        byte_offset=reg_offset,
                        byte_length=3,
                        replacement="logic",
                        unsafe_edit=False,
                        rule_id="SVL-STY-001",
                    )
                    preview = change.preview(snap1, allow_unsafe=False, verify_parse=True)
                    self.assertTrue(preview.get("ok"))

                    applied = change.apply_to_host(
                        host, allow_unsafe=False, verify_parse=True
                    )
                    self.assertTrue(applied.get("ok"))

                self.assertEqual(host.revision, 2)
                self.assertTrue(snap1.is_cancelled)

            # Syntax-breaking edit is rejected with CONFLICT without bumping revision.
            with AtomicChange("broken-syntax") as bad_change:
                bad_change.add_edit("rtl/t.sv", 0, 6, "module(((", False, "TEST-001")
                with self.assertRaises(SdkError) as conflict_ctx:
                    bad_change.apply_to_host(host, allow_unsafe=False, verify_parse=True)
                self.assertEqual(conflict_ctx.exception.code, StatusCode.CONFLICT)
                self.assertEqual(host.revision, 2)

            # Unsafe edit rejected when allow_unsafe=False, accepted when allow_unsafe=True.
            with AtomicChange("unsafe-banner") as unsafe_change:
                unsafe_change.add_edit(
                    "rtl/t.sv", 0, 0, "/* comment */\n", True, "TEST-002"
                )
                with self.assertRaises(SdkError) as unsafe_ctx:
                    unsafe_change.apply_to_host(
                        host, allow_unsafe=False, verify_parse=True
                    )
                self.assertEqual(unsafe_ctx.exception.code, StatusCode.CONFLICT)
                self.assertEqual(host.revision, 2)

                ok_res = unsafe_change.apply_to_host(
                    host, allow_unsafe=True, verify_parse=True
                )
                self.assertTrue(ok_res.get("ok"))
                self.assertEqual(host.revision, 3)

    def test_svdb_save_inspect_load_roundtrip(self) -> None:
        with Host() as host:
            host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability.LOW)
            host.set_file("pwr/top.upf", MULTI_DOMAIN_UPF, Durability.HIGH)
            host.set_file("tlm/cpu.sc.h", SYSTEMC_HEADER, Durability.MEDIUM)
            with host.take_snapshot() as snap, snap.build_graph("top") as graph:
                orig_count = graph.entity_count
                top_id = graph.find_entity("/top")
                self.assertIsNotNone(top_id)
                graph.apply_overlay_str(
                    top_id, "python:persist", "qa.tag", "release", "v1.1"
                )

                with tempfile.TemporaryDirectory() as tmpdir:
                    svdb_path = Path(tmpdir) / "design.svdb"
                    graph.save_svdb(svdb_path)
                    self.assertTrue(svdb_path.is_file())
                    self.assertGreater(svdb_path.stat().st_size, 0)

                    # Inspect via both module-level helper and Graph.inspect_svdb.
                    info_top = inspect_svdb(svdb_path)
                    info_cls = Graph.inspect_svdb(svdb_path)
                    self.assertEqual(info_top, info_cls)
                    self.assertEqual(info_top.get("entity_count"), orig_count)

                    # Load back and verify entities + overlays round-tripped cleanly.
                    with Graph.load_svdb(svdb_path) as loaded:
                        self.assertEqual(loaded.entity_count, orig_count)
                        loaded_top_id = loaded.find_entity("/top")
                        self.assertEqual(loaded_top_id, top_id)
                        explained = loaded.explain_overlay(
                            loaded_top_id, "qa.tag", "release"
                        )
                        self.assertIn("v1.1", str(explained))

    def test_pending_write_snapshot_cancellation(self) -> None:
        with Host() as host:
            host.set_file(
                "rtl/top.sv",
                "module top(input logic a, output logic y); assign y = a; endmodule\n",
                Durability.LOW,
            )
            with host.take_snapshot() as snap1:
                self.assertFalse(snap1.is_cancelled)

                # Mutating the host supersedes snap1 (PendingWrite cancellation).
                host.set_file(
                    "rtl/top.sv",
                    "module top(input logic a, output logic y); assign y = ~a; endmodule\n",
                    Durability.MEDIUM,
                )
                self.assertTrue(snap1.is_cancelled)

                with self.assertRaises(SdkError) as build_ctx:
                    snap1.build_graph("top")
                self.assertEqual(build_ctx.exception.code, 2)
                self.assertEqual(build_ctx.exception.code, StatusCode.CANCELLED)

                with self.assertRaises(SdkError) as lint_ctx:
                    snap1.lint_file("rtl/top.sv")
                self.assertEqual(lint_ctx.exception.code, 2)

            # Remove file bumps revision cleanly.
            rev_before = host.revision
            host.remove_file("rtl/top.sv")
            self.assertEqual(host.revision, rev_before + 1)

    def test_registry_builtins_including_systemc_and_passes(self) -> None:
        with Host() as host:
            host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability.LOW)
            host.set_file("pwr/top.upf", MULTI_DOMAIN_UPF, Durability.HIGH)
            with (
                host.take_snapshot() as snap,
                snap.build_graph("top") as graph,
                Registry() as reg,
            ):
                reg.register_builtins()
                listing = reg.list_plugins()
                plugin_ids = {p["id"] for p in listing.get("plugins", [])}
                self.assertIn("svlang.frontend.sv", plugin_ids)
                self.assertIn("svlang.overlay.upf", plugin_ids)
                self.assertIn("svlang.frontend.systemc", plugin_ids)
                self.assertIn("svlang.pass.power_crossings", plugin_ids)

                reg.run_passes(graph)

    def test_arrow_pure_python_and_pycapsule_zero_copy(self) -> None:
        with Host() as host:
            host.set_file("rtl/top.sv", MULTI_DOMAIN_SV, Durability.LOW)
            host.set_file("tlm/cpu.sc.h", SYSTEMC_HEADER, Durability.MEDIUM)
            with host.take_snapshot() as snap, snap.build_graph("top") as graph:
                expected_count = graph.entity_count

                # 1) Pure-Python fallback inspection & clean close without export.
                with graph.entities_arrow() as py_tbl:
                    self.assertTrue(py_tbl.is_valid)
                    self.assertEqual(py_tbl.row_count, expected_count)
                    self.assertEqual(py_tbl.column_count, 6)
                    self.assertEqual(
                        py_tbl.column_names,
                        ["entity_id", "parent_id", "kind", "name", "path", "width"],
                    )
                    self.assertEqual(
                        py_tbl.column_formats, ["I", "I", "u", "u", "u", "I"]
                    )
                    py_rows = py_tbl.to_pylist()
                    self.assertEqual(len(py_rows), expected_count)
                    by_path = {row["path"]: row for row in py_rows}
                    self.assertIn("/top/y", by_path)
                    self.assertEqual(by_path["/top/y"]["width"], 8)
                self.assertFalse(py_tbl.is_valid)

                # 2) Unexported table GC safety (must release cleanly on __del__).
                unexported = graph.entities_arrow()
                self.assertEqual(unexported.row_count, expected_count)
                del unexported
                gc.collect()

                # 3) Live zero-copy PyArrow PyCapsule verification.
                self.assertIsNotNone(
                    pa, "pyarrow is required to verify live Arrow PyCapsule export"
                )
                tbl = graph.entities_arrow()
                arr = pa.array(tbl)

                # Ownership moved into PyArrow: table is now consumed; double-export
                # MUST raise RuntimeError instead of double-freeing!
                self.assertFalse(tbl.is_valid)
                with self.assertRaises(RuntimeError):
                    tbl.__arrow_c_array__()
                with self.assertRaises(RuntimeError):
                    tbl.__arrow_c_schema__()

                # Destroy Python wrapper and force GC — PyArrow array must remain
                # completely valid and zero-copy readable!
                del tbl
                gc.collect()

                self.assertIsInstance(arr, pa.StructArray)
                self.assertEqual(len(arr), expected_count)
                self.assertEqual(
                    [f.name for f in arr.type],
                    ["entity_id", "parent_id", "kind", "name", "path", "width"],
                )
                self.assertEqual(arr.to_pylist(), py_rows)

                # Also verify direct RecordBatch conversion from the StructArray.
                rb = pa.RecordBatch.from_struct_array(arr)
                self.assertEqual(rb.num_rows, expected_count)
                self.assertEqual(rb.num_columns, 6)

                # Verify unconsumed PyCapsules cleanly invoke C release on GC.
                cap_tbl = graph.entities_arrow()
                s_cap, a_cap = cap_tbl.__arrow_c_array__()
                del s_cap, a_cap, cap_tbl
                gc.collect()

                # Verify standalone __arrow_c_schema__() PyCapsule via pa.field().
                schema_tbl = graph.entities_arrow()
                field = pa.field(schema_tbl)
                self.assertEqual(field.name, "entities")
                self.assertTrue(pa.types.is_struct(field.type))
                self.assertEqual(field.type.num_fields, 6)
                # Closing schema_tbl cleans up its still-owned unexported array safely.
                schema_tbl.close()
                del schema_tbl
                gc.collect()

    def test_empty_graph_arrow_export(self) -> None:
        with Host() as host, host.take_snapshot() as snap, snap.build_graph() as graph:
            self.assertEqual(graph.entity_count, 0)
            with graph.entities_arrow() as tbl:
                self.assertEqual(tbl.row_count, 0)
                self.assertEqual(tbl.column_count, 6)
                self.assertEqual(tbl.to_pylist(), [])
            if pa is not None:
                arr = pa.array(graph.entities_arrow())
                self.assertEqual(len(arr), 0)
                self.assertEqual(arr.to_pylist(), [])

    def test_closed_handle_guards(self) -> None:
        host = Host()
        host.close()
        # Double close is a safe no-op.
        host.close()
        with self.assertRaises(RuntimeError):
            _ = host.revision

    def test_v12_include_dir_define_and_filelist(self) -> None:
        # 1) In-memory VFS add_include_dir + add_define
        hdr = "`define DATA_W 12\n"
        rtl = (
            '`include "defs.svh"\n'
            "module inc_top(\n"
            "  input  logic [`DATA_W-1:0] a,\n"
            "  output logic [`DATA_W-1:0] y\n"
            ");\n"
            "`ifdef INVERT_OUT\n"
            "  assign y = ~a;\n"
            "`else\n"
            "  assign y = a;\n"
            "`endif\n"
            "endmodule\n"
        )
        with Host() as host:
            host.set_file("inc/defs.svh", hdr, Durability.HIGH)
            host.set_file("rtl/inc_top.sv", rtl, Durability.LOW)
            host.add_include_dir("inc")
            host.add_define("INVERT_OUT")
            host.add_define("EXTRA_FLAG", "1")
            with host.take_snapshot() as snap, snap.build_graph("inc_top") as graph:
                self.assertIsNotNone(graph.find_entity("/inc_top/y"))
                with graph.entities_arrow() as tbl:
                    by_path = {row["path"]: row for row in tbl.to_pylist()}
                    self.assertIn("/inc_top/y", by_path)
                    self.assertEqual(by_path["/inc_top/y"]["width"], 12)

        # 2) On-disk -F filelist (relative_to_filelist=True) with +incdir+, +define+, pkg order
        with tempfile.TemporaryDirectory() as tmpdir:
            root = Path(tmpdir)
            (root / "inc").mkdir()
            (root / "rtl").mkdir()
            (root / "inc" / "bus_cfg.svh").write_text(
                "`define BUS_BITS 16\n", encoding="utf-8"
            )
            (root / "rtl" / "z_types_pkg.sv").write_text(
                '`include "bus_cfg.svh"\n'
                "package z_types_pkg;\n"
                "  typedef logic [`BUS_BITS-1:0] word_t;\n"
                "endpackage\n",
                encoding="utf-8",
            )
            (root / "rtl" / "a_top.sv").write_text(
                "module a_top(\n"
                "  input  z_types_pkg::word_t din,\n"
                "  output z_types_pkg::word_t dout\n"
                ");\n"
                "`ifdef ENABLE_ADD\n"
                "  assign dout = din + 16'd1;\n"
                "`else\n"
                "  assign dout = din;\n"
                "`endif\n"
                "endmodule\n",
                encoding="utf-8",
            )
            fl_path = root / "design.f"
            fl_path.write_text(
                "+incdir+inc\n"
                "+define+ENABLE_ADD=1\n"
                "rtl/z_types_pkg.sv\n"
                "rtl/a_top.sv\n",
                encoding="utf-8",
            )

            with Host() as host:
                host.load_filelist(fl_path, relative_to_filelist=True)
                with host.take_snapshot() as snap:
                    with snap.build_graph("a_top") as graph:
                        self.assertIsNotNone(graph.find_entity("/a_top/dout"))
                        with graph.entities_arrow() as tbl:
                            by_path = {row["path"]: row for row in tbl.to_pylist()}
                            self.assertEqual(by_path["/a_top/dout"]["width"], 16)
                    report = snap.run_analysis(
                        top_module="a_top", flags=AnalysisFlags.ALL, worker_count=1
                    )
                    self.assertEqual(report.get("instances_analyzed"), 1)

                with self.assertRaises(SdkError) as missing_ctx:
                    host.load_filelist(root / "does_not_exist.f", relative_to_filelist=True)
                self.assertEqual(missing_ctx.exception.code, StatusCode.NOT_FOUND)

    def test_v12_run_analysis(self) -> None:
        analysis_sv = """\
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
"""
        with Host() as host:
            host.set_file("rtl/anl_top.sv", analysis_sv, Durability.LOW)
            with host.take_snapshot() as snap:
                report = snap.run_analysis(
                    top_module="anl_top", flags=AnalysisFlags.ALL, worker_count=2
                )
                self.assertEqual(report.get("instances_analyzed"), 1)
                self.assertGreaterEqual(report.get("procedures_analyzed", 0), 1)
                self.assertGreaterEqual(report.get("driver_records", 0), 1)
                self.assertEqual(report.get("case_statements_analyzed"), 1)
                self.assertEqual(report.get("assertions_analyzed"), 1)

                findings = report.get("findings", [])
                codes = {f["code"] for f in findings}
                self.assertIn("ANL-DRV-001", codes)
                self.assertIn("ANL-LAT-001", codes)
                self.assertIn("ANL-CAS-001", codes)
                self.assertIn("ANL-CAS-002", codes)
                for f in findings:
                    self.assertIn("IEEE 1800-2023", f.get("clause", ""))
                    self.assertIn("instance_path", f)
                    self.assertIn("symbol_name", f)

                # Flag-selective run: driver tracking only
                drv_report = snap.run_analysis(
                    top_module="anl_top",
                    flags=AnalysisFlags.DRIVER_TRACKING,
                    worker_count=1,
                )
                drv_codes = {f["code"] for f in drv_report.get("findings", [])}
                self.assertIn("ANL-DRV-001", drv_codes)
                self.assertNotIn("ANL-LAT-001", drv_codes)
                self.assertNotIn("ANL-CAS-001", drv_codes)

                # Mutating host supersedes snapshot -> CANCELLED
                host.set_file(
                    "rtl/anl_top.sv",
                    "module anl_top(input logic a); endmodule\n",
                    Durability.LOW,
                )
                with self.assertRaises(SdkError) as cancel_ctx:
                    snap.run_analysis(top_module="anl_top")
                self.assertEqual(cancel_ctx.exception.code, StatusCode.CANCELLED)

    def test_v12_multi_domain_loaders_and_validation(self) -> None:
        soc_sv = """\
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
"""
        clean_upf = """\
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
"""
        clean_sdc = "create_clock -name sys_clk -period 4.0 [get_ports clk]\n"
        clean_rdl = "addrmap csr_a { reg { field { sw = rw; } en[0]; } CTRL @ 0x0; };\n"
        clean_ipxact = (
            "<ipxact:memoryMap><ipxact:name>csr_b</ipxact:name>"
            "<ipxact:addressBlock><ipxact:name>blk</ipxact:name>"
            "<ipxact:baseAddress>0x100</ipxact:baseAddress><ipxact:width>32</ipxact:width>"
            "<ipxact:register><ipxact:name>STAT</ipxact:name>"
            "<ipxact:addressOffset>0x0</ipxact:addressOffset>"
            "<ipxact:field><ipxact:name>busy</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset>"
            "<ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>"
            "</ipxact:register></ipxact:addressBlock></ipxact:memoryMap>"
        )

        # 1) Clean multi-domain validation
        with Host() as host:
            host.set_file("rtl/md_top.sv", soc_sv, Durability.LOW)
            with host.take_snapshot() as snap, snap.build_graph("md_top") as graph:
                graph.load_upf(clean_upf)
                graph.load_sdc(clean_sdc, mode_name="func")
                graph.load_rdl(clean_rdl)
                graph.load_ipxact(clean_ipxact)

                clk_id = graph.find_entity("/md_top/clk")
                self.assertIsNotNone(clk_id)
                sdc_explain = graph.explain_overlay(clk_id, "sdc.clock:func", "period_ns")
                self.assertIn("4", str(sdc_explain))

                val = graph.validate_multi_domain()
                self.assertTrue(val.get("ok"))
                self.assertEqual(val.get("error_count"), 0)
                self.assertEqual(val.get("power_intents_loaded"), 1)
                self.assertEqual(val.get("sdc_modes_loaded"), 1)
                self.assertEqual(val.get("rdl_maps_loaded"), 2)

        # 2) Multi-domain violations (UPF + CPF + SDC + colliding RDL maps)
        bad_upf = """\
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
"""
        sample_cpf = (
            "set_cpf_version 2.0\n"
            "create_power_domain -name PD_CPF_AUX -default\n"
        )
        bad_sdc = "create_clock -name ghost_clk -period 10.0 [get_ports no_such_port]\n"
        rdl_map1 = "addrmap m1 { reg { field { sw = rw; } f0[0]; } R0 @ 0x0; };\n"
        rdl_map2 = "addrmap m2 { reg { field { sw = rw; } f1[0]; } R1 @ 0x0; };\n"

        with Host() as host:
            host.set_file("rtl/md_top.sv", soc_sv, Durability.LOW)
            with host.take_snapshot() as snap, snap.build_graph("md_top") as graph:
                graph.load_upf(bad_upf)
                graph.load_cpf(sample_cpf)
                graph.load_sdc(bad_sdc, mode_name="scan")
                graph.load_rdl(rdl_map1)
                graph.load_rdl(rdl_map2)

                val = graph.validate_multi_domain()
                self.assertFalse(val.get("ok"))
                self.assertGreater(val.get("error_count", 0), 0)
                self.assertEqual(val.get("power_intents_loaded"), 2)
                self.assertEqual(val.get("sdc_modes_loaded"), 1)
                self.assertEqual(val.get("rdl_maps_loaded"), 2)
                codes = {f["code"] for f in val.get("findings", [])}
                self.assertIn("LP-ISO-001", codes)
                self.assertIn("LP-PST-004", codes)
                self.assertIn("MD-PWR-ISO-001", codes)
                self.assertIn("MD-SDC-TGT-001", codes)
                self.assertIn("MD-RDL-OVL-002", codes)

    def test_v12_pcie7_real_soc_multi_domain_smoke(self) -> None:
        pcie7_root = Path("/Users/mkubavat/Silicon/git/pcie7")
        rtl_dir = pcie7_root / "rtl"
        rdl_file = pcie7_root / "rdl" / "pcie7_ep.rdl"
        if not rtl_dir.is_dir() or not rdl_file.is_file():
            self.skipTest(f"Real-SoC fixture not present at {pcie7_root}")

        sv_files = sorted(rtl_dir.glob("*.sv"))
        self.assertGreater(len(sv_files), 0)
        # Order packages ahead of modules via filelist ingestion.
        pkg_files = [p for p in sv_files if p.name.endswith("_pkg.sv")]
        mod_files = [p for p in sv_files if not p.name.endswith("_pkg.sv")]
        ordered_files = pkg_files + mod_files

        with tempfile.TemporaryDirectory() as tmpdir:
            fl_path = Path(tmpdir) / "pcie7.f"
            fl_path.write_text(
                "\n".join(str(p) for p in ordered_files) + "\n", encoding="utf-8"
            )
            rdl_text = rdl_file.read_text(encoding="utf-8")

            with Host() as host:
                host.load_filelist(fl_path, relative_to_filelist=False)
                with host.take_snapshot() as snap:
                    analysis = snap.run_analysis(
                        top_module="pcie7_ep_top",
                        flags=AnalysisFlags.ALL,
                        worker_count=2,
                    )
                    self.assertGreaterEqual(analysis.get("instances_analyzed", 0), 1)
                    self.assertIn("findings", analysis)

                    with snap.build_graph(top_module="pcie7_ep_top") as graph:
                        rtl_entities = graph.entity_count
                        self.assertGreater(rtl_entities, 0)

                        graph.load_rdl(rdl_text)
                        self.assertGreater(graph.entity_count, rtl_entities)

                        val = graph.validate_multi_domain()
                        self.assertEqual(val.get("rdl_maps_loaded"), 1)
                        self.assertIn("findings", val)

                        with graph.entities_arrow() as tbl:
                            self.assertTrue(tbl.is_valid)
                            self.assertEqual(tbl.row_count, graph.entity_count)
                            self.assertEqual(tbl.column_count, 6)

                        if pa is not None:
                            arr = pa.array(graph.entities_arrow())
                            self.assertIsInstance(arr, pa.StructArray)
                            self.assertEqual(len(arr), graph.entity_count)

    def test_entities_arrow_error_no_double_free(self) -> None:
        """Verify Graph.entities_arrow destroys out_err exactly once on failure."""
        destroyed_errors: list[int] = []
        destroyed_graphs: list[int] = []

        class FakeLib:
            def svsdk_graph_destroy(self, handle: int) -> None:
                destroyed_graphs.append(handle)

            def svsdk_graph_export_entities_arrow(
                self, handle: int, schema_p, array_p, err_out_p
            ) -> int:
                err_out_p._obj.value = 0xDEADBEEF
                return int(StatusCode.INTERNAL)

            def svsdk_error_code(self, err: int) -> int:
                return int(StatusCode.INTERNAL)

            def svsdk_error_message(self, err: int) -> bytes:
                return b"synthetic arrow export failure"

            def svsdk_error_destroy(self, err: int) -> None:
                destroyed_errors.append(err)

        with Graph(1234, lib=FakeLib()) as graph:  # type: ignore[arg-type]
            with self.assertRaises(SdkError) as ctx:
                graph.entities_arrow()
            self.assertEqual(ctx.exception.code, StatusCode.INTERNAL)
            self.assertIn("synthetic arrow export failure", ctx.exception.message)
        self.assertEqual(destroyed_errors, [0xDEADBEEF])
        self.assertEqual(destroyed_graphs, [1234])

    def test_entities_arrow_exception_cleans_up_arrow_pair(self) -> None:
        """Verify Graph.entities_arrow frees raw Arrow structs on unexpected exception."""
        destroyed_errors: list[int] = []

        class FailingLib:
            def svsdk_graph_destroy(self, handle: int) -> None:
                pass

            def svsdk_graph_export_entities_arrow(
                self, handle: int, schema_p, array_p, err_out_p
            ) -> int:
                err_out_p._obj.value = 0xCAFEBABE
                raise RuntimeError("boom during export")

            def svsdk_error_destroy(self, err: int) -> None:
                destroyed_errors.append(err)

        with Graph(5678, lib=FailingLib()) as graph:  # type: ignore[arg-type]
            with self.assertRaisesRegex(RuntimeError, "boom during export"):
                graph.entities_arrow()
        self.assertEqual(destroyed_errors, [0xCAFEBABE])

    def test_arrow_to_pylist_offset_nulls_and_null_buffer_guard(self) -> None:
        """Verify ArrowEntityTable.to_pylist respects offsets, validity bitmaps, and null buffers."""
        from svlang_sdk.arrow import alloc_arrow_pair

        # Build a synthetic StructArray with 2 columns: id ("I") and name ("u"),
        # length=3, with child_array.offset=1 and validity bitmaps marking row 1 null.
        # Underlying logical elements (indices 0..3):
        #   ids   = [999, 10, 20, 30]  with offset=1 -> [10, 20, 30]; bit 2 (row 1) = 0 -> [10, None, 30]
        #   names = ["skip", "alpha", "beta", "gamma"] with offset=1 -> ["alpha", "beta", "gamma"];
        #           bit 1 (row 0) = 0 -> [None, "beta", "gamma"]
        id_vals = (ctypes.c_uint32 * 4)(999, 10, 20, 30)
        # Bits for indices 0,1,2,3: 1, 1, 0, 1 -> 0b1011 = 0x0B
        id_valid = (ctypes.c_uint8 * 1)(0b00001011)
        id_bufs = (ctypes.c_void_p * 2)(
            ctypes.addressof(id_valid), ctypes.addressof(id_vals)
        )

        raw_str = b"skipalphabetagamma"
        str_buf = ctypes.create_string_buffer(raw_str)
        str_offsets = (ctypes.c_int32 * 5)(0, 4, 9, 13, 18)
        # Bits for indices 0,1,2,3: 1, 0, 1, 1 -> 0b1101 = 0x0D
        str_valid = (ctypes.c_uint8 * 1)(0b00001101)
        str_bufs = (ctypes.c_void_p * 3)(
            ctypes.addressof(str_valid),
            ctypes.addressof(str_offsets),
            ctypes.addressof(str_buf),
        )

        schema_ptr, array_ptr = alloc_arrow_pair()
        child_s0 = ArrowSchema(format=b"I", name=b"id")
        child_s1 = ArrowSchema(format=b"u", name=b"name")
        child_s_ptrs = (ctypes.POINTER(ArrowSchema) * 2)(
            ctypes.pointer(child_s0), ctypes.pointer(child_s1)
        )
        child_a0 = ArrowArray(
            length=3, null_count=1, offset=1, n_buffers=2, buffers=id_bufs
        )
        child_a1 = ArrowArray(
            length=3, null_count=1, offset=1, n_buffers=3, buffers=str_bufs
        )
        child_a_ptrs = (ctypes.POINTER(ArrowArray) * 2)(
            ctypes.pointer(child_a0), ctypes.pointer(child_a1)
        )

        root_schema = ctypes.cast(schema_ptr, ctypes.POINTER(ArrowSchema)).contents
        root_schema.format = b"+s"
        root_schema.name = b"entities"
        root_schema.n_children = 2
        root_schema.children = child_s_ptrs

        root_array = ctypes.cast(array_ptr, ctypes.POINTER(ArrowArray)).contents
        root_array.length = 3
        root_array.n_children = 2
        root_array.children = child_a_ptrs

        with ArrowEntityTable(schema_ptr, array_ptr) as tbl:
            rows = tbl.to_pylist()
            self.assertEqual(
                rows,
                [
                    {"id": 10, "name": None},
                    {"id": None, "name": "beta"},
                    {"id": 30, "name": "gamma"},
                ],
            )

        # Verify NULL buffers[1] raises ValueError rather than segfaulting.
        schema_ptr2, array_ptr2 = alloc_arrow_pair()
        bad_bufs = (ctypes.c_void_p * 2)(0, 0)
        bad_s0 = ArrowSchema(format=b"I", name=b"broken")
        bad_s_ptrs = (ctypes.POINTER(ArrowSchema) * 1)(ctypes.pointer(bad_s0))
        bad_a0 = ArrowArray(
            length=1, null_count=0, offset=0, n_buffers=2, buffers=bad_bufs
        )
        bad_a_ptrs = (ctypes.POINTER(ArrowArray) * 1)(ctypes.pointer(bad_a0))

        rs2 = ctypes.cast(schema_ptr2, ctypes.POINTER(ArrowSchema)).contents
        rs2.format = b"+s"
        rs2.n_children = 1
        rs2.children = bad_s_ptrs

        ra2 = ctypes.cast(array_ptr2, ctypes.POINTER(ArrowArray)).contents
        ra2.length = 1
        ra2.n_children = 1
        ra2.children = bad_a_ptrs

        with ArrowEntityTable(schema_ptr2, array_ptr2) as bad_tbl:
            with self.assertRaisesRegex(ValueError, "null data buffer"):
                bad_tbl.to_pylist()

        # Verify negative UTF-8 offset raises ValueError (no OOB ctypes read).
        schema_ptr3, array_ptr3 = alloc_arrow_pair()
        neg_offsets = (ctypes.c_int32 * 2)(-4, 2)
        neg_data = ctypes.create_string_buffer(b"ab")
        neg_bufs = (ctypes.c_void_p * 3)(
            0, ctypes.addressof(neg_offsets), ctypes.addressof(neg_data)
        )
        neg_s0 = ArrowSchema(format=b"u", name=b"bad_str")
        neg_s_ptrs = (ctypes.POINTER(ArrowSchema) * 1)(ctypes.pointer(neg_s0))
        neg_a0 = ArrowArray(
            length=1, null_count=0, offset=0, n_buffers=3, buffers=neg_bufs
        )
        neg_a_ptrs = (ctypes.POINTER(ArrowArray) * 1)(ctypes.pointer(neg_a0))
        rs3 = ctypes.cast(schema_ptr3, ctypes.POINTER(ArrowSchema)).contents
        rs3.format = b"+s"
        rs3.n_children = 1
        rs3.children = neg_s_ptrs
        ra3 = ctypes.cast(array_ptr3, ctypes.POINTER(ArrowArray)).contents
        ra3.length = 1
        ra3.n_children = 1
        ra3.children = neg_a_ptrs
        with ArrowEntityTable(schema_ptr3, array_ptr3) as neg_tbl:
            with self.assertRaisesRegex(ValueError, "invalid UTF-8 offsets"):
                neg_tbl.to_pylist()

        # Verify NULL UTF-8 data buffer with non-empty slice raises ValueError.
        schema_ptr4, array_ptr4 = alloc_arrow_pair()
        pos_offsets = (ctypes.c_int32 * 2)(0, 2)
        null_str_bufs = (ctypes.c_void_p * 3)(0, ctypes.addressof(pos_offsets), 0)
        ns_s0 = ArrowSchema(format=b"u", name=b"null_str")
        ns_s_ptrs = (ctypes.POINTER(ArrowSchema) * 1)(ctypes.pointer(ns_s0))
        ns_a0 = ArrowArray(
            length=1, null_count=0, offset=0, n_buffers=3, buffers=null_str_bufs
        )
        ns_a_ptrs = (ctypes.POINTER(ArrowArray) * 1)(ctypes.pointer(ns_a0))
        rs4 = ctypes.cast(schema_ptr4, ctypes.POINTER(ArrowSchema)).contents
        rs4.format = b"+s"
        rs4.n_children = 1
        rs4.children = ns_s_ptrs
        ra4 = ctypes.cast(array_ptr4, ctypes.POINTER(ArrowArray)).contents
        ra4.length = 1
        ra4.n_children = 1
        ra4.children = ns_a_ptrs
        with ArrowEntityTable(schema_ptr4, array_ptr4) as ns_tbl:
            with self.assertRaisesRegex(ValueError, "null data buffer"):
                ns_tbl.to_pylist()


if __name__ == "__main__":
    unittest.main()
