#!/usr/bin/env python3
r"""Regex gate: ``svlang-lint`` patterns against C++ ``std::regex`` (ECMAScript).

Checks that ``crates/svlang-lint/src/pattern.rs`` never changes pattern
semantics relative to ECMAScript ``std::regex`` across all patterns harvested
from the repository plus a seeded fuzz suite.

Usage::

    cmake --build build --target svlang_regexcheck
    cargo build --release -p svlang-lint --example regexcheck
    tools/gates/regex_gate.py [--fuzz N] [--seed S] [--write-vectors] [--show N]
"""

from __future__ import annotations

import argparse
import os
import random
import re
import subprocess
import sys
from typing import List, Optional, Tuple

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from _common import REPO  # noqa: E402

ORACLE = os.environ.get(
    "SVLANG_LINT_REGEXCHECK",
    os.path.join(str(REPO), "build", "svlang_regexcheck"),
)
NATIVE = (
    os.environ.get("SVLANG_REGEXCHECK")
    or os.environ.get("DV_REGEXCHECK")
    or os.path.join(str(REPO), "target", "release", "examples", "regexcheck")
)
VECTORS = os.path.join(str(REPO), "testdata", "regex", "vectors.tsv")


def esc(s: str) -> str:
    """Escape control characters and backslashes for TSV wire format.

    Args:
        s: Raw pattern or subject string.

    Returns:
        Single-line escaped UTF-8 string.

    """
    out = []
    for ch in s.encode("utf-8"):
        c = chr(ch)
        if c == "\\":
            out.append("\\\\")
        elif c == "\t":
            out.append("\\t")
        elif c == "\n":
            out.append("\\n")
        elif c == "\r":
            out.append("\\r")
        elif ch < 0x20 or ch >= 0x7F:
            out.append("\\x%02x" % ch)
        else:
            out.append(c)
    return "".join(out)


def run(binary: str, lines: List[str]) -> List[str]:
    """Feed TSV test lines into a regexcheck binary and return its answers.

    Args:
        binary: Path to the oracle or native regexcheck executable.
        lines: TSV-formatted input lines.

    Returns:
        List of stdout response lines.

    """
    r = subprocess.run(
        [binary],
        input="\n".join(lines) + "\n",
        capture_output=True,
        text=True,
        check=True,
    )
    return r.stdout.splitlines()


PATTERN_KEYS = re.compile(
    r'"(?:message|pattern|file_header_pattern)"\s*:\s*"((?:[^"\\]|\\.)*)"'
)
INLINE = re.compile(r'svlang-lint:\s*waive\S*\s+\S+\s+"((?:[^"\\]|\\.)*)"')


def harvested() -> List[str]:
    """Harvest regex patterns embedded in repository configs, docs, and tests.

    Returns:
        Sorted list of unique pattern strings shorter than 200 characters.

    """
    found = set()
    for top in ("docs", "testdata", "tests", "python", "crates", "examples"):
        for root, _, files in os.walk(os.path.join(str(REPO), top)):
            for f in files:
                if not f.endswith(
                    (".json", ".py", ".md", ".sv", ".svh", ".rs", ".toml")
                ):
                    continue
                try:
                    with open(
                        os.path.join(root, f),
                        encoding="utf-8",
                        errors="replace",
                    ) as fh:
                        text = fh.read()
                except OSError:
                    continue
                for m in PATTERN_KEYS.finditer(text):
                    found.add(
                        m.group(1)
                        .encode()
                        .decode("unicode_escape", errors="replace")
                    )
                for m in INLINE.finditer(text):
                    found.add(m.group(1))
    return sorted(p for p in found if p and len(p) < 200)


def naming_defaults() -> List[str]:
    """Extract default naming regexes from ``configurable_naming_engine.rs``.

    Returns:
        Sorted list of default regex patterns.

    """
    src_path = os.path.join(
        str(REPO),
        "crates",
        "svlang-lint",
        "src",
        "rules",
        "style",
        "configurable_naming_engine.rs",
    )
    with open(src_path, encoding="utf-8") as fh:
        src = fh.read()
    return sorted(set(re.findall(r'pat\("((?:[^"\\]|\\.)*)"\)', src)))


