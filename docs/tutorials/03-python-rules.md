# 03 — Writing Python Rules

This tutorial shows how to write, configure, execute, and unit-test a custom verification lint rule in Python using `svlang_lint` without recompiling `svlang`.

## 1. Install the Python SDK

From a checkout of `svlang`:

```bash
pip install -e python/
```

Or ensure `python/` is on `PYTHONPATH` (or set `SVLANG_LINT_PYTHON_SDK`).

## 2. Author a Custom Rule

Create `rules/team_rules.py`. Subclass `svlang_lint.Rule` and implement only the hooks you need (`analyze_class`, `on_method`, `on_call`, or whole-design `analyze`):

```python
from svlang_lint import Rule, Severity


class AgentPrefix(Rule):
    """Require UVM agents to follow the team's naming prefix."""

    id = "TEAM-NAM-001"
    name = "AgentPrefix"
    category = "CustomStyle"
    description = "UVM agent classes must start with the configured prefix."
    default_severity = Severity.Warning

    def analyze_class(self, cls, ctx):
        prefix = self.option(ctx, "prefix", "vip_")
        if cls.role == "agent" and not cls.name.startswith(prefix):
            self.report(
                ctx,
                f"Agent '{cls.name}' must start with '{prefix}'.",
                at=cls,
            )
```

## 3. Configure Rule Options in `.svlang/config.py`

Create `.svlang/config.py` (or `.svlang-lint/config.py`) to supply custom options or adjust severity:

```python
from svlang_lint.config import ProjectConfig, RuleConfig, Severity


class Project(ProjectConfig):
    library_paths = ["$UVM_HOME"]

    class AgentPrefix(RuleConfig):
        rule = "TEAM-NAM-001"
        severity = Severity.Error
        prefix = "acme_"
```

## 4. Run the Rule via `svlang lint`

Pass `--python-rules` with either a single `.py` file or a directory of rule modules:

```bash
svlang lint -f sim/tb.f --python-rules rules/team_rules.py
```

Findings produced by Python rules flow through the same reporting, waiver, baseline, JSON, SARIF, and HTML pipelines as built-in Rust rules.

## 5. Write Paired `bad.sv` / `good.sv` Tests

Create a test directory matching the rule ID:

```text
rule_tests/TEAM-NAM-001/
├── bad.sv
├── good.sv
└── expect.json
```

```systemverilog
// rule_tests/TEAM-NAM-001/bad.sv
class uvm_agent; endclass

class dma_agent extends uvm_agent;
endclass
```

```systemverilog
// rule_tests/TEAM-NAM-001/good.sv
class uvm_agent; endclass

class vip_dma_agent extends uvm_agent;
endclass
```

```json
{
  "bad.sv": [
    { "rule": "TEAM-NAM-001", "line": 4 }
  ]
}
```

Run the built-in test harness:

```bash
python3 -m svlang_lint.testing \
  --rules rules/ \
  --tests rule_tests/ \
  --binary svlang
```

## Next Steps

- [Python Rule SDK Reference](../guide/python_rule_sdk.md): complete `Rule`, `Context`, `ClassInfo`, `MethodInfo`, `CallInfo`, and `Fix` API.
- [Python Project Configuration](../guide/project_config.md): inheritance with `parent_project()` and reusable `Waiver` classes.
