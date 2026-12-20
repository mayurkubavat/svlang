# `abi/` — Frozen Binary-Stable Application Binary Interface Layer

Layer 3 ABI firewall separating the internal C++23 compiler spine (`sv::*`) from external consumers, dynamic plugins, and language bindings (C, C++, Python/PyArrow, Rust, Go).

## Components

| Directory | CMake Targets | Responsibility |
| --- | --- | --- |
| [`c/`](c/README.md) | `sv::sdk_c` (`libsvlang_sdk_c` shared), `sv::c_api` (`sv_c_api` static) | Frozen v1.2 C11 ABI (`<svsdk/c_api.h>`, 49 `svsdk_*` symbols), Apache Arrow C Data & Stream Interface (`<svsdk/arrow_abi.h>`), and C11 plugin vtable SPI (`<svsdk/plugin_abi.h>`). |

## Verification

```bash
./scripts/abi_gate.sh
ctest --preset dev -R sv_c_api_test --output-on-failure
```
