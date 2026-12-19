// =============================================================================
// tests/uvm2020_elaboration_test.cpp — Unmodified IEEE 1800.2-2020 UVM 2020.3.1
//   Preprocess, Parse, and Semantic Elaboration Verification
// =============================================================================

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

#define EXPECT_EQ(a, b)                                                             \
  do {                                                                              \
    const auto lhs_val = (a);                                                       \
    const auto rhs_val = (b);                                                       \
    if (!(lhs_val == rhs_val)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

std::filesystem::path FindUvm2020Root() {
  if (const char* env_root = std::getenv("SVPP_UVM2020_ROOT");
      env_root != nullptr && env_root[0] != '\0') {
    const std::filesystem::path p(env_root);
    if (std::filesystem::exists(p / "uvm_pkg.sv")) {
      return p;
    }
  }
  const std::filesystem::path fallback("/Users/mkubavat/Silicon/git/svpp/share/uvm2020");
  if (std::filesystem::exists(fallback / "uvm_pkg.sv")) {
    return fallback;
  }
  return {};
}

void TestUnmodifiedUvm2020CoreElaboration() {
  const std::filesystem::path uvm_root = FindUvm2020Root();
  if (uvm_root.empty()) {
    std::fprintf(stderr,
                 "SKIP: unmodified UVM 2020.3.1 checkout not present (set SVPP_UVM2020_ROOT)\n");
    return;
  }
  const std::filesystem::path uvm_pkg_path = uvm_root / "uvm_pkg.sv";

  const std::string tb_src = R"(
`include "uvm_macros.svh"

package tb_uvm2020_pkg;
  import uvm_pkg::*;

  class custom_policy extends uvm_policy;
    `uvm_object_utils(custom_policy)
    function new(string name = "custom_policy");
      super.new(name);
    endfunction
  endclass

  class packet_item extends uvm_sequence_item;
    rand logic [31:0] addr;
    rand logic [31:0] data;

    `uvm_object_utils(packet_item)

    function new(string name = "packet_item");
      super.new(name);
    endfunction

    virtual function void do_execute_op(uvm_field_op op);
      uvm_policy pol;
      super.do_execute_op(op);
      pol = op.get_policy();
      if (pol != null && op.get_op_type() == UVM_COPY) begin
        addr = addr;
      end
    endfunction
  endclass

  class ctrl_reg extends uvm_reg;
    rand uvm_reg_field enable;
    `uvm_object_utils(ctrl_reg)

    function new(string name = "ctrl_reg");
      super.new(name, 32, UVM_NO_COVERAGE);
    endfunction

    virtual function void build();
      enable = uvm_reg_field::type_id::create("enable");
      enable.configure(this, 1, 0, "RW", 0, 1'b0, 1, 1, 0);
    endfunction
  endclass

  class dut_reg_block extends uvm_reg_block;
    rand ctrl_reg ctrl;
    `uvm_object_utils(dut_reg_block)

    function new(string name = "dut_reg_block");
      super.new(name, UVM_NO_COVERAGE);
    endfunction

    virtual function void build();
      ctrl = ctrl_reg::type_id::create("ctrl");
      ctrl.configure(this, null, "");
      ctrl.build();
      default_map = create_map("default_map", 'h0, 4, UVM_LITTLE_ENDIAN);
      default_map.add_reg(ctrl, 'h0, "RW");
      lock_model();
    endfunction
  endclass

  virtual class base_driver extends uvm_component;
    `uvm_component_abstract_utils(base_driver)

    function new(string name = "base_driver", uvm_component parent = null);
      super.new(name, parent);
    endfunction

    pure virtual function void drive_item(packet_item item);
  endclass

  class concrete_driver extends base_driver;
    `uvm_component_utils(concrete_driver)
    int cfg_depth;

    function new(string name = "concrete_driver", uvm_component parent = null);
      super.new(name, parent);
    endfunction

    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      void'(uvm_config_db#(int)::get(this, "", "cfg_depth", cfg_depth));
    endfunction

    virtual function void drive_item(packet_item item);
      if (item != null) begin
        cfg_depth = cfg_depth + 1;
      end
    endfunction
  endclass

  class uvm2020_smoke_test extends uvm_test;
    `uvm_component_utils(uvm2020_smoke_test)
    concrete_driver drv;
    dut_reg_block reg_model;

    function new(string name = "uvm2020_smoke_test", uvm_component parent = null);
      super.new(name, parent);
    endfunction

    virtual function void build_phase(uvm_phase phase);
      uvm_coreservice_t cs;
      uvm_phase_hopper hopper;
      super.build_phase(phase);
      cs = uvm_coreservice_t::get();
      hopper = uvm_phase_hopper::get_global_hopper();
      if (cs != null && hopper != null) begin
        uvm_config_db#(int)::set(this, "drv", "cfg_depth", 8);
      end
      drv = concrete_driver::type_id::create("drv", this);
      reg_model = dut_reg_block::type_id::create("reg_model");
      reg_model.build();
    endfunction
  endclass
endpackage

module tb_uvm2020_top;
  import uvm_pkg::*;
  import tb_uvm2020_pkg::*;

  initial begin
    uvm_init();
    run_test("uvm2020_smoke_test");
  end
endmodule
)";

  sv::syntax::SourceManager sm;
  sm.AddIncludeDir(uvm_root);

  auto uvm_file = sm.LoadFile(uvm_pkg_path);
  EXPECT_TRUE(uvm_file.has_value());
  if (!uvm_file.has_value()) {
    std::fprintf(stderr, "LoadFile failed: %s\n", uvm_file.error().message.c_str());
    return;
  }
  const uint32_t tb_file = sm.AddBuffer("tb_uvm2020_top.sv", tb_src);

  sv::DiagnosticBag diags;
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines["UVM_NO_DPI"] = "1";
  pp_opts.diagnostics = &diags;

  sv::syntax::Preprocessor pp(sm, pp_opts);
  auto pp_out = pp.PreprocessFiles({*uvm_file, tb_file});
  if (!pp_out.has_value()) {
    std::fprintf(stderr, "Preprocess failed: %s\n", pp_out.error().message.c_str());
  }
  EXPECT_TRUE(pp_out.has_value());
  if (!pp_out.has_value()) {
    return;
  }

  sv::syntax::FeatureFlags features;
  features.enable_crv = true;
  features.enable_coverage = true;

  auto cu = sv::syntax::ParseTokens(*pp_out, features, &sm, &diags);
  if (!cu.has_value()) {
    std::fprintf(stderr, "ParseTokens failed: %s (diags=%zu)\n", cu.error().message.c_str(),
                 diags.Diagnostics().size());
    size_t shown = 0;
    for (const auto& d : diags.Diagnostics()) {
      std::fprintf(stderr, "  diag[%zu]: %s (%s:%u:%u)\n", shown, d.message.c_str(),
                   d.span.file_path.c_str(), d.span.line, d.span.column);
      if (++shown >= 20) {
        break;
      }
    }
  }
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions elab_opts;
  elab_opts.top_module = "tb_uvm2020_top";
  elab_opts.sources = &sm;
  elab_opts.diagnostics = &diags;

  auto design = sv::sema::Elaborate(*cu, elab_opts);
  if (!design.has_value()) {
    std::fprintf(stderr, "Elaborate failed: %s (diags=%zu)\n", design.error().message.c_str(),
                 diags.Diagnostics().size());
    size_t shown = 0;
    for (const auto& d : diags.Diagnostics()) {
      std::fprintf(stderr, "  diag[%zu]: %s (%s:%u:%u)\n", shown, d.message.c_str(),
                   d.span.file_path.c_str(), d.span.line, d.span.column);
      if (++shown >= 20) {
        break;
      }
    }
  }
  EXPECT_TRUE(design.has_value());
  if (!design.has_value()) {
    return;
  }

  EXPECT_EQ(design->roots.size(), size_t{1});
  EXPECT_EQ(design->roots[0].module_name, std::string("tb_uvm2020_top"));
  EXPECT_TRUE(design->packages.contains("uvm_pkg"));
  EXPECT_TRUE(design->packages.contains("tb_uvm2020_pkg"));
  EXPECT_TRUE(design->packages.at("uvm_pkg") != nullptr);
  EXPECT_TRUE(design->packages.at("tb_uvm2020_pkg") != nullptr);

  // Verify key IEEE 1800.2-2020 classes, functions, enums, and scale inside unmodified uvm_pkg.
  EXPECT_EQ(diags.ErrorCount(), size_t{0});
  const sv::syntax::PackageDecl* uvm_pkg = design->packages.at("uvm_pkg");
  size_t uvm_class_count = 0;
  size_t uvm_subprogram_count = 0;
  bool has_coreservice = false;
  bool has_field_op = false;
  bool has_policy = false;
  bool has_phase_hopper = false;
  bool has_reg_block = false;
  bool has_config_db = false;
  bool has_uvm_init = false;
  for (const auto& item : uvm_pkg->items) {
    if (const auto* cls = std::get_if<sv::syntax::ClassDecl>(&item.node); cls != nullptr) {
      ++uvm_class_count;
      if (cls->name == "uvm_coreservice_t")
        has_coreservice = true;
      if (cls->name == "uvm_field_op")
        has_field_op = true;
      if (cls->name == "uvm_policy")
        has_policy = true;
      if (cls->name == "uvm_phase_hopper")
        has_phase_hopper = true;
      if (cls->name == "uvm_reg_block")
        has_reg_block = true;
      if (cls->name == "uvm_config_db")
        has_config_db = true;
    } else if (const auto* fn = std::get_if<sv::syntax::SubprogramDecl>(&item.node);
               fn != nullptr) {
      ++uvm_subprogram_count;
      if (fn->name == "uvm_init")
        has_uvm_init = true;
    }
  }
  EXPECT_TRUE(uvm_class_count >= 200);
  EXPECT_TRUE(uvm_subprogram_count >= 20);
  EXPECT_TRUE(has_coreservice);
  EXPECT_TRUE(has_field_op);
  EXPECT_TRUE(has_policy);
  EXPECT_TRUE(has_phase_hopper);
  EXPECT_TRUE(has_reg_block);
  EXPECT_TRUE(has_config_db);
  EXPECT_TRUE(has_uvm_init);

  // Verify user testbench package elaborated all 7 classes cleanly.
  const sv::syntax::PackageDecl* tb_pkg = design->packages.at("tb_uvm2020_pkg");
  size_t tb_class_count = 0;
  bool has_abstract_driver = false;
  for (const auto& item : tb_pkg->items) {
    if (const auto* cls = std::get_if<sv::syntax::ClassDecl>(&item.node); cls != nullptr) {
      ++tb_class_count;
      if (cls->name == "base_driver" && cls->is_virtual) {
        has_abstract_driver = true;
      }
    }
  }
  EXPECT_EQ(tb_class_count, size_t{7});
  EXPECT_TRUE(has_abstract_driver);

  // Verify default defines (with DPI imports/exports enabled, no UVM_NO_DPI) also elaborate
  // cleanly.
  sv::syntax::SourceManager sm_dpi;
  sm_dpi.AddIncludeDir(uvm_root);
  auto uvm_file_dpi = sm_dpi.LoadFile(uvm_pkg_path);
  EXPECT_TRUE(uvm_file_dpi.has_value());
  if (uvm_file_dpi.has_value()) {
    const uint32_t tb_file_dpi = sm_dpi.AddBuffer("tb_uvm2020_top.sv", tb_src);
    sv::DiagnosticBag diags_dpi;
    sv::syntax::PreprocessOptions pp_dpi_opts;
    pp_dpi_opts.diagnostics = &diags_dpi;
    sv::syntax::Preprocessor pp_dpi(sm_dpi, pp_dpi_opts);
    auto pp_dpi_out = pp_dpi.PreprocessFiles({*uvm_file_dpi, tb_file_dpi});
    EXPECT_TRUE(pp_dpi_out.has_value());
    if (pp_dpi_out.has_value()) {
      auto cu_dpi = sv::syntax::ParseTokens(*pp_dpi_out, features, &sm_dpi, &diags_dpi);
      if (!cu_dpi.has_value()) {
        std::fprintf(stderr, "DPI ParseTokens failed: %s\n", cu_dpi.error().message.c_str());
      }
      EXPECT_TRUE(cu_dpi.has_value());
      if (cu_dpi.has_value()) {
        sv::sema::ElaborateOptions elab_dpi_opts;
        elab_dpi_opts.top_module = "tb_uvm2020_top";
        elab_dpi_opts.sources = &sm_dpi;
        elab_dpi_opts.diagnostics = &diags_dpi;
        auto design_dpi = sv::sema::Elaborate(*cu_dpi, elab_dpi_opts);
        if (!design_dpi.has_value()) {
          std::fprintf(stderr, "DPI Elaborate failed: %s\n", design_dpi.error().message.c_str());
        }
        EXPECT_TRUE(design_dpi.has_value());
        EXPECT_EQ(diags_dpi.ErrorCount(), size_t{0});
      }
    }
  }

  std::printf("uvm2020_elaboration_test: uvm_pkg classes=%zu subprograms=%zu warnings=%zu\n",
              uvm_class_count, uvm_subprogram_count, diags.WarningCount());
}

}  // namespace

int main() {
  TestUnmodifiedUvm2020CoreElaboration();
  if (g_failures != 0) {
    std::fprintf(stderr, "uvm2020_elaboration_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("uvm2020_elaboration_test: all checks passed\n");
  return 0;
}