ALPHA = "ab_9A."
TEXTS = [
    "",
    "a",
    "b",
    "ab",
    "ba",
    "aab",
    "abab",
    "A",
    "aB",
    "_",
    "9",
    "a9_",
    "a.b",
    "a\nb",
    "a\rb",
    "a b",
    "abc",
    "x",
    "[",
    "]",
    "-",
    "uvm_info",
    "UVM_LOW",
    "my_type_t",
    "width 8",
    "\t",
    "é",
    "aé",
]


def fuzz_pattern(rng: random.Random, depth: int = 0) -> str:
    """Generate a random regex pattern from an ECMAScript + Rust grammar.

    Args:
        rng: Seeded random generator.
        depth: Current recursion depth.

    Returns:
        Generated regex pattern string.

    """
    atoms = [
        "a",
        "b",
        "_",
        "9",
        "A",
        ".",
        r"\w",
        r"\W",
        r"\d",
        r"\s",
        r"\S",
        r"\b",
        r"\B",
        "^",
        "$",
        r"\.",
        r"\-",
        r"\]",
        r"\[",
        "[ab]",
        "[^a]",
        "[a-b]",
        "[a-]",
        "[-a]",
        r"[\w.]",
        "[[:alpha:]]",
        "[[:digit:]_]",
        r"\x41",
        r"\t",
        r"\n",
        r"\r",
        " ",
        "#",
        "-",
        "]",
        "}",
        ",",
        r"\A",
        r"\z",
        r"\pL",
        r"\x{41}",
        r"\u0041",
        r"\1",
        r"\0",
        "[]a]",
        "[^]",
        "[[a]",
        "[a&&b]",
        "[a--b]",
        r"[\b]",
        "(?i)",
        "(?=a)",
        "(?!a)",
        "(?<n>a)",
        "a{,2}",
        "é",
        "[é]",
        r"\é",
        r"\c",
    ]
    if depth < 3 and rng.random() < 0.35:
        inner = fuzz_pattern(rng, depth + 1)
        atom = (
            rng.choice(["(%s)", "(?:%s)", "%s|" + fuzz_pattern(rng, depth + 1)])
            % inner
        )
    else:
        atom = rng.choice(atoms)
    q = rng.choice(
        [
            "",
            "",
            "",
            "*",
            "+",
            "?",
            "*?",
            "+?",
            "??",
            "{2}",
            "{1,}",
            "{0,2}",
            "{1,2}?",
        ]
    )
    rest = fuzz_pattern(rng, depth + 1) if depth < 4 and rng.random() < 0.5 else ""
    return atom + q + rest


def cases(fuzz: int, seed: int) -> List[Tuple[str, str, str]]:
    """Build all ``(pattern, flags, text)`` test triples for the gate.

    Args:
        fuzz: Number of fuzzed patterns to generate.
        seed: Random seed for reproducible fuzz generation.

    Returns:
        List of ``(pattern, flags, text)`` triples.

    """
    rng = random.Random(seed)
    out: List[Tuple[str, str, str]] = []
    for p in harvested() + naming_defaults():
        for t in TEXTS + [p, p.replace("\\", ""), "x" + p + "x"]:
            for f in ("", "i"):
                out.append((p, f, t))
    for _ in range(fuzz):
        p = fuzz_pattern(rng)
        rand_txt = "".join(rng.choice(ALPHA) for _ in range(rng.randint(1, 6)))
        for t in rng.sample(TEXTS, 4) + [rand_txt]:
            out.append((p, rng.choice(["", "", "i"]), t))
    return out


