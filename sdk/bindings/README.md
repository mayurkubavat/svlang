# `bindings/` — Language Bindings over the Frozen C11 ABI

High-level ergonomic wrappers layered strictly on top of [`abi/c/`](../abi/c/README.md) (`sv::sdk_c` / `libsvlang_sdk_c`) with zero direct dependency on internal `sv/*` C++ headers.

## Components

| Directory | CMake Target | Responsibility |
| --- | --- | --- |
| [`cpp/`](cpp/README.md) | `sv::sdk_cpp` (header-only `INTERFACE`) | Thin C++23 RAII facade (`<svsdk/session.hpp>`) using `std::expected` (`-fno-exceptions -fno-rtti`) over `sv::sdk_c`. |
