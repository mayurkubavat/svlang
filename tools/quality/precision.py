#!/usr/bin/env python3
r"""Track rule precision across real UVM corpora and detect rate regressions.

Usage::

    python3 tools/quality/precision.py --binary target/release/svlang \
        --corpus tools/quality/precision_corpus.json --out precision.json \
        [--previous last.json] [--summary summary.md] [--fail-on-jump]
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

JUMP_RATIO = 1.5
JUMP_MIN = 5
DROP_MIN = 5
NEW_RULE_RATE = 2.0
SOURCE_SUFFIXES = {".sv", ".svh", ".v", ".vh"}


def expand(value: str) -> Optional[str]:
    """Expand ``${VAR}`` references in ``value`` using ``os.environ``.

    Args:
        value: Input template string.

    Returns:
        Expanded string, or ``None`` if any referenced variable is unset.

    """
    missing = [
        v for v in re.findall(r"\$\{(\w+)\}", value) if v not in os.environ
    ]
    if missing:
        return None
    return re.sub(r"\$\{(\w+)\}", lambda m: os.environ[m.group(1)], value)


def count_kloc(folders: Sequence[str]) -> float:
    """Count non-blank source lines (in kLOC) across ``folders``.

    Args:
        folders: Directories containing SystemVerilog/Verilog sources.

    Returns:
        Total non-blank source lines divided by 1000.

    """
    lines = 0
    for folder in folders:
        for path in Path(folder).rglob("*"):
            if path.suffix in SOURCE_SUFFIXES and path.is_file():
                with open(path, encoding="utf-8", errors="replace") as f:
                    lines += sum(1 for line in f if line.strip())
    return lines / 1000.0


def _cmd(binary: str) -> List[str]:
    """Return the argv prefix for invoking ``svlang lint``.

    Args:
        binary: Path to ``svlang`` or ``svlang-lint``.

    Returns:
        Command prefix list.

    """
    return [binary, "lint"] if Path(binary).stem == "svlang" else [binary]


def catalog(binary: str) -> Dict[str, Dict[str, Any]]:
    """Query ``--list-rules --json`` from ``binary`` and index by rule ID.

    Args:
        binary: Path to ``svlang`` or ``svlang-lint``.

    Returns:
        Mapping from rule ID to catalog metadata dictionary.

    """
    res = subprocess.run(
        [*_cmd(binary), "--list-rules", "--json"],
        capture_output=True,
        text=True,
    )
    try:
        return {r["id"]: r for r in json.loads(res.stdout)["rules"]}
    except (json.JSONDecodeError, KeyError):
        return {}


def lint(binary: str, args: Sequence[str]) -> Dict[str, Any]:
    """Run ``svlang lint --no-config --preset all --experimental`` on ``args``.

    Args:
        binary: Path to ``svlang`` or ``svlang-lint``.
        args: Corpus source arguments.

    Returns:
        Parsed JSON lint report dictionary.

    Raises:
        RuntimeError: If the linter fails to write its JSON report.

    """
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "report.json"
        res = subprocess.run(
            [
                *_cmd(binary),
                *args,
                "--no-config",
                "--preset",
                "all",
                "--experimental",
                "--json",
                str(out),
            ],
            capture_output=True,
            text=True,
        )
        if not out.exists():
            raise RuntimeError(
                f"svlang-lint failed (exit {res.returncode}):\n"
                f"{res.stdout[-2000:]}{res.stderr[-2000:]}"
            )
        return json.loads(out.read_text(encoding="utf-8"))


def measure(
    binary: str, corpus: Sequence[Dict[str, Any]]
) -> Dict[str, Dict[str, Any]]:
    """Measure per-rule finding counts and kLOC across all available corpora.

    Args:
        binary: Path to ``svlang`` or ``svlang-lint``.
        corpus: List of corpus entries from ``precision_corpus.json``.

    Returns:
        Dictionary mapping corpus names to measurement records.

    """
    results: Dict[str, Dict[str, Any]] = {}
    for entry in corpus:
        raw_args = [expand(a) for a in entry.get("args", [])]
        raw_folders = [expand(c) for c in entry.get("count", [])]
        if any(a is None for a in raw_args) or any(
            c is None for c in raw_folders
        ):
            print(
                f"[precision] skipping {entry['name']}: "
                "environment variable not set"
            )
            continue
        args = [a for a in raw_args if a is not None]
        folders = [c for c in raw_folders if c is not None]
        report = lint(binary, args)
        kloc = count_kloc(folders) or 1.0
        rules: Dict[str, int] = {}
        for v in report["violations"]:
            rules[v["ruleId"]] = rules.get(v["ruleId"], 0) + 1
        results[entry["name"]] = {
            "kloc": round(kloc, 2),
            "total": len(report["violations"]),
            "compileErrors": report.get("compileErrors", 0),
            "rules": dict(sorted(rules.items())),
        }
        print(
            f"[precision] {entry['name']}: {len(report['violations'])} "
            f"findings, {kloc:.1f} kLOC"
        )
    return results


def compare(
    now: Dict[str, Dict[str, Any]],
    previous: Optional[Dict[str, Dict[str, Any]]],
) -> Dict[str, List[Tuple[str, int, int, str]]]:
    """Flag rules whose finding counts jumped, dropped to zero, or started noisy.

    Args:
        now: Current measurement records keyed by corpus name.
        previous: Optional baseline measurement records.

    Returns:
        Mapping from corpus name to list of ``(rule, before, after, reason)``.

    """
    flags: Dict[str, List[Tuple[str, int, int, str]]] = {}
    for name, cur in now.items():
        prev = (previous or {}).get(name)
        if not prev:
            continue
        out: List[Tuple[str, int, int, str]] = []
        for rule in sorted(set(cur["rules"]) | set(prev["rules"])):
            before = prev["rules"].get(rule)
            after = cur["rules"].get(rule, 0)
            if before is None:
                rate = after / cur["kloc"]
                if rate >= NEW_RULE_RATE:
                    out.append((rule, 0, after, f"new rule, {rate:.1f} per kLOC"))
            elif after >= before * JUMP_RATIO and after - before >= JUMP_MIN:
                out.append((rule, before, after, "jumped"))
            elif before >= DROP_MIN and after == 0:
                out.append((rule, before, after, "dropped to zero"))
        flags[name] = out
    return flags


def summary(
    now: Dict[str, Dict[str, Any]],
    flags: Dict[str, List[Tuple[str, int, int, str]]],
    rules_meta: Dict[str, Dict[str, Any]],
    have_previous: bool,
) -> str:
    """Render a Markdown precision summary across measured corpora.

    Args:
        now: Current measurement records.
        flags: Flagged rule changes from :func:`compare`.
        rules_meta: Rule metadata map from :func:`catalog`.
        have_previous: Whether a baseline run was supplied.

    Returns:
        Markdown summary document string.

    """
    lines = ["# Rule precision on real code", ""]
    for name, cur in now.items():
        rate = cur["total"] / cur["kloc"]
        lines += [
            f"## {name}",
            "",
            f"{cur['total']} findings in {cur['kloc']} kLOC "
            f"({rate:.1f} per kLOC), {cur['compileErrors']} compile errors.",
            "",
        ]
        if have_previous:
            f = flags.get(name, [])
            if f:
                lines += [
                    "| Rule | Before | Now | Why |",
                    "| :--- | ---: | ---: | :--- |",
                ]
                lines += [f"| {r} | {b} | {a} | {why} |" for r, b, a, why in f]
            else:
                lines.append(
                    "No rule changed noticeably since the previous run."
                )
            lines.append("")
        top = sorted(cur["rules"].items(), key=lambda kv: -kv[1])[:15]
        lines += ["| Rule | Findings | per kLOC |", "| :--- | ---: | ---: |"]
        lines += [f"| {r} | {n} | {n / cur['kloc']:.2f} |" for r, n in top]
        experimental = [
            (r, cur["rules"].get(r, 0))
            for r, m in rules_meta.items()
            if m.get("maturity") == "experimental"
        ]
        if experimental:
            lines += [
                "",
                "Experimental rules:",
                "",
                "| Rule | Findings | per kLOC |",
                "| :--- | ---: | ---: |",
            ]
            lines += [
                f"| {r} | {n} | {n / cur['kloc']:.2f} |"
                for r, n in sorted(experimental)
            ]
        lines.append("")
    return "\n".join(lines)


def main() -> int:
    """CLI entry point for precision tracking across real UVM corpora.

    Returns:
        ``0`` on clean run, ``1`` on flagged regressions with
        ``--fail-on-jump``, ``2`` on runtime error.

    """
    doc = __doc__ or "Precision tracking."
    ap = argparse.ArgumentParser(description=doc.split("\n\n")[0].strip())
    ap.add_argument("--binary", default="target/release/svlang")
    ap.add_argument(
        "--corpus", default=str(Path(__file__).with_name("precision_corpus.json"))
    )
    ap.add_argument("--out", required=True, help="result JSON to write")
    ap.add_argument("--previous", help="result JSON of the previous run")
    ap.add_argument(
        "--summary",
        help="Markdown summary to write (also appended to GITHUB_STEP_SUMMARY)",
    )
    ap.add_argument(
        "--fail-on-jump",
        action="store_true",
        help="exit 1 when a rule is flagged",
    )
    args = ap.parse_args()

    binary = str(Path(args.binary).resolve())
    corpus = json.loads(Path(args.corpus).read_text(encoding="utf-8"))
    previous = None
    if args.previous and Path(args.previous).is_file():
        previous = json.loads(
            Path(args.previous).read_text(encoding="utf-8")
        ).get("corpora")

    try:
        now = measure(binary, corpus)
    except RuntimeError as e:
        print(f"Error: {e}", file=sys.stderr)
        return 2
    flags = compare(now, previous)
    payload = {
        "corpora": now,
        "flags": {k: [list(f) for f in v] for k, v in flags.items()},
    }
    Path(args.out).write_text(
        json.dumps(payload, indent=2) + "\n", encoding="utf-8"
    )

    text = summary(now, flags, catalog(binary), previous is not None)
    if args.summary:
        Path(args.summary).write_text(text, encoding="utf-8")
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(
            os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8"
        ) as f:
            f.write(text + "\n")
    flagged = sum(len(v) for v in flags.values())
    print(
        f"[precision] {flagged} rule(s) flagged"
        if previous is not None
        else "[precision] no previous run to compare"
    )
    return 1 if args.fail_on_jump and flagged else 0


if __name__ == "__main__":
    sys.exit(main())
