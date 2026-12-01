# `sv::sdk_cpp` — Header-Only C++23 RAII Facade

Zero-overhead, header-only C++23 RAII wrapper over the frozen C11 ABI (`<svsdk/c_api.h>` and `<svsdk/arrow_abi.h>`). Depends **only** on `sv::sdk_c` and the C++23 standard library (zero internal `sv/*` headers) and compiles cleanly with `-fno-exceptions -fno-rtti`.

## CMake Target & Dependencies

- **Target:** `sv::sdk_cpp` (`sv_sdk_cpp`, `INTERFACE` header-only library)
- **Public dependencies:** `sv::sdk_c` (`libsvlang_sdk_c`), `cxx_std_23`
- **Public header:** `include/svsdk/session.hpp`
- **ABI contract:** inherits the binary stability guarantees of [`abi/c/`](../../abi/c/README.md)

## Key Types & Functions (`namespace svsdk`)

- **Error handling:** `Error` (`svsdk_status_t code`, `std::string message`), `Result<T>` (`std::expected<T, Error>`), `Status` (`std::expected<void, Error>`)
- **`Host`:** `SetFile(path, content, durability)`, `RemoveFile(path)`, `Revision()`, `TakeSnapshot()`
- **`Snapshot`:** `Revision()`, `IsCancelled()`, `BuildGraph(top_module)`, `LintFileJson(path)`
- **`Graph`:** `EntityCount()`, `FindEntity(canonical_path)`, `ExportEntitiesJson()`, `FaninConeJson()`, `ExplainOverlayJson()`, `ApplyOverlayStr()`, `PowerCrossingsJson()`, `ExportEntitiesArrow()`
- **`ArrowTable`:** owns `ArrowSchema` + `ArrowArray` (auto-invokes `release`), provides `RowCount()`, `ColumnCount()`, `ColumnName()`, `ColumnFormat()`, `Uint32At()`, `Utf8At()`, and typed entity accessors (`EntityIdAt`, `ParentIdAt`, `KindAt`, `NameAt`, `PathAt`, `WidthAt`)
- **`AtomicChange`:** `AddEdit()`, `PreviewJson(snap, allow_unsafe, verify_parse)`, `ApplyToHost(host, allow_unsafe, verify_parse)`
- **`Registry`:** `RegisterBuiltins()`, `RegisterCPlugin(desc)`, `ListJson()`, `RunPasses(graph)`

## Usage

```cpp
#include "svsdk/session.hpp"

svsdk::Host host;
(void)host.SetFile("top.sv", "module top(input logic a, output logic y); assign y = ~a; endmodule\n");
auto snap = host.TakeSnapshot();
auto graph = snap->BuildGraph("top");
auto table = graph->ExportEntitiesArrow();
for (size_t i = 0; i < table->RowCount(); ++i) {
  auto path = table->PathAt(i);
  (void)path;
}
```

## Tests

- [`tests/test_c_api.cpp`](../../tests/test_c_api.cpp) (`sv_c_api_test`)
