#!/usr/bin/env python3
"""Differential conformance gate comparing `svlang-cpp` (C++23) vs Rust `svlang`.

Runs both frontends across:
  1. `testdata/netlist/*.sv` — every legal RTL file accepted by Rust `svlang check`
     must also be accepted by `svlang-cpp check`, with byte-exact trivia round-trip.
  2. `testdata/conformance/{lrm,ieee1800_2023/positive}/*.sv` — checked against the
     exact known-gap ratchet manifest `testdata/conformance/ieee1800_2023/known_gaps.json`
     so any new regression fails immediately and newly fixed gaps prompt tightening.
  3. `testdata/conformance/ieee1800_2023/negative/*.sv` —
     every negative conformance suite must be rejected by both frontends.
"""

from __future__ import annotations

import json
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


def run_netlist_suite(cpp_bin: Path, rust_bin: Path) -> int:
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
        print("C++ regressions vs Rust svlang (netlist):", file=sys.stderr)
        for line in cpp_failures:
            print(line, file=sys.stderr)
        return 1
    return 0


def run_conformance_suite(cpp_bin: Path, rust_bin: Path) -> int:
    conf_dir = REPO_ROOT / "testdata/conformance"
    manifest_path = conf_dir / "ieee1800_2023/known_gaps.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    cpp_known = set(manifest.get("cpp_positive_known_gaps", {}).keys())
    rust_known = set(manifest.get("rust_positive_known_gaps", []))

    pos_files = sorted((conf_dir / "lrm").glob("*.sv")) + sorted(
        (conf_dir / "ieee1800_2023/positive").glob("*.sv")
    )

    ok_both = known_cpp_gaps = regressions = trivia_fail = stale_gaps = 0
    errors: list[str] = []

    for f in pos_files:
        rel = f.relative_to(conf_dir).as_posix()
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

        if not r_ok and rel not in rust_known:
            regressions += 1
            first_line = (r_rust.stderr.splitlines() or r_rust.stdout.splitlines() or ["<no output>"])[0]
            errors.append(f"  [RUST] {rel}: {first_line}")

        if c_ok:
            if rel in cpp_known:
                stale_gaps += 1
                errors.append(
                    f"  [RATCHET] {rel}: now passes svlang-cpp — remove it from known_gaps.json"
                )
            elif r_ok:
                ok_both += 1
        else:
            if rel in cpp_known:
                known_cpp_gaps += 1
            else:
                regressions += 1
                first_line = (
                    r_cpp.stderr.splitlines() or r_cpp.stdout.splitlines() or ["<no output>"]
                )[0]
                errors.append(f"  [C++] {rel}: {first_line}")

        r_triv = subprocess.run(
            [str(cpp_bin), "lex", "--trivia", str(f)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        if r_triv.returncode != 0:
            trivia_fail += 1
            errors.append(f"  [TRIVIA] {rel}: {r_triv.stderr.strip()}")

    # Negative conformance checks required on both frontends (all 5/5 suites).
    neg_files = sorted((conf_dir / "ieee1800_2023/negative").glob("*.sv"))
    if not neg_files:
        regressions += 1
        errors.append("  [NEG] no negative conformance files found")
    for neg_file in neg_files:
        for label, cmd in [
            ("C++", [str(cpp_bin), "check", "--allow-no-modules", str(neg_file)]),
            ("RUST", [str(rust_bin), "check", str(neg_file)]),
        ]:
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
            if res.returncode == 0:
                regressions += 1
                errors.append(f"  [{label}] {neg_file.name}: expected rejection, got exit 0")

    print(
        f"diff_rust_gate (testdata/conformance, {len(pos_files)} positive + {len(neg_files)} shared negative): "
        f"ok_both={ok_both} known_cpp_gaps={known_cpp_gaps} stale_gaps={stale_gaps} "
        f"regressions={regressions} trivia_fail={trivia_fail}"
    )
    if errors:
        print("Conformance gate issues:", file=sys.stderr)
        for line in errors:
            print(line, file=sys.stderr)
        return 1
    return 0


def main() -> int:
    cpp_bin = find_bin(
        "SVLANG_CPP_BIN",
        [
            CPP_ROOT / "build/release/apps/cli/svlang-cpp",
            CPP_ROOT / "build/dev/apps/cli/svlang-cpp",
        ],
    )
    rust_bin = find_bin(
        "SVLANG_RUST_BIN",
        [
            REPO_ROOT / "target/release/svlang",
            REPO_ROOT / "target/debug/svlang",
        ],
    )

    rc = run_netlist_suite(cpp_bin, rust_bin)
    rc |= run_conformance_suite(cpp_bin, rust_bin)
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
