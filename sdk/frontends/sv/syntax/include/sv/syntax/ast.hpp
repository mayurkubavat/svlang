/// @file
/// @brief Self-Documenting IEEE 1800-2023 SystemVerilog AST
///
///
/// HOW THIS MODULE WORKS
/// ---------------------
/// Clean, readable AST nodes representing IEEE 1800-2023 synthesis + simulation-only
/// HVL designs (modules, interfaces, modports, clocking blocks, packages, classes,
/// functions/tasks, packed structs, enums, unpacked/dynamic/queue/assoc arrays,
/// gate primitives, DPI-C imports/exports).
///
/// Ownership model:
///   Expressions (`Expr`) and statements (`Stmt`) are heap-linked via
///   `std::unique_ptr` inside `CompilationUnit` so every node is value-semantic,
///   ASan/UBSan-verified, and trivial to traverse with `std::visit` — zero raw
///   owning pointers and zero RTTI (`-fno-rtti`).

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

/// Type alias `ExprPtr`.
using ExprPtr = std::unique_ptr<Expr>;
/// Type alias `StmtPtr`.
using StmtPtr = std::unique_ptr<Stmt>;

// =============================================================================
// 1. Data Types & Dimensions (IEEE 1800-2023 §6, §7)
// =============================================================================

/// Enumeration `NetKind`.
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

/// Represents `DriveStrengthSpec` (drive strength spec).
struct DriveStrengthSpec {
  /// Strength0.
  DriveStrength strength0 = DriveStrength::kNone;
  /// Strength1.
  DriveStrength strength1 = DriveStrength::kNone;
  /// Returns `true` when empty.
  [[nodiscard]] bool Empty() const noexcept {
    return strength0 == DriveStrength::kNone && strength1 == DriveStrength::kNone;
  }
  /// Equality comparison operator.
  bool operator==(const DriveStrengthSpec&) const noexcept = default;
};

/// IEEE 1800-2023 §6.6.4 `trireg` capacitive charge strength.
enum class ChargeStrength : uint8_t {
  kNone = 0,
  kSmall,
  kMedium,
  kLarge,
};

/// Enumeration `PortDir`.
enum class PortDir : uint8_t {
  kNone = 0,
  kInput,
  kOutput,
  kInout,
  kRef,
};

/// Enumeration `BaseTypeKind`.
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
  /// Enumeration `Kind`.
  enum class Kind : uint8_t {
    kRange,        ///< `[msb:lsb]`
    kSize,         ///< `[size]` (equivalent to `[0:size-1]` for unpacked)
    kDynamic,      ///< `[]`
    kQueue,        ///< `[$]` or `[$:bound]`
    kAssociative,  ///< `[key_type]` or `[*]`
  };

  /// Discriminator kind tag.
  Kind kind = Kind::kRange;
  ExprPtr msb;  ///< Or size / queue bound.
  /// Least-significant bit index.
  ExprPtr lsb;
  std::string
      assoc_key_type;  ///< Key type name for associative arrays (`"int"`, `"string"`, `"*"`).
};

/// Enumeration `AstRandQual`.
enum class AstRandQual : uint8_t {
  kNone = 0,
  kRand,
  kRandc,
};

