#!/usr/bin/env python3
"""Measure which non-standard SystemVerilog probes each tool accepts.

Probes live in ``testdata/vendor/*.sv``; each is legal SystemVerilog except for
one non-standard construct.

Usage::

    tools/quality/vendor_table.py measure <tool> [--out DIR]
    tools/quality/vendor_table.py table [DIR]
    tools/quality/vendor_table.py slang-flags data/vendor/<tool>.json
"""

from __future__ import annotations

import datetime
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Callable, Dict, List, Tuple

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import REPO, find_svlang  # noqa: E402

PROBES = REPO / "testdata" / "vendor"
OUT = REPO / "data" / "vendor"
SLANG_CHECK = os.environ.get(
    "SLANG_COMPILE_CHECK", str(REPO / "build" / "svlang_compile_check")
)
SVLANG = find_svlang()

TOOLS: Dict[str, Tuple[List[str], Callable[[str], List[str]]]] = {
    "verilator": (
        ["verilator", "--version"],
        lambda f: [
            "verilator",
            "--lint-only",
            "-Wno-fatal",
            "--timing",
            "--top-module",
            "probe",
            f,
        ],
    ),
    "iverilog": (
        ["iverilog", "-V"],
        lambda f: ["iverilog", "-g2012", "-s", "probe", "-o", "a.out", f],
    ),
    "vcs": (
        ["vcs", "-ID"],
        lambda f: ["vcs", "-full64", "-sverilog", "-top", "probe", "-o", "simv", f],
    ),
    "xcelium": (
        ["xrun", "-version"],
        lambda f: ["xrun", "-sv", "-elaborate", "-top", "probe", f],
    ),
    "questa": (
        ["qrun", "-version"],
        lambda f: ["qrun", "-sv", "-optimize", "-top", "probe", f],
    ),
    "slang": ([SLANG_CHECK, "--version"], lambda f: [SLANG_CHECK, f]),
    "svlang": ([SVLANG, "--version"], lambda f: [SVLANG, "check", f]),
}


def probes() -> List[Tuple[str, Path, str, str]]:
    """Load all probe files under ``testdata/vendor/*.sv``.

    Returns:
        List of ``(stem, path, flag, description)`` tuples.

    """
    out = []
    for f in sorted(PROBES.glob("*.sv")):
        lines = f.read_text(encoding="utf-8").splitlines()
        flag = re.match(r"//\s*slang:\s*(\S+)", lines[0]) if lines else None
        what = lines[1].lstrip("/ ").strip() if len(lines) > 1 else ""
        out.append((f.stem, f, flag.group(1) if flag else "none", what))
    return out


def accepted(tool: str, res: subprocess.CompletedProcess[str]) -> bool:
    """Return ``True`` if ``tool`` accepted the probe compilation.

    Args:
        tool: Tool identifier key from :data:`TOOLS`.
        res: Completed subprocess result from running the tool.

    Returns:
        ``True`` when the tool exited cleanly without fatal errors.

    """
    text = res.stdout + res.stderr
    if tool == "verilator":
        return res.returncode == 0 and "%Error" not in text
    return res.returncode == 0


def first_error(text: str) -> str:
    """Extract and sanitize the first error line from tool output.

    Args:
        text: Combined stdout and stderr text.

    Returns:
        Sanitized first error line (up to 200 characters) or empty string.

    """
    prefix = str(REPO) + os.sep
    for line in text.splitlines():
        if re.search(r"error|Error|ERROR", line):
            clean = (
                re.sub(r"\x1b\[[0-9;]*m", "", line)
                .replace(prefix, "")
                .strip()
            )
            return clean[:200]
    return ""


