#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "svsdk/c_api.h"
#include "svsdk/plugin_abi.h"

struct custom_pass_state {
  uint32_t runs;
  size_t last_entity_count;
};

static svsdk_status_t custom_audit_pass(svsdk_graph_t* graph, void* user_data) {
  struct custom_pass_state* state = (struct custom_pass_state*)user_data;
  if (state == NULL || graph == NULL) {
    return SVSDK_ERR_INVALID_ARG;
  }
  state->runs += 1u;
  state->last_entity_count = svsdk_graph_entity_count(graph);

  uint32_t top_id = 0;
  if (svsdk_graph_find_entity(graph, "/top", &top_id) == SVSDK_OK) {
    svsdk_error_t* err = NULL;
    const svsdk_status_t st = svsdk_graph_apply_overlay_str(
        graph, top_id, "plugin:example.c_audit", "example.audit", "status", "verified", &err);
    if (st != SVSDK_OK) {
      svsdk_error_destroy(err);
      return st;
    }
  }
  return SVSDK_OK;
}

int main(void) {
  svsdk_host_t* host = svsdk_host_create();
  if (host == NULL) {
    return 1;
  }

  const char* sv_src =
      "module top(input logic a, output logic y);\n"
      "  assign y = ~a;\n"
      "endmodule\n";
  svsdk_error_t* err = NULL;
  if (svsdk_host_set_file(host, "top.sv", sv_src, strlen(sv_src), SVSDK_DURABILITY_LOW, &err) !=
      SVSDK_OK) {
    svsdk_error_destroy(err);
    svsdk_host_destroy(host);
    return 1;
  }

  svsdk_snapshot_t* snap = NULL;
  svsdk_graph_t* graph = NULL;
  if (svsdk_host_snapshot_take(host, &snap, &err) != SVSDK_OK ||
      svsdk_snapshot_build_graph(snap, "top", &graph, &err) != SVSDK_OK) {
    svsdk_error_destroy(err);
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }

  svsdk_registry_t* reg = svsdk_registry_create();
  if (reg == NULL) {
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }

  struct custom_pass_state state;
  memset(&state, 0, sizeof(state));

  svsdk_plugin_descriptor_v1 desc;
  memset(&desc, 0, sizeof(desc));
  desc.abi_version = SVSDK_PLUGIN_ABI_VERSION;
  desc.struct_size = (uint32_t)sizeof(svsdk_plugin_descriptor_v1);
  desc.id = "example.c_audit";
  desc.name = "Example C11 Audit Pass";
  desc.version = "1.0.0";
  desc.capabilities = (uint32_t)(SVSDK_CAP_PASS | SVSDK_CAP_OVERLAY_SCHEMA);
  desc.on_pass = &custom_audit_pass;
  desc.user_data = &state;

  if (svsdk_registry_register_builtins(reg, &err) != SVSDK_OK ||
      svsdk_registry_register_c_plugin(reg, &desc, &err) != SVSDK_OK ||
      svsdk_registry_run_passes(reg, graph, &err) != SVSDK_OK) {
    if (err != NULL) {
      fprintf(stderr, "Plugin error: %s\n", svsdk_error_message(err));
      svsdk_error_destroy(err);
    }
    svsdk_registry_destroy(reg);
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }

  uint32_t top_id = 0;
  char* explain_json = NULL;
  if (svsdk_graph_find_entity(graph, "/top", &top_id) != SVSDK_OK ||
      svsdk_graph_explain_overlay_json(graph, top_id, "example.audit", "status", &explain_json,
                                       &err) != SVSDK_OK) {
    svsdk_error_destroy(err);
    svsdk_string_destroy(explain_json);
    svsdk_registry_destroy(reg);
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }

  const bool has_verified = (strstr(explain_json, "\"verified\"") != NULL);
  printf("c_plugin OK: runs=%u entities=%zu overlay_verified=%d\n", state.runs,
         state.last_entity_count, has_verified ? 1 : 0);

  svsdk_string_destroy(explain_json);
  svsdk_registry_destroy(reg);
  svsdk_graph_destroy(graph);
  svsdk_snapshot_destroy(snap);
  svsdk_host_destroy(host);
  return (state.runs == 1u && has_verified) ? 0 : 1;
}
