#!/usr/bin/env python3
"""Run ``svlang`` on the public ``sv-tests`` SystemVerilog conformance suite.

Usage::

    tools/quality/sv_tests.py fetch  <dir>   # clone pinned suite tests
    tools/quality/sv_tests.py run    <dir>   # run svlang check -> results.jsonl
    tools/quality/sv_tests.py report <dir>   # print docs/reference/sv-tests.md

Environment: ``SVLANG`` picks the ``svlang`` binary, ``UVM_HOME`` supplies a
UVM checkout for UVM tests, and ``SLANG`` enables optional reference checking.
"""

from __future__ import annotations

import argparse
import collections
import concurrent.futures
import datetime
import json
import os
import re
import subprocess
import sys
from typing import Any, Dict, List, Optional, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.dirname(HERE)
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import (  # noqa: E402
    REPO,
    SV_TESTS_CLAUSES,
    find_svlang,
    is_sv_tests_negative,
    parse_sv_tests_header,
    sv_tests_args,
)

SUITE = "https://github.com/chipsalliance/sv-tests"
COMMIT = "415ba5f934efea7d95be4954c37a8f3e5783fea6"
STATIC = {"preprocessing", "parsing", "elaboration"}
FAILURES = ("false reject", "false accept", "crash", "timeout")
CLAUSES = SV_TESTS_CLAUSES


def git(args: List[str], cwd: str) -> None:
    """Run a ``git`` command in ``cwd`` suppressing stdout.

    Args:
        args: Arguments passed after ``git``.
        cwd: Working directory for the command.

    """
    subprocess.run(
        ["git", *args], cwd=cwd, check=True, stdout=subprocess.DEVNULL
    )


def fetch(root: str) -> None:
    """Sparse-clone the pinned ``sv-tests`` ``tests/`` directory into ``root``.

    Args:
        root: Destination directory outside this repository.

    """
    suite = root
    if not os.path.isdir(os.path.join(suite, ".git")):
        os.makedirs(suite, exist_ok=True)
        git(["init", "-q"], suite)
        git(["remote", "add", "origin", SUITE + ".git"], suite)
        git(["sparse-checkout", "set", "tests"], suite)
    git(
        ["fetch", "-q", "--depth", "1", "--filter=blob:none", "origin", COMMIT],
        suite,
    )
    git(["checkout", "-q", "FETCH_HEAD"], suite)
    print(f"sv-tests at {COMMIT[:12]} in {suite}")


def metadata(path: str) -> Dict[str, str]:
    """Read and parse ``sv-tests`` header metadata tags from ``path``.

    Args:
        path: Path to an ``sv-tests`` source file.

    Returns:
        Dictionary of header tag keys and values.

    """
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    return parse_sv_tests_header(text)


def tests(root: str) -> List[Tuple[str, str, Dict[str, str]]]:
    """Discover all ``.sv`` and ``.v`` tests with ``:name:`` under ``root/tests``.

    Args:
        root: Root directory of the ``sv-tests`` checkout.

    Returns:
        Sorted list of ``(relpath, abspath, metadata_dict)`` tuples.

    """
    base = os.path.join(root, "tests")
    found: List[Tuple[str, str, Dict[str, str]]] = []
    for directory, _, files in os.walk(base):
        for name in sorted(files):
            if name.endswith((".sv", ".v")):
                path = os.path.join(directory, name)
                meta = metadata(path)
                if "name" in meta:
                    found.append((os.path.relpath(path, base), path, meta))
    return sorted(found)


