"""svlang project configuration, written as plain Python classes.

A project config is a ``ProjectConfig`` subclass. Rule settings are
``RuleConfig`` subclasses attached to it, and waivers are ``Waiver`` objects.
Because everything is a class, teams can share a base config and override
just the parts they need::

    from svlang_lint.config import ProjectConfig, RuleConfig, Waiver, Severity

    class CompanyBase(ProjectConfig):
        library_paths = ["$UVM_HOME", "vip/**"]

        class MaxLineLength(RuleConfig):
            max_columns = 120

    class MyBlock(CompanyBase):
        exclude_paths = ["**/generated/**"]

        class MaxLineLength(CompanyBase.MaxLineLength):
            max_columns = 140  # override one option, keep the rest

        waivers = CompanyBase.waivers + [
            Waiver(
                "UVM-OBJ-002",
                path="tb/stress_seq.sv",
                line=142,
                reason="Objection in loop verified for stress bench",
            ),
        ]

    class LegacyMacros(Waiver):  # reusable, subclassable waiver
        rules = ["SVL-STY-001"]
        paths = ["**/legacy/**"]
        reason = "Vendor macros we cannot edit"
        expires = "2027-06-30"

The ``svlang`` CLI runs this file through ``python3 -m svlang_lint.config_runner``,
which serializes the selected config to JSON with ``to_dict()``.
"""

import copy
import datetime
import inspect
import os
import re
from typing import Any, Dict, List, Optional, Union

from .rule import Severity

__all__ = [
    "ProjectConfig",
    "RuleConfig",
    "Waiver",
    "Severity",
    "ConfigError",
    "parent_project",
]


class ConfigError(Exception):
    """Raised for a syntactically valid Python file that is an invalid config."""


def _severity_name(value: Union[Severity, str, None]) -> Optional[str]:
    """Normalize a severity enum or string to an uppercase JSON token.

    Args:
        value: :class:`Severity` enum, string name, or ``None``.

    Returns:
        ``"ERROR"``, ``"WARNING"``, ``"INFO"``, or ``None``.

    Raises:
        ConfigError: If ``value`` is not a recognized severity.

    """
    if value is None:
        return None
    if isinstance(value, Severity):
        return value.value.upper()
    name = str(value).strip().upper()
    if name not in ("ERROR", "WARNING", "INFO"):
        raise ConfigError(
            f"unknown severity {value!r}; use Severity.Error, "
            "Severity.Warning or Severity.Info"
        )
    return name


def _path_list(owner: str, attr: str, value: Any) -> List[str]:
    """Validate and normalize a single path string or sequence of path strings.

    Args:
        owner: Enclosing class or waiver label for error reporting.
        attr: Attribute name being validated.
        value: Raw attribute value.

    Returns:
        List of path strings.

    Raises:
        ConfigError: If ``value`` is neither a string nor a sequence of strings.

    """
    if isinstance(value, str):
        return [value]
    if not isinstance(value, (list, tuple)) or not all(
        isinstance(p, str) for p in value
    ):
        raise ConfigError(f"{owner}.{attr} must be a list of path strings")
    return list(value)


