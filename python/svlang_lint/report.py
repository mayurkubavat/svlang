"""Work with svlang-lint JSON reports (--json): merge, diff, and trend.

Usage::

    python3 -m svlang_lint.report merge  a.json b.json -o all.json
    python3 -m svlang_lint.report diff   old.json new.json [--fail-on-new]
    python3 -m svlang_lint.report trend  w1.json w2.json -o trend.html

``merge`` combines reports from separate runs (one per block or per job) into
one report, deduplicating repeated findings. ``diff`` lists findings that are
new or fixed between two runs, matching by fingerprint when available. ``trend``
writes a self-contained HTML report with counts by category, guideline, rule,
and block.

Installed with the Python package, the same commands run as
``svlang-lint-report``.
"""

import argparse
import html
import json
import sys
from collections import Counter
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Tuple

# ----------------------------------------------------------------- loading


def load(path: str) -> dict:
    """Load and validate a ``svlang-lint`` JSON report file.

    Args:
        path: Filesystem path to the JSON report.

    Returns:
        Parsed JSON dictionary containing a ``"violations"`` list.

    Raises:
        ValueError: If the JSON payload is not a valid report object.

    """
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    if not isinstance(data, dict) or "violations" not in data:
        raise ValueError(f"{path}: not a svlang-lint JSON report")
    return data


def finding_key(v: dict) -> Tuple:
    """Return a cross-run identity key for finding ``v``.

    Args:
        v: Violation dictionary from a JSON report.

    Returns:
        Hashable tuple keyed by fingerprint if present, else rule/file/message.

    """
    if v.get("fingerprint"):
        return ("fp", v["ruleId"], v["fingerprint"])
    return ("msg", v["ruleId"], v.get("file", ""), v.get("message", ""))


def exact_key(v: dict) -> Tuple:
    """Return an exact within-run identity key for deduplicating merged reports.

    Args:
        v: Violation dictionary from a JSON report.

    Returns:
        Hashable tuple of ``(ruleId, file, line, column, message)``.

    """
    return (
        v["ruleId"],
        v.get("file", ""),
        v.get("line", 0),
        v.get("column", 0),
        v.get("message", ""),
    )


# ------------------------------------------------------------------ merge


def merge(reports: Sequence[dict]) -> dict:
    """Combine multiple JSON reports into one deduplicated report.

    Args:
        reports: Sequence of loaded report dictionaries.

    Returns:
        Merged report dictionary with sorted unique violations.

    """
    seen = set()
    violations = []
    for r in reports:
        for v in r["violations"]:
            k = exact_key(v)
            if k in seen:
                continue
            seen.add(k)
            violations.append(v)
    violations.sort(
        key=lambda v: (
            v.get("file", ""),
            v.get("line", 0),
            v.get("column", 0),
            v["ruleId"],
        )
    )
    return {
        "tool": "svlang-lint",
        "version": reports[0].get("version", "") if reports else "",
        "compileErrors": sum(r.get("compileErrors", 0) for r in reports),
        "waived": sum(r.get("waived", 0) for r in reports),
        "mergedFrom": len(reports),
        "violations": violations,
    }


# ------------------------------------------------------------------- diff


def _strip_fingerprints(report: dict) -> dict:
    """Return a copy of ``report`` with violation fingerprints removed.

    Args:
        report: Loaded report dictionary.

    Returns:
        Shallow copy whose violation dicts omit ``"fingerprint"``.

    """
    return {
        **report,
        "violations": [
            {k: x for k, x in v.items() if k != "fingerprint"}
            for v in report["violations"]
        ],
    }


def _diff_order(v: dict) -> Tuple[str, int, str]:
    """Return deterministic sort key for diffed violations.

    Args:
        v: Violation dictionary.

    Returns:
        Sort key tuple ``(file, line, ruleId)``.

    """
    return (v.get("file", ""), v.get("line", 0), v["ruleId"])


