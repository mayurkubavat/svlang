#!/usr/bin/env python3
"""Lint the same SystemVerilog sources across multiple preprocessor configs.

Runs ``svlang lint`` once with the base arguments, then once per configured
define set (``--set`` / ``--auto``) or generic class stand-in specialization
(``--specializations``), merging findings and annotating which configurations
triggered each finding.

Usage::

    tools/quality/config_sweep.py --binary target/release/svlang --auto -- tb.sv
    tools/quality/config_sweep.py --specializations -- -f files.f
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

COND = re.compile(r"`(?:ifdef|ifndef|elsif)\s+(\w+)")
DEFINE = re.compile(r"`define\s+(\w+)")
SOURCE_EXT = {".sv", ".svh", ".v", ".vh"}

CLASS_HEAD = re.compile(
    r"\b(?:virtual\s+)?class\s+(?::\w+\s+)?(\w+)\s*#\s*\(", re.S
)
PACKAGE = re.compile(r"\bpackage\s+(\w+)\s*;|\bendpackage\b")
UNIT_END = re.compile(
    r"\b(?:module|interface|program|class|endclass|endmodule|"
    r"endinterface|endprogram)\b"
)
COMMENTS = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)
BUILTIN = re.compile(
    r"^(?:bit|logic|reg|byte|shortint|int|longint|integer|time|string|real|"
    r"shortreal|realtime)(?:\s+(?:signed|unsigned))?(?:\s*\[[^\]]*\])*$"
)
INCLUDE = re.compile(r'`include\s+"([^"]+)"')

SWEEP_TYPES = [
    ("int", "int"),
    ("string", "string"),
    ("logic8", "logic [7:0]"),
    ("real", "real"),
]
SWEEP_CLASS = ("object", "uvm_pkg::uvm_object")


def list_args(args: Sequence[str], depth: int = 0) -> List[str]:
    """Expand ``-f`` / ``-F`` filelists and environment variables in ``args``.

    Args:
        args: Raw CLI arguments passed after ``--``.
        depth: Current recursive filelist nesting depth.

    Returns:
        Flattened list of expanded arguments.

    """
    out: List[str] = []
    it = iter(args)
    for a in it:
        if a in ("-f", "-F") and depth < 8:
            lst = Path(os.path.expandvars(next(it, "")))
            if lst.is_file():
                words: List[str] = []
                text = lst.read_text(encoding="utf-8", errors="replace")
                for line in text.splitlines():
                    words += line.split("//")[0].split()
                rel: List[str] = []
                for w in words:
                    w = os.path.expandvars(w)
                    p = Path(w)
                    if not w.startswith(("-", "+")) and not p.is_absolute():
                        w = str(lst.parent / w)
                    elif w.startswith("+incdir+"):
                        dirs = [
                            d
                            if Path(d).is_absolute()
                            else str(lst.parent / d)
                            for d in w[len("+incdir+") :].split("+")
                            if d
                        ]
                        w = "+incdir+" + "+".join(dirs)
                    rel.append(w)
                out += list_args(rel, depth + 1)
        else:
            out.append(os.path.expandvars(a))
    return out


def source_files(args: Sequence[str]) -> List[Path]:
    """Return source file paths named in ``args`` after filelist expansion.

    Args:
        args: CLI arguments forwarded to ``svlang lint``.

    Returns:
        List of ``Path`` objects with SystemVerilog/Verilog extensions.

    """
    return [
        Path(a)
        for a in list_args(args)
        if not a.startswith(("-", "+")) and Path(a).suffix in SOURCE_EXT
    ]


def include_dirs(args: Sequence[str]) -> List[Path]:
    """Extract include search directories from ``-I`` and ``+incdir+`` flags.

    Args:
        args: CLI arguments forwarded to ``svlang lint``.

    Returns:
        List of include directory ``Path`` objects.

    """
    dirs: List[Path] = []
    it = iter(list_args(args))
    for a in it:
        if a in ("-I", "--incdir", "-i"):
            dirs.append(Path(next(it, ".")))
        elif a.startswith("+incdir+"):
            dirs += [Path(d) for d in a[len("+incdir+") :].split("+") if d]
    return dirs


def auto_macros(args: Sequence[str]) -> List[str]:
    """Discover macros tested by `` `ifdef ``/`` `ifndef `` but never defined.

    Args:
        args: CLI arguments forwarded to ``svlang lint``.

    Returns:
        Ordered list of external macro names (excluding ``UVM_*``).

    """
    files = source_files(args)
    for d in include_dirs(args):
        if d.is_dir():
            files += sorted(p for p in d.iterdir() if p.suffix in SOURCE_EXT)
    tested: List[str] = []
    defined = set()
    for f in files:
        if f.name.startswith("uvm_") or not f.is_file():
            continue
        text = f.read_text(encoding="utf-8", errors="replace")
        defined.update(DEFINE.findall(text))
        for m in COND.findall(text):
            if m not in tested:
                tested.append(m)
    return [m for m in tested if m not in defined and not m.startswith("UVM_")]


def split_top(text: str) -> List[str]:
    """Split a parameter list at top-level commas outside brackets.

    Args:
        text: Inside text of a ``#(...)`` parameter list.

    Returns:
        List of individual parameter declaration strings.

    """
    out: List[str] = []
    depth = 0
    cur = ""
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return out


def balanced(text: str, i: int) -> Optional[str]:
    """Return the substring inside balanced parentheses opening at ``text[i]``.

    Args:
        text: Full source text.
        i: Index of the opening ``'('`` character.

    Returns:
        Substring inside the balanced parentheses, or ``None`` if unbalanced.

    """
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "(":
            depth += 1
        elif text[j] == ")":
            depth -= 1
            if depth == 0:
                return text[i + 1 : j]
    return None


def user_texts(args: Sequence[str]) -> List[Tuple[Path, str, Optional[str]]]:
    """Read user sources and recursive includes with their enclosing package.

    Args:
        args: CLI arguments forwarded to ``svlang lint``.

    Returns:
        List of ``(file_path, comment_stripped_text, package_name)`` tuples.

    """
    dirs = include_dirs(args)
    out: List[Tuple[Path, str, Optional[str]]] = []
    seen = set()

    def visit(f: Path, pkg: Optional[str]) -> None:
        try:
            key = f.resolve()
        except OSError:
            return
        if key in seen or not f.is_file() or f.name.startswith("uvm_"):
            return
        seen.add(key)
        text = COMMENTS.sub(
            " ", f.read_text(encoding="utf-8", errors="replace")
        )
        out.append((f, text, pkg))
        for m in INCLUDE.finditer(text):
            here = pkg
            for p in PACKAGE.finditer(text[: m.start()]):
                here = p.group(1)
            for d in [f.parent, *dirs]:
                c = d / m.group(1)
                if c.is_file():
                    visit(c, here)
                    break

    for f in source_files(args):
        visit(f, None)
    return out


def generic_classes(
    args: Sequence[str],
) -> List[Tuple[Optional[str], str, List[Tuple[str, bool, bool, bool]]]]:
    """Find package- or ``$unit``-level parameterized classes in user sources.

    Args:
        args: CLI arguments forwarded to ``svlang lint``.

    Returns:
        List of ``(pkg, class_name, [(param, sweep, has_default, is_type)])``.

    """
    found: List[Tuple[Optional[str], str, List[Tuple[str, bool, bool, bool]]]] = []
    have = set()
    for _, text, outer in user_texts(args):
        for m in CLASS_HEAD.finditer(text):
            before = text[: m.start()]
            pkg = outer
            for p in PACKAGE.finditer(before):
                pkg = p.group(1)
            opened = 0
            for u in UNIT_END.finditer(before):
                w = u.group(0)
                opened += -1 if w.startswith("end") else 1
            if opened != 0 or re.search(r"\binterface\s*$", before[-20:]):
                continue
            inner = balanced(text, m.end() - 1)
            if inner is None:
                continue
            params: List[Tuple[str, bool, bool, bool]] = []
            kind_type = False
            for item in split_top(inner):
                item = item.strip()
                if not item:
                    continue
                words = re.match(
                    r"^(?:parameter\s+|localparam\s+)?(type\s+)?"
                    r"(.*?)(\w+)\s*(?:\[[^\]]*\]\s*)*(=.*)?$",
                    item,
                    re.S,
                )
                if not words:
                    continue
                if words.group(1):
                    kind_type = True
                elif words.group(2).strip() or item.startswith(
                    ("parameter", "localparam")
                ):
                    kind_type = False
                if item.startswith("localparam"):
                    continue
                default = (words.group(4) or "=")[1:].strip()
                sweep = kind_type and (
                    not default or BUILTIN.match(default) is not None
                )
                params.append(
                    (words.group(3), sweep, bool(words.group(4)), kind_type)
                )
            if (
                any(t for _, t, _, _ in params)
                and (pkg, m.group(1)) not in have
            ):
                have.add((pkg, m.group(1)))
                found.append((pkg, m.group(1), params))
    return found


def sweep_file(
    classes: Sequence[
        Tuple[Optional[str], str, List[Tuple[str, bool, bool, bool]]]
    ],
    type_text: str,
    path: Path,
) -> None:
    """Write a synthetic module instantiating generic classes with ``type_text``.

    Args:
        classes: Generic class specifications from :func:`generic_classes`.
        type_text: SystemVerilog stand-in type expression.
        path: Output file path for the generated module.

    """
    lines = [
        "// Generated by tools/quality/config_sweep.py --specializations.",
        "module __svlang_lint_spec_sweep;",
    ]
    for i, (pkg, cls, params) in enumerate(classes):
        assigns = []
        for name, sweep, has_default, is_type in params:
            if sweep:
                assigns.append(f".{name}({type_text})")
            elif not has_default:
                assigns.append(f".{name}({'int' if is_type else '1'})")
        name = f"{pkg}::{cls}" if pkg else cls
        lines.append(f"  {name} #({', '.join(assigns)}) h{i};")
    lines.append("endmodule")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def run(
    binary: str,
    args: Sequence[str],
    defines: Sequence[str],
    extra: Sequence[str] = (),
) -> Tuple[Optional[Dict[str, Any]], int, str]:
    """Run ``svlang lint --json -`` under one configuration.

    Args:
        binary: Path to ``svlang`` or ``svlang-lint``.
        args: Base CLI arguments.
        defines: Preprocessor defines enabled for this run.
        extra: Additional generated source files for this run.

    Returns:
        Tuple of ``(parsed_report_or_None, returncode, stderr_text)``.

    """
    base = [binary, "lint"] if Path(binary).stem == "svlang" else [binary]
    cmd = [*base, "--json", "-", *args, *extra]
    for d in defines:
        cmd += ["-D", d]
    res = subprocess.run(cmd, capture_output=True, text=True)
    try:
        return json.loads(res.stdout), res.returncode, res.stderr
    except json.JSONDecodeError:
        return None, res.returncode, res.stderr + res.stdout


def key(v: Dict[str, Any]) -> Tuple[str, str, int, int, str]:
    """Return deduplication key for a violation record.

    Args:
        v: Violation dictionary from JSON output.

    Returns:
        Tuple of ``(ruleId, file, line, column, message)``.

    """
    return (v["ruleId"], v["file"], v["line"], v["column"], v["message"])


def main() -> int:
    """CLI entry point for sweeping preprocessor and specialization configs.

    Returns:
        ``1`` if any configuration failed or emitted ERROR findings, else ``0``.

    """
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--binary", default="target/release/svlang")
    ap.add_argument(
        "--set",
        action="append",
        default=[],
        help="a configuration: comma-separated defines",
    )
    ap.add_argument(
        "--auto",
        action="store_true",
        help="add one configuration per `ifdef macro the sources test",
    )
    ap.add_argument(
        "--specializations",
        action="store_true",
        help="add one run per stand-in type for generic classes",
    )
    ap.add_argument(
        "--max",
        type=int,
        default=32,
        help="most configurations to run (default 32)",
    )
    ap.add_argument("--json", help="write the merged report here")
    ap.add_argument(
        "args", nargs=argparse.REMAINDER, help="-- then svlang-lint arguments"
    )
    opts = ap.parse_args()
    args = opts.args[1:] if opts.args[:1] == ["--"] else opts.args

    configs: List[Tuple[str, List[str], List[str]]] = [("default", [], [])]
    for s in opts.set:
        configs.append((s, [d.strip() for d in s.split(",") if d.strip()], []))
    if opts.auto:
        for m in auto_macros(args):
            if not any(c[1] == [m] for c in configs):
                configs.append((m, [m], []))

    with contextlib.ExitStack() as stack:
        if opts.specializations:
            classes = generic_classes(args)
            print(
                f"[config-sweep] {len(classes)} generic class(es) to "
                "specialize",
                file=sys.stderr,
            )
            if classes:
                tmp_dir = stack.enter_context(tempfile.TemporaryDirectory())
                uvm = any("uvm_pkg" in a for a in args) or any(
                    "uvm" in str(d).lower() for d in include_dirs(args)
                )
                sweep_list = SWEEP_TYPES + ([SWEEP_CLASS] if uvm else [])
                for tag, text in sweep_list:
                    f = Path(tmp_dir) / f"__svlang_lint_spec_sweep_{tag}.sv"
                    sweep_file(classes, text, f)
                    configs.append((f"T={text}", [], [str(f)]))
        configs = configs[: opts.max + 1]

        user_files = (
            {str(f.resolve()) for f, _, _ in user_texts(args)}
            if opts.specializations
            else None
        )
        merged: Dict[Tuple[str, str, int, int, str], Dict[str, Any]] = {}
        seen_in: Dict[Tuple[str, str, int, int, str], List[str]] = {}
        failed: List[str] = []
        for name, defines, extra in configs:
            rep, rc, err = run(opts.binary, args, defines, extra)
            if rep is None:
                failed.append(name)
                print(
                    f"[config-sweep] {name}: svlang-lint did not produce a "
                    f"report (rc={rc})\n{err.strip()}",
                    file=sys.stderr,
                )
                continue
            for v in rep.get("violations", []):
                if (
                    v["file"].startswith("<")
                    or "__svlang_lint_spec_sweep" in v["file"]
                ):
                    continue
                k = key(v)
                merged.setdefault(k, v)
                where = seen_in.setdefault(k, [])
                if name not in where:
                    where.append(name)

    names = [c[0] for c in configs]
    violations = []
    for k, v in merged.items():
        where = seen_in[k]
        v = dict(v)
        if len(where) < len(names) - len(failed):
            v["configurations"] = where
        violations.append(v)
    violations.sort(
        key=lambda v: (v["file"], v["line"], v["column"], v["ruleId"])
    )

    only = [
        v
        for v in violations
        if "configurations" in v and "default" not in v["configurations"]
    ]
    if user_files is not None:

        def in_user(v: Dict[str, Any]) -> bool:
            try:
                return str(Path(v["file"]).resolve()) in user_files or not v[
                    "configurations"
                ][0].startswith("T=")
            except OSError:
                return True

        violations = [
            v for v in violations if "configurations" not in v or in_user(v)
        ]
        only = [v for v in only if in_user(v)]
    print(f"[config-sweep] {len(names)} configuration(s): {', '.join(names)}")
    print(
        f"[config-sweep] {len(violations)} finding(s), {len(only)} only "
        "outside the default configuration"
    )
    for v in only:
        cfgs = ", ".join(v["configurations"])
        print(
            f"  {v['file']}:{v['line']}:{v['column']}: {v['ruleId']} "
            f"[{cfgs}] {v['message'][:140]}"
        )
    if opts.json:
        out = {
            "configurations": [
                {"name": n, "defines": d, "extra": e} for n, d, e in configs
            ],
            "failed": failed,
            "violations": violations,
        }
        Path(opts.json).write_text(
            json.dumps(out, indent=2) + "\n", encoding="utf-8"
        )
    errors = any(
        v.get("severity", "").lower() == "error" for v in violations
    )
    return 1 if failed or errors else 0


if __name__ == "__main__":
    sys.exit(main())
