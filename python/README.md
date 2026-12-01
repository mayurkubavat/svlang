# `svlang-lint` — Python Plugin SDK

Python plugin SDK for authoring custom SystemVerilog and UVM static lint rules, configuration models, and SARIF/HTML/JSON reports on top of [`svlang`](https://github.com/mayurkubavat/svlang).

## Quickstart

```python
from svlang_lint import Rule, Severity, Violation

class NoMagicTimeout(Rule):
    rule_id = "USR-TIM-001"
    severity = Severity.WARNING
```

## CLI Entry Points

- `svlang-lint-plugins` — run custom Python lint rules against a `svlang` design model.
- `svlang-lint-report` — generate formatted reports from `svlang lint --format json` output.

## License

Apache-2.0
