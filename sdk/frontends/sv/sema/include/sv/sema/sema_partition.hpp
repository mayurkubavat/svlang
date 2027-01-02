/// @file
/// @brief AST-Pointer-Free Persisted Semantic Partition, AST Ordinal Rebinder & Backing Store API.
///
/// Captures elaborated module/sub-hierarchy semantic results (`CanonicalInstanceBody` and
/// optional `ElaboratedInstance` subtree) into a pure, self-contained, AST-pointer-free
/// `PersistedSemaPartition` suitable for binary serialization in `.svdb` v3
/// (`SectionKind::kSemaPartition = 11`).
///
/// When reloaded into a new compilation session, `RebindPartitionAstPointers` deterministically
/// reattaches live AST pointers from the newly parsed `ModuleDecl` using structural
/// `(item_idx, gen_branch_path...)` paths (`AstOrdinalTable`), failing closed (`false`) on any
/// out-of-bounds index or AST node kind mismatch.
///
/// `ISemaPartitionStore` defines the abstract persistence interface implemented out-of-crate
/// by `sv::db::SemaPartitionCasStore` so `sv::sema` remains strictly acyclic with `sv::db`.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/hash.hpp"
#include "sv/base/logic4.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/elab_const_value.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/source.hpp"

namespace sv::sema {

/// Current binary/logical schema version for `PersistedSemaPartition`.
inline constexpr uint32_t kSemaPartitionFormatVersion = 1u;

/// Default compiler ABI tag baked into semantic partition keys to invalidate stale entries.
inline constexpr std::string_view kDefaultSemaPartitionAbiTag = "svlang-sdk-0.11.0-sema1";

/// Sentinel index representing an absent optional table entry or ordinal.
inline constexpr uint32_t kInvalidPartitionIndex = 0xffffffffu;

/// Partition flag: `instance_nodes` contains a full elaborated subtree snapshot.
inline constexpr uint32_t kSemaPartitionFlagHasSubtree = 1u << 0u;

/// Partition flag: elaborating the root body consulted hierarchical lookup (`$bits(u.x)`).
inline constexpr uint32_t kSemaPartitionFlagUsedHierLookup = 1u << 1u;

/// Partition flag: partition was captured or materialized in Thin-Elab mode.
inline constexpr uint32_t kSemaPartitionFlagThinElab = 1u << 2u;

/// Partition flag: root body declares one or more `defparam` overrides.
inline constexpr uint32_t kSemaPartitionFlagHasDefparams = 1u << 3u;

/// Bitmask of all known `kSemaPartitionFlag*` bits (unknown bits are rejected on decode).
inline constexpr uint32_t kAllKnownSemaPartitionFlags =
    kSemaPartitionFlagHasSubtree | kSemaPartitionFlagUsedHierLookup | kSemaPartitionFlagThinElab |
    kSemaPartitionFlagHasDefparams;

/// Maximum instance hierarchy depth permitted during partition materialization and AST rebinding.
inline constexpr uint32_t kMaxSemaPartitionDepth = 256u;

/// Structural navigation step kind when addressing an AST node inside `ModuleDecl::items`.
enum class AstPathStepKind : uint8_t {
  /// Direct index into `ModuleDecl::items` (must be the first step of a non-empty path).
  kModuleItem = 0,
  /// Index into `GenerateIfDecl::then_items`.
  kGenIfThen = 1,
  /// Index into `GenerateIfDecl::else_items`.
  kGenIfElse = 2,
  /// Index into `GenerateForDecl::body_items`.
  kGenForBody = 3,
};

/// Single structural navigation step into nested `ModuleDecl::items` generate blocks.
struct AstPathStep {
  /// Target item container kind.
  AstPathStepKind kind = AstPathStepKind::kModuleItem;
  /// Zero-based index inside the target item vector.
  uint32_t index = 0;

