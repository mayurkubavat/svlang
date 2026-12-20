#!/usr/bin/env python3
"""Front-end census: lower every module of open RTL designs and rank blockers.

Usage::

    tools/quality/census.py fetch  <dir>   # clone pinned designs into <dir>
    tools/quality/census.py run    <dir>   # lower modules -> results.jsonl
    tools/quality/census.py report <dir>   # print ranked Markdown report

Environment: ``SVLANG`` picks the ``svlang`` binary (default
``target/release/svlang``); ``SLANG`` picks an optional reference front end.
"""

from __future__ import annotations

import argparse
import collections
import concurrent.futures
import datetime
import fnmatch
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time
from typing import Any, Dict, Iterator, List, Optional, Sequence, Set, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.dirname(HERE)
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import REPO as REPO_PATH  # noqa: E402
from _common import find_svlang, limit_child  # noqa: E402

REPO = str(REPO_PATH)
CORPUS_JSON = os.path.join(HERE, "census_corpus.json")

SOURCE_EXT = (".sv", ".v")
HEADER_EXT = (".svh", ".vh", ".h", ".inc", ".svi", ".vi")
SKIP_DIR = re.compile(
    r"(^|/)(dv|tb|tbs|test|tests|testing|testbench|testbenches|bench|sim|"
    r"simulation|fpv|formal|verif|verification|uvm|uvmt|lint|syn|synth|doc|"
    r"docs|example|examples|scripts|util|sva|bhv|\.git|\.github)(/|$)"
)

COMMENT_OR_STRING = re.compile(
    r'"(?:\\.|[^"\\\n])*"|//[^\n]*|/\*.*?\*/', re.S
)
INCLUDE = re.compile(r'`include\s+"([^"]+)"')
DEFINITION = re.compile(
    r"^[ \t]*(module|macromodule|interface|package|program|primitive)[ \t]+"
    r"(?:(?:static|automatic)[ \t]+)?([A-Za-z_][A-Za-z0-9_$]*)",
    re.M,
)
END_MODULE = re.compile(r"\bendmodule\b")
IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_$]*")
REFERENCE_FLAGS = ["--quiet", "--error-limit=5", "--timescale=1ns/1ps"]
REFERENCE_COMPAT = "--compat=vcs"
SELF_CHECK = re.compile(
    r"^immediate (assertion|assumption) in initial block is false"
)


def load_corpus() -> List[Dict[str, Any]]:
    """Load the pinned RTL census corpus manifest from ``census_corpus.json``.

    Returns:
        List of design manifest dictionaries.

    """
    with open(CORPUS_JSON, encoding="utf-8") as f:
        return json.load(f)["designs"]


def git(args: List[str], cwd: str) -> str:
    """Run a ``git`` subcommand in ``cwd`` and return trimmed stdout.

    Args:
        args: Arguments passed after ``git``.
        cwd: Working directory for the command.

    Returns:
        Stripped stdout text.

    """
    return subprocess.run(
        ["git", *args], cwd=cwd, check=True, capture_output=True, text=True
    ).stdout.strip()


# ---------------------------------------------------------------- fetch


def fetch(out: str, only: List[str]) -> None:
    """Clone or update pinned corpus designs under ``out`` and apply patches.

    Args:
        out: Target workspace directory outside this repository.
        only: Optional list of design names to restrict fetching to.

    """
    os.makedirs(out, exist_ok=True)
    for d in load_corpus():
        if only and d["name"] not in only:
            continue
        dest = os.path.join(out, d["name"])
        if not os.path.isdir(os.path.join(dest, ".git")):
            os.makedirs(dest, exist_ok=True)
            git(["init", "-q"], dest)
            git(["remote", "add", "origin", d["repo"]], dest)
        head = subprocess.run(
            ["git", "rev-parse", "--verify", "-q", "HEAD"],
            cwd=dest,
            capture_output=True,
            text=True,
        )
        have = head.stdout.strip() if head.returncode == 0 else ""
        want = d.get("rev") or "HEAD"
        if not have or (have != want and d.get("rev")):
            git(["fetch", "-q", "--depth", "1", "origin", want], dest)
            git(["checkout", "-q", "--detach", "FETCH_HEAD"], dest)
            have = git(["rev-parse", "HEAD"], dest)
        patch = os.path.join(HERE, "census_patches", d["name"] + ".patch")
        note = ""
        if os.path.isfile(patch):
            git(["checkout", "-q", "--", "."], dest)
            git(["apply", "--whitespace=nowarn", patch], dest)
            note = "  (patched)"
        print(f"{d['name']:16} {have}{note}")


# ---------------------------------------------------------------- scan


