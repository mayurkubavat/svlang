"""svlang-lint Python Plugin SDK.

Enables verification teams to author custom SystemVerilog and UVM lint rules in
Python and configure projects with composable Python classes.
"""

from .config import ConfigError, ProjectConfig, RuleConfig, Waiver
from .context import (
    Argument,
    CallInfo,
    ClassInfo,
    ConfigDbAccess,
    Context,
    MemberInfo,
    MethodInfo,
    PropertyInfo,
    TlmConnection,
    TlmPort,
)
from .rule import Fix, FixSafety, Rule, Severity, Violation

__version__ = "0.10.4"
__all__ = [
    "Rule",
    "Severity",
    "Fix",
    "FixSafety",
    "Violation",
    "Context",
    "ClassInfo",
    "MemberInfo",
    "MethodInfo",
    "PropertyInfo",
    "CallInfo",
    "Argument",
    "ConfigDbAccess",
    "TlmPort",
    "TlmConnection",
    "ProjectConfig",
    "RuleConfig",
    "Waiver",
    "ConfigError",
]