def diff(old: dict, new: dict) -> dict:
    """Compute new, fixed, and unchanged findings between two reports.

    Repeated keys are matched by multiplicity. Mixed reports (one with
    fingerprints, one without) fall back to message-based matching.

    Args:
        old: Baseline report dictionary.
        new: Current report dictionary.

    Returns:
        Dictionary with ``"new"``, ``"fixed"``, and ``"unchanged"`` entries.

    """

    def by_key(report: dict) -> Dict[Tuple, List[dict]]:
        groups: Dict[Tuple, List[dict]] = {}
        for v in report["violations"]:
            groups.setdefault(finding_key(v), []).append(v)
        return groups

    old_has_fp = any("fingerprint" in v for v in old["violations"])
    new_has_fp = any("fingerprint" in v for v in new["violations"])
    if old_has_fp != new_has_fp:
        old, new = _strip_fingerprints(old), _strip_fingerprints(new)

    before, after = by_key(old), by_key(new)
    added: List[dict] = []
    fixed: List[dict] = []
    unchanged = 0
    for k in set(before) | set(after):
        b, a = before.get(k, []), after.get(k, [])
        unchanged += min(len(a), len(b))
        added += a[len(b) :]
        fixed += b[len(a) :]
    return {
        "new": sorted(added, key=_diff_order),
        "fixed": sorted(fixed, key=_diff_order),
        "unchanged": unchanged,
    }


def describe(v: dict) -> str:
    """Format a single violation as a one-line human-readable summary.

    Args:
        v: Violation dictionary.

    Returns:
        Formatted ``file:line: ruleId message`` string.

    """
    file_path = v.get("file", "")
    line_no = v.get("line", 0)
    rule_id = v["ruleId"]
    message = v.get("message", "")
    return f"{file_path}:{line_no}: {rule_id} {message}"


# ------------------------------------------------------------------ trend


def block_of(path: str, depth: int) -> str:
    """Extract the leading ``depth`` folder segments of ``path`` as a block name.

    Strips filesystem roots and relative dot segments so absolute paths never
    produce a leading double slash, and returns ``"(top)"`` when ``depth <= 0``
    or when ``path`` has no parent folders.

    Args:
        path: Source file path from a violation record.
        depth: Maximum number of directory segments to include.

    Returns:
        Slash-joined block path or ``"(top)"``.

    """
    if depth <= 0:
        return "(top)"
    p = Path(path)
    anchor = p.anchor
    parts = [
        seg
        for seg in p.parts
        if seg not in (".", "..", "/", "\\", anchor) and seg != ""
    ]
    folders = parts[:-1]
    selected = folders[:depth]
    return "/".join(selected) if selected else "(top)"


def tallies(report: dict, depth: int) -> Dict[str, Counter]:
    """Count findings across category, guideline, rule, block, and severity.

    Args:
        report: Loaded JSON report dictionary.
        depth: Directory depth passed to :func:`block_of`.

    Returns:
        Mapping of dimension names to :class:`collections.Counter` tallies.

    """
    t: Dict[str, Counter] = {
        "category": Counter(),
        "guideline": Counter(),
        "rule": Counter(),
        "block": Counter(),
        "severity": Counter(),
    }
    for v in report["violations"]:
        t["category"][v.get("category", "Uncategorized")] += 1
        for g in v.get("guidelines", []) or ["(none)"]:
            t["guideline"][g] += 1
        t["rule"][v["ruleId"]] += 1
        t["block"][block_of(v.get("file", ""), depth)] += 1
        t["severity"][v.get("severity", "")] += 1
    return t


