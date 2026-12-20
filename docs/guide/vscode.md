# Using svlang in VS Code

Start with the [VS Code Walkthrough](../tutorials/02-vscode-walkthrough.md), the [extension README](https://github.com/mayurkubavat/svlang/blob/main/editors/vscode/README.md), or the [two-file RTL example](https://github.com/mayurkubavat/svlang/blob/main/examples/try-svlang/README.md). Both use the bundled language server. You can skip project setup, choose a target later and use the same commands in compatible editors such as Cursor.

Open the Command Palette with **Cmd+Shift+P** on macOS or **Ctrl+Shift+P** on Windows or Linux. Search for `svlang`. The project name and the svlang item in the status bar open the project and linter menus.

## Check the right files

| When you want to… | What to do | Where to look |
| --- | --- | --- |
| See syntax and semantic errors | Open or edit a source file | Problems, including compiler errors such as `CMP-ERR-001` |
| Check open documents once | **svlang: Lint Current File / Open Files Now** | Problems for the open files |
| Check the saved design | Save all files, then **svlang: Lint Entire Project (Populate Lint Triage)** | Explorer → Lint Triage → domain → rule → finding |
| Change automatic lint | **svlang: Set Lint Trigger (On Type / On Save / Off)** | Status bar and Problems |

With automatic static lint **Off** (the default), the status bar shows **Lint on demand**. Live compiler checks continue while you browse. **On Save** checks files on open and save. **On Type** checks after typing pauses. Use **svlang: Linter Control Menu** to see or change the current mode.

**Lint Triage is a snapshot.** Save your edits and select **Changed since scan · Rerun** to refresh the results. Compare the number of files checked with the number that produced findings. If zero files were checked, inspect the target and source list before interpreting the result. Running open-file lint alone does not update the project snapshot.

To try a different preset once, run **svlang: Quick Linter Setup (Choose Ruleset & Baseline Legacy Warnings)**, choose the preset and select **Run In-Memory Audit Only**. It leaves editor settings, the project configuration and the baseline unchanged. The save options write a project configuration, set the workspace preset and enable lint on save. Setup reuses discovered filelists. It generates target filelists if none exist. The baseline option also records existing findings. Review any replacement prompt before continuing. If you use a custom server that lacks these options, update `svlang.serverPath` or return to the bundled server.

## Choose a project and target

Open the design folder. In **Explorer → Project & Compile Order**, inspect the targets, filelists, compilation order, include paths, libraries and hardware files. Without a manifest, svlang can infer sources and dependencies. If a design relies on specific defines, package order or library paths, use the same inputs as your build.

1. Run **svlang: Switch Active Target (RTL / Testbench / FPV)**. Typical targets include `rtl`, `dv:dma_tb` and `fpv`. Auto lets the project default or file context choose the target. Project lint can check multiple targets separately when none is pinned.
2. Use **svlang: Select Active .f Filelist** for an existing filelist. In a filelist, hover over an environment variable to see its expansion. Press **F12** on a path to open the file. Check `FL-PATH-001` findings for missing paths.
3. Use **svlang: Set Preprocessor Defines** for macros such as `SYNTHESIS` or `WIDTH=64`. Inactive conditional branches appear dimmed. Check the active branch before investigating a missing declaration.

Target, filelist and define selections change editor settings. If a repository configuration takes precedence, inspect it with **svlang: Open Active Project Config**.

### Share a project

For a team, put shared inputs in `.svlang/project.json`. The following manifest describes the two-file example. Paths start at the folder containing `.svlang/`. With `auto_discover` set to `false`, list each required source or use a filelist.

```json
{
  "auto_discover": false,
  "default_target": "rtl",
  "targets": {
    "rtl": {
      "kind": "rtl",
      "top": "top",
      "sources": ["rtl/select_byte.sv", "rtl/top.sv"]
    }
  }
}
```

For a larger design, each target can specify its own `filelists`, `include_dirs`, `defines`, `sources` and `preset`. Separate testbench targets keep duplicate top names and testbench-specific headers apart. Paths **inside** a configured filelist resolve relative to that filelist.

Use **svlang: Project & Auto-Discovery Menu** to save inputs. Review the destination paths before replacing existing files.

| Action | Files or settings affected |
| --- | --- |
| Save the discovered project | `.svlang/project.json` and `.svlang/generated/scan.json`, plus target filelists when none were discovered |
| Generate simulator filelists | Generated filelists under `.svlang/generated/` |
| Import a VCS or Xcelium compile command | `.svlang/generated/imported.f` and the active filelist setting |

For example, if your build runs `vcs -sverilog +incdir+rtl/include +define+SIM rtl/core.sv tb/top.sv` from the project root, choose **svlang: Import VCS / Xcelium Compile Command -> .svlang/generated/imported.f** and paste the command. Svlang extracts source paths, include directories and defines. It does not run the simulator. Review `imported.f` before relying on the results, especially for quoted paths or vendor-specific switches.

### Configuration precedence

The server looks for a project configuration in the workspace folder and its parents. At the same level, `.svlang/project.json` takes priority over legacy [Python configuration](project_config.md). Existing `.svlang-lint/` projects can keep their waiver and baseline files there.

- With `"filesystemFirst"` (the default), repository settings take precedence for the preset, filelists and rule selection. A shared `svlang.lint.configPath` acts as a fallback.
- With `"editorFirst"`, the explicit configuration path takes priority and editor overrides can apply even with a repository configuration. Check for differences from CI.
- Workspace values in `.vscode/settings.json` override user defaults. Keep personal preferences in user settings.

## Navigate the design

| Task | Where to start |
| --- | --- |
| Follow an RTL connection | In **RTL Hierarchy**, select an instance. Press **F12** on a module type, named port or parameter to find its declaration. |
| Find a driver or reader | Right-click a signal and choose **svlang: Trace Signal Drivers & Loads**. Select a result under **Signal Trace** to jump to a write, read or declaration. |
| Follow a checker | Look for a bound checker above its target module. Follow a `bind` connection or hierarchical reference with **Go to Definition**. |
| Inspect a UVM environment | Expand **UVM Hierarchy**. Use **F12** on an include, factory call or matching `uvm_config_db` key. Inspect base classes with the type hierarchy. |
| Understand a macro | Hover for a preview. Run **svlang: Expand Preprocessor Macro** on the invocation for a read-only expansion beside the source. |
| Compare register layouts | Hover over a SystemRDL register, an IP-XACT register or a linked UVM RAL class to inspect bit ranges. Use **F12** to follow a resolved link between the model and specification. |
| Follow timing or power intent | Inspect SDC clocks and use **F12** on resolved RTL references in SDC or UPF. The Explorer also lists SystemRDL, IP-XACT and power files. |

For UVM, open the package and its included `.svh` files in the same workspace. Check that the testbench target includes the package, include directories and macro definitions. For an external UVM installation, make `UVM_HOME` available to the editor or add library source trees to `svlang.navigation.libraryPaths`. Navigation paths let you browse library code. Compilation still needs the appropriate sources and include directories.

## Understand and address a finding

Select a diagnostic in Problems. Open **Quick Fix** with **Cmd+.** or **Ctrl+.** and choose the explanation, or run **svlang: Explain Lint Rule** and enter its ID. Review the code path and design intent before applying a fix or suppression. For example, `RTL-SYN-005` identifies a missing assignment. Only the design requirements can tell you the correct default.

| Selector | Domain | Example checks |
| --- | --- | --- |
| `CMP-*` | Compiler | Preprocessing, syntax, elaboration, semantic errors |
| `RTL-*` | RTL | Inferred latches, resets, FSM reachability, clock domains |
| `SVL-*` | SystemVerilog | Types, constraints, concurrency, coverage, DPI and style |
| `SVA-*` | Assertions and formal | Clocks, resets, vacuity, formal readiness |
| `UVM-*` | UVM | Factory, objections, configuration, TLM and RAL |

Use **svlang: Switch Lint Preset** to choose a profile such as `default`, `soundness`, `methodology`, `formal-ready` or `all`. A preset chooses checks. A clean lint run does not establish functional correctness. See the [rule catalog](../rules/README.md) for IDs, group prefixes and examples.

### Fixes and waivers

- **Fix** — Review the suggested edit when a rule has a quick fix. To apply available safe fixes on explicit saves, set `"editor.codeActionsOnSave": { "source.fixAll.svlang": "explicit" }`. Review the resulting diff and run the relevant tests.
- **Waive** — A line or file waiver records a specific exception in `.svlang/waivers.json`. Opening the waiver file from the menu can create it. For source-local exceptions, use the smallest applicable scope and record the reason.
- **Ignore** — Ignoring a rule in workspace or user settings can hide other occurrences. Check configuration precedence first.
- **Baseline** — Use **svlang: Baseline Existing Project Findings (.svlang/baseline.json)** to record existing findings so the team can focus on new ones. The command asks for confirmation and replaces the baseline across all targets, including when the editor has a single target selected. Review existing findings before accepting a baseline. Rerun project lint after changing suppression files.

Examples of source-local waiver syntax follow.

```systemverilog
if (a == a) check(); // svlang-lint:waive SVL-COR-004 -- intentional self-test

// svlang-lint-disable-next-line UVM-OBJ-002
phase.raise_objection(this, "stress iteration");

// svlang-lint:off SVL-STY-*
`include "legacy_vendor_defs.svh"
// svlang-lint:on SVL-STY-*
```

See the [lint guide](svlang-lint.md) for waiver reports, baseline maintenance, CLI options and CI usage.

## Workspace settings examples

These examples assume no repository configuration overrides the settings. Copy the relevant entries into `.vscode/settings.json`.

**RTL and assertions on save** with a filelist relative to the workspace root

```json
{
  "svlang.lint.trigger": "onSave",
  "svlang.compile.filelists": ["rtl/files.f"],
  "svlang.compile.defines": ["SYNTHESIS"],
  "svlang.lint.select": ["RTL-*", "SVA-*"]
}
```

**UVM checks on save** with naming rules ignored

```json
{
  "svlang.lint.trigger": "onSave",
  "svlang.preset": "default",
  "svlang.lint.ignore": ["SVL-NAM-*", "UVM-NAM-*"]
}
```

**Live compiler checks and manual static lint** (the defaults)

```json
{
  "svlang.lint.trigger": "off",
  "svlang.diagnostics.syntaxAndSemantics": true
}
```

## Settings reference

Use **svlang: Open Extension Settings**. The keys below include the `svlang.` prefix.

| Setting | Default | Purpose |
| --- | --- | --- |
| `svlang.enable` | `true` | Enable automatic diagnostics. Navigation and highlighting have separate controls. |
| `svlang.diagnostics.syntaxAndSemantics` | `true` | Show compiler diagnostics when automatic lint is off. |
| `svlang.lint.trigger` | `"off"` | Choose `off`, `onSave` or `onType`. |
| `svlang.lint.requireConfig` | `false` | Require a project configuration for automatic static lint. |
| `svlang.lint.configPath` | `""` | Point to a shared configuration file. |
| `svlang.lint.configPreference` | `"filesystemFirst"` | Choose repository or editor precedence. |
| `svlang.preset` | `""` | Use the project or default preset unless overridden. |
| `svlang.lint.select` | `[]` | Select rules by ID, name or prefix wildcard. |
| `svlang.lint.ignore` | `[]` | Suppress matching IDs, names or prefixes. |
| `svlang.target` | `""` | Use automatic routing or pin a named target. |
| `svlang.compile.filelists` | `[]` | Supply simulator filelists. |
| `svlang.compile.defines` | `[]` | Set preprocessor symbols for compilation and branch dimming. |
| `svlang.compile.includeDirs` | `[]` | Add header search paths. |
| `svlang.files.extraExtensions` | `[]` | Treat extra suffixes as SystemVerilog. This can update workspace file associations. |
| `svlang.inactiveRegions.enable` | `true` | Dim inactive preprocessor branches. |
| `svlang.inactiveRegions.opacity` | `0.5` | Set dimmed opacity from `0.15` to `1.0`. |
| `svlang.navigation.enable` | `true` | Enable definitions, references, hierarchy, hover and completion. |
| `svlang.navigation.libraryPaths` | `[]` | Index additional library trees. |
| `svlang.navigation.useUvmHome` | `true` | Index `$UVM_HOME/src` when available. |
| `svlang.navigation.exclude` | `[]` | Skip named directories or matching path endings during indexing. |
| `svlang.codeLens.enable` | `true` | Show links above modules, classes and headers. |
| `svlang.semanticHighlighting.enable` | `true` | Use compiler-backed semantic tokens. |
| `svlang.statusBar.show` | `"whenSvOpen"` | Show status with SV files, `always` or `never`. |
| `svlang.serverPath` | `"svlang"` | Use the bundled binary, fall back to PATH or specify an executable. |
| `svlang.mcp.sdkBinaryPath` | `"svlang-cpp"` | Set the separate SDK executable for the MCP configuration command. |
| `svlang.trace.server` | `"off"` | Trace language-server messages with `messages` or `verbose`. Review logs for private source and paths before sharing. |

## Troubleshooting

- **A known module appears unresolved.** Check the active project, target, filelist paths and defines. In a small workspace, try a single `.f` listing both the child and the parent. An ancestor configuration can change which files are in scope.
- **A child module appears missing.** A single inferred RTL target with 2–500 source files and no filelist can resolve closed modules on demand. For larger designs or sibling testbenches, supply a filelist or project manifest and check the active target. An unavailable target or unreadable filelist can prevent a complete scan.
- **The server is out of date.** An older external server can still lint normally. Update it or switch to the bundled server to enable one-run presets and protected setup and baseline actions.
- **No warning appears.** Check the trigger and the result view, then run the appropriate lint command. Check the selected preset, ignored rules, waiver files and baseline if the finding is still missing.
- **The extension appears inactive.** Check the language mode, use **svlang: Show Language Server Output** and verify `svlang.serverPath`. Run **svlang: Restart Language Server** after correcting the executable or environment.
- **A problem persists.** [Report an issue](https://github.com/mayurkubavat/svlang/issues) with a small, shareable reproduction, target, editor and extension versions, and operating system.