/// Represents `StructFieldDecl` (struct field decl).
struct StructFieldDecl {
  /// Associated data type.
  std::unique_ptr<DataType> type;
  /// Identifier name.
  std::string name;
  /// Unpacked array range dimensions.
  CompactVector<RangeDim> unpacked_dims;
  /// Default init.
  ExprPtr default_init;
  /// Rand qual.
  AstRandQual rand_qual = AstRandQual::kNone;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `EnumMemberDecl` (enum member decl).
struct EnumMemberDecl {
  /// Identifier name.
  std::string name;
  ExprPtr value;        ///< Optional explicit initializer.
  ExprPtr range_start;  ///< Optional parameterized enum range `[N]` or `[lo:hi]` start (§6.19.2).
  ExprPtr range_end;    ///< Optional parameterized enum range `[lo:hi]` end (null for `[N]`).
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `ClassParamArg` (class param arg).
struct ClassParamArg {
  CompactString param_name;  ///< Empty for positional `#(int, 8)`, set for `.T(int)`.
  /// Flag indicating whether is type.
  bool is_type = false;
  /// Type val.
  std::unique_ptr<DataType> type_val;
  /// Expr val.
  ExprPtr expr_val;
};

/// Represents `ScopeSegment` (scope segment).
struct ScopeSegment {
  /// Identifier name.
  std::string name;
  /// Param args.
  CompactVector<ClassParamArg> param_args;
};

/// Represents `DataType` (data type).
struct DataType {
  /// Discriminator kind tag.
  BaseTypeKind kind = BaseTypeKind::kLogic;
  /// Net type kind (`wire`, `tri`, etc.).
  NetKind net_kind = NetKind::kNone;
  /// Drive strength.
  DriveStrengthSpec drive_strength{};
  /// Charge strength.
  ChargeStrength charge_strength = ChargeStrength::kNone;
  /// True when packed.
  bool is_packed = false;
  /// True when interpreted as signed.
  bool is_signed = false;
  /// Explicit unsigned.
  bool explicit_unsigned = false;
  bool is_shortreal = false;  ///< True for 32-bit IEEE-754 `shortreal`.
  bool is_realtime = false;   ///< True for `realtime` (disallowed as DPI return type, §35.5.5).
  bool is_vectored = false;   ///< Packed net must be used as a whole (§6.9.2).
  bool is_type_op = false;    ///< True when parsed from `type(expr_or_type)` (§6.23).
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  CompactString type_name;     ///< For `kNamed` or `kVirtualInterface` (interface name).
  CompactString modport_name;  ///< Optional `.modport` on `virtual interface` or interface port.
  CompactString package_name;  ///< Optional `pkg::type_name` (or unparameterized 1st prefix).
  CompactVector<ScopeSegment>
      scope_segments;  ///< Per-segment `[Outer#(4)::Inner#(8)::...]` class scopes before `::`.
  CompactVector<ClassParamArg> class_param_args;  ///< Parameterized class args `#(T, N)`.
  /// Packed array range dimensions.
  CompactVector<RangeDim> packed_dims;
  /// Resolved struct or union member fields.
  CompactVector<StructFieldDecl> struct_fields;
  /// Enum members.
  CompactVector<EnumMemberDecl> enum_members;
  std::unique_ptr<DataType> enum_base;  ///< Optional base type for `enum logic [1:0] { ... }`.
  ExprPtr type_op_expr;                 ///< Expression operand for `type(expr)` (§6.23).
};

// =============================================================================
// 2. Expressions (IEEE 1800-2023 §11)
// =============================================================================

/// Enumeration `UnaryOp`.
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

/// Enumeration `BinaryOp`.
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

/// Represents `IntLiteralExpr` (int literal expr).
struct IntLiteralExpr {
  std::string raw;  ///< Preserved IEEE literal text (e.g., `"8'hA5"`, `"'0"`, `"42"`).
};
/// Represents `RealLiteralExpr` (real literal expr).
struct RealLiteralExpr {
  /// Associated value payload.
  double value = 0.0;
};
/// Represents `TimeLiteralExpr` (time literal expr).
struct TimeLiteralExpr {
  std::string raw;  ///< e.g., `"10ns"`, `"1step"`.
};
/// Represents `StringLiteralExpr` (string literal expr).
struct StringLiteralExpr {
  /// Associated value payload.
  std::string value;
};
struct DollarExpr {};
struct NullExpr {};
struct ThisExpr {};
struct SuperExpr {};

/// Represents `IdentExpr` (ident expr).
struct IdentExpr {
  CompactString package_scope;  ///< Optional simple `pkg::` qualifier.
  CompactVector<ScopeSegment>
      scope_chain;  ///< Full `A#(T)::B::` chain when parameterized or nested.
  /// Identifier name.
  std::string name;
};

/// Represents `MemberExpr` (member expr).
struct MemberExpr {
  /// Base expression or base class name.
  ExprPtr base;
  /// Member.
  std::string member;
};

/// Represents `IndexExpr` (index expr).
struct IndexExpr {
  /// Base expression or base class name.
  ExprPtr base;
  /// Index expression or 0-based position.
  ExprPtr index;
};

/// Enumeration `SliceKind`.
enum class SliceKind : uint8_t {
  kConstRange,    ///< `a[hi:lo]`
  kIndexedPlus,   ///< `a[base+:width]`
  kIndexedMinus,  ///< `a[base-:width]`
};

/// Represents `SliceExpr` (slice expr).
struct SliceExpr {
  /// Base expression or base class name.
  ExprPtr base;
  /// Discriminator kind tag.
  SliceKind kind = SliceKind::kConstRange;
  ExprPtr lhs;  ///< `hi` or `base`.
  ExprPtr rhs;  ///< `lo` or `width`.
};

/// Represents `ConcatExpr` (concat expr).
struct ConcatExpr {
  /// Contained element expressions or entries.
  std::vector<ExprPtr> elements;
};

/// Represents `ReplicateExpr` (replicate expr).
struct ReplicateExpr {
  /// Element or iteration count.
  ExprPtr count;
  /// Contained element expressions or entries.
  std::vector<ExprPtr> elements;
};

/// Represents `PatternItem` (pattern item).
struct PatternItem {
  std::optional<std::string> key;  ///< `std::nullopt` = positional, `"default"` = default key.
  /// Optional constant/index key expression for keyed array patterns (`ENUM_A: v`, `pkg::E: v`).
  ExprPtr key_expr;
  /// True only for IEEE 1800-2023 §10.9.1 assignment-pattern replication `'{N{a, b}}`.
  bool is_replication = false;
  /// Associated value payload.
  ExprPtr value;
};

/// Represents `AssignPatternExpr` (assign pattern expr).
struct AssignPatternExpr {
  CompactString target_type;                   ///< Optional type name (`s_t'{...}`).
  CompactString package_scope;                 ///< Optional `pkg::` (`pkg::s_t'{...}`).
  CompactVector<ScopeSegment> scope_chain;     ///< Full scope chain when parameterized.
  std::unique_ptr<DataType> target_data_type;  ///< Optional builtin/complex type (`int'{...}`).
  ExprPtr size_expr;                           ///< Optional size/count prefix (`4'{...}`).
  /// Contained declaration or clause items.
  CompactVector<PatternItem> items;
};

/// Represents `UnaryExpr` (unary expr).
struct UnaryExpr {
  /// Operator kind tag.
  UnaryOp op = UnaryOp::kPlus;
  /// Unary or cast operand expression.
  ExprPtr operand;
};

/// Represents `BinaryExpr` (binary expr).
struct BinaryExpr {
  /// Operator kind tag.
  BinaryOp op = BinaryOp::kAdd;
  /// Left-hand side expression or operand.
  ExprPtr lhs;
  /// Right-hand side expression or operand.
  ExprPtr rhs;
};

/// Represents `TernaryExpr` (ternary expr).
struct TernaryExpr {
  /// Condition expression.
  ExprPtr cond;
  /// Then expr.
  ExprPtr then_expr;
  /// Else expr.
  ExprPtr else_expr;
};

/// Represents `InsideRange` (inside range).
struct InsideRange {
  /// Low.
  ExprPtr low;
  ExprPtr high;                    ///< Non-null for `[low:high]` range inside `inside { ... }`.
  bool is_tol_plus_minus = false;  ///< `[val +:- tol]`
  bool is_tol_plus_pct = false;    ///< `[val +:% pct]`
};

/// Represents `InsideExpr` (inside expr).
struct InsideExpr {
  /// Associated value payload.
  ExprPtr value;
  /// Ranges.
  std::vector<InsideRange> ranges;
};

struct AstConstraintItem;

/// Represents `CallExpr` (call expr).
struct CallExpr {
  ExprPtr callee;  ///< `IdentExpr` (func/system task) or `MemberExpr` (`obj.method`).
  /// Argument list.
  CompactVector<ExprPtr> args;
  CompactVector<std::string> arg_names;  ///< Parallel to `args`; non-empty for `.arg(val)` calls.
  std::unique_ptr<EventControl> clocking_arg;  ///< Optional `@(event)` arg for `$past`/`$rose`/etc.
  /// With constraints.
  CompactVector<AstConstraintItem> with_constraints;
  CompactString array_with_iter;  ///< Iterator name (`"item"` or explicit `(x)`).
  ExprPtr array_with_expr;        ///< `with (expr)` predicate/key for §7.12 array methods.
  /// Flag indicating whether has with clause.
  bool has_with_clause = false;
  /// Flag indicating whether has array with.
  bool has_array_with = false;
};

/// Represents `CastExpr` (cast expr).
struct CastExpr {
  CompactString target_type;                ///< Type name, `"signed"`, `"unsigned"`, or empty.
  CompactString package_scope;              ///< Optional `pkg::` qualifier (`pkg::t'(x)`).
  CompactVector<ScopeSegment> scope_chain;  ///< Full scope chain when parameterized.
  std::unique_ptr<DataType>
      target_data_type;  ///< Full type for `int unsigned'(x)`, `logic [7:0]'(x)`.
  ExprPtr width_expr;    ///< Non-null for `N'(expr)`.
  /// Unary or cast operand expression.
  ExprPtr operand;
};

/// Represents `NewExpr` (new expr).
struct NewExpr {
  ExprPtr array_size;  ///< Non-null for `new[n]` dynamic array allocation.
  /// Argument list.
  CompactVector<ExprPtr> args;
  CompactVector<std::string> arg_names;  ///< Parallel to `args`; non-empty for `new(.field(val))`.
  CompactString class_scope;  ///< Non-empty for IEEE 1800-2023 §8.8 `D::new(...)` (target class).
  CompactVector<ScopeSegment> scope_chain;  ///< Full `pkg::D#(T)::new(...)` scope chain.
  bool is_shallow_copy = false;             ///< True for IEEE 1800-2023 §8.12 `new src`.
};

/// Explicit data-type argument expression (e.g. `$bits(byte)`, `$bits(logic [15:0])`).
struct TypeArgExpr {
  /// Associated data type.
  std::unique_ptr<DataType> type;
};

/// IEEE 1800-2023 §6.23 `type(data_type_or_expr)` expression operator.
struct TypeOpExpr {
  std::unique_ptr<DataType> data_type;  ///< Non-null when parsed as a data type.
  ExprPtr expr;                         ///< Non-null when parsed as an expression or named ref.
};

/// IEEE 1800-2023 §11.9 tagged union expression (`tagged Invalid`, `tagged Valid 42`).
struct TaggedExpr {
  /// Member.
  std::string member;
  ExprPtr value;  ///< Null for `void` members (e.g. `tagged Invalid`).
};

/// IEEE 1800-2023 §12.6 pattern-match expression (`u matches tagged Valid .v`).
struct MatchesExpr {
  /// Associated AST expression node.
  ExprPtr expr;
  /// Member.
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
  /// Contained element expressions or entries.
  CompactVector<ExprPtr> elements;
  bool is_left = false;  ///< `false` = `>>`, `true` = `<<`.
};

/// IEEE 1800-2023 §11.3.6 assignment operator inside an expression: `(a = b)`, `(a += 1)`.
struct AssignExpr {
  std::optional<BinaryOp> compound_op;  ///< `std::nullopt` for `=`, set for `+=`, `-=`, etc.
  /// Left-hand side expression or operand.
  ExprPtr lhs;
  /// Right-hand side expression or operand.
  ExprPtr rhs;
};

/// Type alias `ExprVariant`.
using ExprVariant =
    std::variant<IntLiteralExpr, RealLiteralExpr, TimeLiteralExpr, StringLiteralExpr, DollarExpr,
                 NullExpr, ThisExpr, SuperExpr, IdentExpr, MemberExpr, IndexExpr, SliceExpr,
                 ConcatExpr, ReplicateExpr, AssignPatternExpr, UnaryExpr, BinaryExpr, TernaryExpr,
                 InsideExpr, CallExpr, CastExpr, NewExpr, TypeArgExpr, TypeOpExpr, TaggedExpr,
                 MatchesExpr, StreamExpr, AssignExpr>;

/// Represents `Expr` (expr).
struct Expr {
  /// Variant payload holding the concrete AST node.
  ExprVariant node;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};

