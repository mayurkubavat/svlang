# Multi-Domain SDK (`svlang-sdk`)

`svlang-sdk` (`sdk/`) exposes the multi-domain C++23 compiler spine (SystemVerilog 1800-2023, UPF 3.1/CPF, SystemC 3.0/TLM-2.0, SDC, SystemRDL 2.0/IP-XACT) behind a frozen **49-symbol C11 & Apache Arrow ABI v1.2** (`libsvlang_sdk_c`) with official bindings in C++23, Python, Safe Rust, and TypeScript.

See [Multi-Domain C++23 & C11 SDK Architecture](../architecture/sdk-cpp.md) for the layered design.

## C++23 RAII Facade (`<svsdk/session.hpp>`)

Link against `sv::sdk_cpp` via CMake (`find_package(svlang-sdk CONFIG REQUIRED)`):

```cpp
#include <cstdio>
#include "svsdk/session.hpp"

int main() {
  svsdk::Host host;
  if (!host.SetFile("rtl/top.sv",
                    "module top(input logic [7:0] a, output logic [7:0] y); "
                    "assign y = a + 8'd1; endmodule\n")) {
    return 1;
  }
  auto snap = host.TakeSnapshot();
  auto graph = snap ? snap->BuildGraph("top") : std::unexpected(snap.error());
  auto table = graph ? graph->ExportEntitiesArrow() : std::unexpected(graph.error());
  if (!table) return 1;
  std::printf("rev=%llu entities=%zu\n",
              static_cast<unsigned long long>(snap->Revision()),
              table->RowCount());
  return 0;
}
```

## Python Bindings (`svlang_sdk`)

`sdk/bindings/python/` wraps `libsvlang_sdk_c` via `ctypes` with context-managed handles, typed `SdkError` exceptions, and zero-copy Apache Arrow PyCapsule export (`__arrow_c_array__`):

```python
from svlang_sdk import Host

with Host() as host:
    host.set_file(
        "rtl/top.sv",
        "module top(input logic [7:0] a, output logic [7:0] y); assign y = a + 8'd1; endmodule\n",
    )
    with host.take_snapshot() as snap:
        with snap.build_graph("top") as graph:
            table = graph.entities_arrow()
            print(table.to_pylist())
            # Or pass directly to PyArrow / Polars / DuckDB via __arrow_c_array__
```

Core classes:

- `Host`: mutable virtual filesystem, file updates, overlay/refactoring commits, and `.svdb` snapshot loading.
- `Snapshot`: immutable point-in-time analysis view (`revision`, `build_graph()`, `lint_file()`, `run_analysis()`).
- `Graph`: unified multi-domain `EntityId` graph (`entities_arrow()`, `export_entities()`, `fanin_cone()`, `explain_overlay()`, `save_svdb()`).
- `ArrowEntityTable`: owns `ArrowSchema` and `ArrowArray` C structs, implements `__arrow_c_array__()` for zero-copy transfer, and provides `to_pylist()` with full offset and null-bitmap support.

## Safe Rust Bindings (`svlang-sdk`)

`sdk/bindings/rust/` provides safe RAII wrappers (`Host`, `Snapshot`, `Graph`, `ArrowEntityTable`) over `libsvlang_sdk_c` without C++ toolchain coupling.

## TypeScript / Node.js Bindings (`@svlang/sdk`)

`sdk/bindings/ts/` provides a zero-dependency Node.js client (`McpClient`, typed `src/index.d.ts` declarations) targeting `svlang-cpp mcp` (MCP 2026-07-28) and CLI workflows:

```ts
import { McpClient } from "@svlang/sdk";

const client = await McpClient.connect({ binPath: "svlang-cpp" });
const tools = await client.listTools();
await client.close();
```

## Runnable Multi-Language Examples

See [`sdk/examples/getting_started/`](https://github.com/mayurkubavat/svlang/tree/main/sdk/examples/getting_started):

- C11 ABI smoke (`c_abi_smoke/main.c`)
- C11 plugin authoring overlays (`c_plugin/custom_plugin.c`)
- Python + PyArrow UPF crossing auditor (`python_upf_audit/upf_crossing_audit.py`)
- C++23 SDC + SystemRDL drift auditor (`cpp_sdc_rdl_audit/sdc_rdl_drift_audit.cpp`)
- Safe Rust fanin-cone & `.svdb` v2 auditor (`rust_cone_svdb_audit/src/main.rs`)
