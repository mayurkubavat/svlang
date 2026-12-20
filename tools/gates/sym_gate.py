#!/usr/bin/env python3
"""Symbol/type/value/hierarchy conformance gate for ``svlang check --symbols``.

Compares sorted ``<scope path> <kind> <name>`` lines from ``svlang check
--symbols`` against ``build/svlang_sym_dump`` across ``sv-tests``, ``--repo``,
or ``--files``.

Usage::

    tools/gates/sym_gate.py ~/sv-tests [--types] [--values] [--hier] [--show N]
    tools/gates/sym_gate.py --repo UVM_SRC [--show N]
    tools/gates/sym_gate.py --files [--single-unit] [options] FILE...
"""

from __future__ import annotations

import collections
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
from typing import List, Tuple

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import (  # noqa: E402
    REPO,
    find_svlang,
    is_sv_tests_negative,
    parse_sv_tests_header,
    sv_tests_args,
)

SVLANG = find_svlang()


def _default_symdump() -> str:
    """Return the default path to the reference ``svlang_sym_dump`` binary.

    Returns:
        Filesystem path to ``build/svlang_sym_dump``.

    """
    return os.path.join(str(REPO), "build", "svlang_sym_dump")


SYMDUMP = os.environ.get("SYM_DUMP", _default_symdump())

ANON = re.compile(r"([eus])\$\d+")

CACHED_SPECIALIZATIONS = {
    *(
        "uvm_pkg typedef " + n
        for n in (
            "uvm_default_driver_type",
            "uvm_default_sequence_type",
            "uvm_default_sequencer_param_type",
            "uvm_default_sequencer_type",
            "uvm_id_actions_array",
            "uvm_id_file_array",
            "uvm_id_verbosities_array",
        )
    ),
    "uvm_pkg.uvm_root.end_of_elaboration_phase variable adapter",
}


def normalize(line: str) -> str:
    """Normalize anonymous type counters and cached UVM typedef specializations.

    Args:
        line: Raw symbol dumper output line.

    Returns:
        Normalized symbol line string.

    """
    line = ANON.sub(r"\1$", line)
    head = line.split(" : ", 1)[0]
    return head if head in CACHED_SPECIALIZATIONS else line


def dump(cmd: List[str]) -> List[str]:
    """Run a symbol dumper and return sorted normalized symbol lines.

    Args:
        cmd: Subprocess command argv.

    Returns:
        Sorted list of normalized symbol lines.

    Raises:
        RuntimeError: If the dumper crashes or fails fatally.

    """
    r = subprocess.run(
        cmd, capture_output=True, text=True, errors="replace", timeout=300
    )
    if r.returncode < 0 or (r.returncode not in (0, 1) and not r.stdout):
        raise RuntimeError(
            f"{cmd[0]} failed with exit {r.returncode}: {r.stderr[:240]}"
        )
    return sorted(
        normalize(line)
        for line in r.stdout.splitlines()
        if line and not line.startswith("errors ")
    )


def compare(
    args: List[str],
    *,
    types: bool = False,
    values: bool = False,
    hier: bool = False,
    specs: bool = False,
) -> Tuple[List[str], List[str]]:
    """Compare native and oracle symbol dumps for one compilation.

    Args:
        args: Compiler flags and input file paths.
        types: Include type comparisons (``--types``).
        values: Include constant value comparisons (``--values``).
        hier: Include elaborated hierarchy comparisons (``--hier``).
        specs: Include specialization comparisons (``--specs``).

    Returns:
        Tuple of ``(extra_in_native, missing_from_native)`` symbol lists.

    """
    flag = (
        (["--types"] if types else [])
        + (["--values"] if values else [])
        + (["--hier"] if hier else [])
        + (["--specs"] if specs else [])
    )
    native = dump([SVLANG, "check", "--quiet", "--symbols", *flag, *args])
    slang = dump([SYMDUMP, *flag, *args])
    n, s = collections.Counter(native), collections.Counter(slang)
    return sorted((n - s).elements()), sorted((s - n).elements())


def _clause_sort_key(clause: str) -> Tuple[int, object]:
    """Return numeric-first sort key for clause labels.

    Args:
        clause: Clause identifier string.

    Returns:
        Sortable tuple placing numeric clauses first.

    """
    return (0, int(clause)) if clause.isdigit() else (1, clause)


