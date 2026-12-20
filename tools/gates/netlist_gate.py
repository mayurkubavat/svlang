#!/usr/bin/env python3
"""RTL netlist lowering gate (``svlang check --netlist``) over ``testdata/netlist/``.

Verifies:
1. Every valid RTL testcase lowers cleanly (``exit 0``, ``errors 0``, non-empty
   ``netlist <top>``) and emits byte-for-byte deterministic output across
   repeated invocations.
2. CLI flags (``-G name=value``, ``--blast-memories <N>``,
   ``--allow-four-state-ops``, ``--skip-initial-checks``,
   ``--isunknown-is-false``, ``--tristate-checks``) work end-to-end.
3. Every fail-closed testcase exits with status 1 and the expected diagnostic
   without emitting a broken netlist.

Usage::

    cargo build --release -p svlang-cli
    python3 tools/gates/netlist_gate.py
"""

from __future__ import annotations

import os
import subprocess
import sys

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import REPO, find_svlang  # noqa: E402

NETLIST_DIR = os.path.join(str(REPO), "testdata", "netlist")

EXPECTED_FAIL = {
    "clock_typo.sv": "undeclared",
    "comb_loop.sv": "combinational loop",
    "comb_loop_bits.sv": "combinational loop",
    "initial_assert_false.sv": "immediate assertion in initial block is false",
    "initial_signal_check.sv": (
        "immediate assertion on a non-constant value inside initial block"
    ),
    "isunknown.sv": "$isunknown",
    "net_two_drivers.sv": "has more than one driver",
    "overlap_drivers.sv": "overlapping drivers",
    "reset_typo.sv": "undeclared",
    "reversed_select.sv": "part-select [0:3] is reversed",
    "unknown_module.sv": "unknown module 'not_defined'",
    "unknown_param.sv": (
        "parameter 'Depth' does not exist in 'unknown_param_leaf'"
    ),
    "unknown_port.sv": (
        "port 'enable' does not exist in 'unknown_port_leaf'"
    ),
    "var_mixed_assigns.sv": (
        "cannot mix continuous and procedural assignments to variable 'v'"
    ),
    "var_two_assigns.sv": (
        "cannot have multiple continuous assignments to variable 'v'"
    ),
}


def run_svlang(
    svlang_bin: str, extra_args: list[str]
) -> subprocess.CompletedProcess[str]:
    """Run ``svlang check --netlist`` with ``extra_args``.

    Args:
        svlang_bin: Path to the ``svlang`` executable.
        extra_args: CLI flags and input paths appended after ``--netlist``.

    Returns:
        Completed subprocess result capturing stdout and stderr.

    """
    return subprocess.run(
        [svlang_bin, "check", "--netlist", *extra_args],
        cwd=str(REPO),
        capture_output=True,
        text=True,
        errors="replace",
        timeout=60,
    )


def main() -> int:
    """Execute the full ``testdata/netlist/`` determinism and flag gate.

    Returns:
        ``0`` when all testcases pass, ``1`` on any failure, ``2`` if empty.

    """
    svlang_bin = find_svlang(build_if_missing=True)
    sv_files = sorted(f for f in os.listdir(NETLIST_DIR) if f.endswith(".sv"))
    if not sv_files:
        print("error: no .sv files found in testdata/netlist", file=sys.stderr)
        return 2

    passed = 0
    failures: list[str] = []

    for fname in sv_files:
        fpath = os.path.join(NETLIST_DIR, fname)
        if fname in EXPECTED_FAIL:
            needle = EXPECTED_FAIL[fname]
            r = run_svlang(svlang_bin, [fpath])
            if r.returncode != 1:
                failures.append(
                    f"{fname}: expected exit 1, got {r.returncode}\n"
                    f"{r.stdout}{r.stderr}"
                )
                continue
            if "\nnetlist " in ("\n" + r.stdout):
                failures.append(
                    f"{fname}: fail-closed testcase unexpectedly emitted a "
                    "netlist"
                )
                continue
            if needle not in r.stdout and needle not in r.stderr:
                failures.append(
                    f"{fname}: missing expected diagnostic {needle!r} in:\n"
                    f"{r.stdout}{r.stderr}"
                )
                continue
            passed += 1
        else:
            r1 = run_svlang(svlang_bin, [fpath])
            r2 = run_svlang(svlang_bin, [fpath])
            if r1.returncode != 0:
                failures.append(
                    f"{fname}: expected exit 0, got {r1.returncode}\n"
                    f"{r1.stdout}{r1.stderr}"
                )
                continue
            if not r1.stdout.startswith("netlist ") or "errors 0" not in r1.stdout:
                failures.append(
                    f"{fname}: malformed netlist dump output:\n{r1.stdout}"
                )
                continue
            if r1.stdout != r2.stdout:
                failures.append(
                    f"{fname}: non-deterministic netlist dump across "
                    "consecutive runs"
                )
                continue
            passed += 1

    flag_checks = [
        (
            "counter_ok.sv (-G W=6)",
            ["-G", "W=6", os.path.join(NETLIST_DIR, "counter_ok.sv")],
            lambda r: r.returncode == 0 and "output cnt : u6.4" in r.stdout,
            "expected u6.4 output",
        ),
        (
            "fifo.sv (--blast-memories 16)",
            [
                "--blast-memories",
                "16",
                os.path.join(NETLIST_DIR, "fifo.sv"),
            ],
            lambda r: (
                r.returncode == 0
                and "\nmemory " not in r.stdout
                and "sync_fifo.mem[0]" in r.stdout
            ),
            "expected blasted mem[0..3] states",
        ),
        (
            "isunknown.sv (--allow-four-state-ops)",
            [
                "--allow-four-state-ops",
                os.path.join(NETLIST_DIR, "isunknown.sv"),
            ],
            lambda r: r.returncode == 0 and "isunknown(" in r.stdout,
            "expected isunknown op",
        ),
        (
            "initial_signal_check.sv (--skip-initial-checks)",
            [
                "--skip-initial-checks",
                os.path.join(NETLIST_DIR, "initial_signal_check.sv"),
            ],
            lambda r: (
                r.returncode == 0
                and "state s0 initial_signal_check.q" in r.stdout
            ),
            "expected a netlist",
        ),
        (
            "isunknown.sv (--isunknown-is-false)",
            [
                "--isunknown-is-false",
                os.path.join(NETLIST_DIR, "isunknown.sv"),
            ],
            lambda r: (
                r.returncode == 0
                and "isunknown(" not in r.stdout
                and r.stdout.startswith("netlist ")
            ),
            "expected a netlist without isunknown",
        ),
        (
            "inout_bus.sv (--tristate-checks)",
            [
                "--tristate-checks",
                os.path.join(NETLIST_DIR, "inout_bus.sv"),
            ],
            lambda r: (
                r.returncode == 0
                and "inout_bus.pad_io._tri_contention" in r.stdout
            ),
            "expected _tri_contention check",
        ),
    ]
    for label, cli_args, check_fn, desc in flag_checks:
        res = run_svlang(svlang_bin, cli_args)
        if not check_fn(res):
            failures.append(
                f"{label}: {desc}, got rc={res.returncode}:\n{res.stdout}"
            )
        else:
            passed += 1

    for msg in failures:
        print(f"FAIL: {msg}")
    print(f"netlist_gate: passed={passed} failed={len(failures)}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
