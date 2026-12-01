#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "svsdk/arrow_abi.h"
#include "svsdk/c_api.h"

static void print_err_and_destroy(const char* step, svsdk_error_t* err) {
  if (err != NULL) {
    fprintf(stderr, "ERROR [%s] code=%d: %s\n", step, svsdk_error_code(err),
            svsdk_error_message(err));
    svsdk_error_destroy(err);
  } else {
    fprintf(stderr, "ERROR [%s]\n", step);
  }
}

int main(void) {
  uint32_t major = 0;
  uint32_t minor = 0;
  svsdk_abi_version(&major, &minor);
  if (major != SVSDK_ABI_VERSION_MAJOR || minor != SVSDK_ABI_VERSION_MINOR) {
    fprintf(stderr, "Unexpected ABI version %u.%u\n", major, minor);
    return 1;
  }

  svsdk_host_t* host = svsdk_host_create();
  if (host == NULL) {
    return 1;
  }

  const char* sv_src =
      "module top(\n"
      "  input logic [7:0] a,\n"
      "  output logic [7:0] y\n"
      ");\n"
      "  assign y = a + 8'd1;\n"
      "endmodule\n";
  const char* upf_src =
      "upf_version 3.1\n"
      "create_power_domain PD_TOP -include_scope\n";

  svsdk_error_t* err = NULL;
  if (svsdk_host_set_file(host, "rtl/top.sv", sv_src, strlen(sv_src), SVSDK_DURABILITY_LOW, &err) !=
      SVSDK_OK) {
    print_err_and_destroy("set_file sv", err);
    svsdk_host_destroy(host);
    return 1;
  }
  if (svsdk_host_set_file(host, "pwr/top.upf", upf_src, strlen(upf_src), SVSDK_DURABILITY_MEDIUM,
                          &err) != SVSDK_OK) {
    print_err_and_destroy("set_file upf", err);
    svsdk_host_destroy(host);
    return 1;
  }

  svsdk_snapshot_t* snap = NULL;
  if (svsdk_host_snapshot_take(host, &snap, &err) != SVSDK_OK) {
    print_err_and_destroy("snapshot_take", err);
    svsdk_host_destroy(host);
    return 1;
  }

  svsdk_graph_t* graph = NULL;
  if (svsdk_snapshot_build_graph(snap, "top", &graph, &err) != SVSDK_OK) {
    print_err_and_destroy("build_graph", err);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }

  const size_t entity_count = svsdk_graph_entity_count(graph);
  if (entity_count == 0) {
    fprintf(stderr, "Expected non-empty design graph\n");
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }

  uint32_t y_id = 0;
  if (svsdk_graph_find_entity(graph, "/top/y", &y_id) != SVSDK_OK) {
    fprintf(stderr, "Expected entity /top/y in graph\n");
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }

  char* entities_json = NULL;
  if (svsdk_graph_export_entities_json(graph, 64, 16384, &entities_json, &err) != SVSDK_OK) {
    print_err_and_destroy("export_entities_json", err);
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }
  svsdk_string_destroy(entities_json);

  struct ArrowSchema schema;
  struct ArrowArray array;
  memset(&schema, 0, sizeof(schema));
  memset(&array, 0, sizeof(array));
  if (svsdk_graph_export_entities_arrow(graph, &schema, &array, &err) != SVSDK_OK) {
    print_err_and_destroy("export_entities_arrow", err);
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }
  if (array.length != (int64_t)entity_count || schema.n_children != 6) {
    fprintf(stderr, "Arrow table shape mismatch\n");
    array.release(&array);
    schema.release(&schema);
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }
  array.release(&array);
  schema.release(&schema);

  char* lint_json = NULL;
  if (svsdk_snapshot_lint_file_json(snap, "rtl/top.sv", &lint_json, &err) != SVSDK_OK) {
    print_err_and_destroy("lint_file_json", err);
    svsdk_graph_destroy(graph);
    svsdk_snapshot_destroy(snap);
    svsdk_host_destroy(host);
    return 1;
  }
  svsdk_string_destroy(lint_json);

  printf("c_abi_smoke OK: abi=%u.%u rev=%llu entities=%zu y_id=%u\n", major, minor,
         (unsigned long long)svsdk_snapshot_revision(snap), entity_count, y_id);

  svsdk_graph_destroy(graph);
  svsdk_snapshot_destroy(snap);
  svsdk_host_destroy(host);
  return 0;
}