class SourceFile:
    """Scanned SystemVerilog source file storing definitions, includes, and IDs."""

    __slots__ = ("path", "defs", "modules", "idents", "includes")

    def __init__(self, path: str, names: Sequence = ()) -> None:
        """Scan ``path`` for module/package/interface defs, includes, and IDs.

        Args:
            path: Filesystem path to the source file.
            names: Optional ``(regex, expansion)`` pairs for macro-named modules.

        """
        self.path = path
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                text = f.read()
        except OSError:
            text = ""
        nocomment = COMMENT_OR_STRING.sub(
            lambda m: (
                m.group(0)
                if m.group(0)[0] == '"'
                else re.sub(r"[^\n]", " ", m.group(0))
            ),
            text,
        )
        self.includes: List[str] = INCLUDE.findall(nocomment)
        code = COMMENT_OR_STRING.sub(
            lambda m: re.sub(r"[^\n]", " ", m.group(0)), text
        )
        self.defs: List[Tuple[str, str]] = []
        self.modules: List[Tuple[str, int, int]] = []
        seen: Set[str] = set()
        for m in DEFINITION.finditer(code):
            kind, name = m.group(1), m.group(2)
            if kind == "interface" and name == "class":
                continue
            if name in seen:
                continue
            seen.add(name)
            self.defs.append((kind, name))
            if kind in ("module", "macromodule"):
                start = code.count("\n", 0, m.start()) + 1
                end_m = END_MODULE.search(code, m.end())
                end = (
                    code.count("\n", 0, end_m.start()) + 1
                    if end_m
                    else code.count("\n") + 1
                )
                self.modules.append((name, start, end))
        self.idents: Set[str] = set(IDENT.findall(code))
        for pattern, template in names:
            self.idents.update(
                m.expand(template) for m in re.finditer(pattern, code)
            )


def expand(base: str, patterns: List[str]) -> List[str]:
    """Expand glob patterns relative to ``base``, walking matched directories.

    Args:
        base: Base directory path.
        patterns: Relative glob patterns.

    Returns:
        Ordered list of matched file paths.

    """
    out: List[str] = []
    for pat in patterns:
        for hit in sorted(glob.glob(os.path.join(base, pat), recursive=True)):
            if os.path.isdir(hit):
                for root, dirs, files in os.walk(hit):
                    dirs.sort()
                    for f in sorted(files):
                        out.append(os.path.join(root, f))
            else:
                out.append(hit)
    return out


class Design:
    """Scanned corpus design mapping definitions, headers, and closures."""

    def __init__(self, entry: Dict[str, Any], base: str) -> None:
        """Index RTL sources, dependencies, and headers for one corpus entry.

        Args:
            entry: Design dictionary from ``census_corpus.json``.
            base: Root directory holding fetched corpus checkouts.

        """
        self.entry = entry
        self.name: str = entry["name"]
        self.dir = os.path.join(base, self.name)
        self.base = base
        exclude = [re.compile(x) for x in entry.get("exclude", [])]

        def keep(path: str, root_dir: str) -> bool:
            rel = os.path.relpath(path, self.dir)
            if any(x.search(rel) for x in exclude):
                return False
            inner = (
                os.path.relpath(path, root_dir)
                if os.path.isdir(root_dir)
                else ""
            )
            return not SKIP_DIR.search(os.path.dirname(inner))

        def collect(patterns: List[str], anchor: str) -> List[str]:
            got: List[str] = []
            for pat in patterns:
                for hit in sorted(
                    glob.glob(os.path.join(anchor, pat), recursive=True)
                ):
                    for p in expand(anchor, [os.path.relpath(hit, anchor)]):
                        if p.endswith(SOURCE_EXT) and keep(p, hit):
                            got.append(p)
            return list(dict.fromkeys(got))

        self.root_files = collect(entry["roots"], self.dir)
        dep_files = [
            p
            for p in collect(entry.get("deps", []), self.dir)
            if p not in set(self.root_files)
        ]
        self.names = [(re.compile(a), b) for a, b in entry.get("names", [])]
        self.files = {
            p: SourceFile(p, self.names) for p in self.root_files + dep_files
        }

        self.headers: Dict[str, List[str]] = collections.defaultdict(list)
        header_dirs = {self.dir}
        for pat in entry.get("deps", []):
            if pat.startswith("../"):
                header_dirs.add(os.path.join(base, pat.split("/")[1]))
        for hd in sorted(header_dirs):
            for root, dirs, files in os.walk(hd):
                dirs[:] = sorted(x for x in dirs if x != ".git")
                for f in sorted(files):
                    self.headers[f].append(os.path.join(root, f))
        self.header_cache: Dict[str, Tuple[Set[str], Set[str]]] = {}

        self.defs: Dict[str, List[str]] = collections.defaultdict(list)
        for p, sf in self.files.items():
            for _, name in sf.defs:
                self.defs[name].append(p)
        self.prefer: List[str] = entry.get("prefer", [])

    def rel(self, path: str) -> str:
        """Return ``path`` relative to the census base directory.

        Args:
            path: Absolute file path.

        Returns:
            Relative path string.

        """
        return os.path.relpath(path, self.base)

    def resolve_include(self, name: str, from_file: str) -> Optional[str]:
        """Resolve an `` `include `` target beside ``from_file`` or by suffix.

        Args:
            name: Include path string from the directive.
            from_file: Path of the file containing the directive.

        Returns:
            Resolved header path, or ``None`` if not found.

        """
        beside = os.path.normpath(
            os.path.join(os.path.dirname(from_file), name)
        )
        if os.path.isfile(beside):
            return beside
        cands = [
            p
            for p in self.headers.get(os.path.basename(name), [])
            if p.endswith("/" + name.lstrip("./"))
        ]
        if not cands:
            return None
        return self.pick(cands, from_file)

    def pick(self, cands: List[str], from_file: str) -> str:
        """Choose among multiple candidate files by preference or proximity.

        Args:
            cands: Non-empty list of candidate file paths.
            from_file: Referencing source file path.

        Returns:
            Best matching candidate file path.

        """
        if len(cands) == 1:
            return cands[0]
        for pat in self.prefer:
            for c in cands:
                if fnmatch.fnmatch(os.path.relpath(c, self.dir), pat):
                    return c
        here = os.path.dirname(from_file).split(os.sep)

        def nearness(c: str) -> Tuple[int, int, str]:
            parts = os.path.dirname(c).split(os.sep)
            n = 0
            while n < min(len(parts), len(here)) and parts[n] == here[n]:
                n += 1
            return (-n, len(parts), c)

        return min(cands, key=nearness)

    def needs(self, path: str) -> Tuple[Set[str], Set[str]]:
        """Return identifiers used and include dirs needed by ``path``.

        Args:
            path: Source or header file path.

        Returns:
            Tuple of ``(identifiers_set, include_dirs_set)``.

        """
        if path in self.header_cache:
            return self.header_cache[path]
        self.header_cache[path] = (set(), set())
        sf = self.files.get(path) or SourceFile(path, self.names)
        idents, incdirs = set(sf.idents), set()
        for inc in sf.includes:
            target = self.resolve_include(inc, path)
            if not target:
                continue
            suffix = inc.lstrip("./")
            if target.endswith(suffix):
                incdirs.add(os.path.normpath(target[: -len(suffix)]) or "/")
            sub_idents, sub_dirs = self.needs(target)
            idents |= sub_idents
            incdirs |= sub_dirs
        self.header_cache[path] = (idents, incdirs)
        return idents, incdirs

    def closure(self, path: str) -> Tuple[List[str], List[str]]:
        """Compute dependency-ordered files and include dirs for ``path``.

        Args:
            path: Top module source file path.

        Returns:
            Tuple of ``(ordered_files, sorted_incdirs)``.

        """
        order: List[str] = []
        incdirs: Set[str] = set()
        state: Dict[str, int] = {}

        def visit(p: str) -> None:
            if p in state:
                return
            state[p] = 1
            idents, dirs = self.needs(p)
            incdirs.update(dirs)
            own = (
                {name for _, name in self.files[p].defs}
                if p in self.files
                else set()
            )
            for name in sorted(idents & self.defs.keys()):
                if name in own:
                    continue
                visit(self.pick(self.defs[name], p))
            order.append(p)

        sys.setrecursionlimit(10000)
        visit(path)
        return order, sorted(incdirs)

    def units(self) -> Iterator[Tuple[str, str]]:
        """Yield ``(module_name, file_path)`` for every measured module.

        Yields:
            Tuples of ``(module_name, path)``.

        """
        for p in self.root_files:
            for name, _, _ in self.files[p].modules:
                yield name, p

    def owner(self, path: str, line: int) -> str:
        """Return the module containing ``line`` in ``path``, or its basename.

        Args:
            path: Source file path.
            line: 1-based line number.

        Returns:
            Enclosing module name or file basename.

        """
        sf = self.files.get(path)
        if sf:
            for name, start, end in sf.modules:
                if start <= line <= end:
                    return name
        return os.path.basename(path)


