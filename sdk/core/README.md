# `core/` — Core Runtime, Query, Spine, Refactoring, and Plugin Layer

Layer 0 and Layer 2 foundation libraries of `svlang-sdk`. Every library in `core/` compiles with `-std=c++23 -fno-exceptions -fno-rtti`, has zero third-party runtime dependencies, performs zero direct filesystem or process I/O (`dlopen`/`system`/`popen` are forbidden by `scripts/gate.sh`), and obeys a strict acyclic `#include` DAG.

## Components

| Directory | CMake Target | Dependencies | Responsibility |
| --- | --- | --- | --- |
| [`base/`](base/README.md) | `sv::base` | *(none)* | Strong dense 32-bit IDs, `Result<T>`/`Error`, `Arena`, `EpochArena`, `SideTable`, `Context`, `Logic4`, `VfsOverlay`/`VfsSnapshot`, `CancellationToken`, and diagnostics. |
| [`query/`](query/README.md) | `sv::query` | `sv::base` | Salsa-style `AnalysisHost`/`AnalysisSnapshot`, durability tiers (`kLow`/`kMedium`/`kHigh`), input-hash early cutoff, `changed_at` backdating, and reader cancellation. |
| [`spine/`](spine/README.md) | `sv::spine` | `sv::base`, `sv::syntax`, `sv::sema`, `sv::ir_rtl`, `sv::ir_power` | Unified multi-domain `DesignGraph`, `CanonicalPath`, OpenUSD-style layered `OverlayRegistry` + `ExplainValueSource`, fanin/fanout cones, and power-crossing detection. |
| [`refactor/`](refactor/README.md) | `sv::refactor` | `sv::base`, `sv::syntax`, `sv::lint` | Transactional, macro-aware `AtomicChange` over `VfsSnapshot`/`VfsOverlay` with speculative re-parse verification and unified diffs. |
| [`plugin/`](plugin/README.md) | `sv::plugin` | `sv::base`, `sv::spine` | 6-SPI microkernel `PluginRegistry` (`kFrontend`, `kOverlaySchema`, `kPass`, `kBackend`, `kSidecar`, `kProjection`) with JSON manifest parsing and host-injected dynamic loading. |

## Verification

```bash
ctest --preset dev -R "sv_(base|query|spine_plugin|refactor)_test" --output-on-failure
```