  /// Equality comparison operator.
  constexpr bool operator==(const AstPathStep&) const noexcept = default;
};

/// Structural path from `ModuleDecl::items` to a specific `ModuleItem` node.
struct AstItemPath {
  /// Ordered sequence of navigation steps from `ModuleDecl::items` to the leaf `ModuleItem`.
  std::vector<AstPathStep> steps;

  /// Equality comparison operator.
  bool operator==(const AstItemPath&) const noexcept = default;
};

/// Structural AST ordinal table recording how every non-owning AST pointer on a
/// `CanonicalInstanceBody` maps back into its owning `ModuleDecl`.
struct AstOrdinalTable {
  /// Per-port index into `ModuleDecl::ports` when `port.init_expr != nullptr`, else
  /// `kInvalidPartitionIndex`.
  std::vector<uint32_t> port_init_indices;
  /// Per-signal path to its `VarDecl` when `sig.init_expr != nullptr`, else empty path.
  std::vector<AstItemPath> signal_var_paths;
  /// Paths to `ContinuousAssignDecl` items aligned with `CanonicalInstanceBody::assigns`.
  std::vector<AstItemPath> assign_paths;
  /// Paths to `AliasDecl` items aligned with `CanonicalInstanceBody::aliases`.
  std::vector<AstItemPath> alias_paths;
  /// Optional path to `DefaultDisableIffDecl` (empty when absent).
  AstItemPath default_disable_iff_path;
  /// Paths to `ProcessDecl` items aligned with `CanonicalInstanceBody::processes`.
  std::vector<AstItemPath> process_paths;
  /// Paths to `GateInstDecl` items aligned with `CanonicalInstanceBody::gates`.
  std::vector<AstItemPath> gate_paths;
  /// Paths to `SubprogramDecl` items aligned with `CanonicalInstanceBody::subprograms`.
  std::vector<AstItemPath> subprogram_paths;
  /// Paths to `DpiImportDecl` items aligned with `CanonicalInstanceBody::dpi_decls`.
  std::vector<AstItemPath> dpi_paths;
  /// Paths to `ModportDecl` items aligned with `CanonicalInstanceBody::modports`.
  std::vector<AstItemPath> modport_paths;
  /// Paths to `ClockingDecl` items aligned with `CanonicalInstanceBody::clockings`.
  std::vector<AstItemPath> clocking_paths;
  /// Paths to `BindDecl` items aligned with `CanonicalInstanceBody::binds`.
  std::vector<AstItemPath> bind_paths;
  /// Paths to `BindDecl` items aligned with `CanonicalInstanceBody::active_binds`.
  std::vector<AstItemPath> active_bind_paths;
  /// Paths to `ClassDecl` items aligned with `CanonicalInstanceBody::classes`.
  std::vector<AstItemPath> class_paths;
  /// Paths to `ConstraintDecl` items aligned with
  /// `CanonicalInstanceBody::out_of_block_constraints`.
  std::vector<AstItemPath> constraint_paths;
  /// Paths to `CovergroupDecl` items aligned with `CanonicalInstanceBody::covergroups`.
  std::vector<AstItemPath> covergroup_paths;
  /// Paths to `SvaNamedDecl` items aligned with `CanonicalInstanceBody::sva_decls`.
  std::vector<AstItemPath> sva_decl_paths;
  /// Paths to `ConcurrentAssertDecl` items aligned with
  /// `CanonicalInstanceBody::concurrent_asserts`.
  std::vector<AstItemPath> concurrent_assert_paths;
  /// Paths to `SpecifyBlockDecl` items aligned with `CanonicalInstanceBody::specify_blocks`.
  std::vector<AstItemPath> specify_block_paths;
  /// Paths to `ModuleInstDecl` items aligned with `CanonicalInstanceBody::child_specs`.
  std::vector<AstItemPath> child_inst_paths;
  /// Referenced child module names aligned with `CanonicalInstanceBody::child_specs`.
  std::vector<std::string> child_module_names;
  /// Referenced child library names aligned with `CanonicalInstanceBody::child_specs`.
  std::vector<std::string> child_library_names;
};

/// Named scalar constant binding using interned string table indices.
struct PersistedNamedConst {
  /// Interned name index into `PersistedSemaPartition::strings`.
  uint32_t name_id = kInvalidPartitionIndex;
  /// Constant value payload.
  ConstValue value;
};

/// Named array constant binding using interned string table indices.
struct PersistedNamedArrayConst {
  /// Interned name index into `PersistedSemaPartition::strings`.
  uint32_t name_id = kInvalidPartitionIndex;
  /// Ordered scalar element values.
  std::vector<ConstValue> elements;
};

/// Named aggregate constant binding using interned string table indices.
struct PersistedNamedAggregateConst {
  /// Interned name index into `PersistedSemaPartition::strings`.
  uint32_t name_id = kInvalidPartitionIndex;
  /// Deep-copied aggregate constant value.
  AggregateConstValue value;
};

/// Named type binding referencing the deduplicated `PersistedSemaPartition::types` table.
struct PersistedNamedType {
  /// Interned name index into `PersistedSemaPartition::strings`.
  uint32_t name_id = kInvalidPartitionIndex;
  /// Index into `PersistedSemaPartition::types`.
  uint32_t type_idx = kInvalidPartitionIndex;
};

/// Named enum constant binding using interned string table indices.
struct PersistedNamedEnum {
  /// Interned name index into `PersistedSemaPartition::strings`.
  uint32_t name_id = kInvalidPartitionIndex;
  /// Enumerator value.
  Logic4 value = Logic4::Zero(32, true);
};

/// Deduplicated persisted `$unit` symbol table (`UnitScopeTables`).
struct PersistedUnitScope {
  /// Unit-level scalar parameter/localparam bindings.
  std::vector<PersistedNamedConst> params;
  /// Unit-level unpacked-array parameter bindings.
  std::vector<PersistedNamedArrayConst> array_params;
  /// Unit-level aggregate constant parameter bindings.
  std::vector<PersistedNamedAggregateConst> aggregate_params;
  /// Unit-level resolved parameter types.
  std::vector<PersistedNamedType> param_types;
  /// Unit-level typedef entries.
  std::vector<PersistedNamedType> typedefs;
  /// Unit-level enum constants.
  std::vector<PersistedNamedEnum> enum_constants;
};

/// Deduplicated persisted `GenerateContext` record.
struct PersistedGenerateContext {
  /// Interned generate block prefix index into `PersistedSemaPartition::strings`.
  uint32_t prefix_id = kInvalidPartitionIndex;
  /// Scalar genvar / generate-local parameter bindings.
  std::vector<PersistedNamedConst> params;
  /// Array parameter bindings in this generate scope.
  std::vector<PersistedNamedArrayConst> array_params;
  /// Aggregate parameter bindings in this generate scope.
  std::vector<PersistedNamedAggregateConst> aggregate_params;
  /// Parameter types declared in this generate scope.
  std::vector<PersistedNamedType> param_types;
};

/// Persisted AST-pointer-free signal or port declaration (`ElaboratedSignal`).
struct PersistedSignal {
  /// Interned signal name index.
  uint32_t name_id = kInvalidPartitionIndex;
  /// Port direction (`input`, `output`, `inout`, `ref`, or `kNone`).
  PortDir port_dir = PortDir::kNone;
  /// Index into `PersistedSemaPartition::types`.
  uint32_t type_idx = kInvalidPartitionIndex;
  /// Unpacked array range dimensions.
  std::vector<ResolvedUnpackedDim> unpacked_dims;
  /// True when declared `static`.
  bool is_static = false;
  /// True for untyped checker formal ports.
  bool is_untyped = false;
  /// Index into `PersistedSemaPartition::gen_ctxs`, or `kInvalidPartitionIndex`.
  uint32_t gen_ctx_idx = kInvalidPartitionIndex;
  /// Local-file-ID source location (file IDs index into `PersistedSemaPartition::file_paths`).
  SourceLoc loc = SourceLoc::Unknown();
};

/// Persisted AST-pointer-free child instantiation specification (`CanonicalChildSpec`).
struct PersistedChildSpec {
  /// Interned instance name index.
  uint32_t inst_name_id = kInvalidPartitionIndex;
  /// Interned child module/interface name index.
  uint32_t child_module_name_id = kInvalidPartitionIndex;
  /// Interned child library name index.
  uint32_t child_library_name_id = kInvalidPartitionIndex;
  /// Index into `PersistedSemaPartition::gen_ctxs`, or `kInvalidPartitionIndex`.
  uint32_t gen_ctx_idx = kInvalidPartitionIndex;
  /// Optional element index for expanded instance arrays.
  std::optional<int32_t> array_elem_index;
  /// Total elements in the enclosing instance array (0 if scalar).
  uint32_t array_total_elems = 0;
  /// Resolved scalar parameter overrides.
  std::vector<PersistedNamedConst> overrides;
  /// Resolved array parameter overrides.
  std::vector<PersistedNamedArrayConst> array_overrides;
  /// Resolved aggregate parameter overrides.
  std::vector<PersistedNamedAggregateConst> aggregate_overrides;
  /// Resolved type parameter overrides.
  std::vector<PersistedNamedType> type_overrides;
};

/// Persisted AST-pointer-free `ActiveBind` directive.
struct PersistedActiveBind {
  /// Interned generate prefix index.
  uint32_t gen_prefix_id = kInvalidPartitionIndex;
  /// Interned resolved target scope index.
  uint32_t resolved_target_id = kInvalidPartitionIndex;
  /// Interned resolved target instance name indices.
  std::vector<uint32_t> resolved_instance_ids;
  /// Captured scalar bind parameters.
  std::vector<PersistedNamedConst> bind_params;
  /// Captured array bind parameters.
  std::vector<PersistedNamedArrayConst> bind_array_params;
  /// Captured aggregate bind parameters.
  std::vector<PersistedNamedAggregateConst> bind_aggregate_params;
  /// Captured bind parameter types.
  std::vector<PersistedNamedType> bind_param_types;
};

/// Persisted AST-pointer-free coverpoint transition bin range (`BoundBinRange`).
struct PersistedBoundBinRange {
  /// Low bound value.
  int64_t low = 0;
  /// High bound value.
  int64_t high = 0;
  /// True when range `[low:high]`.
  bool is_range = false;
  /// True when open low `[$:high]`.
  bool is_open_low = false;
  /// True when open high `[low:$]`.
  bool is_open_high = false;
  /// True when compile-time constant.
  bool is_const = false;
};

/// Persisted coverpoint transition step (`BoundTransStep`).
struct PersistedBoundTransStep {
  /// Bound values/ranges for this transition step.
  std::vector<PersistedBoundBinRange> values;
  /// Repetition operator kind.
  TransRepeatKind repeat_kind = TransRepeatKind::kNone;
  /// Minimum repetition count.
  uint32_t min_repeat = 1;
  /// Maximum repetition count.
  uint32_t max_repeat = 1;
  /// True when repetition bounds are compile-time constant.
  bool is_const_repeat = true;
};

/// Persisted coverpoint transition bin (`BoundTransitionBin`).
struct PersistedBoundTransitionBin {
  /// Interned covergroup name index.
  uint32_t covergroup_name_id = kInvalidPartitionIndex;
  /// Interned coverpoint name index.
  uint32_t coverpoint_name_id = kInvalidPartitionIndex;
  /// Interned bin name index.
  uint32_t bin_name_id = kInvalidPartitionIndex;
  /// Bin kind tag.
  uint8_t bin_kind = 6;
  /// True when wildcard bin.
  bool is_wildcard = false;
  /// Optional fixed bin array count.
  std::optional<uint32_t> fixed_array_size;
  /// Transition sequences.
  std::vector<std::vector<PersistedBoundTransStep>> sequences;
  /// Local-file-ID source location.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Persisted AST-pointer-free `CanonicalInstanceBody`.
struct PersistedCanonicalBody {
  /// Interned module/interface/program/checker name index.
  uint32_t module_name_id = kInvalidPartitionIndex;
  /// Interned logical library name index.
  uint32_t library_name_id = kInvalidPartitionIndex;
  /// True when declared inside `` `celldefine ``.
  bool is_cell = false;
  /// True for an `interface`.
  bool is_interface = false;
  /// True for a `program`.
  bool is_program = false;
  /// True for a `checker`.
  bool is_checker = false;
  /// Optional module-specific timescale.
  std::optional<Timescale> timescale;
  /// Local-file-ID source location.
  SourceLoc loc = SourceLoc::Unknown();
  /// Index into `PersistedSemaPartition::unit_scopes`, or `kInvalidPartitionIndex`.
  uint32_t unit_scope_idx = kInvalidPartitionIndex;

