# Documentation Index

## Editor & IDE Integration

- [Get started with svlang for VS Code and compatible editors](../editors/vscode/README.md) and [trace a signal through two RTL files](../examples/try-svlang/README.md).
- [Editor guide](guide/vscode.md) covers project targets, navigation, lint modes, waivers, troubleshooting and settings.

## Linter & CLI (`svlang`)

- [`svlang` CLI Overview](../crates/svlang-cli/README.md): unified `check`, `lint`, `lsp`, `filelist`, `map`, `hier`, `cst`, `netlist`, `btor2`, `aiger`, and `yosys` subcommands.
- [svlang-lint User Guide](guide/svlang-lint.md): presets, `DOM-GRP-NNN` prefix wildcards, safe/unsafe `--fix`, SARIF/JSON/HTML reports, baselines, inline/block waivers, LSP, pre-commit, and GitHub Actions.
- [Shared project targets](guide/vscode.md#share-a-project) use `.svlang/project.json`. See [Python configuration](guide/project_config.md) for existing `.svlang-lint/config.py` projects.
- [Python Rule SDK](guide/python_rule_sdk.md): authoring custom corporate or project rules in Python.
- [Incremental Result Cache](guide/result_cache.md): how `.svlang_lint_cache/` tracks compilation units, includes, and rule options.

## Rules & Methodology

- [Rule Catalog (`DOM-GRP-NNN`)](rules/README.md): generated catalog of all 475 rules and sub-rules across 5 domains (`CMP`, `RTL`, `SVL`, `SVA`, `UVM`), 34 prefixes, and 18 categories ([`catalog.json`](rules/catalog.json) for tools).
- [UVM Methodology Guide (`MG-1`..`MG-9`)](methodology/README.md): architectural guidelines for layered, reusable UVM verification environments and the rules enforcing each.
- [Deep Semantic & Dataflow Rules](rules/native-rules.md): constraint-interval solver, declaration-resolved virtual interface checks, and inter-procedural objection CFG pairing.

## Compiler & Netlist SDK (`svlang` / `pysvlang`)

- [`svlang` Rust SDK](../crates/svlang/README.md): `Driver` and `Compilation` APIs with runnable [`examples/`](../crates/svlang/examples/) and [docs.rs/svlang](https://docs.rs/svlang).
- [`pysvlang` Python Bindings](../crates/svlang-py/README.md): parsing, elaboration, hierarchy inspection, and netlist lowering from Python.
- [`sv-netlist` Word-Level RTL IR](../crates/sv-netlist/README.md): procedural lowering, SVA NFA/DFA synthesis, loop unrolling, black-boxing, and formal backends.

## Architecture & Conformance Reference

- [Workspace Overview](architecture/overview.md): repository map, pure-Rust crate stack, and optional differential compiler oracles.
- [Rust Architecture](architecture/rust.md): crate boundaries, parallel lint scheduler, LSP server, and conformance gates.
- [Rust Engineering History](architecture/rust-history.md): milestone measurements and architectural evolution.
- [IEEE 1800 & 1800.2 Conformance](reference/conformance.md): LRM clause probes, `ieee_gate.py`, and UVM version API packs.
- [sv-tests Conformance](reference/sv-tests.md): clause-by-clause results across 1,024 public SystemVerilog tests.
- [RTL Netlist Census](reference/census.md): open-source RTL elaboration and netlist lowering coverage.
- [Measured Vendor Tables](reference/vendor-tables.md): empirical simulator behavior on non-standard SystemVerilog constructs.
- [OpenTitan DV Precision Study](reference/precision-opentitan.md): zero-ERROR precision validation on `lowrisc_ip/dv`.
- [Optional Slang Oracles](../third_party/slang/README.md): dev-only `cmake --preset oracles` reference dumpers.

## Contributing

- [CONTRIBUTING.md](../CONTRIBUTING.md): `DOM-GRP-NNN` prefix allocation table, adding rules and `bad.sv`/`good.sv` fixtures, and verification gates.
