/// @file
/// @brief Compile-Time Constant Evaluator & Hierarchy Elaborator
///
///
/// HOW THIS MODULE WORKS
/// ---------------------
/// `Elaborate(CompilationUnit, ElaborateOptions)` transforms a parsed AST into
/// a concrete, flattened-ready hierarchy (`ElaboratedDesign`):
///
///   CompilationUnit (modules, interfaces, packages, classes, $unit)
///        │
///        ├─ 1. Index packages, typedefs, enums, packed struct bit layouts
///        ├─ 2. Resolve top module(s) (explicit `--top` or uninstantiated root)
///        ├─ 3. Bind `-G` & `#(...)` parameter overrides (Logic4 + string params)
///        ├─ 4. Evaluate `localparam` & enum constants via `EvalConstExpr`
///        ├─ 5. Unroll `generate if` / `generate for` blocks recursively
///        └─ 6. Recursively instantiate child modules & interfaces, resolving
///              port directions, bit widths, unpacked dimensions, and `DidYouMean`
///              diagnostics on unknown modules/parameters/ports.
///
/// Downstream `libs/svpp_frontend` lowers `ElaboratedDesign` into immutable
/// `svpp_ir::SimDesign` without ever re-parsing or re-evaluating parameters.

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
#include "sv/base/hash.hpp"
#include "sv/base/logic4.hpp"
#include "sv/sema/elab_const_value.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/source.hpp"