def measure(tool: str, out_dir: Path) -> int:
    """Run all vendor probes through ``tool`` and write ``<tool>.json``.

    Args:
        tool: Tool identifier key from :data:`TOOLS`.
        out_dir: Destination directory for the measured JSON table.

    Returns:
        ``0`` on success, ``2`` if the tool cannot be executed.

    """
    ver_cmd, compile_cmd = TOOLS[tool]
    try:
        v = subprocess.run(ver_cmd, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        print(f"{tool}: cannot run {ver_cmd[0]}: {e}", file=sys.stderr)
        return 2
    raw_ver = (v.stdout or v.stderr).strip()
    version = raw_ver.splitlines()[0] if raw_ver else "unknown"
    if tool in ("svlang", "slang"):
        g = subprocess.run(
            ["git", "-C", str(REPO), "describe", "--always"],
            capture_output=True,
            text=True,
        )
        version = f"{tool} at {g.stdout.strip() or 'unknown commit'}"
    results = {}
    for name, f, _, _ in probes():
        with tempfile.TemporaryDirectory() as tmp:
            try:
                res = subprocess.run(
                    compile_cmd(str(f)),
                    capture_output=True,
                    text=True,
                    cwd=tmp,
                    timeout=300,
                )
            except subprocess.TimeoutExpired:
                results[name] = {"accepts": None, "message": "timed out"}
                continue
        ok = accepted(tool, res)
        rec: Dict[str, object] = {"accepts": ok}
        if not ok:
            rec["message"] = first_error(res.stdout + res.stderr)
        results[name] = rec
        print(f"{tool} {name}: {'accepts' if ok else 'rejects'}")
    out_dir.mkdir(parents=True, exist_ok=True)
    payload = {
        "tool": tool,
        "version": version,
        "measured": datetime.date.today().isoformat(),
        "_doc": (
            "Measured by tools/quality/vendor_table.py on testdata/vendor; "
            "do not edit by hand."
        ),
        "probes": results,
    }
    (out_dir / f"{tool}.json").write_text(
        json.dumps(payload, indent=1) + "\n", encoding="utf-8"
    )
    return 0


def table(dirs: Path) -> int:
    """Print a side-by-side Markdown comparison table for all JSON files.

    Args:
        dirs: Directory containing measured ``*.json`` tables.

    Returns:
        ``0`` on completion.

    """
    tabs = [
        json.loads(p.read_text(encoding="utf-8"))
        for p in sorted(dirs.glob("*.json"))
    ]
    head = (
        "| Probe | slang option | "
        + " | ".join(t["tool"] for t in tabs)
        + " |"
    )
    print(head)
    print("|" + "---|" * (2 + len(tabs)))
    mark = {True: "yes", False: "no", None: "?"}
    for name, _, flag, _ in probes():
        cells = [
            mark[t["probes"].get(name, {}).get("accepts")] for t in tabs
        ]
        print(f"| `{name}` | `{flag}` | " + " | ".join(cells) + " |")
    print()
    for t in tabs:
        print(f"- {t['tool']}: {t['version']} (measured {t['measured']})")
    return 0


def slang_flags(path: str) -> int:
    """Print compatibility flags corresponding to accepted probes in ``path``.

    Args:
        path: Path to a measured ``data/vendor/<tool>.json`` file.

    Returns:
        ``0`` on completion.

    """
    t = json.loads(Path(path).read_text(encoding="utf-8"))
    flags = [
        flag
        for name, _, flag, _ in probes()
        if flag != "none" and t["probes"].get(name, {}).get("accepts")
    ]
    print(" ".join(flags))
    return 0


def main() -> int:
    """CLI entry point for measuring or printing vendor probe tables.

    Returns:
        ``0`` on success, ``2`` on invalid arguments or missing tool binary.

    """
    a = sys.argv[1:]
    if a[:1] == ["measure"] and len(a) >= 2 and a[1] in TOOLS:
        out = OUT
        if "--out" in a:
            idx = a.index("--out")
            if idx + 1 >= len(a):
                print("error: --out requires a directory path", file=sys.stderr)
                return 2
            out = Path(a[idx + 1])
        return measure(a[1], out)
    if a[:1] == ["table"]:
        return table(Path(a[1]) if len(a) > 1 else OUT)
    if a[:1] == ["slang-flags"] and len(a) == 2:
        return slang_flags(a[1])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
