#!/usr/bin/env bash
set -euo pipefail

# Frozen C ABI verification gate for `sv_c_api` / `libsvlang_sdk_c`:
#   1. Verifies `c_api.h`, `arrow_abi.h`, and `plugin_abi.h` compile cleanly as
#      strict C11 (`-std=c11 -Wall -Wextra -Wpedantic -Werror`) and strict C++23
#      (`-std=c++23 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Werror`).
#   2. Verifies `libsvlang_sdk_c` exports ONLY `svsdk_*` C symbols (zero C++
#      mangled `_Z*` symbols leaked across the ABI firewall).
#   3. Runs `abidiff` (libabigail) if installed on PATH, or prints an explicit
#      note when unavailable.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
INC_DIR="${ROOT_DIR}/abi/c/include"

CC_BIN="${CC:-cc}"
CXX_BIN="${CXX:-c++}"
HEADERS_ONLY=0
LIB_PATH=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --headers-only)
      HEADERS_ONLY=1
      shift
      ;;
    --lib)
      LIB_PATH="${2:-}"
      shift 2
      ;;
    *)
      LIB_PATH="$1"
      shift
      ;;
  esac
done

echo "==> [ABI 1/3] Checking strict C11 and C++23 header self-containment"
for hdr in arrow_abi.h plugin_abi.h c_api.h; do
  hdr_path="${INC_DIR}/svsdk/${hdr}"
  if [[ ! -f "${hdr_path}" ]]; then
    echo "ERROR: missing C ABI header: ${hdr_path}" >&2
    exit 1
  fi
  "${CC_BIN}" -std=c11 -Wall -Wextra -Wpedantic -Werror -I"${INC_DIR}" -x c -fsyntax-only "${hdr_path}"
  "${CXX_BIN}" -std=c++23 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Werror \
    -I"${INC_DIR}" -x c++ -fsyntax-only "${hdr_path}"
  echo "  OK: svsdk/${hdr} (C11 + C++23)"
done

if [[ "${HEADERS_ONLY}" -eq 1 ]]; then
  echo "abi_gate: headers-only check passed"
  exit 0
fi

if [[ -z "${LIB_PATH}" ]]; then
  for candidate in \
    "${ROOT_DIR}/build/release/abi/c/libsvlang_sdk_c.dylib" \
    "${ROOT_DIR}/build/release/abi/c/libsvlang_sdk_c.so" \
    "${ROOT_DIR}/build/dev/abi/c/libsvlang_sdk_c.dylib" \
    "${ROOT_DIR}/build/dev/abi/c/libsvlang_sdk_c.so" \
    "${ROOT_DIR}/build/asan-ubsan/abi/c/libsvlang_sdk_c.dylib" \
    "${ROOT_DIR}/build/asan-ubsan/abi/c/libsvlang_sdk_c.so"; do
    if [[ -f "${candidate}" ]]; then
      LIB_PATH="${candidate}"
      break
    fi
  done
fi

if [[ -z "${LIB_PATH}" || ! -f "${LIB_PATH}" ]]; then
  echo "ERROR: libsvlang_sdk_c shared library not found. Build svlang_sdk_c first or pass --lib <path>." >&2
  exit 1
fi

echo "==> [ABI 2/3] Auditing exported symbols of ${LIB_PATH}"
EXPORTED_SYMS=""
if [[ "$(uname -s)" == "Darwin" ]]; then
  # On macOS, `nm -gU` lists externally defined symbols; strip leading `_` on Mach-O C symbols.
  EXPORTED_SYMS="$(nm -gU "${LIB_PATH}" | awk '{print $NF}' | sed 's/^_//')"
else
  EXPORTED_SYMS="$(nm -D --defined-only "${LIB_PATH}" | awk '$2 ~ /^[TWDBR]$/ {print $3}')"
fi

if [[ -z "${EXPORTED_SYMS}" ]]; then
  echo "ERROR: no exported symbols found in ${LIB_PATH}" >&2
  exit 1
fi

BAD_SYMS=""
SVSDK_COUNT=0
while IFS= read -r sym; do
  [[ -z "${sym}" ]] && continue
  # Ignore ELF version/linker boilerplate symbols on Linux.
  case "${sym}" in
    _init|_fini|__bss_start|_edata|_end|SVSDK_1.0)
      continue
      ;;
  esac
  if [[ "${sym}" == svsdk_* ]]; then
    SVSDK_COUNT=$((SVSDK_COUNT + 1))
  else
    BAD_SYMS+="${sym}"$'\n'
  fi
done <<< "${EXPORTED_SYMS}"

if [[ -n "${BAD_SYMS}" ]]; then
  echo "ERROR: non-svsdk symbols leaked from ${LIB_PATH}:" >&2
  printf '%s' "${BAD_SYMS}" >&2
  exit 1
fi

if [[ "${SVSDK_COUNT}" -lt 25 ]]; then
  echo "ERROR: expected at least 25 exported svsdk_* symbols, found ${SVSDK_COUNT}" >&2
  exit 1
fi

echo "  OK: ${SVSDK_COUNT} exported svsdk_* symbols, 0 leaked C++/_Z* symbols"

echo "==> [ABI 3/3] Checking libabigail (abidiff)"
if command -v abidiff >/dev/null 2>&1; then
  BASELINE_ABI="${ROOT_DIR}/libs/sv_c_api/abi/libsvlang_sdk_c.abixml"
  if [[ -f "${BASELINE_ABI}" ]]; then
    abidiff "${BASELINE_ABI}" "${LIB_PATH}"
    echo "  OK: abidiff against ${BASELINE_ABI} passed"
  else
    abidiff "${LIB_PATH}" "${LIB_PATH}"
    echo "  OK: abidiff self-check passed (no baseline file at ${BASELINE_ABI})"
  fi
else
  echo "  NOTE: libabigail (abidiff) is not installed on PATH; skipping binary ABI diff."
fi

echo "abi_gate: ALL CHECKS PASSED"
