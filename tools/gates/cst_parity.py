#!/usr/bin/env python3
"""Parity gate comparing the Rust parser (``sv-syntax``) with the reference parser.

For every ``.sv`` file under ``ROOT/tests`` (an ``sv-tests`` checkout),
skipping ``:should_fail`` tests, runs both outline tools and checks:

- the file and everything it includes round-trips through the syntax tree;
- when the reference parses without errors, so does the Rust parser, and both
  list the same declarations in the same order.

Usage::

    cmake --build build --target svlang_cst_outline
    cargo build --release -p sv-syntax --example outline
    tools/gates/cst_parity.py ~/sv-tests [chapter-8]
"""

from __future__ import annotations

import glob
import os
import subprocess
import sys

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import (  # noqa: E402
    REPO,
    is_sv_tests_negative,
    parse_sv_tests_header,
    sv_tests_args,
)

SLANG = os.environ.get(
    "SLANG_OUTLINE", os.path.join(str(REPO), "build", "svlang_cst_outline")
)
SLANG_EXPRS = os.environ.get(
    "SLANG_EXPRS", os.path.join(str(REPO), "build", "svlang_cst_exprs")
)
RUST = os.environ.get(
    "RUST_OUTLINE",
    os.path.join(str(REPO), "target", "release", "examples", "outline"),
)


def main() -> int:
    """Run the CST outline/expression parity gate over an ``sv-tests`` tree.

    Returns:
        ``0`` if all compared files match, ``1`` if any fail.

    """
    argv = [a for a in sys.argv[1:] if a != "--exprs"]
    exprs = len(argv) != len(sys.argv) - 1
    if not argv:
        print(
            "usage: cst_parity.py [--exprs] <sv-tests-root> [filter]",
            file=sys.stderr,
        )
        return 2
    root = argv[0]
    sel = argv[1] if len(argv) > 1 else ""
    slang = SLANG_EXPRS if exprs else SLANG
    rust_mode = ["--exprs"] if exprs else []
    ok = slang_err = skip = 0
    fails = []
    uvm_src = os.environ.get("UVM_SRC")
    for f in sorted(glob.glob(root + "/tests/**/*.sv", recursive=True)):
        if sel and sel not in f:
            continue
        with open(f, encoding="utf-8", errors="replace") as fh:
            hdr = fh.read(4000)
        meta = parse_sv_tests_header(hdr)
        if ":should_fail" in hdr or is_sv_tests_negative(meta):
            skip += 1
            continue
        args = sv_tests_args(
            root, f, meta, uvm_src=uvm_src, include_uvm_pkg=False
        )
        try:
            a = subprocess.run(
                [slang, *args],
                capture_output=True,
                text=True,
                timeout=20,
                errors="replace",
            )
            b = subprocess.run(
                [RUST, "--check", "--errors", *rust_mode, *args],
                capture_output=True,
                text=True,
                timeout=20,
                errors="replace",
            )
        except subprocess.TimeoutExpired:
            fails.append((f, "timeout"))
            continue
        if "round-trip failures 0" not in b.stderr:
            fails.append((f, "round-trip: " + b.stderr[-300:]))
            continue
        x, y = a.stdout.splitlines(), b.stdout.splitlines()
        if not x or x[-1] != "errors 0":
            slang_err += 1
            continue
        if x == y:
            ok += 1
            continue
        why = (
            "rust errors: " + b.stderr.split("\n")[0]
            if y and y[-1] != "errors 0"
            else ""
        )
        if not why:
            i = next(
                (k for k in range(min(len(x), len(y))) if x[k] != y[k]),
                min(len(x), len(y)),
            )
            why = f"outline at {i}: slang={x[i:i + 2]} rust={y[i:i + 2]}"
        fails.append((f, why))
    print(f"ok={ok} fail={len(fails)} slang_errors={slang_err} skipped={skip}")
    for f, why in fails[:60]:
        print(os.path.relpath(f, root), why[:300])
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
