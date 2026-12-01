# `sv::plugin` — Microkernel 6-SPI Plugin Registry

Zero-dependency, deterministic plugin microkernel supporting six orthogonal Service Provider Interfaces (SPIs) over `sv::spine::DesignGraph`:

1. `kFrontend` — ingest source buffers (SV, UPF, SystemC, SDC, RDL) into `DesignGraph`
2. `kOverlaySchema` — declare and author layered domain overlay schemas
3. `kPass` — execute deterministic analysis/annotation passes over `DesignGraph`
4. `kBackend` — emit target artifacts (BTOR2, AIGER, JSON, netlists)
5. `kSidecar` — expose external MCP/RPC/tool sidecars
6. `kProjection` — project specialized views (hierarchy, waveforms, schematics)

**Host isolation invariant:** `sv::plugin` never calls `dlopen`/`LoadLibrary`. External dynamic manifests are materialized solely via a host-injected `DynamicLoaderFn` callback.

## CMake Target & Dependencies

- **Target:** `sv::plugin` (`sv_plugin`, static library)
- **Public dependencies:** `sv::base`, `sv::spine`
- **Acyclic invariant:** must not depend on `sv::query`, `sv::kdb`, `sv::lint`, `sv::refactor`, or `sv::lsp`
- **Public header:** `include/sv/plugin/registry.hpp`

## Key Types & Functions (`namespace sv::plugin`)

- **Versioning & Capabilities:** `kPluginAbiVersion` (`1u`), `PluginCapability`, `HasCapability(mask, cap)`, `PluginCapabilityName(cap)`
- **Manifests & Callbacks:** `PluginManifest`, `ParsePluginManifestJson(json)`, `FrontendFn`, `PassFn`, `PluginDescriptor`, `DynamicLoaderFn`
- **`PluginRegistry`:**
  - `RegisterPlugin(descriptor)` (enforces non-empty unique `id` and `abi_version == 1`)
  - `RegisterCoreBuiltins()` (`svlang.frontend.sv`, `svlang.overlay.upf`, `svlang.pass.power_crossings`)
  - `FindById(id)`, `FindByCapability(cap)`, `FindFrontendForExtension(ext)`, `ListPlugins()`, `PluginCount()`
  - `RunFrontend(ext_or_id, graph, source_uri, content, cancel)`
  - `RunPasses(graph, cancel)` (deterministic lexicographical `id` order)
  - `LoadDynamicManifest(manifest, host_loader)`

## Usage

```cpp
#include "sv/plugin/registry.hpp"

sv::plugin::PluginRegistry reg;
(void)reg.RegisterCoreBuiltins();

sv::plugin::PluginDescriptor custom;
custom.manifest.id = "acme.pass.audit";
custom.manifest.name = "Acme Audit Pass";
custom.manifest.version = "1.0.0";
custom.manifest.capabilities = static_cast<uint32_t>(sv::plugin::PluginCapability::kPass);
custom.on_pass = [](sv::spine::DesignGraph& g, const sv::CancellationToken& c) -> sv::Status {
  SV_TRY(c.Check("acme.pass.audit"));
  (void)g.EntityCount();
  return sv::OkStatus();
};
(void)reg.RegisterPlugin(std::move(custom));
```

## Tests

- [`tests/test_spine_plugin.cpp`](../../tests/test_spine_plugin.cpp) (`sv_spine_plugin_test`)
