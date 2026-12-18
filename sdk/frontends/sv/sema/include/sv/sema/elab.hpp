// =============================================================================
// sv/sema/elab.hpp — Compile-Time Constant Evaluator & Hierarchy Elaborator
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `Elaborate(CompilationUnit, ElaborateOptions)` transforms a parsed AST into
// a concrete, flattened-ready hierarchy (`ElaboratedDesign`):
//
//   CompilationUnit (modules, interfaces, packages, classes, $unit)
//        │
//        ├─ 1. Index packages, typedefs, enums, packed struct bit layouts
//        ├─ 2. Resolve top module(s) (explicit `--top` or uninstantiated root)
//        ├─ 3. Bind `-G` & `#(...)` parameter overrides (Logic4 + string params)
//        ├─ 4. Evaluate `localparam` & enum constants via `EvalConstExpr`
//        ├─ 5. Unroll `generate if` / `generate for` blocks recursively
//        └─ 6. Recursively instantiate child modules & interfaces, resolving
//              port directions, bit widths, unpacked dimensions, and `DidYouMean`
//              diagnostics on unknown modules/parameters/ports.
//
// Downstream `libs/svpp_frontend` lowers `ElaboratedDesign` into immutable
// `svpp_ir::SimDesign` without ever re-parsing or re-evaluating parameters.
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/logic4.hpp"
#include "sv/sema/elab_const_value.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/source.hpp"

