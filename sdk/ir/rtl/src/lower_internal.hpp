/// @file
/// @brief Internal `RtlLowerer` class declaration shared across the split `lower_*.cpp` TUs.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/logic4.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::ir_rtl::detail {

using namespace sv::syntax;

inline uint32_t CeilLog2(uint32_t n) noexcept {
  if (n <= 1u) {
    return 1u;
  }
  uint32_t bits = 0;
  uint32_t v = n - 1u;
  while (v > 0) {
    ++bits;
    v >>= 1u;
  }
  return bits;
}

class RtlLowerer {
 public:
  RtlLowerer(const sema::ElaboratedDesign& design, const LowerOptions& opts, DiagnosticBag* diags)
      : design_(design), opts_(opts), diags_(diags) {}

  Result<Netlist> Run();

 private:
  struct SignalInfo {
    std::string full_name;
    const sema::ElaboratedInstance* owner = nullptr;
    uint32_t width = 1;
    int32_t msb = 0;
    int32_t lsb = 0;
    bool is_signed = false;
    bool four_state = true;
    bool is_net = false;
    uint32_t packed_elem_width = 0;
    std::vector<std::pair<int32_t, int32_t>> packed_dims;
    std::vector<sema::ResolvedUnpackedDim> unpacked_dims;
    std::vector<sema::ResolvedStructField> struct_fields;
    PortDir port_dir = PortDir::kNone;
    ValueId value = ValueId::Invalid();
    std::optional<StateId> state_id;
    std::optional<MemId> mem_id;
    uint32_t mem_depth = 0;
    SourceLoc loc = SourceLoc::Unknown();

    // Driver accounting (for fail-closed multi-driver / mixed-driver checks).
    uint32_t cont_assign_count = 0;
    uint32_t proc_assign_count = 0;
    std::vector<std::pair<uint32_t, uint32_t>> driven_ranges;
  };

  struct CombDriver {
    const sema::ElaboratedInstance* inst = nullptr;
    const sema::GenerateContext* gen_ctx = nullptr;
    std::string target_key;
    const Expr* rhs = nullptr;
    std::string source_key;  ///< Direct signal-to-signal link (e.g., child output port slice).
    std::optional<std::pair<uint32_t, uint32_t>> bit_slice;
    SourceLoc loc = SourceLoc::Unknown();
  };

  struct CombProcess {
    const sema::ElaboratedInstance* inst = nullptr;
    const sema::GenerateContext* gen_ctx = nullptr;
    const ProcessDecl* proc = nullptr;
    std::vector<std::string> targets;
  };

  struct SeqProcess {
    const sema::ElaboratedInstance* inst = nullptr;
    const sema::GenerateContext* gen_ctx = nullptr;
    const ProcessDecl* proc = nullptr;
  };

  struct PackedRangeTarget {
    std::string base_name;
    std::string key;
    uint32_t hi = 0;
    uint32_t lo = 0;
  };

  struct GenCtxGuard {
    const sema::GenerateContext*& slot;
    const sema::GenerateContext* prev;
    GenCtxGuard(const sema::GenerateContext*& s, const sema::GenerateContext* next)
        : slot(s), prev(s) {
      slot = next;
    }
    ~GenCtxGuard() { slot = prev; }
  };

  struct PackedTarget {
    std::string env_key;
    uint32_t total_width = 1;
    bool total_signed = false;
    uint32_t lo = 0;
    uint32_t hi = 0;
    const std::vector<sema::ResolvedStructField>* fields = nullptr;
    int32_t logical_msb = 0;
    int32_t logical_lsb = 0;
    bool out_of_bounds = false;
  };

  struct ArrayParamTable {
    int64_t low_bound = 0;
    uint32_t elem_width = 32;
    std::vector<Logic4> elements;
  };

  std::unexpected<Error> Fail(std::string msg, SourceLoc loc = SourceLoc::Unknown()) const;

  static std::string QualKey(const sema::ElaboratedInstance& inst, std::string_view name);

