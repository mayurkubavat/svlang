#!/usr/bin/env python3
"""Permanent Rust source file size ratchet for `crates/*/src/**/*.rs`.

Enforces a hard < 1,500 LOC cap on all non-grandfathered Rust source files and
pins exact non-increasing LOC ceilings on the remaining legacy files >= 1,500 LOC.
Fails if any file exceeds its cap OR if a grandfathered file drops below 1,500 LOC
(prompting immediate removal from `GRANDFATHERED_MAX_LOC` so ceilings only move down).
"""

from __future__ import annotations

import sys
from pathlib import Path

NEW_FILE_CAP = 1500

# Legacy Rust source files >= 1,500 LOC with their exact non-increasing ceilings.
GRANDFATHERED_MAX_LOC: dict[str, int] = {
    "crates/sv-checks/src/checks.rs": 3300,
    "crates/sv-expr/src/expr/mod.rs": 3135,
    "crates/sv-semantic/src/builder.rs": 2298,
    "crates/sv-netlist/src/sva.rs": 2269,
    "crates/sv-netlist/src/sva_locals.rs": 2114,
    "crates/sv-ir/src/elab_ir.rs": 2035,
    "crates/sv-semantic/src/types.rs": 2033,
    "crates/sv-semantic/src/body.rs": 2007,
    "crates/sv-netlist/src/lower/mod.rs": 1966,
    "crates/sv-netlist/src/dual_rail.rs": 1812,
    "crates/sv-netlist/src/proc/mod.rs": 1665,
    "crates/sv-syntax/src/grammar.rs": 1609,
    "crates/sv-btor2/src/emit.rs": 1592,
    "crates/sv-netlist/src/proc/stmt.rs": 1578,
    "crates/sv-netlist/src/ir_passes.rs": 1562,
    "crates/sv-semantic/src/library.rs": 1546,
}


def count_loc(path: Path) -> int:
    """Return the line count of a UTF-8 source file."""
    return len(path.read_text(encoding="utf-8").splitlines())


def main() -> int:
    """Validate all Rust source files against the non-increasing LOC ratchet."""
    repo_root = Path(__file__).resolve().parents[2]
    scanned: dict[str, int] = {}
    for path in sorted(repo_root.glob("crates/*/src/**/*.rs")):
        rel = path.relative_to(repo_root).as_posix()
        scanned[rel] = count_loc(path)

    errors: list[str] = []

    for rel, loc in sorted(scanned.items()):
        if rel in GRANDFATHERED_MAX_LOC:
            cap = GRANDFATHERED_MAX_LOC[rel]
            if loc > cap:
                errors.append(
                    f"FAIL {rel}: {loc} LOC exceeds grandfathered ceiling "
                    f"{cap} LOC (+{loc - cap}); decompose instead of raising the cap"
                )
            elif loc < NEW_FILE_CAP:
                errors.append(
                    f"RATCHET {rel}: dropped to {loc} LOC (< {NEW_FILE_CAP}); "
                    "remove it from GRANDFATHERED_MAX_LOC in "
                    "tools/gates/file_size_ratchet.py"
                )
        elif loc >= NEW_FILE_CAP:
            errors.append(
                f"FAIL {rel}: {loc} LOC reaches/exceeds new-file cap "
                f"(< {NEW_FILE_CAP} LOC); split into focused submodules"
            )

    for rel in sorted(GRANDFATHERED_MAX_LOC):
        if rel not in scanned:
            errors.append(
                f"RATCHET {rel}: listed in GRANDFATHERED_MAX_LOC but no longer exists; "
                f"remove the stale entry from tools/gates/file_size_ratchet.py"
            )

    if errors:
        for msg in errors:
            print(msg, file=sys.stderr)
        return 1

    print(
        f"file_size_ratchet: ok ({len(scanned)} Rust source files checked; "
        f"{len(GRANDFATHERED_MAX_LOC)} grandfathered >= {NEW_FILE_CAP} LOC, "
        f"all others < {NEW_FILE_CAP} LOC)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