namespace sv::sema {

using syntax::AliasDecl;
using syntax::BaseTypeKind;
using syntax::BindDecl;
using syntax::ClassDecl;
using syntax::ClockingDecl;
using syntax::CompilationUnit;
using syntax::ConcurrentAssertDecl;
using syntax::ConstraintDecl;
using syntax::ContinuousAssignDecl;
using syntax::CovergroupDecl;
using syntax::DefaultDisableIffDecl;
using syntax::DpiImportDecl;
using syntax::ElabSeverityDecl;
using syntax::Expr;
using syntax::GateInstDecl;
using syntax::ImportDecl;
using syntax::ModportDecl;
using syntax::ModuleDecl;
using syntax::ModuleInstDecl;
using syntax::PackageDecl;
using syntax::PortDir;
using syntax::ProcessDecl;
using syntax::RangeDim;
using syntax::SourceManager;
using syntax::SpecifyBlockDecl;
using syntax::SubprogramDecl;
using syntax::SvaNamedDecl;
using syntax::Timescale;
using syntax::TimingCheckDecl;
using syntax::TimingCheckKind;

/// Lexical scope bindings captured for items elaborated inside a `generate` block
/// (enclosing generate block prefix + active `genvar` / generate-local parameter values).
struct GenerateContext {
  std::string prefix;
  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_params;
};

/// Resolved unpacked dimension (`[left:right]`, dynamic `[]`, queue `[$]`, or associative).
struct ResolvedUnpackedDim {
  RangeDim::Kind kind = RangeDim::Kind::kRange;
  int32_t left = 0;
  int32_t right = 0;
  uint32_t count = 0;  ///< `|left - right| + 1` for fixed-size unpacked arrays.
  std::string assoc_key_type;
};

/// Resolved bit layout of a single packed or unpacked struct/union field (LSB-zero bit offset).
struct ResolvedStructField {
  std::string name;
  uint32_t lsb_offset = 0;  ///< Bit offset from LSB of enclosing packed struct/union.
  uint32_t width = 1;
  bool is_signed = false;
  bool is_packed = true;
  bool four_state = true;
  bool is_real = false;
  bool is_shortreal = false;
  bool is_string = false;
  bool is_void = false;
  bool is_union = false;
  uint32_t tag_index = 0;          ///< Member tag index for `union tagged`.
  uint32_t packed_elem_width = 0;  ///< Non-zero for multi-dim packed arrays (`[3:0][7:0]`).
  std::vector<ResolvedStructField> sub_fields;     ///< Non-empty for nested structs/unions.
  std::vector<ResolvedUnpackedDim> unpacked_dims;  ///< Non-empty for unpacked array fields.
  const Expr* default_init = nullptr;              ///< Optional unpacked struct field default.
};

/// Resolved SystemVerilog signal/variable data type with concrete bit widths & bounds.
struct ResolvedType {
  BaseTypeKind kind = BaseTypeKind::kLogic;
  syntax::NetKind net_kind = syntax::NetKind::kNone;
  syntax::DriveStrengthSpec drive_strength{};
  syntax::ChargeStrength charge_strength = syntax::ChargeStrength::kNone;
  uint32_t width = 1;
  int32_t msb = 0;
  int32_t lsb = 0;
  bool is_signed = false;
  bool is_packed = true;
  bool four_state = true;
  bool is_shortreal = false;        ///< True for 32-bit IEEE-754 `shortreal`.
  bool is_user_nettype = false;     ///< True for IEEE 1800-2023 §6.6.7 user-defined `nettype`.
  std::string user_nettype_name;    ///< Declared `nettype` name (e.g., `"real_nt"`).
  std::string nettype_resolve_fn;   ///< Optional `with [pkg::]resolve_fn` resolution function.
  std::string nettype_resolve_pkg;  ///< Optional package qualifier for `nettype_resolve_fn`.
  bool is_union = false;
  bool is_tagged_union = false;
  uint32_t tag_width = 0;
  uint32_t tag_lsb = 0;
  uint32_t packed_elem_width = 0;  ///< Non-zero for multi-dim packed vectors (`logic [3:0][7:0]`).
  std::vector<std::pair<int32_t, int32_t>>
      packed_dims;  ///< Resolved `(msb, lsb)` per packed dimension, outer to inner.
  std::string
      type_name;  ///< Preserved for `class`, `interface`, `semaphore`, `mailbox`, `process`.
  std::string modport_name;
  std::vector<ResolvedStructField> struct_fields;
  std::vector<std::pair<std::string, Logic4>> enum_members;
};

/// Resolved compile-time argument for a parameterized class specialization (`Box #(int, 8)`).
struct ClassSpecArg {
  std::string param_name;  ///< Empty if positional.
  bool is_type = false;
  bool is_string = false;
  ResolvedType type_val;
  Logic4 value_val = Logic4::Zero(32, true);
  std::string string_val;
};

/// Canonical mangled name formatter for parameterized class specializations (shared by elab/lower).
[[nodiscard]] std::string FormatClassSpecMangledName(std::string_view base_name,
                                                     const std::vector<ClassSpecArg>& args);

/// Parameterized class specialization discovered during elaboration.
struct ClassSpecialization {
  std::string mangled_name;
  std::string base_class_name;
  std::vector<ClassSpecArg> args;
};

/// Concrete variable or net declared inside an elaborated scope.
struct ElaboratedSignal {
  std::string name;
  PortDir port_dir = PortDir::kNone;
  ResolvedType type;
  std::vector<ResolvedUnpackedDim> unpacked_dims;
  const Expr* init_expr = nullptr;  ///< Non-owning pointer into `CompilationUnit` AST.
  bool is_static = false;
  bool is_untyped = false;                         ///< True for untyped `checker` formal ports.
  std::shared_ptr<const GenerateContext> gen_ctx;  ///< Non-null inside `generate` blocks.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Metadata for an elaborated module or interface instance array (`my_if #(.W(8)) ifs[4](clk);`).
struct InstanceArrayInfo {
  std::string base_name;
  int32_t left = 0;
  int32_t right = 0;
  bool is_interface = false;
  std::vector<std::string> elem_inst_names;  ///< Elaborated child `inst_name`s in `[left..right]`.
};

/// Evaluated `defparam` hierarchical override collected inside a `CanonicalInstanceBody`
/// (IEEE 1800-2023 §23.10.1).
struct CanonicalDefparam {
  std::string target_path;  ///< Raw hierarchical path from AST (e.g. `"u_sub.W"`, `"top.u_sub.W"`).
  std::string gen_prefix;   ///< Enclosing generate block prefix (empty at module scope).
  ConstValue value;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Unrolled child instantiation specification cached inside a `CanonicalInstanceBody`.
struct CanonicalChildSpec {
  const ModuleDecl* child_mod = nullptr;
  std::string inst_name;  ///< Module-relative name (e.g. `"u_sub"`, `"g[0].u_sub"`, `"a[2]"`).
  const ModuleInstDecl* inst_ast = nullptr;
  std::shared_ptr<const GenerateContext> gen_ctx;
  std::optional<int32_t> array_elem_index;
  uint32_t array_total_elems = 0;
  std::unordered_map<std::string, ConstValue> overrides;
  std::unordered_map<std::string, std::vector<ConstValue>> array_overrides;
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_overrides;
  std::unordered_map<std::string, ResolvedType> type_overrides;
};

/// Evaluated `bind` directive captured inside an active module/generate scope (IEEE 1800-2023
/// §23.11).
struct ActiveBind {
  const BindDecl* decl = nullptr;
  std::string gen_prefix;
  std::string resolved_target;
  std::vector<std::string> resolved_instances;
  std::unordered_map<std::string, ConstValue> bind_params;
};

/// Resolved port connection metadata on an elaborated child instance (IEEE 1800-2023 §23.3).
struct ElaboratedPortBinding {
  std::string port_name;
  PortDir port_dir = PortDir::kNone;
  std::string parent_signal_name;
  bool is_collapsed_inout = false;
  bool is_ref_alias = false;
  bool is_implicit = false;
  bool is_array_scalar_fanout = false;
  std::optional<uint32_t> array_slice_lsb;
  uint32_t array_slice_width = 0;
};

/// IEEE 1800-2023 §19.5.2 coverpoint transition-bin repetition operator kind.
enum class TransRepeatKind : uint8_t {
  kNone = 0,
  kConsecutive = 1,     ///< `[* m]` or `[* m:n]`
  kGoto = 2,            ///< `[-> m]` or `[-> m:n]`
  kNonConsecutive = 3,  ///< `[= m]` or `[= m:n]`
};

/// Semantically bound value or range item inside a coverpoint transition step.
struct BoundBinRange {
  int64_t low = 0;
  int64_t high = 0;
  bool is_range = false;
  bool is_open_low = false;
  bool is_open_high = false;
  bool is_const = false;
  const Expr* low_expr = nullptr;
  const Expr* high_expr = nullptr;
};

/// Semantically bound single step of a coverpoint transition sequence (IEEE 1800-2023 §19.5.2).
struct BoundTransStep {
  std::vector<BoundBinRange> values;
  TransRepeatKind repeat_kind = TransRepeatKind::kNone;
  uint32_t min_repeat = 1;
  uint32_t max_repeat = 1;
  bool is_const_repeat = true;
};

/// Semantically bound and validated IEEE 1800-2023 §19.5.2 coverpoint transition bin.
struct BoundTransitionBin {
  std::string covergroup_name;
  std::string coverpoint_name;
  std::string bin_name;
  uint8_t bin_kind = 6;
  bool is_wildcard = false;
  std::optional<uint32_t> fixed_array_size;
  std::vector<std::vector<BoundTransStep>> sequences;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Semantically validated IEEE 1800-2023 §31 system timing check metadata preserved during
/// elaboration, covering §31.4 notifier registers and §31.9 negative timing-check delayed signals.
struct ElaboratedTimingCheck {
  TimingCheckKind kind = TimingCheckKind::kSetup;
  std::string reference_signal;
  std::string data_signal;
  std::optional<double> limit1;
  std::optional<double> limit2;
  bool has_negative_limit = false;
  std::string notifier;
  bool notifier_valid = false;
  std::string timestamp_condition;
  std::string timecheck_condition;
  std::string delayed_reference;
  std::string delayed_data;
  bool has_delayed_signals = false;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Immutable Flyweight holding module-local elaborated metadata shared across
/// identically parameterized instantiations of the same `ModuleDecl`.
struct CanonicalInstanceBody {
  std::string module_name;
  std::string library_name = "work";
  bool is_cell = false;
  bool is_interface = false;
  bool is_program = false;
  bool is_checker = false;
  std::optional<Timescale> timescale;
  const ModuleDecl* decl = nullptr;
  SourceLoc loc = SourceLoc::Unknown();

  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_params;
  std::unordered_map<std::string, ResolvedType> param_types;
  std::unordered_map<std::string, ResolvedType> typedefs;
  std::unordered_map<std::string, Logic4> enum_constants;

