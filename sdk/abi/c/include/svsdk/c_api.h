/* =============================================================================
 * svsdk/c_api.h — Frozen Versioned C11 ABI for the svlang EDA Compiler SDK
 * =============================================================================
 *
 * Provides a pure-C11, binary-stable, zero-dependency ABI over `svlang/c++`:
 *   - Incremental VFS host & immutable cancellable snapshots (`svsdk_host_t`,
 *     `svsdk_snapshot_t`)
 *   - Multi-domain `DesignGraph` (SV + RTL netlist + UPF overlays) & JSON/Arrow
 *     exports (`svsdk_graph_t`)
 *   - Static linting & macro-aware transactional `AtomicChange` (`svsdk_change_t`)
 *   - Microkernel plugin registry & C plugin vtable SPI (`svsdk_registry_t`)
 *
 * Ownership convention (MLIR-style):
 *   - `_create` / `_take` / `out_*`: caller owns the returned handle or heap
 *     string and must free it with the matching `_destroy` / `svsdk_string_destroy`.
 *   - `_get` / `svsdk_error_message`: borrowed view valid while its parent handle
 *     remains alive.
 *   - `out_err`: optional (`NULL` allowed). On error, `*out_err` is populated
 *     with a newly allocated `svsdk_error_t*` freed via `svsdk_error_destroy`.
 * =============================================================================
 */

#ifndef SVSDK_C_API_H
#define SVSDK_C_API_H

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#include "svsdk/arrow_abi.h"
#include "svsdk/plugin_abi.h"

#ifndef SVSDK_API
#if defined(_WIN32) || defined(__CYGWIN__)
#ifdef SVSDK_BUILDING_DLL
#define SVSDK_API __declspec(dllexport)
#elif defined(SVSDK_USE_DLL)
#define SVSDK_API __declspec(dllimport)
#else
#define SVSDK_API
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define SVSDK_API __attribute__((visibility("default")))
#else
#define SVSDK_API
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SVSDK_ABI_VERSION_MAJOR 1u
#define SVSDK_ABI_VERSION_MINOR 1u

#ifndef SVSDK_STATUS_T_DEFINED
#define SVSDK_STATUS_T_DEFINED
typedef int32_t svsdk_status_t;
#endif

enum svsdk_status_code {
  SVSDK_OK = 0,
  SVSDK_ERR_INVALID_ARG = 1,
  SVSDK_ERR_CANCELLED = 2,
  SVSDK_ERR_PARSE = 3,
  SVSDK_ERR_ELAB = 4,
  SVSDK_ERR_NOT_FOUND = 5,
  SVSDK_ERR_CONFLICT = 6,
  SVSDK_ERR_INTERNAL = 7
};

typedef uint8_t svsdk_durability_t;

enum svsdk_durability_tier {
  SVSDK_DURABILITY_LOW = 0,
  SVSDK_DURABILITY_MEDIUM = 1,
  SVSDK_DURABILITY_HIGH = 2
};

/* Opaque handle forward declarations. */
typedef struct svsdk_host svsdk_host_t;
typedef struct svsdk_snapshot svsdk_snapshot_t;
#ifndef SVSDK_GRAPH_T_DEFINED
#define SVSDK_GRAPH_T_DEFINED
typedef struct svsdk_graph svsdk_graph_t;
#endif
typedef struct svsdk_change svsdk_change_t;
typedef struct svsdk_error svsdk_error_t;
typedef struct svsdk_registry svsdk_registry_t;

/* ---------------------------------------------------------------------------
 * Version, Error, and Heap String Lifecycle
 * --------------------------------------------------------------------------- */

SVSDK_API void svsdk_abi_version(uint32_t* major, uint32_t* minor);

SVSDK_API svsdk_status_t svsdk_error_code(const svsdk_error_t* err);
SVSDK_API const char* svsdk_error_message(const svsdk_error_t* err);
SVSDK_API void svsdk_error_destroy(svsdk_error_t* err);

SVSDK_API void svsdk_string_destroy(char* str);

/* ---------------------------------------------------------------------------
 * Incremental Analysis Host & Immutable Snapshots
 * --------------------------------------------------------------------------- */

SVSDK_API svsdk_host_t* svsdk_host_create(void);
SVSDK_API void svsdk_host_destroy(svsdk_host_t* host);