  /// Module-local scalar parameters.
  std::vector<PersistedNamedConst> params;
  /// Module-local array parameters.
  std::vector<PersistedNamedArrayConst> array_params;
  /// Module-local aggregate parameters.
  std::vector<PersistedNamedAggregateConst> aggregate_params;
  /// Module-local resolved parameter types.
  std::vector<PersistedNamedType> param_types;
  /// Module-local typedefs.
  std::vector<PersistedNamedType> typedefs;
  /// Module-local enum constants.
  std::vector<PersistedNamedEnum> enum_constants;

  /// Resolved port declarations.
  std::vector<PersistedSignal> ports;
  /// Resolved internal signal declarations.
  std::vector<PersistedSignal> signals;

  /// Generate context indices aligned with `assigns`.
  std::vector<uint32_t> assign_gen_ctx_indices;
  /// Generate context indices aligned with `aliases`.
  std::vector<uint32_t> alias_gen_ctx_indices;
  /// Generate context indices aligned with `processes`.
  std::vector<uint32_t> process_gen_ctx_indices;
  /// Generate context indices aligned with `gates`.
  std::vector<uint32_t> gate_gen_ctx_indices;
  /// Generate context indices aligned with `subprograms`.
  std::vector<uint32_t> subprogram_gen_ctx_indices;
  /// Generate context indices aligned with `sva_decls`.
  std::vector<uint32_t> sva_decl_gen_ctx_indices;
  /// Generate context indices aligned with `concurrent_asserts`.
  std::vector<uint32_t> concurrent_assert_gen_ctx_indices;

