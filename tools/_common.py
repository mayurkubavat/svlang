"""Shared helpers for ``tools/`` gate, codegen, and quality scripts."""

from __future__ import annotations

import os
import re
import resource
import subprocess
import sys
from pathlib import Path
from typing import Callable, Dict, List, Optional

REPO: Path = Path(__file__).resolve().parents[1]

CLAUSES: Dict[str, str] = {
    "5": "Lexical conventions",
    "6": "Data types",
    "7": "Aggregate data types",
    "8": "Classes",
    "9": "Processes",
    "10": "Assignment statements",
    "11": "Operators and expressions",
    "12": "Procedural programming statements",
    "13": "Tasks and functions",
    "14": "Clocking blocks",
    "15": "Interprocess synchronization",
    "16": "Assertions",
    "18": "Constrained random value generation",
    "20": "Utility system tasks and functions",
    "21": "Input/output system tasks",
    "22": "Compiler directives",
    "23": "Modules and hierarchy",
    "24": "Programs",
    "25": "Interfaces",
    "26": "Packages",
}

SV_TESTS_CLAUSES: Dict[str, str] = {
    **CLAUSES,
    "generic": "Suite's own generic tests",
    "uvm": "UVM library",
    "testbenches": "UVM testbenches",
    "sanity.sv": "Suite's sanity test",
}


def find_svlang(build_if_missing: bool = False) -> str:
    """Locate the native ``svlang`` binary via environment or Cargo target dirs.

    Args:
        build_if_missing: When ``True``, run ``cargo build -p svlang-cli`` if
            no prebuilt binary is found.

    Returns:
        Filesystem path to the ``svlang`` executable.

    """
    env_bin = os.environ.get("SVLANG") or os.environ.get("SVLANG_BIN")
    if env_bin and os.path.isfile(env_bin):
        return env_bin
    for profile in ("release", "debug"):
        cand = REPO / "target" / profile / "svlang"
        if cand.is_file():
            return str(cand)
    if build_if_missing:
        subprocess.run(
            ["cargo", "build", "-p", "svlang-cli"], cwd=str(REPO), check=True
        )
        return str(REPO / "target" / "debug" / "svlang")
    return str(REPO / "target" / "release" / "svlang")


def parse_sv_tests_header(text: str) -> Dict[str, str]:
    """Parse ``:key: value`` metadata tags from an ``sv-tests`` source header.

    Args:
        text: Full or prefix text of an ``sv-tests`` ``.sv``/``.v`` file.

    Returns:
        Mapping of tag names to stripped tag values (first occurrence wins).

    """
    meta: Dict[str, str] = {}
    for key, value in re.findall(r"^:([a-z_]+):[ \t]*(.*)$", text, re.M):
        meta.setdefault(key, value.strip())
    return meta


def is_sv_tests_negative(meta: Dict[str, str]) -> bool:
    """Return ``True`` if ``sv-tests`` metadata marks a negative test case.

    Handles both ``:should_fail: 1`` and ``:should_fail_because: ...``.

    Args:
        meta: Parsed metadata dictionary from :func:`parse_sv_tests_header`.

    Returns:
        ``True`` if the test is expected to fail compilation.

    """
    flag = meta.get("should_fail", "").strip()
    return flag == "1" or bool(meta.get("should_fail_because", "").strip())


def sv_tests_args(
    root: str,
    file_path: str,
    meta: Dict[str, str],
    *,
    uvm_src: Optional[str] = None,
    include_uvm_pkg: bool = True,
    raw_text: str = "",
) -> List[str]:
    """Build ``+define+`` and ``+incdir+`` CLI flags from ``sv-tests`` metadata.

    Args:
        root: Root directory of the ``sv-tests`` checkout.
        file_path: Path to the individual test source file.
        meta: Parsed metadata dictionary from :func:`parse_sv_tests_header`.
        uvm_src: Optional path to a UVM ``src/`` directory.
        include_uvm_pkg: When ``True`` and the test references UVM, prepend
            ``uvm_pkg.sv``.
        raw_text: Optional source text scanned for ``uvm_pkg`` references.

    Returns:
        Ordered list of compiler flags terminating with ``file_path``.

    """
    args: List[str] = []
    for define in meta.get("defines", "").split():
        args.append(f"+define+{define}")
    for incdir in meta.get("incdirs", "").split():
        args.append(f"+incdir+{os.path.join(root, incdir)}")
    args.append(f"+incdir+{os.path.dirname(file_path)}")
    if uvm_src:
        args.append(f"+incdir+{uvm_src}")
        tags = set(meta.get("tags", "").split())
        if include_uvm_pkg and ("uvm" in tags or "uvm_pkg" in raw_text):
            args.append(os.path.join(uvm_src, "uvm_pkg.sv"))
    args.append(file_path)
    return args


def limit_child(mem_gb: float = 4.0) -> Callable[[], None]:
    """Build a ``preexec_fn`` that lowers child priority and caps resources.

    Skips ``RLIMIT_AS`` on macOS (``darwin``), where setting virtual address
    space caps via ``setrlimit`` fails with ``EINVAL`` or breaks dyld.

    Args:
        mem_gb: Virtual memory cap in gigabytes for non-macOS platforms.

    Returns:
        Zero-argument callable suitable for ``subprocess.run(preexec_fn=...)``.

    """

    def apply() -> None:
        try:
            os.nice(19)
        except OSError:
            pass
        if sys.platform != "darwin":
            cap = int(mem_gb * (1 << 30))
            try:
                resource.setrlimit(resource.RLIMIT_AS, (cap, cap))
            except (ValueError, OSError):
                pass
        try:
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        except (ValueError, OSError):
            pass

    return apply
