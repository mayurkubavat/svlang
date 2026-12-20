# `sv::base` — Foundation Primitives

Zero-dependency Layer 0 primitives shared by every library in `svlang-sdk`. Provides dense 32-bit `StrongId<Tag>` handles, `-fno-exceptions` error handling (`sv::Result<T>`), monotonic and epoch-scoped bump arenas, O(1) epoch-reset external side tables, arbitrary-width 4-state `Logic4` vectors, pure in-memory VFS snapshots, cooperative cancellation, and multi-format diagnostics.

## CMake Target & Dependencies

- **Target:** `sv::base` (`sv_base`, static library)
- **Public dependencies:** none (leaf of the acyclic DAG; must never `#include` any other `sv/*` component)
- **Public headers (`include/sv/base/`):** `arena.hpp`, `cancel.hpp`, `context.hpp`, `diag_pragma.hpp`, `diagnostic.hpp`, `epoch_arena.hpp`, `error.hpp`, `format.hpp`, `ids.hpp`, `json.hpp`, `logic4.hpp`, `range_span.hpp`, `side_table.hpp`, `valsem_oracle.hpp`, `vfs.hpp`, `work_pool.hpp`

## Key Types & Functions (`namespace sv`)

- **IDs (`ids.hpp`):** `StrongId<Tag>`, `FileId`, `ScopeId`, `SymbolId`, `SignalId`, `ArrayId`, `ProcessId`, `StmtId`, `PartitionId`, `ClassId`, `ObjectId`, `NetId`, `DriverId`, `NodeId`, `ExprId`, `TypeId`, `EntityId`, `LayerId`, `Revision`
- **Errors (`error.hpp`):** `ExitCode`, `ErrorCode`, `SourceLoc`, `Error`, `Result<T>` (`std::expected<T, Error>`), `Status`, `OkStatus()`, `DidYouMean()`, `SV_ASSIGN_OR_RETURN`, `SV_RETURN_IF_ERROR`, `SV_TRY`, `SV_CHECK`
- **Memory & Metadata (`arena.hpp`, `epoch_arena.hpp`, `side_table.hpp`, `context.hpp`):** `Arena` (`Alloc<T>`, `AllocSpan<T>`, `AllocString`, `Reset`), `EpochArena` (`EpochId`, `GetArena`, `LiveEpochs`), `SideTable<Id, Value>` (`Set`, `Find`, `Contains`, `Clear`), `Context`
- **VFS (`vfs.hpp`):** `Durability` (`kLow`, `kMedium`, `kHigh`), `Fnv1a64()`, `NormalizeVfsPath()`, `VfsFileEntry`, `VfsSnapshot`, `VfsOverlay` (`SetFile`, `RemoveFile`, `Freeze`)
- **Cancellation (`cancel.hpp`):** `CancelReason` (`kNone`, `kPendingWrite`, `kUserRequested`, `kBudgetExceeded`), `CancellationSource`, `CancellationToken` (`IsCancelled`, `Reason`, `Check`, `None`)
- **4-State Logic, JSON, Range Math, Concurrency & Diagnostics (`logic4.hpp`, `json.hpp`, `range_span.hpp`, `work_pool.hpp`, `diagnostic.hpp`, `diag_pragma.hpp`, `format.hpp`):** `Bit4`, `NetKind`, `Logic4`, `sv::base::JsonValue`/`ParseJson()`/`EscapeJson()`/`AppendEscapedJson()`, `sv::base::CheckedRangeSpan()`/`ClampedRangeSpan()`, `WorkPool`, `Diagnostic`, `DiagnosticBag`, `RenderHuman()`, `RenderJson()`, `RenderSarif()`, `Format()`

## Usage

```cpp
#include "sv/base/cancel.hpp"
#include "sv/base/epoch_arena.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"

sv::Result<sv::Revision> StageFile(sv::VfsOverlay& vfs, sv::CancellationToken cancel) {
  SV_TRY(cancel.Check("stage_file"));
  vfs.SetFile("rtl/top.sv", "module top; endmodule\n", sv::Durability::kLow, 1);
  auto snap = vfs.Freeze(1);
  sv::EpochArena epoch(snap->GetRevision());
  (void)epoch.GetArena().AllocString("top");
  return snap->GetRevision();
}
```

## Tests

- [`tests/base_test.cpp`](../../tests/base_test.cpp) (`sv_base_test`)
