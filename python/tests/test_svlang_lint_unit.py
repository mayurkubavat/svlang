"""Unit tests for svlang_lint config, plugin_runner, and report modules."""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

_PYTHON_DIR = str(Path(__file__).resolve().parents[1])
if _PYTHON_DIR not in sys.path:
    sys.path.insert(0, _PYTHON_DIR)

from svlang_lint import config as config_mod
from svlang_lint import config_runner, plugin_runner, report
from svlang_lint.config import ConfigError, Waiver


def test_waiver_rejects_bool_line() -> None:
    """Boolean values must not pass the integer line check."""
    with pytest.raises(ConfigError, match="positive integer"):
        Waiver("SVL-STY-001", reason="valid reason", line=True)  # type: ignore[arg-type]
    with pytest.raises(ConfigError, match="positive integer"):
        Waiver("SVL-STY-001", reason="valid reason", line=False)  # type: ignore[arg-type]


def test_parent_project_svlang_dir_and_instance_and_waiver_label(
    tmp_path: Path,
) -> None:
    """Verify .svlang/ discovery, parent instance config, single-segment anchoring, and Waiver label."""
    root = tmp_path / "repo"
    (root / ".svlang").mkdir(parents=True)
    (root / "helper_pkg.py").write_text("VALUE = 120\n", encoding="utf-8")
    (root / ".svlang" / "config.py").write_text(
        "import helper_pkg\n"
        "from svlang_lint.config import ProjectConfig, RuleConfig, Waiver\n"
        "\n"
        "class LegacyMacros(Waiver):\n"
        "    rules = ['SVL-STY-001']\n"
        "    paths = ['legacy/old.sv', 'single_file.sv', '*.gen.sv']\n"
        "    reason = 'Vendor macros'\n"
        "\n"
        "class RootProj(ProjectConfig):\n"
        "    sources = ['top.sv']\n"
        "    include_dirs = ['inc']\n"
        "    exclude_paths = ['*.auto.sv', 'gen']\n"
        "    waivers = [LegacyMacros]\n"
        "    class MaxLineLength(RuleConfig):\n"
        "        max_columns = helper_pkg.VALUE\n"
        "\n"
        "config = RootProj()\n",
        encoding="utf-8",
    )

    block = root / "sub" / "blk"
    (block / ".svlang").mkdir(parents=True)
    (block / ".svlang" / "config.py").write_text(
        "from svlang_lint.config import parent_project\n"
        "\n"
        "class BlockProj(parent_project()):\n"
        "    exclude_paths = parent_project().exclude_paths + ['local_gen/**']\n",
        encoding="utf-8",
    )

    cfg = config_runner.load_config(str(block / ".svlang" / "config.py"))
    data = cfg.to_dict()

    # Single-segment relative paths anchored to parent root; bare globs preserved.
    assert data["sources"] == [str(root / "top.sv")]
    assert data["include_dirs"] == [str(root / "inc")]
    assert data["exclude_paths"] == [
        "*.auto.sv",
        str(root / "gen"),
        "local_gen/**",
    ]
    assert data["rules"]["MaxLineLength"]["options"]["max_columns"] == 120

    # Waiver subclass label preserved and paths anchored appropriately.
    assert len(data["waivers"]) == 1
    w = data["waivers"][0]
    assert w["label"] == "LegacyMacros"
    assert w["paths"] == [
        str(root / "legacy" / "old.sv"),
        str(root / "single_file.sv"),
        "*.gen.sv",
    ]
    assert len(config_mod._loaded_layers) == 2

    # Second load_config() call must reset _loaded_layers and _parent_cache.
    standalone = tmp_path / "other" / ".svlang-lint"
    standalone.mkdir(parents=True)
    (standalone / "config.py").write_text(
        "from svlang_lint.config import ProjectConfig\n"
        "class Solo(ProjectConfig):\n"
        "    preset = 'all'\n",
        encoding="utf-8",
    )
    cfg2 = config_runner.load_config(str(standalone / "config.py"))
    assert cfg2.to_dict()["preset"] == "all"
    assert len(config_mod._loaded_layers) == 1
    assert config_mod._parent_cache == {}


def test_block_of_paths_and_depth_zero() -> None:
    """Verify block_of avoids double-slash on absolute paths and handles depth 0."""
    assert report.block_of("/repo/rtl/core/alu.sv", 2) == "repo/rtl"
    assert report.block_of("/repo/rtl/core/alu.sv", 1) == "repo"
    assert report.block_of("/top.sv", 2) == "(top)"
    assert report.block_of("rtl/core/alu.sv", 2) == "rtl/core"
    assert report.block_of("alu.sv", 2) == "(top)"
    assert report.block_of("rtl/core/alu.sv", 0) == "(top)"
    assert report.block_of("/repo/rtl/core/alu.sv", 0) == "(top)"


def test_report_main_works_with_none_doc(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Verify report.main does not crash under python3 -OO (__doc__ is None)."""
    rep_a = tmp_path / "a.json"
    rep_a.write_text(json.dumps({"violations": []}), encoding="utf-8")
    out = tmp_path / "merged.json"
    monkeypatch.setattr(report, "__doc__", None)
    rc = report.main(["merge", str(rep_a), "-o", str(out)])
    assert rc == 0
    assert json.loads(out.read_text(encoding="utf-8"))["mergedFrom"] == 1


def test_plugin_runner_import_error_nonzero_exit_and_sibling_import(
    tmp_path: Path,
) -> None:
    """Verify plugin_runner exits non-zero on import errors and adds parent dir to sys.path."""
    model = tmp_path / "model.json"
    model.write_text(json.dumps({"version": 1, "classes": []}), encoding="utf-8")

    # 1) Broken rule file produces non-zero exit code.
    bad_rule = tmp_path / "broken_rule.py"
    bad_rule.write_text("import nonexistent_pkg_xyz_12345\n", encoding="utf-8")
    env = dict(os.environ, PYTHONPATH=str(Path(__file__).resolve().parents[1]))
    res = subprocess.run(
        [
            sys.executable,
            "-m",
            "svlang_lint.plugin_runner",
            "--rules",
            str(bad_rule),
            "--model",
            str(model),
        ],
        capture_output=True,
        text=True,
        env=env,
    )
    assert res.returncode != 0
    assert "Error importing" in res.stderr

    # 2) Rule file importing a sibling helper module succeeds.
    rule_dir = tmp_path / "team_rules"
    rule_dir.mkdir()
    (rule_dir / "helper_util.py").write_text(
        "MSG = 'from sibling helper'\n", encoding="utf-8"
    )
    rule_file = rule_dir / "my_rule.py"
    rule_file.write_text(
        "import helper_util\n"
        "from svlang_lint import Rule\n"
        "class HelperRule(Rule):\n"
        "    id = 'TEAM-001'\n"
        "    def analyze(self, ctx):\n"
        "        self.report(ctx, helper_util.MSG, filename='a.sv', line=1)\n",
        encoding="utf-8",
    )
    res_ok = subprocess.run(
        [
            sys.executable,
            "-m",
            "svlang_lint.plugin_runner",
            "--rules",
            str(rule_file),
            "--model",
            str(model),
        ],
        capture_output=True,
        text=True,
        env=env,
    )
    assert res_ok.returncode == 0, res_ok.stderr
    findings = json.loads(res_ok.stdout)
    assert len(findings) == 1
    assert findings[0]["message"] == "from sibling helper"

    # Also verify direct API helper error collection.
    errs: list[str] = []
    discovered = plugin_runner.discover_rules(str(bad_rule), errors=errs)
    assert discovered == []
    assert len(errs) == 1