  std::vector<ElaboratedSignal> ports;
  std::vector<ElaboratedSignal> signals;
  std::vector<const ContinuousAssignDecl*> assigns;
  std::vector<std::shared_ptr<const GenerateContext>> assign_gen_ctxs;
  std::vector<const AliasDecl*> aliases;
  const DefaultDisableIffDecl* default_disable_iff = nullptr;
  std::vector<const ProcessDecl*> processes;
  std::vector<std::shared_ptr<const GenerateContext>> process_gen_ctxs;
  std::vector<const GateInstDecl*> gates;
  std::vector<std::shared_ptr<const GenerateContext>> gate_gen_ctxs;
  std::vector<const SubprogramDecl*> subprograms;
  std::vector<const DpiImportDecl*> dpi_decls;
  std::vector<const ModportDecl*> modports;
  std::vector<const ClockingDecl*> clockings;
  std::vector<const BindDecl*> binds;
  std::vector<ActiveBind> active_binds;
  std::vector<InstanceArrayInfo> instance_arrays;
  std::vector<const ClassDecl*> classes;
  std::vector<const ConstraintDecl*> out_of_block_constraints;
  std::vector<const CovergroupDecl*> covergroups;
  std::vector<BoundTransitionBin> bound_transition_bins;
  std::vector<const SvaNamedDecl*> sva_decls;
  std::vector<const ConcurrentAssertDecl*> concurrent_asserts;
  std::vector<std::shared_ptr<GenerateContext>> concurrent_assert_gen_ctxs;
  std::vector<const SpecifyBlockDecl*> specify_blocks;
  std::vector<ElaboratedTimingCheck> timing_checks;

