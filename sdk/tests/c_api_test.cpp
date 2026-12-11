#include "svsdk/c_api.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include "svsdk/arrow_abi.h"
#include "svsdk/plugin_abi.h"
#include "svsdk/session.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

constexpr const char* kMultiDomainSv = R"sv(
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
)sv";

constexpr const char* kMultiDomainUpf = R"upf(
upf_version 3.1
create_power_domain PD_TOP -include_scope
create_power_domain PD_A -elements {u_a}
create_power_domain PD_B -elements {u_b}
set_isolation iso_a -domain PD_A -clamp_value 0 -isolation_signal iso_en
)upf";

struct TestCPluginState {
  uint32_t run_count = 0;
  size_t seen_entities = 0;
  bool should_fail = false;
};

svsdk_status_t TestCPluginPass(svsdk_graph_t* graph, void* user_data) {
  auto* state = static_cast<TestCPluginState*>(user_data);
  if (state == nullptr || graph == nullptr) {
    return SVSDK_ERR_INVALID_ARG;
  }
  ++state->run_count;
  state->seen_entities = svsdk_graph_entity_count(graph);
  if (state->should_fail) {
    return SVSDK_ERR_INTERNAL;
  }
  uint32_t top_id = 0;
  if (svsdk_graph_find_entity(graph, "/top", &top_id) == SVSDK_OK) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_apply_overlay_str(graph, top_id, "plugin:test.c_pass",
                                                            "test.audit", "verdict", "clean", &err);
    if (st != SVSDK_OK) {
      svsdk_error_destroy(err);
      return st;
    }
  }
  return SVSDK_OK;
}

void TestVersionAndNullSafety() {
  uint32_t major = 99;
  uint32_t minor = 99;
  svsdk_abi_version(&major, &minor);
  TEST_CHECK(major == SVSDK_ABI_VERSION_MAJOR);
  TEST_CHECK(minor == SVSDK_ABI_VERSION_MINOR);
  svsdk_abi_version(nullptr, nullptr);

  TEST_CHECK(svsdk_error_code(nullptr) == SVSDK_OK);
  TEST_CHECK(std::string_view(svsdk_error_message(nullptr)).empty());
  svsdk_error_destroy(nullptr);
  svsdk_string_destroy(nullptr);
  svsdk_host_destroy(nullptr);
  svsdk_snapshot_destroy(nullptr);
  svsdk_graph_destroy(nullptr);
  svsdk_change_destroy(nullptr);
  svsdk_registry_destroy(nullptr);

  TEST_CHECK(svsdk_host_revision(nullptr) == 0u);
  TEST_CHECK(svsdk_snapshot_revision(nullptr) == 0u);
  TEST_CHECK(!svsdk_snapshot_is_cancelled(nullptr));
  TEST_CHECK(svsdk_graph_entity_count(nullptr) == 0u);

  svsdk_error_t* err = nullptr;
  TEST_CHECK(svsdk_host_set_file(nullptr, "a.sv", "", 0, SVSDK_DURABILITY_LOW, &err) ==
             SVSDK_ERR_INVALID_ARG);
  TEST_CHECK(err != nullptr);
  TEST_CHECK(svsdk_error_code(err) == SVSDK_ERR_INVALID_ARG);
  TEST_CHECK(!std::string_view(svsdk_error_message(err)).empty());
  svsdk_error_destroy(err);
}

