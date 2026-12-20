/**
 * @file
 * @brief Frozen versioned C11 ABI (v1.2) for the `svlang` EDA Compiler SDK.
 *
 * Provides a pure-C11, binary-stable, zero-dependency ABI over `svlang/c++`:
 *   - Incremental VFS host and immutable cancellable snapshots (`svsdk_host_t`,
 *     `svsdk_snapshot_t`)
 *   - Multi-domain `DesignGraph` (SV + RTL netlist + UPF/CPF/SDC/RDL/IP-XACT
 *     overlays) and JSON/Arrow exports (`svsdk_graph_t`)
 *   - Static linting and macro-aware transactional `AtomicChange` (`svsdk_change_t`)
 *   - Microkernel plugin registry and C plugin vtable SPI (`svsdk_registry_t`)
 *
 * Ownership and lifetime invariants (MLIR-style):
 *   - `_create` / `_take` / `out_*`: caller owns the returned handle or heap
 *     string and MUST free it with the matching `_destroy` / `svsdk_string_destroy`.
 *   - Borrowed getters (`svsdk_error_message`): valid only while their owning
 *     handle remains alive and unmutated.
 *   - `out_err`: optional (`NULL` permitted). Always cleared to `NULL` on entry;
 *     populated on non-`SVSDK_OK` return and freed via `svsdk_error_destroy`.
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

/** @brief Frozen C ABI major version (`1`). Breaking changes increment major. */
#define SVSDK_ABI_VERSION_MAJOR 1u
/** @brief Frozen C ABI minor version (`2`). Additive backwards-compatible extensions increment
 * minor. */
#define SVSDK_ABI_VERSION_MINOR 2u

#ifndef SVSDK_STATUS_T_DEFINED
/// Preprocessor macro `SVSDK_STATUS_T_DEFINED`.
#define SVSDK_STATUS_T_DEFINED
/** @brief Signed 32-bit status code returned by `svsdk_*` functions. */
typedef int32_t svsdk_status_t;
#endif

/** @brief Canonical error and status codes returned across the C11 ABI boundary. */
enum svsdk_status_code {
  SVSDK_OK = 0,              /**< Operation completed successfully. */
  SVSDK_ERR_INVALID_ARG = 1, /**< Null pointer, empty string, or out-of-range argument. */
  SVSDK_ERR_CANCELLED = 2,   /**< Snapshot was superseded or cooperatively cancelled. */
  SVSDK_ERR_PARSE = 3,       /**< Lexing, preprocessing, or parsing error. */
  SVSDK_ERR_ELAB = 4,        /**< Elaboration or semantic checking error. */
  SVSDK_ERR_NOT_FOUND = 5,   /**< Requested file, path, entity, or symbol was not found. */
  SVSDK_ERR_CONFLICT = 6,    /**< Atomic change conflict or concurrent workspace revision drift. */
  SVSDK_ERR_INTERNAL = 7     /**< I/O failure, allocation failure, or internal invariant error. */
};

/** @brief Unsigned 8-bit Salsa durability tier tag for virtual workspace files. */
typedef uint8_t svsdk_durability_t;

/** @brief Salsa durability tiers governing incremental query invalidation fast-paths. */
enum svsdk_durability_tier {
  SVSDK_DURABILITY_LOW = 0,    /**< Frequently edited user RTL/testbench files. */
  SVSDK_DURABILITY_MEDIUM = 1, /**< Moderately stable constraints or project headers. */
  SVSDK_DURABILITY_HIGH = 2    /**< Rarely changing libraries, UPF, or standard packages. */
};

/** @brief Opaque handle to a thread-safe incremental `AnalysisHost` workspace. */
typedef struct svsdk_host svsdk_host_t;
/** @brief Opaque handle to an immutable revision-pinned `AnalysisSnapshot`. */
typedef struct svsdk_snapshot svsdk_snapshot_t;
#ifndef SVSDK_GRAPH_T_DEFINED
/// Preprocessor macro `SVSDK_GRAPH_T_DEFINED`.
#define SVSDK_GRAPH_T_DEFINED
/** @brief Opaque handle to a multi-domain `DesignGraph` and attached collateral models. */
typedef struct svsdk_graph svsdk_graph_t;
#endif
/** @brief Opaque handle to a macro-aware transactional `AtomicChange` builder. */
typedef struct svsdk_change svsdk_change_t;
/** @brief Opaque handle to a heap-allocated structured error object. */
typedef struct svsdk_error svsdk_error_t;
/** @brief Opaque handle to a microkernel `PluginRegistry`. */
typedef struct svsdk_registry svsdk_registry_t;

