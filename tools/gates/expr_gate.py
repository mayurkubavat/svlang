#!/usr/bin/env python3
"""Expression-type conformance gate for ``svlang lint --exprs``.

Compares expression types emitted by ``svlang lint --exprs`` against the
reference dumper (``tools/oracles/exprdump.cpp``). Lines are keyed by
``(file, line, column, expression kind)``.

Usage::

    tools/gates/expr_gate.py [--show N] --repo UVM_SRC | --dir DIR | -- ARGS...
"""

from __future__ import annotations

import collections
import concurrent.futures
import glob
import os
import subprocess
import sys
import tempfile
from typing import Dict, List, Optional, Set, Tuple

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import REPO, find_svlang  # noqa: E402

EXPRDUMP = os.environ.get(
    "EXPRDUMP", os.path.join(str(REPO), "build", "svlang_exprdump")
)
SVLANG = find_svlang()


def dump(
    cmd: List[str], env: Optional[Dict[str, str]] = None
) -> Dict[Tuple[str, str], Set[Tuple[str, str, str, str]]]:
    """Run an expression-type dumper and index results by ``(loc, kind)``.

    Args:
        cmd: Subprocess command argv.
        env: Optional environment dictionary.

    Returns:
        Mapping from ``(loc, kind)`` to set of ``(bits, signed, four_state, ty)``.

    Raises:
        RuntimeError: If the dumper crashes or exits with a fatal error code.

    """
    out: Dict[Tuple[str, str], Set[Tuple[str, str, str, str]]] = (
        collections.defaultdict(set)
    )
    r = subprocess.run(
        cmd, capture_output=True, text=True, errors="replace", env=env
    )
    if r.returncode < 0 or (r.returncode not in (0, 1) and not r.stdout):
        raise RuntimeError(
            f"{cmd[0]} failed with exit {r.returncode}: {r.stderr[:240]}"
        )
    for line in r.stdout.splitlines():
        parts = line.split(" ", 5)
        if len(parts) < 6:
            continue
        loc, kind, bits, s, four, ty = parts
        out[(loc, kind)].add((bits, s, four, ty))
    return out


def compare(
    ref: Dict[Tuple[str, str], Set[Tuple[str, str, str, str]]],
    got: Dict[Tuple[str, str], Set[Tuple[str, str, str, str]]],
) -> Tuple[int, list, list, list]:
    """Compare reference and native expression-type tables.

    Args:
        ref: Expression map from the reference dumper.
        got: Expression map from ``svlang lint --exprs``.

    Returns:
        Tuple of ``(matched_count, wrong_list, missing_keys, extra_keys)``.

    """
    ok = 0
    wrong = []
    for k, ts in ref.items():
        if k in got:
            bad = [t for t in got[k] if t not in ts]
            if bad:
                wrong.append((k, ts, bad[0]))
            else:
                ok += 1
    return (
        ok,
        wrong,
        [k for k in ref if k not in got],
        [k for k in got if k not in ref],
    )


def cases(argv: List[str]) -> list:
    """Resolve CLI mode arguments into a list of compilation cases.

    Args:
        argv: Remaining CLI arguments after gate options are stripped.

    Returns:
        List of ``(label, args, nat_flags, ref_flags, env)`` tuples.

    """
    repo_str = str(REPO)
    if argv[:1] == ["--repo"]:
        uvm = argv[1]
        files = sorted(
            glob.glob(os.path.join(repo_str, "testdata/**/*.sv*"), recursive=True)
            + glob.glob(
                os.path.join(repo_str, "python/**/*.sv*"), recursive=True
            )
        )
        return [
            (
                os.path.relpath(f, repo_str),
                [
                    "+incdir+" + uvm,
                    "+incdir+" + os.path.join(repo_str, "testdata/common"),
                    "+incdir+" + os.path.dirname(f),
                    f,
                ],
                [],
                [],
                None,
            )
            for f in files
        ]
    if argv[:1] == ["--dir"]:
        files = sorted(
            glob.glob(os.path.join(argv[1], "**/*.sv"), recursive=True)
        )
        return [
            (
                os.path.relpath(f, argv[1]),
                ["+incdir+" + os.path.dirname(f), f],
                [],
                [],
                None,
            )
            for f in files
        ]
    if argv[:1] == ["--corpus"]:
        sys.path.insert(0, os.path.join(repo_str, "references", "corpus-tools"))
        import corpus  # noqa: E402

        man = corpus.load()
        out = []
        for b in [b for b in man["builds"] if b["name"] in argv[1:]]:
            args, env = corpus.build(b, man)
            nat = corpus.tool_args(b, "native", man)
            sl = corpus.tool_args(b, "slang", man)
            unit = ["--single-unit"] if "--single-unit" in sl else []
            out.append(
                (b["name"], args, [*nat, *unit], sl, {**os.environ, **env})
            )
        return out
    return [("args", argv[1:] if argv[:1] == ["--"] else argv, [], [], None)]