def run_one(job: Tuple[Any, ...]) -> Dict[str, Any]:
    """Execute one ``sv-tests`` case and classify its outcome.

    Respects ``:should_fail: 1``, ``:should_fail_because:``, ``:defines:``,
    and ``:incdirs:`` metadata tags.

    Args:
        job: Tuple of ``(root, rel, path, meta, binary, uvm, slang, timeout)``.

    Returns:
        Result row dictionary for ``results.jsonl``.

    """
    root, rel, path, meta, binary, uvm, slang, timeout = job
    tags = meta.get("tags", "").split()
    types = set(meta.get("type", "simulation elaboration parsing").split())
    negative = is_sv_tests_negative(meta)
    row: Dict[str, Any] = {
        "test": rel,
        "name": meta["name"],
        "tags": tags,
        "types": sorted(types),
        "negative": negative,
    }
    is_uvm = "uvm" in tags or rel.startswith(("uvm/", "testbenches/"))
    if not types & STATIC:
        return dict(row, outcome="not run", why="simulation only")
    if is_uvm and not uvm:
        return dict(row, outcome="not run", why="needs the UVM library")

    uvm_src = os.path.join(uvm, "src") if is_uvm and uvm else None
    args = sv_tests_args(
        root, path, meta, uvm_src=uvm_src, include_uvm_pkg=is_uvm
    )
    if "top_module" in meta:
        args += ["-top", meta["top_module"]]

    def tool(cmd: List[str]) -> Tuple[Optional[int], str]:
        try:
            p = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                errors="replace",
                timeout=timeout,
            )
            return p.returncode, p.stdout + p.stderr
        except subprocess.TimeoutExpired:
            return None, ""

    command = "preprocess" if types == {"preprocessing"} else "check"
    code, out = tool([binary, command, *args])
    if code is None:
        outcome = "timeout"
    elif code not in (0, 1):
        outcome = "crash"
    elif (code == 1) == negative:
        outcome = "pass"
    else:
        outcome = "false accept" if negative else "false reject"
    row["outcome"] = outcome
    if outcome in ("false reject", "crash"):
        errors = [
            line
            for line in out.splitlines()
            if ": error: " in line or "panicked" in line
        ]
        first = errors[0] if errors else (out.strip().splitlines() or [""])[-1]
        row["message"] = re.sub(r"^.*?: error: ", "", first)[:200]
    if outcome in FAILURES and slang:
        slang_code, _ = tool([slang, "--quiet", *args])
        row["reference"] = (
            "timeout"
            if slang_code is None
            else ("rejects" if slang_code else "accepts")
        )
    return row


def run(root: str, opts: argparse.Namespace) -> None:
    """Run ``svlang`` on every discovered test under ``root`` and write JSONL.

    Args:
        root: Root directory of the ``sv-tests`` checkout.
        opts: Parsed CLI options.

    """
    binary = find_svlang()
    if not os.path.exists(binary):
        sys.exit(
            f"no svlang binary at {binary}: "
            "cargo build --release -p svlang-cli, or set SVLANG"
        )
    uvm, slang = os.environ.get("UVM_HOME"), os.environ.get("SLANG")
    version = subprocess.run(
        ["git", "rev-parse", "--short=12", "HEAD"],
        cwd=str(REPO),
        capture_output=True,
        text=True,
    ).stdout.strip()
    jobs = [
        (root, rel, path, meta, binary, uvm, slang, opts.timeout)
        for rel, path, meta in tests(root)
    ]
    with concurrent.futures.ThreadPoolExecutor(opts.jobs) as pool:
        rows = list(pool.map(run_one, jobs))
    out = opts.output or os.path.join(root, "results.jsonl")
    with open(out, "w", encoding="utf-8") as f:
        header_rec = {
            "svlang": version,
            "suite": COMMIT,
            "date": datetime.date.today().isoformat(),
            "uvm": bool(uvm),
            "reference": bool(slang),
        }
        f.write(json.dumps(header_rec) + "\n")
        for row in rows:
            f.write(json.dumps(row) + "\n")
    counts = collections.Counter(r["outcome"] for r in rows)
    summary = ", ".join(f"{n} {k}" for k, n in counts.most_common())
    print(f"{len(rows)} tests: {summary} -> {out}")


def chapter(row: Dict[str, Any]) -> str:
    """Extract the LRM clause number or top directory from a result row.

    Args:
        row: Result dictionary with a ``"test"`` relative path.

    Returns:
        Clause number string or top-level folder name.

    """
    head = row["test"].split("/")[0]
    return head.replace("chapter-", "") if head.startswith("chapter-") else head