/* ---------------------------------------------------------------------------
 * Version, Error, and Heap String Lifecycle
 * --------------------------------------------------------------------------- */

/**
 * @brief Queries the runtime C ABI `(major, minor)` version exported by `libsvlang_sdk_c`.
 *
 * @param major Optional output pointer receiving `SVSDK_ABI_VERSION_MAJOR`.
 * @param minor Optional output pointer receiving `SVSDK_ABI_VERSION_MINOR`.
 */
SVSDK_API void svsdk_abi_version(uint32_t* major, uint32_t* minor);

/**
 * @brief Returns the `svsdk_status_code` stored in `err` (`SVSDK_OK` if `err == NULL`).
 *
 * @param err Borrowed error handle or `NULL`.
 * @return Status code associated with `err`.
 */
SVSDK_API svsdk_status_t svsdk_error_code(const svsdk_error_t* err);

/**
 * @brief Returns a borrowed null-terminated diagnostic message from `err`.
 *
 * Lifetime invariant: the returned pointer remains valid until `svsdk_error_destroy(err)`.
 *
 * @param err Borrowed error handle or `NULL`.
 * @return Null-terminated UTF-8 error message (`""` if `err == NULL`).
 */
SVSDK_API const char* svsdk_error_message(const svsdk_error_t* err);

/**
 * @brief Destroys an error handle allocated by any `svsdk_*` call (`NULL`-safe).
 *
 * @param err Owned error handle to free, or `NULL`.
 */
SVSDK_API void svsdk_error_destroy(svsdk_error_t* err);

/**
 * @brief Frees a heap-allocated UTF-8 string returned via any `char** out_json` parameter.
 *
 * @param str Owned string returned by an `svsdk_*` function, or `NULL`.
 */
SVSDK_API void svsdk_string_destroy(char* str);

/* ---------------------------------------------------------------------------
 * Incremental Analysis Host & Immutable Snapshots
 * --------------------------------------------------------------------------- */

/**
 * @brief Creates a new empty thread-safe incremental workspace host.
 *
 * @return Newly allocated `svsdk_host_t*` owned by the caller (free with `svsdk_host_destroy`),
 *         or `NULL` on allocation failure.
 */
SVSDK_API svsdk_host_t* svsdk_host_create(void);

/**
 * @brief Destroys a workspace host and cancels any outstanding snapshots (`NULL`-safe).
 *
 * @param host Owned host handle to destroy, or `NULL`.
 */
SVSDK_API void svsdk_host_destroy(svsdk_host_t* host);