  [[nodiscard]] std::string ResolveScopedKey(const sema::ElaboratedInstance& inst,
                                             std::string_view name) const;

  [[nodiscard]] std::optional<PackedRangeTarget> ResolvePackedIndexRange(
      const sema::ElaboratedInstance& inst, const Expr* e) const;

  Status RegisterHierarchy(const sema::ElaboratedInstance& inst, bool is_root);

  static bool IsClockedProcess(const ProcessDecl& proc);

  void CollectAssignedLhsNames(const Stmt* stmt, std::set<std::string>& out) const;

  void CollectLhsBaseNames(const Expr* e, std::set<std::string>& out) const;

  void CollectAssignedLhsRanges(
      const sema::ElaboratedInstance& inst, const Stmt* stmt,
      std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>>& out) const;

  void CollectLhsExprRanges(
      const sema::ElaboratedInstance& inst, const Expr* e,
      std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>>& out) const;

  Status RecordBitRangeDriver(SignalInfo& si, uint32_t hi, uint32_t lo, SourceLoc loc) const;

  Status CollectDrivers(const sema::ElaboratedInstance& inst, bool /*is_root*/);

  Status StitchChildPorts(const sema::ElaboratedInstance& parent,
                          const sema::ElaboratedInstance& child, const ModuleInstDecl& inst_ast);

  Status LowerInitialProcess(const sema::ElaboratedInstance& inst, const ProcessDecl& proc);

  static bool IsNonFatalSeverityAction(const Stmt* stmt);

  Status WalkInitialStmt(const sema::ElaboratedInstance& inst, const Stmt* stmt);

  Status ResolveCombinationalDrivers();

  Result<ValueId> ResolveSignalBit(const std::string& key, uint32_t bit, SourceLoc loc);

  Result<ValueId> ResolveSignalSlice(const std::string& key, uint32_t hi, uint32_t lo,
                                     SourceLoc loc);

  Result<ValueId> ResolveSignalValue(const std::string& key, SourceLoc loc);

  Status LowerSequentialAndChecks(const sema::ElaboratedInstance& root);

  static bool IsHighZExpr(const Expr* e);

  std::string TraceInoutRoot(std::string key) const;

  Status EmitTristateContentionChecks();

  bool SameResetTargetExpr(const sema::ElaboratedInstance& inst, const Expr* a,
                           const Expr* b) const;

  static std::optional<bool> TryMatchBoolLiteral(const Expr* e);

  bool MatchesAsyncResetCond(const sema::ElaboratedInstance& inst, const Expr* cond,
                             const Expr* rst_expr, bool expected_active_high) const;

  Status LowerClockedProcess(const sema::ElaboratedInstance& inst, const ProcessDecl& proc);

  Status ExecStmt(const sema::ElaboratedInstance& inst, const Stmt* stmt, ValueId path_cond,
                  std::unordered_map<std::string, ValueId>& env, bool is_seq,
                  std::optional<ClockSpec> clk);

  void ApplyLoopStep(const sema::ElaboratedInstance& inst, const Stmt* step,
                     std::unordered_map<std::string, int64_t>& loop_consts,
                     std::unordered_map<std::string, ValueId>& loop_env);

  Result<std::optional<PackedTarget>> ResolvePackedTarget(
      const sema::ElaboratedInstance& inst, const Expr* e,
      const std::unordered_map<std::string, ValueId>& env, SourceLoc loc) const;

  Result<uint32_t> ResolveLhsWidth(const sema::ElaboratedInstance& inst, const Expr* e,
                                   const std::unordered_map<std::string, ValueId>& env,
                                   SourceLoc loc) const;

  Status WritePackedTarget(const PackedTarget& pt, ValueId rhs_v,
                           std::optional<BinaryOp> compound_op,
                           std::unordered_map<std::string, ValueId>& env, SourceLoc loc);

  Status WriteDynamicPackedSlice(const PackedTarget& base_pt, ValueId idx_v, uint32_t slice_w,
                                 bool minus_dir, ValueId rhs_v, std::optional<BinaryOp> compound_op,
                                 std::unordered_map<std::string, ValueId>& env, SourceLoc loc);

