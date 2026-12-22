# svlang-sdk for Python

Use Python to inspect a SystemVerilog design, save a snapshot or export entities to Apache Arrow. Install the bindings with `python3 -m pip install svlang-sdk`. The wheel uses `ctypes` and needs a separate native library (`libsvlang_sdk_c`).

## Set up the native library

If you already have the library, set `SVLANG_SDK_LIB` to its full path. Otherwise, on macOS or Linux, start at the root of the [svlang 0.10.5 source tree](https://github.com/mayurkubavat/svlang/tree/v0.10.5). You need CMake 3.28 or later, Ninja and a C++23 compiler.

```sh
cd sdk
cmake --preset release
cmake --build --preset release --target svlang_sdk_c -j 4
export SVLANG_SDK_LIB_DIR="$PWD/build/release/abi/c"
```

Run the examples in the same shell. The bindings check `SVLANG_SDK_LIB` first, then `SVLANG_SDK_LIB_DIR`, nearby SDK builds and the system library path.

## Build a design graph

```python
from svlang_sdk import Host, abi_version

print(abi_version())
with Host() as host:
    host.set_file("top.sv", "module top(input logic a, output logic y); assign y = ~a; endmodule\n")
    with host.take_snapshot() as snapshot, snapshot.build_graph("top") as graph:
        print(graph.entity_count)
        with graph.entities_arrow() as table:
            print(table.row_count, table.column_names)
            rows = table.to_pylist()
```

Expect ABI `(1, 2)` with the 0.10.5 SDK and a nonempty graph. You can inspect the entity table as Python dictionaries without installing `pyarrow`.

## Export to Apache Arrow

Install `pyarrow` with `python3 -m pip install "svlang-sdk[arrow]"`. Run this example in a scratch folder because it writes `top.svdb`.

```python
import pyarrow as pa
from svlang_sdk import Durability, Graph, Host, abi_version

print("C ABI:", abi_version())  # (1, 2) with the 0.10.5 SDK

with Host() as host:
    host.set_file(
        "rtl/top.sv",
        "module top(input logic [7:0] a, output logic [7:0] y); assign y = ~a; endmodule\n",
        Durability.LOW,
    )
    host.set_file(
        "pwr/top.upf",
        "upf_version 3.1\ncreate_power_domain PD_TOP -include_scope\n",
        Durability.HIGH,
    )

    with host.take_snapshot() as snap, snap.build_graph("top") as graph:
        # Zero-copy Apache Arrow PyCapsule export (no pyarrow.cffi boilerplate).
        arr = pa.array(graph.entities_arrow())
        batch = pa.RecordBatch.from_struct_array(arr)
        print(batch.num_rows, batch.schema.names)

        # Immutable .svdb snapshot persistence (ABI v1.1).
        graph.save_svdb("top.svdb")
        summary = Graph.inspect_svdb("top.svdb")
        with Graph.load_svdb("top.svdb") as loaded:
            assert loaded.entity_count == summary["entity_count"]
```

## Public API

- **Lifecycle & Errors:** `abi_version()`, `inspect_svdb(path)`, `Durability`, `StatusCode`, `SdkError` (`.code`, `.message`)
- **`Host`:** `revision`, `set_file(path, content, durability=Durability.LOW)`, `remove_file(path)`, `take_snapshot()`
- **`Snapshot`:** `revision`, `is_cancelled`, `build_graph(top_module=None)`, `lint_file(path)`
- **`Graph`:** `entity_count`, `find_entity(path)`, `export_entities(...)`, `fanin_cone(...)`, `explain_overlay(...)`, `apply_overlay_str(...)`, `power_crossings()`, `entities_arrow()`, `save_svdb(path)`, `Graph.load_svdb(path)`, `Graph.inspect_svdb(path)`
- **`ArrowEntityTable`:** `__arrow_c_schema__()`, `__arrow_c_array__(requested_schema=None)`, `row_count`, `column_count`, `column_names`, `column_formats`, `to_pylist()`, `close()`
- **`AtomicChange`:** `add_edit(...)`, `preview(snapshot, ...)`, `apply_to_host(host, ...)`
- **`Registry`:** `register_builtins()`, `list_plugins()`, `run_passes(graph)`

## Running Tests

```bash
PYTHONPATH=sdk/bindings/python python3 -m unittest discover -s sdk/bindings/python/tests -v
```
