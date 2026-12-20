# SDK & Bindings Overview

`svlang` ships three complementary SDK surfaces depending on whether you are building Rust tools, Python automation, or multi-domain (SV + UPF + SDC + SystemRDL + SystemC) EDA flows.

| SDK | Language(s) | Dependencies | Best For | Portal |
| :--- | :--- | :--- | :--- | :--- |
| **`svlang`** | Rust (`crates/svlang`) | Zero external crates, zero C++ | Compilers, custom linters, formal front ends, CST/elaboration/netlist tools in Rust | [Rust SDK (`svlang`)](rust-sdk.md) |
| **`pysvlang`** | Python (`crates/svlang-py`) | Prebuilt abi3 PyO3 wheel (Python 3.9+) | Fast Python scripts inspecting CSTs, elaborated hierarchies, classes, and Btor2/AIGER/Yosys netlists | [Python Bindings (`pysvlang`)](pysvlang.md) |
| **`svlang-sdk`** | C11, C++23, Python, Rust, TypeScript (`sdk/`) | Zero third-party runtime deps; frozen 49-symbol C11 ABI v1.2 | Cross-domain RTL + UPF + SDC + SystemRDL/IP-XACT + SystemC graphs, OpenUSD-style overlays, `.svdb` v2, zero-copy Apache Arrow, and MCP 2026-07-28 | [Multi-Domain SDK (`svlang-sdk`)](svlang-sdk.md) |

## Choosing the Right Package

- **Writing custom lint rules for `svlang lint`?** Use [`svlang_lint`](../guide/python_rule_sdk.md) (`--python-rules`) — it plugs directly into `svlang lint`'s waiver, baseline, and SARIF pipelines.
- **Embedding IEEE 1800-2023 parsing, elaboration, or RTL/SVA lowering in Rust?** Use [`svlang`](rust-sdk.md).
- **Scripting SystemVerilog parsing, hierarchy dumps, or formal lowering in Python?** Use [`pysvlang`](pysvlang.md).
- **Building multi-domain sign-off tools (UPF/SDC/RDL/SystemC), PyArrow/Polars/DuckDB analytics, or MCP/IDE integrations?** Use [`svlang-sdk`](svlang-sdk.md).