CSS = (
    ":root { --bg:#f7f8f7; --fg:#1d2522; --muted:#5b6762; --line:#d8deda;"
    " --card:#fff; --up:#b4381f; --down:#18794e; --s1:#2f6db5; --s2:#c46a1b;"
    " --s3:#2e8b6d; --s4:#8a4fbf; --s5:#b33b5e; --s6:#5d7a1f; }\n"
    "@media (prefers-color-scheme: dark) { :root { --bg:#141917;"
    " --fg:#e4eae7; --muted:#9ba8a2; --line:#2d3733; --card:#1b221f;"
    " --up:#ff8a70; --down:#5fd39b; --s1:#6aa6ee; --s2:#f0a35b;"
    " --s3:#5ccaa5; --s4:#bb8cf0; --s5:#f07a9c; --s6:#a8c95a; } }\n"
    "body { margin:0; background:var(--bg); color:var(--fg);"
    " font:14px/1.5 system-ui, -apple-system, sans-serif; }\n"
    "main { max-width:1000px; margin:0 auto; padding:28px 16px 60px; }\n"
    "h1 { font-size:1.6rem; margin:0 0 4px; }"
    " h2 { font-size:1.15rem; margin:32px 0 10px; }\n"
    ".muted { color:var(--muted); }\n"
    ".cards { display:grid;"
    " grid-template-columns:repeat(auto-fit, minmax(150px, 1fr));"
    " gap:10px; margin-top:16px; }\n"
    ".card { background:var(--card); border:1px solid var(--line);"
    " border-radius:6px; padding:12px 14px; }\n"
    ".card b { display:block; font-size:1.5rem;"
    " font-variant-numeric:tabular-nums; }\n"
    ".wrap { overflow-x:auto; background:var(--card);"
    " border:1px solid var(--line); border-radius:6px; }\n"
    "table { border-collapse:collapse; width:100%; font-size:0.9rem; }\n"
    "th, td { padding:6px 10px; border-bottom:1px solid var(--line);"
    " text-align:right; white-space:nowrap;"
    " font-variant-numeric:tabular-nums; }\n"
    "th:first-child, td:first-child { text-align:left; }\n"
    "tr:last-child td { border-bottom:0; }\n"
    ".up { color:var(--up); } .down { color:var(--down); }\n"
    "svg text { fill:var(--muted); font-size:11px; }\n"
    ".legend { display:flex; flex-wrap:wrap; gap:4px 14px;"
    " font-size:0.85rem; margin:8px 0 0; }\n"
    '.legend span::before { content:""; display:inline-block;'
    " width:10px; height:10px; border-radius:2px; margin-right:5px;"
    " background:currentColor; vertical-align:-1px; }\n"
)

SERIES = [
    "var(--s1)",
    "var(--s2)",
    "var(--s3)",
    "var(--s4)",
    "var(--s5)",
    "var(--s6)",
]


def chart(labels: List[str], series: List[Tuple[str, List[int]]]) -> str:
    """Render an inline SVG line chart and legend for the top series.

    Args:
        labels: X-axis run labels.
        series: Sequence of ``(series_name, counts)`` tuples.

    Returns:
        Self-contained HTML snippet containing an inline SVG and legend.

    """
    w, h, pad_l, pad_b, pad_t = 760, 220, 44, 26, 10
    top = max([max(vals) for _, vals in series] + [1])
    n = len(labels)

    def x_pos(i: int) -> float:
        return pad_l + (w - pad_l - 12) * (i / (n - 1) if n > 1 else 0.5)

    def y_pos(val: float) -> float:
        return pad_t + (h - pad_t - pad_b) * (1 - val / top)

    out = [
        f'<svg viewBox="0 0 {w} {h}" width="100%" '
        'role="img" aria-label="Findings per run">'
    ]
    for frac in (0, 0.5, 1):
        yy = y_pos(top * frac)
        out.append(
            f'<line x1="{pad_l}" x2="{w - 12}" y1="{yy:.1f}" '
            f'y2="{yy:.1f}" stroke="var(--line)"/>'
        )
        out.append(
            f'<text x="{pad_l - 6}" y="{yy + 4:.1f}" text-anchor="end">'
            f"{round(top * frac)}</text>"
        )
    for i, label in enumerate(labels):
        out.append(
            f'<text x="{x_pos(i):.1f}" y="{h - 8}" text-anchor="middle">'
            f"{html.escape(label)}</text>"
        )
    for (name, vals), color in zip(series, SERIES):
        pts = " ".join(
            f"{x_pos(i):.1f},{y_pos(v):.1f}" for i, v in enumerate(vals)
        )
        out.append(
            f'<polyline points="{pts}" fill="none" stroke="{color}" '
            f'stroke-width="2"><title>{html.escape(name)}</title></polyline>'
        )
        for i, v in enumerate(vals):
            out.append(
                f'<circle cx="{x_pos(i):.1f}" cy="{y_pos(v):.1f}" r="3" '
                f'fill="{color}"><title>{html.escape(name)}, '
                f"{html.escape(labels[i])}: {v}</title></circle>"
            )
    out.append("</svg>")
    legend = "".join(
        f'<span style="color:{c}">{html.escape(name)}</span>'
        for (name, _), c in zip(series, SERIES)
    )
    return "".join(out) + f'<div class="legend">{legend}</div>'


