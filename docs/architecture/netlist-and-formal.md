# Netlist & Formal Lowering

`sv-netlist` lowers elaborated IEEE 1800-2023 RTL and concurrent SVA properties into a format-neutral, word-level RTL transition system (`Netlist`), then exports it to formal verification and synthesis backends (`sv-btor2`, `sv-aiger`, and `sv-yosys`).

## Pipeline Overview

```mermaid
flowchart LR
  A["sv-semantic\n(ElaboratedDesign + ExprBinder + SvaBinder)"] --> B["sv-netlist\n(Procedural Execution & Bit-Level Drivers)"]
  B --> C["Loop Unrolling &\nSubroutine Inlining"]
  C --> D["SVA NFA/DFA\nAutomata Synthesis"]
  D --> E["Optional Memory Blasting\n(blast_memories)"]
  E --> F["sv-btor2\n(.btor2)"]
  E --> G["sv-aiger\n(.aig / .aag)"]
  E --> H["sv-yosys\n(Yosys JSON)"]
```

## Word-Level IR (`sv-netlist`)

A `Netlist` models a flattened synchronous (or multi-clock) hardware transition system with explicit word widths and signedness:

- **Primary inputs & outputs**: Top-level ports plus synthesized free-variable inputs for `--cut` points, black-boxed module outputs, and uninitialized / unknown (`X`/`Z`) bits (unless `--x-zero` is enabled).
- **State elements (`states`)**: Registers inferred from `always_ff` / clocked `always` blocks, carrying synchronous next-state expressions, optional asynchronous reset conditions/values, and initial values.
- **Memories (`memories`)**: Multi-word storage arrays with read and write ports. Backends without native array theories (such as AIGER) expand memories up to a configured word bound via `blast_memories` (`--blast-memories N`).
- **Combinational DAG (`values`)**: Pure word-level SSA-like expression nodes (bit-vector arithmetic, shifts, slices, concatenations, muxes, comparisons, and reductions).
- **Formal objectives**: Immediate and concurrent `assert`, `assume`, and `cover` checks compiled into bad-state, constraint, and reachability predicates.

## Symbolic Procedural Execution & Driver Analysis

`sv-netlist` executes synthesizable procedural blocks symbolically rather than pattern-matching AST templates:

1. **Sequential blocks (`always_ff` / clocked `always`)**: Extracts clock edge sensitivity, asynchronous reset polarity/expressions, and conditional next-state mux trees.
2. **Combinational & latch blocks (`always_comb`, `always_latch`, `always @*`)**: Symbolically tracks assigned bits across `if`/`else` and `case`/`casez`/`casex` control flow.
3. **Bit-level driver resolution**: Tracks overlapping partial-bit assignments (`bus[7:0]`, `bus[15:8]`), continuous `assign` statements, and child port stitching across hierarchy boundaries, with strongly connected component (SCC) detection to reject zero-delay combinational loops fail-closed.
4. **Static loop unrolling & subroutine inlining**: Unrolls statically bounded `for`/`repeat` loops and inlines pure RTL functions/tasks prior to netlist emission.
5. **Four-state & tristate semantics**:
   - Two-state default lowers `X`/`Z` constant bits as nondeterministic free inputs (or `0` with `--x-zero`).
   - `--four-state` preserves explicit value/unknown bit-planes for `===`, `!==`, and `$isunknown`.
   - `--tristate-checks` synthesizes formal contention and floating-bus assertions for multi-driver `tri` nets.

## SVA NFA/DFA Synthesis (`--properties`)

When `--properties` is enabled, `sv-sva`'s bound `BoundProperty` / `PropExpr` / `SeqExpr` trees are synthesized directly into finite-state monitor automata inside the `Netlist`:

- Clocking events (`@(posedge clk)`, multi-clock `--clock`, `--both-edges`) and `disable iff` reset guards wire directly into the monitor state machine.
- Implication operators (`|->`, `|=>`), cycle delays (`##N`, `##[M:N]`), consecutive/non-consecutive repetitions (`[*N]`, `[=N]`, `[->N]`), and sequence fusion/intersection compile into NFA/DFA state bits and bad-state / assumption outputs.
- `--skip-cycles N` suppresses property attempt launches during the initial reset window.

## Backends

| Crate | CLI Command | Format | Target Consumers |
| :--- | :--- | :--- | :--- |
| `sv-btor2` | `svlang btor2` | Btor2 (`.btor2`) | Word-level model checkers (IC3/PDR, BMC, k-induction) |
| `sv-aiger` | `svlang aiger` | Binary `.aig` / ASCII `.aag` | Bit-level model checkers, AIG optimizers, equivalence checkers |
| `sv-yosys` | `svlang yosys` | Yosys JSON (`read_json`) | Synthesis, technology mapping, and formal equivalence flows |

## Abstraction & Diagnostic Controls

- **Module and instance black-boxing**: `--black-box MODULE` and `--black-box-instance PATH` stop lowering at module or instance boundaries, exposing outputs as free inputs.
- **Signal cutpoints**: `--cut PATH` replaces an internal net with a fresh primary input to abstract datapaths or isolate cones of influence.
- **Fail-closed diagnostics**: Unsupported constructs (dynamic queues, unbounded loops, non-synthesizable system tasks) emit structured `NetlistDiag` diagnostics inside `LowerOutcome::Unsupported`/`LowerOutcome::Errors` (raised as `LowerError` in `pysvlang`) rather than silently producing an unsound model.
- **Stage profiling**: `svlang stages` executes parse → elaborate → lower → Btor2 sequentially and reports per-stage timings and first-failure boundaries in JSON.
