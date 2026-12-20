# Project Manifest (`.svlang/project.json`)

`.svlang/project.json` is the declarative, multi-target project manifest shared across `svlang lsp`, the VS Code / Open VSX extension (`svlang.svlang`), and repository-level linting workflows. It separates RTL, UVM testbench, and FPV compilation units cleanly without requiring Python code.

## Minimal Single-Target Manifest

Place `.svlang/project.json` at the repository root. All relative paths inside `project.json` resolve from the folder containing `.svlang/`.

```json
{
  "auto_discover": false,
  "default_target": "rtl",
  "targets": {
    "rtl": {
      "kind": "rtl",
      "top": "soc_top",
      "filelists": ["rtl/rtl.f"],
      "include_dirs": ["rtl/include"],
      "defines": ["SYNTHESIS"],
      "preset": "default"
    }
  }
}
```

## Multi-Target Layout (`rtl`, `dv`, `fpv`)

Large verification repositories often share RTL modules across multiple testbenches and formal harnesses with conflicting top names, defines, or package sets. Define one target per compilation unit:

```json
{
  "auto_discover": true,
  "default_target": "rtl",
  "targets": {
    "rtl": {
      "kind": "rtl",
      "top": "dma_top",
      "filelists": ["rtl/dma.f"],
      "defines": ["SYNTHESIS"],
      "preset": "soundness"
    },
    "dv:dma_tb": {
      "kind": "dv",
      "top": "dma_tb_top",
      "filelists": ["sim/dma_tb.f"],
      "include_dirs": ["$UVM_HOME/src", "dv/include"],
      "defines": ["UVM_NO_DPI"],
      "preset": "default"
    },
    "fpv:dma_ctrl": {
      "kind": "fpv",
      "top": "dma_ctrl_fpv",
      "sources": ["rtl/dma_ctrl.sv", "fpv/dma_ctrl_bind.sv"],
      "defines": ["FORMAL"],
      "preset": "formal-ready"
    }
  }
}
```

## Schema Reference

### Top-Level Fields

| Field | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `auto_discover` | `boolean` | `true` | Allow automatic scanning of workspace sources and filelists when targets omit explicit lists. Set to `false` for deterministic, manifest-only compilation. |
| `default_target` | `string` | first target | Target selected when the editor or CLI is in automatic mode and file context is ambiguous. |
| `targets` | `object` | `{}` | Map of target names (e.g. `rtl`, `dv:dma_tb`, `fpv`) to target definitions. |

### Target Fields

| Field | Type | Description |
| :--- | :--- | :--- |
| `kind` | `"rtl" \| "dv" \| "fpv"` | Semantic role of the target; guides editor routing, hierarchy views, and default rule selection. |
| `top` | `string` | Top-level module name for elaboration (`-top`). |
| `sources` | `string[]` | Explicit SystemVerilog source files relative to the workspace root. |
| `filelists` | `string[]` | Simulator `.f` / `-F` filelists. Paths *inside* each filelist resolve relative to that filelist. |
| `include_dirs` | `string[]` | Header search directories (`+incdir+`). Supports `$ENV` expansion. |
| `defines` | `string[]` | Preprocessor macro definitions (`NAME` or `NAME=VALUE`). |
| `preset` | `string` | Lint preset for this target (`default`, `soundness`, `methodology`, `performance`, `security`, `style`, `smells`, `advisory`, `reuse`, `guide`, `formal-ready`, `uvm-1800.2`, or `all`). |

## Generated Artifacts Under `.svlang/`

Editor setup commands store reproducible companion files alongside `project.json`:

| File | Purpose |
| :--- | :--- |
| `.svlang/project.json` | Committed multi-target project manifest. |
| `.svlang/waivers.json` | Committed scoped line/file/rule waivers (also discovered from `.svlang-lint/waivers.json`). |
| `.svlang/baseline.json` | Committed fingerprint baseline for legacy findings (also discovered from `.svlang-lint/baseline.json`). |
| `.svlang/generated/scan.json` | Cached workspace auto-discovery inventory. |
| `.svlang/generated/*.f` | Generated per-target or imported (`imported.f`) simulator filelists. |

## Configuration Precedence

`svlang` searches from the working directory (or source directory) upward toward the repository root:

1. At the same directory level, `.svlang/project.json` takes precedence over `.svlang/config.py` / `.svlang-lint/config.py`.
2. In VS Code, `svlang.lint.configPreference = "filesystemFirst"` (the default) lets the committed manifest control filelists, defines, and presets so editor diagnostics match CI.
3. Switch to `"editorFirst"` only when temporarily overriding a repository manifest with local `.vscode/settings.json` settings.

For programmable Python inheritance (`parent_project()`), per-rule options, or reusable `Waiver` subclasses, see [Python Project Configuration](project_config.md).