namespace sv::sema {

using syntax::AliasDecl;
/// Enumeration `BaseTypeKind`.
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
/// Enumeration `PortDir`.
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

/// Resolved unpacked dimension (`[left:right]`, dynamic `[]`, queue `[$]`, or associative).
struct ResolvedUnpackedDim {
  /// Discriminator kind tag.
  RangeDim::Kind kind = RangeDim::Kind::kRange;
  /// Left bound of the dimension range.
  int32_t left = 0;
  /// Right bound of the dimension range.
  int32_t right = 0;
  uint32_t count = 0;  ///< `|left - right| + 1` for fixed-size unpacked arrays.
  /// Assoc key type.
  std::string assoc_key_type;
};

/// Resolved bit layout of a single packed or unpacked struct/union field (LSB-zero bit offset).
struct ResolvedStructField {
  /// Identifier name.
  std::string name;
  uint32_t lsb_offset = 0;  ///< Bit offset from LSB of enclosing packed struct/union.
  /// Bit width.
  uint32_t width = 1;
  /// True when interpreted as signed.
  bool is_signed = false;
  /// True when packed.
  bool is_packed = true;
  /// True for 4-state (`0`/`1`/`x`/`z`) semantics; false for 2-state.
  bool four_state = true;
  /// Flag indicating whether is real.
  bool is_real = false;
  /// Flag indicating whether is shortreal.
  bool is_shortreal = false;
  /// Flag indicating whether is string.
  bool is_string = false;
  /// Flag indicating whether is void.
  bool is_void = false;
  /// Flag indicating whether is union.
  bool is_union = false;
  uint32_t tag_index = 0;          ///< Member tag index for `union tagged`.
  uint32_t packed_elem_width = 0;  ///< Non-zero for multi-dim packed arrays (`[3:0][7:0]`).
  /// Bit `d` is 1 iff indexing `d+1` outer packed dims yields a signed element (IEEE §7.4.1).
  uint64_t packed_elem_signed_mask = 0;
  /// Resolved `(msb, lsb)` per packed dimension, outer to inner.
  std::vector<std::pair<int32_t, int32_t>> packed_dims;
  std::vector<ResolvedStructField> sub_fields;     ///< Non-empty for nested structs/unions.
  std::vector<ResolvedUnpackedDim> unpacked_dims;  ///< Non-empty for unpacked array fields.
  const Expr* default_init = nullptr;              ///< Optional unpacked struct field default.
};

/// Resolved SystemVerilog signal/variable data type with concrete bit widths & bounds.
struct ResolvedType {
  /// Discriminator kind tag.
  BaseTypeKind kind = BaseTypeKind::kLogic;
  /// Net type kind (`wire`, `tri`, etc.).
  syntax::NetKind net_kind = syntax::NetKind::kNone;
  /// Drive strength.
  syntax::DriveStrengthSpec drive_strength{};
  /// Charge strength.
  syntax::ChargeStrength charge_strength = syntax::ChargeStrength::kNone;
  /// Bit width.
  uint32_t width = 1;
  /// Most-significant bit index.
  int32_t msb = 0;
  /// Least-significant bit index.
  int32_t lsb = 0;
  /// True when interpreted as signed.
  bool is_signed = false;
  /// True when packed.
  bool is_packed = true;
  /// True for 4-state (`0`/`1`/`x`/`z`) semantics; false for 2-state.
  bool four_state = true;
  bool is_shortreal = false;        ///< True for 32-bit IEEE-754 `shortreal`.
  bool is_user_nettype = false;     ///< True for IEEE 1800-2023 §6.6.7 user-defined `nettype`.
  std::string user_nettype_name;    ///< Declared `nettype` name (e.g., `"real_nt"`).
  std::string nettype_resolve_fn;   ///< Optional `with [pkg::]resolve_fn` resolution function.
  std::string nettype_resolve_pkg;  ///< Optional package qualifier for `nettype_resolve_fn`.
  /// Flag indicating whether is union.
  bool is_union = false;
  /// Flag indicating whether is tagged union.
  bool is_tagged_union = false;
  /// Tag width.
  uint32_t tag_width = 0;
  /// Tag lsb.
  uint32_t tag_lsb = 0;
  uint32_t packed_elem_width = 0;  ///< Non-zero for multi-dim packed vectors (`logic [3:0][7:0]`).
  /// Bit `d` is 1 iff indexing `d+1` outer packed dims yields a signed element (IEEE §7.4.1).
  uint64_t packed_elem_signed_mask = 0;
  std::vector<std::pair<int32_t, int32_t>>
      packed_dims;  ///< Resolved `(msb, lsb)` per packed dimension, outer to inner.
  std::string
      type_name;  ///< Preserved for `class`, `interface`, `semaphore`, `mailbox`, `process`.
  /// Modport name.
  std::string modport_name;
  /// Resolved struct or union member fields.
  std::vector<ResolvedStructField> struct_fields;
  /// Enum members.
  std::vector<std::pair<std::string, Logic4>> enum_members;
  /// Resolved unpacked dimensions attached to a `typedef` of an unpacked array
  /// (e.g., `typedef logic [7:0] mem_t [0:3];`).
  std::vector<ResolvedUnpackedDim> unpacked_dims;
  /// Canonical 128-bit BLAKE3 type identity GUID (IEEE 1800-2023 §6.22.1).
  StableHash128 type_guid{};
};

/// Lexical scope bindings captured for items elaborated inside a `generate` block
/// (enclosing generate block prefix + active `genvar` / generate-local parameter values).
struct GenerateContext {
  /// Prefix.
  std::string prefix;
  /// Parameter list or map.
  std::unordered_map<std::string, ConstValue> params;
  /// Array params.
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  /// Aggregate params.
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_params;
  /// Resolved parameter types declared in this generate scope.
  std::unordered_map<std::string, ResolvedType> param_types;
};

/// Resolved compile-time argument for a parameterized class specialization (`Box #(int, 8)`).
struct ClassSpecArg {
  std::string param_name;  ///< Empty if positional.
  /// Flag indicating whether is type.
  bool is_type = false;
  /// Flag indicating whether is string.
  bool is_string = false;
  /// Flag indicating whether is aggregate (unpacked struct/union/array/assoc).
  bool is_aggregate = false;
  /// Type val.
  ResolvedType type_val;
  /// Value val (preserves full bit width for packed structs and wide vectors).
  Logic4 value_val = Logic4::Zero(32, true);
  /// String val.
  std::string string_val;
  /// Aggregate val (non-null when `is_aggregate` is true).
  std::shared_ptr<const AggregateConstValue> aggregate_val;
};

/// Canonical mangled formatter for an `AggregateConstValue` (deterministic, no parentheses).
[[nodiscard]] std::string FormatAggregateMangled(const AggregateConstValue& val);

/// Canonical mangled name formatter for parameterized class specializations (shared by elab/lower).
[[nodiscard]] std::string FormatClassSpecMangledName(std::string_view base_name,
                                                     const std::vector<ClassSpecArg>& args);

/// Parameterized class specialization discovered during elaboration.
struct ClassSpecialization {
  /// Mangled name.
  std::string mangled_name;
  /// Base class name.
  std::string base_class_name;
  /// Argument list.
  std::vector<ClassSpecArg> args;
  /// Canonical 128-bit BLAKE3 class specialization GUID.
  StableHash128 class_guid{};
};

/// Concrete variable or net declared inside an elaborated scope.
struct ElaboratedSignal {
  /// Identifier name.
  std::string name;
  /// Port direction (`input`, `output`, `inout`, `ref`).
  PortDir port_dir = PortDir::kNone;
  /// Associated data type.
  ResolvedType type;
  /// Unpacked array range dimensions.
  std::vector<ResolvedUnpackedDim> unpacked_dims;
  const Expr* init_expr = nullptr;  ///< Non-owning pointer into `CompilationUnit` AST.
  /// True when declared `static`.
  bool is_static = false;
  bool is_untyped = false;                         ///< True for untyped `checker` formal ports.
  std::shared_ptr<const GenerateContext> gen_ctx;  ///< Non-null inside `generate` blocks.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Metadata for an elaborated module or interface instance array (`my_if #(.W(8)) ifs[4](clk);`).
struct InstanceArrayInfo {
  /// Base class identifier name.
  std::string base_name;
  /// Left bound of the dimension range.
  int32_t left = 0;
  /// Right bound of the dimension range.
  int32_t right = 0;
  /// True for an `interface`; false for a `module`.
  bool is_interface = false;
  std::vector<std::string> elem_inst_names;  ///< Elaborated child `inst_name`s in `[left..right]`.
};

/// Evaluated `defparam` hierarchical override collected inside a `CanonicalInstanceBody`
/// (IEEE 1800-2023 §23.10.1).
struct CanonicalDefparam {
  std::string target_path;  ///< Raw hierarchical path from AST (e.g. `"u_sub.W"`, `"top.u_sub.W"`).
  std::string gen_prefix;   ///< Enclosing generate block prefix (empty at module scope).
  /// Associated value payload.
  ConstValue value;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Unrolled child instantiation specification cached inside a `CanonicalInstanceBody`.
struct CanonicalChildSpec {
  /// Child mod.
  const ModuleDecl* child_mod = nullptr;
  std::string inst_name;  ///< Module-relative name (e.g. `"u_sub"`, `"g[0].u_sub"`, `"a[2]"`).
  /// Inst ast.
  const ModuleInstDecl* inst_ast = nullptr;
  /// Gen ctx.
  std::shared_ptr<const GenerateContext> gen_ctx;
  /// Array elem index.
  std::optional<int32_t> array_elem_index;
  /// Array total elems.
  uint32_t array_total_elems = 0;
  /// Overrides.
  std::unordered_map<std::string, ConstValue> overrides;
  /// Array overrides.
  std::unordered_map<std::string, std::vector<ConstValue>> array_overrides;
  /// Aggregate overrides.
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_overrides;
  /// Type overrides.
  std::unordered_map<std::string, ResolvedType> type_overrides;
};

/// Evaluated `bind` directive captured inside an active module/generate scope (IEEE 1800-2023
/// §23.11).
struct ActiveBind {
  /// Non-owning pointer to the originating AST declaration.
  const BindDecl* decl = nullptr;
  /// Gen prefix.
  std::string gen_prefix;
  /// Resolved target.
  std::string resolved_target;
  /// Resolved instances.
  std::vector<std::string> resolved_instances;
  /// Bind params.
  std::unordered_map<std::string, ConstValue> bind_params;
  /// Bind array params captured from enclosing module and generate scopes.
  std::unordered_map<std::string, std::vector<ConstValue>> bind_array_params;
  /// Bind aggregate params captured from enclosing module and generate scopes.
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> bind_aggregate_params;
  /// Resolved parameter types captured from enclosing module and generate scopes.
  std::unordered_map<std::string, ResolvedType> bind_param_types;
};

/// Resolved port connection metadata on an elaborated child instance (IEEE 1800-2023 §23.3).
struct ElaboratedPortBinding {
  /// Port name.
  std::string port_name;
  /// Port direction (`input`, `output`, `inout`, `ref`).
  PortDir port_dir = PortDir::kNone;
  /// Parent signal name.
  std::string parent_signal_name;
  /// Flag indicating whether is collapsed inout.
  bool is_collapsed_inout = false;
  /// Flag indicating whether is ref alias.
  bool is_ref_alias = false;
  /// Flag indicating whether is implicit.
  bool is_implicit = false;
  /// Flag indicating whether is array scalar fanout.
  bool is_array_scalar_fanout = false;
  /// Array slice lsb.
  std::optional<uint32_t> array_slice_lsb;
  /// Array slice width.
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
  /// Low.
  int64_t low = 0;
  /// High.
  int64_t high = 0;
  /// Flag indicating whether is range.
  bool is_range = false;
  /// Flag indicating whether is open low.
  bool is_open_low = false;
  /// Flag indicating whether is open high.
  bool is_open_high = false;
  /// True when declared `const`.
  bool is_const = false;
  /// Low expr.
  const Expr* low_expr = nullptr;
  /// High expr.
  const Expr* high_expr = nullptr;
};

/// Semantically bound single step of a coverpoint transition sequence (IEEE 1800-2023 §19.5.2).
struct BoundTransStep {
  /// Values.
  std::vector<BoundBinRange> values;
  /// Repeat kind.
  TransRepeatKind repeat_kind = TransRepeatKind::kNone;
  /// Min repeat.
  uint32_t min_repeat = 1;
  /// Max repeat.
  uint32_t max_repeat = 1;
  /// Flag indicating whether is const repeat.
  bool is_const_repeat = true;
};

/// Semantically bound and validated IEEE 1800-2023 §19.5.2 coverpoint transition bin.
struct BoundTransitionBin {
  /// Covergroup name.
  std::string covergroup_name;
  /// Coverpoint name.
  std::string coverpoint_name;
  /// Bin name.
  std::string bin_name;
  /// Bin kind.
  uint8_t bin_kind = 6;
  /// Flag indicating whether is wildcard.
  bool is_wildcard = false;
  /// Fixed array size.
  std::optional<uint32_t> fixed_array_size;
  /// Sequences.
  std::vector<std::vector<BoundTransStep>> sequences;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Semantically validated IEEE 1800-2023 §31 system timing check metadata preserved during
/// elaboration, covering §31.4 notifier registers and §31.9 negative timing-check delayed signals.
struct ElaboratedTimingCheck {
  /// Discriminator kind tag.
  TimingCheckKind kind = TimingCheckKind::kSetup;
  /// Reference signal.
  std::string reference_signal;
  /// Data signal.
  std::string data_signal;
  /// Limit1.
  std::optional<double> limit1;
  /// Limit2.
  std::optional<double> limit2;
  /// Flag indicating whether has negative limit.
  bool has_negative_limit = false;
  /// Notifier.
  std::string notifier;
  /// Notifier valid.
  bool notifier_valid = false;
  /// Timestamp condition.
  std::string timestamp_condition;
  /// Timecheck condition.
  std::string timecheck_condition;
  /// Delayed reference.
  std::string delayed_reference;
  /// Delayed data.
  std::string delayed_data;
  /// Flag indicating whether has delayed signals.
  bool has_delayed_signals = false;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Shared immutable compilation-unit (`$unit`) compile-time symbol tables referenced by
/// `CanonicalInstanceBody` via `std::shared_ptr<const UnitScopeTables>` so `-mfcu` / `-sfcu`
/// unit-level symbols are never copied into every module body or instance.
struct UnitScopeTables {
  /// Unit-level scalar parameter/localparam map.
  std::unordered_map<std::string, ConstValue> params;
  /// Unit-level unpacked-array parameter map.
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  /// Unit-level aggregate constant parameter map.
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_params;
  /// Unit-level parameter resolved types.
  std::unordered_map<std::string, ResolvedType> param_types;
  /// Unit-level typedef map.
  std::unordered_map<std::string, ResolvedType> typedefs;
  /// Unit-level enum constant map.
  std::unordered_map<std::string, Logic4> enum_constants;
};

/// Immutable Flyweight holding module-local elaborated metadata shared across
/// identically parameterized instantiations of the same `ModuleDecl`.
struct CanonicalInstanceBody {
  /// Instantiated module, interface, or checker name.
  std::string module_name;
  /// Library name.
  std::string library_name = "work";
  /// Flag indicating whether is cell.
  bool is_cell = false;
  /// True for an `interface`; false for a `module`.
  bool is_interface = false;
  /// True for a `program` design element.
  bool is_program = false;
  /// True for a `checker` design element.
  bool is_checker = false;
  /// Timescale.
  std::optional<Timescale> timescale;
  /// Non-owning pointer to the originating AST declaration.
  const ModuleDecl* decl = nullptr;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Shared immutable `$unit` scope inherited by this module's compilation unit.
  std::shared_ptr<const UnitScopeTables> unit_scope;