  /// Returns the closing source location of this AST node.
  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

// Compactness budget anchored to 24-byte std::string/std::vector (libc++), scaling cleanly
// for libstdc++ (32-byte std::string) and MSVC debug STL (40-byte std::string / 32-byte vector).
/// Constant `kExtraStdStringBytes` (extra std string bytes).
inline constexpr size_t kExtraStdStringBytes =
    sizeof(std::string) > 24 ? (sizeof(std::string) - 24) : 0;
/// Constant `kExtraStdVecBytes` (extra std vec bytes).
inline constexpr size_t kExtraStdVecBytes =
    sizeof(std::vector<int>) > 24 ? (sizeof(std::vector<int>) - 24) : 0;

static_assert(sizeof(Expr) <= 144 + (4 * kExtraStdStringBytes) + (4 * kExtraStdVecBytes),
              "Expr must remain compact");

// =============================================================================
// 3. Event Controls & Statements (IEEE 1800-2023 §9, §10, §12)
// =============================================================================

using sv::EdgeKind;

/// Represents `EventTerm` (event term).
struct EventTerm {
  /// Edge.
  EdgeKind edge = EdgeKind::kLevel;
  /// Associated AST expression node.
  ExprPtr expr;
  ExprPtr iff_expr;  ///< Optional IEEE 1800-2023 §9.4.2.3 / §14.3 `iff <cond>` guard expression.
};

/// Represents `EventControl` (event control).
struct EventControl {
  bool is_star = false;  ///< `@*` or `@(*)`
  /// Terms.
  std::vector<EventTerm> terms;
};

/// Represents `VarDecl` (var decl).
struct VarDecl {
  /// Associated data type.
  DataType type;
  /// Identifier name.
  std::string name;
  /// Unpacked array range dimensions.
  CompactVector<RangeDim> unpacked_dims;
  /// Init.
  ExprPtr init;
  /// Rand qual.
  AstRandQual rand_qual = AstRandQual::kNone;
  /// True when declared `static`.
  bool is_static = false;
  /// True when declared with `automatic` lifetime.
  bool is_automatic = false;
  /// True when declared `const`.
  bool is_const = false;
  /// True when declared `local`.
  bool is_local = false;
  /// True when declared `protected`.
  bool is_protected = false;
  /// True when lowered from a subprogram/block-local `parameter` or `localparam` declaration.
  bool is_localparam = false;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};

  /// Returns the closing source location of this AST node.
  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

/// Enumeration `AssignKind`.
enum class AssignKind : uint8_t {
  kBlocking,     ///< `=`
  kNonBlocking,  ///< `<=`
};

/// Enumeration `ForkJoinKind`.
enum class ForkJoinKind : uint8_t {
  kJoin,
  kJoinAny,
  kJoinNone,
};

/// Enumeration `CaseKind`.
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

/// Represents `ImportDecl` (import decl).
struct ImportDecl {
  /// Package name.
  std::string package_name;
  std::string symbol_name;  ///< `"*"` for wildcard `import pkg::*;`.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `BlockStmt` (block stmt).
struct BlockStmt {
  /// Optional statement or block label.
  CompactString label;
  /// Block-local `import pkg::*;` / `import pkg::sym;` declarations.
  CompactVector<ImportDecl> local_imports;
  /// Local typedefs.
  CompactVector<std::unique_ptr<TypedefDecl>> local_typedefs;
  /// Block-local variable declarations.
  CompactVector<VarDecl> local_vars;
  /// Statements executed sequentially in this block.
  std::vector<StmtPtr> stmts;
};

/// Represents `ForkStmt` (fork stmt).
struct ForkStmt {
  /// Optional statement or block label.
  CompactString label;
  /// Fork-block-local `import pkg::*;` / `import pkg::sym;` declarations.
  CompactVector<ImportDecl> local_imports;
  /// Locals.
  CompactVector<VarDecl> locals;
  /// Concurrent fork branch statements.
  CompactVector<StmtPtr> branches;
  /// Join kind.
  ForkJoinKind join_kind = ForkJoinKind::kJoin;
};

/// Represents `AssignStmt` (assign stmt).
struct AssignStmt {
  /// Left-hand side expression or operand.
  ExprPtr lhs;
  /// Right-hand side expression or operand.
  ExprPtr rhs;
  ExprPtr intra_delay;                     ///< Optional `#d` in `a = #5 b;`.
  ExprPtr intra_cycle_delay;               ///< Optional `##N` in `cb.a <= ##2 b;`.
  CompactOptional<EventControl> intra_ev;  ///< Optional `@(...)` in `a <= @(posedge clk) b;`.
  /// Discriminator kind tag.
  AssignKind kind = AssignKind::kBlocking;
  std::optional<BinaryOp> compound_op;  ///< Set for `+=`, `-=`, `&=`, etc.
};

/// Represents `ForceReleaseStmt` (force release stmt).
struct ForceReleaseStmt {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t { kForce, kRelease, kAssign, kDeassign };
  /// Discriminator kind tag.
  Kind kind = Kind::kForce;
  /// Left-hand side expression or operand.
  ExprPtr lhs;
  /// Right-hand side expression or operand.
  ExprPtr rhs;
};

/// Represents `ExprStmt` (expr stmt).
struct ExprStmt {
  ExprPtr expr;  ///< Task/function/system call or `i++`.
};

/// Represents `IfStmt` (if stmt).
struct IfStmt {
  /// Qualifier.
  CaseQualifier qualifier = CaseQualifier::kNone;
  /// Condition expression.
  ExprPtr cond;
  /// Statement executed when condition is true.
  StmtPtr then_branch;
  /// Optional statement executed when condition is false.
  StmtPtr else_branch;
};

/// Represents `CaseItem` (case item).
struct CaseItem {
  /// True for a `default` branch or entry.
  bool is_default = false;
  /// Case item match expressions.
  std::vector<ExprPtr> patterns;
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `CaseStmt` (case stmt).
struct CaseStmt {
  /// Discriminator kind tag.
  CaseKind kind = CaseKind::kCase;
  /// Qualifier.
  CaseQualifier qualifier = CaseQualifier::kNone;
  /// Selector.
  ExprPtr selector;
  /// Contained declaration or clause items.
  std::vector<CaseItem> items;
};

/// Represents `ForStmt` (for stmt).
struct ForStmt {
  /// Init vars.
  CompactVector<VarDecl> init_vars;
  /// Loop initialization statements.
  CompactVector<StmtPtr> init_stmts;
  /// Condition expression.
  ExprPtr cond;
  /// Loop step/increment statements.
  CompactVector<StmtPtr> step_stmts;
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `ForeachStmt` (foreach stmt).
struct ForeachStmt {
  /// Array expr.
  ExprPtr array_expr;
  /// Loop vars.
  std::vector<std::string> loop_vars;
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `WhileStmt` (while stmt).
struct WhileStmt {
  /// Flag indicating whether is do while.
  bool is_do_while = false;
  /// Condition expression.
  ExprPtr cond;
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `RepeatStmt` (repeat stmt).
struct RepeatStmt {
  /// Element or iteration count.
  ExprPtr count;
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `ForeverStmt` (forever stmt).
struct ForeverStmt {
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `DelayStmt` (delay stmt).
struct DelayStmt {
  /// Delay.
  ExprPtr delay;
  StmtPtr body;  ///< May be empty (`#5;`).
};

/// Represents `EventCtrlStmt` (event ctrl stmt).
struct EventCtrlStmt {
  /// Control.
  EventControl control;
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `WaitStmt` (wait stmt).
struct WaitStmt {
  /// Flag indicating whether is wait fork.
  bool is_wait_fork = false;
  /// Condition expression.
  ExprPtr cond;
  /// Contained statement or item body.
  StmtPtr body;
};

/// IEEE 1800-2023 §15.5.4 `wait_order (e1, e2, ...) [pass_stmt] [else fail_stmt]`.
struct WaitOrderStmt {
  /// Events.
  std::vector<ExprPtr> events;
  /// Optional action statement executed on pass.
  StmtPtr pass_stmt;
  /// Optional action statement executed on fail.
  StmtPtr fail_stmt;
};

/// Represents `DisableStmt` (disable stmt).
struct DisableStmt {
  /// Flag indicating whether is disable fork.
  bool is_disable_fork = false;
  /// Target block.
  std::string target_block;
};

/// Represents `TriggerStmt` (trigger stmt).
struct TriggerStmt {
  bool non_blocking = false;  ///< `->` vs `->>`
  ExprPtr delay;              ///< Optional `#delay` for `->> #delay ev;` (IEEE §15.5.1).
  /// Event expr.
  ExprPtr event_expr;
};

/// Represents `CycleDelayStmt` (cycle delay stmt).
struct CycleDelayStmt {
  ExprPtr cycles;  ///< `##N`
  /// Contained statement or item body.
  StmtPtr body;
};

/// Represents `ReturnStmt` (return stmt).
struct ReturnStmt {
  /// Associated value payload.
  ExprPtr value;
};
struct BreakStmt {};
struct ContinueStmt {};

/// Represents `ImmediateAssertStmt` (immediate assert stmt).
struct ImmediateAssertStmt {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t { kAssert, kAssume, kCover };
  /// Enumeration `DeferKind`.
  enum class DeferKind : uint8_t { kImmediate, kObserved, kFinal };
  /// Optional statement or block label.
  CompactString label;
  /// Condition expression.
  ExprPtr cond;
  /// Optional action statement executed on pass.
  StmtPtr pass_stmt;
  /// Optional action statement executed on fail.
  StmtPtr fail_stmt;
  /// Discriminator kind tag.
  Kind kind = Kind::kAssert;
  /// Defer kind.
  DeferKind defer_kind = DeferKind::kImmediate;
};

struct SvaPropertyExpr;

/// IEEE 1800-2023 §16.17 procedural `expect (property_spec) [pass_stmt] [else fail_stmt]`.
struct ExpectStmt {
  /// Overlay property name.
  std::unique_ptr<SvaPropertyExpr> prop;
  /// Optional action statement executed on pass.
  StmtPtr pass_stmt;
  /// Optional action statement executed on fail.
  StmtPtr fail_stmt;
};

/// IEEE 1800-2023 §17.3 procedural `checker` instantiation inside a loop or procedural block.
struct CheckerInstStmt {
  /// Checker name.
  std::string checker_name;
  /// Local instance identifier name.
  std::string inst_name;
  /// Port conns.
  std::vector<std::pair<std::string, ExprPtr>> port_conns;
};

/// Type alias `StmtVariant`.
using StmtVariant =
    std::variant<EmptyStmt, BlockStmt, ForkStmt, AssignStmt, ForceReleaseStmt, ExprStmt, IfStmt,
                 CaseStmt, ForStmt, ForeachStmt, WhileStmt, RepeatStmt, ForeverStmt, DelayStmt,
                 EventCtrlStmt, WaitStmt, WaitOrderStmt, DisableStmt, TriggerStmt, CycleDelayStmt,
                 ReturnStmt, BreakStmt, ContinueStmt, ImmediateAssertStmt, ExpectStmt,
                 CheckerInstStmt>;

/// Represents `Stmt` (stmt).
struct Stmt {
  /// Variant payload holding the concrete AST node.
  StmtVariant node;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};

