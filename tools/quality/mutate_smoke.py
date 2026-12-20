#!/usr/bin/env python3
"""Robustness smoke test: ``svlang`` must never crash or hang on damaged text.

Mutates seed ``.sv``/``.v``/``.svh`` files using a seeded generator and runs
``svlang check`` and ``svlang netlist`` on each mutant. Any non-clean exit
(panic, signal, or timeout) is recorded and saved under ``--keep``.

Usage::

    tools/quality/mutate_smoke.py <seed dir>... [--mutants N] [--jobs N]
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import os
import random
import subprocess
import sys
import tempfile
from typing import List, Tuple, Union

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.dirname(HERE)
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import find_svlang  # noqa: E402

PIECES = [
    "(",
    ")",
    "[",
    "]",
    "{",
    "}",
    ";",
    ",",
    "#",
    "@",
    "'",
    '"',
    "`",
    "::",
    "begin",
    "end",
    "endmodule",
    "module",
    "class",
    "function",
    "generate",
    "case",
    "property",
    "`define X",
    "`ifdef X",
    "`endif",
    "/*",
    "*/",
    "//",
    "\\",
    "'{",
    "<=",
    "|->",
    "##",
    "\n",
    "\x00",
    "é",
]


def mutate(text: str, rng: random.Random) -> str:
    """Return one randomly damaged copy of ``text``.

    Args:
        text: Original SystemVerilog source text.
        rng: Seeded random generator.

    Returns:
        Mutated source text.

    """
    n = len(text)
    if n < 4:
        return text + rng.choice(PIECES)
    a = rng.randrange(n)
    b = min(n, a + rng.choice([1, 1, 2, 5, 20, 200]))
    kind = rng.randrange(6)
    if kind == 0:
        return text[:a] + text[b:]
    if kind == 1:
        return text[:a]
    if kind == 2:
        return text[:b] + text[a:b] + text[b:]
    if kind == 3:
        c = rng.randrange(n)
        d = min(n, c + (b - a))
        if c < a:
            a, b, c, d = c, d, a, b
        if b > c:
            return text[:a] + text[b:]
        return text[:a] + text[c:d] + text[b:c] + text[a:b] + text[d:]
    if kind == 4:
        return text[:a] + rng.choice(PIECES) + text[b:]
    return text[:a] + rng.choice(PIECES) + text[a:]


def seeds(dirs: List[str]) -> List[str]:
    """Collect sorted ``.sv``, ``.v``, and ``.svh`` seed files under ``dirs``.

    Args:
        dirs: Root directories to walk recursively.

    Returns:
        Sorted list of seed file paths.

    """
    out = []
    for d in dirs:
        for directory, _, files in os.walk(d):
            for name in sorted(files):
                if name.endswith((".sv", ".v", ".svh")):
                    out.append(os.path.join(directory, name))
    return sorted(out)


def run_seed(
    job: Tuple[str, str, int, int, int, str],
) -> List[Tuple[str, Union[int, str], str, str, str, str]]:
    """Mutate one seed file and run ``svlang check`` and ``svlang netlist``.

    Args:
        job: Tuple of ``(path, binary, mutants, base_seed, timeout, keep)``.

    Returns:
        List of crash/hang failure tuples for this seed.

    """
    path, binary, mutants, base_seed, timeout, keep = job
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    if len(text) > 200_000:
        return []
    rng = random.Random(f"{base_seed}:{os.path.basename(path)}")
    failures: List[Tuple[str, Union[int, str], str, str, str, str]] = []
    with tempfile.TemporaryDirectory(prefix="svlang-mutate-") as tmp:
        for k in range(mutants):
            damaged = mutate(text, rng)
            if rng.random() < 0.5:
                damaged = mutate(damaged, rng)
            case = os.path.join(tmp, f"m{k}.sv")
            with open(case, "w", encoding="utf-8") as f:
                f.write(damaged)
            for command in ("check", "netlist"):
                try:
                    p = subprocess.run(
                        [binary, command, case],
                        capture_output=True,
                        timeout=timeout,
                    )
                    code: Union[int, str] = p.returncode
                    err = p.stderr.decode(errors="replace")
                except subprocess.TimeoutExpired:
                    code, err = "timeout", ""
                if code in (0, 1, 2):
                    continue
                digest = hashlib.sha1(damaged.encode()).hexdigest()[:12]
                saved = os.path.join(keep, f"{digest}.sv")
                os.makedirs(keep, exist_ok=True)
                with open(saved, "w", encoding="utf-8") as f:
                    f.write(damaged)
                where = next(
                    (
                        line
                        for line in err.splitlines()
                        if "panicked at" in line
                    ),
                    "",
                )
                detail = next(
                    (
                        line
                        for line in err.splitlines()[1:]
                        if line.strip() and "panicked at" not in line
                    ),
                    "",
                )
                failures.append(
                    (
                        command,
                        code,
                        where.strip(),
                        detail.strip()[:160],
                        saved,
                        path,
                    )
                )
                break
    return failures


def main() -> None:
    """CLI entry point for the mutation fuzzing smoke test."""
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("dirs", nargs="+", help="directories of seed files")
    ap.add_argument(
        "--mutants", type=int, default=4, help="damaged copies per seed file"
    )
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--timeout", type=int, default=30, help="seconds per run")
    ap.add_argument(
        "--keep",
        default=os.path.join(
            tempfile.gettempdir(), "svlang-mutate-failures"
        ),
        help="where failing inputs are saved",
    )
    opts = ap.parse_args()
    binary = find_svlang()
    if not os.path.exists(binary):
        sys.exit(
            f"no svlang binary at {binary}: "
            "cargo build --release -p svlang-cli, or set SVLANG"
        )
    files = seeds(opts.dirs)
    jobs = [
        (f, binary, opts.mutants, opts.seed, opts.timeout, opts.keep)
        for f in files
    ]
    with concurrent.futures.ThreadPoolExecutor(opts.jobs) as pool:
        failures = [f for result in pool.map(run_seed, jobs) for f in result]
    by_place: dict = {}
    for command, code, where, detail, saved, path in failures:
        by_place.setdefault((where or f"exit {code}", detail), []).append(
            (command, saved, path)
        )
    print(
        f"{len(files)} seed files, {len(files) * opts.mutants} damaged "
        f"inputs, 2 commands each: {len(failures)} failing inputs at "
        f"{len(by_place)} places"
    )
    ordered = sorted(by_place.items(), key=lambda kv: -len(kv[1]))
    for (where, detail), case_list in ordered:
        command, saved, path = case_list[0]
        print(
            f"\n{len(case_list)}x  {where}\n    {detail}\n"
            f"    reproduce: {binary} {command} {saved}\n    from: {path}"
        )
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
