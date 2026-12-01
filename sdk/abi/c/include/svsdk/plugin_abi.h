/* =============================================================================
 * svsdk/plugin_abi.h — Frozen Versioned C11 Plugin Vtable SPI (v1)
 * =============================================================================
 *
 * Defines the binary-stable C plugin descriptor (`svsdk_plugin_descriptor_v1`)
 * accepted by `svsdk_registry_register_c_plugin`.
 *
 * Binary compatibility rules:
 *   1. `abi_version` MUST equal `SVSDK_PLUGIN_ABI_VERSION` (1).
 *   2. `struct_size` MUST equal `sizeof(svsdk_plugin_descriptor_v1)`.
 *   3. All elements of `reserved[8]` MUST be zero-initialized.
 *   4. No C++ ABI, RTTI, exceptions, or internal `sv::*` types cross this boundary.
 * =============================================================================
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
#define SVSDK_PLUGIN_ABI_VERSION 1u
#endif

#ifndef SVSDK_STATUS_T_DEFINED
#define SVSDK_STATUS_T_DEFINED
typedef int32_t svsdk_status_t;
#endif

#ifndef SVSDK_GRAPH_T_DEFINED
#define SVSDK_GRAPH_T_DEFINED
typedef struct svsdk_graph svsdk_graph_t;
#endif

/* Bitmask capability flags mirroring `sv::plugin::PluginCapability`. */
enum svsdk_plugin_capability {
  SVSDK_CAP_NONE = 0,
  SVSDK_CAP_FRONTEND = 0x01,
  SVSDK_CAP_OVERLAY_SCHEMA = 0x02,
  SVSDK_CAP_PASS = 0x04,
  SVSDK_CAP_BACKEND = 0x08,
  SVSDK_CAP_SIDECAR = 0x10,
  SVSDK_CAP_PROJECTION = 0x20
};

/* Pass callback signature invoked by `svsdk_registry_run_passes`. */
typedef svsdk_status_t (*svsdk_plugin_pass_fn)(svsdk_graph_t* graph, void* user_data);

/* Frozen v1 C plugin descriptor. */
struct svsdk_plugin_descriptor_v1 {
  uint32_t abi_version;
  uint32_t struct_size;
  const char* id;
  const char* name;
  const char* version;
  uint32_t capabilities;
  svsdk_plugin_pass_fn on_pass;
  void* user_data;
  uint64_t reserved[8];
};

typedef struct svsdk_plugin_descriptor_v1 svsdk_plugin_descriptor_v1;

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVSDK_PLUGIN_ABI_H */