  /// Returns the closing source location of this AST node.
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

/// Represents `ParamDecl` (param decl).
struct ParamDecl {
  /// Flag indicating whether is localparam.
  bool is_localparam = false;
  /// Flag indicating whether is type param.
  bool is_type_param = false;
  /// Flag indicating whether has default type.
  bool has_default_type = false;
  /// Type restriction.
  TypeParamRestriction type_restriction = TypeParamRestriction::kNone;
  /// Associated data type.
  DataType type;
  /// Identifier name.
  std::string name;
  /// Unpacked array range dimensions.
  CompactVector<RangeDim> unpacked_dims;
  /// Default value.
  ExprPtr default_value;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `PortDecl` (port decl).
struct PortDecl {
  /// Port direction (`input`, `output`, `inout`, `ref`).
  PortDir dir = PortDir::kNone;
  /// Associated data type.
  DataType type;
  /// Identifier name.
  std::string name;
  /// Unpacked array range dimensions.
  CompactVector<RangeDim> unpacked_dims;
  /// Default value.
  ExprPtr default_value;
  bool is_untyped = false;        ///< True for untyped `checker` formal arguments.
  bool has_explicit_dir = false;  ///< True if `input`/`output`/`inout`/`ref` appeared on this port.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `TypedefDecl` (typedef decl).
struct TypedefDecl {
  /// Associated data type.
  DataType type;
  /// Identifier name.
  std::string name;
  /// Unpacked array range dimensions.
  CompactVector<RangeDim> unpacked_dims;
  bool is_nettype = false;            ///< True for IEEE 1800-2023 §6.6.7 `nettype` declarations.
  CompactString nettype_resolve_fn;   ///< Optional `with [pkg::]resolve_fn` function name.
  CompactString nettype_resolve_pkg;  ///< Optional package qualifier on `resolve_fn`.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §26.6 package export declaration (`export pkg::sym;`, `export pkg::*;`,
/// `export *::*;`).
struct PackageExportDecl {
  std::string package_name;  ///< `"*"` for `export *::*;`.
  std::string symbol_name;   ///< `"*"` for wildcard `export pkg::*;` / `export *::*;`.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §10.11 net alias statement (`alias a = b [= c ...];`).
struct AliasDecl {
  /// Nets.
  CompactVector<ExprPtr> nets;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §16.15 `default disable iff expr;` declaration.
struct DefaultDisableIffDecl {
  /// Condition expression.
  ExprPtr cond;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §20.11 elaboration-time severity system task
/// (`$fatal`/`$error`/`$warning`/`$info`).
struct ElabSeverityDecl {
  /// Enumeration `Severity`.
  enum class Severity : uint8_t {
    kFatal = 0,
    kError = 1,
    kWarning = 2,
    kInfo = 3,
  };
  /// Diagnostic severity level.
  Severity severity = Severity::kError;
  /// Argument list.
  CompactVector<ExprPtr> args;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `SubprogramArg` (subprogram arg).
struct SubprogramArg {
  /// Port direction (`input`, `output`, `inout`, `ref`).
  PortDir dir = PortDir::kInput;
  /// True when declared `const`.
  bool is_const = false;
  /// Associated data type.
  DataType type;
  /// Identifier name.
  std::string name;
  /// Unpacked array range dimensions.
  CompactVector<RangeDim> unpacked_dims;
  /// Default value.
  ExprPtr default_value;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §8.20 / §8.21 / §18.5 override specifiers (`:initial`, `:extends`, `:final`).
struct OverrideSpecifiers {
  /// Flag indicating whether is initial.
  bool is_initial : 1 = false;
  /// Flag indicating whether is extends.
  bool is_extends : 1 = false;
  /// Flag indicating whether is final.
  bool is_final : 1 = false;

  /// Equality comparison operator.
  [[nodiscard]] bool operator==(const OverrideSpecifiers&) const noexcept = default;
};

/// Represents `SubprogramDecl` (subprogram decl).
struct SubprogramDecl {
  /// Return type.
  DataType return_type;
  /// Identifier name.
  std::string name;
  /// Argument list.
  CompactVector<SubprogramArg> args;
  /// Subprogram-local `import pkg::*;` / `import pkg::sym;` declarations.
  CompactVector<ImportDecl> local_imports;
  /// Local typedefs.
  CompactVector<TypedefDecl> local_typedefs;
  /// Block-local variable declarations.
  CompactVector<VarDecl> local_vars;
  /// Contained statement or item body.
  CompactVector<StmtPtr> body;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
  /// True for a `task`; false for a `function`.
  bool is_task : 1 = false;
  /// True when declared with `automatic` lifetime.
  bool is_automatic : 1 = false;
  /// Flag indicating whether has explicit static lifetime.
  bool has_explicit_static_lifetime : 1 = false;
  /// True when declared `virtual`.
  bool is_virtual : 1 = false;
  /// True when declared `static`.
  bool is_static : 1 = false;
  /// True when declared `extern`.
  bool is_extern : 1 = false;
  /// True when declared `pure`.
  bool is_pure : 1 = false;
  /// True when declared `local`.
  bool is_local : 1 = false;
  /// True when declared `protected`.
  bool is_protected : 1 = false;
  bool is_let : 1 = false;                ///< True for IEEE 1800-2023 §11.12 `let` declarations.
  bool has_default_ctor_arg : 1 = false;  ///< True for IEEE 1800-2023 §8.17 `function new(default);`.
  /// Override specs.
  OverrideSpecifiers override_specs{};

