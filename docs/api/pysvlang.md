# Python Bindings (`pysvlang`)

`pysvlang` (`crates/svlang-py`) provides native PyO3/maturin Python bindings to the pure-Rust `svlang` compiler front end and RTL/SVA formal lowering backends. Wheels use the Python `abi3` stable ABI (Python 3.9+) with zero C++ dependencies.

```bash
pip install pysvlang
```

## Compiling & Inspecting a Design

```python
import pysvlang

comp = pysvlang.Compilation(
    ["rtl/top.sv", "rtl/fifo.sv"],
    include_dirs=["rtl/include"],
    defines={"SYNTHESIS": None, "DEPTH": 16},
    top=["top"],
    params={"WIDTH": 32},
)

# Or pass simulator-style flags directly:
# comp = pysvlang.Compilation.from_args(["-f", "sim/rtl.f", "-top", "top"])

for diag in comp.diagnostics():
    print(diag)

for tree in comp.trees:
    for mod in tree.root.find_all("ModuleDecl"):
        print(mod.child("Name").bare_text, mod.span)

print("\n".join(comp.hierarchy()))
```

## Lossless CST & OOP Model

- `tree.file_text()` reconstructs the original source byte-for-byte; every `Token` preserves `leading_trivia` (whitespace, comments, directives).
- `pysvlang.SYNTAX_KINDS` and `pysvlang.TOKEN_KINDS` expose all node and token kind strings.
- `comp.design()` exposes classes, base hierarchies, implemented interface classes, properties, and methods:

```python
design = comp.design()
for cls in design.classes:
    print(cls.name, cls.base, [m.name for m in cls.methods])
```

## Lowering to Netlist, Btor2, AIGER, and Yosys JSON

```python
nl = comp.lower_netlist(top="top", compile_properties=True, blast_memories_up_to=1024)
print(nl.top, len(nl.inputs), len(nl.states))

btor2_text, btor2_notes = nl.to_btor2()
aiger_bytes, aiger_notes = nl.to_aiger()           # binary .aig (binary=False for .aag)
yosys_json, yosys_notes = nl.to_yosys_json()
```

When a design has compiler errors or unsupported constructs, `lower_netlist()` raises `pysvlang.LowerError` with `.diagnostics` and `.unsupported` attributes.

## Related Packages

- For writing custom `svlang lint` rules, use [`svlang_lint`](../guide/python_rule_sdk.md).
- For multi-domain SV + UPF + SDC + SystemRDL graphs and zero-copy Apache Arrow tables, use [`svlang-sdk`](svlang-sdk.md).
