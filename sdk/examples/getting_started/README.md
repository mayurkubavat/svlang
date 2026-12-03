# Getting Started Examples

Five minimal, standalone polyglot examples (<150 LOC each) demonstrating how downstream tools consume an installed `svlang-sdk` package across C11, C++23, Python/PyArrow, and Safe Rust:

| Example | Language | LOC | SDK Surface | Verified Task |
| :--- | :--- | ---: | :--- | :--- |
| [`c_abi_smoke/`](c_abi_smoke/main.c) | C11 | 141 | Layer 3 (`sv::sdk_c`) | VFS -> Snapshot -> DesignGraph -> JSON/Arrow -> Lint |
| [`c_plugin/`](c_plugin/custom_plugin.c) | C11 | 123 | Layer 3 (6-SPI ABI) | Custom deterministic pass + overlay provenance |
| [`python_upf_audit/`](python_upf_audit/upf_crossing_audit.py) | Python | 68 | Layer 3 (PyCapsule) | Zero-copy PyArrow UPF crossing & provenance audit |
| [`cpp_sdc_rdl_audit/`](cpp_sdc_rdl_audit/sdc_rdl_drift_audit.cpp) | C++23 | 81 | Layers 1–2 (`sv::sdk`) | SDC clock & SystemRDL CSR drift audit vs. RTL |
| [`rust_cone_svdb_audit/`](rust_cone_svdb_audit/src/main.rs) | Safe Rust | 62 | Layer 3 (`svlang-sdk`) | Fanin cone, 6-col Arrow export, and `.svdb` v2 round-trip |

The two C11 examples compile as strict C11 (`-std=c11 -Wall -Wextra -Wpedantic -Werror`) with zero C++ headers and are continuously verified in step `[7/7]` of `sdk/scripts/gate.sh`.

## 1. `c_abi_smoke/` — End-to-End C11 ABI Walkthrough

- **Source**: [`c_abi_smoke/main.c`](c_abi_smoke/main.c)
- **CMake**: [`c_abi_smoke/CMakeLists.txt`](c_abi_smoke/CMakeLists.txt)
- **Headers used**: `<svsdk/c_api.h>`, `<svsdk/arrow_abi.h>`

### What It Demonstrates

1. Verifies runtime ABI compatibility via `svsdk_abi_version(&major, &minor)` against `SVSDK_ABI_VERSION_MAJOR` (`1`) / `SVSDK_ABI_VERSION_MINOR` (`0`).
2. Creates an incremental analysis host (`svsdk_host_create`) and ingests virtual SystemVerilog (`SVSDK_DURABILITY_LOW`) and UPF (`SVSDK_DURABILITY_MEDIUM`) files into its in-memory VFS.
3. Captures an immutable snapshot (`svsdk_host_snapshot_take`) and builds a unified multi-domain `DesignGraph` (`svsdk_snapshot_build_graph`).
4. Resolves canonical paths (`svsdk_graph_find_entity(graph, "/top/y", &y_id)`), exports byte-budgeted RFC 8259 JSON (`svsdk_graph_export_entities_json`), and exports a zero-copy Apache Arrow C Data Interface `+s` `StructArray` (`svsdk_graph_export_entities_arrow`), releasing both `ArrowArray` and `ArrowSchema`.
5. Runs static linting on a virtual file (`svsdk_snapshot_lint_file_json`) and tears down all owned handles and heap strings cleanly (`svsdk_string_destroy`, `svsdk_graph_destroy`, `svsdk_snapshot_destroy`, `svsdk_host_destroy`).

### Build & Run

```bash
# Install svlang-sdk first (from sdk/)
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /tmp/svlang-sdk-prefix

# Configure, build, and execute c_abi_smoke
cmake -S examples/getting_started/c_abi_smoke -B /tmp/build_c_abi_smoke -G Ninja \
  -DCMAKE_PREFIX_PATH=/tmp/svlang-sdk-prefix
cmake --build /tmp/build_c_abi_smoke
/tmp/build_c_abi_smoke/c_abi_smoke
```

Expected output:

```text
c_abi_smoke OK: abi=1.1 rev=2 entities=<N> y_id=<ID>
```

---

## 2. `c_plugin/` — Custom C11 Microkernel Plugin Pass