/**
 * @brief Upserts a virtual file into the host VFS overlay and bumps the revision if changed.
 *
 * @param host Target workspace host.
 * @param path Non-empty virtual file path.
 * @param content File bytes (need not be null-terminated when `content_len > 0`).
 * @param content_len Byte length of `content`.
 * @param durability Salsa durability tier (`SVSDK_DURABILITY_*`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_host_set_file(svsdk_host_t* host, const char* path,
                                             const char* content, size_t content_len,
                                             svsdk_durability_t durability,
                                             svsdk_error_t** out_err);

/**
 * @brief Removes a virtual file from the host VFS overlay.
 *
 * @param host Target workspace host.
 * @param path Non-empty virtual file path to remove.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_host_remove_file(svsdk_host_t* host, const char* path,
                                                svsdk_error_t** out_err);

/**
 * @brief Adds a preprocessor `` `include `` search directory to the host configuration (ABI v1.2).
 *
 * @param host Target workspace host.
 * @param dir_path Non-empty directory path.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_host_add_include_dir(svsdk_host_t* host, const char* dir_path,
                                                    svsdk_error_t** out_err);

/**
 * @brief Adds or updates a preprocessor `-D` / `+define+` macro definition on the host (ABI v1.2).
 *
 * @param host Target workspace host.
 * @param name Non-empty macro identifier.
 * @param value_or_null Optional macro replacement text (`NULL` defines `name` as empty).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_host_add_define(svsdk_host_t* host, const char* name,
                                               const char* value_or_null, svsdk_error_t** out_err);

/**
 * @brief Parses an EDA `-f` / `-F` filelist from disk and loads its files, `+incdir+`, and
 *        `+define+` directives into the host (ABI v1.2).
 *
 * @param host Target workspace host.
 * @param filelist_path Path to the `.f` / `.vc` filelist on disk.
 * @param relative_to_filelist When `true`, resolves relative entries against the filelist directory
 *                             (`-F` semantics); otherwise against the current working directory.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_host_load_filelist(svsdk_host_t* host, const char* filelist_path,
                                                  bool relative_to_filelist,
                                                  svsdk_error_t** out_err);

/**
 * @brief Returns the host's current monotonic revision counter (`0` if `host == NULL`).
 *
 * @param host Workspace host handle.
 * @return Current workspace revision number.
 */
SVSDK_API uint64_t svsdk_host_revision(const svsdk_host_t* host);

/**
 * @brief Captures an immutable, revision-pinned snapshot of the host's VFS and compilation config.
 *
 * @param host Source workspace host.
 * @param out_snap Output pointer receiving an owned `svsdk_snapshot_t*` (free with
 *                 `svsdk_snapshot_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_host_snapshot_take(const svsdk_host_t* host,
                                                  svsdk_snapshot_t** out_snap,
                                                  svsdk_error_t** out_err);

/**
 * @brief Destroys an immutable snapshot handle (`NULL`-safe).
 *
 * @param snap Owned snapshot handle to destroy, or `NULL`.
 */
SVSDK_API void svsdk_snapshot_destroy(svsdk_snapshot_t* snap);

/**
 * @brief Returns the revision number pinned by `snap` (`0` if `snap == NULL`).
 *
 * @param snap Snapshot handle.
 * @return Pinned revision number.
 */
SVSDK_API uint64_t svsdk_snapshot_revision(const svsdk_snapshot_t* snap);

/**
 * @brief Returns `true` if `snap` has been superseded by a newer host write or cancelled.
 *
 * @param snap Snapshot handle.
 * @return `true` if `snap` is non-null and has been cancelled, `false` if active or `snap == NULL`.
 */
SVSDK_API bool svsdk_snapshot_is_cancelled(const svsdk_snapshot_t* snap);

/* ---------------------------------------------------------------------------
 * IEEE 1800-2023 Static Analysis (ABI v1.2 Additive)
 * --------------------------------------------------------------------------- */

/** @brief Bitmask flags selecting IEEE 1800-2023 static analysis passes in
 *         `svsdk_snapshot_run_analysis_json`. */
enum svsdk_analysis_flag {
  SVSDK_ANALYSIS_ALL = 0,                      /**< Run all default static analysis passes. */
  SVSDK_ANALYSIS_DRIVER_TRACKING = 0x01,       /**< Bit-level multi-driver / conflict checks. */
  SVSDK_ANALYSIS_LATCH_AND_DATAFLOW = 0x02,    /**< Abstract-interpretation latch/dataflow. */
  SVSDK_ANALYSIS_CASE_DECISION = 0x04,         /**< Case overlap, completeness, and wildcards. */
  SVSDK_ANALYSIS_ASSERTION_AND_COMPARE = 0x08, /**< Immediate/concurrent assertion & comparisons. */
  SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE = 0x10, /**< Require explicit 4-state `x`/`z` coverage. */
  SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY = 0x20 /**< Permit `initial` + procedural overlay writes. */
};

