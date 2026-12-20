# `sv::query` — Incremental Query Host & Memoized Snapshots

Thread-safe, Salsa-style incremental computation engine layered directly over `sv::base`. Manages workspace revisions, `VfsOverlay` mutations, durability watermarks (`kLow`, `kMedium`, `kHigh`), snapshot-scoped `EpochArena` rotation, cooperative reader cancellation (`CancelReason::kPendingWrite`), input-hash early cutoff, and `changed_at` backdating.

## CMake Target & Dependencies

- **Target:** `sv::query` (`sv_query`, static library)
- **Public dependencies:** `sv::base`
- **Acyclic invariant:** must not depend on `sv::syntax`, `sv::sema`, `sv::ir_*`, `sv::spine`, `sv::lint`, `sv::refactor`, `sv::plugin`, or `sv::lsp`
- **Public headers (`include/sv/query/`):** `filelist.hpp`, `host.hpp`, `workspace.hpp`

## Key Types & Functions (`namespace sv::query`)

- **`AnalysisHost` (`host.hpp`):** `ApplyChange(std::span<const FileDelta>)`, `ApplyChangeIfRevision(expected_rev, deltas)`, `SetFile(path, content, durability)`, `RemoveFile(path)`, `Snapshot()`, `CurrentRevision()`, `DurabilityChangedAt(durability)`, `Stats()`, `CacheSize()`, `ClearCache()`
- **`AnalysisSnapshot` (`host.hpp`):** cheaply copyable immutable revision handle with `GetRevision()`, `Vfs()`, `VfsPtr()`, `Arena()`, `CancelToken()`, `CheckCancelled()`, `LastChangedAt(query_kind, key)`, and `Memoize<T>(query_kind, key, dep_durability, input_hash, compute, semantic_hash_fn)`
- **Filelists & Workspace (`filelist.hpp`, `workspace.hpp`):** `FilelistSpec`, `ParseFilelist()`, `WorkspaceConfig`, `WorkspaceSession`
- **Supporting types:** `FileDelta`, `QueryStats` (`total_queries`, `cache_hits`, `early_cutoffs`, `recomputations`, `cancelled_queries`, `revisions_committed`), `MemoEntry`, `HashCombine(seed, value)`

## Usage

```cpp
#include "sv/query/host.hpp"

sv::query::AnalysisHost host;
host.SetFile("rtl/top.sv", "module top; endmodule\n", sv::Durability::kLow);

sv::query::AnalysisSnapshot snap = host.Snapshot();
auto entry = snap.Vfs().GetEntry("rtl/top.sv");
auto res = snap.Memoize<size_t>(
    "line_count", "rtl/top.sv", entry->durability, entry->content_hash,
    [](const sv::query::AnalysisSnapshot& s) -> sv::Result<size_t> {
      SV_TRY(s.CheckCancelled("line_count"));
      auto text = s.Vfs().ReadFile("rtl/top.sv").value_or("");
      return text.size();
    },
    [](const size_t& n) { return static_cast<uint64_t>(n); });
```

## Tests

- [`tests/query_test.cpp`](../../tests/query_test.cpp) (`sv_query_test`)
