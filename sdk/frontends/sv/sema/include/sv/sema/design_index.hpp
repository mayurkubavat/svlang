/// @file
/// @brief Multi-Unit OOP, Package & Symbol Index
///
///
/// `DesignIndex` builds an immutable, non-owning semantic index over one or more
/// parsed `syntax::CompilationUnit`s, resolving:
///   - Packages (`import`s, `export`s, `typedef`s, `enum`s, params, subprograms, classes)
///   - Modules, interfaces, programs, checkers, and `$unit` declarations
///   - Classes & `interface class`es (nested classes, fields, methods, constraints,
///     covergroups, class-body imports, and out-of-body `extern` method linking)
///   - Transitive `extends` / `implements` inheritance and virtual method overrides
///   - Exact `SourceSpan` definition lookup for IDE navigation & diagnostics

#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::sema {

/// Constant `kInvalidSymbolId` (invalid symbol id).
inline constexpr uint32_t kInvalidSymbolId = std::numeric_limits<uint32_t>::max();

/// Enumeration `ScopeKind`.
enum class ScopeKind : uint8_t {
  kUnit = 0,
  kPackage,
  kModule,
  kClass,
  kSubprogram,
  kVar,
  kTypedef,
  kParam,
  kEnumConst,
};

/// Represents `TypedefSymbol` (typedef symbol).
struct TypedefSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// Qualified name.
  std::string qualified_name;
  /// Non-owning pointer to the originating AST declaration.
  const syntax::TypedefDecl* decl = nullptr;
  /// Owner kind.
  ScopeKind owner_kind = ScopeKind::kUnit;
  /// Owner id.
  uint32_t owner_id = kInvalidSymbolId;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
};

/// Represents `EnumConstSymbol` (enum const symbol).
struct EnumConstSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// Qualified name.
  std::string qualified_name;
  /// Typedef id.
  uint32_t typedef_id = kInvalidSymbolId;
  /// Enum type.
  const syntax::DataType* enum_type = nullptr;
  /// Non-owning pointer to the originating AST declaration.
  const syntax::EnumMemberDecl* decl = nullptr;
  /// Inferred value.
  std::optional<int64_t> inferred_value;
  /// Owner kind.
  ScopeKind owner_kind = ScopeKind::kUnit;
  /// Owner id.
  uint32_t owner_id = kInvalidSymbolId;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
};

/// Represents `ParamSymbol` (param symbol).
struct ParamSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// Qualified name.
  std::string qualified_name;
  /// Flag indicating whether is localparam.
  bool is_localparam = false;
  /// Flag indicating whether is type param.
  bool is_type_param = false;
  /// Non-owning pointer to the originating AST declaration.
  const syntax::ParamDecl* decl = nullptr;
  /// Owner kind.
  ScopeKind owner_kind = ScopeKind::kUnit;
  /// Owner id.
  uint32_t owner_id = kInvalidSymbolId;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
};

/// Represents `VarSymbol` (var symbol).
struct VarSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// Qualified name.
  std::string qualified_name;
  /// Canonical type.
  std::string canonical_type;
  /// Non-owning pointer to the originating AST declaration.
  const syntax::VarDecl* decl = nullptr;
  /// Port decl.
  const syntax::PortDecl* port_decl = nullptr;
  /// True when declared `static`.
  bool is_static = false;
  /// True when declared `local`.
  bool is_local = false;
  /// True when declared `protected`.
  bool is_protected = false;
  /// True when declared `const`.
  bool is_const = false;
  /// Owner kind.
  ScopeKind owner_kind = ScopeKind::kUnit;
  /// Owner id.
  uint32_t owner_id = kInvalidSymbolId;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
};

