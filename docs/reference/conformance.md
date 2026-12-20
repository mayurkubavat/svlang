# IEEE 1800 and 1800.2 Conformance

`svlang` compiles IEEE 1800-2023 SystemVerilog and IEEE 1800.2 UVM in pure Rust, and cross-checks its preprocessor, parser, elaboration, type system, and netlist lowering against suite gates and optional differential compiler oracles.

## LRM Clause Probes & Conformance Gates

- `testdata/conformance/lrm/` and `testdata/conformance/ieee1800_2023/` hold positive and negative IEEE 1800-2023 probes across clauses 5 through 35 (`testdata/conformance/clauses.json`).
- Legal probes must compile with zero `CMP-ERR-001` diagnostics under `svlang check` and `svlang lint --preset all --experimental`, while negative probes must be rejected cleanly.
- Clauses without compile-time static semantics are documented as `out_of_scope` in `clauses.json` (Clause 32 SDF back-annotation and Clause 34 encrypted envelopes).

```sh
cargo test -p svlang --test ieee_and_census_fixes
python3 tools/gates/netlist_gate.py
```

With the optional dev-only Slang dumpers built (`cmake --preset oracles && cmake --build build -j 4`), differential gates compare `svlang` against Slang across preprocessing, syntax trees, symbol binding, generic specializations, expression types/widths, and Slang's own AST unit tests:

```sh
cargo build --release -p svlang-cli
python3 tools/gates/ieee_gate.py ~/sv-tests --gaps
python3 tests/test_gate_evidence.py
python3 tools/gates/sym_gate.py --specs --types --values
python3 tools/gates/expr_gate.py
python3 tools/gates/slang_unit_gate.py
```

The IEEE gate requires both front ends to accept legal inputs and simulation-only negatives. It runs only the preprocessors for inputs tagged exclusively as preprocessing. Other inputs go through compilation, including Slang driver analysis and `-Werror=explicit-static` to match native lifetime diagnostics. A simulation still needs separate runtime evidence. The original fixture labels remain in the report even when both tools reject a nominal positive. Every compile-time negative that the native compiler accepts counts against the default zero-gap budget, even when Slang agrees. Set `--max-gaps N` only when comparing against a known baseline. An empty selection, timeout, crash, or inconsistent diagnostic count is a setup failure. Rebuild the Slang oracle after updating it so both binaries report `errors N` with matching exit codes.

### Strict UVM and netlist validation

```sh
SVLANG_REQUIRE_UVM=1 SVLANG_REQUIRE_TV=1 \
  SVPP_UVM2020_ROOT="$PWD/../svpp/share/uvm2020" PONO_BIN="$(command -v pono)" \
  cargo test --locked -p svlang --test uvm2020_and_netlist_tv -- --nocapture
```

Use an absolute `SVPP_UVM2020_ROOT` when the UVM library is outside the sibling checkout. Cargo runs integration tests from the crate directory. The test looks for a sibling UVM library and a solver on PATH by default. The two `SVLANG_REQUIRE_*` flags make missing dependencies fail the run. Explicit paths are binding.

The optional solver adapter needs Python 3. For each SEC miter it checks the conjunction of output comparisons and preserves all assumptions. Use `PONO_BIN` for induction or `INFORMAL_BIN` for a structured InFormal verdict. The `BTORMC_BIN` fallback can find a counterexample but cannot close the unbounded safety tests alone. Unknown, missing, contradictory and malformed results fail the test.

## UVM Release API Packs (`1.1d`, `1.2`, `2020.3.1`)

`svlang_lint::uvm_api` detects the UVM release being compiled from `uvm_pkg`'s version parameters and selects the matching API pack embedded from `crates/svlang-lint/data/uvm-api/`:

```sh
python3 tools/codegen/gen_uvm_api_pack.py ../uvm-core --out crates/svlang-lint/data/uvm-api
```

`SVLANG_LINT_UVM_API_PACK=<file>` overrides the embedded pack for a single run. Rules `UVM-PRT-001` (`AccelleraOnlyApi`), `UVM-PRT-002` (`ContribOnlyApi`), `UVM-DEP-008` (`DeprecatedUvmMacro`), and `UVM-DEP-009` (`DeprecatedUvmApi`) read directly from the active version pack, so supporting a new UVM release only requires generating its pack JSON.
