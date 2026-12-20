/**
 * @file
 * @brief Frozen versioned C11 plugin vtable SPI (v1) for `svlang_sdk_c`.
 *
 * Defines the binary-stable C plugin descriptor (`svsdk_plugin_descriptor_v1`)
 * accepted by `svsdk_registry_register_c_plugin`.
 *
 * Binary compatibility rules:
 *   1. `abi_version` MUST equal `SVSDK_PLUGIN_ABI_VERSION` (`1`).
 *   2. `struct_size` MUST equal `sizeof(svsdk_plugin_descriptor_v1)`.
 *   3. All elements of `reserved[8]` MUST be zero-initialized.
 *   4. No C++ ABI, RTTI, exceptions, or internal `sv::*` types cross this boundary.
 */

#ifndef SVSDK_PLUGIN_ABI_H
#define SVSDK_PLUGIN_ABI_H

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SVSDK_PLUGIN_ABI_VERSION
/** @brief Current frozen C plugin descriptor ABI version (`1`). */
#define SVSDK_PLUGIN_ABI_VERSION 1u
#endif

#ifndef SVSDK_STATUS_T_DEFINED
/** @cond */
#define SVSDK_STATUS_T_DEFINED
/** @endcond */
/** @brief Signed 32-bit status code returned by all C ABI and plugin SPI entry points. */
typedef int32_t svsdk_status_t;
#endif

#ifndef SVSDK_GRAPH_T_DEFINED
/** @cond */
#define SVSDK_GRAPH_T_DEFINED
/** @endcond */
/** @brief Opaque handle to a multi-domain `DesignGraph`. */
typedef struct svsdk_graph svsdk_graph_t;
#endif

/** @brief Bitmask capability flags mirroring `sv::plugin::PluginCapability`. */
enum svsdk_plugin_capability {
  SVSDK_CAP_NONE = 0,              /**< No capabilities declared. */
  SVSDK_CAP_FRONTEND = 0x01,       /**< Parses an auxiliary domain collateral format. */
  SVSDK_CAP_OVERLAY_SCHEMA = 0x02, /**< Contributes a named overlay property schema. */
  SVSDK_CAP_PASS = 0x04,           /**< Runs an analysis or annotation pass over a graph. */
  SVSDK_CAP_BACKEND = 0x08,        /**< Emits a downstream artifact or netlist format. */
  SVSDK_CAP_SIDECAR = 0x10,        /**< Produces or consumes external sidecar data. */
  SVSDK_CAP_PROJECTION = 0x20      /**< Provides a UI or summary projection view. */
};

/**
 * @brief Pass callback signature invoked by `svsdk_registry_run_passes`.
 *
 * @param graph Borrowed mutable design graph handle valid for the duration of the call.
 * @param user_data Opaque caller-owned pointer supplied in `svsdk_plugin_descriptor_v1::user_data`.
 * @return `SVSDK_OK` (0) on success, or a non-zero `svsdk_status_code` on failure.
 */
typedef svsdk_status_t (*svsdk_plugin_pass_fn)(svsdk_graph_t* graph, void* user_data);

/**
 * @brief Frozen v1 C plugin descriptor registered via `svsdk_registry_register_c_plugin`.
 *
 * Lifetime invariant: string fields (`id`, `name`, `version`) are copied by the
 * registry during registration; `on_pass` and `user_data` must remain valid for
 * the lifetime of the `svsdk_registry_t`.
 */
struct svsdk_plugin_descriptor_v1 {
  uint32_t abi_version;         /**< Must equal `SVSDK_PLUGIN_ABI_VERSION` (`1`). */
  uint32_t struct_size;         /**< Must equal `sizeof(svsdk_plugin_descriptor_v1)`. */
  const char* id;               /**< Required unique non-empty reverse-DNS plugin identifier. */
  const char* name;             /**< Human-readable display name (defaults to `id` if NULL). */
  const char* version;          /**< Semantic version string (e.g. `"1.0.0"`). */
  uint32_t capabilities;        /**< Bitmask of `enum svsdk_plugin_capability` values. */
  svsdk_plugin_pass_fn on_pass; /**< Optional graph pass callback (required if `SVSDK_CAP_PASS`). */
  void* user_data;              /**< Opaque caller context forwarded verbatim to `on_pass`. */
  uint64_t reserved[8];         /**< Reserved for future ABI extensions; MUST be zero-filled. */
};

/** @brief Convenience typedef for `struct svsdk_plugin_descriptor_v1`. */
typedef struct svsdk_plugin_descriptor_v1 svsdk_plugin_descriptor_v1;

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVSDK_PLUGIN_ABI_H */