/// Represents `SubprogramSymbol` (subprogram symbol).
struct SubprogramSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// Qualified name.
  std::string qualified_name;
  const syntax::SubprogramDecl* decl = nullptr;        ///< Active decl (`impl_decl` if linked).
  const syntax::SubprogramDecl* proto_decl = nullptr;  ///< In-class `extern` prototype if any.
  const syntax::SubprogramDecl* impl_decl = nullptr;   ///< Definition body decl if present.
  /// True for a `task`; false for a `function`.
  bool is_task = false;
  /// True when declared `virtual`.
  bool is_virtual = false;
  bool is_effectively_virtual = false;  ///< True if `virtual`, interface method, or overrides one.
  /// True when declared `static`.
  bool is_static = false;
  /// True when declared `extern`.
  bool is_extern = false;
  /// True when declared `pure`.
  bool is_pure = false;
  /// True when declared `local`.
  bool is_local = false;
  /// True when declared `protected`.
  bool is_protected = false;
  /// Flag indicating whether has out of body impl.
  bool has_out_of_body_impl = false;
  /// Owner kind.
  ScopeKind owner_kind = ScopeKind::kUnit;
  /// Owner id.
  uint32_t owner_id = kInvalidSymbolId;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
  /// Proto span.
  SourceSpan proto_span{};

  /// Returns `true` when is virtual.
  [[nodiscard]] bool IsVirtual() const noexcept { return is_virtual || is_effectively_virtual; }
};

/// Type alias `MethodSymbol`.
using MethodSymbol = SubprogramSymbol;

/// Represents `ClassSymbol` (class symbol).
struct ClassSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// Qualified name.
  std::string qualified_name;
  /// Enclosing scope name.
  std::string enclosing_scope_name;
  /// Enclosing kind.
  ScopeKind enclosing_kind = ScopeKind::kUnit;
  /// Enclosing id.
  uint32_t enclosing_id = kInvalidSymbolId;
  /// Non-owning pointer to the originating AST declaration.
  const syntax::ClassDecl* decl = nullptr;
  /// True when declared `virtual`.
  bool is_virtual = false;
  /// Flag indicating whether is interface class.
  bool is_interface_class = false;

  /// Base class identifier name.
  std::string base_name;
  /// Base param args.
  std::span<const syntax::ClassParamArg> base_param_args;
  /// Base class id.
  uint32_t base_class_id = kInvalidSymbolId;
  /// Extra bases.
  std::span<const syntax::ClassBaseRef> extra_bases;
  /// Extra base ids.
  std::vector<uint32_t> extra_base_ids;
  /// Implements list.
  std::span<const syntax::ClassBaseRef> implements_list;
  /// Implements ids.
  std::vector<uint32_t> implements_ids;

  /// Imports.
  std::vector<syntax::ImportDecl> imports;
  /// Param ids.
  std::vector<uint32_t> param_ids;
  /// Nested class ids.
  std::vector<uint32_t> nested_class_ids;
  /// Typedef ids.
  std::vector<uint32_t> typedef_ids;
  /// Enum const ids.
  std::vector<uint32_t> enum_const_ids;
  /// Field ids.
  std::vector<uint32_t> field_ids;
  /// Method ids.
  std::vector<uint32_t> method_ids;
  /// Constraints.
  std::vector<const syntax::ConstraintDecl*> constraints;
  /// Covergroups.
  std::vector<const syntax::CovergroupDecl*> covergroups;

  /// Nested classes by name.
  std::unordered_map<std::string, uint32_t> nested_classes_by_name;
  /// Typedefs by name.
  std::unordered_map<std::string, uint32_t> typedefs_by_name;
  /// Enum consts by name.
  std::unordered_map<std::string, uint32_t> enum_consts_by_name;
  /// Params by name.
  std::unordered_map<std::string, uint32_t> params_by_name;
  /// Fields by name.
  std::unordered_map<std::string, uint32_t> fields_by_name;
  /// Methods by name.
  std::unordered_map<std::string, uint32_t> methods_by_name;

  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
};

/// Represents `PackageSymbol` (package symbol).
struct PackageSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// Non-owning pointer to the originating AST declaration.
  const syntax::PackageDecl* decl = nullptr;
  /// Imports.
  std::vector<syntax::ImportDecl> imports;
  /// Export decls.
  std::vector<syntax::PackageExportDecl> export_decls;
  /// Exports.
  std::vector<std::string> exports;
  /// Typedef ids.
  std::vector<uint32_t> typedef_ids;
  /// Enum const ids.
  std::vector<uint32_t> enum_const_ids;
  /// Param ids.
  std::vector<uint32_t> param_ids;
  /// Var ids.
  std::vector<uint32_t> var_ids;
  /// Subprogram ids.
  std::vector<uint32_t> subprogram_ids;
  /// Class ids.
  std::vector<uint32_t> class_ids;

  /// Typedefs by name.
  std::unordered_map<std::string, uint32_t> typedefs_by_name;
  /// Enum consts by name.
  std::unordered_map<std::string, uint32_t> enum_consts_by_name;
  /// Params by name.
  std::unordered_map<std::string, uint32_t> params_by_name;
  /// Vars by name.
  std::unordered_map<std::string, uint32_t> vars_by_name;
  /// Subprograms by name.
  std::unordered_map<std::string, uint32_t> subprograms_by_name;
  /// Classes by name.
  std::unordered_map<std::string, uint32_t> classes_by_name;

  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
};

