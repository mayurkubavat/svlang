#!/usr/bin/env python3
"""Token-for-token parity gate for the Rust preprocessor (``sv-preprocessor``).

Runs both dumpers over every ``.sv`` file under ``ROOT/tests`` (an
``sv-tests`` checkout), skipping ``:should_fail`` tests, and reports files
whose preprocessed token streams differ. ``__FILE__`` paths are compared by
basename and split based-literal digits are merged.

Usage::

    cmake --build build --target svlang_pp_dump
    cargo build --release -p sv-preprocessor --example ppdump
    tools/gates/pp_parity.py ~/sv-tests [chapter-22]
"""

from __future__ import annotations

import glob
import os
import re
import subprocess
import sys
from typing import List

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import (  # noqa: E402
    REPO,
    is_sv_tests_negative,
    parse_sv_tests_header,
    sv_tests_args,
)

SLANG_PP = os.environ.get(
    "SLANG_PP", os.path.join(str(REPO), "build", "svlang_pp_dump")
)
RUST_PP = os.environ.get(
    "RUST_PP",
    os.path.join(str(REPO), "target", "release", "examples", "ppdump"),
)


def norm(txt: str) -> List[str]:
    """Normalize preprocessed token output for cross-engine comparison.

    Normalizes ``__FILE__`` string literals to their quoted basename and merges
    split based-literal digit tokens.

    Args:
        txt: Raw newline-separated token stream from a preprocessor dumper.

    Returns:
        Normalized list of token strings.

    """
    out: List[str] = []
    for t in txt.split("\n"):
        if (
            re.fullmatch(r'"[^"]*"', t)
            and "/" in t
            and t.rstrip('"').endswith((".sv", ".svh", ".v", ".vh"))
        ):
            t = '"' + os.path.basename(t[1:-1]) + '"'
        if (
            len(out) >= 2
            and re.fullmatch(r"'[sS]?[bBoOdDhH]", out[-2])
            and re.fullmatch(r"[0-9a-fA-FxXzZ?_]+", out[-1])
            and re.fullmatch(r"[0-9a-fA-FxXzZ?_]+", t)
        ):
            out[-1] += t
            continue
        out.append(t)
    return out


def main() -> int:
    """Run the preprocessor token-parity gate over an ``sv-tests`` checkout.

    Returns:
        ``0`` if all compared files match, ``1`` if any differ or time out.

    """
    if len(sys.argv) < 2:
        print("usage: pp_parity.py <sv-tests-root> [filter]", file=sys.stderr)
        return 2
    root = sys.argv[1]
    sel = sys.argv[2] if len(sys.argv) > 2 else ""
    ok = bad = skip = 0
    fails = []
    for f in sorted(glob.glob(root + "/tests/**/*.sv", recursive=True)):
        if sel and sel not in f:
            continue
        with open(f, encoding="utf-8", errors="replace") as fh:
            hdr = fh.read(4000)
        meta = parse_sv_tests_header(hdr)
        if ":should_fail" in hdr or is_sv_tests_negative(meta):
            skip += 1
            continue
        args = sv_tests_args(root, f, meta, include_uvm_pkg=False)
        try:
            a = subprocess.run(
                [SLANG_PP, *args],
                capture_output=True,
                text=True,
                timeout=20,
                errors="replace",
            )
            b = subprocess.run(
                [RUST_PP, *args],
                capture_output=True,
                text=True,
                timeout=20,
                errors="replace",
            )
        except subprocess.TimeoutExpired:
            fails.append((f, "timeout"))
            bad += 1
            continue
        if a.returncode != 0 and not a.stdout:
            skip += 1
            continue
        x, y = norm(a.stdout), norm(b.stdout)
        if x == y:
            ok += 1
        else:
            bad += 1
            i = next(
                (k for k in range(min(len(x), len(y))) if x[k] != y[k]),
                min(len(x), len(y)),
            )
            fails.append(
                (
                    f,
                    f"at {i}: slang={x[max(0, i - 2):i + 3]} "
                    f"ours={y[max(0, i - 2):i + 3]}",
                )
            )
    print(f"ok={ok} bad={bad} skipped={skip}")
    for f, why in fails[:40]:
        print(os.path.relpath(f, root), why[:300])
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
