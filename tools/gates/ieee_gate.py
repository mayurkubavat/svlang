#!/usr/bin/env python3
"""IEEE 1800 conformance gate for the native compiler (``svlang check``).

Runs legal and negative ``sv-tests`` cases through both ``svlang check`` (or
``svlang preprocess`` for preprocessing-only tests) and the reference oracle,
reporting per-clause acceptance and rejection tallies.

Usage::

    cmake --preset oracles && cmake --build build --target svlang_compile_check
    cargo build --release -p svlang-cli
    UVM_SRC=uvm-core/src tools/gates/ieee_gate.py ~/sv-tests [--gaps] [chapter-8]
"""

from __future__ import annotations

import argparse
import collections
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile
from typing import Callable, List, Optional, Tuple

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import (  # noqa: E402
    CLAUSES,
    REPO,
    find_svlang,
    parse_sv_tests_header,
    sv_tests_args,
)

SLANG_CHECK = os.environ.get(
    "SLANG_COMPILE_CHECK",
    os.path.join(str(REPO), "build", "svlang_compile_check"),
)
SVLANG = find_svlang()


def header(f: str) -> Tuple[str, Callable[[str], str]]:
    """Read an ``sv-tests`` file and return its text and tag lookup closure.

    Args:
        f: Path to the test source file.

    Returns:
        Tuple of ``(raw_text, tag_getter)``.

    """
    with open(f, encoding="utf-8", errors="replace") as source:
        h = source.read()
    meta = parse_sv_tests_header(h)

    def tag(k: str) -> str:
        return meta.get(k, "")

    return h, tag


def args_for(root: str, f: str, h: str) -> List[str]:
    """Build compiler arguments from an ``sv-tests`` file header.

    Args:
        root: Root directory of the ``sv-tests`` checkout.
        f: Path to the test source file.
        h: Raw source text of ``f``.

    Returns:
        List of compiler flags ending with ``f``.

    """
    meta = parse_sv_tests_header(h)
    return sv_tests_args(
        root,
        f,
        meta,
        uvm_src=os.environ.get("UVM_SRC"),
        include_uvm_pkg=True,
        raw_text=h,
    )


def rejected(cmd: List[str]) -> bool:
    """Run a front end and verify exit status agrees with ``errors N`` output.

    Args:
        cmd: Subprocess command argv.

    Returns:
        ``True`` if the front end rejected the input, ``False`` if accepted.

    Raises:
        ValueError: If exit code and stdout completion record disagree.

    """
    r = subprocess.run(
        cmd, capture_output=True, text=True, errors="replace", timeout=120
    )
    match = re.fullmatch(r"errors ([0-9]+)", r.stdout.strip())
    if (
        not match
        or r.returncode not in (0, 1)
        or (int(match[1]) != 0) != (r.returncode == 1)
    ):
        raise ValueError(
            f"{cmd[0]} on {cmd[-1]} returned exit {r.returncode} without a "
            f"consistent compiler result: {r.stdout[:160]} {r.stderr[:160]}"
        )
    return r.returncode == 1


def preprocess_rejected(args: List[str]) -> bool:
    """Run ``svlang preprocess`` and return whether it emitted a fatal error.

    Args:
        args: Compiler flags and source file path.

    Returns:
        ``True`` if preprocessing reported an error, ``False`` otherwise.

    Raises:
        ValueError: If exit code, stderr diagnostics, or output file disagree.

    """
    with tempfile.TemporaryDirectory() as directory:
        output = os.path.join(directory, "preprocessed.sv")
        r = subprocess.run(
            [SVLANG, "preprocess", "-o", output, *args],
            capture_output=True,
            text=True,
            errors="replace",
            timeout=120,
        )
        error = bool(re.search(r"^.+:\d+:\d+: error: .+", r.stderr, re.M))
        if (
            r.returncode not in (0, 1)
            or error != (r.returncode == 1)
            or not os.path.isfile(output)
            or os.path.getsize(output) == 0
            or r.stdout
        ):
            raise ValueError(
                f"inconsistent preprocessing result on {args[-1]}: "
                f"exit {r.returncode}, {r.stderr[:160]}"
            )
        return error


