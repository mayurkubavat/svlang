# `frontends/` — Language & Domain Frontends

Layer 1 frontends of `svlang-sdk` that parse and elaborate hardware description and power-intent languages into typed ASTs, elaborated hierarchies, and intent graphs. All frontends compile with `-std=c++23 -fno-exceptions -fno-rtti` and zero third-party dependencies.

## Components

| Directory | CMake Targets | Dependencies | Responsibility |
| --- | --- | --- | --- |
| [`sv/`](sv/README.md) | `sv::syntax`, `sv::sema` | `sv::base` (and `sv::syntax` for `sv::sema`) | IEEE 1800-2023 SystemVerilog `SourceManager`, lossless-trivia `Lexer`, §22 `Preprocessor`, recursive-descent + Pratt `Parser`, constant/const-function evaluation, packed layout resolution, `generate` unrolling, and hierarchy `Elaborate`. |
| [`upf/`](upf/README.md) | `sv::ir_power` | `sv::base`, `sv::sema`, `sv::ir_rtl` | IEEE 1801-2024 (UPF 3.1) parser (`ParseUpf`/`ParseUpfFile`), `PowerIntent` IR, static low-power rule checker (`ValidatePowerIntent`), and deterministic JSON export. |
| [`systemc/`](systemc/README.md) | `sv::ir_sc` | `sv::base`, `sv::syntax`, `sv::ir_rtl`, `sv::spine`, `sv::plugin` | IEEE 1666-2023 SystemC 3.0 & TLM-2.0 bidirectional RTL emitter/parser, UVM-SystemC/CRAVE/FC4SC emitter, structural hierarchy/socket ingestion (`IngestSystemCToGraph`), and `svlang.frontend.systemc` plugin registration. |
| [`sdc/`](sdc/README.md) | `sv::ir_sdc` | `sv::base`, `sv::spine`, `sv::plugin` | Synopsys Design Constraints (SDC) parser (`ParseSdc`), multi-mode named overlay applier (`ApplySdcOverlay`), deterministic JSON export, and `svlang.frontend.sdc` plugin registration. |
| [`rdl/`](rdl/README.md) | `sv::ir_rdl` | `sv::base`, `sv::spine`, `sv::plugin` | SystemRDL 2.0 (`ParseSystemRdl`) & IEEE 1685 IP-XACT XML (`ParseIpXactXml`) register-map frontend, `IngestRdlToGraph` (`"rdl.register"` / `"rdl.field"` overlays), JSON export, and `svlang.frontend.rdl` plugin registration. |

## Verification

```bash
ctest --preset dev -R "sv_(syntax_sema|power_kdb|systemc|sdc_rdl)_test" --output-on-failure
```
