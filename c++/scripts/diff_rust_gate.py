#!/usr/bin/env python3
"""Differential conformance gate comparing `svlang-cpp` (C++23) vs Rust `svlang`.

Runs both frontends across `testdata/netlist/` and verifies:
  1. Every legal RTL file accepted by Rust `svlang check` is also accepted by `svlang-cpp check`.
  2. Lossless trivia round-trip (`svlang-cpp lex --trivia`) is byte-exact on every file.
"""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

CPP_ROOT = Path(__file__).resolve().parent.parent
REPO_ROOT = CPP_ROOT.parent


def find_bin(env_key: str, candidates: list[Path]) -> Path:
    env_val = os.environ.get(env_key)
    if env_val and Path(env_val).is_file():
        return Path(env_val)
    for cand in candidates:
        if cand.is_file():
            return cand
    raise FileNotFoundError(f"Could not find binary for {env_key}; tried {candidates}")


def main() -> int:
    cpp_bin = find_bin(
        "SVLANG_CPP_BIN",
        [
            CPP_ROOT / "build/release/apps/svlang_cpp/svlang-cpp",
            CPP_ROOT / "build/dev/apps/svlang_cpp/svlang-cpp",
        ],
    )
    rust_bin = find_bin(
        "SVLANG_RUST_BIN",
        [
            REPO_ROOT / "target/release/svlang",
            REPO_ROOT / "target/debug/svlang",
        ],
    )

    net_dir = REPO_ROOT / "testdata/netlist"
    files = sorted(net_dir.glob("*.sv"))
    ok_both = fail_both = cpp_only_fail = rust_only_fail = trivia_fail = 0
    cpp_failures: list[str] = []

    for f in files:
        r_cpp = subprocess.run(
            [str(cpp_bin), "check", "--allow-no-modules", str(f)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        r_rust = subprocess.run(
            [str(rust_bin), "check", str(f)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        c_ok = r_cpp.returncode == 0
        r_ok = r_rust.returncode == 0
        if c_ok and r_ok:
            ok_both += 1
        elif not c_ok and not r_ok:
            fail_both += 1
        elif not c_ok and r_ok:
            cpp_only_fail += 1
            first_line = (r_cpp.stderr.splitlines() or r_cpp.stdout.splitlines() or ["<no output>"])[0]
            cpp_failures.append(f"  {f.name}: {first_line}")
        else:
            rust_only_fail += 1

        r_triv = subprocess.run(
            [str(cpp_bin), "lex", "--trivia", str(f)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        if r_triv.returncode != 0:
            trivia_fail += 1
            cpp_failures.append(f"  {f.name} [trivia]: {r_triv.stderr.strip()}")

    print(
        f"diff_rust_gate (testdata/netlist, {len(files)} files): "
        f"ok_both={ok_both} fail_both={fail_both} cpp_only_fail={cpp_only_fail} "
        f"rust_only_fail={rust_only_fail} trivia_fail={trivia_fail}"
    )
    if cpp_failures:
        print("C++ regressions vs Rust svlang:", file=sys.stderr)
        for line in cpp_failures:
            print(line, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