class RuleConfig:
    """Settings for one lint rule.

    The rule is identified by ``rule`` (an ID such as ``"SVL-STY-013"`` or a
    name such as ``"MaxLineLength"``); when ``rule`` is not set, the class name
    is used. Any other public class attribute becomes a rule option that the
    rule reads at run time (for example ``max_columns`` on ``MaxLineLength``).
    """

    rule: Optional[str] = None
    enabled: bool = True
    severity: Optional[Severity] = None
    exclude_paths: List[str] = []
    only_paths: List[str] = []

    _RESERVED = ("rule", "enabled", "severity", "exclude_paths", "only_paths")

    @classmethod
    def rule_key(cls) -> str:
        """Return the rule ID or name this configuration targets."""
        return cls.rule or cls.__name__

    @classmethod
    def options(cls) -> Dict[str, Any]:
        """Collect option attributes across the class hierarchy (subclasses win).

        Returns:
            Dictionary of scalar rule options.

        Raises:
            ConfigError: If an option value is not ``bool``, ``int``, ``float``,
                or ``str``.

        """
        opts: Dict[str, Any] = {}
        for klass in reversed(cls.__mro__):
            if klass is object or klass is RuleConfig:
                continue
            for key, value in vars(klass).items():
                if key.startswith("_") or key in RuleConfig._RESERVED:
                    continue
                if callable(value) or isinstance(
                    value, (classmethod, staticmethod, property)
                ):
                    continue
                if not isinstance(value, (bool, int, float, str)):
                    raise ConfigError(
                        f"{cls.__qualname__}.{key}: rule options must be "
                        "bool, int, float or str"
                    )
                opts[key] = value
        return opts

    @classmethod
    def to_dict(cls) -> Dict[str, Any]:
        """Serialize this rule configuration to a JSON-compatible dictionary.

        Returns:
            Dictionary matching the ``svlang`` JSON rule config schema.

        """
        out: Dict[str, Any] = {"enabled": bool(cls.enabled)}
        sev = _severity_name(cls.severity)
        if sev:
            out["severity"] = sev
        paths = _path_list(
            cls.__qualname__, "exclude_paths", cls.exclude_paths
        )
        if paths:
            out["exclude_paths"] = paths
        only = _path_list(cls.__qualname__, "only_paths", cls.only_paths)
        if only:
            out["only_paths"] = only
        opts = cls.options()
        if opts:
            out["options"] = opts
        return out


