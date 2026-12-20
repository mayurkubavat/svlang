# Semantic-analysis rules

This note highlights rules in `svlang lint` that perform deep semantic,
constraint, and cross-routine dataflow analyses over `svlang`'s front end and
`svlang-model`.

## Constraint, coverage, race, and API rules

| Rule | Name | Severity | What it flags |
|---|---|---|---|
| `UVM-DEP-009` | DeprecatedUvmApi | WARNING | Calls to UVM methods, and classes extending UVM classes, that the compiled UVM release keeps only as deprecated API (UVM 1.1d/1.2: what `UVM_NO_DEPRECATED` removes, such as `uvm_component::set_config_int` or `uvm_random_sequence`). Read from the release's API pack in `crates/svlang-lint/data/uvm-api/`. |
| `SVL-RND-027` | ContradictoryConstraints | ERROR | A rand variable whose hard constraints leave no legal value (`len > 10` on a `bit [3:0]`; `x < 5` with `x inside {[8:9]}`). Bounds in different constraint blocks count together only when no user code calls `constraint_mode()`. |
| `SVL-RND-028` | SoftConstraintNeverHolds | WARNING | A `soft` constraint the class's hard constraints always override. |
| `SVL-RND-029` | DeadDistItem | WARNING | A `dist` item whose values the hard constraints or the type never allow, so its weight is dropped. |
| `SVL-RND-030` | HardcodedBounds | WARNING | A non-`soft` literal constant bound on a `rand` property in a base class (`virtual` class or class extended in the design), which prevents derived classes from widening stimulus ranges without `constraint_mode(0)`. Advisory: off by default. |
| `SVL-COV-018` | CrossBinCountTooLarge | WARNING | A cross whose bin count, computed as a simulator builds the bins (explicit, `[N]`, `[]`, automatic up to `auto_bin_max`), is above 10,000. |
| `RTL-SYN-006` | ClockedBlockingRace | WARNING | A variable written with `=` in one edge-triggered always block and read by another on the same edge: a race (IEEE 1800 4.7). |
| `SVL-DPI-001` | ConflictingDpiPrototypes | ERROR | One C function imported with two different prototypes. |
| `SVL-COV-019` | CovergroupNeverSampled | WARNING | A covergroup declared in a module, interface, program or package with no sampling event that nothing instantiates, or whose instances no `.sample()` call anywhere in the design targets (`cg_i.sample()`, `bus.cg_i.sample()`, `cg_q[i].sample(x)`). The class covergroups are SVL-COV-001's. |
| `UVM-TLM-006` | UncoveredAnalysisPort | WARNING | A transaction type a monitor publishes on an analysis port that no coverage collector receives: no class with a covergroup (its own, a base class's or a held object's) extends `uvm_subscriber #(T)` or holds an analysis imp, export, FIFO or get/peek port of `T`. Only reported when the testbench declares covergroups at all; one finding per type, naming every port. |

The constraint analyzers only read bounds of one variable against constants
(comparisons, `inside`, `!`, `&&`, `soft`, `dist`) and leave everything else
out, so what they report is sound: if a subset of the constraints has no
solution, neither do all of them.

## Declaration-resolved interface rules

| Rule | Resolution behaviour |
|---|---|
| `SVL-CON-024`, `SVL-COR-022` | An assignment target is an interface drive when its declarations say so: `cfg.bus.drv.data` with `bus` declared `virtual bus_if` (also through a typedef, an inherited property, or an array of handles) and `drv` a clocking block of `bus_if`. A struct called `my_vif` is not one. |
| `SVL-CON-021` | A task drives an interface when one of its `<=` targets is such a signal by declaration. |
| `UVM-CMP-029` | A monitor drives an interface when the assignment target is reached through a virtual interface handle, whatever it is called. |
| `SVL-OOP-007` | A class member is a non-virtual interface when its type is a declared `interface`; an `interface class` called `printable_if` is not one. |

When a target or type cannot be resolved statically (e.g., a type parameter, a
call chain, or an uncompiled declaration), these rules fall back gracefully to
handle-naming heuristics.

## 4-state/2-state RTL data & `casez` rules

| Rule | Name | Severity | Profile | What it flags |
|---|---|---|---|---|
| `RTL-DAT-007` | FourStateToTwoStateAssign | WARNING | soundness | Synthesizable RTL assignments and module port connections that assign a 4-state signal or expression to a 2-state target (`bit`, `int`, `byte`, `shortint`, `longint`), silently converting unknown `X`/`Z` bits to `0`. |
| `RTL-DAT-008` | CasezVariableItem | WARNING | soundness | `casez` statements with non-constant case-item expressions, where any `z` bit in a dynamic case item acts as a don't-care wildcard and silently matches unintended branches (IEEE 1800 §12.5.1). |
| `RTL-DAT-009` | TwoStateRtlPort | WARNING | soundness | Synthesizable RTL module ports declared with 2-state integral types (`bit`, `int`, `byte`, `shortint`, `longint`), which silently coerce unknown `X`/`Z` values to `0` at module boundaries. |

## Pre-FPV formal-readiness rules (`--preset formal-ready`)

| Rule | Name | Severity | Profile | What it flags |
|---|---|---|---|---|
| `SVA-FPV-001` | AssumeOnOutputOrState | WARNING | advisory | Formal `assume` statements constraining module output ports or internal sequential state rather than primary inputs, which can silently mask reachable DUT bugs. |
| `SVA-FPV-002` | ResetlessFlopFeedsControl | WARNING | advisory | Reset-less sequential flip-flops whose outputs feed 1-bit control/handshake ports, memory write-enables, or mux selectors in modules with reset logic. |
| `SVA-FPV-003` | FormalAssertMissingDisableIff | INFO | advisory | Concurrent `assert` and `cover` properties without `disable iff` (and no `default disable iff`) inside elaborated modules that use reset. |
| `SVA-FPV-004` | UnboxedWideArithOrMemory | INFO | advisory | Wide variable-by-variable multipliers/dividers (`>= min_arith_width`, default 16 bits) and large memories (`>= min_mem_words`, default 256 words) in formal-checked modules that should be black-boxed (`--black-box` / `--cut`). |
| `SVA-FPV-005` | ConstantOrContradictoryAssume | ERROR | soundness | Constant-false, tautological constant-true, or pairwise-contradictory formal `assume` statements that render the formal environment vacuous or redundant. |

## Cross-routine objection pairing

`UVM-OBJ-001`, `UVM-OBJ-003`, and `UVM-PHS-006` are answered from one shared
inter-procedural analysis (`svlang_lint::sem::objections`):

- A raise in one routine and matching drop in another routine of the class, a
  base class, or a derived class (`pre_body`/`post_body`,
  `pre_start`/`post_start`, helper tasks) are paired cleanly without false
  positives.
- Guarded pairs (`if (c) raise` ... `if (c) drop`, or `if (h != null) h.raise_objection(this)`)
  are tracked per handle and condition.
- Each objection handle (`phase` vs another handle) is tracked independently.
- Early `return` inside a loop while holding an objection, drops of unraised
  objections inside loops, and asymmetric branches are all detected accurately.