  /// Parameter list or map.
  std::unordered_map<std::string, ConstValue> params;
  /// Array params.
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  /// Aggregate params.
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_params;
  /// Param types.
  std::unordered_map<std::string, ResolvedType> param_types;
  /// Typedefs.
  std::unordered_map<std::string, ResolvedType> typedefs;
  /// Enum constants.
  std::unordered_map<std::string, Logic4> enum_constants;

  /// Port declarations.
  std::vector<ElaboratedSignal> ports;
  /// Signal declarations or references.
  std::vector<ElaboratedSignal> signals;
  /// Assigns.
  std::vector<const ContinuousAssignDecl*> assigns;
  /// Assign gen ctxs.
  std::vector<std::shared_ptr<const GenerateContext>> assign_gen_ctxs;
  /// Aliases.
  std::vector<const AliasDecl*> aliases;
  /// Alias gen ctxs.
  std::vector<std::shared_ptr<const GenerateContext>> alias_gen_ctxs;
  /// Default disable iff.
  const DefaultDisableIffDecl* default_disable_iff = nullptr;
  /// Processes.
  std::vector<const ProcessDecl*> processes;
  /// Process gen ctxs.
  std::vector<std::shared_ptr<const GenerateContext>> process_gen_ctxs;
  /// Gates.
  std::vector<const GateInstDecl*> gates;
  /// Gate gen ctxs.
  std::vector<std::shared_ptr<const GenerateContext>> gate_gen_ctxs;
  /// Subprograms.
  std::vector<const SubprogramDecl*> subprograms;
  /// Subprogram gen ctxs.
  std::vector<std::shared_ptr<const GenerateContext>> subprogram_gen_ctxs;
  /// Dpi decls.
  std::vector<const DpiImportDecl*> dpi_decls;
  /// Modports.
  std::vector<const ModportDecl*> modports;
  /// Clockings.
  std::vector<const ClockingDecl*> clockings;
  /// Binds.
  std::vector<const BindDecl*> binds;
  /// Active binds.
  std::vector<ActiveBind> active_binds;
  /// Instance arrays.
  std::vector<InstanceArrayInfo> instance_arrays;
  /// Classes.
  std::vector<const ClassDecl*> classes;
  /// Out of block constraints.
  std::vector<const ConstraintDecl*> out_of_block_constraints;
  /// Covergroups.
  std::vector<const CovergroupDecl*> covergroups;
  /// Bound transition bins.
  std::vector<BoundTransitionBin> bound_transition_bins;
  /// Sva decls.
  std::vector<const SvaNamedDecl*> sva_decls;
  /// Generate contexts aligned with `sva_decls`.
  std::vector<std::shared_ptr<const GenerateContext>> sva_decl_gen_ctxs;
  /// Concurrent asserts.
  std::vector<const ConcurrentAssertDecl*> concurrent_asserts;
  /// Concurrent assert gen ctxs.
  std::vector<std::shared_ptr<GenerateContext>> concurrent_assert_gen_ctxs;
  /// Specify blocks.
  std::vector<const SpecifyBlockDecl*> specify_blocks;
  /// Timing checks.
  std::vector<ElaboratedTimingCheck> timing_checks;