  /// Unrolled child instantiation specifications (generate blocks & instance arrays expanded).
  std::vector<CanonicalChildSpec> child_specs;
  /// Evaluated `defparam` overrides declared in this module body (including active generate
  /// blocks).
  std::vector<CanonicalDefparam> defparams;
};

using CanonicalBody = CanonicalInstanceBody;

/// Deterministic Flyweight lookup key for a canonical elaborated module/interface body.
struct BodyCacheKey {
  const ModuleDecl* decl = nullptr;
  Timescale timescale{};
  std::vector<std::pair<std::string, ConstValue>> params;
  std::vector<std::pair<std::string, ResolvedType>> type_params;
  std::vector<std::pair<std::string, std::vector<ConstValue>>> array_params;
  std::vector<std::pair<std::string, std::shared_ptr<const AggregateConstValue>>> aggregate_params;
  size_t hash = 0;

  [[nodiscard]] static BodyCacheKey Make(
      const ModuleDecl* decl, Timescale timescale,
      const std::unordered_map<std::string, ConstValue>& overrides,
      const std::unordered_map<std::string, ResolvedType>* type_overrides = nullptr,
      const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides = nullptr,
      const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
          aggregate_overrides = nullptr);

  [[nodiscard]] bool operator==(const BodyCacheKey& rhs) const noexcept;
};

/// Flyweight cache deduplicating immutable `CanonicalInstanceBody` elaboration results.
class InstanceBodyCache {
 public:
  /// Pure read-only lookup without updating telemetry counters.
  [[nodiscard]] std::shared_ptr<const CanonicalInstanceBody> Find(const BodyCacheKey& key) const;

  /// Looks up `key` and updates `Hits()` / `Misses()` telemetry counters.
  [[nodiscard]] std::shared_ptr<const CanonicalInstanceBody> Lookup(const BodyCacheKey& key);

  /// Inserts an immutable elaborated body for `key`.
  void Insert(BodyCacheKey key, std::shared_ptr<const CanonicalInstanceBody> body);

