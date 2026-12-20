# `sv::sdk_c` & `sv::c_api` — Frozen v1.2 C11 ABI, Arrow C Data Interface & C Plugin SPI

Pure-C11, binary-stable, zero-dependency ABI over the full `svlang-sdk` spine. All internal C++23 libraries are linked `PRIVATE` with hidden symbol visibility; a linker export firewall (`-exported_symbol,_svsdk_*` on macOS, `--version-script` + `--exclude-libs,ALL` on Linux) guarantees `libsvlang_sdk_c` exports **only** the 49 `svsdk_*` C symbols and leaks zero C++ `_Z*` symbols. Internal implementation is organized across `src/c_api_host.cpp`, `src/c_api_graph.cpp`, `src/c_api_tools.cpp`, and `src/arrow_export.cpp`.

## CMake Targets & Dependencies

- **`sv::sdk_c`** (`libsvlang_sdk_c` shared library; also exposed via `pkg-config svlang-sdk`) — recommended for dynamic consumers, Python `ctypes`/PyArrow, and ABI-isolated C++23 callers.
- **`sv::c_api`** (`sv_c_api` static archive) — static C ABI target with zero internal `sv/*` headers exposed.
- **Public headers (`include/svsdk/`):**
  - `c_api.h` — v1.2 opaque handles and 49 exported functions (`SVSDK_ABI_VERSION_MAJOR == 1`, `SVSDK_ABI_VERSION_MINOR == 2`)
  - `arrow_abi.h` — spec-compliant `ArrowSchema`, `ArrowArray`, `ArrowArrayStream` (`ARROW_C_DATA_INTERFACE` / `ARROW_C_STREAM_INTERFACE`)
  - `plugin_abi.h` — frozen `svsdk_plugin_descriptor_v1` (`SVSDK_PLUGIN_ABI_VERSION == 1`)

## Key Types & Functions (49 Exported `svsdk_*` Symbols)

- **Opaque handles & status (`c_api.h`):** `svsdk_host_t`, `svsdk_snapshot_t`, `svsdk_graph_t`, `svsdk_change_t`, `svsdk_error_t`, `svsdk_registry_t`; `svsdk_status_t` (`SVSDK_OK`, `SVSDK_ERR_INVALID_ARG`, `SVSDK_ERR_CANCELLED`, `SVSDK_ERR_PARSE`, `SVSDK_ERR_ELAB`, `SVSDK_ERR_NOT_FOUND`, `SVSDK_ERR_CONFLICT`, `SVSDK_ERR_INTERNAL`); `svsdk_durability_t` (`SVSDK_DURABILITY_LOW`, `MEDIUM`, `HIGH`)
- **Version, Errors & Strings:** `svsdk_abi_version`, `svsdk_error_code`, `svsdk_error_message`, `svsdk_error_destroy`, `svsdk_string_destroy`
- **Host, Compilation Context & Snapshots:** `svsdk_host_create`/`_destroy`, `svsdk_host_set_file`, `svsdk_host_remove_file`, `svsdk_host_add_include_dir`, `svsdk_host_add_define`, `svsdk_host_load_filelist`, `svsdk_host_revision`, `svsdk_host_snapshot_take`, `svsdk_snapshot_destroy`, `svsdk_snapshot_revision`, `svsdk_snapshot_is_cancelled`
- **DesignGraph, Overlays, Multi-Domain & Arrow:** `svsdk_snapshot_build_graph`, `svsdk_graph_destroy`, `svsdk_graph_entity_count`, `svsdk_graph_find_entity`, `svsdk_graph_export_entities_json`, `svsdk_graph_fanin_cone_json`, `svsdk_graph_explain_overlay_json`, `svsdk_graph_apply_overlay_str`, `svsdk_graph_power_crossings_json`, `svsdk_graph_export_entities_arrow` (6-column StructArray: `entity_id:I`, `parent_id:I`, `kind:u`, `name:u`, `path:u`, `width:I`), `svsdk_graph_load_upf`, `svsdk_graph_load_cpf`, `svsdk_graph_load_sdc`, `svsdk_graph_load_rdl`, `svsdk_graph_load_ipxact`, `svsdk_graph_validate_multi_domain_json`
- **`.svdb` Persistence:** `svsdk_graph_save_svdb`, `svsdk_graph_load_svdb`, `svsdk_svdb_inspect_json`
- **Analysis, Lint & AtomicChange:** `svsdk_snapshot_run_analysis_json`, `svsdk_snapshot_lint_file_json`, `svsdk_change_create`/`_destroy`, `svsdk_change_add_edit`, `svsdk_change_preview_json`, `svsdk_change_apply_to_host`
- **Plugin Registry (`c_api.h` & `plugin_abi.h`):** `svsdk_registry_create`/`_destroy`, `svsdk_registry_register_builtins`, `svsdk_registry_register_c_plugin`, `svsdk_registry_list_json`, `svsdk_registry_run_passes`, `svsdk_plugin_descriptor_v1`, `svsdk_plugin_pass_fn`

## Usage

```c
#include "svsdk/c_api.h"
#include <string.h>

svsdk_host_t* host = svsdk_host_create();
const char* sv = "module top(input logic a, output logic y); assign y = ~a; endmodule\n";
svsdk_host_set_file(host, "top.sv", sv, strlen(sv), SVSDK_DURABILITY_LOW, NULL);

svsdk_snapshot_t* snap = NULL;
svsdk_graph_t* graph = NULL;
svsdk_host_snapshot_take(host, &snap, NULL);
svsdk_snapshot_build_graph(snap, "top", &graph, NULL);
/* ... inspect graph, export JSON or Arrow ... */
svsdk_graph_destroy(graph);
svsdk_snapshot_destroy(snap);
svsdk_host_destroy(host);
```

See full standalone C11 examples in [`examples/getting_started/c_abi_smoke/main.c`](../../examples/getting_started/c_abi_smoke/main.c) and [`examples/getting_started/c_plugin/custom_plugin.c`](../../examples/getting_started/c_plugin/custom_plugin.c).

## Verification & Tests

- ABI firewall & C11/C++23 header gate: [`scripts/abi_gate.sh`](../../scripts/abi_gate.sh)
- Test suite: [`tests/c_api_test.cpp`](../../tests/c_api_test.cpp) (`sv_c_api_test`)