def main() -> int:
    """CLI entry point for the symbol conformance gate.

    Returns:
        ``0`` when all compared files match, ``1`` on diffs or crash.

    """
    raw = list(sys.argv[1:])
    show = 0
    types = values = hier = specs = False
    mode_files = mode_repo = False
    forwarded: List[str] = []

    i = 0
    while i < len(raw):
        arg = raw[i]
        if arg == "--types":
            types = True
        elif arg == "--values":
            values = True
        elif arg == "--hier":
            hier = True
        elif arg == "--specs":
            specs = True
        elif arg == "--files":
            mode_files = True
        elif arg == "--repo":
            mode_repo = True
        elif arg == "--show":
            if i + 1 >= len(raw):
                print("FAIL: --show requires an integer value", file=sys.stderr)
                return 2
            show = int(raw[i + 1])
            i += 1
        elif arg.startswith("--show="):
            show = int(arg.split("=", 1)[1])
        else:
            forwarded.append(arg)
        i += 1

    try:
        if mode_files:
            extra, missing = compare(
                forwarded,
                types=types,
                values=values,
                hier=hier,
                specs=specs,
            )
            for line in extra:
                print("+ native", line)
            for line in missing:
                print("- native", line)
            print(f"extra {len(extra)} missing {len(missing)}")
            return 1 if extra or missing else 0

        cases: List[Tuple[str, str, List[str]]] = []
        repo_str = str(REPO)
        if mode_repo:
            if not forwarded:
                print("FAIL: --repo requires UVM_SRC path", file=sys.stderr)
                return 2
            uvm = forwarded[0]
            for f in sorted(
                glob.glob(
                    os.path.join(repo_str, "testdata/**/*.sv*"), recursive=True
                )
                + glob.glob(
                    os.path.join(repo_str, "python/**/*.sv*"), recursive=True
                )
            ):
                rel = os.path.relpath(f, repo_str)
                cases.append(
                    (
                        rel,
                        rel.split("/")[0],
                        [
                            "+incdir+" + uvm,
                            "+incdir+" + os.path.join(repo_str, "testdata/common"),
                            "+incdir+" + os.path.dirname(f),
                            f,
                        ],
                    )
                )
        else:
            if not forwarded:
                print(
                    "usage: sym_gate.py <sv-tests-root> [filter]",
                    file=sys.stderr,
                )
                return 2
            root = forwarded[0]
            sel = forwarded[1] if len(forwarded) > 1 else ""
            uvm_src = os.environ.get("UVM_SRC")
            for f in sorted(
                glob.glob(
                    os.path.join(root, "tests", "**", "*.sv"), recursive=True
                )
            ):
                with open(f, encoding="utf-8", errors="replace") as fh:
                    h = fh.read()
                meta = parse_sv_tests_header(h)
                if (
                    sel in f
                    and ":should_fail" not in h
                    and not is_sv_tests_negative(meta)
                ):
                    rel = os.path.relpath(f, os.path.join(root, "tests"))
                    top = rel.split("/")[0]
                    clause = (
                        top.split("-")[1] if top.startswith("chapter-") else top
                    )
                    cases.append(
                        (
                            rel,
                            clause,
                            sv_tests_args(
                                root,
                                f,
                                meta,
                                uvm_src=uvm_src,
                                include_uvm_pkg=True,
                                raw_text=h,
                            ),
                        )
                    )

        workers = int(
            os.environ.get("GATE_JOBS", min(4, os.cpu_count() or 4))
        )
        with concurrent.futures.ThreadPoolExecutor(workers) as pool:
            rows = list(
                pool.map(
                    lambda c: (
                        c[0],
                        c[1],
                        compare(
                            c[2],
                            types=types,
                            values=values,
                            hier=hier,
                            specs=specs,
                        ),
                    ),
                    cases,
                )
            )
    except (OSError, RuntimeError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1

    per: dict = collections.defaultdict(collections.Counter)
    lines: collections.Counter = collections.Counter()
    bad = []
    for rel, clause, (extra, missing) in rows:
        ok = not extra and not missing
        per[clause]["files"] += 1
        per[clause]["ok"] += ok
        if not ok:
            bad.append((rel, extra, missing))
            for line in extra:
                tail = line.split(" ", 1)[1] if " " in line else line
                lines["+ " + tail] += 1
            for line in missing:
                tail = line.split(" ", 1)[1] if " " in line else line
                lines["- " + tail] += 1
    tot: collections.Counter = collections.Counter()
    for c in sorted(per, key=_clause_sort_key):
        tot.update(per[c])
        print(f'{c:<12} {per[c]["ok"]:>5}/{per[c]["files"]}')
    print(f'{"total":<12} {tot["ok"]:>5}/{tot["files"]}')
    for line, n in lines.most_common(25):
        print(f"{n:>5} {line}")
    for rel, extra, missing in bad[:show]:
        print("FILE", rel)
        for line in extra:
            print("  + native", line)
        for line in missing:
            print("  - native", line)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