  /// Unrolled child instantiation specifications (generate blocks & instance arrays expanded).
  std::vector<CanonicalChildSpec> child_specs;
  /// Evaluated `defparam` overrides declared in this module body (including active generate
  /// blocks).
  std::vector<CanonicalDefparam> defparams;
};

/// Type alias `CanonicalBody`.
using CanonicalBody = CanonicalInstanceBody;

/// Deterministic Flyweight lookup key for a canonical elaborated module/interface body.
struct BodyCacheKey {
  /// Non-owning pointer to the originating AST declaration.
  const ModuleDecl* decl = nullptr;
  /// Timescale.
  Timescale timescale{};
  /// Parameter list or map.
  std::vector<std::pair<std::string, ConstValue>> params;
  /// Type params.
  std::vector<std::pair<std::string, ResolvedType>> type_params;
  /// Array params.
  std::vector<std::pair<std::string, std::vector<ConstValue>>> array_params;
  /// Aggregate params.
  std::vector<std::pair<std::string, std::shared_ptr<const AggregateConstValue>>> aggregate_params;
  /// Hash.
  size_t hash = 0;

  /// Make.
  [[nodiscard]] static BodyCacheKey Make(
      const ModuleDecl* decl, Timescale timescale,
      const std::unordered_map<std::string, ConstValue>& overrides,
      const std::unordered_map<std::string, ResolvedType>* type_overrides = nullptr,
      const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides = nullptr,
      const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
          aggregate_overrides = nullptr);

  /// Equality comparison operator.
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

