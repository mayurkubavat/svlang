#!/usr/bin/env python3
"""Specialization-count conformance gate for ``svlang lint --specs``.

Compares per-class generic specialization counts emitted by ``svlang lint
--specs`` (either syntax or ``--model`` semantic counts) against the reference
dumper (``tools/oracles/specdump.cpp``).

Usage::

    tools/gates/spec_gate.py [--model] [--show N] --repo UVM_SRC
    tools/gates/spec_gate.py [--model] [--show N] --uvm UVM_SRC | --dir DIR
"""

from __future__ import annotations

import concurrent.futures
import glob
import os
import subprocess
import sys
from typing import Dict, List, Optional, Tuple

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import REPO, find_svlang  # noqa: E402


def _default_specdump() -> str:
    """Return the default path to the reference ``svlang_specdump`` oracle.

    Returns:
        Filesystem path to ``build/svlang_specdump``.

    """
    return os.path.join(str(REPO), "build", "svlang_specdump")


SPECDUMP = os.environ.get("SPECDUMP", _default_specdump())
SVLANG = find_svlang()

COL = "syntax"


def run(cmd: List[str]) -> List[str]:
    """Execute a specialization dumper and return its stdout lines.

    Args:
        cmd: Subprocess command argv.

    Returns:
        List of stdout lines produced by ``cmd``.

    Raises:
        RuntimeError: If the subprocess crashes or fails without stdout.

    """
    res = subprocess.run(
        cmd, capture_output=True, text=True, errors="replace"
    )
    if res.returncode < 0 or (res.returncode not in (0, 1) and not res.stdout):
        raise RuntimeError(
            f"{cmd[0]} failed with exit {res.returncode}: {res.stderr[:240]}"
        )
    return res.stdout.splitlines()


def counts(args: List[str]) -> Tuple[Dict[str, int], Dict[str, int]]:
    """Collect reference and native specialization counts for one compilation.

    Args:
        args: Compiler flags and source file paths.

    Returns:
        Tuple of ``(ref_counts, native_counts)`` mapping class name to count.

    """
    ref: Dict[str, int] = {}
    for line in run([SPECDUMP, *args]):
        parts = line.split(maxsplit=1)
        if len(parts) < 2 or not parts[0].isdigit():
            continue
        c, k = parts
        ref[k] = int(c)
    ours: Dict[str, int] = {}
    for line in run([SVLANG, "lint", "--specs", *args]):
        parts = line.split()
        if len(parts) < 3:
            continue
        c, k, m = parts[0], parts[1], parts[2]
        v = m if COL == "model" else c
        ours[k] = int(v) if v.isdigit() else -1
    return ref, ours


def main() -> int:
    """CLI entry point for the specialization-count conformance gate.

    Returns:
        ``0`` on pass, ``1`` on failure or budget exceedance, ``2`` on usage error.

    """
    argv = list(sys.argv[1:])
    show = 0
    global COL
    max_differ: Optional[int] = None
    while argv and argv[0].startswith("--") and argv[0] not in (
        "--repo",
        "--dir",
        "--uvm",
    ):
        arg = argv.pop(0)
        if arg == "--model":
            COL = "model"
        elif arg == "--max-differ":
            if not argv:
                print(
                    "FAIL: --max-differ requires an integer value",
                    file=sys.stderr,
                )
                return 2
            max_differ = int(argv.pop(0))
        elif arg.startswith("--max-differ="):
            max_differ = int(arg.split("=", 1)[1])
        elif arg == "--show":
            if not argv:
                print("FAIL: --show requires an integer value", file=sys.stderr)
                return 2
            show = int(argv.pop(0))
        elif arg.startswith("--show="):
            show = int(arg.split("=", 1)[1])
        else:
            argv.insert(0, arg)
            break

    repo_str = str(REPO)
    if argv[:1] == ["--repo"] and len(argv) >= 2:
        files = sorted(
            glob.glob(
                os.path.join(repo_str, "testdata/**/*.sv*"), recursive=True
            )
            + glob.glob(
                os.path.join(repo_str, "python/**/*.sv*"), recursive=True
            )
        )
        cases = [
            (
                os.path.relpath(f, repo_str),
                [
                    "+incdir+" + argv[1],
                    "+incdir+" + os.path.join(repo_str, "testdata/common"),
                    "+incdir+" + os.path.dirname(f),
                    f,
                ],
            )
            for f in files
        ]
    elif argv[:1] == ["--dir"] and len(argv) >= 2:
        files = sorted(
            glob.glob(os.path.join(argv[1], "**/*.sv"), recursive=True)
        )
        cases = [
            (
                os.path.relpath(f, argv[1]),
                ["+incdir+" + os.path.dirname(f), f],
            )
            for f in files
        ]
    elif argv[:1] == ["--uvm"] and len(argv) >= 2:
        cases = [
            (
                "uvm_pkg",
                ["+incdir+" + argv[1], os.path.join(argv[1], "uvm_pkg.sv")],
            )
        ]
    else:
        sys.exit(__doc__)

    if not os.path.isfile(SPECDUMP):
        print(
            f"FAIL: specdump binary not found at {SPECDUMP}", file=sys.stderr
        )
        return 1
    workers = int(os.environ.get("GATE_JOBS", min(2, os.cpu_count() or 2)))
    try:
        with concurrent.futures.ThreadPoolExecutor(workers) as pool:
            results = list(pool.map(lambda c: (c[0], counts(c[1])), cases))
    except (OSError, RuntimeError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1

    classes = good = 0
    bad_cases = 0
    for label, (ref, ours) in results:
        all_keys = set(ref) | set(ours)
        diffs = [
            (k, ref.get(k, 0), ours.get(k, 0))
            for k in sorted(all_keys)
            if ref.get(k, 0) != ours.get(k, 0)
        ]
        classes += len(all_keys)
        good += len(all_keys) - len(diffs)
        if diffs:
            bad_cases += 1
            if show:
                print(f"DIFF {label}")
                for k, r, o in diffs[:show]:
                    print(f"  {k}: slang {r}, ours {o}")
    print(
        f"compiles={len(cases)} differ={bad_cases} "
        f"classes={classes} identical={good}"
    )
    if classes == 0:
        print(
            "FAIL: no generic classes checked (check input path)",
            file=sys.stderr,
        )
        return 1
    if max_differ is not None and bad_cases > max_differ:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
