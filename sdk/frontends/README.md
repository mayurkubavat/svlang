# `frontends/` — Language & Domain Frontends

Layer 1 frontends of `svlang-sdk` that parse and elaborate hardware description and power-intent languages into typed ASTs, elaborated hierarchies, and intent graphs. All frontends compile with `-std=c++23 -fno-exceptions -fno-rtti` and zero third-party dependencies.

## Components

| Directory | CMake Targets | Dependencies | Responsibility |
| --- | --- | --- | --- |
| [`sv/`](sv/README.md) | `sv::syntax`, `sv::sema` | `sv::base` (and `sv::syntax` for `sv::sema`) | IEEE 1800-2023 SystemVerilog `SourceManager`, lossless-trivia `Lexer`, §22 `Preprocessor`, recursive-descent + Pratt `Parser`, constant/const-function evaluation, packed layout resolution, `generate` unrolling, and hierarchy `Elaborate`. |
| [`upf/`](upf/README.md) | `sv::ir_power` | `sv::base`, `sv::sema`, `sv::ir_rtl` | IEEE 1801-2024 (UPF 3.1) parser (`ParseUpf`/`ParseUpfFile`), `PowerIntent` IR, static low-power rule checker (`ValidatePowerIntent`), and deterministic JSON export. |

## Verification

```bash
ctest --preset dev -R "sv_(syntax_sema|power_kdb)_test" --output-on-failure
```