  /// Returns the closing source location of this AST node.
  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

/// Represents `DpiImportDecl` (dpi import decl).
struct DpiImportDecl {
  /// Flag indicating whether is export.
  bool is_export = false;
  /// True for a `task`; false for a `function`.
  bool is_task = false;
  /// Flag indicating whether is context.
  bool is_context = false;
  /// True when declared `pure`.
  bool is_pure = false;
  CompactString spec_string;  ///< DPI specification string (e.g., `"DPI-C"`, `"DPI"`).
  /// C name.
  CompactString c_name;
  /// Sv name.
  std::string sv_name;
  /// Return type.
  DataType return_type;
  /// Argument list.
  CompactVector<SubprogramArg> args;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Enumeration `ProcessKind`.
enum class ProcessKind : uint8_t {
  kInitial,
  kFinal,
  kAlways,
  kAlwaysComb,
  kAlwaysFf,
  kAlwaysLatch,
};

/// Represents `ProcessDecl` (process decl).
struct ProcessDecl {
  /// Discriminator kind tag.
  ProcessKind kind = ProcessKind::kInitial;
  /// Contained statement or item body.
  StmtPtr body;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `ContinuousAssignDecl` (continuous assign decl).
struct ContinuousAssignDecl {
  /// Left-hand side expression or operand.
  ExprPtr lhs;
  /// Right-hand side expression or operand.
  ExprPtr rhs;
  /// Delay.
  ExprPtr delay;
  /// Drive strength.
  DriveStrengthSpec drive_strength{};
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Enumeration `GateKind`.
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

/// Represents `GateInstDecl` (gate inst decl).
struct GateInstDecl {
  /// Discriminator kind tag.
  GateKind kind = GateKind::kBufif1;
  /// Drive strength.
  DriveStrengthSpec drive_strength{};
  std::string primitive_kw;  ///< Source gate/switch keyword (`"and"`, `"tran"`, `"pullup"`, ...).
  /// Local instance identifier name.
  std::string inst_name;
  std::optional<RangeDim> array_range;  ///< e.g. `bufif1 drv [3:0] (bus, din, oe);`
  std::vector<ExprPtr> terminals;       ///< `[output, input, (control)]`
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `NamedConn` (named conn).
struct NamedConn {
  bool is_wildcard = false;     ///< `.*`
  bool is_unconnected = false;  ///< Explicit empty connection `.port()` or empty positional slot.
  std::string port_name;        ///< Empty for positional connections.
  ExprPtr expr;                 ///< Null for `.name` implicit connection, `.port()`, or `.*`.
};

/// Represents `ModuleInstDecl` (module inst decl).
struct ModuleInstDecl {
  /// Referenced module, interface, or checker type name.
  std::string module_type;
  /// Local instance identifier name.
  std::string inst_name;
  /// Array range.
  std::optional<RangeDim> array_range;
  /// Param overrides.
  std::vector<NamedConn> param_overrides;
  /// Port conns.
  std::vector<NamedConn> port_conns;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `GenvarDecl` (genvar decl).
struct GenvarDecl {
  /// Names.
  std::vector<std::string> names;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `GenerateIfDecl` (generate if decl).
struct GenerateIfDecl {
  /// Condition expression.
  ExprPtr cond;
  /// Then label.
  std::string then_label;
  /// Then items.
  std::vector<ModuleItem> then_items;
  /// Else label.
  std::string else_label;
  /// Else items.
  std::vector<ModuleItem> else_items;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `GenerateForDecl` (generate for decl).
struct GenerateForDecl {
  /// Var name.
  std::string var_name;
  /// Init expr.
  ExprPtr init_expr;
  /// Cond expr.
  ExprPtr cond_expr;
  /// Step expr.
  ExprPtr step_expr;
  /// Block label.
  std::string block_label;
  /// Body items.
  std::vector<ModuleItem> body_items;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `ModportPort` (modport port).
struct ModportPort {
  /// Port direction (`input`, `output`, `inout`, `ref`).
  PortDir dir = PortDir::kInput;
  bool is_clocking = false;  ///< True for `modport tb(clocking cb, ...)`.
  /// Identifier name.
  std::string name;
};

/// Represents `ModportDecl` (modport decl).
struct ModportDecl {
  /// Identifier name.
  std::string name;
  /// Port declarations.
  std::vector<ModportPort> ports;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `ClockingSignalDecl` (clocking signal decl).
struct ClockingSignalDecl {
  /// Port direction (`input`, `output`, `inout`, `ref`).
  PortDir dir = PortDir::kInput;
  std::string skew_text;      ///< Input skew (or output skew when `dir == kOutput`).
  std::string out_skew_text;  ///< Optional output skew for `inout #in_skew #out_skew sig;`.
  /// Identifier name.
  std::string name;
  ExprPtr target_expr;  ///< Optional hierarchical alias `input sig = dut.sig;`.
};

/// Represents `ClockingDecl` (clocking decl).
struct ClockingDecl {
  bool is_default = false;        ///< True for `default clocking ...`.
  bool is_global = false;         ///< True for `global clocking ...` (§14.14).
  bool is_default_ref = false;    ///< True for `default clocking [scope.]cb;` reference.
  std::string default_ref_scope;  ///< Optional scope prefix in `default clocking bus.cb;`.
  /// Identifier name.
  std::string name;
  /// Event.
  EventControl event;
  /// Default input skew.
  std::string default_input_skew = "1step";
  /// Default output skew.
  std::string default_output_skew = "0";
  /// Signal declarations or references.
  std::vector<ClockingSignalDecl> signals;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §23.11 `bind target [: inst_list] mod_type [#(params)] inst_name (ports);`.
struct BindDecl {
  std::string target_scope;                   ///< Module name or hierarchical instance path.
  std::vector<std::string> target_instances;  ///< Optional `: u0, u1` filter for module targets.
  ModuleInstDecl inst;                        ///< Bound module/checker/interface instantiation.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single hierarchical parameter override entry inside a `defparam` statement (§23.10.1).
struct DefparamOverride {
  /// Target path.
  std::string target_path;
  /// Associated value payload.
  ExprPtr value;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §23.10.1 `defparam hier.path = expr [, ...];` module item.
struct DefparamDecl {
  /// Overrides.
  std::vector<DefparamOverride> overrides;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single configuration rule inside a `config ... endconfig` block (IEEE 1800-2023 Clause 33).
struct ConfigRuleDecl {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t {
    kDefaultLiblist,
    kInstanceUse,
    kInstanceLiblist,
    kCellUse,
    kCellLiblist,
  };
  /// Discriminator kind tag.
  Kind kind = Kind::kDefaultLiblist;
  /// Target.
  std::string target;
  /// Use lib.
  std::string use_lib;
  /// Use cell.
  std::string use_cell;
  /// Liblist.
  std::vector<std::string> liblist;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 Clause 33 `config ... endconfig` top-level declaration.
struct ConfigDecl {
  /// Identifier name.
  std::string name;
  /// Design cells.
  std::vector<std::pair<std::string, std::string>> design_cells;
  /// Rules.
  std::vector<ConfigRuleDecl> rules;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single weighted value or range inside `x dist { v := w, [lo:hi] :/ w }`.
struct AstDistItem {
  /// Low.
  ExprPtr low;
  ExprPtr high;  ///< Null for single value.
  /// Weight.
  ExprPtr weight;
  bool is_per_range = false;  ///< `false` for `:=`, `true` for `:/`.
  bool is_default = false;    ///< True for IEEE 1800-2023 §18.5.4 `default := w` / `default :/ w`.
};

/// Represents `AstConstraintExpr` (ast constraint expr).
struct AstConstraintExpr {
  /// Associated AST expression node.
  ExprPtr expr;
  /// Flag indicating whether is soft.
  bool is_soft = false;
  bool is_disable_soft = false;  ///< True for IEEE 1800-2023 §18.5.14.2 `disable soft <ref>;`.
};

/// Represents `AstDistConstraint` (ast dist constraint).
struct AstDistConstraint {
  /// Target.
  ExprPtr target;
  /// Contained declaration or clause items.
  std::vector<AstDistItem> items;
  /// Flag indicating whether is soft.
  bool is_soft = false;
};

/// Represents `AstSolveOrder` (ast solve order).
struct AstSolveOrder {
  /// Before.
  std::vector<std::string> before;
  /// After.
  std::vector<std::string> after;
  /// Parsed variable-reference AST expressions parallel 1:1 with `before`.
  std::vector<ExprPtr> before_exprs;
  /// Parsed variable-reference AST expressions parallel 1:1 with `after`.
  std::vector<ExprPtr> after_exprs;
};

/// Represents `AstImplicationConstraint` (ast implication constraint).
struct AstImplicationConstraint {
  /// Condition expression.
  ExprPtr cond;
  /// Contained statement or item body.
  std::vector<AstConstraintItem> body;
};

/// Represents `AstIfElseConstraint` (ast if else constraint).
struct AstIfElseConstraint {
  /// Condition expression.
  ExprPtr cond;
  /// Then body.
  std::vector<AstConstraintItem> then_body;
  /// Else body.
  std::vector<AstConstraintItem> else_body;
};

/// Represents `AstUniqueConstraint` (ast unique constraint).
struct AstUniqueConstraint {
  /// Targets.
  std::vector<ExprPtr> targets;
};

/// Represents `AstForeachConstraint` (ast foreach constraint).
struct AstForeachConstraint {
  /// Array name.
  std::string array_name;
  /// Array expr.
  ExprPtr array_expr;
  /// Iter var.
  std::string iter_var;
  /// Iter vars.
  std::vector<std::string> iter_vars;
  /// Contained statement or item body.
  std::vector<AstConstraintItem> body;
};

/// Type alias `AstConstraintItemVariant`.
using AstConstraintItemVariant =
    std::variant<AstConstraintExpr, AstDistConstraint, AstSolveOrder, AstImplicationConstraint,
                 AstIfElseConstraint, AstUniqueConstraint, AstForeachConstraint>;

/// Represents `AstConstraintItem` (ast constraint item).
struct AstConstraintItem {
  /// Variant payload holding the concrete AST node.
  AstConstraintItemVariant node;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `ConstraintDecl` (constraint decl).
struct ConstraintDecl {
  std::string class_scope;  ///< Non-empty for out-of-block `constraint Cls::cname { ... }`.
  /// Identifier name.
  std::string name;
  /// True when declared `static`.
  bool is_static = false;
  /// True when declared `extern`.
  bool is_extern = false;
  /// Flag indicating whether is soft.
  bool is_soft = false;
  /// Override specs.
  OverrideSpecifiers override_specs{};
  // is_extern also covers implicit prototypes. Only an explicit extern requires
  // a definition, while pure defers the constraint to a concrete subclass.
  /// Flag indicating whether has extern keyword.
  bool has_extern_keyword = false;
  /// True when declared `pure`.
  bool is_pure = false;
  /// Contained declaration or clause items.
  std::vector<AstConstraintItem> items;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// IEEE 1800-2023 §19 Functional Coverage AST (`covergroup`, `coverpoint`, `cross`)
// =============================================================================

/// Represents `AstBinRange` (ast bin range).
struct AstBinRange {
  /// Low.
  ExprPtr low;
  ExprPtr high;  ///< Non-null for `[low:high]`.
  /// Flag indicating whether is range.
  bool is_range = false;
  bool is_open_low = false;   ///< `[$:hi]`
  bool is_open_high = false;  ///< `[lo:$]`
};

/// Represents `AstTransStep` (ast trans step).
struct AstTransStep {
  /// Values.
  std::vector<AstBinRange> values;
  uint8_t repeat_kind = 0;  ///< `0`=none, `1`=`*`, `2`=`->`, `3`=`=`.
  /// Min rep.
  ExprPtr min_rep;
  /// Max rep.
  ExprPtr max_rep;
};

/// Represents `AstBinDecl` (ast bin decl).
struct AstBinDecl {
  /// Identifier name.
  std::string name;
  uint8_t kind = 0;  ///< Maps 1:1 to `ir::BinKind`.
  /// Flag indicating whether is wildcard.
  bool is_wildcard = false;
  /// Fixed count.
  ExprPtr fixed_count;
  /// Ranges.
  std::vector<AstBinRange> ranges;
  ExprPtr set_expr;  ///< Optional `set_covergroup_expression` RHS (`bins b[] = my_q;`, §19.5.1.2).
  /// Transitions.
  std::vector<std::vector<AstTransStep>> transitions;
  /// With expr.
  ExprPtr with_expr;
  /// Iff expr.
  ExprPtr iff_expr;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `AstCovOptionAssign` (ast cov option assign).
struct AstCovOptionAssign {
  /// Flag indicating whether is type option.
  bool is_type_option = false;
  /// Identifier name.
  std::string name;
  /// Associated value payload.
  ExprPtr value;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `AstCoverpointDecl` (ast coverpoint decl).
struct AstCoverpointDecl {
  /// Identifier name.
  std::string name;
  /// Associated AST expression node.
  ExprPtr expr;
  /// Iff expr.
  ExprPtr iff_expr;
  /// Bins.
  std::vector<AstBinDecl> bins;
  /// Configuration options.
  std::vector<AstCovOptionAssign> options;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCrossSelectExpr;
/// Type alias `AstCrossSelectExprPtr`.
using AstCrossSelectExprPtr = std::unique_ptr<AstCrossSelectExpr>;

/// Represents `AstCrossBinsof` (ast cross binsof).
struct AstCrossBinsof {
  /// Coverpoint.
  std::string coverpoint;
  /// Bin name.
  std::string bin_name;
  /// Flag indicating whether has intersect.
  bool has_intersect = false;
  /// Intersect ranges.
  std::vector<AstBinRange> intersect_ranges;
};

/// Represents `AstCrossNot` (ast cross not).
struct AstCrossNot {
  /// Unary or cast operand expression.
  AstCrossSelectExprPtr operand;
};

/// Represents `AstCrossBinOp` (ast cross bin op).
struct AstCrossBinOp {
  bool is_or = false;  ///< `false` = `&&`, `true` = `||`.
  /// Left-hand side expression or operand.
  AstCrossSelectExprPtr lhs;
  /// Right-hand side expression or operand.
  AstCrossSelectExprPtr rhs;
};

/// Represents `AstCrossSelectExpr` (ast cross select expr).
struct AstCrossSelectExpr {
  /// Variant payload holding the concrete AST node.
  std::variant<AstCrossBinsof, AstCrossNot, AstCrossBinOp> node;
};

/// Represents `AstCrossBinDecl` (ast cross bin decl).
struct AstCrossBinDecl {
  /// Identifier name.
  std::string name;
  uint8_t kind = 0;  ///< `0`=explicit, `4`=ignore, `5`=illegal (matches `ir::BinKind`).
  /// Select.
  AstCrossSelectExprPtr select;
  ExprPtr select_expr;   ///< Optional expression/function-call RHS (IEEE §19.6.1.2).
  ExprPtr with_expr;     ///< Optional `with (expr)` clause on cross bins.
  ExprPtr matches_expr;  ///< Optional `matches expr` clause on cross bins.
  /// Iff expr.
  ExprPtr iff_expr;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `AstCrossDecl` (ast cross decl).
struct AstCrossDecl {
  /// Identifier name.
  std::string name;
  /// Coverpoints.
  std::vector<std::string> coverpoints;
  /// Iff expr.
  ExprPtr iff_expr;
  /// Bins.
  std::vector<AstCrossBinDecl> bins;
  /// Configuration options.
  std::vector<AstCovOptionAssign> options;
  /// Typedefs.
  std::vector<TypedefDecl> typedefs;
  /// Functions.
  std::vector<SubprogramDecl> functions;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `CovergroupDecl` (covergroup decl).
struct CovergroupDecl {
  /// Identifier name.
  std::string name;
  bool is_extends = false;  ///< True for IEEE 1800-2023 §19.3 `covergroup extends cg;`.
  /// Argument list.
  CompactVector<SubprogramArg> args;
  /// Sample args.
  CompactVector<SubprogramArg> sample_args;
  /// Event.
  CompactOptional<EventControl> event;
  /// Configuration options.
  CompactVector<AstCovOptionAssign> options;
  /// Typedefs.
  CompactVector<TypedefDecl> typedefs;
  /// Functions.
  CompactVector<SubprogramDecl> functions;
  /// Coverpoints.
  CompactVector<AstCoverpointDecl> coverpoints;
  /// Crosses.
  CompactVector<AstCrossDecl> crosses;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Base or implemented interface class reference (`extends A, B#(T)` / `implements I1, I2#(T)`).
struct ClassBaseRef {
  /// Identifier name.
  std::string name;
  /// Param args.
  CompactVector<ClassParamArg> param_args;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `ClassDecl` (class decl).
struct ClassDecl {
  /// Identifier name.
  std::string name;
  /// Base class identifier name.
  CompactString base_name;
  /// Base param args.
  CompactVector<ClassParamArg> base_param_args;
  /// True when declared `virtual`.
  bool is_virtual = false;
  /// Flag indicating whether is interface class.
  bool is_interface_class = false;
  /// Override specs.
  OverrideSpecifiers override_specs{};
  /// Extra bases.
  CompactVector<ClassBaseRef> extra_bases;
  /// Implements list.
  CompactVector<ClassBaseRef> implements_list;
  /// Imports.
  CompactVector<ImportDecl> imports;
  /// Parameter list or map.
  CompactVector<ParamDecl> params;
  /// Local params.
  CompactVector<ParamDecl> local_params;
  /// Typedefs.
  CompactVector<TypedefDecl> typedefs;
  /// Fields.
  CompactVector<VarDecl> fields;
  /// Methods.
  CompactVector<SubprogramDecl> methods;
  /// Constraints.
  CompactVector<ConstraintDecl> constraints;
  /// Covergroups.
  CompactVector<CovergroupDecl> covergroups;
  /// Nested classes.
  CompactVector<ClassDecl> nested_classes;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};

