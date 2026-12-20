r"""Test harness for Python lint rules using the built-in rule test layout.

Layout::

    <tests>/<RULE-ID>/bad.sv       must produce the findings in expect.json
    <tests>/<RULE-ID>/good.sv      must produce no finding of RULE-ID
    <tests>/<RULE-ID>/expect.json  {"bad.sv": [{"rule": "RULE-ID", "line": 12}]}

Usage::

    python3 -m svlang_lint.testing --rules my_rules/ --tests my_rule_tests/ \
        [--binary svlang] [-- -I include]
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Iterable, List, Optional, Tuple


def _cmd(binary: str) -> List[str]:
    """Build the base command prefix for invoking ``svlang lint``.

    Args:
        binary: Path or executable name of ``svlang`` or ``svlang-lint``.

    Returns:
        Command argv prefix list.

    """
    return [binary, "lint"] if Path(binary).stem == "svlang" else [binary]


def lint(
    binary: str, rules: str, source: Path, extra: List[str]
) -> List[Tuple[str, int]]:
    """Run ``svlang lint`` with custom Python rules on ``source``.

    Args:
        binary: Path or executable name of ``svlang``.
        rules: Path to the Python rules file or directory.
        source: SystemVerilog source file to lint.
        extra: Additional CLI flags forwarded to ``svlang lint``.

    Returns:
        List of ``(rule_id, line)`` pairs emitted in the JSON report.

    Raises:
        RuntimeError: If the CLI fails to write a report or a Python rule fails.

    """
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "report.json"
        res = subprocess.run(
            [
                *_cmd(binary),
                "--python-rules",
                rules,
                "--json",
                str(out),
                *extra,
                str(source),
            ],
            capture_output=True,
            text=True,
        )
        if not out.exists():
            raise RuntimeError(
                f"svlang-lint failed on {source}:\n{res.stdout}{res.stderr}"
            )
        if "Python rule" in res.stderr and "failed" in res.stderr:
            raise RuntimeError(
                f"Python rules failed on {source}:\n{res.stderr}"
            )
        report = json.loads(out.read_text(encoding="utf-8"))
    return [(v["ruleId"], v["line"]) for v in report["violations"]]


def run_tests(
    binary: str, rules: str, tests: Path, extra: List[str]
) -> int:
    """Execute all ``<RULE-ID>/`` test directories under ``tests``.

    Args:
        binary: Path or executable name of ``svlang``.
        rules: Resolved path to the Python rules file or directory.
        tests: Root directory containing per-rule test subdirectories.
        extra: Additional CLI arguments forwarded to ``svlang lint``.

    Returns:
        ``0`` if all rule tests pass, ``1`` if any fail or none are found.

    """
    failures = 0
    dirs = sorted(
        d for d in tests.iterdir() if d.is_dir() and (d / "bad.sv").exists()
    )
    for d in dirs:
        rule_id = d.name
        expect_file = d / "expect.json"
        expect = (
            json.loads(expect_file.read_text(encoding="utf-8"))
            if expect_file.exists()
            else {}
        )
        wanted = sorted(
            (e["rule"], e["line"]) for e in expect.get("bad.sv", [])
        )
        try:
            got = sorted(
                f
                for f in lint(binary, rules, d / "bad.sv", extra)
                if f[0] == rule_id
            )
            ok_bad = got == wanted and bool(got)
            detail = "" if ok_bad else f": expected {wanted}, got {got}"
            print(f"[{'PASS' if ok_bad else 'FAIL'}] {rule_id}/bad.sv{detail}")
            failures += not ok_bad
            if (d / "good.sv").exists():
                got = [
                    f
                    for f in lint(binary, rules, d / "good.sv", extra)
                    if f[0] == rule_id
                ]
                gdetail = "" if not got else f": got {got}"
                print(
                    f"[{'PASS' if not got else 'FAIL'}] "
                    f"{rule_id}/good.sv{gdetail}"
                )
                failures += bool(got)
        except RuntimeError as e:
            print(f"[FAIL] {rule_id}: {e}")
            failures += 1
    print(f"{len(dirs)} rule test(s), {failures} failure(s)")
    return 1 if failures or not dirs else 0


def main(argv: Optional[Iterable[str]] = None) -> int:
    """CLI entry point for running custom Python rule test suites.

    Args:
        argv: Optional iterable of CLI arguments (defaults to ``sys.argv[1:]``).

    Returns:
        Exit code (``0`` on full pass, ``1`` on any failure).

    """
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    extra: List[str] = []
    if "--" in raw_argv:
        i = raw_argv.index("--")
        raw_argv, extra = raw_argv[:i], raw_argv[i + 1 :]
    doc = __doc__ or "Test harness for custom Python svlang-lint rules."
    ap = argparse.ArgumentParser(
        description=doc,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument(
        "--rules", required=True, help="Python rule file or directory"
    )
    ap.add_argument(
        "--tests", required=True, help="directory of <RULE-ID>/ test folders"
    )
    default_bin = os.environ.get(
        "SVLANG",
        os.environ.get(
            "SVLANG_LINT",
            shutil.which("svlang") or shutil.which("svlang-lint") or "svlang",
        ),
    )
    ap.add_argument("--binary", default=default_bin)
    args = ap.parse_args(raw_argv)
    return run_tests(
        args.binary, str(Path(args.rules).resolve()), Path(args.tests), extra
    )


if __name__ == "__main__":
    sys.exit(main())