def python_answer(p: str, f: str, t: str) -> Optional[str]:
    r"""Evaluate a pattern with Python ``re`` (ASCII) for macOS ``\b`` tie-break.

    Args:
        p: Regex pattern string.
        f: Flag string (``""`` or ``"i"``).
        t: Subject text.

    Returns:
        ``"<search> <fullmatch>"`` string, or ``None`` if unsupported.

    """
    if "\r" in t:
        return None
    try:
        r = re.compile(p, re.ASCII | (re.IGNORECASE if f == "i" else 0))
    except re.error:
        return None
    return f"{int(bool(r.search(t)))} {int(bool(r.fullmatch(t)))}"


def main() -> int:
    """CLI entry point for the regex differential gate.

    Returns:
        ``0`` if all cases agree, ``1`` on mismatch, ``2`` if binaries missing.

    """
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--fuzz", type=int, default=20000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--write-vectors", action="store_true")
    ap.add_argument("--show", type=int, default=20)
    a = ap.parse_args()
    for b, how in (
        (ORACLE, "cmake --build build --target svlang_regexcheck"),
        (NATIVE, "cargo build --release -p svlang-lint --example regexcheck"),
    ):
        if not os.access(b, os.X_OK):
            print(f"{b} is not built ({how})", file=sys.stderr)
            return 2
    cs = cases(a.fuzz, a.seed)
    lines = ["\t".join((esc(p), f, esc(t))) for p, f, t in cs]
    std, dv = run(ORACLE, lines), run(NATIVE, lines)
    differ, loads_bad, refused, agreed, threw, libcxx_b = [], [], set(), [], 0, 0
    for line, (p, f, t), s, d in zip(lines, cs, std, dv):
        if s == "exc":
            threw += 1
            continue
        if d == "err":
            if s != "err":
                refused.add(p)
            else:
                agreed.append(("\t".join((esc(p), f, "")), "err"))
            continue
        if s == "err":
            loads_bad.append((p, f, t, s, d))
        elif s != d:
            if (
                r"\b" in p
                and sys.platform == "darwin"
                and python_answer(p, f, t) == d
            ):
                libcxx_b += 1
                agreed.append((line, d))
                continue
            differ.append((p, f, t, s, d))
        else:
            agreed.append((line, d))
    patterns = len({p for p, _, _ in cs})
    print(
        f"regex gate: {len(cs)} cases, {patterns} patterns; {len(agreed)} agree, "
        f"{len(refused)} patterns refused by svlang-lint (std::regex accepts them), "
        f"{len(differ)} answer differently, {len(loads_bad)} load where "
        f"std::regex refuses; std::regex threw while matching {threw}; "
        f"libc++ \\b cases settled by Python re {libcxx_b}"
    )
    for title, rows in (("DIFFER", differ), ("LOADS, STD REFUSES", loads_bad)):
        for p, f, t, s, d in rows[: a.show]:
            print(
                f"{title}  pattern {p!r} flags {f!r} text {t!r}: "
                f"std {s}, svlang-lint {d}"
            )
    if a.write_vectors and not differ and not loads_bad:
        os.makedirs(os.path.dirname(VECTORS), exist_ok=True)
        keep = set(agreed)
        both_refuse = sorted(k for k in keep if k[1] == "err")
        if len(both_refuse) > 2000:
            keep -= set(both_refuse) - set(
                random.Random(0).sample(both_refuse, 2000)
            )
        ordered = sorted(keep)
        with open(VECTORS, "w", encoding="utf-8") as out:
            out.write(
                '# pattern<TAB>flags<TAB>text<TAB>"search match" or "err" '
                f"(refused): std::regex results ({sys.platform}),\n"
                "# written by tools/gates/regex_gate.py --write-vectors; "
                "checked by cargo test.\n"
            )
            for line, d in ordered:
                out.write(f"{line}\t{d}\n")
        print(
            f"wrote {len(ordered)} vectors to "
            f"{os.path.relpath(VECTORS, str(REPO))}"
        )
    return 1 if differ or loads_bad else 0


if __name__ == "__main__":
    sys.exit(main())
