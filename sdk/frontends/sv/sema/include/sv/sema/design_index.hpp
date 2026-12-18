// =============================================================================
// sv/sema/design_index.hpp — Multi-Unit OOP, Package & Symbol Index
// =============================================================================
//
// `DesignIndex` builds an immutable, non-owning semantic index over one or more
// parsed `syntax::CompilationUnit`s, resolving:
//   - Packages (`import`s, `export`s, `typedef`s, `enum`s, params, subprograms, classes)
//   - Modules, interfaces, programs, checkers, and `$unit` declarations
//   - Classes & `interface class`es (nested classes, fields, methods, constraints,
//     covergroups, class-body imports, and out-of-body `extern` method linking)
//   - Transitive `extends` / `implements` inheritance and virtual method overrides
//   - Exact `SourceSpan` definition lookup for IDE navigation & diagnostics
// =============================================================================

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

inline constexpr uint32_t kInvalidSymbolId = std::numeric_limits<uint32_t>::max();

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

struct TypedefSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  std::string qualified_name;
  const syntax::TypedefDecl* decl = nullptr;
  ScopeKind owner_kind = ScopeKind::kUnit;
  uint32_t owner_id = kInvalidSymbolId;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
};

struct EnumConstSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  std::string qualified_name;
  uint32_t typedef_id = kInvalidSymbolId;
  const syntax::DataType* enum_type = nullptr;
  const syntax::EnumMemberDecl* decl = nullptr;
  std::optional<int64_t> inferred_value;
  ScopeKind owner_kind = ScopeKind::kUnit;
  uint32_t owner_id = kInvalidSymbolId;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
};

struct ParamSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  std::string qualified_name;
  bool is_localparam = false;
  bool is_type_param = false;
  const syntax::ParamDecl* decl = nullptr;
  ScopeKind owner_kind = ScopeKind::kUnit;
  uint32_t owner_id = kInvalidSymbolId;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
};

struct VarSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  std::string qualified_name;
  std::string canonical_type;
  const syntax::VarDecl* decl = nullptr;
  const syntax::PortDecl* port_decl = nullptr;
  bool is_static = false;
  bool is_local = false;
  bool is_protected = false;
  bool is_const = false;
  ScopeKind owner_kind = ScopeKind::kUnit;
  uint32_t owner_id = kInvalidSymbolId;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
};

struct SubprogramSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  std::string qualified_name;
  const syntax::SubprogramDecl* decl = nullptr;        ///< Active decl (`impl_decl` if linked).
  const syntax::SubprogramDecl* proto_decl = nullptr;  ///< In-class `extern` prototype if any.
  const syntax::SubprogramDecl* impl_decl = nullptr;   ///< Definition body decl if present.
  bool is_task = false;
  bool is_virtual = false;
  bool is_effectively_virtual = false;  ///< True if `virtual`, interface method, or overrides one.
  bool is_static = false;
  bool is_extern = false;
  bool is_pure = false;
  bool is_local = false;
  bool is_protected = false;
  bool has_out_of_body_impl = false;
  ScopeKind owner_kind = ScopeKind::kUnit;
  uint32_t owner_id = kInvalidSymbolId;
  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
  SourceSpan proto_span{};

  [[nodiscard]] bool IsVirtual() const noexcept { return is_virtual || is_effectively_virtual; }
};

using MethodSymbol = SubprogramSymbol;

struct ClassSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  std::string qualified_name;
  std::string enclosing_scope_name;
  ScopeKind enclosing_kind = ScopeKind::kUnit;
  uint32_t enclosing_id = kInvalidSymbolId;
  const syntax::ClassDecl* decl = nullptr;
  bool is_virtual = false;
  bool is_interface_class = false;

  std::string base_name;
  std::span<const syntax::ClassParamArg> base_param_args;
  uint32_t base_class_id = kInvalidSymbolId;
  std::span<const syntax::ClassBaseRef> extra_bases;
  std::vector<uint32_t> extra_base_ids;
  std::span<const syntax::ClassBaseRef> implements_list;
  std::vector<uint32_t> implements_ids;

  std::vector<syntax::ImportDecl> imports;
  std::vector<uint32_t> param_ids;
  std::vector<uint32_t> nested_class_ids;
  std::vector<uint32_t> typedef_ids;
  std::vector<uint32_t> enum_const_ids;
  std::vector<uint32_t> field_ids;
  std::vector<uint32_t> method_ids;
  std::vector<const syntax::ConstraintDecl*> constraints;
  std::vector<const syntax::CovergroupDecl*> covergroups;

  std::unordered_map<std::string, uint32_t> nested_classes_by_name;
  std::unordered_map<std::string, uint32_t> typedefs_by_name;
  std::unordered_map<std::string, uint32_t> enum_consts_by_name;
  std::unordered_map<std::string, uint32_t> params_by_name;
  std::unordered_map<std::string, uint32_t> fields_by_name;
  std::unordered_map<std::string, uint32_t> methods_by_name;

  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
};

