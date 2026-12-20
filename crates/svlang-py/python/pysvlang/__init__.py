"""Python bindings for svlang, a pure-Rust IEEE 1800-2023 SystemVerilog front end.

Example:
    ```python
    import pysvlang

    comp = pysvlang.Compilation(
        ["rtl/top.sv"],
        include_dirs=["rtl"],
        defines={"SYNTH": None},
    )
    for diag in comp.diagnostics():
        print(diag)
    for node in comp.trees[0].root.find_all("ModuleDecl"):
        print(node.child("Name").bare_text, node.location)
    nl = comp.lower_netlist()
    print(nl.top, len(nl.states))
    ```

"""

from ._pysvlang import (
    NET_OPS,
    SYNTAX_KINDS,
    TOKEN_KINDS,
    VALUE_KINDS,
    Check,
    Class,
    Compilation,
    Design,
    Diagnostic,
    IncludeEdge,
    Liveness,
    Location,
    LowerError,
    MacroDef,
    MacroUse,
    Memory,
    MemoryWrite,
    Method,
    MethodArgument,
    Netlist,
    NetlistDiagnostic,
    Package,
    Property,
    Register,
    Scope,
    ScopeSignal,
    Signal,
    SkippedRange,
    SourceSpan,
    SvlangError,
    SyntaxError,
    SyntaxNode,
    SyntaxTree,
    Token,
    Value,
    __version__,
    format_scoped_call,
    format_type,
)

__all__ = [
    "Check",
    "Class",
    "Compilation",
    "Design",
    "Diagnostic",
    "IncludeEdge",
    "Liveness",
    "Location",
    "LowerError",
    "MacroDef",
    "MacroUse",
    "Memory",
    "MemoryWrite",
    "Method",
    "MethodArgument",
    "NET_OPS",
    "Netlist",
    "NetlistDiagnostic",
    "Package",
    "Property",
    "Register",
    "Scope",
    "ScopeSignal",
    "Signal",
    "SkippedRange",
    "SourceSpan",
    "SvlangError",
    "SYNTAX_KINDS",
    "SyntaxError",
    "SyntaxNode",
    "SyntaxTree",
    "Token",
    "TOKEN_KINDS",
    "Value",
    "VALUE_KINDS",
    "__version__",
    "format_scoped_call",
    "format_type",
]