  [[nodiscard]] size_t Size() const noexcept { return entries_.size(); }
  [[nodiscard]] size_t Hits() const noexcept { return hits_; }
  [[nodiscard]] size_t Misses() const noexcept { return misses_; }

 private:
  struct KeyHash {
    [[nodiscard]] size_t operator()(const BodyCacheKey& key) const noexcept { return key.hash; }
  };

  std::unordered_map<BodyCacheKey, std::shared_ptr<const CanonicalInstanceBody>, KeyHash> entries_;
  size_t hits_ = 0;
  size_t misses_ = 0;
};

struct ElaboratedInstance;

/// Cached elaborated sub-hierarchy partition entry with structural dependency fingerprint
/// and optional AST lifetime owner so unchanged RTL sub-hierarchies can be reused soundly
/// across testbench edits without dangling AST pointers.
struct CachedPartitionEntry {
  std::string full_path;
  std::string module_name;
  std::string library_name = "work";
  uint64_t partition_fingerprint = 0;
  std::shared_ptr<const ElaboratedInstance> subtree;
  std::shared_ptr<const void> ast_owner;
  uint64_t generation = 0;
};

/// Persistent cross-run partitioned incremental elaboration cache.
///
/// Caches elaborated sub-hierarchies (e.g., unchanged RTL sub-trees across testbench edits)
/// keyed by `full_path` and validated by a deep structural dependency fingerprint covering
/// module/descendant ASTs, referenced packages, parameter/type overrides, `defparam`s,
/// connected interface boundaries, and `bind`/`config` rules.
class PartitionedElabCache {
 public:
  /// Pure read-only lookup for an entry at `full_path`.
  [[nodiscard]] const CachedPartitionEntry* Find(std::string_view full_path) const noexcept;

  /// Looks up a partition matching `(full_path, module_name, library_name, fingerprint)` and
  /// updates `Hits()` / `Misses()` / `Invalidations()` telemetry.
  [[nodiscard]] const CachedPartitionEntry* Lookup(
      std::string_view full_path, std::string_view module_name, std::string_view library_name,
      uint64_t fingerprint, const ModuleDecl* current_decl, bool& out_was_invalidation) noexcept;

  /// Inserts or replaces the cached elaborated sub-hierarchy for `entry.full_path`.
  void Store(CachedPartitionEntry entry);

  /// Explicitly invalidates `full_path` and any cached descendants under `full_path.*`.
  size_t InvalidateSubtree(std::string_view full_path);

  /// Clears all cached partitions and resets telemetry counters.
  void Clear() noexcept;

  [[nodiscard]] size_t Size() const noexcept { return entries_.size(); }
  [[nodiscard]] size_t Hits() const noexcept { return hits_; }
  [[nodiscard]] size_t Misses() const noexcept { return misses_; }
  [[nodiscard]] size_t Invalidations() const noexcept { return invalidations_; }
  void ResetStats() noexcept {
    hits_ = 0;
    misses_ = 0;
    invalidations_ = 0;
  }

 private:
  std::unordered_map<std::string, CachedPartitionEntry> entries_;
  size_t hits_ = 0;
  size_t misses_ = 0;
  size_t invalidations_ = 0;
  uint64_t next_generation_ = 1;
};

/// Concrete elaborated module or interface instance node.
struct ElaboratedInstance {
  std::string inst_name;
  std::string full_path;  ///< Dot-separated hierarchical path (e.g. `"top.u_mid.u_leaf"`).
  std::string module_name;
  std::string library_name = "work";
  bool is_cell = false;
  bool is_interface = false;
  bool is_program = false;
  bool is_checker = false;
  std::optional<Timescale> timescale;
  const ModuleDecl* decl = nullptr;  ///< Non-owning pointer into `CompilationUnit`.

  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_params;
  std::unordered_map<std::string, ResolvedType> param_types;
  std::unordered_map<std::string, ResolvedType> typedefs;
  std::unordered_map<std::string, Logic4> enum_constants;