- **Source**: [`c_plugin/custom_plugin.c`](c_plugin/custom_plugin.c)
- **CMake**: [`c_plugin/CMakeLists.txt`](c_plugin/CMakeLists.txt)
- **Headers used**: `<svsdk/c_api.h>`, `<svsdk/plugin_abi.h>`

### What It Demonstrates

1. Populates a zero-initialized, versioned `svsdk_plugin_descriptor_v1` (`abi_version = SVSDK_PLUGIN_ABI_VERSION`, `struct_size = sizeof(svsdk_plugin_descriptor_v1)`, `reserved[8]` all zeros) advertising `SVSDK_CAP_PASS | SVSDK_CAP_OVERLAY_SCHEMA`.
2. Implements a custom C11 pass callback (`svsdk_plugin_pass_fn`) receiving `(svsdk_graph_t* graph, void* user_data)` that inspects entity counts and attaches an overlay opinion onto `/top` via `svsdk_graph_apply_overlay_str`.
3. Registers built-in plugins (`svsdk_registry_register_builtins`), registers the custom C plugin (`svsdk_registry_register_c_plugin`), and runs all registered passes in deterministic sorted ID order (`svsdk_registry_run_passes`).
4. Verifies overlay provenance via `svsdk_graph_explain_overlay_json(graph, top_id, "example.audit", "status", ...)`.

### Build & Run

```bash
cmake -S examples/getting_started/c_plugin -B /tmp/build_c_plugin -G Ninja \
  -DCMAKE_PREFIX_PATH=/tmp/svlang-sdk-prefix
cmake --build /tmp/build_c_plugin
/tmp/build_c_plugin/custom_plugin
```

Expected output:

```text
c_plugin OK: runs=1 entities=<N> overlay_verified=1
```

## 3. `python_upf_audit/` — Zero-Copy Python + PyArrow UPF Crossing Auditor

- **Source**: [`python_upf_audit/upf_crossing_audit.py`](python_upf_audit/upf_crossing_audit.py)

```bash
PYTHONPATH=bindings/python SVLANG_SDK_LIB=/tmp/svlang-sdk-prefix/lib/libsvlang_sdk_c.dylib \
  python3 examples/getting_started/python_upf_audit/upf_crossing_audit.py
```

---

## 4. `cpp_sdc_rdl_audit/` — Multi-Domain C++23 SDC + SystemRDL Drift Auditor

- **Source**: [`cpp_sdc_rdl_audit/sdc_rdl_drift_audit.cpp`](cpp_sdc_rdl_audit/sdc_rdl_drift_audit.cpp)
- **CMake**: [`cpp_sdc_rdl_audit/CMakeLists.txt`](cpp_sdc_rdl_audit/CMakeLists.txt)

```bash
cmake -S examples/getting_started/cpp_sdc_rdl_audit -B /tmp/build_cpp_sdc_rdl_audit -G Ninja \
  -DCMAKE_PREFIX_PATH=/tmp/svlang-sdk-prefix
cmake --build /tmp/build_cpp_sdc_rdl_audit
/tmp/build_cpp_sdc_rdl_audit/sdc_rdl_drift_audit
```

---

## 5. `rust_cone_svdb_audit/` — Safe Rust Fanin-Cone, Arrow & `.svdb` v2 Auditor

- **Source**: [`rust_cone_svdb_audit/src/main.rs`](rust_cone_svdb_audit/src/main.rs)
- **Cargo**: [`rust_cone_svdb_audit/Cargo.toml`](rust_cone_svdb_audit/Cargo.toml)

```bash
SVLANG_SDK_LIB_DIR=/tmp/svlang-sdk-prefix/lib \
  cargo run --manifest-path examples/getting_started/rust_cone_svdb_audit/Cargo.toml
```

---

## Using `pkg-config` Instead of CMake

If your build system uses Make, Meson, Bazel, or a direct compiler invocation, `svlang-sdk` installs `lib/pkgconfig/svlang-sdk.pc`:

```bash
PKG_CONFIG_PATH=/tmp/svlang-sdk-prefix/lib/pkgconfig \
  cc -std=c11 -Wall -Wextra -Wpedantic -Werror \
  examples/getting_started/c_abi_smoke/main.c \
  $(PKG_CONFIG_PATH=/tmp/svlang-sdk-prefix/lib/pkgconfig pkg-config --cflags --libs svlang-sdk) \
  -Wl,-rpath,/tmp/svlang-sdk-prefix/lib \
  -o /tmp/c_abi_smoke
/tmp/c_abi_smoke
```