  /// Size.
  [[nodiscard]] size_t Size() const noexcept { return entries_.size(); }
  /// Hits.
  [[nodiscard]] size_t Hits() const noexcept { return hits_; }
  /// Misses.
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
struct PersistedSemaPartition;
class ISemaPartitionStore;

/// Cached elaborated sub-hierarchy partition entry with structural dependency fingerprint
/// and optional AST lifetime owner so unchanged RTL sub-hierarchies can be reused soundly
/// across testbench edits without dangling AST pointers.
struct CachedPartitionEntry {
  /// Full hierarchical instance path.
  std::string full_path;
  /// Instantiated module, interface, or checker name.
  std::string module_name;
  /// Library name.
  std::string library_name = "work";
  /// Partition fingerprint (low 64 bits of subtree digest for legacy callers).
  uint64_t partition_fingerprint = 0;
  /// Content-addressed 256-bit BLAKE3 body-level partition key (stable across child body edits).
  Digest256 partition_key{};
  /// 128-bit BLAKE3 digest of this module's own AST and compilation-unit scope.
  StableHash128 own_body_hash{};
  /// 128-bit BLAKE3 digest of resolved parameter/type/array/aggregate overrides and timescale.
  StableHash128 param_env_hash{};
  /// 128-bit BLAKE3 digest of `.svbmi` interface hashes for reachable child modules and packages.
  StableHash128 dep_interface_hash{};
  /// 128-bit BLAKE3 digest covering this module and all descendant module bodies.
  StableHash128 subtree_hash{};
  /// True when elaborating this body consulted hierarchical type/signal lookup (`$bits(u.x)`).
  bool used_hier_lookup = false;
  /// True when this body contains `defparam` overrides.
  bool has_defparams = false;
  /// Cached canonical module body for `.svbmi` body-level early-cutoff reuse.
  std::shared_ptr<const CanonicalInstanceBody> canonical_body;
  /// Subtree.
  std::shared_ptr<const ElaboratedInstance> subtree;
  /// Optional AST-pointer-free persisted snapshot for cross-process serialization and rebinding.
  std::shared_ptr<const PersistedSemaPartition> persisted;
  /// Ast owner.
  std::shared_ptr<const void> ast_owner;
  /// Generation.
  uint64_t generation = 0;
};

/// Persistent cross-run two-level partitioned incremental elaboration cache.
///
/// Supports two levels of reuse backed by an optional out-of-crate `ISemaPartitionStore`:
///   1. Full subtree reuse when `subtree_hash` matches (O(1) subtree reuse).
///   2. Body-level `.svbmi` early-cutoff reuse when `partition_key` matches and the body
///      did not depend on child internals, skipping `ElaborateCanonicalBody` and recursing
///      only into changed children.
class PartitionedElabCache {
 public:
  /// Attaches an optional persistent backing store (non-owning).
  void SetBackingStore(ISemaPartitionStore* store) noexcept { backing_store_ = store; }

  /// Returns the currently attached backing store, or `nullptr` if memory-only.
  [[nodiscard]] ISemaPartitionStore* BackingStore() const noexcept { return backing_store_; }

  /// Pure read-only lookup for an entry at `full_path`.
  [[nodiscard]] const CachedPartitionEntry* Find(std::string_view full_path) const noexcept;

  /// Pure read-only lookup for an entry by its 256-bit `partition_key`.
  [[nodiscard]] const CachedPartitionEntry* FindByKey(
      const Digest256& partition_key) const noexcept;

  /// Looks up a partition matching `(full_path, module_name, library_name, fingerprint)` and
  /// updates `Hits()` / `Misses()` / `Invalidations()` telemetry.
  [[nodiscard]] const CachedPartitionEntry* Lookup(
      std::string_view full_path, std::string_view module_name, std::string_view library_name,
      uint64_t fingerprint, const ModuleDecl* current_decl, bool& out_was_invalidation) noexcept;

  /// Inserts or replaces the cached elaborated sub-hierarchy for `entry.full_path` (and indexes
  /// by `entry.partition_key` when non-zero).
  void Store(CachedPartitionEntry entry);

  /// Explicitly invalidates `full_path` and any cached descendants under `full_path.*`.
  size_t InvalidateSubtree(std::string_view full_path);

  /// Clears all cached partitions and resets telemetry counters.
  void Clear() noexcept;

  /// Returns all entries indexed by `full_path`.
  [[nodiscard]] const std::unordered_map<std::string, CachedPartitionEntry>& Entries()
      const noexcept {
    return entries_;
  }

  /// Records a full subtree cache hit.
  void RecordSubtreeHit() noexcept { ++hits_; }
  /// Records a body-level `.svbmi` early-cutoff cache hit.
  void RecordBodyHit() noexcept { ++body_hits_; }
  /// Records a backing-store disk hydration hit.
  void RecordDiskHit() noexcept { ++disk_hits_; }
  /// Records a partition cache miss (and optional invalidation).
  void RecordMiss(bool was_invalidation) noexcept {
    ++misses_;
    if (was_invalidation) {
      ++invalidations_;
    }
  }

  /// Size.
  [[nodiscard]] size_t Size() const noexcept { return entries_.size(); }
  /// Full subtree cache hits.
  [[nodiscard]] size_t Hits() const noexcept { return hits_; }
  /// Body-level `.svbmi` early-cutoff cache hits.
  [[nodiscard]] size_t BodyHits() const noexcept { return body_hits_; }
  /// Disk backing-store hydration hits.
  [[nodiscard]] size_t DiskHits() const noexcept { return disk_hits_; }
  /// Misses.
  [[nodiscard]] size_t Misses() const noexcept { return misses_; }
  /// Invalidations.
  [[nodiscard]] size_t Invalidations() const noexcept { return invalidations_; }
  /// Reset stats.
  void ResetStats() noexcept {
    hits_ = 0;
    body_hits_ = 0;
    disk_hits_ = 0;
    misses_ = 0;
    invalidations_ = 0;
  }