def run(case: tuple) -> tuple:
    """Execute both dumpers on one compilation case and return the diff.

    Args:
        case: Tuple of ``(label, args, nat_flags, ref_flags, env)``.

    Returns:
        Tuple of ``(label, compare_result)``.

    """
    label, args, nat, sl, env = case
    with tempfile.TemporaryDirectory() as tmp:
        sargs = args
        if sl or env:
            sys.path.insert(
                0, os.path.join(str(REPO), "references", "corpus-tools")
            )
            from corpus_gate import sv_only  # noqa: E402

            sargs = sv_only(args, tmp, env)
        ref = dump([EXPRDUMP, *sl, *sargs], env)
    got = dump([SVLANG, "lint", "--exprs", *nat, *args], env)
    return label, compare(ref, got)


def main() -> int:
    """CLI entry point for the expression-type conformance gate.

    Returns:
        ``0`` on full match within budget, ``1`` on mismatch or crash.

    """
    argv = list(sys.argv[1:])
    show = 20
    env_max = os.environ.get("EXPR_MAX_MISSING")
    max_missing: Optional[int] = int(env_max) if env_max else None
    while argv and (
        argv[0] == "--show"
        or argv[0].startswith("--show=")
        or argv[0] == "--max-missing"
        or argv[0].startswith("--max-missing=")
    ):
        arg = argv.pop(0)
        if arg == "--show":
            if not argv:
                print("FAIL: --show requires an integer value", file=sys.stderr)
                return 2
            show = int(argv.pop(0))
        elif arg.startswith("--show="):
            show = int(arg.split("=", 1)[1])
        elif arg == "--max-missing":
            if not argv:
                print(
                    "FAIL: --max-missing requires an integer value",
                    file=sys.stderr,
                )
                return 2
            max_missing = int(argv.pop(0))
        else:
            max_missing = int(arg.split("=", 1)[1])

    todo = cases(argv)
    workers = int(os.environ.get("GATE_JOBS", min(4, os.cpu_count() or 4)))
    try:
        with concurrent.futures.ThreadPoolExecutor(workers) as pool:
            results = list(pool.map(run, todo))
    except (OSError, RuntimeError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1

    ok = nwrong = nmiss = nextra = 0
    pattern: collections.Counter = collections.Counter()
    sample: Dict[Tuple[str, str, str], str] = {}
    for label, (o, wrong, miss, extra) in results:
        ok += o
        nwrong += len(wrong)
        nmiss += len(miss)
        nextra += len(extra)
        for k, ts, ours in wrong:
            ref_t = sorted(ts)[0]
            key = (k[1], " ".join(ref_t), " ".join(ours))
            pattern[key] += 1
            sample.setdefault(key, f"{label}: {k[0]}")
    if "--kinds" in os.environ.get("EXPR_GATE", ""):
        mk = collections.Counter(k[1] for _, r in results for k in r[2])
        ek = collections.Counter(k[1] for _, r in results for k in r[3])
        print("missing by kind:", mk.most_common(12))
        print("extra by kind:", ek.most_common(12))
        for side, i in (("missing", 2), ("extra", 3)):
            seen: collections.Counter = collections.Counter()
            for label, r in results:
                for k in r[i]:
                    if seen[k[1]] < 3:
                        seen[k[1]] += 1
                        print(f"  {side} {k[1]} {label}: {k[0]}")
    for key, n in pattern.most_common(show):
        print(
            f'{n:6} {key[0]}: slang "{key[1]}" typer "{key[2]}"  '
            f"e.g. {sample[key]}"
        )
    print(
        f"compiles={len(todo)} matched={ok} wrong={nwrong} "
        f"missing={nmiss} extra={nextra}"
    )
    if max_missing is not None and nmiss > max_missing:
        print(
            f"FAIL: missing expressions {nmiss} exceed budget {max_missing}"
        )
        return 1
    return 1 if nwrong else 0


if __name__ == "__main__":
    sys.exit(main())