/// Represents `ModuleSymbol` (module symbol).
struct ModuleSymbol {
  /// Unique identifier.
  uint32_t id = kInvalidSymbolId;
  /// Identifier name.
  std::string name;
  /// True for an `interface`; false for a `module`.
  bool is_interface = false;
  /// True for a `program` design element.
  bool is_program = false;
  /// True for a `checker` design element.
  bool is_checker = false;
  /// Flag indicating whether is nested.
  bool is_nested = false;
  /// Non-owning pointer to the originating AST declaration.
  const syntax::ModuleDecl* decl = nullptr;
  /// Imports.
  std::vector<syntax::ImportDecl> imports;
  /// Typedef ids.
  std::vector<uint32_t> typedef_ids;
  /// Enum const ids.
  std::vector<uint32_t> enum_const_ids;
  /// Param ids.
  std::vector<uint32_t> param_ids;
  /// Var ids.
  std::vector<uint32_t> var_ids;
  /// Subprogram ids.
  std::vector<uint32_t> subprogram_ids;
  /// Class ids.
  std::vector<uint32_t> class_ids;

  /// Typedefs by name.
  std::unordered_map<std::string, uint32_t> typedefs_by_name;
  /// Enum consts by name.
  std::unordered_map<std::string, uint32_t> enum_consts_by_name;
  /// Params by name.
  std::unordered_map<std::string, uint32_t> params_by_name;
  /// Vars by name.
  std::unordered_map<std::string, uint32_t> vars_by_name;
  /// Subprograms by name.
  std::unordered_map<std::string, uint32_t> subprograms_by_name;
  /// Classes by name.
  std::unordered_map<std::string, uint32_t> classes_by_name;

  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  /// Source byte and line/column span.
  SourceSpan span{};
};

/// Lexical/semantic scope context passed to type, member, and call lookups.
struct ScopeContext {
  /// Package id.
  uint32_t package_id = kInvalidSymbolId;
  /// Module id.
  uint32_t module_id = kInvalidSymbolId;
  /// Class id.
  uint32_t class_id = kInvalidSymbolId;
  /// Subprogram id.
  uint32_t subprogram_id = kInvalidSymbolId;
  /// Subprogram decl.
  const syntax::SubprogramDecl* subprogram_decl = nullptr;
  /// Extra imports.
  std::vector<syntax::ImportDecl> extra_imports;
  /// Block-local variable declarations.
  std::unordered_map<std::string, const syntax::VarDecl*> local_vars;
  /// Type param bindings.
  std::unordered_map<std::string, ResolvedType> type_param_bindings;
};

/// Result of looking up a member inside a `ClassSymbol` hierarchy.
struct ClassMemberResult {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t {
    kNone = 0,
    kField,
    kMethod,
    kParam,
    kTypedef,
    kEnumConst,
    kNestedClass,
  };

  /// Discriminator kind tag.
  Kind kind = Kind::kNone;
  /// Symbol id.
  uint32_t symbol_id = kInvalidSymbolId;
  /// Owner class id.
  uint32_t owner_class_id = kInvalidSymbolId;
  /// Field.
  const VarSymbol* field = nullptr;
  /// Method.
  const SubprogramSymbol* method = nullptr;
  /// Param.
  const ParamSymbol* param = nullptr;
  /// Typedef sym.
  const TypedefSymbol* typedef_sym = nullptr;
  /// Enum const.
  const EnumConstSymbol* enum_const = nullptr;
  /// Nested class.
  const ClassSymbol* nested_class = nullptr;