  /// Returns the closing source location of this AST node.
  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

/// Constant `kSvaUnbounded` (sva unbounded).
inline constexpr uint32_t kSvaUnbounded = 0xFFFF'FFFFu;

/// Local variable assignment inside a sequence match item `(expr, v = data)`.
struct SvaLocalAssignAst {
  /// Var name.
  std::string var_name;
  /// Compound op.
  std::optional<BinaryOp> compound_op;
  /// Right-hand side expression or operand.
  ExprPtr rhs;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Enumeration `SvaRepeatKind`.
enum class SvaRepeatKind : uint8_t {
  kNone = 0,
  kConsecutive,     ///< `[*m:n]` / `[*m:$]`
  kGoto,            ///< `[->m:n]`
  kNonConsecutive,  ///< `[=m:n]`
};

struct SvaSeqExpr;
/// Type alias `SvaSeqExprPtr`.
using SvaSeqExprPtr = std::unique_ptr<SvaSeqExpr>;

/// Full IEEE 1800-2023 §16.9 sequence expression AST.
struct SvaSeqExpr {
  /// Enumeration `Kind`.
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
  /// Discriminator kind tag.
  Kind kind = Kind::kBool;
  /// Associated AST expression node.
  ExprPtr expr;
  /// Left-hand side expression or operand.
  SvaSeqExprPtr lhs;
  /// Right-hand side expression or operand.
  SvaSeqExprPtr rhs;
  /// Min val.
  uint32_t min_val = 0;
  /// Max val.
  uint32_t max_val = 0;
  /// Min expr.
  ExprPtr min_expr;
  /// Max expr.
  ExprPtr max_expr;
  /// Repeat kind.
  SvaRepeatKind repeat_kind = SvaRepeatKind::kNone;
  /// Match items.
  std::vector<SvaLocalAssignAst> match_items;
  std::vector<ExprPtr> match_calls;         ///< Sequence match-item subroutine calls (§16.11).
  std::optional<EventControl> clock_event;  ///< Explicit clock on `kClocked` (§16.13).
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

struct SvaPropExpr;
/// Type alias `SvaPropExprPtr`.
using SvaPropExprPtr = std::unique_ptr<SvaPropExpr>;

/// Full IEEE 1800-2023 §16.12 property expression AST.
struct SvaPropExpr {
  /// Enumeration `Kind`.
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
  /// Discriminator kind tag.
  Kind kind = Kind::kSequence;
  /// Flag indicating whether is strong.
  bool is_strong = false;
  /// Flag indicating explicit `strong(...)` or `weak(...)` wrapper.
  bool has_explicit_strength = false;
  /// Flag indicating whether has range.
  bool has_range = false;
  /// Range min.
  uint32_t range_min = 0;
  /// Range max.
  uint32_t range_max = kSvaUnbounded;
  /// Range min expr.
  ExprPtr range_min_expr;
  /// Range max expr.
  ExprPtr range_max_expr;
  /// Seq.
  SvaSeqExprPtr seq;
  /// Condition expression.
  ExprPtr cond;
  /// Left-hand side expression or operand.
  SvaPropExprPtr lhs;
  /// Right-hand side expression or operand.
  SvaPropExprPtr rhs;
  std::optional<EventControl> clock_event;  ///< Explicit clock on `kClocked` (§16.13).
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// One step in an SVA sequence expression (`expr`, `##N expr`, `##[m:n] expr`).
struct SvaSeqStep {
  uint32_t min_delay = 0;  ///< Cycle delay from previous step (`0` for first step).
  uint32_t max_delay = 0;  ///< Equal to `min_delay` for fixed `##N`.
  /// Min delay expr.
  ExprPtr min_delay_expr;
  /// Max delay expr.
  ExprPtr max_delay_expr;
  /// Associated AST expression node.
  ExprPtr expr;
  std::string seq_ref;  ///< Non-empty when referencing a named `sequence`.
  /// Seq args.
  std::vector<ExprPtr> seq_args;
};

/// Enumeration `SvaImplicationKind`.
enum class SvaImplicationKind : uint8_t {
  kNone = 0,
  kOverlap,     ///< `|->`
  kNonOverlap,  ///< `|=>`
};

/// Represents `SvaPropertyExpr` (sva property expr).
struct SvaPropertyExpr {
  /// Clock event.
  CompactOptional<EventControl> clock_event;
  /// Disable iff.
  ExprPtr disable_iff;
  CompactString ref_name;  ///< Non-empty when invoking a named `property` / `sequence`.
  /// Ref args.
  CompactVector<ExprPtr> ref_args;
  /// Implication.
  SvaImplicationKind implication = SvaImplicationKind::kNone;
  /// Antecedent.
  CompactVector<SvaSeqStep> antecedent;
  /// Consequent.
  CompactVector<SvaSeqStep> consequent;
  SvaPropExprPtr root_prop;  ///< Full recursive IEEE 1800 §16.12 property AST.
  SvaSeqExprPtr root_seq;    ///< Full recursive IEEE 1800 §16.9 sequence AST (for `sequence`).
};

/// Represents `SvaNamedDecl` (sva named decl).
struct SvaNamedDecl {
  bool is_sequence = false;  ///< `true` = `sequence`, `false` = `property`.
  /// Identifier name.
  std::string name;
  /// Formal args.
  CompactVector<std::string> formal_args;
  CompactVector<VarDecl> local_vars;  ///< Sequence/property local variables (§16.10).
  /// Contained statement or item body.
  SvaPropertyExpr body;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Represents `ConcurrentAssertDecl` (concurrent assert decl).
struct ConcurrentAssertDecl {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t { kAssert, kAssume, kCover, kRestrict };
  /// Discriminator kind tag.
  Kind kind = Kind::kAssert;
  /// Optional statement or block label.
  CompactString label;
  /// Overlay property name.
  SvaPropertyExpr prop;
  /// Optional action statement executed on pass.
  StmtPtr pass_stmt;
  /// Optional action statement executed on fail.
  StmtPtr fail_stmt;
  /// Source location in the compilation unit.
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
  /// Enumeration `Edge`.
  enum class Edge : uint8_t { kNone = 0, kPosedge, kNegedge, kEdge };
  /// Edge.
  Edge edge = Edge::kNone;
  /// Signal.
  std::string signal;
  /// Condition.
  std::string condition;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §31.2–§31.9 system timing check AST node preserving notifier (§31.4) and
/// delayed reference/data signals (§31.9) on `$setuphold` and `$recrem`.
struct TimingCheckDecl {
  /// Discriminator kind tag.
  TimingCheckKind kind = TimingCheckKind::kSetup;
  /// Reference event.
  TimingCheckEvent reference_event;
  /// Data event.
  std::optional<TimingCheckEvent> data_event;
  /// Limit1.
  ExprPtr limit1;
  /// Limit2.
  ExprPtr limit2;
  /// Notifier.
  std::string notifier;
  /// Notifier loc.
  SourceLoc notifier_loc = SourceLoc::Unknown();
  /// Timestamp condition.
  std::string timestamp_condition;
  /// Timecheck condition.
  std::string timecheck_condition;
  /// Delayed reference.
  std::string delayed_reference;
  /// Delayed reference loc.
  SourceLoc delayed_reference_loc = SourceLoc::Unknown();
  /// Delayed data.
  std::string delayed_data;
  /// Delayed data loc.
  SourceLoc delayed_data_loc = SourceLoc::Unknown();
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30.5/§30.7 `specparam` / `PATHPULSE$` declaration inside `specify`.
struct SpecparamDecl {
  /// Identifier name.
  std::string name;
  /// Flag indicating whether is pathpulse.
  bool is_pathpulse = false;
  /// Value text.
  std::string value_text;
  /// Value expr.
  ExprPtr value_expr;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30.4 module path declaration inside `specify`.
struct SpecifyPathDecl {
  bool is_full = false;  ///< `true` for `*>`, `false` for `=>`.
  /// Edge.
  TimingCheckEvent::Edge edge = TimingCheckEvent::Edge::kNone;
  /// Flag indicating whether is ifnone.
  bool is_ifnone = false;
  /// Condition.
  std::string condition;
  /// Sources.
  std::vector<std::string> sources;
  /// Dests.
  std::vector<std::string> dests;
  /// Polarity.
  std::string polarity;
  /// Delays text.
  std::string delays_text;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30.7.4 pulse control directive inside `specify`.
struct PulseStyleDecl {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t { kOnevent, kOndetect, kShowcancelled, kNoshowcancelled };
  /// Discriminator kind tag.
  Kind kind = Kind::kOnevent;
  /// Outputs.
  std::vector<std::string> outputs;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §30–§31 `specify ... endspecify` block preserving specparams, module paths,
/// pulse styles, and all 12 system timing checks.
struct SpecifyBlockDecl {
  /// Specparams.
  std::vector<SpecparamDecl> specparams;
  /// Paths.
  std::vector<SpecifyPathDecl> paths;
  /// Pulse styles.
  std::vector<PulseStyleDecl> pulse_styles;
  /// Timing checks.
  std::vector<TimingCheckDecl> timing_checks;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single row of an IEEE 1800-2023 §29 User-Defined Primitive `table ... endtable`.
struct UdpTableRow {
  /// Inputs.
  std::vector<std::string> inputs;
  std::string state;   ///< Empty for combinational UDPs.
  std::string output;  ///< `'0'`, `'1'`, `'x'`, or `'-'`.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Parsed UDP table & sequential metadata preserved on `ModuleDecl` when `is_primitive == true`.
struct UdpData {
  /// Flag indicating whether is sequential.
  bool is_sequential = false;
  /// Initial value.
  std::optional<char> initial_value;
  /// Rows.
  std::vector<UdpTableRow> rows;
};

/// Marker item preserving the source-order position of a non-ANSI port declaration in a module
/// body.
struct NonAnsiPortRef {
  /// Index into `ModuleDecl::ports`.
  size_t port_index = 0;
};

/// Type alias `ModuleItemVariant`.
using ModuleItemVariant =
    std::variant<ParamDecl, VarDecl, TypedefDecl, ImportDecl, PackageExportDecl, AliasDecl,
                 DefaultDisableIffDecl, ElabSeverityDecl, SubprogramDecl, DpiImportDecl,
                 ProcessDecl, ContinuousAssignDecl, GateInstDecl, ModuleInstDecl, BindDecl,
                 DefparamDecl, GenvarDecl, GenerateIfDecl, GenerateForDecl, ModportDecl,
                 ClockingDecl, ClassDecl, ConstraintDecl, CovergroupDecl, SvaNamedDecl,
                 ConcurrentAssertDecl, SpecifyBlockDecl, NonAnsiPortRef>;

/// Represents `ModuleItem` (module item).
struct ModuleItem {
  /// Variant payload holding the concrete AST node.
  ModuleItemVariant node;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

static_assert(sizeof(ModuleItem) <= 288 + (6 * kExtraStdStringBytes) + (6 * kExtraStdVecBytes),
              "ModuleItem must remain compact");

/// Represents `ModuleDecl` (module decl).
struct ModuleDecl {
  /// True for an `interface`; false for a `module`.
  bool is_interface = false;
  /// True for a `program` design element.
  bool is_program = false;
  /// True for a `checker` design element.
  bool is_checker = false;
  bool is_primitive = false;  ///< True for IEEE 1800-2023 §29 User-Defined Primitive (`primitive`).
  /// Flag indicating whether is nested.
  bool is_nested = false;
  bool is_automatic = false;  ///< True when declared `module/interface/program automatic`.
  bool is_extern = false;  ///< True for IEEE 1800-2023 §23.2.1 `extern module/interface/program`.
  bool is_cell = false;    ///< True when declared inside IEEE 1800-2023 §22.10 `` `celldefine ``.
  /// True when any non-ANSI port declaration (`input`/`output`/`inout`/`ref`) appears in the body.
  bool has_non_ansi_ports = false;
  /// True when the header included a `#(...)` parameter port list (even if empty `#()`).
  bool has_param_port_list = false;
  std::string library_name;  ///< Optional IEEE 1800-2023 §33 logical library name (empty = "work").
  /// Resolved IEEE 1800-2023 §3.14.2 / §22.7 timescale (`timeunit`/`timeprecision` or `` `timescale
  /// ``).
  std::optional<Timescale> timescale;
  /// Non-zero when loaded under `-sfcu` (`--separate-units`) to identify this module's isolated
  /// `$unit`.
  uint32_t compilation_unit_id = 0;
  /// Identifier name.
  std::string name;
  /// Parameter list or map.
  std::vector<ParamDecl> params;
  /// Port declarations.
  std::vector<PortDecl> ports;
  /// Contained declaration or clause items.
  std::vector<ModuleItem> items;
  std::optional<UdpData> udp;  ///< Preserved IEEE §29 UDP table when `is_primitive == true`.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};