  /// Active generate-evaluated `bind` directives.
  std::vector<PersistedActiveBind> active_binds;
  /// Elaborated instance array descriptors.
  std::vector<InstanceArrayInfo> instance_arrays;
  /// Semantically bound covergroup transition bins.
  std::vector<PersistedBoundTransitionBin> bound_transition_bins;
  /// Validated specify timing checks.
  std::vector<ElaboratedTimingCheck> timing_checks;
  /// Unrolled child instantiation specs.
  std::vector<PersistedChildSpec> child_specs;
  /// Evaluated `defparam` overrides.
  std::vector<CanonicalDefparam> defparams;
};

/// Persisted flattened `ElaboratedInstance` node (pre-order tree encoding).
struct PersistedInstanceNode {
  /// Interned local instance name index.
  uint32_t inst_name_id = kInvalidPartitionIndex;
  /// Interned hierarchical full path index.
  uint32_t full_path_id = kInvalidPartitionIndex;
  /// Interned module/interface name index.
  uint32_t module_name_id = kInvalidPartitionIndex;
  /// Interned library name index.
  uint32_t library_name_id = kInvalidPartitionIndex;
  /// True when cell.
  bool is_cell = false;
  /// True when interface.
  bool is_interface = false;
  /// True when program.
  bool is_program = false;
  /// True when checker.
  bool is_checker = false;
  /// True when elaborated from a `bind` directive.
  bool is_bind = false;
  /// Optional timescale.
  std::optional<Timescale> timescale;
  /// Index into `PersistedSemaPartition::bodies`.
  uint32_t body_idx = kInvalidPartitionIndex;
  /// Index into parent body's `child_specs` (`kInvalidPartitionIndex` for root or bind).
  uint32_t parent_child_spec_idx = kInvalidPartitionIndex;
  /// Index into `PersistedSemaPartition::gen_ctxs`, or `kInvalidPartitionIndex`.
  uint32_t gen_ctx_idx = kInvalidPartitionIndex;
  /// Optional instance-array element index.
  std::optional<int32_t> array_elem_index;
  /// Total elements in the enclosing instance array.
  uint32_t array_total_elems = 0;
  /// Local-file-ID source location.
  SourceLoc loc = SourceLoc::Unknown();
  /// Resolved port bindings connecting this instance to its parent.
  std::vector<ElaboratedPortBinding> port_bindings;
  /// Indices into `PersistedSemaPartition::instance_nodes` for direct child instances.
  std::vector<uint32_t> child_node_indices;
};

/// Complete AST-pointer-free persisted semantic partition snapshot.
struct PersistedSemaPartition {
  /// Schema version (`kSemaPartitionFormatVersion`).
  uint32_t version = kSemaPartitionFormatVersion;
  /// Bitmask of `kSemaPartitionFlag*` flags.
  uint32_t flags = 0;
  /// Content-addressed 256-bit BLAKE3 body-level partition key.
  Digest256 partition_key{};
  /// 128-bit BLAKE3 hash of this module's own `ModuleDecl` and unit scope.
  StableHash128 own_body_hash{};
  /// 128-bit BLAKE3 hash of parameter/type/array/aggregate overrides and timescale.
  StableHash128 param_env_hash{};
  /// 128-bit BLAKE3 hash of `.svbmi` interface hashes for reachable child modules and packages.
  StableHash128 dep_interface_hash{};
  /// 128-bit BLAKE3 hash covering this module and all descendant bodies.
  StableHash128 subtree_hash{};
  /// Root module/interface name.
  std::string module_name;
  /// Root module/interface library name.
  std::string library_name = "work";
  /// Root hierarchical path.
  std::string full_path;
  /// Compiler ABI tag invalidating partitions across binary format or semantic changes.
  std::string compiler_abi_tag = std::string(kDefaultSemaPartitionAbiTag);

