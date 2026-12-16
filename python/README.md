# svlang-lint for Python

Write custom SystemVerilog and UVM checks in Python. The `svlang` CLI runs the rules against its design model and combines your findings with built-in diagnostics.

## Run a naming check

Install the [svlang CLI](https://github.com/mayurkubavat/svlang/releases) and run `python3 -m pip install svlang-lint` in your Python environment. Check that `svlang --version` works. The Python package provides the plugin SDK. The CLI is a separate executable.

Save this rule as `naming.py`. It asks that class names use a lowercase initial letter.

```python
from svlang_lint import Rule, Severity


class LowercaseClass(Rule):
    id = "USR-NAME-001"
    name = "LowercaseClass"
    default_severity = Severity.Warning

    def analyze_class(self, cls, ctx):
        if cls.name[:1].isupper():
            self.report(ctx, f"Start '{cls.name}' with a lowercase letter.", at=cls)
```

Save this as `packet.sv` in the same folder.

```systemverilog
class Packet;
  int length;
endclass
```

Run the following command from that folder.

```sh
svlang lint --python-rules naming.py packet.sv
```

Look for `USR-NAME-001` on line 1. Rename `Packet` to `packet` and rerun. The warning should clear.

For rule options, UVM checks and tests, see the [Python rule guide](https://github.com/mayurkubavat/svlang/blob/main/docs/guide/python_rule_sdk.md).

## CLI entry points

- `svlang-lint-plugins` runs custom Python lint rules against a svlang design model.
- `svlang-lint-report` merges, compares and charts the JSON reports you generate with `svlang lint --json findings.json`.

## License

Apache-2.0