  /// Boolean validity conversion operator.
  [[nodiscard]] explicit operator bool() const noexcept { return kind != Kind::kNone; }
};

/// Result of a scoped (`pkg::sym`, `Cls::sym`) or visible unqualified lookup.
struct ScopedSymbolResult {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t {
    kNone = 0,
    kPackage,
    kModule,
    kClass,
    kTypedef,
    kEnumConst,
    kParam,
    kVar,
    kSubprogram,
  };

  /// Discriminator kind tag.
  Kind kind = Kind::kNone;
  /// Symbol id.
  uint32_t symbol_id = kInvalidSymbolId;
  /// Owner kind.
  ScopeKind owner_kind = ScopeKind::kUnit;
  /// Owner id.
  uint32_t owner_id = kInvalidSymbolId;
  /// Package sym.
  const PackageSymbol* package_sym = nullptr;
  /// Module sym.
  const ModuleSymbol* module_sym = nullptr;
  /// Class sym.
  const ClassSymbol* class_sym = nullptr;
  /// Typedef sym.
  const TypedefSymbol* typedef_sym = nullptr;
  /// Enum const.
  const EnumConstSymbol* enum_const = nullptr;
  /// Param sym.
  const ParamSymbol* param_sym = nullptr;
  /// Var sym.
  const VarSymbol* var_sym = nullptr;
  /// Subprogram sym.
  const SubprogramSymbol* subprogram_sym = nullptr;

  /// Boolean validity conversion operator.
  [[nodiscard]] explicit operator bool() const noexcept { return kind != Kind::kNone; }
};

/// Immutable multi-unit symbol, OOP inheritance, and package import index.
///
/// NOTE: Holds non-owning pointers into the `CompilationUnit`s passed to `Build`.
class DesignIndex {
 public:
  DesignIndex() = default;

  /// Builds a `DesignIndex` across multiple `CompilationUnit`s.
  [[nodiscard]] static DesignIndex Build(std::span<const syntax::CompilationUnit* const> units);

  /// Convenience overload for indexing a single `CompilationUnit`.
  [[nodiscard]] static DesignIndex Build(const syntax::CompilationUnit& unit);

  // ---------------------------------------------------------------------------
  // Direct Symbol Table Accessors
  // ---------------------------------------------------------------------------

  /// Packages.
  [[nodiscard]] const std::vector<PackageSymbol>& Packages() const noexcept { return packages_; }
  /// Modules.
  [[nodiscard]] const std::vector<ModuleSymbol>& Modules() const noexcept { return modules_; }
  /// Classes.
  [[nodiscard]] const std::vector<ClassSymbol>& Classes() const noexcept { return classes_; }
  /// Subprograms.
  [[nodiscard]] const std::vector<SubprogramSymbol>& Subprograms() const noexcept {
    return subprograms_;
  }
  /// Vars.
  [[nodiscard]] const std::vector<VarSymbol>& Vars() const noexcept { return vars_; }
  /// Typedefs.
  [[nodiscard]] const std::vector<TypedefSymbol>& Typedefs() const noexcept { return typedefs_; }
  /// Params.
  [[nodiscard]] const std::vector<ParamSymbol>& Params() const noexcept { return params_; }
  /// Enum consts.
  [[nodiscard]] const std::vector<EnumConstSymbol>& EnumConsts() const noexcept {
    return enum_consts_;
  }
  /// Unit imports.
  [[nodiscard]] const std::vector<syntax::ImportDecl>& UnitImports() const noexcept {
    return unit_imports_;
  }

  /// Get package.
  [[nodiscard]] const PackageSymbol* GetPackage(uint32_t id) const noexcept;
  /// Get module.
  [[nodiscard]] const ModuleSymbol* GetModule(uint32_t id) const noexcept;
  /// Get class.
  [[nodiscard]] const ClassSymbol* GetClass(uint32_t id) const noexcept;
  /// Get subprogram.
  [[nodiscard]] const SubprogramSymbol* GetSubprogram(uint32_t id) const noexcept;
  /// Get var.
  [[nodiscard]] const VarSymbol* GetVar(uint32_t id) const noexcept;
  /// Get typedef.
  [[nodiscard]] const TypedefSymbol* GetTypedef(uint32_t id) const noexcept;
  /// Get param.
  [[nodiscard]] const ParamSymbol* GetParam(uint32_t id) const noexcept;
  /// Get enum const.
  [[nodiscard]] const EnumConstSymbol* GetEnumConst(uint32_t id) const noexcept;

