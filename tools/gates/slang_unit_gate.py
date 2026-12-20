#!/usr/bin/env python3
"""Semantic-check gate for ``svlang check`` on reference AST unit tests.

Extracts inline SystemVerilog test cases from reference AST unit test sources
and compares accept/reject verdicts between ``svlang check`` and the reference
compiler oracle.

Usage::

    tools/gates/slang_unit_gate.py [--list=gap|false|hang] [Assertion Cover ...]
"""

from __future__ import annotations

import collections
import concurrent.futures
import glob
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from typing import Iterator, List, Tuple, Union

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import REPO, find_svlang, limit_child  # noqa: E402


def _default_bin(env_key: str, candidates: List[Tuple[str, ...]]) -> str:
    """Resolve an executable path from ``env_key`` or repository candidates.

    Args:
        env_key: Environment variable override name.
        candidates: Candidate relative path tuples inside ``REPO``.

    Returns:
        Resolved executable path string.

    """
    if env_key in os.environ:
        return os.environ[env_key]
    for rel in candidates:
        p = os.path.join(str(REPO), *rel)
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return os.path.join(str(REPO), *candidates[0])


SLANG_CHECK = _default_bin(
    "SLANG_COMPILE_CHECK", [("build", "svlang_compile_check")]
)
SVLANG = find_svlang()


def _default_tests() -> str:
    """Return the default path to extracted reference AST unit test sources.

    Returns:
        Absolute filesystem path to the AST unit test directory.

    """
    return os.path.join(
        str(REPO), "build", "_deps", "slang-src", "tests", "unittests", "ast"
    )


TESTS = os.environ.get("SLANG_TESTS", _default_tests())

CASE = re.compile(r'TEST_CASE\("((?:[^"\\]|\\.)*)"')
TEXT = re.compile(r'fromText\(R"\((.*?)\)"', re.S)


def cases(path: str) -> Iterator[Tuple[str, List[str], bool]]:
    """Extract inline SystemVerilog test cases from one C++ test file.

    Args:
        path: Path to a ``*Tests.cpp`` unit test source file.

    Yields:
        Tuples of ``(test_name, source_texts, is_2023)``.

    """
    with open(path, encoding="utf-8", errors="replace") as fh:
        src = fh.read()
    starts = [(m.start(), m.group(1)) for m in CASE.finditer(src)]
    for i, (at, name) in enumerate(starts):
        end = starts[i + 1][0] if i + 1 < len(starts) else len(src)
        body = src[at:end]
        texts = TEXT.findall(body)
        if not texts or re.search(r"fromFile", body):
            continue
        is_2023 = bool(re.search(r"v1800_2023", body))
        if re.search(r"Options|Bag\b", body) and not is_2023:
            continue
        decl_pat = (
            r"\b(module|package|interface|program|class|checker|"
            r"primitive|config)\b"
        )
        if not any(re.search(decl_pat, t) for t in texts):
            continue
        yield name, texts, is_2023


MAX_RSS_KB = int(os.environ.get("GATE_MAX_RSS_MB", "1536")) * 1024


def _pgid_rss_kb(pgid: int) -> int:
    """Return total resident set size in KiB for process group ``pgid``.

    Args:
        pgid: OS process group ID.

    Returns:
        Summed RSS in KiB, or ``0`` if querying ``ps`` fails.

    """
    try:
        r = subprocess.run(
            ["ps", "-o", "rss=", "-g", str(pgid)],
            capture_output=True,
            text=True,
            timeout=2,
        )
        return sum(int(x) for x in r.stdout.split() if x.isdigit())
    except Exception:
        return 0


def run_bounded(cmd: List[str], timeout: int = 20) -> Union[int, str]:
    """Run ``cmd`` in its own process group with timeout and RSS bounds.

    Args:
        cmd: Subprocess command argv.
        timeout: Maximum wall-clock seconds before killing the group.

    Returns:
        Integer exit code, ``"hang"``, or ``"oom"``.

    """
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
        preexec_fn=limit_child(4.0),
    )
    deadline = time.monotonic() + timeout
    try:
        while True:
            rc = proc.poll()
            if rc is not None:
                return rc
            if time.monotonic() >= deadline:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                proc.wait()
                return "hang"
            if _pgid_rss_kb(proc.pid) > MAX_RSS_KB:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                proc.wait()
                return "oom"
            time.sleep(0.1)
    finally:
        if proc.poll() is None:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait()


