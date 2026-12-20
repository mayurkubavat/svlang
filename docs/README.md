# svlang Documentation

Welcome to the documentation portal for **svlang** — a pure-Rust **IEEE 1800-2023 SystemVerilog** and **IEEE 1800.2 UVM** compiler SDK, 478-rule static linter, language server, RTL/SVA formal lowering toolchain, and multi-domain C++23 / frozen C11 SDK.

## Tutorials

Hands-on walkthroughs to get productive quickly:

- [01 — CLI Quickstart](tutorials/01-cli-quickstart.md): compile, lint, inspect rules, and apply safe fixes from the command line.
- [02 — VS Code Walkthrough](tutorials/02-vscode-walkthrough.md): set up targets, trace RTL drivers and loads, and triage project findings in the editor.
- [03 — Writing Python Rules](tutorials/03-python-rules.md): author, configure, and test custom verification rules with `svlang_lint`.
- [04 — RTL & SVA Formal Lowering](tutorials/04-formal-lowering.md): lower RTL and concurrent assertions to word-level netlists, Btor2, AIGER, and Yosys JSON.

## User Guides

Task-oriented guides for day-to-day workflows:

- [Linter User Guide](guide/svlang-lint.md): presets, `DOM-GRP-NNN` prefix wildcards, safe/unsafe `--fix`, SARIF/JSON/HTML reports, baselines, and inline/block waivers.
- [Project Manifest (`.svlang/project.json`)](guide/project_manifest.md): multi-target `rtl`, `dv`, and `fpv` manifests, auto-discovery, generated filelists, and shared waivers.
- [Python Project Configuration](guide/project_config.md): `.svlang/config.py` / `.svlang-lint/config.py` inheritance, `parent_project()`, per-rule options, and `Waiver` classes.
- [VS Code & Editor Guide](guide/vscode.md): targets, navigation, lint modes, waivers, settings reference, and troubleshooting.
- [CI, GitHub Actions & Pre-Commit](guide/ci-and-precommit.md): PR changed-line gating, SARIF code scanning, waiver hygiene, and report diffing/trending.
- [Python Rule SDK](guide/python_rule_sdk.md): authoring custom corporate or project rules in pure Python.
- [Incremental Result Cache](guide/result_cache.md): how `.svlang_lint_cache/` tracks compilation units, includes, imports, and rule options.

## UVM Methodology & Rules

- [Rule Catalog (`DOM-GRP-NNN`)](rules/README.md): generated catalog of all 478 rules and sub-rules across 5 domains (`CMP`, `RTL`, `SVL`, `SVA`, `UVM`), 34 prefixes, and 18 categories ([`catalog.json`](rules/catalog.json)).
- [Deep Semantic & Formal Rules](rules/native-rules.md): constraint-interval solver, declaration-resolved virtual interface checks, inter-procedural objection CFG pairing, 4-state/2-state RTL data checks, and formal-readiness checks.
- [UVM Methodology Guide (`MG-1`..`MG-9`)](methodology/README.md): architectural guidelines for layered, reusable UVM verification environments and the rules enforcing each.

## Architecture

- [Workspace Overview](architecture/overview.md): repository map, pure-Rust crate stack, multi-domain C++23 SDK, and verification gates.
- [Rust Workspace Architecture](architecture/rust.md): crate boundaries, parallel lint scheduler, LSP server, and 3-tier conformance pyramid.
- [Netlist & Formal Lowering](architecture/netlist-and-formal.md): `sv-netlist` IR, procedural execution, bit-level driver analysis, SVA NFA/DFA synthesis, and Btor2/AIGER/Yosys backends.
- [Multi-Domain C++23 & C11 SDK](architecture/sdk-cpp.md): `svlang-sdk` multi-domain compiler spine, OpenUSD-style overlays, `.svdb` v2 snapshots, native MCP/WCP, and the frozen 49-symbol C11/Arrow ABI.
- [Rust Engineering History (Archive)](architecture/rust-history.md): historical milestone measurements and crate evolution.

## Reference & Conformance

- [CLI Reference](reference/cli.md): complete subcommand and option reference for the unified `svlang` binary.
- [IEEE 1800 & 1800.2 Conformance](reference/conformance.md): LRM clause probes, `ieee_gate.py`, and UVM version API packs.
- [sv-tests Conformance](reference/sv-tests.md): clause-by-clause results across 1,024 public SystemVerilog tests.
- [RTL Netlist Census](reference/census.md): open-source RTL elaboration and netlist lowering coverage.
- [Measured Vendor Tables](reference/vendor-tables.md): empirical simulator behavior on non-standard SystemVerilog constructs.
- [OpenTitan DV Precision Study](reference/precision-opentitan.md): zero-ERROR precision validation on `lowrisc_ip/dv`.
- [Lowering Benchmarks](benchmarks/lowering.md): throughput and memory measurements for RTL netlist lowering.

## API Portals & Contributing

- [SDK & Bindings Overview](api/index.md): choosing between Rust `svlang`, Python `pysvlang`, and multi-domain `svlang-sdk`.
- [Rust SDK (`svlang`)](api/rust-sdk.md) · [Python Bindings (`pysvlang`)](api/pysvlang.md) · [Multi-Domain SDK (`svlang-sdk`)](api/svlang-sdk.md).
- Source repository guides: [CONTRIBUTING.md](https://github.com/mayurkubavat/svlang/blob/main/CONTRIBUTING.md) · [VS Code Extension README](https://github.com/mayurkubavat/svlang/blob/main/editors/vscode/README.md) · [RTL Walkthrough Example](https://github.com/mayurkubavat/svlang/blob/main/examples/try-svlang/README.md) · [Optional Slang Oracles](https://github.com/mayurkubavat/svlang/blob/main/third_party/slang/README.md).
