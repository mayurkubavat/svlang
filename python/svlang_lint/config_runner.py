"""Load a Python project config and serialize it as JSON for the svlang CLI.

Usage::

    python3 -m svlang_lint.config_runner --config .svlang/config.py --out cfg.json

The config file may define ``config = SomeProject()`` explicitly. Otherwise the
runner picks the single most-derived :class:`ProjectConfig` subclass defined in
the file (base classes imported from shared files are not candidates).
"""

import argparse
import importlib.util
import inspect
import json
import os
import sys
import traceback
from typing import Union

from . import config as config_module
from .config import ConfigError, ProjectConfig

_CONFIG_DIR_NAMES = (".svlang", ".svlang-lint")
_module_seq = 0


def load_config(path: str) -> ProjectConfig:
    """Load a project config file and return an instantiated :class:`ProjectConfig`.

    Resets layer tracking and parent-project caches for a clean top-level load.

    Args:
        path: Filesystem path to the Python config file.

    Returns:
        Instantiated :class:`ProjectConfig` selected from ``path``.

    Raises:
        ConfigError: If the file cannot be imported or has no valid config.

    """
    config_module._loaded_layers.clear()
    config_module._parent_cache.clear()
    explicit = load_config_class(path)
    return explicit if isinstance(explicit, ProjectConfig) else explicit()


def load_config_class(path: str) -> Union[type, ProjectConfig]:
    """Load the selected ``ProjectConfig`` class (or instance) from ``path``.

    Args:
        path: Filesystem path to the Python config file.

    Returns:
        Selected :class:`ProjectConfig` subclass or instance.

    Raises:
        ConfigError: If importing or resolving the config fails.

    """
    path = os.path.abspath(path)
    config_module._loaded_layers.append(path)
    config_module._loading.append(path)
    try:
        return _load(path)
    finally:
        config_module._loading.pop()


def _load(path: str) -> Union[type, ProjectConfig]:
    """Import ``path`` into a unique module name and select its project config.

    Args:
        path: Absolute filesystem path to the Python config file.

    Returns:
        Selected :class:`ProjectConfig` subclass or instance.

    Raises:
        ConfigError: If the file cannot be loaded or config selection is
            ambiguous or missing.

    """
    global _module_seq
    config_dir = os.path.dirname(path)
    # Let configs import shared team bases sitting next to them.
    if config_dir not in sys.path:
        sys.path.insert(0, config_dir)
    # If config lives in .svlang/ or .svlang-lint/, also add the project root
    # so config.py can import repository packages and modules.
    if os.path.basename(config_dir) in _CONFIG_DIR_NAMES:
        parent_dir = os.path.dirname(config_dir)
        if parent_dir and parent_dir not in sys.path:
            sys.path.insert(1, parent_dir)

    # Unique per load so layered configs and repeated calls never collide.
    _module_seq += 1
    module_name = f"_svlang_lint_project_config_{_module_seq}"
    spec = importlib.util.spec_from_file_location(module_name, path)
    if not spec or not spec.loader:
        raise ConfigError(f"cannot import {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    spec.loader.exec_module(module)

    explicit = getattr(module, "config", None)
    if explicit is not None:
        if inspect.isclass(explicit) and issubclass(explicit, ProjectConfig):
            return explicit
        if isinstance(explicit, ProjectConfig):
            return explicit
        raise ConfigError(
            "'config' must be a ProjectConfig subclass or instance"
        )

    local = [
        obj
        for _, obj in inspect.getmembers(module, inspect.isclass)
        if issubclass(obj, ProjectConfig)
        and obj is not ProjectConfig
        and obj.__module__ == module_name
    ]
    leaves = [
        c
        for c in local
        if not any(o is not c and issubclass(o, c) for o in local)
    ]
    if not leaves:
        raise ConfigError(
            "no ProjectConfig subclass found; define one or set "
            "'config = MyProject'"
        )
    if len(leaves) > 1:
        names = ", ".join(sorted(c.__name__ for c in leaves))
        raise ConfigError(
            f"several ProjectConfig classes found ({names}); "
            "set 'config = <one of them>'"
        )
    return leaves[0]


def main() -> int:
    """CLI entry point for serializing a Python project config to JSON.

    Returns:
        Process exit code (``0`` on success, ``1`` on config or runtime error).

    """
    parser = argparse.ArgumentParser(
        description="svlang-lint Python config loader"
    )
    parser.add_argument(
        "--config", required=True, help="Path to the Python config file"
    )
    parser.add_argument(
        "--out", required=True, help="Where to write the JSON form"
    )
    args = parser.parse_args()

    try:
        cfg = load_config(args.config)
        data = cfg.to_dict()
        data["source"] = type(cfg).__qualname__
        if len(config_module._loaded_layers) > 1:
            data["layers"] = list(config_module._loaded_layers)
    except ConfigError as e:
        sys.stderr.write(f"{args.config}: {e}\n")
        return 1
    except Exception:
        sys.stderr.write(traceback.format_exc())
        return 1

    with open(args.out, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