  std::vector<ElaboratedSignal> ports;
  std::vector<ElaboratedSignal> signals;
  std::vector<const ContinuousAssignDecl*> assigns;
  std::vector<std::shared_ptr<const GenerateContext>> assign_gen_ctxs;
  std::vector<const AliasDecl*> aliases;
  const DefaultDisableIffDecl* default_disable_iff = nullptr;
  std::vector<const ProcessDecl*> processes;
  std::vector<std::shared_ptr<const GenerateContext>> process_gen_ctxs;
  std::vector<const GateInstDecl*> gates;
  std::vector<std::shared_ptr<const GenerateContext>> gate_gen_ctxs;
  std::vector<const SubprogramDecl*> subprograms;
  std::vector<const DpiImportDecl*> dpi_decls;
  std::vector<const ModportDecl*> modports;
  std::vector<const ClockingDecl*> clockings;
  std::vector<const BindDecl*> binds;
  std::vector<ActiveBind> active_binds;
  std::vector<ElaboratedPortBinding> port_bindings;
  std::vector<InstanceArrayInfo> instance_arrays;
  std::vector<const ClassDecl*> classes;
  std::vector<const ConstraintDecl*> out_of_block_constraints;
  std::vector<const CovergroupDecl*> covergroups;
  std::vector<BoundTransitionBin> bound_transition_bins;
  std::vector<const SvaNamedDecl*> sva_decls;
  std::vector<const ConcurrentAssertDecl*> concurrent_asserts;
  std::vector<std::shared_ptr<GenerateContext>> concurrent_assert_gen_ctxs;
  std::vector<ElaboratedTimingCheck> timing_checks;

  /// Child instances (including `generate` unrolled, instance-array, and `bind` instances).
  std::vector<ElaboratedInstance> children;
  /// Port connections binding this instance's ports to its parent scope (`nullptr` for top).
  const ModuleInstDecl* inst_ast = nullptr;
  /// Element index when this instance was expanded from a module/interface instance array.
  std::optional<int32_t> array_elem_index;
  uint32_t array_total_elems = 0;
  /// Generate block context in the parent scope where this instance was elaborated.
  std::shared_ptr<const GenerateContext> gen_ctx;
  SourceLoc loc = SourceLoc::Unknown();
  /// Shared immutable Flyweight body for identically parameterized instances.
  std::shared_ptr<const CanonicalInstanceBody> canonical_body;
};

/// Top-level elaboration options (mirrors CLI `--top`, `--config`, and `-G NAME=VAL`).
struct ElaborateOptions {
  std::optional<std::string> top_module;
  std::optional<std::string> config_name;  ///< Optional Clause 33 `config` declaration name.
  std::unordered_map<std::string, std::string> param_overrides;
  uint32_t max_hierarchy_depth = 64;
  uint32_t max_generate_iters = 4096;
  bool allow_no_modules = false;  ///< Permit module-less $unit (package/class/directive check).
  const SourceManager* sources = nullptr;  ///< Optional source table for span/macro enrichment.
  DiagnosticBag* diagnostics = nullptr;    ///< Optional multi-diagnostic collector.
  PartitionedElabCache* partition_cache =
      nullptr;                            ///< Optional persistent cross-run sub-hierarchy cache.
  std::shared_ptr<const void> ast_owner;  ///< Optional lifetime pin for `unit` AST when caching.
};

/// Result of elaborating a `CompilationUnit` from its top module(s).
struct ElaboratedDesign {
  Timescale timescale{};
  /// Global minimum time precision exponent across all elaborated instances and `$unit`
  /// specifications (e.g., `-15` for `1fs`, `-13` for `100fs`, `-12` for `1ps`, `-9` for `1ns`).
  std::optional<int32_t> global_time_precision;
  std::vector<ElaboratedInstance> roots;
  std::unordered_map<std::string, const PackageDecl*> packages;
  std::unordered_map<std::string, std::unordered_map<std::string, ConstValue>> package_params;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>>
      package_aggregate_params;
  std::unordered_map<std::string, std::unordered_map<std::string, Logic4>> package_enums;
  std::unordered_map<std::string, std::unordered_map<std::string, ResolvedType>> package_typedefs;
  std::unordered_map<std::string, const ModuleDecl*> module_decls;
  std::unordered_map<std::string, const ClassDecl*> unit_classes;
  std::vector<const ConstraintDecl*> unit_constraints;
  std::unordered_map<std::string, const CovergroupDecl*> unit_covergroups;
  std::vector<BoundTransitionBin> unit_bound_transition_bins;
  std::unordered_map<std::string, const SubprogramDecl*> unit_subprograms;
  std::unordered_map<std::string, const DpiImportDecl*> unit_dpi_decls;
  std::unordered_map<std::string, Logic4> unit_enums;
  std::vector<const BindDecl*> unit_binds;
  std::vector<ImportDecl> unit_imports;
  std::unordered_map<std::string, ClassSpecialization> class_specializations;