/**
 * @brief Runs IEEE 1800-2023 static dataflow/driver/case/assertion analysis on `snap` and
 *        returns a JSON report (ABI v1.2).
 *
 * @param snap Active immutable snapshot.
 * @param top_module_or_null Optional top module name (`NULL` auto-selects top).
 * @param analysis_flags Bitmask of `enum svsdk_analysis_flag` (`SVSDK_ANALYSIS_ALL` for defaults).
 * @param worker_count Worker thread count (`0` uses hardware concurrency).
 * @param out_json Output receiving an owned UTF-8 JSON report (free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_snapshot_run_analysis_json(const svsdk_snapshot_t* snap,
                                                          const char* top_module_or_null,
                                                          uint32_t analysis_flags,
                                                          uint32_t worker_count, char** out_json,
                                                          svsdk_error_t** out_err);

/* ---------------------------------------------------------------------------
 * Multi-Domain Design Graph, Overlays & Arrow Export
 * --------------------------------------------------------------------------- */

/**
 * @brief Elaborates SystemVerilog sources and ingests collateral (UPF/CPF/SDC/RDL/IP-XACT/SystemC)
 *        from `snap` into a unified multi-domain `DesignGraph`.
 *
 * @param snap Active immutable snapshot.
 * @param top_module_or_null Optional top module name (`NULL` auto-selects top).
 * @param out_graph Output receiving an owned `svsdk_graph_t*` (free with `svsdk_graph_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_snapshot_build_graph(const svsdk_snapshot_t* snap,
                                                    const char* top_module_or_null,
                                                    svsdk_graph_t** out_graph,
                                                    svsdk_error_t** out_err);

/**
 * @brief Destroys a design graph handle (`NULL`-safe).
 *
 * @param graph Owned graph handle to destroy, or `NULL`.
 */
SVSDK_API void svsdk_graph_destroy(svsdk_graph_t* graph);

/**
 * @brief Returns the total number of entities in `graph` (`0` if `graph == NULL`).
 *
 * @param graph Design graph handle.
 * @return Entity count.
 */
SVSDK_API size_t svsdk_graph_entity_count(const svsdk_graph_t* graph);

/**
 * @brief Resolves a canonical slash path (e.g. `"/top/u_alu/valid"`) or dotted path to its dense
 *        32-bit entity ID.
 *
 * @param graph Design graph handle.
 * @param canonical_path Non-empty canonical or dotted hierarchical path.
 * @param out_entity_id Output pointer receiving the dense 32-bit `EntityId`.
 * @return `SVSDK_OK` if found, `SVSDK_ERR_NOT_FOUND` if absent, or `SVSDK_ERR_INVALID_ARG`.
 */
SVSDK_API svsdk_status_t svsdk_graph_find_entity(const svsdk_graph_t* graph,
                                                 const char* canonical_path,
                                                 uint32_t* out_entity_id);