class Waiver:
    """Approved lint exception; ``reason`` is mandatory so every waiver is reviewable.

    Write one inline::

        Waiver("UVM-OBJ-002", path="tb/stress_seq.sv", line=142, reason="...")

    or as a class, which can be shared and subclassed::

        class LegacyMacros(Waiver):
            rules = ["SVL-STY-001", "SVL-STY-009"]
            paths = ["**/legacy/**"]
            reason = "Vendor macros we cannot edit"
            owner = "dv-infra"
            expires = "2027-06-30"
            message = "trailing semicolon"
            severity = Severity.Info  # keep reporting, at a lower severity

    ``rules`` / ``paths`` default to every rule / every file; ``line`` to any
    line. ``paths`` use the same glob syntax as ``library_paths``. ``message``,
    when set, is a regular expression searched against the diagnostic text; the
    waiver applies only when it matches. With ``severity`` the finding is not
    hidden but reported at that severity, with ``"[re-graded by ...]"`` after
    its message. A waiver past its ``expires`` date (YYYY-MM-DD) stops applying
    and is reported.
    """

    rules: List[str] = []
    paths: List[str] = []
    line: Optional[int] = None
    reason: str = ""
    owner: Optional[str] = None
    expires: Optional[str] = None
    message: Optional[str] = None
    severity: Union[Severity, str, None] = None

    def __init__(
        self,
        rule: Optional[str] = None,
        *,
        reason: Optional[str] = None,
        path: Optional[str] = None,
        line: Optional[int] = None,
        rules: Optional[List[str]] = None,
        paths: Optional[List[str]] = None,
        owner: Optional[str] = None,
        expires: Optional[str] = None,
        message: Optional[str] = None,
        severity: Union[Severity, str, None] = None,
    ) -> None:
        """Create and validate a waiver instance.

        Args:
            rule: Single rule ID or name to waive.
            reason: Mandatory human-readable justification.
            path: Single file path or glob to match.
            line: Optional 1-based line number to match.
            rules: Optional list of rule IDs or names to waive.
            paths: Optional list of file paths or globs to match.
            owner: Optional responsible person or team.
            expires: Optional ISO-8601 expiration date (``YYYY-MM-DD``).
            message: Optional regex matched against diagnostic text.
            severity: Optional downgraded severity instead of full suppression.

        Raises:
            ConfigError: If any field fails validation.

        """
        if rule is not None:
            self.rules = [rule]
        if rules is not None:
            self.rules = list(rules)
        if path is not None:
            self.paths = [path]
        if paths is not None:
            self.paths = list(paths)
        if line is not None:
            self.line = line
        if reason is not None:
            self.reason = reason
        if owner is not None:
            self.owner = owner
        if expires is not None:
            self.expires = expires
        if message is not None:
            self.message = message
        if severity is not None:
            self.severity = severity
        self.validate()

    @property
    def label(self) -> str:
        """Return a stable display label identifying this waiver."""
        if type(self) is not Waiver:
            return type(self).__qualname__
        return f"Waiver({', '.join(self.rules) or '*'})"

    def validate(self) -> None:
        """Validate all fields on this waiver.

        Raises:
            ConfigError: If rules, paths, reason, line, expires, message regex,
                or severity are invalid.

        """
        if isinstance(self.rules, str) or not all(
            isinstance(r, str) and r for r in self.rules
        ):
            raise ConfigError(
                f"{self.label}: rules must be a list of rule IDs or names"
            )
        _path_list(self.label, "paths", self.paths)
        if not self.reason or not str(self.reason).strip():
            raise ConfigError(f"{self.label} needs a non-empty reason")
        if self.line is not None and (
            isinstance(self.line, bool)
            or not isinstance(self.line, int)
            or self.line < 1
        ):
            raise ConfigError(
                f"{self.label}: line must be a positive integer"
            )
        if self.expires is not None:
            try:
                datetime.date.fromisoformat(str(self.expires))
            except ValueError as exc:
                raise ConfigError(
                    f"{self.label}: expires must be a YYYY-MM-DD date, "
                    f"got {self.expires!r}"
                ) from exc
        if self.message:
            try:
                re.compile(str(self.message))
            except re.error as exc:
                raise ConfigError(
                    f"{self.label}: invalid message regex {self.message!r}: {exc}"
                ) from exc
        try:
            _severity_name(self.severity)
        except ConfigError as exc:
            raise ConfigError(f"{self.label}: {exc}") from None

    def is_expired(self, today: Optional[datetime.date] = None) -> bool:
        """Return ``True`` if this waiver's ``expires`` date is before ``today``.

        Args:
            today: Optional reference date (defaults to ``datetime.date.today()``).

        Returns:
            ``True`` when expired, ``False`` otherwise.

        """
        if self.expires is None:
            return False
        ref_date = today or datetime.date.today()
        return datetime.date.fromisoformat(str(self.expires)) < ref_date

    def to_dict(self) -> Dict[str, Any]:
        """Serialize this waiver to a JSON-compatible dictionary.

        Returns:
            Dictionary representation consumed by the ``svlang`` engine.

        """
        out: Dict[str, Any] = {
            "rules": list(self.rules) or ["*"],
            "reason": self.reason,
            "label": self.label,
        }
        if self.paths:
            out["paths"] = list(self.paths)
        if self.line:
            out["line"] = self.line
        if self.owner:
            out["owner"] = self.owner
        if self.expires:
            out["expires"] = str(self.expires)
        if self.message:
            out["message"] = str(self.message)
        if self.severity is not None:
            out["severity"] = _severity_name(self.severity)
        return out

    def __repr__(self) -> str:
        """Return a concise debug representation of this waiver."""
        return f"{self.label}(paths={self.paths!r}, line={self.line!r})"