SVSDK_API svsdk_status_t svsdk_host_set_file(svsdk_host_t* host, const char* path,
                                             const char* content, size_t content_len,
                                             svsdk_durability_t durability,
                                             svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_host_remove_file(svsdk_host_t* host, const char* path,
                                                svsdk_error_t** out_err);

SVSDK_API uint64_t svsdk_host_revision(const svsdk_host_t* host);

SVSDK_API svsdk_status_t svsdk_host_snapshot_take(const svsdk_host_t* host,
                                                  svsdk_snapshot_t** out_snap,
                                                  svsdk_error_t** out_err);

SVSDK_API void svsdk_snapshot_destroy(svsdk_snapshot_t* snap);
SVSDK_API uint64_t svsdk_snapshot_revision(const svsdk_snapshot_t* snap);
SVSDK_API bool svsdk_snapshot_is_cancelled(const svsdk_snapshot_t* snap);

/* ---------------------------------------------------------------------------
 * Multi-Domain Design Graph, Overlays & Arrow Export
 * --------------------------------------------------------------------------- */

SVSDK_API svsdk_status_t svsdk_snapshot_build_graph(const svsdk_snapshot_t* snap,
                                                    const char* top_module_or_null,
                                                    svsdk_graph_t** out_graph,
                                                    svsdk_error_t** out_err);

SVSDK_API void svsdk_graph_destroy(svsdk_graph_t* graph);
SVSDK_API size_t svsdk_graph_entity_count(const svsdk_graph_t* graph);

SVSDK_API svsdk_status_t svsdk_graph_find_entity(const svsdk_graph_t* graph,
                                                 const char* canonical_path,
                                                 uint32_t* out_entity_id);

SVSDK_API svsdk_status_t svsdk_graph_export_entities_json(const svsdk_graph_t* graph,
                                                          size_t max_entities, size_t budget_bytes,
                                                          char** out_json, svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_graph_fanin_cone_json(const svsdk_graph_t* graph, uint32_t entity_id,
                                                     uint32_t max_depth, size_t max_nodes,
                                                     size_t budget_bytes, char** out_json,
                                                     svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_graph_explain_overlay_json(const svsdk_graph_t* graph,
                                                          uint32_t entity_id, const char* schema,
                                                          const char* prop, char** out_json,
                                                          svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_graph_apply_overlay_str(svsdk_graph_t* graph, uint32_t entity_id,
                                                       const char* layer_name, const char* schema,
                                                       const char* prop, const char* value,
                                                       svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_graph_power_crossings_json(const svsdk_graph_t* graph,
                                                          char** out_json, svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_graph_export_entities_arrow(const svsdk_graph_t* graph,
                                                           struct ArrowSchema* out_schema,
                                                           struct ArrowArray* out_array,
                                                           svsdk_error_t** out_err);

/* ---------------------------------------------------------------------------
 * Opt-In Immutable `.svdb` Snapshot Persistence (ABI v1.1 Additive)
 * --------------------------------------------------------------------------- */

SVSDK_API svsdk_status_t svsdk_graph_save_svdb(const svsdk_graph_t* graph, const char* file_path,
                                               svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_graph_load_svdb(const char* file_path, svsdk_graph_t** out_graph,
                                               svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_svdb_inspect_json(const char* file_path, char** out_json,
                                                 svsdk_error_t** out_err);

/* ---------------------------------------------------------------------------
 * Static Linting & Macro-Aware Transactional AtomicChange
 * --------------------------------------------------------------------------- */

SVSDK_API svsdk_status_t svsdk_snapshot_lint_file_json(const svsdk_snapshot_t* snap,
                                                       const char* path, char** out_json,
                                                       svsdk_error_t** out_err);

SVSDK_API svsdk_change_t* svsdk_change_create(const char* title);
SVSDK_API void svsdk_change_destroy(svsdk_change_t* change);

SVSDK_API svsdk_status_t svsdk_change_add_edit(svsdk_change_t* change, const char* path,
                                               uint32_t byte_offset, uint32_t byte_length,
                                               const char* replacement, bool unsafe_edit,
                                               const char* rule_id);

SVSDK_API svsdk_status_t svsdk_change_preview_json(const svsdk_change_t* change,
                                                   const svsdk_snapshot_t* snap, bool allow_unsafe,
                                                   bool verify_parse, char** out_json,
                                                   svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_change_apply_to_host(const svsdk_change_t* change,
                                                    svsdk_host_t* host, bool allow_unsafe,
                                                    bool verify_parse, char** out_json,
                                                    svsdk_error_t** out_err);

/* ---------------------------------------------------------------------------
 * Microkernel Plugin Registry & C Plugin SPI
 * --------------------------------------------------------------------------- */

SVSDK_API svsdk_registry_t* svsdk_registry_create(void);
SVSDK_API void svsdk_registry_destroy(svsdk_registry_t* reg);

SVSDK_API svsdk_status_t svsdk_registry_register_builtins(svsdk_registry_t* reg,
                                                          svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_registry_register_c_plugin(svsdk_registry_t* reg,
                                                          const svsdk_plugin_descriptor_v1* desc,
                                                          svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_registry_list_json(const svsdk_registry_t* reg, char** out_json,
                                                  svsdk_error_t** out_err);

SVSDK_API svsdk_status_t svsdk_registry_run_passes(const svsdk_registry_t* reg,
                                                   svsdk_graph_t* graph, svsdk_error_t** out_err);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVSDK_C_API_H */