def verdicts(
    texts: List[str], is_2023: bool
) -> Tuple[Union[bool, str], bool]:
    """Compare native and oracle rejection verdicts on one inline test case.

    Args:
        texts: Source unit strings belonging to the test case.
        is_2023: Whether the test targets IEEE 1800-2023 semantics.

    Returns:
        Tuple of ``(native_verdict, oracle_rejected)``.

    """
    with tempfile.TemporaryDirectory() as tmp:
        files = []
        for idx, text in enumerate(texts):
            f = os.path.join(tmp, f"t{idx}.sv")
            with open(f, "w", encoding="utf-8") as fh:
                fh.write(text)
            files.append(f)
        nat_flags = ["--separate-units"] if len(files) > 1 else []
        nat_rc = run_bounded(
            [SVLANG, "check", "--quiet", *nat_flags, *files], timeout=20
        )
        nat: Union[bool, str] = (
            nat_rc if isinstance(nat_rc, str) else (nat_rc != 0)
        )
        sl_flags = ["--std", "1800-2023"] if is_2023 else []
        sl_rc = run_bounded([SLANG_CHECK, *sl_flags, *files], timeout=20)
        sl = True if isinstance(sl_rc, str) else (sl_rc != 0)
        return nat, sl


def main() -> int:
    """CLI entry point for the reference AST unit-test semantic gate.

    Returns:
        ``0`` if all checks satisfy configured budgets, ``1`` otherwise.

    """
    sel = [a for a in sys.argv[1:] if not a.startswith("--")]
    show = next(
        (a.split("=", 1)[1] for a in sys.argv[1:] if a.startswith("--list=")),
        "",
    )
    max_false = next(
        (
            int(a.split("=", 1)[1])
            for a in sys.argv[1:]
            if a.startswith("--max-false=")
        ),
        None,
    )
    max_gaps = next(
        (
            int(a.split("=", 1)[1])
            for a in sys.argv[1:]
            if a.startswith("--max-gaps=")
        ),
        None,
    )
    files = sorted(glob.glob(os.path.join(TESTS, "*Tests.cpp")))
    if sel:
        files = [
            f for f in files if any(s in os.path.basename(f) for s in sel)
        ]
    jobs = [
        (os.path.basename(f)[:-9], n, ts, v23)
        for f in files
        for n, ts, v23 in cases(f)
    ]
    if not jobs:
        print(
            f"FAIL: no Slang unit test cases found under {TESTS}",
            file=sys.stderr,
        )
        return 1
    default_jobs = 1 if sys.platform == "darwin" else min(2, os.cpu_count() or 2)
    workers = int(os.environ.get("GATE_JOBS", default_jobs))
    with concurrent.futures.ThreadPoolExecutor(workers) as pool:
        rows = list(
            pool.map(lambda j: (j[0], j[1], *verdicts(j[2], j[3])), jobs)
        )
    t: dict = collections.defaultdict(collections.Counter)
    hangs = 0
    for area, name, nat, sl in rows:
        if nat in ("hang", "oom"):
            hangs += 1
        bucket = (
            "ok"
            if not nat and not sl
            else "reject"
            if nat and sl
            else "gap"
            if sl
            else "false"
        )
        t[area][bucket] += 1
    print(
        f'{"area":<14} {"both ok":>8} {"both reject":>12} '
        f'{"gap":>6} {"false":>6}'
    )
    tot: collections.Counter = collections.Counter()
    for area in sorted(t):
        c = t[area]
        tot.update(c)
        print(
            f'{area:<14} {c["ok"]:>8} {c["reject"]:>12} '
            f'{c["gap"]:>6} {c["false"]:>6}'
        )
    print(
        f'{"total":<14} {tot["ok"]:>8} {tot["reject"]:>12} '
        f'{tot["gap"]:>6} {tot["false"]:>6}'
    )
    for area, name, nat, sl in rows:
        kind = (
            nat
            if nat in ("hang", "oom")
            else "gap"
            if sl and not nat
            else "false"
            if nat and not sl
            else ""
        )
        if kind and kind == show:
            print(str(kind).upper(), area, "|", name)
    if hangs:
        return 1
    if max_false is not None and tot["false"] > max_false:
        return 1
    if max_gaps is not None and tot["gap"] > max_gaps:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