void TestHostSnapshotAndPendingWriteCancellation() {
  svsdk_host_t* host = svsdk_host_create();
  TEST_CHECK(host != nullptr);
  TEST_CHECK(svsdk_host_revision(host) == 0u);

  const std::string_view sv1 = "module top(input logic a, output logic y); assign y = a; endmodule";
  svsdk_error_t* err = nullptr;
  TEST_CHECK(svsdk_host_set_file(host, "rtl/top.sv", sv1.data(), sv1.size(), SVSDK_DURABILITY_LOW,
                                 &err) == SVSDK_OK);
  TEST_CHECK(err == nullptr);
  const uint64_t rev1 = svsdk_host_revision(host);
  TEST_CHECK(rev1 == 1u);

  // Invalid durability rejected.
  TEST_CHECK(svsdk_host_set_file(host, "rtl/bad.sv", sv1.data(), sv1.size(), 99u, &err) ==
             SVSDK_ERR_INVALID_ARG);
  TEST_CHECK(err != nullptr);
  svsdk_error_destroy(err);

  svsdk_snapshot_t* snap1 = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(host, &snap1, &err) == SVSDK_OK);
  TEST_CHECK(snap1 != nullptr);
  TEST_CHECK(svsdk_snapshot_revision(snap1) == rev1);
  TEST_CHECK(!svsdk_snapshot_is_cancelled(snap1));

  // Mutating host supersedes snap1 (`CancelReason::kPendingWrite`).
  const std::string_view sv2 =
      "module top(input logic a, output logic y); assign y = ~a; endmodule";
  TEST_CHECK(svsdk_host_set_file(host, "rtl/top.sv", sv2.data(), sv2.size(),
                                 SVSDK_DURABILITY_MEDIUM, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_revision(host) == 2u);
  TEST_CHECK(svsdk_snapshot_is_cancelled(snap1));

  // Operations on cancelled snapshot must return SVSDK_ERR_CANCELLED.
  svsdk_graph_t* cancelled_graph = nullptr;
  TEST_CHECK(svsdk_snapshot_build_graph(snap1, "top", &cancelled_graph, &err) ==
             SVSDK_ERR_CANCELLED);
  TEST_CHECK(cancelled_graph == nullptr);
  TEST_CHECK(err != nullptr && svsdk_error_code(err) == SVSDK_ERR_CANCELLED);
  svsdk_error_destroy(err);

  char* cancelled_lint = nullptr;
  TEST_CHECK(svsdk_snapshot_lint_file_json(snap1, "rtl/top.sv", &cancelled_lint, &err) ==
             SVSDK_ERR_CANCELLED);
  TEST_CHECK(cancelled_lint == nullptr);
  TEST_CHECK(err != nullptr && svsdk_error_code(err) == SVSDK_ERR_CANCELLED);
  svsdk_error_destroy(err);

  // Remove file bumps revision and works cleanly.
  TEST_CHECK(svsdk_host_remove_file(host, "rtl/top.sv", &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_revision(host) == 3u);

  svsdk_snapshot_destroy(snap1);
  svsdk_host_destroy(host);
}

void TestGraphOverlaysErrorsAndArrowCDataInterface() {
  svsdk_host_t* host = svsdk_host_create();
  TEST_CHECK(host != nullptr);

  svsdk_error_t* err = nullptr;
  TEST_CHECK(svsdk_host_set_file(host, "rtl/top.sv", kMultiDomainSv, std::strlen(kMultiDomainSv),
                                 SVSDK_DURABILITY_LOW, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_set_file(host, "pwr/top.upf", kMultiDomainUpf, std::strlen(kMultiDomainUpf),
                                 SVSDK_DURABILITY_HIGH, &err) == SVSDK_OK);

  svsdk_snapshot_t* snap = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(host, &snap, &err) == SVSDK_OK);

  svsdk_graph_t* graph = nullptr;
  TEST_CHECK(svsdk_snapshot_build_graph(snap, "top", &graph, &err) == SVSDK_OK);
  TEST_CHECK(graph != nullptr);
  const size_t count = svsdk_graph_entity_count(graph);
  TEST_CHECK(count >= 6u);

  uint32_t top_id = 0;
  uint32_t y_id = 0;
  uint32_t ua_id = 0;
  TEST_CHECK(svsdk_graph_find_entity(graph, "/top", &top_id) == SVSDK_OK);
  TEST_CHECK(svsdk_graph_find_entity(graph, "/top/y", &y_id) == SVSDK_OK);
  TEST_CHECK(svsdk_graph_find_entity(graph, "/top/u_a", &ua_id) == SVSDK_OK);
  TEST_CHECK(svsdk_graph_find_entity(graph, "/top/does_not_exist", &y_id) == SVSDK_ERR_NOT_FOUND);

  // JSON exports.
  char* entities_json = nullptr;
  TEST_CHECK(svsdk_graph_export_entities_json(graph, 256, 65536, &entities_json, &err) == SVSDK_OK);
  TEST_CHECK(entities_json != nullptr);
  TEST_CHECK(std::string_view(entities_json).find("/top/y") != std::string_view::npos);
  svsdk_string_destroy(entities_json);

  char* cone_json = nullptr;
  TEST_CHECK(svsdk_graph_fanin_cone_json(graph, y_id, 8, 256, 65536, &cone_json, &err) == SVSDK_OK);
  TEST_CHECK(cone_json != nullptr);
  TEST_CHECK(std::string_view(cone_json).find("\"nodes\"") != std::string_view::npos);
  svsdk_string_destroy(cone_json);

  // Out-of-range entity id returns SVSDK_ERR_NOT_FOUND.
  char* bad_cone = nullptr;
  TEST_CHECK(svsdk_graph_fanin_cone_json(graph, 999999u, 4, 32, 4096, &bad_cone, &err) ==
             SVSDK_ERR_NOT_FOUND);
  TEST_CHECK(bad_cone == nullptr && err != nullptr);
  svsdk_error_destroy(err);

  // Explain UPF overlay applied on `/top/u_a`.
  char* explain_json = nullptr;
  TEST_CHECK(svsdk_graph_explain_overlay_json(graph, ua_id, "upf.power_domain", "domain",
                                              &explain_json, &err) == SVSDK_OK);
  TEST_CHECK(explain_json != nullptr);
  TEST_CHECK(std::string_view(explain_json).find("PD_A") != std::string_view::npos);
  svsdk_string_destroy(explain_json);

  // Power crossings JSON.
  char* crossings_json = nullptr;
  TEST_CHECK(svsdk_graph_power_crossings_json(graph, &crossings_json, &err) == SVSDK_OK);
  TEST_CHECK(crossings_json != nullptr);
  TEST_CHECK(std::string_view(crossings_json).find("\"crossings\"") != std::string_view::npos);
  svsdk_string_destroy(crossings_json);

  // Zero-copy Apache Arrow C Data Interface export & full buffer verification.
  ArrowSchema schema{};
  ArrowArray array{};
  TEST_CHECK(svsdk_graph_export_entities_arrow(graph, &schema, &array, &err) == SVSDK_OK);
  TEST_CHECK(std::string_view(schema.format) == "+s");
  TEST_CHECK(schema.n_children == 6);
  TEST_CHECK(array.length == static_cast<int64_t>(count));
  TEST_CHECK(array.null_count == 0);
  TEST_CHECK(array.n_buffers == 1);
  TEST_CHECK(array.n_children == 6);
  TEST_CHECK(schema.release != nullptr);
  TEST_CHECK(array.release != nullptr);

  TEST_CHECK(std::string_view(schema.children[0]->name) == "entity_id");
  TEST_CHECK(std::string_view(schema.children[0]->format) == "I");
  TEST_CHECK(std::string_view(schema.children[1]->name) == "parent_id");
  TEST_CHECK(std::string_view(schema.children[1]->format) == "I");
  TEST_CHECK(std::string_view(schema.children[2]->name) == "kind");
  TEST_CHECK(std::string_view(schema.children[2]->format) == "u");
  TEST_CHECK(std::string_view(schema.children[3]->name) == "name");
  TEST_CHECK(std::string_view(schema.children[3]->format) == "u");
  TEST_CHECK(std::string_view(schema.children[4]->name) == "path");
  TEST_CHECK(std::string_view(schema.children[4]->format) == "u");
  TEST_CHECK(std::string_view(schema.children[5]->name) == "width");
  TEST_CHECK(std::string_view(schema.children[5]->format) == "I");

  const auto* id_col = static_cast<const uint32_t*>(array.children[0]->buffers[1]);
  const auto* path_offsets = static_cast<const int32_t*>(array.children[4]->buffers[1]);
  const auto* path_data = static_cast<const char*>(array.children[4]->buffers[2]);
  const auto* width_col = static_cast<const uint32_t*>(array.children[5]->buffers[1]);
  bool saw_top_y = false;
  for (size_t i = 0; i < count; ++i) {
    TEST_CHECK(id_col[i] == static_cast<uint32_t>(i));
    const std::string_view path(path_data + path_offsets[i],
                                static_cast<size_t>(path_offsets[i + 1] - path_offsets[i]));
    if (path == "/top/y") {
      saw_top_y = true;
      TEST_CHECK(width_col[i] == 8u);
    }
  }
  TEST_CHECK(saw_top_y);

  // Test independent child stealing (like PyArrow/nanoarrow moving a column out before parent
  // release) to verify shared buffer lifetime is ASan+UBSan leak- and UAF-free.
  ArrowArray stolen_path_col = *array.children[4];
  array.children[4]->release = nullptr;
  array.release(&array);
  schema.release(&schema);
  TEST_CHECK(array.release == nullptr);
  TEST_CHECK(schema.release == nullptr);

  const auto* stolen_offsets = static_cast<const int32_t*>(stolen_path_col.buffers[1]);
  const auto* stolen_chars = static_cast<const char*>(stolen_path_col.buffers[2]);
  const std::string_view first_path(stolen_chars + stolen_offsets[0],
                                    static_cast<size_t>(stolen_offsets[1] - stolen_offsets[0]));
  TEST_CHECK(!first_path.empty());
  stolen_path_col.release(&stolen_path_col);
  TEST_CHECK(stolen_path_col.release == nullptr);

  // Parse error & elaboration error status mapping.
  svsdk_host_t* err_host = svsdk_host_create();
  const std::string_view bad_sv = "module broken(input ;;; endmodule";
  TEST_CHECK(svsdk_host_set_file(err_host, "bad.sv", bad_sv.data(), bad_sv.size(),
                                 SVSDK_DURABILITY_LOW, &err) == SVSDK_OK);
  svsdk_snapshot_t* bad_snap = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(err_host, &bad_snap, &err) == SVSDK_OK);
  svsdk_graph_t* bad_graph = nullptr;
  TEST_CHECK(svsdk_snapshot_build_graph(bad_snap, nullptr, &bad_graph, &err) == SVSDK_ERR_PARSE);
  TEST_CHECK(bad_graph == nullptr && err != nullptr && svsdk_error_code(err) == SVSDK_ERR_PARSE);
  svsdk_error_destroy(err);
  svsdk_snapshot_destroy(bad_snap);

  const std::string_view ok_sv = "module existing(input logic a); endmodule";
  TEST_CHECK(svsdk_host_set_file(err_host, "bad.sv", ok_sv.data(), ok_sv.size(),
                                 SVSDK_DURABILITY_LOW, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_snapshot_take(err_host, &bad_snap, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_snapshot_build_graph(bad_snap, "missing_top", &bad_graph, &err) ==
             SVSDK_ERR_ELAB);
  TEST_CHECK(bad_graph == nullptr && err != nullptr && svsdk_error_code(err) == SVSDK_ERR_ELAB);
  svsdk_error_destroy(err);
  svsdk_snapshot_destroy(bad_snap);

  // Empty-graph Arrow export (0 rows, clean release).
  TEST_CHECK(svsdk_host_remove_file(err_host, "bad.sv", &err) == SVSDK_OK);
  svsdk_snapshot_t* empty_snap = nullptr;
  svsdk_graph_t* empty_graph = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(err_host, &empty_snap, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_snapshot_build_graph(empty_snap, nullptr, &empty_graph, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_graph_entity_count(empty_graph) == 0u);
  ArrowSchema empty_schema{};
  ArrowArray empty_array{};
  TEST_CHECK(svsdk_graph_export_entities_arrow(empty_graph, &empty_schema, &empty_array, &err) ==
             SVSDK_OK);
  TEST_CHECK(empty_array.length == 0);
  empty_array.release(&empty_array);
  empty_schema.release(&empty_schema);
  svsdk_graph_destroy(empty_graph);
  svsdk_snapshot_destroy(empty_snap);
  svsdk_host_destroy(err_host);

  svsdk_graph_destroy(graph);
  svsdk_snapshot_destroy(snap);
  svsdk_host_destroy(host);
}

void TestLintAndTransactionalAtomicChange() {
  svsdk_host_t* host = svsdk_host_create();
  const std::string src = "module t(output reg q);\n  assign q = 1'b0;\nendmodule\n";
  svsdk_error_t* err = nullptr;
  TEST_CHECK(svsdk_host_set_file(host, "rtl/t.sv", src.data(), src.size(), SVSDK_DURABILITY_LOW,
                                 &err) == SVSDK_OK);

  svsdk_snapshot_t* snap1 = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(host, &snap1, &err) == SVSDK_OK);

  // Lint file JSON.
  char* lint_json = nullptr;
  TEST_CHECK(svsdk_snapshot_lint_file_json(snap1, "rtl/t.sv", &lint_json, &err) == SVSDK_OK);
  TEST_CHECK(lint_json != nullptr);
  TEST_CHECK(std::string_view(lint_json).find("findings") != std::string_view::npos);
  svsdk_string_destroy(lint_json);

  char* missing_lint = nullptr;
  TEST_CHECK(svsdk_snapshot_lint_file_json(snap1, "rtl/missing.sv", &missing_lint, &err) ==
             SVSDK_ERR_NOT_FOUND);
  TEST_CHECK(missing_lint == nullptr && err != nullptr);
  svsdk_error_destroy(err);

  // Transactional AtomicChange: replace `reg` with `logic` safely.
  const size_t reg_pos = src.find("reg");
  TEST_CHECK(reg_pos != std::string::npos);

  svsdk_change_t* change = svsdk_change_create("use-logic");
  TEST_CHECK(change != nullptr);
  TEST_CHECK(svsdk_change_add_edit(change, "rtl/t.sv", static_cast<uint32_t>(reg_pos), 3u, "logic",
                                   false, "SVL-STY-001") == SVSDK_OK);

  char* preview_json = nullptr;
  TEST_CHECK(svsdk_change_preview_json(change, snap1, false, true, &preview_json, &err) ==
             SVSDK_OK);
  TEST_CHECK(preview_json != nullptr);
  TEST_CHECK(std::string_view(preview_json).find("\"ok\": true") != std::string_view::npos);
  TEST_CHECK(std::string_view(preview_json).find("+module t(output logic q);") !=
             std::string_view::npos);
  svsdk_string_destroy(preview_json);

  // Apply to host: bumps revision and cancels snap1.
  char* apply_json = nullptr;
  TEST_CHECK(svsdk_change_apply_to_host(change, host, false, true, &apply_json, &err) == SVSDK_OK);
  TEST_CHECK(apply_json != nullptr);
  TEST_CHECK(svsdk_host_revision(host) == 2u);
  TEST_CHECK(svsdk_snapshot_is_cancelled(snap1));
  svsdk_string_destroy(apply_json);
  svsdk_change_destroy(change);
  svsdk_snapshot_destroy(snap1);

  // Conflicting edit (introduces syntax error) must be rejected without bumping host revision.
  svsdk_change_t* bad_change = svsdk_change_create("broken-syntax");
  TEST_CHECK(svsdk_change_add_edit(bad_change, "rtl/t.sv", 0u, 6u, "module(((", false,
                                   "TEST-001") == SVSDK_OK);
  char* conflict_json = nullptr;
  TEST_CHECK(svsdk_change_apply_to_host(bad_change, host, false, true, &conflict_json, &err) ==
             SVSDK_ERR_CONFLICT);
  TEST_CHECK(err != nullptr && svsdk_error_code(err) == SVSDK_ERR_CONFLICT);
  TEST_CHECK(conflict_json != nullptr);
  TEST_CHECK(std::string_view(conflict_json).find("introduces_parse_error") !=
             std::string_view::npos);
  TEST_CHECK(svsdk_host_revision(host) == 2u);
  svsdk_error_destroy(err);
  svsdk_string_destroy(conflict_json);
  svsdk_change_destroy(bad_change);

  // Unsafe edit rejected unless allow_unsafe == true.
  svsdk_change_t* unsafe_change = svsdk_change_create("unsafe-edit");
  TEST_CHECK(svsdk_change_add_edit(unsafe_change, "rtl/t.sv", 0u, 0u, "/* comment */\n", true,
                                   "TEST-002") == SVSDK_OK);
  char* unsafe_reject_json = nullptr;
  TEST_CHECK(svsdk_change_apply_to_host(unsafe_change, host, false, true, &unsafe_reject_json,
                                        &err) == SVSDK_ERR_CONFLICT);
  TEST_CHECK(err != nullptr);
  svsdk_error_destroy(err);
  svsdk_string_destroy(unsafe_reject_json);
  TEST_CHECK(svsdk_host_revision(host) == 2u);

  char* unsafe_ok_json = nullptr;
  TEST_CHECK(svsdk_change_apply_to_host(unsafe_change, host, true, true, &unsafe_ok_json, &err) ==
             SVSDK_OK);
  TEST_CHECK(svsdk_host_revision(host) == 3u);
  svsdk_string_destroy(unsafe_ok_json);
  svsdk_change_destroy(unsafe_change);

  svsdk_host_destroy(host);
}

void TestCPluginRegistryAndPasses() {
  svsdk_host_t* host = svsdk_host_create();
  svsdk_error_t* err = nullptr;
  TEST_CHECK(svsdk_host_set_file(host, "rtl/top.sv", kMultiDomainSv, std::strlen(kMultiDomainSv),
                                 SVSDK_DURABILITY_LOW, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_set_file(host, "pwr/top.upf", kMultiDomainUpf, std::strlen(kMultiDomainUpf),
                                 SVSDK_DURABILITY_HIGH, &err) == SVSDK_OK);

  svsdk_snapshot_t* snap = nullptr;
  svsdk_graph_t* graph = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(host, &snap, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_snapshot_build_graph(snap, "top", &graph, &err) == SVSDK_OK);

  svsdk_registry_t* reg = svsdk_registry_create();
  TEST_CHECK(reg != nullptr);
  TEST_CHECK(svsdk_registry_register_builtins(reg, &err) == SVSDK_OK);

  // ABI mismatch, wrong struct_size, non-zero reserved padding all rejected.
  svsdk_plugin_descriptor_v1 bad_desc{};
  bad_desc.abi_version = 99u;
  bad_desc.struct_size = sizeof(svsdk_plugin_descriptor_v1);
  bad_desc.id = "bad.abi";
  TEST_CHECK(svsdk_registry_register_c_plugin(reg, &bad_desc, &err) == SVSDK_ERR_INVALID_ARG);
  svsdk_error_destroy(err);

  bad_desc.abi_version = SVSDK_PLUGIN_ABI_VERSION;
  bad_desc.struct_size = 16u;
  TEST_CHECK(svsdk_registry_register_c_plugin(reg, &bad_desc, &err) == SVSDK_ERR_INVALID_ARG);
  svsdk_error_destroy(err);

  bad_desc.struct_size = sizeof(svsdk_plugin_descriptor_v1);
  bad_desc.reserved[7] = 1u;
  TEST_CHECK(svsdk_registry_register_c_plugin(reg, &bad_desc, &err) == SVSDK_ERR_INVALID_ARG);
  svsdk_error_destroy(err);

  // Register valid C plugin pass.
  TestCPluginState state{};
  svsdk_plugin_descriptor_v1 desc{};
  desc.abi_version = SVSDK_PLUGIN_ABI_VERSION;
  desc.struct_size = sizeof(svsdk_plugin_descriptor_v1);
  desc.id = "test.c_audit";
  desc.name = "Test C Audit Plugin";
  desc.version = "1.2.3";
  desc.capabilities = static_cast<uint32_t>(SVSDK_CAP_PASS | SVSDK_CAP_OVERLAY_SCHEMA);
  desc.on_pass = &TestCPluginPass;
  desc.user_data = &state;
  TEST_CHECK(svsdk_registry_register_c_plugin(reg, &desc, &err) == SVSDK_OK);

  // Duplicate id rejected.
  TEST_CHECK(svsdk_registry_register_c_plugin(reg, &desc, &err) == SVSDK_ERR_INVALID_ARG);
  svsdk_error_destroy(err);

  // List JSON contains builtins + custom C plugin.
  char* list_json = nullptr;
  TEST_CHECK(svsdk_registry_list_json(reg, &list_json, &err) == SVSDK_OK);
  TEST_CHECK(list_json != nullptr);
  TEST_CHECK(std::string_view(list_json).find("svlang.frontend.sv") != std::string_view::npos);
  TEST_CHECK(std::string_view(list_json).find("test.c_audit") != std::string_view::npos);
  svsdk_string_destroy(list_json);

  // Run all passes.
  TEST_CHECK(svsdk_registry_run_passes(reg, graph, &err) == SVSDK_OK);
  TEST_CHECK(state.run_count == 1u);
  TEST_CHECK(state.seen_entities == svsdk_graph_entity_count(graph));

  // Verify C plugin's overlay annotation persisted on `/top`.
  uint32_t top_id = 0;
  TEST_CHECK(svsdk_graph_find_entity(graph, "/top", &top_id) == SVSDK_OK);
  char* explain_json = nullptr;
  TEST_CHECK(svsdk_graph_explain_overlay_json(graph, top_id, "test.audit", "verdict", &explain_json,
                                              &err) == SVSDK_OK);
  TEST_CHECK(explain_json != nullptr);
  TEST_CHECK(std::string_view(explain_json).find("\"clean\"") != std::string_view::npos);
  svsdk_string_destroy(explain_json);

  // Verify C plugin failure status propagates cleanly.
  state.should_fail = true;
  TEST_CHECK(svsdk_registry_run_passes(reg, graph, &err) == SVSDK_ERR_INTERNAL);
  TEST_CHECK(err != nullptr);
  svsdk_error_destroy(err);

  svsdk_registry_destroy(reg);
  svsdk_graph_destroy(graph);
  svsdk_snapshot_destroy(snap);
  svsdk_host_destroy(host);
}

void TestCpp23RaiiSessionFacade() {
  svsdk::Host host;
  TEST_CHECK(host.Valid());
  TEST_CHECK(host.Revision() == 0u);

  const std::string sv_src =
      "module top(input logic [15:0] x, output logic [15:0] z);\n"
      "  assign z = x + 16'd1;\n"
      "endmodule\n";
  TEST_CHECK(host.SetFile("top.sv", sv_src).has_value());
  TEST_CHECK(host.Revision() == 1u);

  auto snap_res = host.TakeSnapshot();
  TEST_CHECK(snap_res.has_value());
  svsdk::Snapshot snap = std::move(*snap_res);
  TEST_CHECK(snap.Revision() == 1u);
  TEST_CHECK(!snap.IsCancelled());

  auto graph_res = snap.BuildGraph("top");
  TEST_CHECK(graph_res.has_value());
  svsdk::Graph graph = std::move(*graph_res);
  TEST_CHECK(graph.EntityCount() >= 3u);

  const auto z_id = graph.FindEntity("/top/z");
  TEST_CHECK(z_id.has_value());

  auto arrow_res = graph.ExportEntitiesArrow();
  TEST_CHECK(arrow_res.has_value());
  svsdk::ArrowTable table = std::move(*arrow_res);
  TEST_CHECK(table.Valid());
  TEST_CHECK(table.RowCount() == graph.EntityCount());
  TEST_CHECK(table.ColumnCount() == 6u);
  TEST_CHECK(table.ColumnName(4) == "path");
  TEST_CHECK(table.ColumnFormat(5) == "I");

  // Move-assign ArrowTable to exercise RAII transfer.
  svsdk::ArrowTable moved_table;
  moved_table = std::move(table);
  TEST_CHECK(!table.Valid());
  TEST_CHECK(moved_table.Valid());

  bool found_z = false;
  for (size_t i = 0; i < moved_table.RowCount(); ++i) {
    if (moved_table.PathAt(i) == "/top/z") {
      found_z = true;
      TEST_CHECK(moved_table.NameAt(i) == "z");
      TEST_CHECK(moved_table.WidthAt(i) == 16u);
      TEST_CHECK(moved_table.EntityIdAt(i) == *z_id);
      TEST_CHECK(moved_table.ParentIdAt(i).has_value());
      TEST_CHECK(moved_table.KindAt(i).has_value());
    }
  }
  TEST_CHECK(found_z);

  // Lint + AtomicChange through RAII facade.
  auto lint_res = snap.LintFileJson("top.sv");
  TEST_CHECK(lint_res.has_value());

  svsdk::AtomicChange ch("bump-const");
  const size_t pos = sv_src.find("16'd1");
  TEST_CHECK(pos != std::string::npos);
  TEST_CHECK(ch.AddEdit("top.sv", static_cast<uint32_t>(pos), 5u, "16'd2").has_value());
  auto preview = ch.PreviewJson(snap);
  TEST_CHECK(preview.has_value());
  TEST_CHECK(preview->find("\"ok\": true") != std::string::npos);

  auto applied = ch.ApplyToHost(host);
  TEST_CHECK(applied.has_value());
  TEST_CHECK(host.Revision() == 2u);
  TEST_CHECK(snap.IsCancelled());

  // Registry RAII facade.
  svsdk::Registry reg;
  TEST_CHECK(reg.RegisterBuiltins().has_value());
  auto list_json = reg.ListJson();
  TEST_CHECK(list_json.has_value());
  TEST_CHECK(list_json->find("svlang.pass.power_crossings") != std::string::npos);
  TEST_CHECK(reg.RunPasses(graph).has_value());
}

void TestCAbiSdcMbistAndRdlOverlapValidation() {
  svsdk_error_t* err = nullptr;
  svsdk_host_t* host = svsdk_host_create();
  TEST_CHECK(host != nullptr);

  const std::string sv_src =
      "module soc(input logic clk, input logic [7:0] din, output logic [7:0] dout);\n"
      "  assign dout = din;\n"
      "endmodule\n";
  const std::string func_sdc = "create_clock -name clk_func -period 5.0 [get_ports clk]\n";
  const std::string scan_sdc = "create_clock -name clk_scan -period 25.0 [get_ports clk]\n";
  const std::string mbist_sdc = "create_clock -name clk_mbist -period 10.0 [get_ports clk]\n";
  const std::string good_rdl =
      "addrmap soc_csr { reg { field { sw = rw; } en[0]; } CTRL @ 0x0; };\n";

  TEST_CHECK(svsdk_host_set_file(host, "soc.sv", sv_src.data(), sv_src.size(), SVSDK_DURABILITY_LOW,
                                 &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_set_file(host, "constraints/func.sdc", func_sdc.data(), func_sdc.size(),
                                 SVSDK_DURABILITY_MEDIUM, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_set_file(host, "constraints/scan.sdc", scan_sdc.data(), scan_sdc.size(),
                                 SVSDK_DURABILITY_MEDIUM, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_set_file(host, "constraints/mbist.sdc", mbist_sdc.data(), mbist_sdc.size(),
                                 SVSDK_DURABILITY_MEDIUM, &err) == SVSDK_OK);
  TEST_CHECK(svsdk_host_set_file(host, "soc.rdl", good_rdl.data(), good_rdl.size(),
                                 SVSDK_DURABILITY_HIGH, &err) == SVSDK_OK);

  svsdk_snapshot_t* snap = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(host, &snap, &err) == SVSDK_OK);
  svsdk_graph_t* graph = nullptr;
  TEST_CHECK(svsdk_snapshot_build_graph(snap, "soc", &graph, &err) == SVSDK_OK);
  TEST_CHECK(graph != nullptr);

  uint32_t clk_id = 0;
  TEST_CHECK(svsdk_graph_find_entity(graph, "/soc/clk", &clk_id) == SVSDK_OK);

  char* func_json = nullptr;
  TEST_CHECK(svsdk_graph_explain_overlay_json(graph, clk_id, "sdc.clock:func", "period_ns",
                                              &func_json, &err) == SVSDK_OK);
  TEST_CHECK(func_json != nullptr &&
             std::string_view(func_json).find("5") != std::string_view::npos);
  svsdk_string_destroy(func_json);

  char* scan_json = nullptr;
  TEST_CHECK(svsdk_graph_explain_overlay_json(graph, clk_id, "sdc.clock:scan", "period_ns",
                                              &scan_json, &err) == SVSDK_OK);
  TEST_CHECK(scan_json != nullptr &&
             std::string_view(scan_json).find("25") != std::string_view::npos);
  svsdk_string_destroy(scan_json);

  char* mbist_json = nullptr;
  TEST_CHECK(svsdk_graph_explain_overlay_json(graph, clk_id, "sdc.clock:mbist", "period_ns",
                                              &mbist_json, &err) == SVSDK_OK);
  TEST_CHECK(mbist_json != nullptr &&
             std::string_view(mbist_json).find("10") != std::string_view::npos);
  svsdk_string_destroy(mbist_json);

  svsdk_graph_destroy(graph);
  svsdk_snapshot_destroy(snap);

  // Overlapping RDL field must fail closed in `svsdk_snapshot_build_graph`.
  const std::string bad_rdl =
      "addrmap soc_csr { reg { field {} a[7:0]; field {} b[11:4]; } CTRL @ 0x0; };\n";
  TEST_CHECK(svsdk_host_set_file(host, "soc.rdl", bad_rdl.data(), bad_rdl.size(),
                                 SVSDK_DURABILITY_HIGH, &err) == SVSDK_OK);
  svsdk_snapshot_t* bad_rdl_snap = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(host, &bad_rdl_snap, &err) == SVSDK_OK);
  svsdk_graph_t* bad_rdl_graph = nullptr;
  TEST_CHECK(svsdk_snapshot_build_graph(bad_rdl_snap, "soc", &bad_rdl_graph, &err) ==
             SVSDK_ERR_PARSE);
  TEST_CHECK(bad_rdl_graph == nullptr && err != nullptr);
  svsdk_error_destroy(err);
  err = nullptr;
  svsdk_snapshot_destroy(bad_rdl_snap);

  // Overlapping IP-XACT register offset must fail closed in `svsdk_snapshot_build_graph`.
  TEST_CHECK(svsdk_host_set_file(host, "soc.rdl", good_rdl.data(), good_rdl.size(),
                                 SVSDK_DURABILITY_HIGH, &err) == SVSDK_OK);
  const std::string bad_xml =
      "<ipxact:memoryMap><ipxact:name>m</ipxact:name><ipxact:addressBlock><ipxact:name>b</"
      "ipxact:name>"
      "<ipxact:register><ipxact:name>R0</ipxact:name><ipxact:addressOffset>0</ipxact:addressOffset>"
      "<ipxact:field><ipxact:name>f</ipxact:name><ipxact:bitOffset>0</"
      "ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field></ipxact:register>"
      "<ipxact:register><ipxact:name>R1</ipxact:name><ipxact:addressOffset>0</ipxact:addressOffset>"
      "<ipxact:field><ipxact:name>g</ipxact:name><ipxact:bitOffset>0</"
      "ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field></ipxact:register>"
      "</ipxact:addressBlock></ipxact:memoryMap>";
  TEST_CHECK(svsdk_host_set_file(host, "bad_ipxact.xml", bad_xml.data(), bad_xml.size(),
                                 SVSDK_DURABILITY_HIGH, &err) == SVSDK_OK);
  svsdk_snapshot_t* bad_xml_snap = nullptr;
  TEST_CHECK(svsdk_host_snapshot_take(host, &bad_xml_snap, &err) == SVSDK_OK);
  svsdk_graph_t* bad_xml_graph = nullptr;
  TEST_CHECK(svsdk_snapshot_build_graph(bad_xml_snap, "soc", &bad_xml_graph, &err) ==
             SVSDK_ERR_PARSE);
  TEST_CHECK(bad_xml_graph == nullptr && err != nullptr);
  svsdk_error_destroy(err);
  svsdk_snapshot_destroy(bad_xml_snap);
  svsdk_host_destroy(host);
}

}  // namespace

int main() {
  TestVersionAndNullSafety();
  TestHostSnapshotAndPendingWriteCancellation();
  TestGraphOverlaysErrorsAndArrowCDataInterface();
  TestLintAndTransactionalAtomicChange();
  TestCPluginRegistryAndPasses();
  TestCpp23RaiiSessionFacade();
  TestCAbiSdcMbistAndRdlOverlapValidation();

  if (g_failures > 0) {
    std::fprintf(stderr, "test_c_api FAILED with %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("test_c_api: ALL TESTS PASSED\n");
  return 0;
}
