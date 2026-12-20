"""Dynamic discovery and execution runner for custom Python lint rules."""

import argparse
import importlib.util
import inspect
import json
import os
import sys
import traceback
from typing import List, Optional, Type

from .context import Context
from .rule import Rule


def load_rules_from_file(
    file_path: str,
    errors: Optional[List[str]] = None,
) -> List[Type[Rule]]:
    """Dynamically import a Python file and discover all ``Rule`` subclasses.

    Adds the rule file's parent directory to ``sys.path`` so sibling helper
    modules can be imported cleanly.

    Args:
        file_path: Path to a Python rule module.
        errors: Optional list populated with error messages if importing fails.

    Returns:
        List of :class:`Rule` subclasses defined directly in ``file_path``.

    """
    rule_classes: List[Type[Rule]] = []
    abs_path = os.path.abspath(file_path)
    parent_dir = os.path.dirname(abs_path)
    if parent_dir and parent_dir not in sys.path:
        sys.path.insert(0, parent_dir)

    # Unique module name so two rule files with the same basename do not collide.
    stem = os.path.splitext(os.path.basename(abs_path))[0]
    module_name = f"svlang_lint_rules_{stem}_{abs(hash(abs_path))}"

    spec = importlib.util.spec_from_file_location(module_name, abs_path)
    if not spec or not spec.loader:
        msg = f"[svlang-lint-python] Error importing {file_path}: invalid spec"
        sys.stderr.write(f"{msg}\n")
        if errors is not None:
            errors.append(msg)
        return []

    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    try:
        spec.loader.exec_module(module)
    except Exception as e:
        msg = f"[svlang-lint-python] Error importing {file_path}: {e}"
        sys.stderr.write(f"{msg}\n")
        if errors is not None:
            errors.append(msg)
        return []

    for _, obj in inspect.getmembers(module, inspect.isclass):
        # Only rules defined in this file, not imported base classes.
        if (
            issubclass(obj, Rule)
            and obj is not Rule
            and obj.__module__ == module_name
        ):
            rule_classes.append(obj)

    return rule_classes


def discover_rules(
    target_path: str,
    errors: Optional[List[str]] = None,
) -> List[Type[Rule]]:
    """Discover leaf :class:`Rule` classes from a Python file or directory.

    Args:
        target_path: Path to a ``.py`` file or directory of rule files.
        errors: Optional list populated with any module import error messages.

    Returns:
        List of concrete leaf :class:`Rule` subclasses.

    """
    discovered: List[Type[Rule]] = []
    if os.path.isfile(target_path) and target_path.endswith(".py"):
        discovered.extend(load_rules_from_file(target_path, errors=errors))
    elif os.path.isdir(target_path):
        for root, _, files in os.walk(target_path):
            for file in sorted(files):
                if file.endswith(".py") and not file.startswith("__"):
                    discovered.extend(
                        load_rules_from_file(
                            os.path.join(root, file), errors=errors
                        )
                    )
    return leaf_rules(discovered)


def leaf_rules(classes: List[Type[Rule]]) -> List[Type[Rule]]:
    """Drop abstract rules and base rules extended by another discovered rule.

    Args:
        classes: Candidate :class:`Rule` subclasses.

    Returns:
        Filtered list containing only concrete leaf rules.

    """
    leaves: List[Type[Rule]] = []
    for c in classes:
        if c.__dict__.get("abstract", False):
            continue
        if any(o is not c and issubclass(o, c) for o in classes):
            continue
        leaves.append(c)
    return leaves


def main(argv: Optional[List[str]] = None) -> None:
    """CLI entry point for executing Python rules against a semantic model.

    Args:
        argv: Optional argument list (defaults to ``sys.argv[1:]``).

    """
    parser = argparse.ArgumentParser(
        description="svlang-lint Python Rule Plugin Runner"
    )
    parser.add_argument(
        "--rules", required=True, help="Path to Python rule file or directory"
    )
    parser.add_argument(
        "--model",
        required=True,
        help="Path to input semantic model JSON file",
    )
    args = parser.parse_args(argv)

    if not os.path.exists(args.model):
        sys.stderr.write(
            f"[svlang-lint-python] Model file not found: {args.model}\n"
        )
        sys.exit(1)

    with open(args.model, "r", encoding="utf-8") as f:
        try:
            model_data = json.load(f)
        except Exception as e:
            sys.stderr.write(
                f"[svlang-lint-python] Failed to parse model JSON: {e}\n"
            )
            sys.exit(1)

    import_errors: List[str] = []
    rule_classes = discover_rules(args.rules, errors=import_errors)
    if not rule_classes:
        if not import_errors:
            sys.stderr.write(
                "[svlang-lint-python] No Rule subclasses discovered in "
                f"{args.rules}\n"
            )
        print(json.dumps([]))
        if import_errors:
            sys.exit(1)
        return

    context = Context(model_data)

    # stdout carries the findings JSON; rule prints are redirected to stderr.
    real_stdout = sys.stdout
    sys.stdout = sys.stderr
    failed = bool(import_errors)
    try:
        for rule_cls in rule_classes:
            try:
                rule_cls().analyze(context)
            except Exception:
                sys.stderr.write(
                    "[svlang-lint-python] Exception running rule "
                    f"{rule_cls.__name__}:\n"
                )
                traceback.print_exc()
                failed = True
    finally:
        sys.stdout = real_stdout

    results = [
        {
            "rule_id": v.rule_id,
            "rule_name": v.rule_name,
            "message": v.message,
            "severity": v.severity.value,
            "filename": v.filename,
            "line": v.line,
            "column": v.column,
            "fixes": [
                {
                    "description": f.description,
                    "replacement": f.replacement,
                    "safety": (
                        f.safety.value
                        if hasattr(f.safety, "value")
                        else str(f.safety)
                    ),
                    "line": f.line or v.line,
                    "column": f.column,
                    "endLine": f.end_line,
                    "endColumn": f.end_column,
                }
                for f in v.fixes
            ],
        }
        for v in context.violations
    ]

    print(json.dumps(results, indent=2))
    if failed:
        sys.exit(2)


if __name__ == "__main__":
    main()