  /// Flyweight canonical module-body cache telemetry.
  size_t canonical_body_hits = 0;
  size_t canonical_body_misses = 0;

  /// Partitioned incremental elaboration cache telemetry & retained AST lifetime handles.
  size_t partition_cache_hits = 0;
  size_t partition_cache_misses = 0;
  size_t partition_cache_invalidations = 0;
  std::vector<std::shared_ptr<const void>> retained_ast_owners;

  /// Returns the total elaborated instance count across all roots.
  [[nodiscard]] size_t TotalInstances() const noexcept;
  /// Returns the total elaborated signal count across all roots.
  [[nodiscard]] size_t TotalSignals() const noexcept;

  /// Resolves a hierarchical signal path (`$root.top.sig`, `u_mid.sig`, `mid_mod.sig`,
  /// `inner.sig`, `g[0].sig`) from `from_inst` at `scope_prefix` (IEEE 1800-2023 §23.8).
  [[nodiscard]] const ElaboratedSignal* ResolveHierarchicalSignal(
      const ElaboratedInstance& from_inst, std::string_view scope_prefix,
      std::string_view raw_path) const;

  /// Resolves a hierarchical or scoped subprogram path (`$unit::fn`, `pkg::fn`,
  /// `$root.top.fn`, `mid_mod.fn`, `u_sub.fn`) from `from_inst` at `scope_prefix`
  /// (IEEE 1800-2023 §23.8).
  [[nodiscard]] const SubprogramDecl* ResolveHierarchicalSubprogram(
      const ElaboratedInstance& from_inst, std::string_view scope_prefix,
      std::string_view raw_path) const;
};

/// Elaborates `unit` into a concrete `ElaboratedDesign`.
///
/// NOTE: `ElaboratedDesign` holds non-owning pointers into `unit`, so `unit`
/// must outlive the returned `ElaboratedDesign`.
[[nodiscard]] Result<ElaboratedDesign> Elaborate(const CompilationUnit& unit,
                                                 const ElaborateOptions& options = {});

/// Convenience overload accepting a shared `CompilationUnit` and automatically retaining its
/// AST lifetime handle in `options.ast_owner` for cross-run `PartitionedElabCache` reuse.
[[nodiscard]] Result<ElaboratedDesign> Elaborate(const std::shared_ptr<const CompilationUnit>& unit,
                                                 const ElaborateOptions& options = {});

/// Evaluates a compile-time constant expression (scalar or aggregate) in `inst`'s scope.
[[nodiscard]] Result<AggregateConstValue> EvalAggregateConstExpr(
    const Expr& expr, const ElaboratedInstance& inst, const ElaboratedDesign* design = nullptr);

/// Checks IEEE 1800-2023 §6.21 across `unit`: variable declarations with inline initializers
/// inside a static procedural block, task, or function must explicitly specify `static` or
/// `automatic` lifetime. Emits diagnostics into `diags` (filtered to `filter_file_id` when
/// non-zero).
void CheckImplicitStaticInit(const CompilationUnit& unit, DiagnosticBag& diags,
                             uint32_t filter_file_id = 0);

}  // namespace sv::sema