/**
 * @brief Exports graph entities as bounded UTF-8 JSON.
 *
 * @param graph Design graph handle.
 * @param max_entities Maximum number of entities to include (`0` uses default bound).
 * @param budget_bytes Approximate output byte budget (`0` uses default bound).
 * @param out_json Output receiving an owned UTF-8 JSON string (free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_export_entities_json(const svsdk_graph_t* graph,
                                                          size_t max_entities, size_t budget_bytes,
                                                          char** out_json, svsdk_error_t** out_err);

/**
 * @brief Computes a bounded BFS fanin cone from `entity_id` and returns it as UTF-8 JSON.
 *
 * @param graph Design graph handle.
 * @param entity_id Root entity ID.
 * @param max_depth Maximum BFS hop depth.
 * @param max_nodes Maximum number of cone nodes to visit.
 * @param budget_bytes Approximate output byte budget.
 * @param out_json Output receiving an owned UTF-8 JSON string (free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_fanin_cone_json(const svsdk_graph_t* graph, uint32_t entity_id,
                                                     uint32_t max_depth, size_t max_nodes,
                                                     size_t budget_bytes, char** out_json,
                                                     svsdk_error_t** out_err);

/**
 * @brief Explains the precedence stack and winning value for overlay `(entity_id, schema, prop)`.
 *
 * @param graph Design graph handle.
 * @param entity_id Target entity ID.
 * @param schema Overlay schema name (e.g. `"upf"`).
 * @param prop Property name within `schema` (e.g. `"power_domain"`).
 * @param out_json Output receiving an owned UTF-8 JSON explanation (free with
 * `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_explain_overlay_json(const svsdk_graph_t* graph,
                                                          uint32_t entity_id, const char* schema,
                                                          const char* prop, char** out_json,
                                                          svsdk_error_t** out_err);

/**
 * @brief Applies a string overlay property value onto `entity_id` in `layer_name`.
 *
 * @param graph Mutable design graph handle.
 * @param entity_id Target entity ID.
 * @param layer_name Non-empty overlay layer name.
 * @param schema Non-empty overlay schema identifier.
 * @param prop Non-empty property name.
 * @param value Null-terminated UTF-8 string value.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_apply_overlay_str(svsdk_graph_t* graph, uint32_t entity_id,
                                                       const char* layer_name, const char* schema,
                                                       const char* prop, const char* value,
                                                       svsdk_error_t** out_err);

/**
 * @brief Queries all power-domain boundary crossings in `graph` and returns them as UTF-8 JSON.
 *
 * @param graph Design graph handle.
 * @param out_json Output receiving an owned UTF-8 JSON object (`{"count":...,"crossings":[...]}`;
 *                 free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_power_crossings_json(const svsdk_graph_t* graph,
                                                          char** out_json, svsdk_error_t** out_err);

/**
 * @brief Parses IEEE 1801 UPF text and attaches its power intent overlays onto `graph` (ABI v1.2).
 *
 * @param graph Mutable design graph handle.
 * @param upf_text Null-terminated UPF script text.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_load_upf(svsdk_graph_t* graph, const char* upf_text,
                                              svsdk_error_t** out_err);

/**
 * @brief Parses Common Power Format (CPF) text and attaches its power intent onto `graph` (ABI
 * v1.2).
 *
 * @param graph Mutable design graph handle.
 * @param cpf_text Null-terminated CPF script text.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_load_cpf(svsdk_graph_t* graph, const char* cpf_text,
                                              svsdk_error_t** out_err);

/**
 * @brief Parses Synopsys Design Constraints (SDC) text and attaches timing overlays onto `graph`
 *        (ABI v1.2).
 *
 * @param graph Mutable design graph handle.
 * @param sdc_text Null-terminated SDC text.
 * @param mode_name_or_null Optional timing mode label (`NULL` defaults to `"default"`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_load_sdc(svsdk_graph_t* graph, const char* sdc_text,
                                              const char* mode_name_or_null,
                                              svsdk_error_t** out_err);

/**
 * @brief Parses SystemRDL 2.0 text and attaches CSR address-map overlays onto `graph` (ABI v1.2).
 *
 * @param graph Mutable design graph handle.
 * @param rdl_text Null-terminated SystemRDL text.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_load_rdl(svsdk_graph_t* graph, const char* rdl_text,
                                              svsdk_error_t** out_err);

/**
 * @brief Parses IEEE 1685 IP-XACT XML text and attaches CSR overlays onto `graph` (ABI v1.2).
 *
 * @param graph Mutable design graph handle.
 * @param xml_text Null-terminated IP-XACT XML document text.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_load_ipxact(svsdk_graph_t* graph, const char* xml_text,
                                                 svsdk_error_t** out_err);

/**
 * @brief Validates cross-domain consistency (RTL + UPF/CPF + SDC + RDL/IP-XACT) and returns
 *        structured findings as UTF-8 JSON (ABI v1.2).
 *
 * @param graph Design graph handle.
 * @param out_json Output receiving an owned UTF-8 JSON report (free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_validate_multi_domain_json(const svsdk_graph_t* graph,
                                                                char** out_json,
                                                                svsdk_error_t** out_err);

/**
 * @brief Zero-copy exports the graph's entity table via the Apache Arrow C Data Interface.
 *
 * Ownership invariant: on `SVSDK_OK`, caller owns both `*out_schema` and `*out_array`
 * and MUST invoke `out_schema->release(out_schema)` and `out_array->release(out_array)`
 * independently when finished.
 *
 * @param graph Design graph handle.
 * @param out_schema Output Arrow struct schema descriptor.
 * @param out_array Output Arrow struct array descriptor.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_export_entities_arrow(const svsdk_graph_t* graph,
                                                           struct ArrowSchema* out_schema,
                                                           struct ArrowArray* out_array,
                                                           svsdk_error_t** out_err);

/* ---------------------------------------------------------------------------
 * Opt-In Immutable `.svdb` Snapshot Persistence (ABI v1.1 Additive)
 * --------------------------------------------------------------------------- */