 private:
  ISemaPartitionStore* backing_store_ = nullptr;
  std::unordered_map<std::string, CachedPartitionEntry> entries_;
  std::unordered_map<Digest256, std::string> key_to_path_;
  size_t hits_ = 0;
  size_t body_hits_ = 0;
  size_t disk_hits_ = 0;
  size_t misses_ = 0;
  size_t invalidations_ = 0;
  uint64_t next_generation_ = 1;
};

/// Concrete elaborated module or interface instance node.
///
/// Stores only per-instance hierarchy metadata (`inst_name`, `full_path`, `port_bindings`,
/// `children`, `inst_ast`, `gen_ctx`, and `canonical_body`). Immutable module-local symbol
/// tables and elaborated items live on the shared Flyweight `CanonicalInstanceBody` (`Body()`).
struct ElaboratedInstance {
  /// Local instance identifier name.
  std::string inst_name;
  std::string full_path;  ///< Dot-separated hierarchical path (e.g. `"top.u_mid.u_leaf"`).
  /// Instantiated module, interface, or checker name.
  std::string module_name;
  /// Library name.
  std::string library_name = "work";
  /// Flag indicating whether is cell.
  bool is_cell = false;
  /// True for an `interface`; false for a `module`.
  bool is_interface = false;
  /// True for a `program` design element.
  bool is_program = false;
  /// True for a `checker` design element.
  bool is_checker = false;
  /// True when elaborated from a `bind` directive.
  bool is_bind = false;
  /// Timescale.
  std::optional<Timescale> timescale;
  const ModuleDecl* decl = nullptr;  ///< Non-owning pointer into `CompilationUnit`.

  /// Port bindings connecting this instance's ports to its parent scope.
  std::vector<ElaboratedPortBinding> port_bindings;
  /// Child instances (including `generate` unrolled, instance-array, and `bind` instances).
  std::vector<ElaboratedInstance> children;
  /// Port connections binding this instance's ports to its parent scope (`nullptr` for top).
  const ModuleInstDecl* inst_ast = nullptr;
  /// Element index when this instance was expanded from a module/interface instance array.
  std::optional<int32_t> array_elem_index;
  /// Array total elems.
  uint32_t array_total_elems = 0;
  /// Generate block context in the parent scope where this instance was elaborated.
  std::shared_ptr<const GenerateContext> gen_ctx;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Shared immutable Flyweight body for identically parameterized instances.
  std::shared_ptr<const CanonicalInstanceBody> canonical_body;

  /// Returns the shared immutable `CanonicalInstanceBody` (or an empty sentinel when unset).
  [[nodiscard]] const CanonicalInstanceBody& Body() const noexcept {
    static const CanonicalInstanceBody kEmpty;
    return canonical_body != nullptr ? *canonical_body : kEmpty;
  }

  /// Returns the inherited compilation-unit (`$unit`) symbol tables, if any.
  [[nodiscard]] const UnitScopeTables* UnitScope() const noexcept {
    return Body().unit_scope.get();
  }

  /// Module-local scalar parameter map (use `FindParam` to include inherited `$unit` params).
  [[nodiscard]] const std::unordered_map<std::string, ConstValue>& Params() const noexcept {
    return Body().params;
  }
  /// Module-local array parameter map (use `FindArrayParam` to include inherited `$unit` params).
  [[nodiscard]] const std::unordered_map<std::string, std::vector<ConstValue>>& ArrayParams()
      const noexcept {
    return Body().array_params;
  }
  /// Module-local aggregate parameter map (use `FindAggregateParam` for `$unit` fallback).
  [[nodiscard]] const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>&
  AggregateParams() const noexcept {
    return Body().aggregate_params;
  }
  /// Module-local parameter type map (use `FindParamType` for `$unit` fallback).
  [[nodiscard]] const std::unordered_map<std::string, ResolvedType>& ParamTypes() const noexcept {
    return Body().param_types;
  }
  /// Module-local typedef map (use `FindTypedef` for `$unit` fallback).
  [[nodiscard]] const std::unordered_map<std::string, ResolvedType>& Typedefs() const noexcept {
    return Body().typedefs;
  }
  /// Module-local enum constant map (use `FindEnumConstant` for `$unit` fallback).
  [[nodiscard]] const std::unordered_map<std::string, Logic4>& EnumConstants() const noexcept {
    return Body().enum_constants;
  }

