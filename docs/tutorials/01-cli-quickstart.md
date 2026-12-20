# 01 — CLI Quickstart

This tutorial walks through compiling a small RTL block, running targeted static lint rules, inspecting rule documentation, and applying safe auto-fixes with the unified `svlang` binary.

## Prerequisites

Install `svlang` from crates.io or a GitHub release archive:

```bash
cargo install svlang-cli
svlang version
```

## 1. Create a Minimal RTL Design

Create a workspace directory with a two-file RTL example (`select_byte.sv` and `top.sv`) and a simulator filelist (`files.f`):

```systemverilog
// rtl/select_byte.sv
module select_byte (
  input  logic [1:0]  sel,
  input  logic [31:0] word_i,
  output logic [7:0]  byte_o
);
  always_comb begin
    case (sel)
      2'd0: byte_o = word_i[7:0];
      2'd1: byte_o = word_i[15:8];
      2'd2: byte_o = word_i[23:16];
      // Missing 2'd3 / default branch -> inferred latch
    endcase
  end
endmodule
```

```systemverilog
// rtl/top.sv
module top (
  input  logic        clk,
  input  logic        rst_n,
  input  logic [1:0]  sel,
  input  logic [31:0] word_i,
  output logic [7:0]  byte_q
);
  logic [7:0] byte_d;

  select_byte u_select (
    .sel    (sel),
    .word_i (word_i),
    .byte_o (byte_d)
  );

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) byte_q <= 8'h00;
    else        byte_q <= byte_d;
  end
endmodule
```

```text
# files.f
rtl/select_byte.sv
rtl/top.sv
```

## 2. Check Syntax, Elaboration, and Hierarchy

Run IEEE 1800-2023 compiler checks and inspect the elaborated hierarchy:

```bash
svlang check -f files.f -top top
svlang hier  -f files.f -top top
```

`svlang check` exits `0` when there are no compiler errors and `1` when errors are found. Add `--json` for machine-readable compiler diagnostics.

## 3. Run Static Lint

Run `svlang lint` on the filelist:

```bash
svlang lint -f files.f -top top
```

`svlang lint` flags the missing `case` branch in `select_byte.sv` (e.g., `RTL-SYN-005` / `RTL-DAT-001`). You can narrow a run to specific `DOM-GRP-NNN` domains or groups:

```bash
svlang lint -f files.f --rule 'RTL-*,SVA-*'
svlang lint -f files.f --preset formal-ready
```

## 4. Explain a Rule

Inspect any rule's description, category, default severity, configurable options, and paired `bad.sv` / `good.sv` examples directly in the terminal:

```bash
svlang lint --explain RTL-SYN-005
```

## 5. Preview and Apply Auto-Fixes

Check which style or correctness rules offer mechanical rewrites without modifying files first:

```bash
svlang lint -f files.f --preset style --fix-dry-run
svlang lint -f files.f --fix --fix-rule 'SVL-STY-*'
```

`--fix` applies only simulation-preserving **safe** rewrites. Rewrites that can alter semantics require `--unsafe-fixes`.

## 6. Initialize a Project Baseline

On an existing repository, generate a starter configuration and record current findings into a fingerprint baseline so future runs report only new issues:

```bash
svlang lint --init
```

## Next Steps

- [02 — VS Code Walkthrough](02-vscode-walkthrough.md): use the same compiler and linter inside your editor.
- [Linter User Guide](../guide/svlang-lint.md): waivers, baselines, SARIF/HTML reports, and presets.
- [CLI Reference](../reference/cli.md): complete list of `svlang` subcommands and flags.