class ProjectConfig:
    """Base class for a project configuration.

    Attributes:
        sources: Files or globs to compile when none are given on the CLI.
        filelists: ``.f`` command files (paths relative to the file list).
        include_dirs: ``+incdir`` include search directories.
        defines: ``"NAME"`` or ``"NAME=VALUE"`` macro definitions.
        library_paths: Third-party code (UVM, VIP) compiled without reporting.
        exclude_paths: Project files excluded from linting (generated code).
        report_library_macro_expansions: Report findings inside library macros.
        preset: Default rule preset when ``--preset`` is omitted.
        waivers: List of :class:`Waiver` objects or subclasses.
        style: Optional style dictionary matching the JSON config schema.
        naming: Optional naming dictionary matching the JSON config schema.
        compat: Legacy compatibility dictionary accepted for old configs.

    Rule settings are :class:`RuleConfig` subclasses defined in (or assigned
    to) the class body. Subclasses inherit them and may replace one by defining
    a :class:`RuleConfig` with the same rule key.

    """

    sources: List[str] = []
    filelists: List[str] = []
    include_dirs: List[str] = []
    defines: List[str] = []
    library_paths: List[str] = []
    exclude_paths: List[str] = []
    report_library_macro_expansions: bool = False
    preset: str = ""
    waivers: List[Waiver] = []
    style: Dict[str, Any] = {}
    naming: Dict[str, Any] = {}
    compat: Dict[str, Any] = {}

    def rule_configs(self) -> List[type]:
        """Collect visible :class:`RuleConfig` classes; most-derived wins per key.

        Returns:
            List of effective :class:`RuleConfig` subclasses.

        """
        by_key: Dict[str, type] = {}
        for klass in reversed(type(self).__mro__):
            for value in vars(klass).values():
                if (
                    inspect.isclass(value)
                    and issubclass(value, RuleConfig)
                    and value is not RuleConfig
                ):
                    by_key[value.rule_key()] = value
        return list(by_key.values())

    def to_dict(self) -> Dict[str, Any]:
        """Serialize this project configuration into the JSON engine schema.

        Returns:
            JSON-compatible configuration dictionary.

        Raises:
            ConfigError: If any attribute, preset, or waiver is invalid.

        """
        name = type(self).__qualname__
        out: Dict[str, Any] = {
            "library_paths": _path_list(
                name, "library_paths", self.library_paths
            ),
            "exclude_paths": _path_list(
                name, "exclude_paths", self.exclude_paths
            ),
            "report_library_macro_expansions": bool(
                self.report_library_macro_expansions
            ),
            "rules": {rc.rule_key(): rc.to_dict() for rc in self.rule_configs()},
        }
        for key in ("sources", "filelists", "include_dirs", "defines"):
            values = _path_list(name, key, getattr(self, key))
            if values:
                out[key] = values
        if self.preset:
            if not isinstance(self.preset, str):
                raise ConfigError(
                    f"{name}.preset must be a preset name, got {self.preset!r}"
                )
            out["preset"] = self.preset
        out["waivers"] = []
        warnings: List[str] = []
        for w in self.waivers:
            if inspect.isclass(w) and issubclass(w, Waiver):
                w = w()
            if not isinstance(w, Waiver):
                raise ConfigError(
                    f"{name}.waivers must contain Waiver objects or classes, "
                    f"got {w!r}"
                )
            if w.is_expired():
                owner = f" (owner: {w.owner})" if w.owner else ""
                warnings.append(
                    f"waiver {w.label} expired on {w.expires}{owner}; "
                    "it no longer applies"
                )
                out.setdefault("expired_waivers", []).append(
                    f"{w.label} expired {w.expires}{owner}"
                )
                continue
            out["waivers"].append(w.to_dict())
        if warnings:
            out["warnings"] = warnings
        if self.style:
            out["style"] = dict(self.style)
        if self.naming:
            out["naming"] = dict(self.naming)
        if self.compat:
            out["compat"] = dict(self.compat)
        return out


# ---------------------------------------------------------------------------
# Layered configs: a sub-tree (a VIP, a block-level env) can keep its own
# .svlang/config.py or .svlang-lint/config.py and build on the project's:
#
#     from svlang_lint.config import parent_project
#
#     class BlockEnv(parent_project()):
#         exclude_paths = parent_project().exclude_paths + ["gen/**"]
#
# The loader sets the path of the config being loaded; parent_project() finds
# the next config file further up and returns its project class with its
# relative paths made absolute, so they keep pointing where the parent meant.

_CONFIG_DIR_NAMES = (".svlang", ".svlang-lint")
_loading: List[str] = []          # stack of config files being loaded (absolute)
_loaded_layers: List[str] = []    # every config file loaded for this run, child first
_parent_cache: Dict[str, type] = {}

_PATH_ATTRS = (
    "sources",
    "filelists",
    "include_dirs",
    "library_paths",
    "exclude_paths",
)


def _project_root(config_path: str) -> str:
    """Return the project root directory owning ``config_path``.

    Args:
        config_path: Path to a Python config file.

    Returns:
        Parent of ``.svlang`` / ``.svlang-lint`` if inside one, else the
        directory containing ``config_path``.

    """
    d = os.path.dirname(os.path.abspath(config_path))
    return os.path.dirname(d) if os.path.basename(d) in _CONFIG_DIR_NAMES else d


