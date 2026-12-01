# `bindings/` — Language Bindings over the Frozen C11 ABI

High-level ergonomic wrappers layered strictly on top of [`abi/c/`](../abi/c/README.md) (`sv::sdk_c` / `libsvlang_sdk_c`) with zero direct dependency on internal `sv/*` C++ headers.

## Components

| Directory | Package / Target | Responsibility |
| --- | --- | --- |
| [`cpp/`](cpp/README.md) | `sv::sdk_cpp` (header-only `INTERFACE`) | Thin C++23 RAII facade (`<svsdk/session.hpp>`) using `std::expected` (`-fno-exceptions -fno-rtti`) over `sv::sdk_c`. |
| [`python/`](python/README.md) | `svlang-sdk` (`pyproject.toml`, pure Python `ctypes`) | Context-managed Python SDK (`Host`, `Snapshot`, `Graph`, `AtomicChange`, `Registry`) with Apache Arrow PyCapsule (`__arrow_c_array__`) zero-copy PyArrow/Polars/DuckDB interop. |
| [`rust/`](rust/README.md) | `svlang-sdk-sys` + `svlang-sdk` (standalone Cargo workspace, zero external crates) | Sound `NonNull`/`Drop` RAII Rust wrappers, `ArrowEntityTable` zero-copy `into_raw` interop, panic-contained plugin passes, and `.svdb` persistence. |
| [`ts/`](ts/README.md) | `@svlang/sdk` (zero external runtime deps, ESM + `.d.ts`) | TypeScript/Node.js MCP 2026-07-28 stdio client (`McpClient` with `AbortSignal`, `tasks/get`, `tasks/cancel`), Surfer-compatible `WcpClient`, and typed `UiBridge` helpers. |
