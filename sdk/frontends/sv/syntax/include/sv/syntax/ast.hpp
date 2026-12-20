// =============================================================================
// sv/syntax/ast.hpp — Self-Documenting IEEE 1800-2023 SystemVerilog AST
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Clean, readable AST nodes representing IEEE 1800-2023 synthesis + simulation-only
// HVL designs (modules, interfaces, modports, clocking blocks, packages, classes,
// functions/tasks, packed structs, enums, unpacked/dynamic/queue/assoc arrays,
// gate primitives, DPI-C imports/exports).
//
// Ownership model:
//   Expressions (`Expr`) and statements (`Stmt`) are heap-linked via
//   `std::unique_ptr` inside `CompilationUnit` so every node is value-semantic,
//   ASan/UBSan-verified, and trivial to traverse with `std::visit` — zero raw
//   owning pointers and zero RTTI (`-fno-rtti`).
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/logic4.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::syntax {

struct Expr;
struct Stmt;
struct DataType;
struct ModuleItem;
struct EventControl;

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;

// =============================================================================
// 1. Data Types & Dimensions (IEEE 1800-2023 §6, §7)
// =============================================================================

enum class NetKind : uint8_t {
  kNone = 0,  ///< Variable (`logic`, `reg`, `bit`, `int`, ...).
  kWire,
  kUwire,
  kTri,
  kTri0,
  kTri1,
  kTriand,
  kTrior,
  kTrireg,
  kWand,
  kWor,
  kSupply0,
  kSupply1,
  kInterconnect,  ///< IEEE 1800-2023 §6.6.8 typeless `interconnect` net.
  kUserDefined,   ///< IEEE 1800-2023 §6.6.7 user-defined `nettype` net.
};

/// IEEE 1800-2023 §28.11 8-level drive strength.
enum class DriveStrength : uint8_t {
  kNone = 0,
  kSupply0,
  kStrong0,
  kPull0,
  kWeak0,
  kHighz0,
  kSupply1,
  kStrong1,
  kPull1,
  kWeak1,
  kHighz1,
};

struct DriveStrengthSpec {
  DriveStrength strength0 = DriveStrength::kNone;
  DriveStrength strength1 = DriveStrength::kNone;
  [[nodiscard]] bool Empty() const noexcept {
    return strength0 == DriveStrength::kNone && strength1 == DriveStrength::kNone;
  }
  bool operator==(const DriveStrengthSpec&) const noexcept = default;
};

/// IEEE 1800-2023 §6.6.4 `trireg` capacitive charge strength.
enum class ChargeStrength : uint8_t {
  kNone = 0,
  kSmall,
  kMedium,
  kLarge,
};

enum class PortDir : uint8_t {
  kNone = 0,
  kInput,
  kOutput,
  kInout,
  kRef,
};

enum class BaseTypeKind : uint8_t {
  kLogic,     ///< 4-state `logic` / `reg` / implicit net.
  kBit,       ///< 2-state `bit`.
  kInt,       ///< 32-bit 2-state signed.
  kInteger,   ///< 32-bit 4-state signed.
  kShortint,  ///< 16-bit 2-state signed.
  kLongint,   ///< 64-bit 2-state signed.
  kByte,      ///< 8-bit 2-state signed.
  kTime,      ///< 64-bit 4-state unsigned.
  kReal,      ///< 64-bit IEEE-754 double.
  kString,    ///< Dynamic UTF-8 string.
  kEvent,     ///< Named event handle (IEEE 1800 §15.5).
  kChandle,   ///< Opaque C pointer (DPI-C).
  kVoid,
  kStructPacked,
  kUnionPacked,
  kUnionTagged,
  kEnum,
  kNamed,  ///< User `typedef`, `class`, `interface`, `semaphore`, `mailbox`.
  kVirtualInterface,
};

/// Single packed or unpacked range dimension.
struct RangeDim {
  enum class Kind : uint8_t {
    kRange,        ///< `[msb:lsb]`
    kSize,         ///< `[size]` (equivalent to `[0:size-1]` for unpacked)
    kDynamic,      ///< `[]`
    kQueue,        ///< `[$]` or `[$:bound]`
    kAssociative,  ///< `[key_type]` or `[*]`
  };

  Kind kind = Kind::kRange;
  ExprPtr msb;  ///< Or size / queue bound.
  ExprPtr lsb;
  std::string
      assoc_key_type;  ///< Key type name for associative arrays (`"int"`, `"string"`, `"*"`).
};

enum class AstRandQual : uint8_t {
  kNone = 0,
  kRand,
  kRandc,
};

struct StructFieldDecl {
  std::unique_ptr<DataType> type;
  std::string name;
  CompactVector<RangeDim> unpacked_dims;
  ExprPtr default_init;
  AstRandQual rand_qual = AstRandQual::kNone;
  SourceLoc loc = SourceLoc::Unknown();
};

struct EnumMemberDecl {
  std::string name;
  ExprPtr value;        ///< Optional explicit initializer.
  ExprPtr range_start;  ///< Optional parameterized enum range `[N]` or `[lo:hi]` start (§6.19.2).
  ExprPtr range_end;    ///< Optional parameterized enum range `[lo:hi]` end (null for `[N]`).
  SourceLoc loc = SourceLoc::Unknown();
};

struct ClassParamArg {
  CompactString param_name;  ///< Empty for positional `#(int, 8)`, set for `.T(int)`.
  bool is_type = false;
  std::unique_ptr<DataType> type_val;
  ExprPtr expr_val;
};

struct DataType {
  BaseTypeKind kind = BaseTypeKind::kLogic;
  NetKind net_kind = NetKind::kNone;
  DriveStrengthSpec drive_strength{};
  ChargeStrength charge_strength = ChargeStrength::kNone;
  bool is_packed = false;
  bool is_signed = false;
  bool explicit_unsigned = false;
  bool is_shortreal = false;   ///< True for 32-bit IEEE-754 `shortreal`.
  bool is_realtime = false;    ///< True for `realtime` (disallowed as DPI return type, §35.5.5).
  bool is_vectored = false;    ///< Packed net must be used as a whole (§6.9.2).
  bool is_type_op = false;     ///< True when parsed from `type(expr_or_type)` (§6.23).
  CompactString type_name;     ///< For `kNamed` or `kVirtualInterface` (interface name).
  CompactString modport_name;  ///< Optional `.modport` on `virtual interface` or interface port.
  CompactString package_name;  ///< Optional `pkg::type_name`.
  CompactVector<ClassParamArg> class_param_args;  ///< Parameterized class args `#(T, N)`.
  CompactVector<RangeDim> packed_dims;
  CompactVector<StructFieldDecl> struct_fields;
  CompactVector<EnumMemberDecl> enum_members;
  std::unique_ptr<DataType> enum_base;  ///< Optional base type for `enum logic [1:0] { ... }`.
  ExprPtr type_op_expr;                 ///< Expression operand for `type(expr)` (§6.23).
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// 2. Expressions (IEEE 1800-2023 §11)
// =============================================================================

enum class UnaryOp : uint8_t {
  kPlus,
  kMinus,
  kBitNot,
  kLogNot,
  kRedAnd,
  kRedNand,
  kRedOr,
  kRedNor,
  kRedXor,
  kRedXnor,
  kPreInc,
  kPreDec,
  kPostInc,
  kPostDec,
};

enum class BinaryOp : uint8_t {
  kAdd,
  kSub,
  kMul,
  kDiv,
  kMod,
  kPow,
  kBitAnd,
  kBitOr,
  kBitXor,
  kBitXnor,
  kLogAnd,
  kLogOr,
  kEq,
  kNeq,
  kCaseEq,
  kCaseNeq,
  kWildEq,
  kWildNeq,
  kLt,
  kLe,
  kGt,
  kGe,
  kShl,
  kShr,
  kAShl,
  kAShr,
  kImplies,  ///< `->` (IEEE 1800 §11.4.7 / §18.5.6)
  kIff,      ///< `<->` (IEEE 1800 §11.4.7 / §18.5.6)
};

struct IntLiteralExpr {
  std::string raw;  ///< Preserved IEEE literal text (e.g., `"8'hA5"`, `"'0"`, `"42"`).
};
struct RealLiteralExpr {
  double value = 0.0;
};
struct TimeLiteralExpr {
  std::string raw;  ///< e.g., `"10ns"`, `"1step"`.
};
struct StringLiteralExpr {
  std::string value;
};
struct DollarExpr {};
struct NullExpr {};
struct ThisExpr {};
struct SuperExpr {};

struct ScopeSegment {
  std::string name;
  CompactVector<ClassParamArg> param_args;
};

struct IdentExpr {
  CompactString package_scope;  ///< Optional simple `pkg::` qualifier.
  CompactVector<ScopeSegment>
      scope_chain;  ///< Full `A#(T)::B::` chain when parameterized or nested.
  std::string name;
};

struct MemberExpr {
  ExprPtr base;
  std::string member;
};

struct IndexExpr {
  ExprPtr base;
  ExprPtr index;
};

enum class SliceKind : uint8_t {
  kConstRange,    ///< `a[hi:lo]`
  kIndexedPlus,   ///< `a[base+:width]`
  kIndexedMinus,  ///< `a[base-:width]`
};

struct SliceExpr {
  ExprPtr base;
  SliceKind kind = SliceKind::kConstRange;
  ExprPtr lhs;  ///< `hi` or `base`.
  ExprPtr rhs;  ///< `lo` or `width`.
};

struct ConcatExpr {
  std::vector<ExprPtr> elements;
};

struct ReplicateExpr {
  ExprPtr count;
  std::vector<ExprPtr> elements;
};

struct PatternItem {
  std::optional<std::string> key;  ///< `std::nullopt` = positional, `"default"` = default key.
  ExprPtr value;
};

struct AssignPatternExpr {
  CompactString target_type;                   ///< Optional type name (`s_t'{...}`).
  CompactString package_scope;                 ///< Optional `pkg::` (`pkg::s_t'{...}`).
  CompactVector<ScopeSegment> scope_chain;     ///< Full scope chain when parameterized.
  std::unique_ptr<DataType> target_data_type;  ///< Optional builtin/complex type (`int'{...}`).
  ExprPtr size_expr;                           ///< Optional size/count prefix (`4'{...}`).
  CompactVector<PatternItem> items;
};

struct UnaryExpr {
  UnaryOp op = UnaryOp::kPlus;
  ExprPtr operand;
};

struct BinaryExpr {
  BinaryOp op = BinaryOp::kAdd;
  ExprPtr lhs;
  ExprPtr rhs;
};

struct TernaryExpr {
  ExprPtr cond;
  ExprPtr then_expr;
  ExprPtr else_expr;
};

struct InsideRange {
  ExprPtr low;
  ExprPtr high;                    ///< Non-null for `[low:high]` range inside `inside { ... }`.
  bool is_tol_plus_minus = false;  ///< `[val +:- tol]`
  bool is_tol_plus_pct = false;    ///< `[val +:% pct]`
};

struct InsideExpr {
  ExprPtr value;
  std::vector<InsideRange> ranges;
};

struct AstConstraintItem;

struct CallExpr {
  ExprPtr callee;  ///< `IdentExpr` (func/system task) or `MemberExpr` (`obj.method`).
  CompactVector<ExprPtr> args;
  CompactVector<std::string> arg_names;  ///< Parallel to `args`; non-empty for `.arg(val)` calls.
  std::unique_ptr<EventControl> clocking_arg;  ///< Optional `@(event)` arg for `$past`/`$rose`/etc.
  CompactVector<AstConstraintItem> with_constraints;
  CompactString array_with_iter;  ///< Iterator name (`"item"` or explicit `(x)`).
  ExprPtr array_with_expr;        ///< `with (expr)` predicate/key for §7.12 array methods.
  bool has_with_clause = false;
  bool has_array_with = false;
};

struct CastExpr {
  CompactString target_type;                ///< Type name, `"signed"`, `"unsigned"`, or empty.
  CompactString package_scope;              ///< Optional `pkg::` qualifier (`pkg::t'(x)`).
  CompactVector<ScopeSegment> scope_chain;  ///< Full scope chain when parameterized.
  std::unique_ptr<DataType>
      target_data_type;  ///< Full type for `int unsigned'(x)`, `logic [7:0]'(x)`.
  ExprPtr width_expr;    ///< Non-null for `N'(expr)`.
  ExprPtr operand;
};

struct NewExpr {
  ExprPtr array_size;  ///< Non-null for `new[n]` dynamic array allocation.
  CompactVector<ExprPtr> args;
  CompactVector<std::string> arg_names;  ///< Parallel to `args`; non-empty for `new(.field(val))`.
  CompactString class_scope;  ///< Non-empty for IEEE 1800-2023 §8.8 `D::new(...)` (target class).
  CompactVector<ScopeSegment> scope_chain;  ///< Full `pkg::D#(T)::new(...)` scope chain.
  bool is_shallow_copy = false;             ///< True for IEEE 1800-2023 §8.12 `new src`.
};

/// Explicit data-type argument expression (e.g. `$bits(byte)`, `$bits(logic [15:0])`).
struct TypeArgExpr {
  std::unique_ptr<DataType> type;
};

/// IEEE 1800-2023 §6.23 `type(data_type_or_expr)` expression operator.
struct TypeOpExpr {
  std::unique_ptr<DataType> data_type;  ///< Non-null when parsed as a data type.
  ExprPtr expr;                         ///< Non-null when parsed as an expression or named ref.
};

/// IEEE 1800-2023 §11.9 tagged union expression (`tagged Invalid`, `tagged Valid 42`).
struct TaggedExpr {
  std::string member;
  ExprPtr value;  ///< Null for `void` members (e.g. `tagged Invalid`).
};

/// IEEE 1800-2023 §12.6 pattern-match expression (`u matches tagged Valid .v`).
struct MatchesExpr {
  ExprPtr expr;
  CompactString member;
  CompactString bind_var;                      ///< Non-empty for `.v` pattern binding.
  CompactVector<std::string> extra_bind_vars;  ///< Additional `.v2` bindings in struct patterns.
  ExprPtr literal_pat;                         ///< Non-null for constant/expression sub-pattern.
  bool is_wildcard = false;                    ///< True for `.*` or omitted sub-pattern.
};

/// IEEE 1800-2023 §11.4.14 streaming concatenation (`{>>{...}}`, `{<<8{...}}`, `{<<byte{...}}`).
struct StreamExpr {
  std::unique_ptr<DataType> slice_type;  ///< Optional type slice size (`byte`, `int`, ...).
  ExprPtr slice_expr;                    ///< Optional integer slice size (`8`, `4`, ...).
  CompactVector<ExprPtr> elements;
  bool is_left = false;  ///< `false` = `>>`, `true` = `<<`.
};

/// IEEE 1800-2023 §11.3.6 assignment operator inside an expression: `(a = b)`, `(a += 1)`.
struct AssignExpr {
  std::optional<BinaryOp> compound_op;  ///< `std::nullopt` for `=`, set for `+=`, `-=`, etc.
  ExprPtr lhs;
  ExprPtr rhs;
};

using ExprVariant =
    std::variant<IntLiteralExpr, RealLiteralExpr, TimeLiteralExpr, StringLiteralExpr, DollarExpr,
                 NullExpr, ThisExpr, SuperExpr, IdentExpr, MemberExpr, IndexExpr, SliceExpr,
                 ConcatExpr, ReplicateExpr, AssignPatternExpr, UnaryExpr, BinaryExpr, TernaryExpr,
                 InsideExpr, CallExpr, CastExpr, NewExpr, TypeArgExpr, TypeOpExpr, TaggedExpr,
                 MatchesExpr, StreamExpr, AssignExpr>;

struct Expr {
  ExprVariant node;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};

  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

// Compactness budget anchored to 24-byte std::string/std::vector (libc++), scaling cleanly
// for libstdc++ (32-byte std::string) and MSVC debug STL (40-byte std::string / 32-byte vector).
inline constexpr size_t kExtraStdStringBytes =
    sizeof(std::string) > 24 ? (sizeof(std::string) - 24) : 0;
inline constexpr size_t kExtraStdVecBytes =
    sizeof(std::vector<int>) > 24 ? (sizeof(std::vector<int>) - 24) : 0;

static_assert(sizeof(Expr) <= 144 + (4 * kExtraStdStringBytes) + (4 * kExtraStdVecBytes),
              "Expr must remain compact");

// =============================================================================
// 3. Event Controls & Statements (IEEE 1800-2023 §9, §10, §12)
// =============================================================================

using sv::EdgeKind;

struct EventTerm {
  EdgeKind edge = EdgeKind::kLevel;
  ExprPtr expr;
  ExprPtr iff_expr;  ///< Optional IEEE 1800-2023 §9.4.2.3 / §14.3 `iff <cond>` guard expression.
};

struct EventControl {
  bool is_star = false;  ///< `@*` or `@(*)`
  std::vector<EventTerm> terms;
};

struct VarDecl {
  DataType type;
  std::string name;
  CompactVector<RangeDim> unpacked_dims;
  ExprPtr init;
  AstRandQual rand_qual = AstRandQual::kNone;
  bool is_static = false;
  bool is_automatic = false;
  bool is_const = false;
  bool is_local = false;
  bool is_protected = false;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};

  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

enum class AssignKind : uint8_t {
  kBlocking,     ///< `=`
  kNonBlocking,  ///< `<=`
};

enum class ForkJoinKind : uint8_t {
  kJoin,
  kJoinAny,
  kJoinNone,
};

enum class CaseKind : uint8_t {
  kCase,
  kCasex,
  kCasez,
  kCaseInside,
  kCaseMatches,
};

/// IEEE 1800-2023 §12.5.3 decision qualifier on `case` / `casez` / `casex`.
enum class CaseQualifier : uint8_t {
  kNone = 0,
  kUnique,
  kUnique0,
  kPriority,
};

struct EmptyStmt {};

struct TypedefDecl;

struct BlockStmt {
  CompactString label;
  CompactVector<std::unique_ptr<TypedefDecl>> local_typedefs;
  CompactVector<VarDecl> local_vars;
  std::vector<StmtPtr> stmts;
};

struct ForkStmt {
  CompactString label;
  CompactVector<VarDecl> locals;
  CompactVector<StmtPtr> branches;
  ForkJoinKind join_kind = ForkJoinKind::kJoin;
};

struct AssignStmt {
  ExprPtr lhs;
  ExprPtr rhs;
  ExprPtr intra_delay;                     ///< Optional `#d` in `a = #5 b;`.
  ExprPtr intra_cycle_delay;               ///< Optional `##N` in `cb.a <= ##2 b;`.
  CompactOptional<EventControl> intra_ev;  ///< Optional `@(...)` in `a <= @(posedge clk) b;`.
  AssignKind kind = AssignKind::kBlocking;
  std::optional<BinaryOp> compound_op;  ///< Set for `+=`, `-=`, `&=`, etc.
};

struct ForceReleaseStmt {
  enum class Kind : uint8_t { kForce, kRelease, kAssign, kDeassign };
  Kind kind = Kind::kForce;
  ExprPtr lhs;
  ExprPtr rhs;
};

struct ExprStmt {
  ExprPtr expr;  ///< Task/function/system call or `i++`.
};

struct IfStmt {
  CaseQualifier qualifier = CaseQualifier::kNone;
  ExprPtr cond;
  StmtPtr then_branch;
  StmtPtr else_branch;
};

struct CaseItem {
  bool is_default = false;
  std::vector<ExprPtr> patterns;
  StmtPtr body;
};

struct CaseStmt {
  CaseKind kind = CaseKind::kCase;
  CaseQualifier qualifier = CaseQualifier::kNone;
  ExprPtr selector;
  std::vector<CaseItem> items;
};

struct ForStmt {
  CompactVector<VarDecl> init_vars;
  CompactVector<StmtPtr> init_stmts;
  ExprPtr cond;
  CompactVector<StmtPtr> step_stmts;
  StmtPtr body;
};

struct ForeachStmt {
  ExprPtr array_expr;
  std::vector<std::string> loop_vars;
  StmtPtr body;
};

struct WhileStmt {
  bool is_do_while = false;
  ExprPtr cond;
  StmtPtr body;
};

struct RepeatStmt {
  ExprPtr count;
  StmtPtr body;
};

struct ForeverStmt {
  StmtPtr body;
};

struct DelayStmt {
  ExprPtr delay;
  StmtPtr body;  ///< May be empty (`#5;`).
};

struct EventCtrlStmt {
  EventControl control;
  StmtPtr body;
};

struct WaitStmt {
  bool is_wait_fork = false;
  ExprPtr cond;
  StmtPtr body;
};

/// IEEE 1800-2023 §15.5.4 `wait_order (e1, e2, ...) [pass_stmt] [else fail_stmt]`.
struct WaitOrderStmt {
  std::vector<ExprPtr> events;
  StmtPtr pass_stmt;
  StmtPtr fail_stmt;
};

struct DisableStmt {
  bool is_disable_fork = false;
  std::string target_block;
};

struct TriggerStmt {
  bool non_blocking = false;  ///< `->` vs `->>`
  ExprPtr delay;              ///< Optional `#delay` for `->> #delay ev;` (IEEE §15.5.1).
  ExprPtr event_expr;
};

struct CycleDelayStmt {
  ExprPtr cycles;  ///< `##N`
  StmtPtr body;
};

struct ReturnStmt {
  ExprPtr value;
};
struct BreakStmt {};
struct ContinueStmt {};

struct ImmediateAssertStmt {
  enum class Kind : uint8_t { kAssert, kAssume, kCover };
  enum class DeferKind : uint8_t { kImmediate, kObserved, kFinal };
  CompactString label;
  ExprPtr cond;
  StmtPtr pass_stmt;
  StmtPtr fail_stmt;
  Kind kind = Kind::kAssert;
  DeferKind defer_kind = DeferKind::kImmediate;
};

struct SvaPropertyExpr;

/// IEEE 1800-2023 §16.17 procedural `expect (property_spec) [pass_stmt] [else fail_stmt]`.
struct ExpectStmt {
  std::unique_ptr<SvaPropertyExpr> prop;
  StmtPtr pass_stmt;
  StmtPtr fail_stmt;
};

/// IEEE 1800-2023 §17.3 procedural `checker` instantiation inside a loop or procedural block.
struct CheckerInstStmt {
  std::string checker_name;
  std::string inst_name;
  std::vector<std::pair<std::string, ExprPtr>> port_conns;
};

using StmtVariant =
    std::variant<EmptyStmt, BlockStmt, ForkStmt, AssignStmt, ForceReleaseStmt, ExprStmt, IfStmt,
                 CaseStmt, ForStmt, ForeachStmt, WhileStmt, RepeatStmt, ForeverStmt, DelayStmt,
                 EventCtrlStmt, WaitStmt, WaitOrderStmt, DisableStmt, TriggerStmt, CycleDelayStmt,
                 ReturnStmt, BreakStmt, ContinueStmt, ImmediateAssertStmt, ExpectStmt,
                 CheckerInstStmt>;

struct Stmt {
  StmtVariant node;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};

  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

// =============================================================================
// 4. Module / Interface / Package / Class Items
// =============================================================================

/// IEEE 1800-2023 §6.20.3 type parameter restriction (`parameter type enum|struct|...`).
enum class TypeParamRestriction : uint8_t {
  kNone = 0,
  kEnum,
  kStruct,
  kUnion,
  kClass,
  kInterfaceClass,
};

struct ParamDecl {
  bool is_localparam = false;
  bool is_type_param = false;
  bool has_default_type = false;
  TypeParamRestriction type_restriction = TypeParamRestriction::kNone;
  DataType type;
  std::string name;
  CompactVector<RangeDim> unpacked_dims;
  ExprPtr default_value;
  SourceLoc loc = SourceLoc::Unknown();
};

struct PortDecl {
  PortDir dir = PortDir::kNone;
  DataType type;
  std::string name;
  CompactVector<RangeDim> unpacked_dims;
  ExprPtr default_value;
  bool is_untyped = false;        ///< True for untyped `checker` formal arguments.
  bool has_explicit_dir = false;  ///< True if `input`/`output`/`inout`/`ref` appeared on this port.
  SourceLoc loc = SourceLoc::Unknown();
};

struct TypedefDecl {
  DataType type;
  std::string name;
  CompactVector<RangeDim> unpacked_dims;
  bool is_nettype = false;            ///< True for IEEE 1800-2023 §6.6.7 `nettype` declarations.
  CompactString nettype_resolve_fn;   ///< Optional `with [pkg::]resolve_fn` function name.
  CompactString nettype_resolve_pkg;  ///< Optional package qualifier on `resolve_fn`.
  SourceLoc loc = SourceLoc::Unknown();
};

struct ImportDecl {
  std::string package_name;
  std::string symbol_name;  ///< `"*"` for wildcard `import pkg::*;`.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §26.6 package export declaration (`export pkg::sym;`, `export pkg::*;`,
/// `export *::*;`).
struct PackageExportDecl {
  std::string package_name;  ///< `"*"` for `export *::*;`.
  std::string symbol_name;   ///< `"*"` for wildcard `export pkg::*;` / `export *::*;`.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §10.11 net alias statement (`alias a = b [= c ...];`).
struct AliasDecl {
  CompactVector<ExprPtr> nets;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §16.15 `default disable iff expr;` declaration.
struct DefaultDisableIffDecl {
  ExprPtr cond;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §20.11 elaboration-time severity system task
/// (`$fatal`/`$error`/`$warning`/`$info`).
struct ElabSeverityDecl {
  enum class Severity : uint8_t {
    kFatal = 0,
    kError = 1,
    kWarning = 2,
    kInfo = 3,
  };
  Severity severity = Severity::kError;
  CompactVector<ExprPtr> args;
  SourceLoc loc = SourceLoc::Unknown();
};

struct SubprogramArg {
  PortDir dir = PortDir::kInput;
  bool is_const = false;
  DataType type;
  std::string name;
  CompactVector<RangeDim> unpacked_dims;
  ExprPtr default_value;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §8.20 / §8.21 / §18.5 override specifiers (`:initial`, `:extends`, `:final`).
struct OverrideSpecifiers {
  bool is_initial = false;
  bool is_extends = false;
  bool is_final = false;

  [[nodiscard]] bool operator==(const OverrideSpecifiers&) const noexcept = default;
};

struct SubprogramDecl {
  bool is_task = false;
  bool is_automatic = false;
  bool has_explicit_static_lifetime = false;
  bool is_virtual = false;
  bool is_static = false;
  bool is_extern = false;
  bool is_pure = false;
  bool is_local = false;
  bool is_protected = false;
  bool is_let = false;                ///< True for IEEE 1800-2023 §11.12 `let` declarations.
  bool has_default_ctor_arg = false;  ///< True for IEEE 1800-2023 §8.17 `function new(default);`.
  OverrideSpecifiers override_specs{};
  DataType return_type;
  std::string name;
  CompactVector<SubprogramArg> args;
  CompactVector<TypedefDecl> local_typedefs;
  CompactVector<VarDecl> local_vars;
  CompactVector<StmtPtr> body;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};

  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

struct DpiImportDecl {
  bool is_export = false;
  bool is_task = false;
  bool is_context = false;
  bool is_pure = false;
  CompactString spec_string;  ///< DPI specification string (e.g., `"DPI-C"`, `"DPI"`).
  CompactString c_name;
  std::string sv_name;
  DataType return_type;
  CompactVector<SubprogramArg> args;
  SourceLoc loc = SourceLoc::Unknown();
};

enum class ProcessKind : uint8_t {
  kInitial,
  kFinal,
  kAlways,
  kAlwaysComb,
  kAlwaysFf,
  kAlwaysLatch,
};

struct ProcessDecl {
  ProcessKind kind = ProcessKind::kInitial;
  StmtPtr body;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ContinuousAssignDecl {
  ExprPtr lhs;
  ExprPtr rhs;
  ExprPtr delay;
  DriveStrengthSpec drive_strength{};
  SourceLoc loc = SourceLoc::Unknown();
};

enum class GateKind : uint8_t {
  kAnd,
  kNand,
  kOr,
  kNor,
  kXor,
  kXnor,
  kBuf,
  kNot,
  kBufif0,
  kBufif1,
  kNotif0,
  kNotif1,
  kSwitchBidi,  ///< Bidirectional pass switches (`tran`, `tranif0`, `tranif1`, `rtran*`).
  kSwitchUni,  ///< Unidirectional MOS switches (`nmos`, `pmos`, `rnmos`, `rpmos`, `cmos`, `rcmos`).
  kPull,       ///< Pull sources (`pullup`, `pulldown`).
};

struct GateInstDecl {
  GateKind kind = GateKind::kBufif1;
  DriveStrengthSpec drive_strength{};
  std::string primitive_kw;  ///< Source gate/switch keyword (`"and"`, `"tran"`, `"pullup"`, ...).
  std::string inst_name;
  std::optional<RangeDim> array_range;  ///< e.g. `bufif1 drv [3:0] (bus, din, oe);`
  std::vector<ExprPtr> terminals;       ///< `[output, input, (control)]`
  SourceLoc loc = SourceLoc::Unknown();
};

struct NamedConn {
  bool is_wildcard = false;     ///< `.*`
  bool is_unconnected = false;  ///< Explicit empty connection `.port()`.
  std::string port_name;        ///< Empty for positional connections.
  ExprPtr expr;                 ///< Null for `.name` implicit connection, `.port()`, or `.*`.
};

struct ModuleInstDecl {
  std::string module_type;
  std::string inst_name;
  std::optional<RangeDim> array_range;
  std::vector<NamedConn> param_overrides;
  std::vector<NamedConn> port_conns;
  SourceLoc loc = SourceLoc::Unknown();
};

struct GenvarDecl {
  std::vector<std::string> names;
  SourceLoc loc = SourceLoc::Unknown();
};

struct GenerateIfDecl {
  ExprPtr cond;
  std::string then_label;
  std::vector<ModuleItem> then_items;
  std::string else_label;
  std::vector<ModuleItem> else_items;
  SourceLoc loc = SourceLoc::Unknown();
};

struct GenerateForDecl {
  std::string var_name;
  ExprPtr init_expr;
  ExprPtr cond_expr;
  ExprPtr step_expr;
  std::string block_label;
  std::vector<ModuleItem> body_items;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ModportPort {
  PortDir dir = PortDir::kInput;
  bool is_clocking = false;  ///< True for `modport tb(clocking cb, ...)`.
  std::string name;
};

struct ModportDecl {
  std::string name;
  std::vector<ModportPort> ports;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ClockingSignalDecl {
  PortDir dir = PortDir::kInput;
  std::string skew_text;      ///< Input skew (or output skew when `dir == kOutput`).
  std::string out_skew_text;  ///< Optional output skew for `inout #in_skew #out_skew sig;`.
  std::string name;
  ExprPtr target_expr;  ///< Optional hierarchical alias `input sig = dut.sig;`.
};

struct ClockingDecl {
  bool is_default = false;        ///< True for `default clocking ...`.
  bool is_global = false;         ///< True for `global clocking ...` (§14.14).
  bool is_default_ref = false;    ///< True for `default clocking [scope.]cb;` reference.
  std::string default_ref_scope;  ///< Optional scope prefix in `default clocking bus.cb;`.
  std::string name;
  EventControl event;
  std::string default_input_skew = "1step";
  std::string default_output_skew = "0";
  std::vector<ClockingSignalDecl> signals;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §23.11 `bind target [: inst_list] mod_type [#(params)] inst_name (ports);`.
struct BindDecl {
  std::string target_scope;                   ///< Module name or hierarchical instance path.
  std::vector<std::string> target_instances;  ///< Optional `: u0, u1` filter for module targets.
  ModuleInstDecl inst;                        ///< Bound module/checker/interface instantiation.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single hierarchical parameter override entry inside a `defparam` statement (§23.10.1).
struct DefparamOverride {
  std::string target_path;
  ExprPtr value;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §23.10.1 `defparam hier.path = expr [, ...];` module item.
struct DefparamDecl {
  std::vector<DefparamOverride> overrides;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single configuration rule inside a `config ... endconfig` block (IEEE 1800-2023 Clause 33).
struct ConfigRuleDecl {
  enum class Kind : uint8_t {
    kDefaultLiblist,
    kInstanceUse,
    kInstanceLiblist,
    kCellUse,
    kCellLiblist,
  };
  Kind kind = Kind::kDefaultLiblist;
  std::string target;
  std::string use_lib;
  std::string use_cell;
  std::vector<std::string> liblist;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 Clause 33 `config ... endconfig` top-level declaration.
struct ConfigDecl {
  std::string name;
  std::vector<std::pair<std::string, std::string>> design_cells;
  std::vector<ConfigRuleDecl> rules;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single weighted value or range inside `x dist { v := w, [lo:hi] :/ w }`.
struct AstDistItem {
  ExprPtr low;
  ExprPtr high;  ///< Null for single value.
  ExprPtr weight;
  bool is_per_range = false;  ///< `false` for `:=`, `true` for `:/`.
  bool is_default = false;    ///< True for IEEE 1800-2023 §18.5.4 `default := w` / `default :/ w`.
};

struct AstConstraintExpr {
  ExprPtr expr;
  bool is_soft = false;
  bool is_disable_soft = false;  ///< True for IEEE 1800-2023 §18.5.14.2 `disable soft <ref>;`.
};

struct AstDistConstraint {
  ExprPtr target;
  std::vector<AstDistItem> items;
  bool is_soft = false;
};

struct AstSolveOrder {
  std::vector<std::string> before;
  std::vector<std::string> after;
};

struct AstImplicationConstraint {
  ExprPtr cond;
  std::vector<AstConstraintItem> body;
};

struct AstIfElseConstraint {
  ExprPtr cond;
  std::vector<AstConstraintItem> then_body;
  std::vector<AstConstraintItem> else_body;
};

struct AstUniqueConstraint {
  std::vector<ExprPtr> targets;
};

struct AstForeachConstraint {
  std::string array_name;
  ExprPtr array_expr;
  std::string iter_var;
  std::vector<std::string> iter_vars;
  std::vector<AstConstraintItem> body;
};

using AstConstraintItemVariant =
    std::variant<AstConstraintExpr, AstDistConstraint, AstSolveOrder, AstImplicationConstraint,
                 AstIfElseConstraint, AstUniqueConstraint, AstForeachConstraint>;

struct AstConstraintItem {
  AstConstraintItemVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ConstraintDecl {
  std::string class_scope;  ///< Non-empty for out-of-block `constraint Cls::cname { ... }`.
  std::string name;
  bool is_static = false;
  bool is_extern = false;
  bool is_soft = false;
  OverrideSpecifiers override_specs{};
  // is_extern also covers implicit prototypes. Only an explicit extern requires
  // a definition, while pure defers the constraint to a concrete subclass.
  bool has_extern_keyword = false;
  bool is_pure = false;
  std::vector<AstConstraintItem> items;
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// IEEE 1800-2023 §19 Functional Coverage AST (`covergroup`, `coverpoint`, `cross`)
// =============================================================================

struct AstBinRange {
  ExprPtr low;
  ExprPtr high;  ///< Non-null for `[low:high]`.
  bool is_range = false;
  bool is_open_low = false;   ///< `[$:hi]`
  bool is_open_high = false;  ///< `[lo:$]`
};

struct AstTransStep {
  std::vector<AstBinRange> values;
  uint8_t repeat_kind = 0;  ///< `0`=none, `1`=`*`, `2`=`->`, `3`=`=`.
  ExprPtr min_rep;
  ExprPtr max_rep;
};

struct AstBinDecl {
  std::string name;
  uint8_t kind = 0;  ///< Maps 1:1 to `ir::BinKind`.
  bool is_wildcard = false;
  ExprPtr fixed_count;
  std::vector<AstBinRange> ranges;
  ExprPtr set_expr;  ///< Optional `set_covergroup_expression` RHS (`bins b[] = my_q;`, §19.5.1.2).
  std::vector<std::vector<AstTransStep>> transitions;
  ExprPtr with_expr;
  ExprPtr iff_expr;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCovOptionAssign {
  bool is_type_option = false;
  std::string name;
  ExprPtr value;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCoverpointDecl {
  std::string name;
  ExprPtr expr;
  ExprPtr iff_expr;
  std::vector<AstBinDecl> bins;
  std::vector<AstCovOptionAssign> options;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCrossSelectExpr;
using AstCrossSelectExprPtr = std::unique_ptr<AstCrossSelectExpr>;

struct AstCrossBinsof {
  std::string coverpoint;
  std::string bin_name;
  bool has_intersect = false;
  std::vector<AstBinRange> intersect_ranges;
};

struct AstCrossNot {
  AstCrossSelectExprPtr operand;
};

struct AstCrossBinOp {
  bool is_or = false;  ///< `false` = `&&`, `true` = `||`.
  AstCrossSelectExprPtr lhs;
  AstCrossSelectExprPtr rhs;
};

struct AstCrossSelectExpr {
  std::variant<AstCrossBinsof, AstCrossNot, AstCrossBinOp> node;
};

struct AstCrossBinDecl {
  std::string name;
  uint8_t kind = 0;  ///< `0`=explicit, `4`=ignore, `5`=illegal (matches `ir::BinKind`).
  AstCrossSelectExprPtr select;
  ExprPtr select_expr;   ///< Optional expression/function-call RHS (IEEE §19.6.1.2).
  ExprPtr with_expr;     ///< Optional `with (expr)` clause on cross bins.
  ExprPtr matches_expr;  ///< Optional `matches expr` clause on cross bins.
  ExprPtr iff_expr;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCrossDecl {
  std::string name;
  std::vector<std::string> coverpoints;
  ExprPtr iff_expr;
  std::vector<AstCrossBinDecl> bins;
  std::vector<AstCovOptionAssign> options;
  std::vector<TypedefDecl> typedefs;
  std::vector<SubprogramDecl> functions;
  SourceLoc loc = SourceLoc::Unknown();
};

struct CovergroupDecl {
  std::string name;
  bool is_extends = false;  ///< True for IEEE 1800-2023 §19.3 `covergroup extends cg;`.
  CompactVector<SubprogramArg> args;
  CompactVector<SubprogramArg> sample_args;
  CompactOptional<EventControl> event;
  CompactVector<AstCovOptionAssign> options;
  CompactVector<TypedefDecl> typedefs;
  CompactVector<SubprogramDecl> functions;
  CompactVector<AstCoverpointDecl> coverpoints;
  CompactVector<AstCrossDecl> crosses;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Base or implemented interface class reference (`extends A, B#(T)` / `implements I1, I2#(T)`).
struct ClassBaseRef {
  std::string name;
  CompactVector<ClassParamArg> param_args;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ClassDecl {
  std::string name;
  CompactString base_name;
  CompactVector<ClassParamArg> base_param_args;
  bool is_virtual = false;
  bool is_interface_class = false;
  OverrideSpecifiers override_specs{};
  CompactVector<ClassBaseRef> extra_bases;
  CompactVector<ClassBaseRef> implements_list;
  CompactVector<ImportDecl> imports;
  CompactVector<ParamDecl> params;
  CompactVector<ParamDecl> local_params;
  CompactVector<TypedefDecl> typedefs;
  CompactVector<VarDecl> fields;
  CompactVector<SubprogramDecl> methods;
  CompactVector<ConstraintDecl> constraints;
  CompactVector<CovergroupDecl> covergroups;
  CompactVector<ClassDecl> nested_classes;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};

  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

inline constexpr uint32_t kSvaUnbounded = 0xFFFF'FFFFu;

/// Local variable assignment inside a sequence match item `(expr, v = data)`.
struct SvaLocalAssignAst {
  std::string var_name;
  std::optional<BinaryOp> compound_op;
  ExprPtr rhs;
  SourceLoc loc = SourceLoc::Unknown();
};

enum class SvaRepeatKind : uint8_t {
  kNone = 0,
  kConsecutive,     ///< `[*m:n]` / `[*m:$]`
  kGoto,            ///< `[->m:n]`
  kNonConsecutive,  ///< `[=m:n]`
};

struct SvaSeqExpr;
using SvaSeqExprPtr = std::unique_ptr<SvaSeqExpr>;

/// Full IEEE 1800-2023 §16.9 sequence expression AST.
struct SvaSeqExpr {
  enum class Kind : uint8_t {
    kBool,        ///< Boolean expression or named sequence call.
    kConcat,      ///< `lhs ##[min:max] rhs` (`lhs` may be null for leading delay).
    kRepeat,      ///< `lhs [*m:n]` / `[->m:n]` / `[=m:n]`.
    kThroughout,  ///< `expr throughout rhs`.
    kIntersect,   ///< `lhs intersect rhs`.
    kWithin,      ///< `lhs within rhs`.
    kAnd,         ///< `lhs and rhs`.
    kOr,          ///< `lhs or rhs`.
    kMatchItem,   ///< `(lhs, local_assigns..., calls...)`.
    kClocked,     ///< `@(event) lhs` (IEEE 1800-2023 §16.13 multi-clock sequence).
  };
  Kind kind = Kind::kBool;
  ExprPtr expr;
  SvaSeqExprPtr lhs;
  SvaSeqExprPtr rhs;
  uint32_t min_val = 0;
  uint32_t max_val = 0;
  ExprPtr min_expr;
  ExprPtr max_expr;
  SvaRepeatKind repeat_kind = SvaRepeatKind::kNone;
  std::vector<SvaLocalAssignAst> match_items;
  std::vector<ExprPtr> match_calls;         ///< Sequence match-item subroutine calls (§16.11).
  std::optional<EventControl> clock_event;  ///< Explicit clock on `kClocked` (§16.13).
  SourceLoc loc = SourceLoc::Unknown();
};

struct SvaPropExpr;
using SvaPropExprPtr = std::unique_ptr<SvaPropExpr>;

/// Full IEEE 1800-2023 §16.12 property expression AST.
struct SvaPropExpr {
  enum class Kind : uint8_t {
    kSequence,        ///< Sequence promoted to property.
    kOverlapImpl,     ///< `seq |-> rhs`
    kNonOverlapImpl,  ///< `seq |=> rhs`
    kNot,             ///< `not lhs`
    kAnd,             ///< `lhs and rhs`
    kOr,              ///< `lhs or rhs`
    kIff,             ///< `lhs iff rhs` (§16.12.8)
    kImplies,         ///< `lhs implies rhs` (§16.12.7)
    kNexttime,        ///< `nexttime [n] lhs` (§16.12.10)
    kSNexttime,       ///< `s_nexttime [n] lhs` (§16.12.10)
    kIfElse,          ///< `if (cond) lhs [else rhs]`
    kAcceptOn,        ///< `accept_on (cond) lhs` (async)
    kRejectOn,        ///< `reject_on (cond) lhs` (async)
    kSyncAcceptOn,    ///< `sync_accept_on (cond) lhs` (sync)
    kSyncRejectOn,    ///< `sync_reject_on (cond) lhs` (sync)
    kAlways,          ///< `always [[m:n]] lhs`
    kSAlways,         ///< `s_always [m:n] lhs` (strong bounded, §16.12.11)
    kSEventually,     ///< `s_eventually [[m:n]] lhs` (strong)
    kEventually,      ///< `eventually [m:n] lhs` (weak bounded)
    kUntil,           ///< `lhs until rhs` (weak non-overlapping)
    kSUntil,          ///< `lhs s_until rhs` (strong non-overlapping)
    kUntilWith,       ///< `lhs until_with rhs` (weak overlapping)
    kSUntilWith,      ///< `lhs s_until_with rhs` (strong overlapping)
    kClocked,         ///< `@(event) lhs` (IEEE 1800-2023 §16.13 multi-clock property)
  };
  Kind kind = Kind::kSequence;
  bool is_strong = false;
  bool has_range = false;
  uint32_t range_min = 0;
  uint32_t range_max = kSvaUnbounded;
  ExprPtr range_min_expr;
  ExprPtr range_max_expr;
  SvaSeqExprPtr seq;
  ExprPtr cond;
  SvaPropExprPtr lhs;
  SvaPropExprPtr rhs;
  std::optional<EventControl> clock_event;  ///< Explicit clock on `kClocked` (§16.13).
  SourceLoc loc = SourceLoc::Unknown();
};

/// One step in an SVA sequence expression (`expr`, `##N expr`, `##[m:n] expr`).
struct SvaSeqStep {
  uint32_t min_delay = 0;  ///< Cycle delay from previous step (`0` for first step).
  uint32_t max_delay = 0;  ///< Equal to `min_delay` for fixed `##N`.
  ExprPtr min_delay_expr;
  ExprPtr max_delay_expr;
  ExprPtr expr;
  std::string seq_ref;  ///< Non-empty when referencing a named `sequence`.
  std::vector<ExprPtr> seq_args;
};

enum class SvaImplicationKind : uint8_t {
  kNone = 0,
  kOverlap,     ///< `|->`
  kNonOverlap,  ///< `|=>`
};

struct SvaPropertyExpr {
  CompactOptional<EventControl> clock_event;
  ExprPtr disable_iff;
  CompactString ref_name;  ///< Non-empty when invoking a named `property` / `sequence`.
  CompactVector<ExprPtr> ref_args;
  SvaImplicationKind implication = SvaImplicationKind::kNone;
  CompactVector<SvaSeqStep> antecedent;
  CompactVector<SvaSeqStep> consequent;
  SvaPropExprPtr root_prop;  ///< Full recursive IEEE 1800 §16.12 property AST.
  SvaSeqExprPtr root_seq;    ///< Full recursive IEEE 1800 §16.9 sequence AST (for `sequence`).
};

struct SvaNamedDecl {
  bool is_sequence = false;  ///< `true` = `sequence`, `false` = `property`.
  std::string name;
  CompactVector<std::string> formal_args;
  CompactVector<VarDecl> local_vars;  ///< Sequence/property local variables (§16.10).
  SvaPropertyExpr body;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ConcurrentAssertDecl {
  enum class Kind : uint8_t { kAssert, kAssume, kCover, kRestrict };
  Kind kind = Kind::kAssert;
  CompactString label;
  SvaPropertyExpr prop;
  StmtPtr pass_stmt;
  StmtPtr fail_stmt;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §31 system timing check kind inside a `specify ... endspecify` block.
enum class TimingCheckKind : uint8_t {
  kSetup = 0,
  kHold,
  kSetuphold,
  kRecovery,
  kRemoval,
  kRecrem,
  kWidth,
  kPeriod,
  kSkew,
  kTimeskew,
  kFullskew,
  kNochange,
};

/// Edge-qualified terminal event inside a Clause 31 timing check
/// (`[posedge | negedge | edge [...]] terminal [&&& condition]`).
struct TimingCheckEvent {
  enum class Edge : uint8_t { kNone = 0, kPosedge, kNegedge, kEdge };
  Edge edge = Edge::kNone;
  std::string signal;
  std::string condition;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §31.2–§31.9 system timing check AST node preserving notifier (§31.4) and
/// delayed reference/data signals (§31.9) on `$setuphold` and `$recrem`.
struct TimingCheckDecl {
  TimingCheckKind kind = TimingCheckKind::kSetup;
  TimingCheckEvent reference_event;
  std::optional<TimingCheckEvent> data_event;
  ExprPtr limit1;
  ExprPtr limit2;
  std::string notifier;
  SourceLoc notifier_loc = SourceLoc::Unknown();
  std::string timestamp_condition;
  std::string timecheck_condition;
  std::string delayed_reference;
  SourceLoc delayed_reference_loc = SourceLoc::Unknown();
  std::string delayed_data;
  SourceLoc delayed_data_loc = SourceLoc::Unknown();
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30.5/§30.7 `specparam` / `PATHPULSE$` declaration inside `specify`.
struct SpecparamDecl {
  std::string name;
  bool is_pathpulse = false;
  std::string value_text;
  ExprPtr value_expr;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30.4 module path declaration inside `specify`.
struct SpecifyPathDecl {
  bool is_full = false;  ///< `true` for `*>`, `false` for `=>`.
  TimingCheckEvent::Edge edge = TimingCheckEvent::Edge::kNone;
  bool is_ifnone = false;
  std::string condition;
  std::vector<std::string> sources;
  std::vector<std::string> dests;
  std::string polarity;
  std::string delays_text;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30.7.4 pulse control directive inside `specify`.
struct PulseStyleDecl {
  enum class Kind : uint8_t { kOnevent, kOndetect, kShowcancelled, kNoshowcancelled };
  Kind kind = Kind::kOnevent;
  std::vector<std::string> outputs;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30–§31 `specify ... endspecify` block preserving specparams, module paths,
/// pulse styles, and all 12 system timing checks.
struct SpecifyBlockDecl {
  std::vector<SpecparamDecl> specparams;
  std::vector<SpecifyPathDecl> paths;
  std::vector<PulseStyleDecl> pulse_styles;
  std::vector<TimingCheckDecl> timing_checks;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single row of an IEEE 1800-2023 §29 User-Defined Primitive `table ... endtable`.
struct UdpTableRow {
  std::vector<std::string> inputs;
  std::string state;   ///< Empty for combinational UDPs.
  std::string output;  ///< `'0'`, `'1'`, `'x'`, or `'-'`.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Parsed UDP table & sequential metadata preserved on `ModuleDecl` when `is_primitive == true`.
struct UdpData {
  bool is_sequential = false;
  std::optional<char> initial_value;
  std::vector<UdpTableRow> rows;
};

using ModuleItemVariant =
    std::variant<ParamDecl, VarDecl, TypedefDecl, ImportDecl, PackageExportDecl, AliasDecl,
                 DefaultDisableIffDecl, ElabSeverityDecl, SubprogramDecl, DpiImportDecl,
                 ProcessDecl, ContinuousAssignDecl, GateInstDecl, ModuleInstDecl, BindDecl,
                 DefparamDecl, GenvarDecl, GenerateIfDecl, GenerateForDecl, ModportDecl,
                 ClockingDecl, ClassDecl, ConstraintDecl, CovergroupDecl, SvaNamedDecl,
                 ConcurrentAssertDecl, SpecifyBlockDecl>;

struct ModuleItem {
  ModuleItemVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

static_assert(sizeof(ModuleItem) <= 288 + (6 * kExtraStdStringBytes) + (6 * kExtraStdVecBytes),
              "ModuleItem must remain compact");

struct ModuleDecl {
  bool is_interface = false;
  bool is_program = false;
  bool is_checker = false;
  bool is_primitive = false;  ///< True for IEEE 1800-2023 §29 User-Defined Primitive (`primitive`).
  bool is_nested = false;
  bool is_automatic = false;  ///< True when declared `module/interface/program automatic`.
  bool is_extern = false;    ///< True for IEEE 1800-2023 §23.2.1 `extern module/interface/program`.
  bool is_cell = false;      ///< True when declared inside IEEE 1800-2023 §22.10 `` `celldefine ``.
  std::string library_name;  ///< Optional IEEE 1800-2023 §33 logical library name (empty = "work").
  /// Resolved IEEE 1800-2023 §3.14.2 / §22.7 timescale (`timeunit`/`timeprecision` or `` `timescale
  /// ``).
  std::optional<Timescale> timescale;
  /// Non-zero when loaded under `-sfcu` (`--separate-units`) to identify this module's isolated
  /// `$unit`.
  uint32_t compilation_unit_id = 0;
  std::string name;
  std::vector<ParamDecl> params;
  std::vector<PortDecl> ports;
  std::vector<ModuleItem> items;
  std::optional<UdpData> udp;  ///< Preserved IEEE §29 UDP table when `is_primitive == true`.
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};

  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

struct PackageDecl {
  bool is_automatic = false;  ///< True when declared `package automatic`.
  std::string name;
  std::vector<ModuleItem> items;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};

  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

/// Top-level parsed compilation unit.
struct CompilationUnit {
  Timescale timescale{};
  std::optional<int32_t> unit_timeunit_exp;  ///< Compilation-unit `timeunit` exponent (if any).
  std::optional<int32_t>
      unit_timeprecision_exp;            ///< Compilation-unit `timeprecision` exponent (if any).
  std::string default_nettype = "wire";  ///< Active IEEE 1800 §22.8 `` `default_nettype ``.
  std::vector<PackageDecl> packages;
  std::vector<ModuleDecl> modules;     ///< Includes `module`, `interface`, and `program`.
  std::vector<ModuleItem> unit_items;  ///< `$unit` typedefs, classes, imports, DPI decls.
  /// Per-file isolated `$unit` items when loaded under `-sfcu` (`compilation_unit_id = idx + 1`).
  std::vector<std::vector<ModuleItem>> isolated_unit_items;
  std::vector<ConfigDecl> configs;  ///< Clause 33 `config ... endconfig` declarations.
};

}  // namespace sv::syntax
