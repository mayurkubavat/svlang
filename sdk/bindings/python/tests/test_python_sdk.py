"""End-to-end test suite for the zero-build-dependency svlang Python SDK."""

from __future__ import annotations

import ctypes
import gc
import tempfile
import unittest
from pathlib import Path

from svlang_sdk import (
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
    def test_abi_version_and_all_39_symbols_bound(self) -> None:
        self.assertEqual(abi_version(), (1, 1))
        self.assertEqual(len(BOUND_SYMBOLS), 39)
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


if __name__ == "__main__":
    unittest.main()