  /// Looks up a scalar parameter in module-local scope, falling back to `$unit`.
  [[nodiscard]] const ConstValue* FindParam(const std::string& name) const noexcept {
    const auto& b = Body();
    if (const auto it = b.params.find(name); it != b.params.end()) {
      return &it->second;
    }
    if (b.unit_scope != nullptr) {
      if (const auto it = b.unit_scope->params.find(name); it != b.unit_scope->params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  /// Looks up an unpacked-array parameter in module-local scope, falling back to `$unit`.
  [[nodiscard]] const std::vector<ConstValue>* FindArrayParam(
      const std::string& name) const noexcept {
    const auto& b = Body();
    if (const auto it = b.array_params.find(name); it != b.array_params.end()) {
      return &it->second;
    }
    if (b.unit_scope != nullptr) {
      if (const auto it = b.unit_scope->array_params.find(name);
          it != b.unit_scope->array_params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  /// Looks up an aggregate parameter in module-local scope, falling back to `$unit`.
  [[nodiscard]] const std::shared_ptr<const AggregateConstValue>* FindAggregateParam(
      const std::string& name) const noexcept {
    const auto& b = Body();
    if (const auto it = b.aggregate_params.find(name); it != b.aggregate_params.end()) {
      return &it->second;
    }
    if (b.unit_scope != nullptr) {
      if (const auto it = b.unit_scope->aggregate_params.find(name);
          it != b.unit_scope->aggregate_params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  /// Looks up a parameter's resolved type in module-local scope, falling back to `$unit`.
  [[nodiscard]] const ResolvedType* FindParamType(const std::string& name) const noexcept {
    const auto& b = Body();
    if (const auto it = b.param_types.find(name); it != b.param_types.end()) {
      return &it->second;
    }
    if (b.unit_scope != nullptr) {
      if (const auto it = b.unit_scope->param_types.find(name);
          it != b.unit_scope->param_types.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  /// Looks up a typedef in module-local scope, falling back to `$unit`.
  [[nodiscard]] const ResolvedType* FindTypedef(const std::string& name) const noexcept {
    const auto& b = Body();
    if (const auto it = b.typedefs.find(name); it != b.typedefs.end()) {
      return &it->second;
    }
    if (b.unit_scope != nullptr) {
      if (const auto it = b.unit_scope->typedefs.find(name); it != b.unit_scope->typedefs.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  /// Looks up an enum constant in module-local scope, falling back to `$unit`.
  [[nodiscard]] const Logic4* FindEnumConstant(const std::string& name) const noexcept {
    const auto& b = Body();
    if (const auto it = b.enum_constants.find(name); it != b.enum_constants.end()) {
      return &it->second;
    }
    if (b.unit_scope != nullptr) {
      if (const auto it = b.unit_scope->enum_constants.find(name);
          it != b.unit_scope->enum_constants.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }

  /// Port declarations on the shared canonical body.
  [[nodiscard]] const std::vector<ElaboratedSignal>& Ports() const noexcept { return Body().ports; }
  /// Signal declarations on the shared canonical body.
  [[nodiscard]] const std::vector<ElaboratedSignal>& Signals() const noexcept {
    return Body().signals;
  }
  /// Continuous assignments on the shared canonical body.
  [[nodiscard]] const std::vector<const ContinuousAssignDecl*>& Assigns() const noexcept {
    return Body().assigns;
  }
  /// Generate contexts aligned with `Assigns()`.
  [[nodiscard]] const std::vector<std::shared_ptr<const GenerateContext>>& AssignGenCtxs()
      const noexcept {
    return Body().assign_gen_ctxs;
  }
  /// Net alias declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const AliasDecl*>& Aliases() const noexcept {
    return Body().aliases;
  }
  /// Generate contexts aligned with `Aliases()`.
  [[nodiscard]] const std::vector<std::shared_ptr<const GenerateContext>>& AliasGenCtxs()
      const noexcept {
    return Body().alias_gen_ctxs;
  }
  /// Default `disable iff` declaration on the shared canonical body.
  [[nodiscard]] const DefaultDisableIffDecl* DefaultDisableIff() const noexcept {
    return Body().default_disable_iff;
  }
  /// Procedural processes on the shared canonical body.
  [[nodiscard]] const std::vector<const ProcessDecl*>& Processes() const noexcept {
    return Body().processes;
  }
  /// Generate contexts aligned with `Processes()`.
  [[nodiscard]] const std::vector<std::shared_ptr<const GenerateContext>>& ProcessGenCtxs()
      const noexcept {
    return Body().process_gen_ctxs;
  }
  /// Gate primitive instances on the shared canonical body.
  [[nodiscard]] const std::vector<const GateInstDecl*>& Gates() const noexcept {
    return Body().gates;
  }
  /// Generate contexts aligned with `Gates()`.
  [[nodiscard]] const std::vector<std::shared_ptr<const GenerateContext>>& GateGenCtxs()
      const noexcept {
    return Body().gate_gen_ctxs;
  }
  /// Subprogram declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const SubprogramDecl*>& Subprograms() const noexcept {
    return Body().subprograms;
  }
  /// Generate contexts aligned with `Subprograms()`.
  [[nodiscard]] const std::vector<std::shared_ptr<const GenerateContext>>& SubprogramGenCtxs()
      const noexcept {
    return Body().subprogram_gen_ctxs;
  }
  /// DPI import declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const DpiImportDecl*>& DpiDecls() const noexcept {
    return Body().dpi_decls;
  }
  /// Interface modport declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const ModportDecl*>& Modports() const noexcept {
    return Body().modports;
  }
  /// Clocking block declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const ClockingDecl*>& Clockings() const noexcept {
    return Body().clockings;
  }
  /// Raw `bind` directives on the shared canonical body.
  [[nodiscard]] const std::vector<const BindDecl*>& Binds() const noexcept { return Body().binds; }
  /// Active generate-evaluated `bind` directives on the shared canonical body.
  [[nodiscard]] const std::vector<ActiveBind>& ActiveBinds() const noexcept {
    return Body().active_binds;
  }
  /// Instance array descriptors on the shared canonical body.
  [[nodiscard]] const std::vector<InstanceArrayInfo>& InstanceArrays() const noexcept {
    return Body().instance_arrays;
  }
  /// Class declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const ClassDecl*>& Classes() const noexcept {
    return Body().classes;
  }
  /// Out-of-block constraint declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const ConstraintDecl*>& OutOfBlockConstraints() const noexcept {
    return Body().out_of_block_constraints;
  }
  /// Covergroup declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const CovergroupDecl*>& Covergroups() const noexcept {
    return Body().covergroups;
  }
  /// Semantically bound covergroup transition bins on the shared canonical body.
  [[nodiscard]] const std::vector<BoundTransitionBin>& BoundTransitionBins() const noexcept {
    return Body().bound_transition_bins;
  }
  /// Named SVA sequence/property declarations on the shared canonical body.
  [[nodiscard]] const std::vector<const SvaNamedDecl*>& SvaDecls() const noexcept {
    return Body().sva_decls;
  }
  /// Generate contexts aligned with `SvaDecls()`.
  [[nodiscard]] const std::vector<std::shared_ptr<const GenerateContext>>& SvaDeclGenCtxs()
      const noexcept {
    return Body().sva_decl_gen_ctxs;
  }
  /// Concurrent assertion/assumption/cover directives on the shared canonical body.
  [[nodiscard]] const std::vector<const ConcurrentAssertDecl*>& ConcurrentAsserts() const noexcept {
    return Body().concurrent_asserts;
  }
  /// Generate contexts aligned with `ConcurrentAsserts()`.
  [[nodiscard]] const std::vector<std::shared_ptr<GenerateContext>>& ConcurrentAssertGenCtxs()
      const noexcept {
    return Body().concurrent_assert_gen_ctxs;
  }
  /// Validated specify timing checks on the shared canonical body.
  [[nodiscard]] const std::vector<ElaboratedTimingCheck>& TimingChecks() const noexcept {
    return Body().timing_checks;
  }
};

/// Top-level elaboration options (mirrors CLI `--top`, `--config`, and `-G NAME=VAL`).
struct ElaborateOptions {
  /// Optional single explicit top module (legacy alias merged before `top_modules`).
  std::optional<std::string> top_module;
  /// Explicit top module(s) to elaborate as sibling roots (supports `<lib>.<module>`).
  std::vector<std::string> top_modules;
  std::optional<std::string> config_name;  ///< Optional Clause 33 `config` declaration name.
  /// Param overrides.
  std::unordered_map<std::string, std::string> param_overrides;
  /// Max hierarchy depth.
  uint32_t max_hierarchy_depth = 64;
  /// Max generate iters.
  uint32_t max_generate_iters = 65536;
  /// Maximum statement steps executed per constant function evaluation.
  uint32_t max_const_func_steps = 1048576;
  /// Maximum nested call depth for constant function evaluation.
  uint32_t max_const_func_depth = 32;
  /// Relax strict IEEE checks for legacy syntax compatibility mode.
  bool vcs_compat = false;
  bool allow_no_modules = false;  ///< Permit module-less $unit (package/class/directive check).
  const SourceManager* sources = nullptr;  ///< Optional source table for span/macro enrichment.
  DiagnosticBag* diagnostics = nullptr;    ///< Optional multi-diagnostic collector.
  PartitionedElabCache* partition_cache =
      nullptr;  ///< Optional persistent cross-run sub-hierarchy cache.
  ISemaPartitionStore* backing_store =
      nullptr;  ///< Optional persistent disk/CAS backing store for semantic partitions.
  bool thin_elab =
      false;  ///< Skip AST pointer rebinding on cached partitions and allow external `.svbmi` deps.
  /// Optional map of external module/interface `.svbmi` hashes (`module_name -> StableHash128`).
  const std::unordered_map<std::string, StableHash128>* external_module_bmi_hashes = nullptr;
  /// Optional map of external package `.svbmi` hashes (`package_name -> StableHash128`).
  const std::unordered_map<std::string, StableHash128>* external_package_bmi_hashes = nullptr;
  std::shared_ptr<const void> ast_owner;  ///< Optional lifetime pin for `unit` AST when caching.
};

/// Result of elaborating a `CompilationUnit` from its top module(s).
struct ElaboratedDesign {
  /// Timescale.
  Timescale timescale{};
  /// Global minimum time precision exponent across all elaborated instances and `$unit`
  /// specifications (e.g., `-15` for `1fs`, `-13` for `100fs`, `-12` for `1ps`, `-9` for `1ns`).
  std::optional<int32_t> global_time_precision;
  /// Roots.
  std::vector<ElaboratedInstance> roots;
  /// Packages.
  std::unordered_map<std::string, const PackageDecl*> packages;
  /// Package params.
  std::unordered_map<std::string, std::unordered_map<std::string, ConstValue>> package_params;
  /// Package parameter resolved types.
  std::unordered_map<std::string, std::unordered_map<std::string, ResolvedType>>
      package_param_types;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>>
      /// Package aggregate params.
      package_aggregate_params;
  /// Package enums.
  std::unordered_map<std::string, std::unordered_map<std::string, Logic4>> package_enums;
  /// Package typedefs.
  std::unordered_map<std::string, std::unordered_map<std::string, ResolvedType>> package_typedefs;
  /// Module decls.
  std::unordered_map<std::string, const ModuleDecl*> module_decls;
  /// Unit classes.
  std::unordered_map<std::string, const ClassDecl*> unit_classes;
  /// Unit constraints.
  std::vector<const ConstraintDecl*> unit_constraints;
  /// Unit covergroups.
  std::unordered_map<std::string, const CovergroupDecl*> unit_covergroups;
  /// Unit bound transition bins.
  std::vector<BoundTransitionBin> unit_bound_transition_bins;
  /// Unit subprograms.
  std::unordered_map<std::string, const SubprogramDecl*> unit_subprograms;
  /// Unit dpi decls.
  std::unordered_map<std::string, const DpiImportDecl*> unit_dpi_decls;
  /// Unit enums.
  std::unordered_map<std::string, Logic4> unit_enums;
  /// Shared immutable global `$unit` scope tables (params, typedefs, enums, etc.).
  std::shared_ptr<const UnitScopeTables> unit_scope;
  /// Unit binds.
  std::vector<const BindDecl*> unit_binds;
  /// Unit imports.
  std::vector<ImportDecl> unit_imports;
  /// Class specializations.
  std::unordered_map<std::string, ClassSpecialization> class_specializations;

  /// Flyweight canonical module-body cache telemetry.
  size_t canonical_body_hits = 0;
  /// Canonical body misses.
  size_t canonical_body_misses = 0;

  /// Partitioned incremental elaboration cache telemetry & retained AST lifetime handles.
  size_t partition_cache_hits = 0;
  /// Body-level `.svbmi` early-cutoff partition cache hits.
  size_t partition_body_hits = 0;
  /// Persistent backing-store disk hydration hits.
  size_t partition_disk_hits = 0;
  /// Partition cache misses.
  size_t partition_cache_misses = 0;
  /// Partition cache invalidations.
  size_t partition_cache_invalidations = 0;
  /// Retained ast owners.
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