/**
 * @brief Serializes `graph` (including attached power intent when present) to a checksummed
 *        `.svdb` v2 container file on disk (ABI v1.1).
 *
 * @param graph Design graph handle to persist.
 * @param file_path Destination filesystem path.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_save_svdb(const svsdk_graph_t* graph, const char* file_path,
                                               svsdk_error_t** out_err);

/**
 * @brief Loads and validates a `.svdb` v2 container file from disk into a new `svsdk_graph_t*`
 *        (ABI v1.1).
 *
 * @param file_path Path to an existing `.svdb` file.
 * @param out_graph Output receiving an owned `svsdk_graph_t*` (free with `svsdk_graph_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_graph_load_svdb(const char* file_path, svsdk_graph_t** out_graph,
                                               svsdk_error_t** out_err);

/**
 * @brief Inspects a `.svdb` file header in O(sections) time without decoding full IR payloads
 *        and returns its summary as UTF-8 JSON (ABI v1.1).
 *
 * @param file_path Path to an existing `.svdb` file.
 * @param out_json Output receiving an owned UTF-8 JSON summary (free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_svdb_inspect_json(const char* file_path, char** out_json,
                                                 svsdk_error_t** out_err);

/* ---------------------------------------------------------------------------
 * Static Linting & Macro-Aware Transactional AtomicChange
 * --------------------------------------------------------------------------- */

/**
 * @brief Runs the `sv::lint` static linter on virtual file `path` inside `snap`, forwarding the
 *        snapshot's `include_dirs`, `defines`, and VFS overlay, and returns JSON findings.
 *
 * @param snap Active immutable snapshot.
 * @param path Virtual path of the SystemVerilog file to lint.
 * @param out_json Output receiving an owned UTF-8 JSON report (free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_snapshot_lint_file_json(const svsdk_snapshot_t* snap,
                                                       const char* path, char** out_json,
                                                       svsdk_error_t** out_err);

/**
 * @brief Creates a new empty macro-aware transactional `AtomicChange` builder.
 *
 * @param title Optional human-readable change title (`NULL` treated as `""`).
 * @return Newly allocated `svsdk_change_t*` owned by the caller (free with `svsdk_change_destroy`),
 *         or `NULL` on allocation failure.
 */
SVSDK_API svsdk_change_t* svsdk_change_create(const char* title);

/**
 * @brief Destroys an `AtomicChange` handle (`NULL`-safe).
 *
 * @param change Owned change handle to destroy, or `NULL`.
 */
SVSDK_API void svsdk_change_destroy(svsdk_change_t* change);

/**
 * @brief Appends a byte-range text edit to `change`.
 *
 * @param change Target change builder.
 * @param path Non-empty virtual file path.
 * @param byte_offset 0-based starting byte offset in `path`.
 * @param byte_length Number of bytes to replace starting at `byte_offset`.
 * @param replacement Null-terminated UTF-8 replacement text.
 * @param unsafe_edit When `true`, marks the edit as `FixSafety::kUnsafe`.
 * @param rule_id Optional originating lint rule ID (may be `NULL`).
 * @return `SVSDK_OK` on success, or `SVSDK_ERR_INVALID_ARG`.
 */
SVSDK_API svsdk_status_t svsdk_change_add_edit(svsdk_change_t* change, const char* path,
                                               uint32_t byte_offset, uint32_t byte_length,
                                               const char* replacement, bool unsafe_edit,
                                               const char* rule_id);