  Status AssignLhs(const sema::ElaboratedInstance& inst, const Expr* lhs, ValueId rhs_v,
                   std::optional<BinaryOp> compound_op, ValueId path_cond,
                   std::unordered_map<std::string, ValueId>& env, bool is_seq,
                   std::optional<ClockSpec> clk, SourceLoc loc);

  Status LowerConcurrentChecksRec(const sema::ElaboratedInstance& inst);

  Result<ValueId> LowerExpr(const sema::ElaboratedInstance& inst, const Expr* e,
                            const std::unordered_map<std::string, ValueId>& env);

  const sema::ResolvedType* LookupTypedef(const sema::ElaboratedInstance& inst,
                                          std::string_view pkg_scope, std::string_view name) const;

  std::optional<int64_t> LookupParamI64(const sema::ElaboratedInstance& inst,
                                        std::string_view pkg_scope, std::string_view name) const;

  std::pair<uint32_t, bool> ResolveDataTypeWidthAndSign(const sema::ElaboratedInstance& inst,
                                                        const DataType& dt) const;

  Result<ValueId> LowerAssignPatternFields(const sema::ElaboratedInstance& inst,
                                           const AssignPatternExpr& pat,
                                           const std::unordered_map<std::string, ValueId>& env,
                                           const std::vector<sema::ResolvedStructField>& fields,
                                           SourceLoc loc);

  Result<ValueId> LowerAssignPattern(const sema::ElaboratedInstance& inst,
                                     const AssignPatternExpr& pat,
                                     const std::unordered_map<std::string, ValueId>& env,
                                     const SignalInfo* hint_sig, SourceLoc loc);

  Result<ValueId> LowerBinaryOp(BinaryOp op, ValueId lv, ValueId rv, SourceLoc loc);

  std::optional<ArrayParamTable> ExtractArrayParamFromDecl(const sema::ElaboratedInstance& inst,
                                                           const ParamDecl& pd) const;

  std::optional<ArrayParamTable> LookupArrayParamTable(const sema::ElaboratedInstance& inst,
                                                       std::string_view pkg_scope,
                                                       std::string_view name) const;

  std::optional<Logic4> TryEvalConstLogic4(const sema::ElaboratedInstance& inst,
                                           const Expr* e) const;

  std::optional<int64_t> TryEvalConstI64(const sema::ElaboratedInstance& inst, const Expr* e) const;

  std::optional<int64_t> TryEvalConstI64WithVars(
      const sema::ElaboratedInstance& inst, const Expr* e,
      const std::unordered_map<std::string, int64_t>& vars) const;

  const sema::ElaboratedDesign& design_;
  const LowerOptions& opts_;
  DiagnosticBag* diags_ = nullptr;
  Netlist nl_;

  std::unordered_map<std::string, const sema::ElaboratedInstance*> inst_by_path_;
  std::vector<std::string> signal_order_;
  std::unordered_map<std::string, SignalInfo> signals_;
  std::vector<std::pair<std::string, std::string>> top_ports_;
  std::unordered_map<std::string, Logic4> initial_values_;

  std::vector<CombDriver> comb_drivers_;
  std::unordered_map<std::string, std::vector<const CombDriver*>> drivers_by_target_;
  std::unordered_map<std::string, std::string> child_output_links_;
  std::unordered_map<std::string, std::string> inout_links_;
  std::vector<CombProcess> comb_processes_;
  std::unordered_map<std::string, std::vector<const CombProcess*>> comb_procs_by_target_;
  std::vector<SeqProcess> seq_processes_;
  std::unordered_set<std::string> resolving_;
  std::map<std::pair<std::string, uint32_t>, ValueId> resolved_bits_;
  std::set<std::pair<std::string, uint32_t>> resolving_bits_;
  const sema::GenerateContext* cur_gen_ctx_ = nullptr;
  const SignalInfo* cur_target_sig_ = nullptr;
  std::unordered_map<std::string, int64_t> active_loop_consts_;
};

}  // namespace sv::ir_rtl::detail
