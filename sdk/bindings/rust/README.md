# `svlang-sdk` — Safe Rust Bindings (C11 ABI v1.1)

Standalone Cargo workspace providing zero-dependency safe Rust bindings over the frozen `libsvlang_sdk_c` C11 ABI (`svsdk/c_api.h`, `svsdk/arrow_abi.h`, `svsdk/plugin_abi.h`).

## Crates

| Crate | Path | Responsibility |
| --- | --- | --- |
| `svlang-sdk-sys` | `crates/svlang-sdk-sys` | Raw `#[repr(C)]` FFI declarations for C11 ABI v1.1, Apache Arrow C Data/Stream Interface, and C Plugin SPI v1. Locates and links `libsvlang_sdk_c` via `build.rs`. |
| `svlang-sdk` | `crates/svlang-sdk` | Safe, RAII-managed ergonomic API (`Host`, `Snapshot`, `Graph`, `AtomicChange`, `Registry`, `PluginDescriptor`, `GraphView`, `ArrowEntityTable`, `inspect_svdb_json`). |

Zero external crates are required (`std` + `core::ffi` only); the workspace builds and tests 100% offline.

## Library Discovery (`build.rs`)

`svlang-sdk-sys/build.rs` locates `libsvlang_sdk_c` in priority order:

1. `SVLANG_SDK_LIB_DIR` environment variable
2. `../../../../build/release/abi/c` (relative to `svlang-sdk-sys`)
3. `../../../../build/dev/abi/c` (relative to `svlang-sdk-sys`)

On macOS and Linux, `svlang-sdk-sys/build.rs` emits `cargo:rustc-link-search=native=<dir>`, `cargo:rustc-link-lib=dylib=svlang_sdk_c`, `cargo:rustc-link-arg=-Wl,-rpath,<dir>`, and exports `DEP_SVLANG_SDK_C_LIB_DIR` so `svlang-sdk/build.rs` propagates the `rpath` to integration test and library targets — allowing `cargo test` to run cleanly without `DYLD_LIBRARY_PATH` / `LD_LIBRARY_PATH` overrides.

## Quickstart

```rust
use svlang_sdk::{abi_version, Durability, Host};

assert_eq!(abi_version(), (1, 1));

let mut host = Host::new()?;
host.set_file(
    "rtl/top.sv",
    "module top(input logic [7:0] a, output logic [7:0] y); assign y = ~a; endmodule\n",
    Durability::Low,
)?;
let snap = host.take_snapshot()?;
let graph = snap.build_graph(Some("top"))?;

// Zero-copy Apache Arrow entity table readback (or `table.into_raw()` for `arrow::ffi::from_ffi`)
let table = graph.export_entities_arrow()?;
for row in table.rows() {
    println!("{} ({}) width={}", row.path, row.kind, row.width);
}
# Ok::<(), svlang_sdk::SdkError>(())
```

## Sound FFI Guarantees

- **Opaque RAII handles:** `NonNull<svsdk_*_t>` with deterministic `Drop` calling `svsdk_*_destroy`; borrowed plugin callback graphs use non-owning `GraphView<'a>`.
- **Zero uninitialized reads or aliasing:** FFI out-parameters use initialized slots or `MaybeUninit::zeroed()`; `&mut` exclusivity prevents aliasing across mutating calls.
- **No panics on invalid strings:** Interior NUL bytes return `Err(SdkError::InvalidArg(_))`; safe closure passes (`Registry::register_pass`) catch panics before crossing `extern "C"`.
- **Zero-copy Arrow ownership:** `ArrowEntityTable` validates column format tags and buffer bounds on readback, releases `ArrowArray` then `ArrowSchema` on `Drop`, and transfers ownership cleanly via `into_raw(self) -> (ArrowSchema, ArrowArray)`.

## Build & Verify

```bash
cd sdk/bindings/rust
cargo test
cargo clippy --all-targets -- -D warnings
```