def table(
    labels: List[str], rows: List[Tuple[str, List[int]]], limit: int
) -> str:
    """Render an HTML summary table with per-run counts and latest delta.

    Args:
        labels: Column header labels for each run.
        rows: Ordered list of ``(row_name, per_run_counts)`` pairs.
        limit: Maximum number of rows to include.

    Returns:
        HTML table snippet.

    """
    head = "".join(f"<th>{html.escape(lbl)}</th>" for lbl in labels)
    body = []
    for name, vals in rows[:limit]:
        change = vals[-1] - vals[-2] if len(vals) > 1 else 0
        cls = "up" if change > 0 else "down" if change < 0 else "muted"
        cells = "".join(f"<td>{v}</td>" for v in vals)
        body.append(
            f"<tr><td>{html.escape(name)}</td>{cells}"
            f'<td class="{cls}">{change:+d}</td></tr>'
        )
    more = (
        f'<p class="muted">{len(rows) - limit} more not shown.</p>'
        if len(rows) > limit
        else ""
    )
    return (
        '<div class="wrap"><table><thead>'
        f"<tr><th></th>{head}<th>change</th></tr></thead>"
        f'<tbody>{"".join(body)}</tbody></table></div>{more}'
    )


def trend_html(
    reports: Sequence[dict], labels: List[str], depth: int
) -> str:
    """Build a complete self-contained HTML trend page over multiple runs.

    Args:
        reports: Ordered sequence of loaded report dicts (oldest first).
        labels: Display labels corresponding to ``reports``.
        depth: Directory depth for block-level grouping.

    Returns:
        Full HTML document string.

    """
    per_run = [tallies(r, depth) for r in reports]
    totals = [len(r["violations"]) for r in reports]
    sections = []
    dims = (
        ("category", "By category", 40),
        ("guideline", "By guideline", 60),
        ("block", "By block", 60),
        ("rule", "By rule", 80),
    )
    for dim, title, limit in dims:
        names = set().union(*(t[dim].keys() for t in per_run))
        rows = sorted(
            ((n, [t[dim][n] for t in per_run]) for n in names),
            key=lambda r: (-r[1][-1], r[0]),
        )
        section_chart = chart(labels, rows[:6]) if dim != "rule" else ""
        sections.append(
            f"<h2>{title}</h2>{section_chart}{table(labels, rows, limit)}"
        )
    d = diff(reports[-2], reports[-1]) if len(reports) > 1 else None
    cards = [("findings now", totals[-1]), ("first run", totals[0])]
    if d:
        cards += [
            ("new since previous", len(d["new"])),
            ("fixed since previous", len(d["fixed"])),
        ]
    cards += [("waived now", reports[-1].get("waived", 0))]
    card_html = "".join(
        f'<div class="card"><b>{v}</b>'
        f'<span class="muted">{html.escape(k)}</span></div>'
        for k, v in cards
    )
    return (
        "<!doctype html>\n"
        '<html lang="en"><head><meta charset="utf-8">'
        '<meta name="viewport" content="width=device-width, initial-scale=1">\n'
        f"<title>svlang-lint trend</title><style>{CSS}</style></head>\n"
        "<body><main>\n"
        "<h1>Lint trend</h1>\n"
        f'<p class="muted">{len(reports)} runs, '
        f"{html.escape(labels[0])} to {html.escape(labels[-1])}.</p>\n"
        f'<div class="cards">{card_html}</div>\n'
        f'<h2>Total findings</h2>{chart(labels, [("all findings", totals)])}\n'
        f'{"".join(sections)}\n'
        "</main></body></html>\n"
    )


