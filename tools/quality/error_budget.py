#!/usr/bin/env python3
r"""Enforce per-rule ERROR finding budgets on reviewed clean UVM corpora.

Usage::

    python3 tools/quality/error_budget.py --binary target/release/svlang \
        [--update [--allow-raise]]
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any, Dict, List

sys.path.insert(0, str(Path(__file__).resolve().parent))
from precision import expand, lint  # noqa: E402

HERE = Path(__file__).resolve().parent


def errors_by_rule(report: Dict[str, Any]) -> Dict[str, List[Dict[str, Any]]]:
    """Group ``ERROR``-severity findings from ``report`` by rule ID.

    Args:
        report: Parsed JSON report dictionary.

    Returns:
        Mapping from rule ID to list of ERROR violation dicts.

    """
    by_rule: Dict[str, List[Dict[str, Any]]] = {}
    for v in report["violations"]:
        if v["severity"] == "ERROR":
            by_rule.setdefault(v["ruleId"], []).append(v)
    return by_rule


def main() -> int:
    """CLI entry point for checking or updating the ERROR budget file.

    Returns:
        ``0`` when within budget (or updated cleanly), ``1`` on failure.

    """
    doc = __doc__ or "ERROR budget checker."
    ap = argparse.ArgumentParser(description=doc.split("\n\n")[0].strip())
    ap.add_argument("--binary", default="target/release/svlang")
    ap.add_argument("--corpus", default=str(HERE / "precision_corpus.json"))
    ap.add_argument("--budget", default=str(HERE / "error_budget.json"))
    ap.add_argument(
        "--update",
        action="store_true",
        help="rewrite the budget from this run",
    )
    ap.add_argument(
        "--allow-raise",
        action="store_true",
        help="with --update: accept higher numbers",
    )
    opts = ap.parse_args()

    corpus = json.loads(Path(opts.corpus).read_text(encoding="utf-8"))
    budget_path = Path(opts.budget)
    budget = (
        json.loads(budget_path.read_text(encoding="utf-8"))
        if budget_path.exists()
        else {}
    )

    failed = False
    measured = 0
    for entry in corpus:
        name = entry["name"]
        raw_args = [expand(a) for a in entry.get("args", [])]
        if any(a is None for a in raw_args):
            print(
                f"[error-budget] skipping {name}: environment variable not set"
            )
            continue
        args = [a for a in raw_args if a is not None]
        measured += 1
        found = errors_by_rule(lint(opts.binary, args))
        allowed = budget.get(name, {})
        total = sum(len(v) for v in found.values())
        print(
            f"[error-budget] {name}: {total} ERROR findings, "
            f"budget {sum(allowed.values())}"
        )
        over = {
            r: v for r, v in found.items() if len(v) > allowed.get(r, 0)
        }
        under = {
            r: n for r, n in allowed.items() if len(found.get(r, [])) < n
        }
        for rule, items in sorted(over.items()):
            print(
                f"  OVER  {rule}: {len(items)} (budget {allowed.get(rule, 0)})"
            )
            for v in items[:10]:
                print(
                    f"        {v['file']}:{v['line']}: {v['message'][:140]}"
                )
            if len(items) > 10:
                print(f"        ... and {len(items) - 10} more")
        for rule, n in sorted(under.items()):
            print(f"  UNDER {rule}: {len(found.get(rule, []))} (budget {n})")
        if opts.update:
            if over and not opts.allow_raise:
                print(
                    "[error-budget] not updated: a number would go up "
                    "(review findings; pass --allow-raise if real)"
                )
                failed = True
                continue
            budget[name] = {r: len(v) for r, v in sorted(found.items())}
        elif over:
            failed = True
        elif under:
            print(
                "[error-budget] fewer ERROR findings than the budget: "
                "run with --update to lock that in"
            )
            failed = True

    if measured == 0:
        print(
            "[error-budget] no corpus could be measured "
            "(set UVM_HOME to a uvm-core checkout)"
        )
        return 1
    if opts.update and not failed:
        budget_path.write_text(
            json.dumps(budget, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        print(f"[error-budget] wrote {budget_path}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