def report(root: str, opts: argparse.Namespace) -> None:
    """Print the Markdown conformance report from ``results.jsonl``.

    Args:
        root: Root directory of the ``sv-tests`` checkout.
        opts: Parsed CLI options.

    """
    path = opts.output or os.path.join(root, "results.jsonl")
    with open(path, encoding="utf-8") as f:
        head, *rows = [json.loads(line) for line in f]
    ran = [r for r in rows if r["outcome"] != "not run"]
    counts = collections.Counter(r["outcome"] for r in rows)
    passed = counts["pass"]
    p = print
    p("# sv-tests conformance\n")
    p(
        f"svlang on the tests of [sv-tests]({SUITE}), the public "
        "SystemVerilog conformance suite"
    )
    p(
        f"(`tools/quality/sv_tests.py`). svlang `{head['svlang']}`, "
        f"{head['date']}, sv-tests `{head['suite'][:12]}`."
    )
    p("Regenerate after a fix; the suite is kept outside the repository.\n")
    pass_pct = 100 * passed / max(len(ran), 1)
    p(
        f"{len(rows)} tests in the suite's `tests` directory, {len(ran)} run: "
        f"**{passed} pass ({pass_pct:.1f}%)**, "
        f"{counts['false reject']} positive tests wrongly rejected, "
        f"{counts['false accept']} negative tests wrongly accepted, "
        f"{counts['crash']} crashes, {counts['timeout']} timeouts."
    )
    skipped = collections.Counter(
        r["why"] for r in rows if r["outcome"] == "not run"
    )
    if skipped:
        skip_desc = ", ".join(
            f"{n} {why}" for why, n in skipped.most_common()
        )
        p(f"{sum(skipped.values())} not run: {skip_desc}.")
    p(
        "\n`svlang check` runs each test through preprocessing, parsing, the "
        "semantic checks and elaboration; a test"
    )
    p(
        "of the preprocessor alone (`:type: preprocessing`) is run with "
        "`svlang preprocess`. A positive test passes"
    )
    p(
        "when no error is reported, a negative test (`:should_fail_because:` "
        "or `:should_fail: 1`) when one is.\n"
    )

    p("## By clause\n")
    p(
        "| clause | | tests run | pass | false reject | false accept | "
        "crash or timeout | pass rate |"
    )
    p("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |")
    groups: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(list)
    for r in ran:
        groups[chapter(r)].append(r)
    order = sorted(
        groups,
        key=lambda c: (not c.isdigit(), int(c) if c.isdigit() else 0, c),
    )
    for c in order + ["all"]:
        g = ran if c == "all" else groups[c]
        n = collections.Counter(r["outcome"] for r in g)
        label = "**all**" if c == "all" else c
        rate = 100 * n["pass"] / max(len(g), 1)
        rate_str = (
            f"{rate:.0f}%" if rate in (0, 100) or rate < 99.5 else f"{rate:.1f}%"
        )
        p(
            f"| {label} | {CLAUSES.get(c, '')} | {len(g)} | {n['pass']} | "
            f"{n['false reject']} | {n['false accept']} | "
            f"{n['crash'] + n['timeout']} | {rate_str} |"
        )

    def reference(r: Dict[str, Any]) -> str:
        return {
            "accepts": "accepts",
            "rejects": "rejects",
            "timeout": "timeout",
        }.get(r.get("reference"), "")

    rejected = [
        r for r in ran if r["outcome"] in ("false reject", "crash", "timeout")
    ]
    if rejected:
        p("\n## Positive tests svlang rejects\n")
        ref_note = (
            " *Reference* is what slang does with the same test."
            if head.get("reference")
            else ""
        )
        p(
            "Legal SystemVerilog that svlang reports an error in, grouped by "
            f"the first error.{ref_note}\n"
        )
        by_message: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(
            list
        )
        for r in rejected:
            message = r.get("message", r["outcome"])
            norm_msg = re.sub(r"`[^`]*`|'[^']*'|\"[^\"]*\"", "…", message)
            by_message[norm_msg].append(r)
        p(
            "| tests | first error | clauses | reference rejects too | "
            "example |"
        )
        p("| ---: | --- | --- | ---: | --- |")
        ordered_msgs = sorted(
            by_message.items(), key=lambda kv: (-len(kv[1]), kv[0])
        )
        for message, g in ordered_msgs:
            clauses = sorted(
                {t for r in g for t in r["tags"] if t and t[0].isdigit()}
            )
            shared = sum(1 for r in g if r.get("reference") == "rejects")
            esc_msg = message.replace("|", "\\|")
            clause_str = ", ".join(clauses[:4]) + (
                "…" if len(clauses) > 4 else ""
            )
            shared_str = shared if head.get("reference") else ""
            p(
                f"| {len(g)} | {esc_msg} | {clause_str} | {shared_str} | "
                f"`{g[0]['test']}` |"
            )
    accepted = [r for r in ran if r["outcome"] == "false accept"]
    if accepted:
        p("\n## Negative tests svlang accepts\n")
        p(
            "Tests a tool must refuse that svlang reports no error in. Some "
            "fail only when the design runs.\n"
        )
        p("| test | clause | reference |")
        p("| --- | --- | --- |")
        for r in accepted:
            clauses = [t for t in r["tags"] if t and t[0].isdigit()]
            p(f"| `{r['test']}` | {', '.join(clauses)} | {reference(r)} |")


def main() -> None:
    """CLI entry point for fetching, running, and reporting ``sv-tests``."""
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("command", choices=["fetch", "run", "report"])
    ap.add_argument(
        "dir", help="where the suite is kept (outside the repository)"
    )
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument(
        "--timeout", type=int, default=60, help="seconds per test"
    )
    ap.add_argument(
        "-o", "--output", help="results file (default <dir>/results.jsonl)"
    )
    opts = ap.parse_args()
    if opts.command == "fetch":
        fetch(opts.dir)
    elif opts.command == "run":
        run(opts.dir, opts)
    else:
        report(opts.dir, opts)


if __name__ == "__main__":
    main()
