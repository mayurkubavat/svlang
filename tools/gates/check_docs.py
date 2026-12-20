#!/usr/bin/env python3
"""Unified documentation verification gate for the ``svlang`` workspace.

Validates generated reference docs, ``zensical.toml`` navigation targets,
Rustdoc (public and private items), C++23 SDK Doxygen (public strict +
internals), Python Google-style docstrings via Ruff, and Zensical strict site
builds.

Usage:
    python3 tools/gates/check_docs.py [--strict] [--skip-rustdoc] [--skip-doxygen]
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ZENSICAL_TOML = REPO / "zensical.toml"
DOCS_DIR = REPO / "docs"
DOXYFILE_PUBLIC = REPO / "sdk" / "docs" / "Doxyfile"
DOXYFILE_INTERNALS = REPO / "sdk" / "docs" / "Doxyfile.internals"

NAV_MD_RE = re.compile(r'=\s*"([^"]+\.md)"')


def _run(
    cmd: list[str],
    *,
    cwd: Path = REPO,
    env: dict[str, str] | None = None,
) -> tuple[int, str]:
    """Execute a subprocess command and return ``(returncode, combined_output)``.

    Args:
        cmd: Command argv sequence.
        cwd: Working directory for the subprocess.
        env: Optional extra environment variables merged onto ``os.environ``.

    Returns:
        Tuple of exit code and combined stdout/stderr text.

    """
    merged_env = os.environ.copy()
    if env:
        merged_env.update(env)
    proc = subprocess.run(
        cmd,
        cwd=cwd,
        env=merged_env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    return proc.returncode, proc.stdout


def _check_zensical_nav() -> list[str]:
    """Verify every Markdown target referenced in ``zensical.toml`` exists.

    Returns:
        List of error messages; empty when all nav entries resolve on disk.

    """
    if not ZENSICAL_TOML.is_file():
        return [f"missing {ZENSICAL_TOML.relative_to(REPO)}"]
    text = ZENSICAL_TOML.read_text(encoding="utf-8")
    errors: list[str] = []
    targets = NAV_MD_RE.findall(text)
    if not targets:
        return ["no Markdown nav entries found in zensical.toml"]
    for rel in targets:
        target = DOCS_DIR / rel
        if not target.is_file():
            errors.append(f"zensical.toml nav entry missing: docs/{rel}")
    return errors


def _run_step(
    label: str,
    cmd: list[str],
    *,
    cwd: Path = REPO,
    env: dict[str, str] | None = None,
) -> bool:
    """Run a single gate step and print concise status output.

    Args:
        label: Human-readable step label.
        cmd: Command argv sequence.
        cwd: Working directory for the subprocess.
        env: Optional environment variable overrides.

    Returns:
        ``True`` when the step exits with code 0, ``False`` otherwise.

    """
    rc, out = _run(cmd, cwd=cwd, env=env)
    if rc == 0:
        print(f"  ok    {label}")
        return True
    print(f"  FAIL  {label} (exit {rc})")
    lines = out.strip().splitlines()
    for line in lines[-25:]:
        print(f"        {line}")
    return False


def main(argv: list[str] | None = None) -> int:
    """Run all configured documentation gates across the repository.

    Args:
        argv: Optional CLI argument list; defaults to ``sys.argv[1:]``.

    Returns:
        Zero when every executed check passes, non-zero otherwise.

    """
    parser = argparse.ArgumentParser(description="Verify svlang documentation gates.")
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Fail if optional external doc tools are missing on PATH.",
    )
    parser.add_argument(
        "--skip-rustdoc",
        action="store_true",
        help="Skip cargo doc checks (useful when rust_gate.sh already ran them).",
    )
    parser.add_argument(
        "--skip-doxygen",
        action="store_true",
        help="Skip C++23 SDK Doxygen checks.",
    )
    args = parser.parse_args(argv)

    ok = True

    nav_errors = _check_zensical_nav()
    if nav_errors:
        print("  FAIL  zensical.toml nav targets")
        for err in nav_errors:
            print(f"        {err}")
        ok = False
    else:
        print("  ok    zensical.toml nav targets")

    ok &= _run_step(
        "gen_guidelines.py --check",
        [sys.executable, "tools/codegen/gen_guidelines.py", "--check"],
    )
    ok &= _run_step(
        "gen_rule_docs.py --check",
        [sys.executable, "tools/codegen/gen_rule_docs.py", "--check"],
    )

    if not args.skip_rustdoc:
        ok &= _run_step(
            "cargo doc --workspace --no-deps (-D warnings)",
            ["cargo", "doc", "--workspace", "--no-deps", "--locked"],
            env={"RUSTDOCFLAGS": "-D warnings"},
        )
        ok &= _run_step(
            "cargo doc --workspace --document-private-items (-D warnings)",
            [
                "cargo",
                "doc",
                "--workspace",
                "--no-deps",
                "--document-private-items",
                "--locked",
            ],
            env={"RUSTDOCFLAGS": "-D warnings"},
        )
        ok &= _run_step(
            "cargo doc sdk/bindings/rust (-D warnings)",
            [
                "cargo",
                "doc",
                "--manifest-path",
                "sdk/bindings/rust/Cargo.toml",
                "--no-deps",
            ],
            env={"RUSTDOCFLAGS": "-D warnings"},
        )

    if not args.skip_doxygen:
        if shutil.which("doxygen"):
            (REPO / "sdk" / "build" / "docs" / "public").mkdir(
                parents=True, exist_ok=True
            )
            (REPO / "sdk" / "build" / "docs" / "internals").mkdir(
                parents=True, exist_ok=True
            )
            ok &= _run_step(
                "doxygen sdk/docs/Doxyfile (public WARN_AS_ERROR=YES)",
                ["doxygen", str(DOXYFILE_PUBLIC)],
            )
            ok &= _run_step(
                "doxygen sdk/docs/Doxyfile.internals",
                ["doxygen", str(DOXYFILE_INTERNALS)],
            )
            shutil.rmtree(REPO / "sdk" / "build" / "docs", ignore_errors=True)
        elif args.strict:
            print("  FAIL  doxygen not found on PATH (--strict)")
            ok = False
        else:
            print("  ----  doxygen skipped (not installed)")

    if shutil.which("ruff"):
        ok &= _run_step(
            "ruff check --select D,E,F (Python packages & tools)",
            [
                "ruff",
                "check",
                "--select",
                "D,E,F",
                "python/svlang_lint",
                "sdk/bindings/python/svlang_sdk",
                "crates/svlang-py/python",
                "tools",
            ],
        )
    elif args.strict:
        print("  FAIL  ruff not found on PATH (--strict)")
        ok = False
    else:
        print("  ----  ruff skipped (not installed)")

    if shutil.which("zensical"):
        ok &= _run_step("zensical build --strict", ["zensical", "build", "--strict"])
        shutil.rmtree(REPO / "site", ignore_errors=True)
    elif args.strict:
        print("  FAIL  zensical not found on PATH (--strict)")
        ok = False
    else:
        print("  ----  zensical skipped (not installed)")

    if ok:
        print("check_docs: PASS")
        return 0
    print("check_docs: FAILED")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