def run(root: str, f: str) -> Tuple[str, str, str, bool, bool, str]:
    """Evaluate one ``sv-tests`` case on both native and oracle front ends.

    Args:
        root: Root directory of the ``sv-tests`` checkout.
        f: Path to the individual ``.sv`` test file.

    Returns:
        Tuple of ``(relpath, clause, kind, native_rejected, oracle_rejected, reason)``.

    Raises:
        ValueError: If the test carries an invalid ``:should_fail:`` flag.

    """
    h, tag = header(f)
    rel = os.path.relpath(f, os.path.join(root, "tests"))
    top = rel.split("/")[0]
    clause = top.split("-")[1] if top.startswith("chapter-") else top
    flag = tag("should_fail")
    if flag not in ("", "0", "1"):
        raise ValueError(f"invalid should_fail flag for {rel}: {flag!r}")
    bad = flag == "1" or bool(tag("should_fail_because"))
    kind = "should_fail" if bad else "legal"
    if bad and tag("type") == "simulation":
        kind = "runtime"
    a = args_for(root, f, h)
    if tag("type") == "preprocessing":
        native = preprocess_rejected(a)
        oracle = rejected([SLANG_CHECK, "--preprocess-only", *a])
    else:
        native = rejected([SVLANG, "check", "--quiet", *a])
        oracle = rejected([SLANG_CHECK, "-Werror=explicit-static", *a])
    return rel, clause, kind, native, oracle, tag("should_fail_because")


def _clause_sort_key(clause: str) -> Tuple[int, object]:
    """Return numeric-first sort key for IEEE 1800 clause labels.

    Args:
        clause: Clause number string or category directory name.

    Returns:
        Sortable tuple placing numeric clauses ahead of named folders.

    """
    return (0, int(clause)) if clause.isdigit() else (1, clause)


def main(argv: Optional[List[str]] = None) -> int:
    """CLI entry point for the IEEE 1800 conformance gate.

    Args:
        argv: Optional CLI argument list.

    Returns:
        ``0`` on full pass within gap budget, ``1`` on failure, ``2`` on error.

    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root")
    parser.add_argument("selection", nargs="?", default="")
    parser.add_argument("--gaps", action="store_true")
    parser.add_argument(
        "--max-gaps",
        type=int,
        default=os.environ.get("IEEE_MAX_GAPS", "0"),
    )
    opts = parser.parse_intermixed_args(argv)
    if opts.max_gaps < 0:
        parser.error("--max-gaps must be nonnegative")
    base = os.path.join(opts.root, "tests")
    files = [
        f
        for f in sorted(
            glob.glob(os.path.join(base, "**", "*.sv"), recursive=True)
        )
        if opts.selection in os.path.relpath(f, base)
    ]
    if not files:
        print(
            f"FAIL: no matching sv-tests inputs under {base}", file=sys.stderr
        )
        return 2
    try:
        workers = int(
            os.environ.get("GATE_JOBS", min(4, os.cpu_count() or 4))
        )
        with concurrent.futures.ThreadPoolExecutor(workers) as pool:
            rows = list(pool.map(lambda f: run(opts.root, f), files))
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        print(f"FAIL: invalid compiler evidence: {exc}", file=sys.stderr)
        return 2
    t: dict = collections.defaultdict(collections.Counter)
    for rel, clause, kind, nat, sl, _ in rows:
        c = t[clause]
        c[kind] += 1
        c[kind + "_native"] += (not nat) if kind == "legal" else nat
        c[kind + "_slang"] += (not sl) if kind == "legal" else sl
    print(
        f'{"clause":<8} {"title":<36} '
        f'{"legal ok (native/slang/all)":>28} '
        f'{"rejected (native/slang/all)":>28}'
    )
    tot: collections.Counter = collections.Counter()
    for clause in sorted(t, key=_clause_sort_key):
        c = t[clause]
        tot.update(c)
        print(
            f'{clause:<8} {CLAUSES.get(clause, ""):<36} '
            f'{c["legal_native"]:>9}/{c["legal_slang"]}/{c["legal"]:<12} '
            f'{c["should_fail_native"]:>9}/{c["should_fail_slang"]}/'
            f'{c["should_fail"]:<12}'
        )
    print(
        f'{"total":<45} {tot["legal_native"]:>9}/{tot["legal_slang"]}/'
        f'{tot["legal"]:<12} '
        f'{tot["should_fail_native"]:>9}/{tot["should_fail_slang"]}/'
        f'{tot["should_fail"]:<12}'
    )
    print(
        f'runtime-only should_fail tests (no front end can reject): '
        f'{tot["runtime"]}'
    )
    false_errors = [
        r for r in rows if r[2] != "should_fail" and (r[3] or r[4])
    ]
    for rel, _, _, native, oracle, _ in false_errors:
        print("UNEXPECTED REJECTION", rel, f"native={native} slang={oracle}")
    gap_rows = [r for r in rows if r[2] == "should_fail" and not r[3]]
    print(f"compile-time negatives accepted by native: {len(gap_rows)}")
    if opts.gaps:
        for rel, _, _, _, oracle, why in gap_rows:
            print("GAP", rel, f"slang_rejected={oracle}", "|", why[:100])
    if len(gap_rows) > opts.max_gaps:
        print(
            f"FAIL: should_fail gaps {len(gap_rows)} exceed budget "
            f"{opts.max_gaps}"
        )
        return 1
    return 1 if false_errors else 0


if __name__ == "__main__":
    sys.exit(main())
