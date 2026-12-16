"""
svlang-lint Python Plugin SDK
Enables verification teams to author custom SystemVerilog and UVM lint rules in Python.
"""

from .rule import Fix, FixSafety, Rule, Severity, Violation
from .context import (Context, ClassInfo, MemberInfo, MethodInfo, PropertyInfo, CallInfo,
                      Argument, ConfigDbAccess, TlmPort, TlmConnection)
from .config import ProjectConfig, RuleConfig, Waiver, ConfigError

__version__ = "0.10.2.post1"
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
