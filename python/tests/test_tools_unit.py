"""Unit tests covering bug fixes across tools/ helpers and scripts."""

from __future__ import annotations

import argparse
import ast
import importlib.util
import json
import re
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def test_common_sv_tests_metadata_and_limit_child() -> None:
    """Verify _common parses :should_fail: 1, :incdirs:, :defines:, and macOS limit_child."""
    common = _load_module("_test_tools_common", REPO / "tools" / "_common.py")

    hdr = (
        ":name: sample\n"
        ":should_fail: 1\n"
        ":defines: FOO=1 BAR\n"
        ":incdirs: tests/inc sub/inc\n"
    )
    meta = common.parse_sv_tests_header(hdr)
    assert common.is_sv_tests_negative(meta) is True
    assert common.is_sv_tests_negative({"should_fail": "0"}) is False
    assert (
        common.is_sv_tests_negative({"should_fail_because": "bad syntax"})
        is True
    )

    args = common.sv_tests_args("/suite", "/suite/tests/a.sv", meta)
    assert "+define+FOO=1" in args
    assert "+define+BAR" in args
    assert "+incdir+/suite/tests/inc" in args
    assert "+incdir+/suite/sub/inc" in args
    assert args[-1] == "/suite/tests/a.sv"

    # limit_child must succeed inside a child process on macOS without EINVAL.
    res = subprocess.run(
        [sys.executable, "-c", "print('ok')"],
        preexec_fn=common.limit_child(1.0),
        capture_output=True,
        text=True,
    )
    assert res.returncode == 0
    assert res.stdout.strip() == "ok"


def test_pp_parity_norm_preserves_closing_quote() -> None:
    """Verify pp_parity.norm preserves closing double quote on normalized paths."""
    pp = _load_module(
        "_test_pp_parity", REPO / "tools" / "gates" / "pp_parity.py"
    )
    assert pp.norm('"/some/long/path/foo.sv"\n\'h\n04\nc1') == [
        '"foo.sv"',
        "'h",
        "04c1",
    ]


def test_lowering_bench_empty_recs(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """Verify lowering_bench.report handles empty bench.jsonl without crashing."""
    bench = _load_module(
        "_test_lowering_bench", REPO / "tools" / "quality" / "lowering_bench.py"
    )
    jsonl = tmp_path / "bench.jsonl"
    jsonl.write_text(
        json.dumps({"meta": {"svlang": "abc123", "date": "2026-12-20"}}) + "\n",
        encoding="utf-8",
    )
    opts = argparse.Namespace(output=str(jsonl), rows=10)
    bench.report(str(tmp_path), opts)
    captured = capsys.readouterr()
    assert "No benchmark records present." in captured.out


def test_vendor_table_trailing_out_no_crash(monkeypatch: pytest.MonkeyPatch) -> None:
    """Verify vendor_table.main handles a trailing --out without IndexError."""
    vt = _load_module(
        "_test_vendor_table", REPO / "tools" / "quality" / "vendor_table.py"
    )
    monkeypatch.setattr(sys, "argv", ["vendor_table.py", "measure", "svlang", "--out"])
    assert vt.main() == 2


def test_publish_crates_inline_python_valid_syntax() -> None:
    """Verify publish_crates.sh inline Python has no nested-quote f-string SyntaxError."""
    script = (REPO / "tools" / "release" / "publish_crates.sh").read_text(
        encoding="utf-8"
    )
    m = re.search(r"python3 -c '\n(.*?)\n' \"\$ver\"", script, re.S)
    assert m is not None
    code = m.group(1)
    assert "'" not in code, "single quotes break bash single-quoted python3 -c block"
    ast.parse(code)
