# 02 — VS Code Walkthrough

This tutorial walks through installing the `svlang.svlang` extension, configuring a project target, tracing RTL signal drivers and loads, and triaging project-wide lint findings.

## 1. Install the Extension

Install **`svlang.svlang`** from the VS Code Marketplace or Open VSX. Every release ships a self-contained platform `.vsix` bundling the native `svlang` binary (`svlang lsp`), so no separate toolchain installation is required.

Open your SystemVerilog workspace folder in VS Code, Cursor, or Antigravity.

## 2. Inspect Live Compiler Checks

Open any `.sv` or `.svh` file:

- Semantic token highlighting and inactive `` `ifdef `` branch dimming activate automatically.
- Live IEEE 1800-2023 syntax and semantic errors (`CMP-ERR-001`) appear in the **Problems** panel as you edit, using unsaved buffer overlays in memory.
- By default (`svlang.lint.trigger = "off"`), full static lint rules run on demand so browsing stays quiet.

## 3. Configure a Shared Project Manifest

Open the Command Palette (**Cmd+Shift+P** / **Ctrl+Shift+P**) and run:

1. **svlang: Project & Auto-Discovery Menu** → inspect discovered sources, filelists, and targets in **Explorer → Project & Compile Order**.
2. Save the layout to `.svlang/project.json` (or create it manually):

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

Use **svlang: Switch Active Target (RTL / Testbench / FPV)** or the status bar item to switch targets (`rtl`, `dv`, `fpv`, or `auto`).

## 4. Navigate Hierarchy and Trace Signals

1. Expand **Explorer → RTL Hierarchy** to browse elaborated module instances.
2. Press **F12** on a module type, named port, parameter, or `` `include `` path to jump to its declaration.
3. Right-click any RTL signal and select **svlang: Trace Signal Drivers & Loads**.
4. Expand **Explorer → Signal Trace** to jump directly to every driver, load, and declaration across files.
5. Place the cursor on a macro invocation and run **svlang: Expand Preprocessor Macro** to open a side-by-side read-only expansion view.

## 5. Run Project-Wide Lint and Triage Findings

1. Save modified files and run **svlang: Lint Entire Project (Populate Lint Triage)**.
2. Open **Explorer → Lint Triage** to group findings by domain (`CMP`, `RTL`, `SVL`, `SVA`, `UVM`), rule ID, and file.
3. Press **Cmd+.** / **Ctrl+.** on any finding to:
   - View **Explain Rule** documentation inline,
   - Apply a safe quick fix when available,
   - Insert a line waiver (`// svlang-lint-disable-next-line <RULE>`), or
   - Record a scoped waiver in `.svlang/waivers.json`.

## 6. Enable Automatic Lint (Optional)

Run **svlang: Set Lint Trigger (On Type / On Save / Off)** and choose **On Save** when you want automatic static lint on file saves. To apply safe fixes on explicit saves, add to `.vscode/settings.json`:

```json
{
  "svlang.lint.trigger": "onSave",
  "editor.codeActionsOnSave": {
    "source.fixAll.svlang": "explicit"
  }
}
```

## Next Steps

- [VS Code & Editor Guide](../guide/vscode.md): full settings table, UVM/SystemRDL/SDC/UPF navigation, and troubleshooting.
- [Project Manifest (`.svlang/project.json`)](../guide/project_manifest.md): multi-target manifest schema and precedence rules.