def _anchor(path: str, root: str) -> str:
    """Anchor a relative path against ``root`` while preserving globs and env vars.

    Env-var prefixes (``$``), home prefixes (``~``), absolute paths, and
    bare-filename globs (containing ``*``, ``?``, or ``[`` with no path
    separator) are left untouched. Single-segment relative paths such as
    ``"inc"`` or ``"top.sv"`` are anchored to ``root``.

    Args:
        path: Raw path or glob string from a parent configuration.
        root: Absolute root directory of the parent project.

    Returns:
        Anchored absolute path or preserved pattern string.

    """
    if not path or path.startswith(("$", "~")) or os.path.isabs(path):
        return path
    has_sep = "/" in path or "\\" in path
    if not has_sep and any(ch in path for ch in "*?["):
        return path
    return os.path.normpath(os.path.join(root, path))


def _anchored_class(target: Union[type, ProjectConfig], root: str) -> type:
    """Build a ``ProjectConfig`` subclass with relative paths anchored to ``root``.

    Accepts either a :class:`ProjectConfig` subclass or an instance (when the
    parent config file assigned ``config = MyParent()``), and preserves
    :class:`Waiver` subclass types so their ``label`` remains intact.

    Args:
        target: Parent :class:`ProjectConfig` subclass or instance.
        root: Absolute project root directory of the parent config.

    Returns:
        New :class:`ProjectConfig` subclass with anchored paths.

    """
    if isinstance(target, ProjectConfig):
        cls = type(target)
        inst = target
    else:
        cls = target
        inst = target()

    attrs: Dict[str, Any] = {}
    if isinstance(target, ProjectConfig):
        for scalar in (
            "report_library_macro_expansions",
            "preset",
            "style",
            "naming",
            "compat",
        ):
            if scalar in vars(inst):
                attrs[scalar] = vars(inst)[scalar]

    for name in _PATH_ATTRS:
        value = getattr(inst, name, [])
        if isinstance(value, str):
            value = [value]
        attrs[name] = [_anchor(p, root) for p in value]

    waivers = []
    for w in getattr(inst, "waivers", []):
        if inspect.isclass(w) and issubclass(w, Waiver):
            w = w()
        if isinstance(w, Waiver) and w.paths:
            anchored_w = copy.copy(w)
            anchored_w.paths = [_anchor(p, root) for p in w.paths]
            anchored_w.validate()
            w = anchored_w
        waivers.append(w)
    attrs["waivers"] = waivers

    for rc in inst.rule_configs():
        if rc.exclude_paths or rc.only_paths:
            attrs[rc.__name__] = type(
                rc.__name__,
                (rc,),
                {
                    "rule": rc.rule_key(),
                    "exclude_paths": [
                        _anchor(p, root) for p in rc.exclude_paths
                    ],
                    "only_paths": [_anchor(p, root) for p in rc.only_paths],
                },
            )
    return type(cls.__name__, (cls,), attrs)


def parent_project() -> type:
    """Return the anchored project class of the nearest enclosing config.

    Searches parent directories upward for ``.svlang/config.py`` or
    ``.svlang-lint/config.py`` above the current config's project root.

    Returns:
        Anchored :class:`ProjectConfig` subclass suitable for inheritance.

    Raises:
        ConfigError: If called outside config loading or no parent config exists.

    """
    if not _loading:
        raise ConfigError(
            "parent_project() can only be called from a config being loaded "
            "by svlang-lint"
        )
    current = _loading[-1]
    if current in _parent_cache:
        return _parent_cache[current]
    start = os.path.dirname(_project_root(current))
    d = start
    candidate: Optional[str] = None
    while True:
        for dir_name in _CONFIG_DIR_NAMES:
            probe = os.path.join(d, dir_name, "config.py")
            if os.path.isfile(probe) and os.path.abspath(probe) != current:
                candidate = probe
                break
        if candidate is not None:
            break
        parent = os.path.dirname(d)
        if parent == d:
            raise ConfigError(
                "parent_project(): no .svlang/config.py or "
                f".svlang-lint/config.py above {_project_root(current)}"
            )
        d = parent
    # Late import: config_runner imports this module.
    from .config_runner import load_config_class

    cls = _anchored_class(
        load_config_class(candidate), _project_root(candidate)
    )
    _parent_cache[current] = cls
    return cls