  /// Deduplicated string interning table.
  std::vector<std::string> strings;
  /// Local file table (`local_file_id = index + 1`; `0` is unknown).
  std::vector<std::string> file_paths;
  /// Deduplicated `ResolvedType` table (AST `default_init` pointers stripped to `nullptr`).
  std::vector<ResolvedType> types;
  /// Deduplicated `$unit` scope tables.
  std::vector<PersistedUnitScope> unit_scopes;
  /// Deduplicated `GenerateContext` records.
  std::vector<PersistedGenerateContext> gen_ctxs;
  /// Deduplicated `CanonicalInstanceBody` records (index 0 is the root module body).
  std::vector<PersistedCanonicalBody> bodies;
  /// Structural AST ordinal tables aligned 1-to-1 with `bodies`.
  std::vector<AstOrdinalTable> body_ordinals;
  /// Optional flattened `ElaboratedInstance` subtree nodes (index 0 is root when present).
  std::vector<PersistedInstanceNode> instance_nodes;
};

/// Materialized in-memory bodies and optional subtree hydrated from a `PersistedSemaPartition`.
struct MaterializedSemaPartition {
  /// Mutable hydrated canonical bodies aligned 1-to-1 with `PersistedSemaPartition::bodies`.
  std::vector<std::shared_ptr<CanonicalInstanceBody>> bodies;
  /// Hydrated root `ElaboratedInstance` when `PersistedSemaPartition::instance_nodes` was present.
  std::optional<ElaboratedInstance> root_instance;
};

/// Extracts an AST-pointer-free `PersistedSemaPartition` from an elaborated `root_body` and
/// optional `root_subtree`.
///
/// Fails closed with an error if any non-null AST pointer or initializer expression on any body
/// cannot be structurally indexed into its owning `ModuleDecl` (`AstOrdinalTable`).
[[nodiscard]] Result<PersistedSemaPartition> ExtractPersistedSemaPartition(
    const CanonicalInstanceBody& root_body, const ElaboratedInstance* root_subtree,
    const Digest256& partition_key, StableHash128 own_body_hash, StableHash128 param_env_hash,
    StableHash128 dep_interface_hash, StableHash128 subtree_hash, std::string_view full_path,
    bool used_hier_lookup = false, bool thin_elab = false, const SourceManager* sources = nullptr,
    std::string_view compiler_abi_tag = kDefaultSemaPartitionAbiTag);

/// Materializes a `PersistedSemaPartition` back into live `CanonicalInstanceBody` objects and
/// optional `ElaboratedInstance` subtree (with AST pointers initially null until rebound).
///
/// When `target_sources` is non-null, local file IDs are remapped (registering missing paths).
/// When `target_sources` is null and `readonly_sources` is non-null, existing paths are matched
/// read-only without mutating `readonly_sources`.
[[nodiscard]] Result<MaterializedSemaPartition> MaterializePersistedSemaPartition(
    const PersistedSemaPartition& partition, SourceManager* target_sources = nullptr,
    const SourceManager* readonly_sources = nullptr);

/// Rebinds all non-owning AST pointers inside `body` to live nodes in `mod` using `ordinals`.
///
/// Fails closed (returns `false`) on any out-of-bounds index, module name mismatch, or AST node
/// variant kind mismatch. When `modules` is non-null, also rebinds `child_specs[*].child_mod`.
[[nodiscard]] bool RebindPartitionAstPointers(
    CanonicalInstanceBody& body, const ModuleDecl& mod, const AstOrdinalTable& ordinals,
    const std::unordered_map<std::string, const ModuleDecl*>* modules = nullptr,
    const std::unordered_map<std::string, const ModuleDecl*>* modules_by_lib = nullptr) noexcept;

/// Rebinds all AST pointers across every body and `ElaboratedInstance` node in `materialized`.
///
/// Fails closed (returns `false`) if any referenced module is missing or any AST ordinal fails
/// validation against the current `CompilationUnit`.
[[nodiscard]] bool RebindSubtreeAstPointers(
    MaterializedSemaPartition& materialized, const PersistedSemaPartition& partition,
    const ModuleDecl& root_mod, const ModuleInstDecl* root_inst_ast,
    const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const std::unordered_map<std::string, const ModuleDecl*>& modules_by_lib) noexcept;

/// Abstract persistent content-addressed storage interface for `PersistedSemaPartition`.
///
/// Implemented out-of-crate by `sv::db::SemaPartitionCasStore` so `sv::sema` never links `sv::db`.
class ISemaPartitionStore {
 public:
  /// Virtual destructor.
  virtual ~ISemaPartitionStore() noexcept = default;

  /// Loads a persisted semantic partition by 256-bit `partition_key`, returning `std::nullopt`
  /// on cache miss or corrupt/unreadable backing storage.
  [[nodiscard]] virtual std::optional<PersistedSemaPartition> Load(
      const Digest256& partition_key) const = 0;

  /// Atomically stores `partition` under `partition_key`.
  [[nodiscard]] virtual Status Store(const Digest256& partition_key,
                                     const PersistedSemaPartition& partition) = 0;
};

}  // namespace sv::sema
