# 04 — RTL & SVA Formal Lowering

This tutorial walks through checking formal readiness, lowering a parameterized RTL block with concurrent SVA assertions to a word-level netlist, and exporting Btor2, AIGER, and Yosys JSON models.

## 1. Write a Minimal RTL Block with SVA

Save the following synchronous counter with an `assert property` and `cover property` to `rtl/counter.sv`:

```systemverilog
module counter #(
  parameter int W = 4
) (
  input  logic         clk,
  input  logic         rst_n,
  input  logic         en,
  output logic [W-1:0] cnt
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n)  cnt <= '0;
    else if (en) cnt <= (cnt == 4'd9) ? '0 : (cnt + 1'b1);
  end

  // Safety property: counter stays within [0, 9]
  assert property (@(posedge clk) disable iff (!rst_n) cnt <= 4'd9);

  // Reachability cover: counter wraps back to 0 after reaching 9
  cover property (@(posedge clk) disable iff (!rst_n) (cnt == 4'd9 && en) |=> (cnt == 4'd0));
endmodule
```

## 2. Run Pre-FPV Formal-Readiness Lint

Before lowering, screen the RTL and assertions for common formal traps (vacuous or contradictory assumptions, assumptions on outputs/state, missing `disable iff`, reset-less control flops, or unboxed wide arithmetic/memories):

```bash
svlang lint rtl/counter.sv -top counter --preset formal-ready
```

## 3. Inspect the Word-Level Netlist

Lower the design with `--properties` to inspect registers, next-state logic, and synthesized assertion checks:

```bash
svlang netlist rtl/counter.sv -top counter --properties
```

Use `svlang stages` to inspect stage-by-stage timing (parse → elaborate → lower → Btor2) in JSON:

```bash
svlang stages rtl/counter.sv -top counter --properties
```

## 4. Export to Formal Backends

### Btor2 (Word-Level Model Checkers)

```bash
svlang btor2 rtl/counter.sv -top counter \
  --properties --skip-cycles 1 --trace-outputs \
  -o counter.btor2
```

Add `--covers` to emit `cover property` objectives as reachable bad states.

### AIGER (Bit-Blasted Model Checkers)

```bash
svlang aiger rtl/counter.sv -top counter \
  --properties --blast-memories 1024 \
  -o counter.aig
```

Pass `--ascii` to emit human-readable `.aag` instead of binary `.aig`.

### Yosys JSON (Synthesis & Equivalence)

```bash
svlang yosys rtl/counter.sv -top counter \
  --properties -o counter.json
```

## 5. Abstracting Large Blocks and Memories

For larger designs, use cutpoints, black-boxes, and bounded memory blasting without editing RTL:

```bash
svlang btor2 -f sim/rtl.f -top soc_top \
  --properties \
  --black-box sram_macro \
  --cut soc_top.u_dma.wide_mul_out \
  --blast-memories 256 \
  -o soc_top.btor2
```

## 6. Two-Level Test Impact Analysis (`svlang tia`)

Compute affected assertions and targets after an RTL edit using Btor2 semantic early cutoff plus elaborated cone-of-influence analysis:

```bash
svlang tia --changed rtl/counter.sv --base-dir baseline_rtl/ --json -- -f sim/rtl.f -top soc_top
```

## Next Steps

- [Netlist & Formal Lowering Architecture](../architecture/netlist-and-formal.md): procedural execution, bit-level driver analysis, SVA NFA/DFA synthesis, and four-state lowering options.
- [CLI Reference](../reference/cli.md): full list of lowering flags (`--four-state`, `--x-zero`, `--tristate-checks`, `--clock`, `--both-edges`).
