# `sv::refactor` — Macro-Aware Transactional Multi-File Edits

Pure-C++23, zero-filesystem-I/O refactoring engine operating over immutable `sv::VfsSnapshot`s and transactional `sv::VfsOverlay` commits. Validates byte ranges, detects overlaps, prevents accidental macro-call erasure (`sv::lint::DropsMacroCall`), speculatively re-parses edited SystemVerilog buffers (`sv::syntax::ParseSourceString`), and emits unified diffs and RFC 8259 JSON dry-run summaries.

## CMake Target & Dependencies

- **Target:** `sv::refactor` (`sv_refactor`, static library)
- **Public dependencies:** `sv::base`, `sv::syntax`, `sv::lint`
- **Acyclic invariant:** must not depend on `sv::query`, `sv::spine`, `sv::kdb`, `sv::plugin`, or `sv::lsp`
- **Public header:** `include/sv/refactor/atomic_change.hpp`

## Key Types & Functions (`namespace sv::refactor`)

- **`FileEdit`:** `path`, `byte_offset`, `byte_length`, `replacement`, `safety` (`sv::lint::FixSafety`), `rule_id`, `rationale`
- **`EditConflict`:** `path`, `reason` (`"file_not_found"`, `"out_of_bounds"`, `"overlap"`, `"drops_macro_call"`, `"unsafe_disallowed"`, `"display_only"`, `"introduces_parse_error"`), `byte_offset`, `byte_length`, `rule_id`
- **`PreviewOptions`:** `allow_unsafe`, `reject_macro_drops`, `verify_parse`, `atomic_all_or_nothing`
- **`FileChangePreview`** & **`ChangePreview`:** `ok`, `title`, `files`, `conflicts`, `combined_unified_diff`, `ToJson()`
- **`AtomicChange`:** `AddEdit()`, `FromLintFindings(path, findings, opts, title)`, `Preview(vfs, options, cancel)`, `ApplyToVfs(vfs, next_rev, options, cancel)`

## Usage

```cpp
#include "sv/refactor/atomic_change.hpp"

sv::VfsOverlay vfs;
vfs.SetFile("rtl/top.sv", "module top(output reg q); endmodule\n", sv::Durability::kLow, 1);

auto lint_res = sv::lint::LintBuffer("rtl/top.sv", *vfs.Freeze(1)->ReadFile("rtl/top.sv"));
auto change = sv::refactor::AtomicChange::FromLintFindings("rtl/top.sv", lint_res.findings);

sv::refactor::PreviewOptions opts{.allow_unsafe = false, .verify_parse = true};
auto applied = change.ApplyToVfs(vfs, /*next_rev=*/2, opts);
if (applied.has_value() && applied->ok) {
  auto summary_json = applied->ToJson();
  (void)summary_json;
}
```

## Tests

- [`tests/refactor_test.cpp`](../../tests/refactor_test.cpp) (`sv_refactor_test`)
