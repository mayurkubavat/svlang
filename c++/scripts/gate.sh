#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

find_llvm_tool() {
    local tool="$1"
    if command -v "$tool" >/dev/null 2>&1; then
        command -v "$tool"
        return 0
    fi
    for dir in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
        if [[ -x "${dir}/${tool}" ]]; then
            echo "${dir}/${tool}"
            return 0
        fi
    done
    return 1
}

CLANG_FORMAT="$(find_llvm_tool clang-format || true)"
CLANG_TIDY="$(find_llvm_tool clang-tidy || true)"

echo "==> [1/6] Checking C++23 formatting (clang-format) & acyclic #include DAG"
CPP_FILES=()
while IFS= read -r -d '' f; do
    CPP_FILES+=("$f")
done < <(find libs apps tests -type f \( -name '*.hpp' -o -name '*.cpp' \) -print0 2>/dev/null)

if [[ ${#CPP_FILES[@]} -gt 0 && -n "${CLANG_FORMAT}" ]]; then
    "${CLANG_FORMAT}" --dry-run --Werror "${CPP_FILES[@]}"
fi

if grep -rnE '#include[[:space:]]*[<"]sv/(syntax|sema|ir_rtl|ir_power|kdb|lint|lsp)/' libs/sv_base/ ; then
    echo "ERROR: libs/sv_base violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(sema|ir_rtl|ir_power|kdb|lint|lsp)/' libs/sv_syntax/ ; then
    echo "ERROR: libs/sv_syntax violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(ir_rtl|ir_power|kdb|lint|lsp)/' libs/sv_sema/ ; then
    echo "ERROR: libs/sv_sema violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(ir_power|kdb|lint|lsp)/' libs/sv_ir_rtl/ ; then
    echo "ERROR: libs/sv_ir_rtl violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(kdb|lint|lsp)/' libs/sv_ir_power/ ; then
    echo "ERROR: libs/sv_ir_power violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/lsp/' libs/sv_lint/ ; then
    echo "ERROR: libs/sv_lint violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '\b(system|popen|fork|vfork|execl|execlp|execle|execv|execvp|execve|posix_spawn|dlopen)\s*\(' libs/ ; then
    echo "ERROR: svlang/c++ core libraries must not call forbidden process/dlopen APIs!"
    exit 1
fi

echo "==> [2/6] Building & testing Debug preset (header self-containment + -Werror -fno-exceptions -fno-rtti)"
cmake --preset dev
cmake --build --preset dev
cmake --build --preset dev --target all_verify_interface_header_sets
ctest --preset dev --output-on-failure

echo "==> [3/6] Running clang-tidy static analysis"
if [[ -n "${CLANG_TIDY}" && -f build/dev/compile_commands.json ]]; then
    LIB_SRCS=()
    while IFS= read -r -d '' f; do
        LIB_SRCS+=("$f")
    done < <(find libs -type f -name '*.cpp' -print0 2>/dev/null)
    if [[ ${#LIB_SRCS[@]} -gt 0 ]]; then
        EXTRA_ARGS=(--extra-arg="-Wno-missing-designated-field-initializers")
        if [[ "$(uname -s)" == "Darwin" ]]; then
            SDK_PATH="$(xcrun --show-sdk-path)"
            EXTRA_ARGS+=(--extra-arg="-isysroot${SDK_PATH}")
        fi
        "${CLANG_TIDY}" -p build/dev "${EXTRA_ARGS[@]}" "${LIB_SRCS[@]}"
    fi
fi

echo "==> [4/6] Building & testing ASan + UBSan preset"
cmake --preset asan-ubsan
cmake --build --preset asan-ubsan
ctest --preset asan-ubsan --output-on-failure

echo "==> [5/6] Building & testing TSan & Release presets"
cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan --output-on-failure
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure

echo "==> [6/6] Verifying cmake --install + standalone find_package(svlang CONFIG REQUIRED)"
TMP_STAGE="$(mktemp -d)"
trap 'rm -rf "${TMP_STAGE}"' EXIT
cmake --install build/release --prefix "${TMP_STAGE}/prefix" >/dev/null

mkdir -p "${TMP_STAGE}/consumer"
cat > "${TMP_STAGE}/consumer/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.28)
project(svlang_consumer_smoke LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(svlang 0.6 CONFIG REQUIRED)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE sv::lsp sv::lint sv::kdb sv::ir_power sv::ir_rtl sv::sema sv::syntax sv::base)
EOF
cat > "${TMP_STAGE}/consumer/main.cpp" <<'EOF'
#include "sv/base/context.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/side_table.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/emit.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/lint/linter.hpp"
#include "sv/lsp/server.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

int main() {
  sv::Context ctx;
  auto v = sv::Logic4::ParseSvLiteral("8'h5a");
  sv::SideTable<sv::SignalId, int> st;
  st.Set(sv::SignalId(0), 1);
  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(
      sm, "smoke.sv", "module top(input logic a, output logic y); assign y = ~a; endmodule");
  if (!unit.has_value()) return 1;
  auto elab = sv::sema::Elaborate(*unit);
  if (!elab.has_value()) return 1;
  auto nl = sv::ir_rtl::LowerToNetlist(*elab);
  if (!nl.has_value()) return 1;
  auto btor = sv::ir_rtl::EmitBtor2(*nl);
  auto upf = sv::ir_power::ParseUpf("upf_version 3.1\ncreate_power_domain PD_TOP -include_scope\n");
  if (!upf.has_value()) return 1;
  sv::kdb::KdbSnapshot snap;
  snap.netlist = std::move(*nl);
  snap.power_intent = std::move(*upf);
  auto bytes = sv::kdb::SerializeKdb(snap);
  if (!bytes.has_value()) return 1;
  auto roundtrip = sv::kdb::DeserializeKdb(*bytes);
  auto lint_res = sv::lint::LintBuffer("t.sv", "module t(output reg q); endmodule\n");
  sv::lsp::LspServer lsp;
  auto init = lsp.HandleJsonRpc(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  return (v.has_value() && v->ToU64() == 0x5au && st.Contains(sv::SignalId(0)) &&
          elab->TotalInstances() == 1 && btor.has_value() && roundtrip.has_value() &&
          !lint_res.findings.empty() && !init.empty())
             ? 0
             : 1;
}
EOF
cmake -S "${TMP_STAGE}/consumer" -B "${TMP_STAGE}/consumer_build" -G Ninja \
  -DCMAKE_PREFIX_PATH="${TMP_STAGE}/prefix" >/dev/null
cmake --build "${TMP_STAGE}/consumer_build" >/dev/null
"${TMP_STAGE}/consumer_build/consumer"

echo "svlang/c++ gate: ALL 6 CHECKS PASSED"
