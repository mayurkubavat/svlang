# svlang-sdk Examples

Progressive examples and shared hardware fixtures for building EDA tools, custom analysis passes, C11/C++23 integrations, and cross-domain SystemVerilog + UPF workflows with `svlang-sdk`.

## Directory Layout

| Path | Audience & Purpose | Status |
| :--- | :--- | :--- |
| [`getting_started/`](getting_started/README.md) | Five standalone polyglot small-tool examples (<150 LOC each) across C11, C++23, Python/PyArrow, and Safe Rust | Runnable & verified |
| [`deep_dives/`](deep_dives/README.md) | Production integration patterns (C++23 RAII, Arrow/PyArrow zero-copy, macro-safe refactoring, incremental query hosts) | Reference guide |
| [`resources/`](resources/) | Shared IEEE 1800-2023 RTL ([`sample_alu.sv`](resources/sample_alu.sv)) and IEEE 1801-2024 UPF ([`sample_power.upf`](resources/sample_power.upf)) fixtures | Ready to use |

## Prerequisites

Build and install `svlang-sdk` into a local staging prefix from the `sdk/` root:

```bash
cd /path/to/svlang/sdk
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /tmp/svlang-sdk-prefix
```

Alternatively, run the full 7-step verification gate (which builds all presets, verifies the C ABI firewall, installs to a temporary prefix, and compiles and executes both standalone C11 examples):

```bash
./scripts/gate.sh
```

## Quick Run (`getting_started/`)

```bash
# 1. C11 ABI end-to-end smoke (VFS -> Snapshot -> DesignGraph -> JSON & Arrow -> Lint)
cmake -S examples/getting_started/c_abi_smoke -B /tmp/build_c_abi_smoke -G Ninja \
  -DCMAKE_PREFIX_PATH=/tmp/svlang-sdk-prefix
cmake --build /tmp/build_c_abi_smoke
/tmp/build_c_abi_smoke/c_abi_smoke

# 2. C11 microkernel plugin pass (`svsdk_plugin_descriptor_v1` + overlay authoring)
cmake -S examples/getting_started/c_plugin -B /tmp/build_c_plugin -G Ninja \
  -DCMAKE_PREFIX_PATH=/tmp/svlang-sdk-prefix
cmake --build /tmp/build_c_plugin
/tmp/build_c_plugin/custom_plugin
```

## Shared Fixtures (`resources/`)

- [`resources/sample_alu.sv`](resources/sample_alu.sv): Multi-instance IEEE 1800-2023 ALU (`alu_core`, `alu_out_stage`, and top-level `alu_top`) with packed buses, combinational datapath, and registered output stage.
- [`resources/sample_power.upf`](resources/sample_power.upf): Paired IEEE 1801-2024 (UPF 3.1) power intent defining `PD_TOP`, switchable `PD_ALU` (`u_alu`), always-on `PD_OUT` (`u_out`), power switch `psw_alu`, and output isolation `iso_alu`.

## Next Steps

- Start with [`getting_started/README.md`](getting_started/README.md) for step-by-step walkthroughs of the runnable C11 examples.
- See [`deep_dives/README.md`](deep_dives/README.md) for the Phase 2/3 roadmap and inline reference pointers.
- Building with an AI coding agent? Point it at [`../skills/svlang-sdk/SKILL.md`](../skills/svlang-sdk/SKILL.md).
