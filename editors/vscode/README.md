# svlang — SystemVerilog & UVM

[![Visual Studio Marketplace Version](https://img.shields.io/visual-studio-marketplace/v/svlang.svlang?style=flat-square&label=VS%20Code%20Marketplace)](https://marketplace.visualstudio.com/items?itemName=svlang.svlang)
[![Open VSX Version](https://img.shields.io/open-vsx/v/svlang/svlang?style=flat-square&label=Open%20VSX)](https://open-vsx.org/extension/svlang/svlang)
[![Release](https://img.shields.io/github/actions/workflow/status/mayurkubavat/svlang/release.yml?style=flat-square&label=Release)](https://github.com/mayurkubavat/svlang/actions/workflows/release.yml)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue?style=flat-square)](https://github.com/mayurkubavat/svlang/blob/main/LICENSE)

Pure-Rust **IEEE 1800-2023 SystemVerilog**, **UVM 1.2 / 1800.2-2020**, **SVA**, **SystemRDL 2.0**, **IEEE 1685 IP-XACT**, **SDC 2.1**, and **IEEE 1801 UPF/CPF** language server and 478-rule static linter for VS Code, Cursor, and Open VSX editors.

The extension bundles a native `svlang` binary per platform. No external simulator, `ctags`, Python runtime, or license server is required.

---

## Architecture and Default Behavior

- **Compiler-backed intelligence, not regex:** Every navigation query, semantic token, `` `ifdef `` dim range, and diagnostic comes from the pure-Rust IEEE 1800-2005..2023 preprocessor, parser, elaborator, and semantic model (`svlang lsp`).
- **Noise-free defaults:** Live syntax/semantic diagnostics (`CMP-ERR-001`), semantic highlighting, code browsing, hierarchy views, and signal tracing activate immediately when you open a SystemVerilog or hardware collateral file. Static lint rules (`svlang.lint.trigger`) default to `"off"` (on-demand via Command Palette or Lint Triage) so large legacy repos stay quiet until you opt into `onSave`, `onType`, or a baseline.
- **Editor and CI parity:** Repository `.svlang/project.json`, `.svlang/waivers.json`, and `.svlang/baseline.json` files drive both the IDE extension and the `svlang` CLI in CI (`svlang.lint.configPreference: "filesystemFirst"`).

---

## Engineering Use Cases

### 1. RTL Design and Synthesis Sign-Off
- **Driver and load tracing:** Right-click any net, variable, or port and run **svlang: Trace Signal Drivers & Loads** to inspect all writers and readers across module boundaries in **Explorer → Signal Trace**.
- **Latch and X-optimism checks:** Catch inferred latches (`RTL-SYN-005`), 4-state-to-2-state RTL assignments (`RTL-DAT-007`), non-constant `casez`/`casex` items (`RTL-DAT-008`), 2-state RTL module ports (`RTL-DAT-009`), and combinational loop / multi-driver errors before synthesis or simulation.
- **Lazy RTL hierarchy:** Browse large SoC hierarchies in **Explorer → RTL Hierarchy** without freezing the editor host; nodes expand one level at a time and scope to the active target.

### 2. UVM Verification and Multi-Testbench Repositories
- **UVM-aware navigation:** Press **F12** on `uvm_config_db#(T)::get` / `set` keys, `type_id::create` calls (jumping to `new()`), `run_test("...")` strings, `uvm_hdl_*("...")` paths, and `class A extends B` hierarchies across `$UVM_HOME/src` and included `.svh` package headers.
- **Configuration and TLM lint (`UVM-*`, 139 rules):** Flag `uvm_config_db` type mismatches (`UVM-CFG-001`), unconnected TLM ports (`UVM-TLM-001`), objection leaks, and IEEE 1800.2 migration deprecations (`uvm-1800.2` preset).
- **Isolated targets (`rtl`, `dv:<tb>`, `fpv`):** Keep multiple testbenches and `tb_top` definitions isolated inside one repository via `.svlang/project.json` and **svlang: Switch Active Target**.

### 3. Formal Verification and SVA Readiness
- **Pre-FPV rule pack (`formal-ready` preset):** Run `SVA-FPV-001..005` and 21 `SVA-*` checks to spot over-constrained assumptions, unclocked properties, reset hazards, and vacuity pitfalls before launching a formal engine.
- **`bind` and XMR navigation:** Click `Bound: <checker> (<inst>)` CodeLens pills and jump across `bind` target signals, `$root`, `clocking`, `modport`, and `generate` blocks.

### 4. SoC Collaterals and Register Maps (7 Languages)
- **Inline SVG register bit-field diagrams:** Hover over registers in `.rdl`, IP-XACT `.xml`, or linked `uvm_reg` classes to inspect color-coded `[msb:lsb]` bit-field strips directly in the hover popup.
- **Cross-domain jumps:** Use **F12** across **SystemRDL 2.0 / IP-XACT ↔ UVM RAL** and **SDC 2.1 / UPF / CPF → RTL**, with live `RDL-*`, `IPX-*`, `SDC-*`, and `UPF-*` checks plus SDC MHz clock-period hovers.

### 5. Preprocessor Debugging, Team Baselines, and MCP Integration
- **Full macro expansion:** Run **svlang: Expand Preprocessor Macro** on any macro call (including UVM field/component macros) to inspect the exact expanded SystemVerilog in a read-only `svlang-macro:` side editor, with live `` `ifdef `` inactive-region dimming driven by `svlang.compile.defines`.
- **Legacy baselining and waivers:** Record existing findings in `.svlang/baseline.json` so only new regressions surface, or apply line/file waivers to `.svlang/waivers.json` from `Cmd+.` / `Ctrl+.` Quick Fixes.
- **AI-agent MCP setup:** Run **svlang: Copy MCP Server Config (svlang-cpp mcp)** to copy a ready-to-paste MCP server block for deterministic design-graph queries.

---

## Capability Matrix

### Language Server (`svlang lsp`)

| Capability | Status | Details |
| :--- | :---: | :--- |
| **Go to Definition / Declaration / Type Definition** | ✅ | Modules, classes, typedefs, `.port(sig)`, `#(.P(v))`, `bind`, XMR, `uvm_config_db`, `type_id::create`, RDL/IP-XACT/SDC/UPF |
| **References, Call Hierarchy & Type Hierarchy** | ✅ | Workspace-wide references, UVM/SV class inheritance (`extends`/`implements`), subroutine call trees |
| **Semantic Highlighting & Inactive `` `ifdef `` Dimming** | ✅ | Compiler-backed semantic tokens; live dimming synced with `svlang.compile.defines` and `.f` filelists |
| **CodeLens & Document Links** | ✅ | `N instances`, `M subclasses`, `Included in package ...`, `Bound: <checker>`, clickable `` `include `` & `.f` paths |
| **Hover & Inline SVG Register Diagrams** | ✅ | Resolved types, packed widths, parameter values, SDC MHz periods, WaveDrom-style SVG register bit-fields |
| **Explorer Views (5)** | ✅ | `Project & Compile Order`, `RTL Hierarchy`, `UVM Hierarchy`, `Signal Trace`, `Lint Triage` |
| **Code Actions & Quick Fixes** | ✅ | `Explain <RULE>`, auto-fixes (`source.fixAll.svlang`), `.svlang/waivers.json` line/file waivers, Workspace/User rule ignore |
| **Languages Supported (7)** | ✅ | SystemVerilog (`.sv`, `.svh`, `.svi`, `.svp`), Verilog (`.v`, `.vh`, `.vlib`), Filelists (`.f`, `.F`, `.vc`), SystemRDL (`.rdl`), IP-XACT (`.ipxact`, `*ipxact*.xml`), SDC (`.sdc`), UPF/CPF (`.upf`, `.cpf`) |

### Static Rule Domains (478 Rules, `DOM-GRP-NNN`)

| Prefix | Count | Scope | Representative Presets |
| :--- | :---: | :--- | :--- |
| `CMP-*` | 2 | Live IEEE 1800-2023 syntax and semantic compiler errors | Always active (`svlang.diagnostics.syntaxAndSemantics`) |
| `RTL-*` | 20 | Synthesis, latches, FSMs, X-optimism (`RTL-DAT-007..009`), resets | `default`, `soundness` |
| `SVL-*` | 296 | SystemVerilog language correctness, OOP, constraints, performance, security, style | `default`, `soundness`, `performance`, `security`, `style`, `all` |
| `SVA-*` | 21 | Concurrent/immediate assertions, clocking, formal-readiness (`SVA-FPV-001..005`) | `default`, `formal-ready` |
| `UVM-*` | 139 | `uvm_config_db`, TLM connectivity, phases, objections, RAL, 1800.2 migration | `default`, `methodology`, `uvm-1800.2` |

---

## What's New in 0.11.0

- **Parameterized class specialization & `scope_segments`:** Enforces IEEE 1800-2023 §8.18 specialization-aware `local`/`protected` visibility (verified zero false positives on unmodified UVM 1800.2-2020) and preserves per-segment parameterized class-scope arguments across elaboration and type resolution.
- **Preprocessor & macro stringification hardening:** Full IEEE 1800-2023 §22.5.1 token-paste (` `` `) and macro-stringification (`` `" ... `" ``) parity across nested function-like macros, embedded triple-quoted strings, multi-byte UTF-8 boundaries, and cumulative step/byte/expansion-count DoS budgets.
- **IEEE 1800-2023 expression, select & DPI-C precision:** Preserves declared packed parameter range bounds (`module`, `package`, `$unit`, `let`), enforces §11.5.1 signed vs. unsigned constant select indices, fixes partial-OOB indexed part-selects and shift context widths, and emits explicit DPI-C unsupported diagnostics in RTL/formal lowering while keeping `svlang check` clean.
- **Formal netlist & Btor2 upgrades (`sv-netlist`, `sv-btor2`):** Adds exhaustive 2-state `case`/`casez` dead-default pruning, transparent same-step async reset, bit-budgeted memory blasting with exclusions, stride-`S` multi-clock compression, `FreeAsync` CDC clock lowering, tri-state `IsUnknownMode::SvaTwoStateKnown`, `$past()` reset-cycle propagation, and stateful SVA local counters / multiclock `s_eventually`.
- **Diagnostic waivability & CLI JSON parity:** Adds 3-layer diagnostic waivability (`kStrictIeeeWarning` / `W3023`, TOML waivers, inline pragmas) in the C++23 SDK and fixes `svlang check --json --dialect`.

See [CHANGELOG.md](https://github.com/mayurkubavat/svlang/blob/main/editors/vscode/CHANGELOG.md) for the full release history.

---

## Quick Start and Configuration

1. Install **`svlang.svlang`** from [Visual Studio Marketplace](https://marketplace.visualstudio.com/items?itemName=svlang.svlang) or [Open VSX](https://open-vsx.org/extension/svlang/svlang).
2. Open a SystemVerilog workspace. Compiler checks, navigation, and hierarchy views activate automatically.
3. For filelist-based repos, run **svlang: Select Active .f Filelist** or **svlang: Switch Active Target**.
4. To run static lint on demand, use **svlang: Lint Current File / Open Files Now** or **svlang: Lint Entire Project (Populate Lint Triage)**.

Example `.vscode/settings.json`:

```json
{
  "svlang.lint.trigger": "onSave",
  "svlang.preset": "default",
  "svlang.compile.filelists": ["sim/top.f"],
  "svlang.compile.defines": ["SYNTHESIS", "WIDTH=64"],
  "svlang.lint.ignore": ["SVL-NAM-*", "UVM-NAM-*"]
}
```

| Setting | Default | Purpose |
| :--- | :--- | :--- |
| `svlang.lint.trigger` | `"off"` | Automatic static lint cadence: `"off"`, `"onSave"`, or `"onType"` (250 ms debounce). |
| `svlang.diagnostics.syntaxAndSemantics` | `true` | Live IEEE 1800-2023 compiler errors even when automatic static lint is `"off"`. |
| `svlang.preset` | `""` | Active rule pack (`default`, `soundness`, `methodology`, `formal-ready`, `uvm-1800.2`, `all`, etc.). |
| `svlang.target` | `""` | Active `.svlang/project.json` target (`rtl`, `dv:<tb>`, `fpv`). |
| `svlang.compile.filelists` | `[]` | Fallback `.f` command files when no `.svlang/project.json` exists. |
| `svlang.compile.defines` | `[]` | Preprocessor defines synced with live analysis and `` `ifdef `` dimming. |
| `svlang.navigation.libraryPaths` | `[]` | Additional VIP / UVM source trees indexed for navigation (`$UVM_HOME/src` is indexed automatically). |
| `svlang.serverPath` | `"svlang"` | Override the bundled platform binary with a custom `svlang` executable. |

---

## Platforms, Manual VSIX Install, and Troubleshooting

- **Editor requirement:** VS Code `1.82` or newer (and compatible Open VSX editors).
- **Bundled native targets:** `linux-x64`, `linux-arm64`, `darwin-arm64`, `darwin-x64`, `win32-x64`.
- **Offline / air-gapped install:** Download `svlang-<target>.vsix` from [GitHub Releases](https://github.com/mayurkubavat/svlang/releases) and run **Extensions: Install from VSIX...**.
- **Diagnostics and logs:** Run **svlang: Show Language Server Output** or set `"svlang.trace.server": "messages"` when filing an issue.

[Editor Guide](https://github.com/mayurkubavat/svlang/blob/main/docs/guide/vscode.md) · [Rule Catalog (478 Rules)](https://github.com/mayurkubavat/svlang/blob/main/docs/rules/README.md) · [Lint Guide](https://github.com/mayurkubavat/svlang/blob/main/docs/guide/svlang-lint.md) · [GitHub](https://github.com/mayurkubavat/svlang) · [Issues](https://github.com/mayurkubavat/svlang/issues) · Apache-2.0
