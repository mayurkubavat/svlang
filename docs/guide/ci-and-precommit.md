# CI, GitHub Actions & Pre-Commit

This guide covers integrating `svlang lint` and `svlang check` into pull request checks, GitHub code scanning (SARIF), local pre-commit hooks, waiver hygiene gates, and report diffing/trending.

## GitHub Actions (Composite Action)

The repository provides a composite GitHub Action ([`action.yml`](https://github.com/mayurkubavat/svlang/blob/main/action.yml)) that downloads a prebuilt `svlang` release (or builds and caches it from source when `version` is omitted), runs `svlang lint`, and uploads SARIF 2.1.0 alerts to GitHub Code Scanning.

```yaml
name: SystemVerilog Lint

on:
  pull_request:
  push:
    branches: [main]

permissions:
  contents: read
  security-events: write

jobs:
  lint:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
        with:
          fetch-depth: 0 # required for changed-since

      - uses: mayurkubavat/svlang@main
        with:
          version: v0.10.4
          changed-since: origin/main
          args: "-f sim/tb.f --strict-new-files --strict-waivers"
          sarif-file: svlang-lint.sarif
          upload-sarif: "true"
          fail-on-findings: "true"
```

### Action Inputs

| Input | Default | Description |
| :--- | :--- | :--- |
| `args` | `""` | Extra `svlang lint` arguments (sources, `-f` lists, `--preset`, `--rule`). Empty uses `.svlang/config.py` or `.svlang-lint/config.py`. |
| `version` | `""` | Release tag to download (e.g. `v0.10.4`). Empty builds and caches `svlang` from source via Cargo. |
| `working-directory` | `"."` | Project root directory. |
| `changed-since` | `""` | Git ref for changed-line gating (e.g. `origin/main`). |
| `sarif-file` | `svlang-lint.sarif` | Output path for the SARIF 2.1.0 report. |
| `upload-sarif` | `"true"` | Upload SARIF to GitHub Code Scanning via `github/codeql-action/upload-sarif@v3`. |
| `fail-on-findings` | `"true"` | Exit non-zero when `svlang lint` reports `ERROR` findings. |

## Changed-Line Gating & Baselines

Adopt `svlang lint` incrementally on legacy codebases without fixing every historical warning up front:

- **Changed lines only (`--changed-since`)**: Report findings only on lines touched since a base git ref:
  ```bash
  svlang lint -f sim/tb.f --changed-since origin/main --strict-new-files
  ```
  Adding `--strict-new-files` enforces zero findings anywhere inside newly added files while still scoping edits in existing files to touched lines.
- **Fingerprint baselines (`--baseline` / `--update-baseline`)**: Record existing findings in `.svlang/baseline.json` (or `.svlang-lint/baseline.json`) so future CI runs fail only on newly introduced findings:
  ```bash
  svlang lint -f sim/tb.f --update-baseline .svlang/baseline.json
  svlang lint -f sim/tb.f --baseline .svlang/baseline.json
  ```

## Waiver Hygiene Gates

Prevent waivers from rotting after the underlying RTL/UVM issue is fixed:

```bash
# Print matched, unused, and expired waiver statistics
svlang lint -f sim/tb.f --waiver-report

# Emit SVL-WVR-002 warnings for unused or expired waivers
svlang lint -f sim/tb.f --report-unused-waivers

# Fail CI with exit code 4 if any unused, expired, or stale waiver remains
svlang lint -f sim/tb.f --strict-waivers
```

Exit codes for CI scripts:

| Code | Meaning |
| ---: | :--- |
| `0` | Clean — no `ERROR` findings remain. |
| `1` | One or more `ERROR` findings remain. |
| `2` | Configuration, filelist, or usage error. |
| `4` | `--strict-waivers` detected unused, expired, or stale waivers/baseline entries. |

## Local Pre-Commit Hooks

Add the repository's [`.pre-commit-hooks.yaml`](https://github.com/mayurkubavat/svlang/blob/main/.pre-commit-hooks.yaml) hooks to `.pre-commit-config.yaml` (requires `svlang` on `PATH`):

```yaml
repos:
  - repo: https://github.com/mayurkubavat/svlang
    rev: main
    hooks:
      - id: svlang-lint       # checks lines changed since HEAD on commit
      - id: svlang-lint-full  # full project lint on manual / pre-push
```

## Report Diffing, Merging, and Trending

The `svlang_lint.report` module processes JSON reports emitted by `svlang lint --json report.json` across blocks and nightly builds:

```bash
# Compare a PR report against main
python3 -m svlang_lint.report diff main.json pr.json

# Merge per-block JSON reports into one chip-level JSON report
python3 -m svlang_lint.report merge dma.json pcie.json -o soc.json

# Render a trend HTML dashboard across nightly JSON snapshots grouped by block depth
python3 -m svlang_lint.report trend night1.json night2.json soc.json -o trend.html --block-depth 2
```