# ---------------------------------------------------------------- run


def run_tool(
    cmd: List[str], timeout: int, mem_gb: float
) -> Tuple[Optional[int], str, str, float]:
    """Run an external tool under timeout and cross-platform resource caps.

    Args:
        cmd: Subprocess command argv.
        timeout: Maximum wall-clock seconds.
        mem_gb: Virtual memory cap in gigabytes (ignored on macOS).

    Returns:
        Tuple of ``(returncode_or_None, stdout, stderr, elapsed_seconds)``.

    """
    t0 = time.time()
    try:
        p = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            errors="replace",
            timeout=timeout,
            preexec_fn=limit_child(mem_gb),
        )
        return p.returncode, p.stdout, p.stderr, time.time() - t0
    except subprocess.TimeoutExpired:
        return None, "", "", time.time() - t0


def measure(
    design: Design,
    module: str,
    path: str,
    plan: Tuple[List[str], List[str]],
    tools: Dict[str, Optional[str]],
    opts: argparse.Namespace,
) -> Dict[str, Any]:
    """Lower one top module and classify its outcome.

    Args:
        design: Parent :class:`Design` index.
        module: Top module name.
        path: Source file defining ``module``.
        plan: Tuple of ``(files, incdirs)`` closure.
        tools: Mapping of ``"svlang"`` and optional ``"slang"`` executables.
        opts: Parsed CLI options.

    Returns:
        Result record dictionary serialized to ``results.jsonl``.

    """
    files, incdirs = plan
    extra_inc = [
        os.path.join(design.dir, x) for x in design.entry.get("incdirs", [])
    ]
    args = [f"+incdir+{d}" for d in incdirs + extra_inc]
    defines = design.entry.get("defines", []) + opts.define
    args += [f"+define+{x}" for x in defines]
    params = design.entry.get("params", {}).get(module, [])
    args += [x for p in params for x in ("-G", p)]
    rec: Dict[str, Any] = {
        "design": design.name,
        "module": module,
        "file": design.rel(path),
        "files": len(files),
    }
    if params:
        rec["params"] = params

    svlang_bin = tools["svlang"] or ""
    code, out, err, secs = run_tool(
        [svlang_bin, "stages", *opts.flag, *args, "-top", module, *files],
        opts.timeout,
        opts.mem,
    )
    rec["seconds"] = round(secs, 2)
    try:
        got = json.loads(out)
    except ValueError:
        got = {}
    diags = []
    for d in got.get("diagnostics", []):
        f = os.path.abspath(d["file"]) if d["file"] else path
        diags.append(
            {
                "stage": d["stage"],
                "kind": d["kind"],
                "message": d["message"].replace(design.base + os.sep, ""),
                "file": design.rel(f),
                "line": d["line"],
                "owner": design.owner(f, d["line"]) if d["file"] else module,
            }
        )
    rec["diags"] = diags[:50]
    rec["diag_count"] = len(diags)
    rec["instantiates"] = sorted(set(got.get("modules", [])) - {module})
    rec["stage"] = got.get("blocked_at")
    for key in ("peak_rss_kb", "netlist", "btor2"):
        if key in got:
            rec[key] = got[key]
    if "seconds" in got:
        rec["stage_seconds"] = got["seconds"]
    lowered = bool(got) and got.get("blocked_at") in (None, "btor2")
    if got.get("blocked_at") == "btor2":
        clocks = got.get("clocks", [])
        setup = ["--properties", "--both-edges"] + [
            x for c in clocks if len(clocks) > 1 for x in ("--clock", c)
        ]
        _, out2, _, _ = run_tool(
            [
                svlang_bin,
                "stages",
                *opts.flag,
                *setup,
                *args,
                "-top",
                module,
                *files,
            ],
            opts.timeout,
            opts.mem,
        )
        try:
            got2 = json.loads(out2)
        except ValueError:
            got2 = {"blocked_at": "?", "diagnostics": [{"message": "no result"}]}
        rec["btor2_setup"] = {
            "written": got2.get("blocked_at") is None,
            "clocks": len(clocks),
            "messages": [
                d["message"].replace(design.base + os.sep, "")
                for d in got2.get("diagnostics", [])
            ][:5],
        }

    if code is None:
        rec["outcome"] = "timeout"
    elif lowered:
        rec["outcome"] = "lowered"
    elif got and diags:
        rec["outcome"] = (
            "unsupported"
            if all(d["kind"] == "unsupported" for d in diags)
            else "error"
        )
    elif "memory allocation of" in err:
        rec["outcome"] = "memout"
    else:
        rec["outcome"] = "crash"
        lines = [
            x.strip()
            for x in err.splitlines()
            if x.strip() and not x.startswith("note: ")
        ]
        at = next((i for i, x in enumerate(lines) if "panicked at" in x), None)
        msg = (
            lines[at + 1]
            if at is not None and at + 1 < len(lines)
            else lines[-1]
            if lines
            else ""
        )
        where = (
            re.sub(r"^.*panicked at ", "", lines[at]).rstrip(":")
            if at is not None
            else ""
        )
        rec["crash"] = {"exit": code, "message": msg, "where": where}

    if tools["slang"] and rec["outcome"] in ("error", "lowered"):
        sl = [tools["slang"], *REFERENCE_FLAGS, "--top", module]
        sl += [x for d in incdirs + extra_inc for x in ("-I", d)]
        sl += [x for d in defines for x in ("-D", d)]
        sl += [x for p in params for x in ("-G", p)]
        scode, sout, serr, _ = run_tool([*sl, *files], opts.timeout, opts.mem)
        if scode is None:
            rec["reference"] = "timeout"
        elif scode == 0:
            rec["reference"] = "accepts"
        else:
            rec["reference"] = "rejects"
            first = next(
                (x for x in (sout + serr).splitlines() if ": error: " in x), ""
            )
            m = re.match(r"^(.*?):(\d+):(\d+): error: (.*)$", first)
            if m:
                rec["reference_error"] = {
                    "file": design.rel(os.path.abspath(m.group(1))),
                    "line": int(m.group(2)),
                    "message": m.group(4).replace(design.base + os.sep, ""),
                }
            ccode, _, _, _ = run_tool(
                [sl[0], REFERENCE_COMPAT, *sl[1:], *files],
                opts.timeout,
                opts.mem,
            )
            rec["reference_compat"] = "accepts" if ccode == 0 else "rejects"
        if rec["outcome"] == "error":
            rec["outcome"] = {
                "accepts": "rejected",
                "rejects": "invalid",
            }.get(rec["reference"], "error")
            if (
                rec["outcome"] == "invalid"
                and rec.get("reference_compat") == "accepts"
                and module not in design.entry.get("default_only", [])
            ):
                rec["outcome"] = "nonstandard"
            if rec["outcome"] == "rejected" and all(
                SELF_CHECK.search(d["message"]) for d in diags
            ):
                rec["outcome"] = "invalid"
        elif rec["reference"] == "rejects":
            rec["outcome"] = "accepted"
    return rec