/**
 * @brief Non-destructively previews `change` against `snap` (checking overlaps, macro drops,
 *        and optional re-parse verification) and returns a JSON preview report.
 *
 * @param change Change to preview.
 * @param snap Immutable workspace snapshot.
 * @param allow_unsafe When `true`, permits edits marked `unsafe_edit`.
 * @param verify_parse When `true`, speculatively re-parses modified files to reject syntax
 * regressions.
 * @param out_json Output receiving an owned UTF-8 JSON preview (free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_change_preview_json(const svsdk_change_t* change,
                                                   const svsdk_snapshot_t* snap, bool allow_unsafe,
                                                   bool verify_parse, char** out_json,
                                                   svsdk_error_t** out_err);

/**
 * @brief Previews and atomically commits `change` to `host`, rejecting with `SVSDK_ERR_CONFLICT`
 *        on edit conflicts or concurrent workspace revision drift.
 *
 * @param change Change to apply.
 * @param host Target mutable workspace host.
 * @param allow_unsafe When `true`, permits edits marked `unsafe_edit`.
 * @param verify_parse When `true`, speculatively re-parses modified files before committing.
 * @param out_json Optional output receiving an owned UTF-8 JSON preview (free with
 *                 `svsdk_string_destroy`). Note: may also be populated when returning
 *                 `SVSDK_ERR_CONFLICT`, so callers passing non-NULL `out_json` must check
 *                 and free `*out_json` on conflict as well.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on commit, `SVSDK_ERR_CONFLICT` on conflict/drift, or another error status.
 */
SVSDK_API svsdk_status_t svsdk_change_apply_to_host(const svsdk_change_t* change,
                                                    svsdk_host_t* host, bool allow_unsafe,
                                                    bool verify_parse, char** out_json,
                                                    svsdk_error_t** out_err);

/* ---------------------------------------------------------------------------
 * Microkernel Plugin Registry & C Plugin SPI
 * --------------------------------------------------------------------------- */

/**
 * @brief Creates a new empty microkernel `PluginRegistry`.
 *
 * @return Newly allocated `svsdk_registry_t*` owned by the caller (free with
 *         `svsdk_registry_destroy`), or `NULL` on allocation failure.
 */
SVSDK_API svsdk_registry_t* svsdk_registry_create(void);

/**
 * @brief Destroys a plugin registry handle (`NULL`-safe).
 *
 * @param reg Owned registry handle to destroy, or `NULL`.
 */
SVSDK_API void svsdk_registry_destroy(svsdk_registry_t* reg);

/**
 * @brief Registers all built-in first-party domain plugins (SV, UPF, SDC, RDL, SystemC) into `reg`.
 *
 * @param reg Target plugin registry.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_registry_register_builtins(svsdk_registry_t* reg,
                                                          svsdk_error_t** out_err);

/**
 * @brief Registers a third-party C11 plugin described by `desc` into `reg`.
 *
 * Validates `abi_version == SVSDK_PLUGIN_ABI_VERSION`, `struct_size`, and zeroed
 * `reserved[8]` before installing the plugin.
 *
 * @param reg Target plugin registry.
 * @param desc Non-null v1 C plugin descriptor.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_registry_register_c_plugin(svsdk_registry_t* reg,
                                                          const svsdk_plugin_descriptor_v1* desc,
                                                          svsdk_error_t** out_err);

/**
 * @brief Lists all registered plugins and their capabilities as deterministic UTF-8 JSON.
 *
 * @param reg Plugin registry handle.
 * @param out_json Output receiving an owned UTF-8 JSON object (`{"count":...,"plugins":[...]}`;
 *                 free with `svsdk_string_destroy`).
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or an error status code.
 */
SVSDK_API svsdk_status_t svsdk_registry_list_json(const svsdk_registry_t* reg, char** out_json,
                                                  svsdk_error_t** out_err);

/**
 * @brief Executes all registered `SVSDK_CAP_PASS` plugins in deterministic order on `graph`.
 *
 * @param reg Plugin registry handle.
 * @param graph Target mutable design graph handle.
 * @param out_err Optional error output handle.
 * @return `SVSDK_OK` on success, or the first failing plugin's error status code.
 */
SVSDK_API svsdk_status_t svsdk_registry_run_passes(const svsdk_registry_t* reg,
                                                   svsdk_graph_t* graph, svsdk_error_t** out_err);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVSDK_C_API_H */
