#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

DIFF_ONLY=0
for arg in "$@"; do
    case "${arg}" in
        --diff) DIFF_ONLY=1 ;;
        *)
            echo "Usage: $0 [--diff]" >&2
            exit 2
            ;;
    esac
done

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

echo "==> [1/7] Checking C++23 formatting (clang-format) & acyclic #include DAG"
CPP_FILES=()
while IFS= read -r -d '' f; do
    CPP_FILES+=("$f")
done < <(find core frontends analysis ir tools abi bindings apps tests examples -type f \( -name '*.hpp' -o -name '*.cpp' -o -name '*.h' -o -name '*.c' \) -print0 2>/dev/null)

if [[ ${#CPP_FILES[@]} -gt 0 && -n "${CLANG_FORMAT}" ]]; then
    "${CLANG_FORMAT}" --dry-run --Werror "${CPP_FILES[@]}"
fi

if grep -rnE '#include[[:space:]]*[<"]sv/(query|syntax|sema|ir_rtl|ir_power|spine|kdb|lint|refactor|plugin|lsp)/' core/base/ ; then
    echo "ERROR: core/base violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(syntax|sema|ir_rtl|ir_power|spine|kdb|lint|refactor|plugin|lsp)/' core/query/ ; then
    echo "ERROR: core/query violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(sema|ir_rtl|ir_power|spine|kdb|lint|refactor|plugin|lsp)/' frontends/sv/syntax/ ; then
    echo "ERROR: frontends/sv/syntax violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(ir_rtl|ir_power|spine|kdb|lint|refactor|plugin|lsp)/' frontends/sv/sema/ ; then
    echo "ERROR: frontends/sv/sema violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(ir_rtl|ir_power|ir_sc|ir_sdc|ir_rdl|spine|kdb|db|views|lint|refactor|plugin|lsp|mcp|dap_wcp)/' analysis/ ; then
    echo "ERROR: analysis violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(ir_power|spine|kdb|lint|refactor|plugin|lsp)/' ir/rtl/ ; then
    echo "ERROR: ir/rtl violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(spine|kdb|lint|refactor|plugin|lsp)/' frontends/upf/ ; then
    echo "ERROR: frontends/upf violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(query|kdb|lint|refactor|plugin|lsp)/' core/spine/ ; then
    echo "ERROR: core/spine violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(query|kdb|lint|refactor|lsp)/' core/plugin/ ; then
    echo "ERROR: core/plugin violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(refactor|plugin|lsp)/' tools/lint/ ; then
    echo "ERROR: tools/lint violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(query|spine|kdb|plugin|lsp)/' core/refactor/ ; then
    echo "ERROR: core/refactor violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(kdb|lint|lsp|mcp|refactor|plugin|query)/' ir/svdb/ ; then
    echo "ERROR: ir/svdb violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(kdb|db|lint|lsp|mcp|refactor|query)/' frontends/systemc/ ; then
    echo "ERROR: frontends/systemc violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(kdb|db|views|lint|lsp|mcp|dap_wcp|refactor|query|ir_sc|ir_rdl)/' frontends/sdc/ ; then
    echo "ERROR: frontends/sdc violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(kdb|db|views|lint|lsp|mcp|dap_wcp|refactor|query|ir_sc|ir_sdc)/' frontends/rdl/ ; then
    echo "ERROR: frontends/rdl violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(kdb|lint|lsp|mcp|dap_wcp|refactor|plugin|query|ir_sc|ir_sdc|ir_rdl)/' ir/views/ ; then
    echo "ERROR: ir/views violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(lsp|mcp|kdb|lint|refactor|plugin|query|ir_sc|ir_sdc|ir_rdl)/' tools/dap_wcp/ ; then
    echo "ERROR: tools/dap_wcp violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]sv/(lsp|kdb|db|views|dap_wcp|ir_sc|ir_sdc|ir_rdl)/' tools/mcp/ ; then
    echo "ERROR: tools/mcp violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '\b(system|popen|fork|vfork|execl|execlp|execle|execv|execvp|execve|posix_spawn|dlopen)\s*\(' core/ frontends/ analysis/ ir/ tools/ abi/ ; then
    echo "ERROR: svlang/sdk core libraries must not call forbidden process/dlopen APIs!"
    exit 1
fi

echo "==> [2/7] Building & testing Debug preset (header self-containment + -Werror -fno-exceptions -fno-rtti)"
cmake --preset dev
cmake --build --preset dev
cmake --build --preset dev --target all_verify_interface_header_sets
ctest --preset dev --output-on-failure

echo "==> [3/7] Running parallel clang-tidy static analysis (--quiet, WarningsAsErrors='*')"
if [[ -n "${CLANG_TIDY}" && -f build/dev/compile_commands.json ]]; then
    LIB_SRCS=()
    if [[ "${DIFF_ONLY}" -eq 1 ]] && command -v git >/dev/null 2>&1; then
        CHANGED_FILES=()
        while IFS= read -r rel; do
            [[ -n "${rel}" && -f "${rel}" ]] && CHANGED_FILES+=("${rel}")
        done < <(
            {
                git diff --name-only --relative -- core frontends analysis ir tools abi
                git ls-files --others --exclude-standard -- core frontends analysis ir tools abi
            } | grep -E '\.(cpp|hpp|h)$' | sort -u
        )
        if [[ ${#CHANGED_FILES[@]} -gt 0 ]]; then
            while IFS= read -r rel; do
                [[ -n "${rel}" && -f "${rel}" ]] && LIB_SRCS+=("${rel}")
            done < <(
                {
                    for f in "${CHANGED_FILES[@]}"; do
                        if [[ "${f}" == *.cpp ]]; then
                            echo "${f}"
                        else
                            hdr_base="$(basename "${f}")"
                            grep -rlF --include='*.cpp' "${hdr_base}" core frontends analysis ir tools abi 2>/dev/null || true
                        fi
                    done
                } | sort -u
            )
        fi
    else
        while IFS= read -r -d '' f; do
            LIB_SRCS+=("$f")
        done < <(find core frontends analysis ir tools abi -type f -name '*.cpp' -print0 2>/dev/null)
    fi
    if [[ ${#LIB_SRCS[@]} -gt 0 ]]; then
        EXTRA_ARGS=(--quiet --extra-arg="-Wno-missing-designated-field-initializers")
        if [[ "$(uname -s)" == "Darwin" ]]; then
            SDK_PATH="$(xcrun --show-sdk-path)"
            EXTRA_ARGS+=(--extra-arg="-isysroot${SDK_PATH}")
        fi
        NCPU="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
        TIDY_JOBS=$(( NCPU > 10 ? 10 : NCPU ))
        echo "  Checking ${#LIB_SRCS[@]} translation unit(s) across ${TIDY_JOBS} worker(s)..."
        printf '%s\0' "${LIB_SRCS[@]}" | xargs -0 -P "${TIDY_JOBS}" -n 1 \
            "${CLANG_TIDY}" -p build/dev "${EXTRA_ARGS[@]}"
        echo "  OK: ${#LIB_SRCS[@]}/${#LIB_SRCS[@]} translation units clean (0 user warnings)"
    else
        echo "  OK: 0 modified library translation units in --diff mode"
    fi
fi

echo "==> [4/7] Building & testing ASan + UBSan preset"
cmake --preset asan-ubsan
cmake --build --preset asan-ubsan
ctest --preset asan-ubsan --output-on-failure

echo "==> [5/7] Building & testing TSan & Release presets"
cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan --output-on-failure
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure

echo "==> [6/7] Running C ABI firewall & header hygiene gate (scripts/abi_gate.sh)"
./scripts/abi_gate.sh

echo "==> [7/7] Verifying cmake --install + standalone find_package(svlang & svlang-sdk) + C11 examples"
TMP_STAGE="$(mktemp -d)"
trap 'rm -rf "${TMP_STAGE}"' EXIT
cmake --install build/release --prefix "${TMP_STAGE}/prefix" >/dev/null
test -f "${TMP_STAGE}/prefix/lib/pkgconfig/svlang-sdk.pc"

mkdir -p "${TMP_STAGE}/consumer"
cat > "${TMP_STAGE}/consumer/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.28)
project(svlang_consumer_smoke LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(svlang 0.6 CONFIG REQUIRED)
find_package(svlang-sdk 0.7 CONFIG REQUIRED)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE sv::sdk)
add_executable(consumer_raii raii_main.cpp)
target_link_libraries(consumer_raii PRIVATE sv::sdk_cpp)
EOF
cat > "${TMP_STAGE}/consumer/main.cpp" <<'EOF'
#include "sv/base/context.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/side_table.hpp"
#include "sv/dap_wcp/dap.hpp"
#include "sv/dap_wcp/wcp.hpp"
#include "sv/db/svdb.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_rtl/emit.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_sc/systemc.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/lint/linter.hpp"
#include "sv/lsp/server.hpp"
#include "sv/mcp/server.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"
#include "sv/views/artifact_cache.hpp"
#include "sv/views/merging_view.hpp"
#include "sv/views/ui_bridge.hpp"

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
  auto graph = sv::spine::DesignGraph::Build(&*elab, &*nl, &*upf);
  if (!graph.has_value() || graph->EntityCount() == 0) return 1;
  sv::db::SvdbSnapshot db_snap;
  db_snap.graph = *graph;
  auto db_bytes = sv::db::SerializeSvdb(db_snap);
  if (!db_bytes.has_value()) return 1;
  auto db_info = sv::db::InspectSvdb(*db_bytes);
  if (!db_info.has_value() || db_info->entity_count != graph->EntityCount()) return 1;
  auto sc_code = sv::ir_sc::EmitSystemC(*nl);
  if (!sc_code.has_value() || sc_code->empty()) return 1;
  auto sdc = sv::ir_sdc::ParseSdc("create_clock -name clk -period 10.0 [get_ports a]\n", "func");
  if (!sdc.has_value() || !sv::ir_sdc::ApplySdcOverlay(*graph, *sdc).has_value()) return 1;
  auto rdl = sv::ir_rdl::ParseSystemRdl("addrmap csr { reg { field {} en[0:0]; } ctrl @ 0x0; };");
  if (!rdl.has_value() || !sv::ir_rdl::IngestRdlToGraph(*graph, *rdl).has_value()) return 1;
  sv::views::HeadlessUiBridge ui;
  sv::dap_wcp::WcpServer wcp(ui, &*graph);
  if (wcp.HandleMessage(R"({"type":"command","command":"greeting"})").find("greeting") ==
      std::string::npos) {
    return 1;
  }
  sv::views::MergingViewIndex mview(*graph);
  auto page = mview.QueryViewport(sv::views::ViewportQuery{.path_glob = "**", .limit = 8});
  if (!page.has_value() || page->items.empty()) return 1;
  sv::views::ArtifactCache cache(4096);
  sv::views::ArtifactKey akey{.source_tree_hash = 1, .dep_files_hash = 2, .tool_id = "smoke"};
  if (!cache.Put(akey, {1, 2, 3}) || !cache.Get(akey).has_value()) return 1;
  sv::dap_wcp::DapServer dap(nullptr, &*graph, &ui);
  if (dap.HandleRequest(R"({"seq":1,"type":"request","command":"initialize"})")
          .find("\"success\":true") == std::string::npos) {
    return 1;
  }
  sv::mcp::McpServer mcp;
  auto mcp_init = mcp.HandleLine(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  if (!mcp_init.has_value() || mcp_init->find("2026-07-28") == std::string::npos) return 1;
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
cat > "${TMP_STAGE}/consumer/raii_main.cpp" <<'EOF'
#include "svsdk/session.hpp"

int main() {
  svsdk::Host host;
  if (!host.Valid()) return 1;
  auto set_st = host.SetFile("top.sv", "module top(input logic a, output logic y); assign y = ~a; endmodule\n");
  if (!set_st.has_value()) return 1;
  auto sdk_snap = host.TakeSnapshot();
  if (!sdk_snap.has_value()) return 1;
  auto sdk_graph = sdk_snap->BuildGraph();
  if (!sdk_graph.has_value() || sdk_graph->EntityCount() == 0) return 1;
  auto arrow = sdk_graph->ExportEntitiesArrow();
  if (!arrow.has_value() || arrow->RowCount() != sdk_graph->EntityCount()) return 1;
  return 0;
}
EOF
cmake -S "${TMP_STAGE}/consumer" -B "${TMP_STAGE}/consumer_build" -G Ninja \
  -DCMAKE_PREFIX_PATH="${TMP_STAGE}/prefix" >/dev/null
cmake --build "${TMP_STAGE}/consumer_build" >/dev/null
"${TMP_STAGE}/consumer_build/consumer"
"${TMP_STAGE}/consumer_build/consumer_raii"

# Verify standalone pure-C11 examples against installed `svlang-sdk`.
for ex in c_abi_smoke c_plugin; do
    cmake -S "${PWD}/examples/getting_started/${ex}" -B "${TMP_STAGE}/${ex}_build" -G Ninja \
      -DCMAKE_PREFIX_PATH="${TMP_STAGE}/prefix" >/dev/null
    cmake --build "${TMP_STAGE}/${ex}_build" >/dev/null
done
"${TMP_STAGE}/c_abi_smoke_build/c_abi_smoke"
"${TMP_STAGE}/c_plugin_build/custom_plugin"

echo "svlang/sdk (svlang-sdk) gate: ALL 7 CHECKS PASSED"