  /// Find package.
  [[nodiscard]] const PackageSymbol* FindPackage(std::string_view name) const;
  /// Find module.
  [[nodiscard]] const ModuleSymbol* FindModule(std::string_view name) const;

  /// Finds a class by unqualified name (in `ctx`) or qualified name (`pkg::Cls`, `A::B`).
  [[nodiscard]] const ClassSymbol* FindClass(std::string_view name_or_qualified,
                                             const ScopeContext& ctx = {}) const;

  // ---------------------------------------------------------------------------
  // OOP Inheritance, Implements & Override Graph
  // ---------------------------------------------------------------------------

  /// Returns direct `extends` base class IDs (`base_class_id` + `extra_base_ids`).
  [[nodiscard]] std::vector<uint32_t> DirectBaseClasses(uint32_t class_id) const;

  /// Returns transitive `extends` base class IDs in closest-first order (cycle-safe).
  [[nodiscard]] std::vector<uint32_t> BaseClasses(uint32_t class_id) const;

  /// Returns direct `implements` interface class IDs.
  [[nodiscard]] std::vector<uint32_t> DirectImplementedInterfaces(uint32_t class_id) const;

  /// Returns transitive `implements` interface class IDs across `extends` & `implements`.
  [[nodiscard]] std::vector<uint32_t> ImplementedInterfaces(uint32_t class_id) const;

  /// Returns true if `derived_id` inherits from or implements `base_or_iface_id` transitively.
  [[nodiscard]] bool InheritsFrom(uint32_t derived_id, uint32_t base_or_iface_id) const;

  /// Finds a member (field, method, param, typedef, enum const, nested class) on `class_id`.
  [[nodiscard]] ClassMemberResult FindMember(uint32_t class_id, std::string_view name,
                                             bool include_inherited = true) const;

  /// Returns the overridden base virtual or `interface class` method, or `nullptr` if none.
  [[nodiscard]] const SubprogramSymbol* FindMethodOverrideBase(uint32_t class_id,
                                                               std::string_view method_name) const;

  // ---------------------------------------------------------------------------
  // Scoped, Import-Honoring & Definition-Span Queries
  // ---------------------------------------------------------------------------

  /// Resolves `pkg_or_scope::name` in packages, classes, modules, or `$unit`.
  [[nodiscard]] ScopedSymbolResult LookupScopedSymbol(std::string_view pkg_or_scope,
                                                      std::string_view name) const;

  /// Resolves an unqualified `name` visible from `ctx`, honoring class-body, package,
  /// module, and `$unit` explicit/wildcard `import`s.
  [[nodiscard]] ScopedSymbolResult LookupVisibleSymbol(std::string_view name,
                                                       const ScopeContext& ctx) const;

  /// Returns the exact definition `SourceSpan` for a qualified symbol name if known.
  [[nodiscard]] std::optional<SourceSpan> FindDefinitionSpan(std::string_view qualified_name) const;

  /// Returns the exact definition `SourceSpan` for a `(ScopeKind, symbol_id)` pair.
  [[nodiscard]] std::optional<SourceSpan> FindDefinitionSpan(ScopeKind kind,
                                                             uint32_t symbol_id) const;

 private:
  struct UnitScope {
    std::vector<uint32_t> typedef_ids;
    std::vector<uint32_t> enum_const_ids;
    std::vector<uint32_t> param_ids;
    std::vector<uint32_t> var_ids;
    std::vector<uint32_t> subprogram_ids;
    std::vector<uint32_t> class_ids;

    std::unordered_map<std::string, uint32_t> typedefs_by_name;
    std::unordered_map<std::string, uint32_t> enum_consts_by_name;
    std::unordered_map<std::string, uint32_t> params_by_name;
    std::unordered_map<std::string, uint32_t> vars_by_name;
    std::unordered_map<std::string, uint32_t> subprograms_by_name;
    std::unordered_map<std::string, uint32_t> classes_by_name;
  };