  /// Returns the closing source location of this AST node.
  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

/// Represents `PackageDecl` (package decl).
struct PackageDecl {
  bool is_automatic = false;  ///< True when declared `package automatic`.
  /// Identifier name.
  std::string name;
  /// Contained declaration or clause items.
  std::vector<ModuleItem> items;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};

  /// Returns the closing source location of this AST node.
  [[nodiscard]] SourceLoc EndLoc() const noexcept { return span.end; }
};

/// Top-level parsed compilation unit.
struct CompilationUnit {
  /// Timescale.
  Timescale timescale{};
  std::optional<int32_t> unit_timeunit_exp;  ///< Compilation-unit `timeunit` exponent (if any).
  std::optional<int32_t>
      unit_timeprecision_exp;            ///< Compilation-unit `timeprecision` exponent (if any).
  std::string default_nettype = "wire";  ///< Active IEEE 1800 §22.8 `` `default_nettype ``.
  /// Packages.
  std::vector<PackageDecl> packages;
  std::vector<ModuleDecl> modules;     ///< Includes `module`, `interface`, and `program`.
  std::vector<ModuleItem> unit_items;  ///< `$unit` typedefs, classes, imports, DPI decls.
  /// Per-file isolated `$unit` items when loaded under `-sfcu` (`compilation_unit_id = idx + 1`).
  std::vector<std::vector<ModuleItem>> isolated_unit_items;
  std::vector<ConfigDecl> configs;  ///< Clause 33 `config ... endconfig` declarations.
};

}  // namespace sv::syntax