struct PackageSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  const syntax::PackageDecl* decl = nullptr;
  std::vector<syntax::ImportDecl> imports;
  std::vector<syntax::PackageExportDecl> export_decls;
  std::vector<std::string> exports;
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

  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
};

struct ModuleSymbol {
  uint32_t id = kInvalidSymbolId;
  std::string name;
  bool is_interface = false;
  bool is_program = false;
  bool is_checker = false;
  bool is_nested = false;
  const syntax::ModuleDecl* decl = nullptr;
  std::vector<syntax::ImportDecl> imports;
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

  SourceLoc loc = SourceLoc::Unknown();
  SourceSpan span{};
};

/// Lexical/semantic scope context passed to type, member, and call lookups.
struct ScopeContext {
  uint32_t package_id = kInvalidSymbolId;
  uint32_t module_id = kInvalidSymbolId;
  uint32_t class_id = kInvalidSymbolId;
  uint32_t subprogram_id = kInvalidSymbolId;
  const syntax::SubprogramDecl* subprogram_decl = nullptr;
  std::vector<syntax::ImportDecl> extra_imports;
  std::unordered_map<std::string, const syntax::VarDecl*> local_vars;
  std::unordered_map<std::string, ResolvedType> type_param_bindings;
};

/// Result of looking up a member inside a `ClassSymbol` hierarchy.
struct ClassMemberResult {
  enum class Kind : uint8_t {
    kNone = 0,
    kField,
    kMethod,
    kParam,
    kTypedef,
    kEnumConst,
    kNestedClass,
  };

  Kind kind = Kind::kNone;
  uint32_t symbol_id = kInvalidSymbolId;
  uint32_t owner_class_id = kInvalidSymbolId;
  const VarSymbol* field = nullptr;
  const SubprogramSymbol* method = nullptr;
  const ParamSymbol* param = nullptr;
  const TypedefSymbol* typedef_sym = nullptr;
  const EnumConstSymbol* enum_const = nullptr;
  const ClassSymbol* nested_class = nullptr;

  [[nodiscard]] explicit operator bool() const noexcept { return kind != Kind::kNone; }
};

/// Result of a scoped (`pkg::sym`, `Cls::sym`) or visible unqualified lookup.
struct ScopedSymbolResult {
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

  Kind kind = Kind::kNone;
  uint32_t symbol_id = kInvalidSymbolId;
  ScopeKind owner_kind = ScopeKind::kUnit;
  uint32_t owner_id = kInvalidSymbolId;
  const PackageSymbol* package_sym = nullptr;
  const ModuleSymbol* module_sym = nullptr;
  const ClassSymbol* class_sym = nullptr;
  const TypedefSymbol* typedef_sym = nullptr;
  const EnumConstSymbol* enum_const = nullptr;
  const ParamSymbol* param_sym = nullptr;
  const VarSymbol* var_sym = nullptr;
  const SubprogramSymbol* subprogram_sym = nullptr;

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

  [[nodiscard]] const std::vector<PackageSymbol>& Packages() const noexcept { return packages_; }
  [[nodiscard]] const std::vector<ModuleSymbol>& Modules() const noexcept { return modules_; }
  [[nodiscard]] const std::vector<ClassSymbol>& Classes() const noexcept { return classes_; }
  [[nodiscard]] const std::vector<SubprogramSymbol>& Subprograms() const noexcept {
    return subprograms_;
  }
  [[nodiscard]] const std::vector<VarSymbol>& Vars() const noexcept { return vars_; }
  [[nodiscard]] const std::vector<TypedefSymbol>& Typedefs() const noexcept { return typedefs_; }
  [[nodiscard]] const std::vector<ParamSymbol>& Params() const noexcept { return params_; }
  [[nodiscard]] const std::vector<EnumConstSymbol>& EnumConsts() const noexcept {
    return enum_consts_;
  }
  [[nodiscard]] const std::vector<syntax::ImportDecl>& UnitImports() const noexcept {
    return unit_imports_;
  }

  [[nodiscard]] const PackageSymbol* GetPackage(uint32_t id) const noexcept;
  [[nodiscard]] const ModuleSymbol* GetModule(uint32_t id) const noexcept;
  [[nodiscard]] const ClassSymbol* GetClass(uint32_t id) const noexcept;
  [[nodiscard]] const SubprogramSymbol* GetSubprogram(uint32_t id) const noexcept;
  [[nodiscard]] const VarSymbol* GetVar(uint32_t id) const noexcept;
  [[nodiscard]] const TypedefSymbol* GetTypedef(uint32_t id) const noexcept;
  [[nodiscard]] const ParamSymbol* GetParam(uint32_t id) const noexcept;
  [[nodiscard]] const EnumConstSymbol* GetEnumConst(uint32_t id) const noexcept;

  [[nodiscard]] const PackageSymbol* FindPackage(std::string_view name) const;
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
