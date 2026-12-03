// Small EDA Tool Example (~81 LOC): Multi-Domain SDC & SystemRDL-to-RTL Drift Auditor.
// Links `sv::sdk` via `find_package(svlang-sdk CONFIG REQUIRED)` with zero external deps.

#include <cstdio>
#include <string>
#include <unordered_set>

#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/syntax/parser.hpp"

int main() {
  constexpr std::string_view kSv = R"sv(
module pmu_csr_top(input logic pclk, input logic [31:0] wdata, output logic [31:0] rdata);
  logic [31:0] CTRL;
  logic [31:0] LOAD;
  always_ff @(posedge pclk) CTRL <= wdata;
  assign rdata = CTRL ^ LOAD;
endmodule
)sv";

  // SDC references one real port (`pclk`) and one drifted port (`ghost_clk`).
  constexpr std::string_view kSdc = R"sdc(
create_clock -name sys_clk   -period 10.0 [get_ports pclk]
create_clock -name stale_clk -period  5.0 [get_ports ghost_clk]
)sdc";

  // RDL declares two real CSRs (`CTRL`, `LOAD`) and one missing CSR (`SHADOW_STAT`).
  constexpr std::string_view kRdl = R"rdl(
addrmap pmu_regs {
  reg { field { sw = rw; hw = r; } en[0:0] = 1'b0; } CTRL @ 0x00;
  reg { field { sw = rw; hw = r; } val[15:0] = 16'h0024; } LOAD @ 0x04;
  reg { field { sw = r;  hw = w; } busy[0:0] = 1'b0; } SHADOW_STAT @ 0x08;
};
)rdl";

  sv::syntax::SourceManager sources;
  auto cu = sv::syntax::ParseSourceString(sources, "rtl/pmu_csr_top.sv", std::string(kSv));
  if (!cu)
    return 1;
  sv::sema::ElaborateOptions opts{.top_module = "pmu_csr_top"};
  auto elab = sv::sema::Elaborate(*cu, opts);
  auto nl = elab ? sv::ir_rtl::LowerToNetlist(*elab) : std::unexpected(elab.error());
  auto graph =
      nl ? sv::spine::DesignGraph::Build(&*elab, &*nl, nullptr) : std::unexpected(nl.error());
  auto sdc = sv::ir_sdc::ParseSdc(kSdc, "func");
  auto rdl = sv::ir_rdl::ParseSystemRdl(kRdl);
  if (!graph || !sdc || !rdl)
    return 2;

  std::unordered_set<std::string> rtl_names;
  for (uint32_t i = 0; i < graph->EntityCount(); ++i) {
    if (const auto* e = graph->GetEntity(sv::EntityId{i}))
      rtl_names.insert(e->name);
  }

  (void)sv::ir_sdc::ApplySdcOverlay(*graph, *sdc, "sdc/pmu.sdc");
  (void)sv::ir_rdl::IngestRdlToGraph(*graph, *rdl, "rdl/pmu.rdl");

  int sdc_drifts = 0;
  for (const auto& clk : sdc->clocks) {
    for (const auto& tgt : clk.targets) {
      if (!rtl_names.contains(tgt)) {
        ++sdc_drifts;
        std::printf("SDC_DRIFT clock=%s missing_target=%s\n", clk.name.c_str(), tgt.c_str());
      }
    }
  }

  int rdl_drifts = 0;
  for (const auto& reg : rdl->registers) {
    if (!rtl_names.contains(reg.name)) {
      ++rdl_drifts;
      std::printf("RDL_DRIFT missing_csr=%s offset=0x%llx\n", reg.name.c_str(),
                  static_cast<unsigned long long>(reg.offset));
    }
  }

  std::printf("DRIFT_AUDIT_SUMMARY entities=%zu sdc_drifts=%d rdl_drifts=%d\n",
              graph->EntityCount(), sdc_drifts, rdl_drifts);
  return (sdc_drifts == 1 && rdl_drifts == 1) ? 0 : 3;
}