  void IndexPackage(const syntax::PackageDecl& pkg);
  void IndexModule(const syntax::ModuleDecl& mod);
  void IndexUnitItems(std::span<const syntax::ModuleItem> items);
  void IndexItemListPass1(std::span<const syntax::ModuleItem> items, ScopeKind owner_kind,
                          uint32_t owner_id, std::string_view scope_prefix);
  void IndexItemListPass2(std::span<const syntax::ModuleItem> items, ScopeKind owner_kind,
                          uint32_t owner_id);
  uint32_t IndexClassRecursive(const syntax::ClassDecl& cls, ScopeKind enclosing_kind,
                               uint32_t enclosing_id, std::string_view enclosing_scope_name);
  void LinkOutOfBodySubprogram(const syntax::SubprogramDecl& sub, ScopeKind enclosing_kind,
                               uint32_t enclosing_id);
  void LinkOutOfBodyConstraint(const syntax::ConstraintDecl& constr, ScopeKind enclosing_kind,
                               uint32_t enclosing_id);
  void ResolveClassInheritance();
  void PropagateVirtualOverrides();

  uint32_t AddTypedef(const syntax::TypedefDecl& td, ScopeKind owner_kind, uint32_t owner_id,
                      std::string_view scope_prefix);
  uint32_t AddParam(const syntax::ParamDecl& param, ScopeKind owner_kind, uint32_t owner_id,
                    std::string_view scope_prefix);
  uint32_t AddVar(const syntax::VarDecl& var, ScopeKind owner_kind, uint32_t owner_id,
                  std::string_view scope_prefix);
  uint32_t AddPortVar(const syntax::PortDecl& port, uint32_t module_id,
                      std::string_view scope_prefix);
  uint32_t AddSubprogram(const syntax::SubprogramDecl& sub, ScopeKind owner_kind, uint32_t owner_id,
                         std::string_view scope_prefix, bool is_class_method);
  void RegisterEnumMembers(const syntax::DataType& dt, uint32_t typedef_id, ScopeKind owner_kind,
                           uint32_t owner_id, std::string_view scope_prefix);

  [[nodiscard]] ScopedSymbolResult LookupDirectInPackage(uint32_t package_id,
                                                         std::string_view name) const;
  [[nodiscard]] ScopedSymbolResult LookupDirectInPackageRec(uint32_t package_id,
                                                            std::string_view name,
                                                            std::vector<uint32_t>& visited) const;
  [[nodiscard]] ScopedSymbolResult LookupDirectInModule(uint32_t module_id,
                                                        std::string_view name) const;
  [[nodiscard]] ScopedSymbolResult LookupDirectInUnit(std::string_view name) const;
  [[nodiscard]] ScopedSymbolResult LookupViaImports(std::span<const syntax::ImportDecl> imports,
                                                    std::string_view name) const;
  [[nodiscard]] uint32_t ResolveClassNameInScope(std::string_view ref_name, const ScopeContext& ctx,
                                                 bool allow_unique_fallback) const;

  std::vector<PackageSymbol> packages_;
  std::vector<ModuleSymbol> modules_;
  std::vector<ClassSymbol> classes_;
  std::vector<SubprogramSymbol> subprograms_;
  std::vector<VarSymbol> vars_;
  std::vector<TypedefSymbol> typedefs_;
  std::vector<ParamSymbol> params_;
  std::vector<EnumConstSymbol> enum_consts_;

  UnitScope unit_;
  std::vector<syntax::ImportDecl> unit_imports_;

  std::unordered_map<std::string, uint32_t> packages_by_name_;
  std::unordered_map<std::string, uint32_t> modules_by_name_;
  std::unordered_map<std::string, uint32_t> classes_by_qual_name_;
  std::unordered_map<std::string, std::vector<uint32_t>> classes_by_short_name_;
  std::unordered_map<std::string, SourceSpan> def_spans_by_qual_name_;
};

/// Returns the immutable built-in IEEE 1801-2018 §7.4 `UPF` SystemVerilog package AST
/// (`supply_on`, `supply_off`, `supply_partial_on`, `get_supply_value`, `supply_exists`,
/// `bind_checker`, `power_state_e`, `supply_net_type`, and companion power-aware APIs).
[[nodiscard]] const syntax::PackageDecl& GetBuiltinUpfPackageDecl();

}  // namespace sv::sema
