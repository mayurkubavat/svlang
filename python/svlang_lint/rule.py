"""Base classes and data types for custom Python lint rules.

Subclass ``Rule``, set its metadata, and override the hooks you need. The runner
calls ``analyze(ctx)``, which by default walks the model and calls, in order:

    analyze_class(cls, ctx)            every user class
    on_method(cls, method, ctx)        every method of that class
    on_call(cls, method, call, ctx)    every call in that method; set
                                       ``calls = {...}`` to receive only calls
                                       with those names

Report with ``self.report(ctx, "message", at=element)``; any model element
(class, method, call, property, config_db access, port) gives the location. Rule
options come from the project config: ``self.option(ctx, "max_depth", 3)`` reads
``class MyRule(RuleConfig): max_depth = 5`` (or the JSON "options" of the rule).

Rules are ordinary classes, so a team customizes one by subclassing it and
overriding a method or attribute; only leaf classes run (a rule with subclasses
in the same files is treated as a base class).
"""

from __future__ import annotations

from dataclasses import dataclass, field
from enum import Enum
from typing import TYPE_CHECKING, Any, ClassVar, List, Optional, Sequence, Set

if TYPE_CHECKING:
    from .context import CallInfo, ClassInfo, Context, Located, MethodInfo


class Severity(Enum):
    """Diagnostic severity level for rule findings and waivers."""

    Error = "Error"
    Warning = "Warning"
    Info = "Info"


class FixSafety(Enum):
    """Whether ``--fix`` may write a fix; ``DisplayOnly`` is never written."""

    Safe = "safe"
    Unsafe = "unsafe"
    DisplayOnly = "display-only"


@dataclass
class Fix:
    """Suggested source rewrite; ``line`` and ``column`` are 1-based."""

    replacement: str
    description: str = ""
    safety: FixSafety = FixSafety.Safe
    line: int = 0
    column: int = 1
    end_line: int = 0
    end_column: int = 0


@dataclass
class Violation:
    """Single lint finding emitted by a Python rule."""

    rule_id: str
    rule_name: str
    message: str
    severity: Severity
    filename: str
    line: int
    column: int
    fixes: List[Fix] = field(default_factory=list)


class Rule:
    """Base class for all custom Python ``svlang-lint`` rules."""

    id: str = "CUSTOM-001"
    name: str = "CustomRule"
    category: str = "Custom"
    description: str = "User-authored custom verification rule."
    default_severity: Severity = Severity.Warning
    # Names of calls on_call() receives; None means every call.
    calls: ClassVar[Optional[Set[str]]] = None
    # Set True on a rule meant only as a base for other rules.
    abstract: ClassVar[bool] = False

    def analyze(self, context: Context) -> None:
        """Walk classes, methods, and calls in the semantic model.

        Args:
            context: Semantic design model and violation collector.

        """
        wants_methods = type(self).on_method is not Rule.on_method
        wants_calls = type(self).on_call is not Rule.on_call
        for cls in context.classes:
            self.analyze_class(cls, context)
            if not (wants_methods or wants_calls):
                continue
            for method in cls.methods:
                if wants_methods:
                    self.on_method(cls, method, context)
                if wants_calls:
                    for call in method.calls:
                        if self.calls is None or call.name in self.calls:
                            self.on_call(cls, method, call, context)

    def analyze_class(self, cls: ClassInfo, context: Context) -> None:
        """Inspect one user class from the semantic model.

        Args:
            cls: Class metadata record.
            context: Semantic design model and violation collector.

        """

    def on_method(
        self, cls: ClassInfo, method: MethodInfo, context: Context
    ) -> None:
        """Inspect one method declared on ``cls``.

        Args:
            cls: Enclosing class metadata record.
            method: Method metadata record.
            context: Semantic design model and violation collector.

        """

    def on_call(
        self,
        cls: ClassInfo,
        method: MethodInfo,
        call: CallInfo,
        context: Context,
    ) -> None:
        """Inspect one call made inside ``method`` (filtered by ``calls``).

        Args:
            cls: Enclosing class metadata record.
            method: Enclosing method metadata record.
            call: Call site metadata record.
            context: Semantic design model and violation collector.

        """

    def option(self, context: Context, key: str, default: Any = None) -> Any:
        """Look up a rule option configured in the project config.

        Args:
            context: Semantic design model carrying resolved rule options.
            key: Option attribute name.
            default: Value returned when the option is not configured.

        Returns:
            Configured option value or ``default``.

        """
        return context.option(
            self.id, key, default, rule_name=type(self).__name__
        )

    def report(
        self,
        context: Context,
        message: str,
        at: Optional[Located] = None,
        severity: Optional[Severity] = None,
        filename: str = "",
        line: int = 1,
        column: int = 1,
        fixes: Optional[Sequence[Fix]] = None,
    ) -> None:
        """Report a finding at a model element (``at``) or explicit location.

        Args:
            context: Violation collector context.
            message: Human-readable diagnostic message.
            at: Optional located model element supplying file/line/column.
            severity: Override severity (defaults to ``default_severity``).
            filename: Explicit file path when ``at`` is ``None``.
            line: Explicit 1-based line number when ``at`` is ``None``.
            column: Explicit 1-based column number when ``at`` is ``None``.
            fixes: Optional sequence of suggested rewrites.

        """
        if at is not None:
            filename, line, column = at.filename, at.line, at.column
        context.report(
            rule_id=self.id,
            rule_name=self.name,
            message=message,
            severity=severity or self.default_severity,
            filename=filename,
            line=line,
            column=column,
            fixes=list(fixes) if fixes is not None else None,
        )
