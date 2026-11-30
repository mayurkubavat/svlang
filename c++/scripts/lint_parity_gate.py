#!/usr/bin/env python3
"""Measure and gate C++23 `svlang-cpp lint` parity against `testdata/rules/<cat>/<RULE>/{bad,good}.sv`.

For every rule registered in `svlang-cpp lint` (or all 428+ fixture directories under
`testdata/rules/`):
  - `bad.sv`  must produce >= 1 finding for `<RULE>`
  - `good.sv` (if present) must produce 0 findings for `<RULE>`
  - When `--check-fix` is enabled, `--fix` must be idempotent (running a second time
    produces identical output) and must not introduce `CMP-ERR-001` syntax errors.

Exit code 0 if every REGISTERED C++23 rule passes its paired `testdata/rules/` fixtures
with zero `good.sv` false positives and `--min-passed` (if set) is met.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
TESTDATA = ROOT / "testdata" / "rules"


COMMON_INC = ROOT / "testdata" / "common"


def run_lint(bin_path: Path, sv_file: Path, rule_id: str) -> list[dict]:
    proc = subprocess.run(
        [
            str(bin_path),
            "lint",
            "-I",
            str(COMMON_INC),
            "--select",
            rule_id,
            "--format",
            "json",
            str(sv_file),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    out = proc.stdout.strip()
    if not out:
        return []
    try:
        data = json.loads(out)
    except json.JSONDecodeError:
        return []
    return data.get("findings", [])


def get_registered_rules(bin_path: Path) -> set[str]:
    proc = subprocess.run(
        [str(bin_path), "lint", "--list-rules"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return set()
    return {line.strip() for line in proc.stdout.splitlines() if line.strip()}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--bin",
        type=Path,
        default=ROOT / "c++" / "build" / "dev" / "apps" / "svlang_cpp" / "svlang-cpp",
    )
    ap.add_argument("--min-passed", type=int, default=0)
    ap.add_argument("--all", action="store_true", help="Report all 428 fixture dirs (slow)")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not args.bin.exists():
        print(f"ERROR: svlang-cpp binary not found at {args.bin}", file=sys.stderr)
        return 2

    registered = get_registered_rules(args.bin)
    fixture_dirs = sorted(p for p in TESTDATA.glob("*/*") if p.is_dir() and (p / "bad.sv").exists())

    total_fixtures = len(fixture_dirs)
    tested = 0
    passed = 0
    bad_miss: list[str] = []
    good_fp: list[str] = []
    by_cat: dict[str, list[int]] = {}

    for d in fixture_dirs:
        rule_id = d.name
        cat = d.parent.name
        by_cat.setdefault(cat, [0, 0])  # [passed, total]
        by_cat[cat][1] += 1
        if not args.all and registered and rule_id not in registered:
            continue
        tested += 1
        bad_findings = run_lint(args.bin, d / "bad.sv", rule_id)
        bad_hit = any((f.get("rule") or f.get("rule_id")) == rule_id for f in bad_findings)
        good_ok = True
        good_sv = d / "good.sv"
        if good_sv.exists():
            good_findings = run_lint(args.bin, good_sv, rule_id)
            good_ok = not any((f.get("rule") or f.get("rule_id")) == rule_id for f in good_findings)

        if bad_hit and good_ok:
            passed += 1
            by_cat[cat][0] += 1
        else:
            if not bad_hit:
                bad_miss.append(f"{cat}/{rule_id}")
            if not good_ok:
                good_fp.append(f"{cat}/{rule_id}")
            if args.verbose:
                print(f"  FAIL {cat}/{rule_id}: bad_hit={bad_hit} good_ok={good_ok}")

    # Verify `--fix` and `--fix --unsafe-fixes` invariants on registered rules:
    #   1. 1-run fixed-point idempotency (second run is byte-identical)
    #   2. Never drops a `` `macro `` invocation present in the original
    #   3. Never increases `CMP-ERR-001` compile error count
    macro_re = re.compile(r"`[A-Za-z_]\w*")
    safe_fix_checked = 0
    unsafe_fix_checked = 0
    fix_failed: list[str] = []
    with tempfile.TemporaryDirectory(prefix="svlang_fix_gate_") as td:
        td_path = Path(td)
        for d in fixture_dirs:
            rule_id = d.name
            if registered and rule_id not in registered:
                continue
            bad_sv = d / "bad.sv"
            orig = bad_sv.read_text(encoding="utf-8", errors="replace")
            orig_macros = set(macro_re.findall(orig))
            cmp_before = len(run_lint(args.bin, bad_sv, "CMP-ERR-001"))

            for mode, extra_flags in (("safe", ["--fix"]), ("unsafe", ["--fix", "--unsafe-fixes"])):
                tmp_sv = td_path / f"{rule_id}_{mode}_bad.sv"
                tmp_sv.write_text(orig, encoding="utf-8")
                subprocess.run(
                    [
                        str(args.bin),
                        "lint",
                        "-I",
                        str(COMMON_INC),
                        "--select",
                        rule_id,
                        *extra_flags,
                        str(tmp_sv),
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                after1 = tmp_sv.read_text(encoding="utf-8", errors="replace")
                if after1 == orig:
                    continue
                if mode == "safe":
                    safe_fix_checked += 1
                else:
                    unsafe_fix_checked += 1
                subprocess.run(
                    [
                        str(args.bin),
                        "lint",
                        "-I",
                        str(COMMON_INC),
                        "--select",
                        rule_id,
                        *extra_flags,
                        str(tmp_sv),
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                after2 = tmp_sv.read_text(encoding="utf-8", errors="replace")
                if after1 != after2:
                    fix_failed.append(f"{rule_id}({mode}:non-idempotent)")
                dropped = orig_macros - set(macro_re.findall(after1))
                if dropped:
                    fix_failed.append(f"{rule_id}({mode}:dropped-macro:{sorted(dropped)})")
                cmp_after = len(run_lint(args.bin, tmp_sv, "CMP-ERR-001"))
                if cmp_after > cmp_before:
                    fix_failed.append(f"{rule_id}({mode}:cmp-err:{cmp_before}->{cmp_after})")

    print(
        f"sv_lint C++23 parity gate: registered={len(registered)} "
        f"fixture_tested={tested}/{total_fixtures} passed={passed}/{tested} "
        f"bad_miss={len(bad_miss)} good_fp={len(good_fp)} "
        f"safe_fix_ok={safe_fix_checked} unsafe_fix_ok={unsafe_fix_checked} "
        f"fix_failed={len(fix_failed)}"
    )
    if args.verbose or bad_miss or good_fp or fix_failed:
        if bad_miss:
            print("  bad.sv misses:", ", ".join(bad_miss[:30]))
        if good_fp:
            print("  good.sv false positives:", ", ".join(good_fp[:30]))
        if fix_failed:
            print("  --fix invariant failures:", ", ".join(fix_failed))

    if bad_miss or good_fp or fix_failed or passed < args.min_passed:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
