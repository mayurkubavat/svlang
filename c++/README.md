# `svlang/c++` — Pure C++23 Shared SystemVerilog Compiler & EDA Spine

Side-by-side C++23 implementation (`-std=c++23 -fno-exceptions -fno-rtti`, zero third-party runtime dependencies in `sv::base`) living alongside the shipping Rust `crates/` workspace on `svlang`'s `main` branch.

## Targets

- **`sv::base`** (Stage 0 — live): Contiguous bump-pointer `Arena`, dense 32-bit `StrongId<Tag>`, zero-exception `Result<T>` / `Error` / `SV_TRY` / `SV_CHECK`, O(1) epoch-reset `SideTable<Id, Value>`, `Context`, multi-diagnostic engine with human / JSON / SARIF v2.1.0 renderers, and planar IEEE 1800-2023 4-state `Logic4`.

## Build, Test & Install

```bash
cd c++
./scripts/gate.sh                              # format, dev, clang-tidy, ASan/UBSan, TSan, release, find_package smoke test

# Install as a standalone release package:
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /usr/local
```

## Consuming via `find_package(svlang CONFIG)`

```cmake
find_package(svlang 0.6 CONFIG REQUIRED)
target_link_libraries(my_tool PRIVATE sv::base)
```