# -------------------------------------------------------------------- CLI


def write_json(data: dict, path: str) -> None:
    """Write ``data`` as pretty-printed UTF-8 JSON to ``path`` or stdout.

    Args:
        data: JSON-serializable dictionary.
        path: Output file path, or ``"-"`` to write to ``sys.stdout``.

    """
    text = json.dumps(data, indent=2) + "\n"
    if path == "-":
        sys.stdout.write(text)
    else:
        Path(path).write_text(text, encoding="utf-8")


def main(argv: Optional[Iterable[str]] = None) -> int:
    """CLI entry point for merging, diffing, and charting JSON reports.

    Args:
        argv: Optional iterable of CLI arguments (defaults to ``sys.argv[1:]``).

    Returns:
        Exit code (``0`` success, ``1`` new findings with ``--fail-on-new``,
        ``2`` I/O or JSON error).

    """
    doc = __doc__ or "Work with svlang-lint JSON reports: merge, diff, trend."
    ap = argparse.ArgumentParser(
        prog="svlang-lint-report",
        description=doc.split("\n\n")[0].strip(),
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    m = sub.add_parser("merge", help="combine reports into one")
    m.add_argument("reports", nargs="+")
    m.add_argument(
        "-o", "--output", default="-", help="output JSON (default stdout)"
    )

    d = sub.add_parser("diff", help="new and fixed findings between two reports")
    d.add_argument("old")
    d.add_argument("new")
    d.add_argument("--json", help="also write the diff as JSON")
    d.add_argument(
        "--fail-on-new",
        action="store_true",
        help="exit 1 when there are new findings",
    )

    t = sub.add_parser(
        "trend", help="HTML trend page over several reports (oldest first)"
    )
    t.add_argument("reports", nargs="+")
    t.add_argument("-o", "--output", required=True, help="output HTML file")
    t.add_argument(
        "--labels", help="comma-separated run labels (default: file names)"
    )
    t.add_argument(
        "--block-depth",
        type=int,
        default=2,
        help="folders that name a block (default 2)",
    )

    args = ap.parse_args(list(argv) if argv is not None else None)
    try:
        if args.cmd == "merge":
            out = merge([load(p) for p in args.reports])
            write_json(out, args.output)
            if args.output != "-":
                n_rep = len(args.reports)
                n_viol = len(out["violations"])
                print(
                    f"Merged {n_rep} report(s): {n_viol} finding(s) -> "
                    f"{args.output}"
                )
            return 0

        if args.cmd == "diff":
            result = diff(load(args.old), load(args.new))
            for v in result["new"]:
                print(f"+ {describe(v)}")
            for v in result["fixed"]:
                print(f"- {describe(v)}")
            print(
                f"{len(result['new'])} new, {len(result['fixed'])} fixed, "
                f"{result['unchanged']} unchanged"
            )
            if args.json:
                write_json(result, args.json)
            return 1 if args.fail_on_new and result["new"] else 0

        reports = [load(p) for p in args.reports]
        labels = (
            args.labels.split(",")
            if args.labels
            else [Path(p).stem for p in args.reports]
        )
        if len(labels) != len(reports):
            ap.error(f"{len(labels)} label(s) for {len(reports)} report(s)")
        Path(args.output).write_text(
            trend_html(reports, labels, args.block_depth),
            encoding="utf-8",
        )
        print(f"Wrote trend over {len(reports)} run(s) to {args.output}")
        return 0
    except (OSError, ValueError, json.JSONDecodeError) as e:
        print(f"Error: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