def find_tools() -> Dict[str, Optional[str]]:
    """Locate the ``svlang`` binary and optional reference front end.

    Returns:
        Dictionary with ``"svlang"`` and ``"slang"`` paths.

    """
    svlang = find_svlang()
    if not os.path.isfile(svlang):
        sys.exit(
            f"error: {svlang} not found; cargo build --release -p svlang-cli, "
            "or set SVLANG"
        )
    slang = os.environ.get("SLANG") or shutil.which("slang")
    if not slang:
        print(
            "note: no reference front end (set SLANG); rejected and invalid "
            "are reported as error",
            file=sys.stderr,
        )
    return {"svlang": svlang, "slang": slang}


def run(base: str, only: List[str], opts: argparse.Namespace) -> None:
    """Run the census across fetched designs and write ``results.jsonl``.

    Args:
        base: Root directory holding fetched corpus checkouts.
        only: Optional subset of design names to re-run.
        opts: Parsed CLI options.

    """
    tools = find_tools()
    rev = subprocess.run(
        ["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True
    ).stdout.strip()
    dirty = subprocess.run(
        ["git", "status", "--porcelain", "crates"],
        cwd=REPO,
        capture_output=True,
        text=True,
    ).stdout
    out_path = opts.output or os.path.join(base, "results.jsonl")
    kept: List[str] = []
    if only and os.path.isfile(out_path):
        with open(out_path, encoding="utf-8") as f:
            kept = [
                line
                for line in f
                if '"design"' in line and json.loads(line)["design"] not in only
            ]
    tmp = out_path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as out:
        meta: Dict[str, Any] = {
            "svlang": rev + ("+local" if dirty.strip() else ""),
            "date": datetime.date.today().isoformat(),
            "timeout": opts.timeout,
            "mem": opts.mem,
        }
        if opts.define:
            meta["defines"] = opts.define
        if opts.flag:
            meta["flags"] = opts.flag
        if tools["slang"]:
            v = subprocess.run(
                [tools["slang"], "--version"], capture_output=True, text=True
            ).stdout.strip()
            meta["reference"] = v + " " + " ".join(REFERENCE_FLAGS[2:])
        out.write(json.dumps({"meta": meta}) + "\n")
        out.writelines(kept)
        for entry in load_corpus():
            if only and entry["name"] not in only:
                continue
            if not os.path.isdir(os.path.join(base, entry["name"])):
                print(
                    f"{entry['name']}: not fetched, skipped", file=sys.stderr
                )
                continue
            t0 = time.time()
            design = Design(entry, base)
            units = [
                (name, path, design.closure(path))
                for name, path in design.units()
            ]
            tally: collections.Counter = collections.Counter()
            with concurrent.futures.ThreadPoolExecutor(opts.jobs) as pool:
                for rec in pool.map(
                    lambda u: measure(design, u[0], u[1], u[2], tools, opts),
                    units,
                ):
                    tally[rec["outcome"]] += 1
                    out.write(json.dumps(rec, sort_keys=True) + "\n")
            out.flush()
            summary = ", ".join(
                f"{k} {v}" for k, v in sorted(tally.items())
            )
            print(
                f"{design.name:16} {len(units):5} modules in "
                f"{time.time() - t0:5.0f}s: {summary}",
                file=sys.stderr,
            )
    os.replace(tmp, out_path)


# ---------------------------------------------------------------- report

QUOTED = re.compile(r"'([^']*)'")
SYNTAX_KIND = re.compile(r"^[A-Z][a-z]+(?:[A-Z][a-z]*)+$")
NORMALIZE = [
    (re.compile(r"\(first driven at [^)]*\)"), ""),
    (re.compile(r"(combinational loop detected): .*"), r"\1"),
    (
        re.compile(
            r"(unknown macro or directive|"
            r"unknown macro or compiler directive) \S+"
        ),
        r"\1",
    ),
    (re.compile(r'"[^"]*"'), '"…"'),
    (re.compile(r"\b\d+\b"), "N"),
    (re.compile(r"\s+"), " "),
]


def construct(message: str) -> str:
    """Normalize a diagnostic message by stripping design-specific names.

    Args:
        message: Raw diagnostic string.

    Returns:
        Normalized diagnostic key suitable for grouping.

    """
    key = QUOTED.sub(
        lambda m: (
            m.group(0)
            if SYNTAX_KIND.match(m.group(1)) or " " in m.group(1)
            else "'…'"
        ),
        message,
    )
    for pat, sub in NORMALIZE:
        key = pat.sub(sub, key)
    return key.strip()


def code(text: str) -> str:
    """Wrap ``text`` in a Markdown inline code span, escaping pipe characters.

    Args:
        text: Code snippet string.

    Returns:
        Markdown inline code span.

    """
    text = text.replace("|", "\\|")
    return f"`` {text} ``" if "`" in text else f"`{text}`"


def source_line(base: str, rel: str, line: int) -> str:
    """Fetch and truncate one source line for example tables.

    Args:
        base: Root census workspace directory.
        rel: File path relative to ``base``.
        line: 1-based line number.

    Returns:
        Single-line snippet (up to 110 characters) or empty string.

    """
    try:
        with open(
            os.path.join(base, rel), encoding="utf-8", errors="replace"
        ) as f:
            for i, text in enumerate(f, 1):
                if i == line:
                    text = " ".join(text.split())
                    return text if len(text) <= 110 else text[:107] + "..."
    except OSError:
        pass
    return ""


def md(text: str) -> str:
    """Escape Markdown table pipes in ``text``.

    Args:
        text: Raw cell text.

    Returns:
        Pipe-escaped Markdown text.

    """
    return text.replace("|", "\\|")


def report(base: str, opts: argparse.Namespace) -> None:
    """Print the ranked Markdown census report from ``results.jsonl``.

    Args:
        base: Root census workspace directory.
        opts: Parsed CLI options.

    """
    path = opts.output or os.path.join(base, "results.jsonl")
    meta: Dict[str, Any] = {}
    recs: List[Dict[str, Any]] = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            r = json.loads(line)
            if "meta" in r:
                meta = r["meta"]
            else:
                recs.append(r)
    corpus = {d["name"]: d for d in load_corpus()}
    outcomes = [
        "lowered",
        "unsupported",
        "rejected",
        "crash",
        "memout",
        "timeout",
        "accepted",
        "nonstandard",
        "invalid",
        "error",
    ]
    per_design: Dict[str, collections.Counter] = collections.defaultdict(
        collections.Counter
    )
    for r in recs:
        per_design[r["design"]][r["outcome"]] += 1
    total: collections.Counter = collections.Counter()
    for c in per_design.values():
        total.update(c)
    used = [o for o in outcomes if total[o]]

    in_design_ok: Dict[str, Set[str]] = collections.defaultdict(set)
    in_design_blocked: Dict[str, Set[str]] = collections.defaultdict(set)
    for r in recs:
        if r["outcome"] == "lowered":
            in_design_ok[r["design"]].update(r["instantiates"])
        elif r["outcome"] in ("unsupported", "rejected"):
            in_design_blocked[r["design"]].update(
                d["owner"] for d in r["diags"]
            )

    w = sys.stdout.write
    w("# Front-end census\n\n")
    w(
        "What happens when every module of a set of open RTL designs is made "
        "a top and lowered to\n"
        "the word-level netlist (`tools/quality/census.py`, designs in "
        "`tools/quality/census_corpus.json`).\n"
        f"svlang `{meta.get('svlang', '?')[:12]}`, {meta.get('date', '')}"
        + (
            f", reference front end {meta['reference']}"
            if meta.get("reference")
            else ""
        )
        + (
            f", with `{' '.join(meta['defines'])}` defined"
            if meta.get("defines")
            else ""
        )
        + (f", with `{' '.join(meta['flags'])}`" if meta.get("flags") else "")
        + ". Regenerate after a fix; the designs are kept outside the "
        "repository.\n\n"
    )
    measured = sum(
        total[o] for o in used if o not in ("invalid", "nonstandard")
    )
    w(
        f"{sum(total.values())} modules. {total['invalid']} cannot stand "
        "alone as a top (see *Invalid as a top*)"
        + (
            f" and {total['nonstandard']} are not standard SystemVerilog "
            "(see *Not standard SystemVerilog*)"
            if total["nonstandard"]
            else ""
        )
        + f", which leaves {measured} measured: **{total['lowered']} lowered "
        f"({100 * total['lowered'] / max(measured, 1):.1f}%)**, "
        f"{total['unsupported']} unsupported, {total['rejected']} wrongly "
        f"rejected, {total['crash']} crashes, {total['memout']} out of "
        f"memory, {total['timeout']} timeouts, {total['accepted']} lowered "
        "although the reference rejects the input.\n\n"
    )

    blamed = [r for r in recs if r["outcome"] in ("unsupported", "rejected")]
    by_stage = collections.Counter(r.get("stage") or "?" for r in blamed)
    if blamed and "?" not in by_stage:
        stages_text = ", ".join(
            f"{by_stage[st]} at {st}"
            for st in ("parse", "elaborate", "lower")
            if by_stage[st]
        )
        w(f"Where the unsupported and wrongly rejected ones stop: {stages_text}. ")
        low = [r for r in recs if r["outcome"] in ("lowered", "accepted")]
        refused = [r for r in low if r.get("stage") == "btor2"]
        with_setup = sum(
            1 for r in refused if r.get("btor2_setup", {}).get("written")
        )
        w(
            f"Of the {len(low)} netlists, the Btor2 writer takes "
            f"{len(low) - len(refused)} as they are, {with_setup} more once "
            f"it is told the clocks, and refuses {len(refused) - with_setup} "
            "(see *Lowered, not written as Btor2*).\n\n"
        )

    for path2 in opts.variant:
        vmeta: Dict[str, Any] = {}
        vtotal: collections.Counter = collections.Counter()
        with open(path2, encoding="utf-8") as f:
            for line in f:
                r = json.loads(line)
                if "meta" in r:
                    vmeta = r["meta"]
                else:
                    vtotal[r["outcome"]] += 1
        how = " ".join(
            [f"`{x}`" for x in vmeta.get("flags", [])]
            + [f"`+define+{x}`" for x in vmeta.get("defines", [])]
        )
        vmeasured = (
            sum(vtotal.values()) - vtotal["invalid"] - vtotal["nonstandard"]
        )
        pct = 100 * vtotal["lowered"] / max(vmeasured, 1)
        w(
            f"With {how or 'the same settings'}: {vtotal['lowered']} of "
            f"{vmeasured} lowered ({pct:.1f}%), {vtotal['unsupported']} "
            f"unsupported, {vtotal['rejected']} wrongly rejected.\n\n"
        )

    w("## Designs\n\n")
    w(
        "| design | commit | license | modules | "
        + " | ".join(used)
        + " | lowered of measured |\n"
    )
    w(
        "| --- | --- | --- | ---: | "
        + " | ".join("---:" for _ in used)
        + " | ---: |\n"
    )
    for name in corpus:
        c = per_design.get(name)
        if not c:
            continue
        n = sum(c.values())
        m = n - c["invalid"] - c["nonstandard"]
        d = corpus[name]
        w(
            f"| [{name}]({d['repo']}) | `{d['rev'][:10]}` | {d['license']} | "
            f"{n} | "
            + " | ".join(str(c[o]) for o in used)
            + f" | {100 * c['lowered'] / max(m, 1):.0f}% |\n"
        )
    w(
        f"| **all** | | | {sum(total.values())} | "
        + " | ".join(str(total[o]) for o in used)
        + f" | {100 * total['lowered'] / max(measured, 1):.0f}% |\n\n"
    )

    def ranked(
        title: str, intro: str, want: Set[str], kinds: Set[str]
    ) -> None:
        blocked: Dict[str, Set[Tuple[str, str]]] = collections.defaultdict(set)
        sole: collections.Counter = collections.Counter()
        owners: Dict[str, Set[Tuple[str, str]]] = collections.defaultdict(set)
        designs: Dict[str, Set[str]] = collections.defaultdict(set)
        example: Dict[str, Tuple[int, Dict[str, Any]]] = {}
        for r in recs:
            if r["outcome"] not in want:
                continue
            keys = set()
            for d in r["diags"]:
                if d["kind"] not in kinds:
                    continue
                k = construct(d["message"])
                keys.add(k)
                blocked[k].add((r["design"], r["module"]))
                owners[k].add((r["design"], d["owner"]))
                designs[k].add(r["design"])
                if k not in example or r["files"] < example[k][0]:
                    example[k] = (r["files"], d)
            if (
                len(keys) == 1
                and len({construct(d["message"]) for d in r["diags"]}) == 1
            ):
                sole[next(iter(keys))] += 1
        if not blocked:
            return
        w(f"## {title}\n\n{intro}\n\n")
        w(
            "| tops blocked | only blocker | modules with it | designs | "
            "stage | diagnostic | example |\n"
        )
        w("| ---: | ---: | ---: | ---: | --- | --- | --- |\n")
        rows = sorted(
            blocked, key=lambda k: (-len(blocked[k]), -sole[k], k)
        )
        for k in rows[: opts.rows]:
            d = example[k][1]
            src = source_line(base, d["file"], d["line"])
            ex = f"`{d['file']}:{d['line']}`" + (f" {code(src)}" if src else "")
            w(
                f"| {len(blocked[k])} | {sole[k]} | {len(owners[k])} | "
                f"{len(designs[k])} | {d.get('stage', '')} "
                f"| {md(k)} | {ex} |\n"
            )
        if len(rows) > opts.rows:
            rest: Set[Tuple[str, str]] = set()
            for k in rows[opts.rows :]:
                rest |= blocked[k]
            w(
                f"\n{len(rows) - opts.rows} more diagnostics, in {len(rest)} "
                "tops, are in the results file.\n"
            )
        w("\n")

    columns = (
        "*Tops blocked* counts the modules that fail with the diagnostic when "
        "made a top, wherever below them it\n"
        "arises. *Only blocker* counts those with no other diagnostic, so "
        "fixing the row alone should free them.\n"
        "*Modules with it* counts the modules whose own text has the "
        "construct."
    )
    ranked(
        "Unsupported constructs",
        "Legal SystemVerilog that lowering does not handle yet, by how many "
        "tops each blocks.\n" + columns,
        {"unsupported", "rejected"},
        {"unsupported"},
    )
    ranked(
        "Wrongly rejected",
        "svlang reports an error and the reference front end accepts the same "
        "files: the input is good and\n"
        "svlang is wrong, or stricter than the standard asks.",
        {"rejected"},
        {"error"},
    )

    refused = [
        r
        for r in recs
        if r["outcome"] in ("lowered", "accepted") and r.get("stage") == "btor2"
    ]
    if refused:
        with_setup = [
            r for r in refused if r.get("btor2_setup", {}).get("written")
        ]
        still = [
            r for r in refused if not r.get("btor2_setup", {}).get("written")
        ]
        w(
            "## Lowered, not written as Btor2\n\n"
            f"The netlist came out and the Btor2 writer (`sv-btor2`) refused "
            f"it with its default options: {len(refused)}\n"
            f"netlists. {len(with_setup)} of them are written once the writer "
            "is told what a formal tool tells it: every\n"
            "clock input declared (`--clock`, all with one period), in-RTL "
            "properties compiled (`--properties`) and\n"
            f"both edges allowed (`--both-edges`). The other {len(still)} "
            "are still refused, for these reasons:\n\n"
        )

        def reason(message: str) -> str:
            what = re.sub(r"\s*\([^()]*\)", "", message)
            what = re.sub(r"\b[A-Za-z_][\w$]*(?:\.[\w$\[\]]+)+", "…", what)
            return construct(what)

        groups: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(list)
        for r in still:
            messages = r.get("btor2_setup", {}).get("messages") or [
                d["message"] for d in r["diags"]
            ]
            for m in messages[:1]:
                groups[reason(m)].append(r)
        if groups:
            w(
                "| tops | designs | what the writer says | example |\n"
                "| ---: | ---: | --- | --- |\n"
            )
            ordered = sorted(
                groups.items(), key=lambda kv: (-len(kv[1]), kv[0])
            )
            for key, rs in ordered[: opts.rows]:
                ex = min(rs, key=lambda r: r["files"])
                n_des = len({r["design"] for r in rs})
                w(
                    f"| {len(rs)} | {n_des} | {md(key)} | "
                    f"`{ex['file']}` `{ex['module']}` |\n"
                )
            w("\n")

    crashes = [
        r for r in recs if r["outcome"] in ("crash", "memout", "timeout")
    ]
    if crashes:
        w(
            "## Crashes and limits\n\n"
            f"A top that panics, or needs more than {meta.get('timeout', '?')} "
            f"s or {meta.get('mem', '?')} GB.\n\n"
        )
        cgroups: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(
            list
        )
        for r in crashes:
            c = r.get("crash", {})
            c_where = c.get("where", "") or "exit " + str(c.get("exit"))
            key = (
                r["outcome"]
                if r["outcome"] != "crash"
                else f"{c.get('message', '')} ({c_where})"
            )
            cgroups[key].append(r)
        w("| tops | what | example |\n| ---: | --- | --- |\n")
        for key, rs in sorted(cgroups.items(), key=lambda kv: -len(kv[1])):
            ex = min(rs, key=lambda r: r["files"])
            w(
                f"| {len(rs)} | {md(key)} | `{ex['file']}` `{ex['module']}` "
                f"({ex['files']} files) |\n"
            )
        w("\n")

    accepted = [r for r in recs if r["outcome"] == "accepted"]
    if accepted:
        w(
            "## Lowered although the reference rejects the input\n\n"
            "svlang produced a netlist from input the reference front end "
            "calls an error.\n\n"
        )
        agroups: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(
            list
        )
        for r in accepted:
            agroups[
                construct(r.get("reference_error", {}).get("message", "?"))
            ].append(r)
        w("| tops | reference error | example |\n| ---: | --- | --- |\n")
        for key, rs in sorted(agroups.items(), key=lambda kv: -len(kv[1]))[
            : opts.rows
        ]:
            ex = min(rs, key=lambda r: r["files"])
            e = ex.get("reference_error", {})
            w(
                f"| {len(rs)} | {md(key)} | "
                f"`{e.get('file', ex['file'])}:{e.get('line', 0)}` "
                f"(top `{ex['module']}`) |\n"
            )
        w("\n")

    nonstandard = [r for r in recs if r["outcome"] == "nonstandard"]
    if nonstandard:
        w(
            "## Not standard SystemVerilog\n\n"
            "svlang and the reference both reject these by the standard; "
            "svlang stays strict.\n\n"
        )
        ngroups: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(
            list
        )
        for r in nonstandard:
            ngroups[
                construct(r.get("reference_error", {}).get("message", "?"))
            ].append(r)
        w(
            "| tops | designs | reference error | example |\n"
            "| ---: | ---: | --- | --- |\n"
        )
        ordered_ns = sorted(
            ngroups.items(), key=lambda kv: (-len(kv[1]), kv[0])
        )
        for key, rs in ordered_ns[: opts.rows]:
            ex = min(rs, key=lambda r: r["files"])
            e = ex.get("reference_error", {})
            n_des = len({r["design"] for r in rs})
            w(
                f"| {len(rs)} | {n_des} | {md(key)} | "
                f"`{e.get('file', ex['file'])}:{e.get('line', 0)}` "
                f"(top `{ex['module']}`) |\n"
            )
        w("\n")

    invalid = [r for r in recs if r["outcome"] in ("invalid", "error")]
    if invalid:
        w(
            "## Invalid as a top\n\n"
            "Both front ends reject these; where another top instantiates "
            "one, it is still measured there:\n\n"
        )
        seen_ok = sum(
            1 for r in invalid if r["module"] in in_design_ok[r["design"]]
        )
        seen_blocked = sum(
            1
            for r in invalid
            if r["module"] not in in_design_ok[r["design"]]
            and r["module"] in in_design_blocked[r["design"]]
        )
        w(
            f"- {seen_ok} of the {len(invalid)} are instantiated inside a top "
            "that lowered\n"
            f"- {seen_blocked} hold a construct that blocks a top above them\n"
            f"- {len(invalid) - seen_ok - seen_blocked} are not reached by "
            "any measured top\n\n"
        )
        igroups: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(
            list
        )
        for r in invalid:
            raw_msg = (
                r.get("reference_error", {}).get("message")
                or (r["diags"][0]["message"] if r["diags"] else "?")
            )
            igroups[construct(raw_msg)].append(r)
        w("| tops | reference error | example |\n| ---: | --- | --- |\n")
        for key, rs in sorted(igroups.items(), key=lambda kv: -len(kv[1]))[
            :15
        ]:
            ex = min(rs, key=lambda r: r["files"])
            w(
                f"| {len(rs)} | {md(key)} | "
                f"`{ex['design']}` `{ex['module']}` |\n"
            )
        w("\n")

    w("## Method and limits\n\n")
    w(
        "- Each module is compiled as a top with its default parameters, "
        "from its file and dependency closure.\n"
        "- Lowering stops at its first failing stage, so a top's diagnostics "
        "are a lower bound.\n"
        "- A lowered netlist is not checked for equivalence here.\n"
        "- Testbench, verification and tool directories are excluded by name.\n"
    )


def main() -> None:
    """CLI entry point for fetching, running, or reporting the RTL census."""
    doc = __doc__ or "Front-end census."
    ap = argparse.ArgumentParser(description=doc.split("\n")[0])
    ap.add_argument("command", choices=["fetch", "run", "report"])
    ap.add_argument(
        "dir", help="where the designs are kept (outside the repository)"
    )
    ap.add_argument(
        "--only", action="append", default=[], help="one design (repeatable)"
    )
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument(
        "--timeout", type=int, default=120, help="seconds per module"
    )
    ap.add_argument(
        "--mem",
        type=float,
        default=4.0,
        help="GB of address space per process",
    )
    ap.add_argument(
        "--define",
        action="append",
        default=[],
        help="a define for every compilation (repeatable)",
    )
    ap.add_argument(
        "--flag",
        action="append",
        default=[],
        help="an svlang flag for every compilation (repeatable)",
    )
    ap.add_argument(
        "--variant",
        action="append",
        default=[],
        help="report: another results file to summarize beside this one",
    )
    ap.add_argument(
        "--rows", type=int, default=40, help="rows per ranked table"
    )
    ap.add_argument(
        "-o", "--output", help="results file (default <dir>/results.jsonl)"
    )
    opts = ap.parse_args()
    base = os.path.abspath(opts.dir)
    if opts.command == "fetch":
        fetch(base, opts.only)
    elif opts.command == "run":
        run(base, opts.only, opts)
    else:
        report(base, opts)


if __name__ == "__main__":
    main()
