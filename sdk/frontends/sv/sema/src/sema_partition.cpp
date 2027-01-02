/// @file
/// @brief `PersistedSemaPartition` extraction, materialization, and fail-closed AST ordinal
///        rebinding implementation.

#include "sv/sema/sema_partition.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/sema/type_guid.hpp"

namespace sv::sema {

namespace {

void StripStructFieldAstPtrs(ResolvedStructField& sf) noexcept {
  sf.default_init = nullptr;
  for (ResolvedStructField& sub : sf.sub_fields) {
    StripStructFieldAstPtrs(sub);
  }
}

[[nodiscard]] ResolvedType StripTypeAstPtrs(const ResolvedType& rt) {
  ResolvedType copy = rt;
  for (ResolvedStructField& sf : copy.struct_fields) {
    StripStructFieldAstPtrs(sf);
  }
  if (copy.type_guid.IsZero()) {
    copy.type_guid = ComputeTypeGUID(copy);
  }
  return copy;
}

[[nodiscard]] bool ResolvedUnpackedDimsEqual(const std::vector<ResolvedUnpackedDim>& a,
                                             const std::vector<ResolvedUnpackedDim>& b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].kind != b[i].kind || a[i].left != b[i].left || a[i].right != b[i].right ||
        a[i].count != b[i].count || a[i].assoc_key_type != b[i].assoc_key_type) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ResolvedStructFieldsEqual(const std::vector<ResolvedStructField>& a,
                                             const std::vector<ResolvedStructField>& b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].name != b[i].name || a[i].lsb_offset != b[i].lsb_offset || a[i].width != b[i].width ||
        a[i].is_signed != b[i].is_signed || a[i].is_packed != b[i].is_packed ||
        a[i].four_state != b[i].four_state || a[i].is_real != b[i].is_real ||
        a[i].is_shortreal != b[i].is_shortreal || a[i].is_string != b[i].is_string ||
        a[i].is_void != b[i].is_void || a[i].is_union != b[i].is_union ||
        a[i].tag_index != b[i].tag_index || a[i].packed_elem_width != b[i].packed_elem_width ||
        a[i].packed_elem_signed_mask != b[i].packed_elem_signed_mask ||
        a[i].packed_dims != b[i].packed_dims ||
        !ResolvedStructFieldsEqual(a[i].sub_fields, b[i].sub_fields) ||
        !ResolvedUnpackedDimsEqual(a[i].unpacked_dims, b[i].unpacked_dims)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ResolvedTypesExactEqual(const ResolvedType& a, const ResolvedType& b) noexcept {
  if (a.type_guid != b.type_guid || a.kind != b.kind || a.net_kind != b.net_kind ||
      a.drive_strength != b.drive_strength || a.charge_strength != b.charge_strength ||
      a.width != b.width || a.msb != b.msb || a.lsb != b.lsb || a.is_signed != b.is_signed ||
      a.is_packed != b.is_packed || a.four_state != b.four_state ||
      a.is_shortreal != b.is_shortreal || a.is_user_nettype != b.is_user_nettype ||
      a.user_nettype_name != b.user_nettype_name || a.nettype_resolve_fn != b.nettype_resolve_fn ||
      a.nettype_resolve_pkg != b.nettype_resolve_pkg || a.is_union != b.is_union ||
      a.is_tagged_union != b.is_tagged_union || a.tag_width != b.tag_width ||
      a.tag_lsb != b.tag_lsb || a.packed_elem_width != b.packed_elem_width ||
      a.packed_elem_signed_mask != b.packed_elem_signed_mask || a.packed_dims != b.packed_dims ||
      a.type_name != b.type_name || a.modport_name != b.modport_name ||
      !ResolvedStructFieldsEqual(a.struct_fields, b.struct_fields) ||
      !ResolvedUnpackedDimsEqual(a.unpacked_dims, b.unpacked_dims) ||
      a.enum_members.size() != b.enum_members.size()) {
    return false;
  }
  for (size_t i = 0; i < a.enum_members.size(); ++i) {
    if (a.enum_members[i].first != b.enum_members[i].first ||
        a.enum_members[i].second.IsSigned() != b.enum_members[i].second.IsSigned() ||
        !(a.enum_members[i].second == b.enum_members[i].second)) {
      return false;
    }
  }
  return true;
}

void IndexModuleItemsRec(const std::vector<syntax::ModuleItem>& items, AstItemPath& prefix,
                         AstPathStepKind step_kind,
                         std::unordered_map<const void*, AstItemPath>& out_index,
                         std::unordered_map<const Expr*, AstItemPath>& out_var_init_index) {
  for (uint32_t i = 0; i < static_cast<uint32_t>(items.size()); ++i) {
    prefix.steps.push_back(AstPathStep{.kind = step_kind, .index = i});
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          out_index.emplace(static_cast<const void*>(&node), prefix);
          if constexpr (std::is_same_v<T, syntax::VarDecl>) {
            if (node.init != nullptr) {
              out_var_init_index.emplace(node.init.get(), prefix);
            }
          } else if constexpr (std::is_same_v<T, syntax::GenerateIfDecl>) {
            IndexModuleItemsRec(node.then_items, prefix, AstPathStepKind::kGenIfThen, out_index,
                                out_var_init_index);
            IndexModuleItemsRec(node.else_items, prefix, AstPathStepKind::kGenIfElse, out_index,
                                out_var_init_index);
          } else if constexpr (std::is_same_v<T, syntax::GenerateForDecl>) {
            IndexModuleItemsRec(node.body_items, prefix, AstPathStepKind::kGenForBody, out_index,
                                out_var_init_index);
          }
        },
        items[i].node);
    prefix.steps.pop_back();
  }
}

[[nodiscard]] Result<AstOrdinalTable> BuildAstOrdinalTable(const CanonicalInstanceBody& body) {
  if (body.decl == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal,
                    "cannot extract AstOrdinalTable from CanonicalInstanceBody with null decl"));
  }
  if (body.assigns.size() != body.assign_gen_ctxs.size() ||
      body.aliases.size() != body.alias_gen_ctxs.size() ||
      body.processes.size() != body.process_gen_ctxs.size() ||
      body.gates.size() != body.gate_gen_ctxs.size() ||
      body.subprograms.size() != body.subprogram_gen_ctxs.size() ||
      body.sva_decls.size() != body.sva_decl_gen_ctxs.size() ||
      body.concurrent_asserts.size() != body.concurrent_assert_gen_ctxs.size()) {
    return std::unexpected(Error::Make(
        ErrorCode::kInternal,
        "cannot extract AstOrdinalTable from CanonicalInstanceBody with incomplete AST vectors"));
  }

  AstOrdinalTable ord;
  std::unordered_map<const void*, AstItemPath> item_index;
  std::unordered_map<const Expr*, AstItemPath> var_init_index;
  std::unordered_map<const Expr*, uint32_t> port_init_index;

  AstItemPath prefix;
  IndexModuleItemsRec(body.decl->items, prefix, AstPathStepKind::kModuleItem, item_index,
                      var_init_index);
  for (uint32_t pi = 0; pi < static_cast<uint32_t>(body.decl->ports.size()); ++pi) {
    if (body.decl->ports[pi].default_value != nullptr) {
      port_init_index.emplace(body.decl->ports[pi].default_value.get(), pi);
    }
  }

  auto lookup_item = [&](const void* ptr, std::string_view what) -> Result<AstItemPath> {
    if (ptr == nullptr) {
      return AstItemPath{};
    }
    if (const auto it = item_index.find(ptr); it != item_index.end()) {
      return it->second;
    }
    return std::unexpected(
        Error::Make(ErrorCode::kInternal,
                    sv::Format("failed to index {} AST pointer into AstOrdinalTable", what)));
  };

  ord.port_init_indices.reserve(body.ports.size());
  for (const ElaboratedSignal& p : body.ports) {
    if (p.init_expr != nullptr) {
      const auto it = port_init_index.find(p.init_expr);
      if (it == port_init_index.end()) {
        return std::unexpected(Error::Make(
            ErrorCode::kInternal,
            sv::Format("failed to index port '{}' init_expr into AstOrdinalTable", p.name)));
      }
      ord.port_init_indices.push_back(it->second);
    } else {
      ord.port_init_indices.push_back(kInvalidPartitionIndex);
    }
  }

  ord.signal_var_paths.reserve(body.signals.size());
  for (const ElaboratedSignal& s : body.signals) {
    if (s.init_expr != nullptr) {
      const auto it = var_init_index.find(s.init_expr);
      if (it == var_init_index.end()) {
        return std::unexpected(Error::Make(
            ErrorCode::kInternal,
            sv::Format("failed to index signal '{}' init_expr into AstOrdinalTable", s.name)));
      }
      ord.signal_var_paths.push_back(it->second);
    } else {
      ord.signal_var_paths.emplace_back();
    }
  }

  auto collect_ptrs = [&](const auto& ptr_vec, std::vector<AstItemPath>& dst,
                          std::string_view what) -> Status {
    dst.reserve(ptr_vec.size());
    for (const auto* p : ptr_vec) {
      if (p == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kInternal,
                        sv::Format("null {} AST pointer while building AstOrdinalTable", what)));
      }
      SV_ASSIGN_OR_RETURN(AstItemPath path, lookup_item(static_cast<const void*>(p), what));
      dst.push_back(std::move(path));
    }
    return OkStatus();
  };

  SV_RETURN_IF_ERROR(collect_ptrs(body.assigns, ord.assign_paths, "assign"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.aliases, ord.alias_paths, "alias"));
  SV_ASSIGN_OR_RETURN(
      ord.default_disable_iff_path,
      lookup_item(static_cast<const void*>(body.default_disable_iff), "default_disable_iff"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.processes, ord.process_paths, "process"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.gates, ord.gate_paths, "gate"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.subprograms, ord.subprogram_paths, "subprogram"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.dpi_decls, ord.dpi_paths, "dpi"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.modports, ord.modport_paths, "modport"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.clockings, ord.clocking_paths, "clocking"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.binds, ord.bind_paths, "bind"));

  ord.active_bind_paths.reserve(body.active_binds.size());
  for (const ActiveBind& ab : body.active_binds) {
    if (ab.decl == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kInternal, "null active_bind AST pointer while building AstOrdinalTable"));
    }
    SV_ASSIGN_OR_RETURN(AstItemPath path,
                        lookup_item(static_cast<const void*>(ab.decl), "active_bind"));
    ord.active_bind_paths.push_back(std::move(path));
  }

  SV_RETURN_IF_ERROR(collect_ptrs(body.classes, ord.class_paths, "class"));
  SV_RETURN_IF_ERROR(
      collect_ptrs(body.out_of_block_constraints, ord.constraint_paths, "constraint"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.covergroups, ord.covergroup_paths, "covergroup"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.sva_decls, ord.sva_decl_paths, "sva_decl"));
  SV_RETURN_IF_ERROR(
      collect_ptrs(body.concurrent_asserts, ord.concurrent_assert_paths, "concurrent_assert"));
  SV_RETURN_IF_ERROR(collect_ptrs(body.specify_blocks, ord.specify_block_paths, "specify_block"));

  ord.child_inst_paths.reserve(body.child_specs.size());
  ord.child_module_names.reserve(body.child_specs.size());
  ord.child_library_names.reserve(body.child_specs.size());
  for (const CanonicalChildSpec& spec : body.child_specs) {
    if (spec.inst_ast == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      sv::Format("null child_spec '{}' inst_ast while building AstOrdinalTable",
                                 spec.inst_name)));
    }
    SV_ASSIGN_OR_RETURN(AstItemPath cpath,
                        lookup_item(static_cast<const void*>(spec.inst_ast), "child_inst"));
    ord.child_inst_paths.push_back(std::move(cpath));
    if (spec.child_mod != nullptr) {
      ord.child_module_names.push_back(spec.child_mod->name);
      ord.child_library_names.push_back(
          spec.child_mod->library_name.empty() ? "work" : spec.child_mod->library_name);
    } else {
      ord.child_module_names.push_back(spec.inst_ast->module_type);
      ord.child_library_names.emplace_back("work");
    }
  }
  return ord;
}

[[nodiscard]] const syntax::ModuleItem* ResolveAstItemPath(const ModuleDecl& mod,
                                                           const AstItemPath& path) noexcept {
  if (path.steps.empty()) {
    return nullptr;
  }
  const AstPathStep& first = path.steps[0];
  if (first.kind != AstPathStepKind::kModuleItem || first.index >= mod.items.size()) {
    return nullptr;
  }
  const syntax::ModuleItem* cur = &mod.items[first.index];
  for (size_t s = 1; s < path.steps.size(); ++s) {
    const AstPathStep& step = path.steps[s];
    switch (step.kind) {
      case AstPathStepKind::kGenIfThen: {
        const auto* gi = std::get_if<syntax::GenerateIfDecl>(&cur->node);
        if (gi == nullptr || step.index >= gi->then_items.size()) {
          return nullptr;
        }
        cur = &gi->then_items[step.index];
        break;
      }
      case AstPathStepKind::kGenIfElse: {
        const auto* gi = std::get_if<syntax::GenerateIfDecl>(&cur->node);
        if (gi == nullptr || step.index >= gi->else_items.size()) {
          return nullptr;
        }
        cur = &gi->else_items[step.index];
        break;
      }
      case AstPathStepKind::kGenForBody: {
        const auto* gf = std::get_if<syntax::GenerateForDecl>(&cur->node);
        if (gf == nullptr || step.index >= gf->body_items.size()) {
          return nullptr;
        }
        cur = &gf->body_items[step.index];
        break;
      }
      case AstPathStepKind::kModuleItem:
        return nullptr;
    }
  }
  return cur;
}

template <typename T>
[[nodiscard]] bool RebindTypedPtrVec(const ModuleDecl& mod, const std::vector<AstItemPath>& paths,
                                     std::vector<const T*>& out_ptrs) noexcept {
  out_ptrs.clear();
  out_ptrs.reserve(paths.size());
  for (const AstItemPath& path : paths) {
    if (path.steps.empty()) {
      return false;
    }
    const syntax::ModuleItem* item = ResolveAstItemPath(mod, path);
    if (item == nullptr) {
      return false;
    }
    const auto* typed = std::get_if<T>(&item->node);
    if (typed == nullptr) {
      return false;
    }
    out_ptrs.push_back(typed);
  }
  return true;
}

[[nodiscard]] const ModuleDecl* LookupModuleForRebind(
    std::string_view module_name, std::string_view library_name,
    const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const std::unordered_map<std::string, const ModuleDecl*>& modules_by_lib) noexcept {
  if (!library_name.empty()) {
    std::string lib_key;
    lib_key.reserve(library_name.size() + 1u + module_name.size());
    lib_key.append(library_name);
    lib_key.push_back('\0');
    lib_key.append(module_name);
    if (const auto lit = modules_by_lib.find(lib_key);
        lit != modules_by_lib.end() && lit->second != nullptr) {
      return lit->second;
    }
  }
  if (const auto mit = modules.find(std::string(module_name));
      mit != modules.end() && mit->second != nullptr) {
    return mit->second;
  }
  return nullptr;
}

struct PartitionExtractor {
  PersistedSemaPartition out;
  const SourceManager* sources = nullptr;
  std::unordered_map<std::string, uint32_t> string_index;
  std::unordered_map<uint32_t, uint32_t> src_file_to_local;
  std::unordered_map<StableHash128, std::vector<uint32_t>> type_buckets;
  std::unordered_map<const UnitScopeTables*, uint32_t> unit_scope_index;
  std::unordered_map<const GenerateContext*, uint32_t> gen_ctx_index;
  std::unordered_map<const CanonicalInstanceBody*, uint32_t> body_index;

  uint32_t InternString(std::string_view s) {
    const std::string key(s);
    const auto [it, inserted] =
        string_index.emplace(key, static_cast<uint32_t>(out.strings.size()));
    if (inserted) {
      out.strings.push_back(key);
    }
    return it->second;
  }

  uint32_t InternFileId(uint32_t src_file_id) {
    if (src_file_id == 0u || sources == nullptr) {
      return 0u;
    }
    if (const auto it = src_file_to_local.find(src_file_id); it != src_file_to_local.end()) {
      return it->second;
    }
    const syntax::SourceFile* sf = sources->GetFile(src_file_id);
    if (sf == nullptr) {
      return 0u;
    }
    out.file_paths.push_back(sf->path);
    const auto local_id = static_cast<uint32_t>(out.file_paths.size());
    src_file_to_local.emplace(src_file_id, local_id);
    return local_id;
  }

  SourceLoc LocalizeLoc(const SourceLoc& loc) {
    return SourceLoc{
        .file = InternFileId(loc.file),
        .line = loc.line,
        .column = loc.column,
        .expansion_file = InternFileId(loc.expansion_file),
        .expansion_line = loc.expansion_line,
    };
  }

  uint32_t InternType(const ResolvedType& rt) {
    ResolvedType clean = StripTypeAstPtrs(rt);
    auto& bucket = type_buckets[clean.type_guid];
    for (const uint32_t idx : bucket) {
      if (ResolvedTypesExactEqual(out.types[idx], clean)) {
        return idx;
      }
    }
    const auto new_idx = static_cast<uint32_t>(out.types.size());
    out.types.push_back(std::move(clean));
    bucket.push_back(new_idx);
    return new_idx;
  }

  std::vector<PersistedNamedConst> PackConstMap(
      const std::unordered_map<std::string, ConstValue>& m) {
    std::vector<std::pair<std::string, ConstValue>> sorted(m.begin(), m.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<PersistedNamedConst> res;
    res.reserve(sorted.size());
    for (auto& [k, v] : sorted) {
      res.push_back(PersistedNamedConst{.name_id = InternString(k), .value = std::move(v)});
    }
    return res;
  }

  std::vector<PersistedNamedArrayConst> PackArrayConstMap(
      const std::unordered_map<std::string, std::vector<ConstValue>>& m) {
    std::vector<std::pair<std::string, const std::vector<ConstValue>*>> sorted;
    sorted.reserve(m.size());
    for (const auto& [k, v] : m) {
      sorted.emplace_back(k, &v);
    }
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<PersistedNamedArrayConst> res;
    res.reserve(sorted.size());
    for (const auto& [k, vp] : sorted) {
      res.push_back(PersistedNamedArrayConst{.name_id = InternString(k), .elements = *vp});
    }
    return res;
  }

  std::vector<PersistedNamedAggregateConst> PackAggConstMap(
      const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>& m) {
    std::vector<std::pair<std::string, const AggregateConstValue*>> sorted;
    sorted.reserve(m.size());
    for (const auto& [k, v] : m) {
      if (v != nullptr) {
        sorted.emplace_back(k, v.get());
      }
    }
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<PersistedNamedAggregateConst> res;
    res.reserve(sorted.size());
    for (const auto& [k, vp] : sorted) {
      res.push_back(PersistedNamedAggregateConst{.name_id = InternString(k), .value = *vp});
    }
    return res;
  }

  std::vector<PersistedNamedType> PackTypeMap(
      const std::unordered_map<std::string, ResolvedType>& m) {
    std::vector<std::pair<std::string, const ResolvedType*>> sorted;
    sorted.reserve(m.size());
    for (const auto& [k, v] : m) {
      sorted.emplace_back(k, &v);
    }
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<PersistedNamedType> res;
    res.reserve(sorted.size());
    for (const auto& [k, vp] : sorted) {
      res.push_back(PersistedNamedType{.name_id = InternString(k), .type_idx = InternType(*vp)});
    }
    return res;
  }

  std::vector<PersistedNamedEnum> PackEnumMap(const std::unordered_map<std::string, Logic4>& m) {
    std::vector<std::pair<std::string, Logic4>> sorted(m.begin(), m.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<PersistedNamedEnum> res;
    res.reserve(sorted.size());
    for (auto& [k, v] : sorted) {
      res.push_back(PersistedNamedEnum{.name_id = InternString(k), .value = std::move(v)});
    }
    return res;
  }

  uint32_t InternUnitScope(const UnitScopeTables* us) {
    if (us == nullptr) {
      return kInvalidPartitionIndex;
    }
    if (const auto it = unit_scope_index.find(us); it != unit_scope_index.end()) {
      return it->second;
    }
    PersistedUnitScope pus;
    pus.params = PackConstMap(us->params);
    pus.array_params = PackArrayConstMap(us->array_params);
    pus.aggregate_params = PackAggConstMap(us->aggregate_params);
    pus.param_types = PackTypeMap(us->param_types);
    pus.typedefs = PackTypeMap(us->typedefs);
    pus.enum_constants = PackEnumMap(us->enum_constants);
    const auto idx = static_cast<uint32_t>(out.unit_scopes.size());
    out.unit_scopes.push_back(std::move(pus));
    unit_scope_index.emplace(us, idx);
    return idx;
  }

  uint32_t InternGenCtx(const GenerateContext* gc) {
    if (gc == nullptr) {
      return kInvalidPartitionIndex;
    }
    if (const auto it = gen_ctx_index.find(gc); it != gen_ctx_index.end()) {
      return it->second;
    }
    PersistedGenerateContext pgc;
    pgc.prefix_id = InternString(gc->prefix);
    pgc.params = PackConstMap(gc->params);
    pgc.array_params = PackArrayConstMap(gc->array_params);
    pgc.aggregate_params = PackAggConstMap(gc->aggregate_params);
    pgc.param_types = PackTypeMap(gc->param_types);
    const auto idx = static_cast<uint32_t>(out.gen_ctxs.size());
    out.gen_ctxs.push_back(std::move(pgc));
    gen_ctx_index.emplace(gc, idx);
    return idx;
  }

  PersistedSignal PackSignal(const ElaboratedSignal& sig) {
    return PersistedSignal{
        .name_id = InternString(sig.name),
        .port_dir = sig.port_dir,
        .type_idx = InternType(sig.type),
        .unpacked_dims = sig.unpacked_dims,
        .is_static = sig.is_static,
        .is_untyped = sig.is_untyped,
        .gen_ctx_idx = InternGenCtx(sig.gen_ctx.get()),
        .loc = LocalizeLoc(sig.loc),
    };
  }

  Result<uint32_t> InternBody(const CanonicalInstanceBody& body) {
    if (const auto it = body_index.find(&body); it != body_index.end()) {
      return it->second;
    }
    SV_ASSIGN_OR_RETURN(AstOrdinalTable ordinals, BuildAstOrdinalTable(body));
    const auto idx = static_cast<uint32_t>(out.bodies.size());
    body_index.emplace(&body, idx);

    PersistedCanonicalBody pb;
    pb.module_name_id = InternString(body.module_name);
    pb.library_name_id = InternString(body.library_name);
    pb.is_cell = body.is_cell;
    pb.is_interface = body.is_interface;
    pb.is_program = body.is_program;
    pb.is_checker = body.is_checker;
    pb.timescale = body.timescale;
    pb.loc = LocalizeLoc(body.loc);
    pb.unit_scope_idx = InternUnitScope(body.unit_scope.get());
    pb.params = PackConstMap(body.params);
    pb.array_params = PackArrayConstMap(body.array_params);
    pb.aggregate_params = PackAggConstMap(body.aggregate_params);
    pb.param_types = PackTypeMap(body.param_types);
    pb.typedefs = PackTypeMap(body.typedefs);
    pb.enum_constants = PackEnumMap(body.enum_constants);

    pb.ports.reserve(body.ports.size());
    for (const ElaboratedSignal& p : body.ports) {
      pb.ports.push_back(PackSignal(p));
    }
    pb.signals.reserve(body.signals.size());
    for (const ElaboratedSignal& s : body.signals) {
      pb.signals.push_back(PackSignal(s));
    }

    auto pack_gc_vec = [&](const auto& vec, std::vector<uint32_t>& dst) {
      dst.reserve(vec.size());
      for (const auto& gc : vec) {
        dst.push_back(InternGenCtx(gc.get()));
      }
    };
    pack_gc_vec(body.assign_gen_ctxs, pb.assign_gen_ctx_indices);
    pack_gc_vec(body.alias_gen_ctxs, pb.alias_gen_ctx_indices);
    pack_gc_vec(body.process_gen_ctxs, pb.process_gen_ctx_indices);
    pack_gc_vec(body.gate_gen_ctxs, pb.gate_gen_ctx_indices);
    pack_gc_vec(body.subprogram_gen_ctxs, pb.subprogram_gen_ctx_indices);
    pack_gc_vec(body.sva_decl_gen_ctxs, pb.sva_decl_gen_ctx_indices);
    pack_gc_vec(body.concurrent_assert_gen_ctxs, pb.concurrent_assert_gen_ctx_indices);

    pb.active_binds.reserve(body.active_binds.size());
    for (const ActiveBind& ab : body.active_binds) {
      PersistedActiveBind pab;
      pab.gen_prefix_id = InternString(ab.gen_prefix);
      pab.resolved_target_id = InternString(ab.resolved_target);
      pab.resolved_instance_ids.reserve(ab.resolved_instances.size());
      for (const std::string& ri : ab.resolved_instances) {
        pab.resolved_instance_ids.push_back(InternString(ri));
      }
      pab.bind_params = PackConstMap(ab.bind_params);
      pab.bind_array_params = PackArrayConstMap(ab.bind_array_params);
      pab.bind_aggregate_params = PackAggConstMap(ab.bind_aggregate_params);
      pab.bind_param_types = PackTypeMap(ab.bind_param_types);
      pb.active_binds.push_back(std::move(pab));
    }

    pb.instance_arrays = body.instance_arrays;

    pb.bound_transition_bins.reserve(body.bound_transition_bins.size());
    for (const BoundTransitionBin& btb : body.bound_transition_bins) {
      PersistedBoundTransitionBin pbtb;
      pbtb.covergroup_name_id = InternString(btb.covergroup_name);
      pbtb.coverpoint_name_id = InternString(btb.coverpoint_name);
      pbtb.bin_name_id = InternString(btb.bin_name);
      pbtb.bin_kind = btb.bin_kind;
      pbtb.is_wildcard = btb.is_wildcard;
      pbtb.fixed_array_size = btb.fixed_array_size;
      pbtb.loc = LocalizeLoc(btb.loc);
      pbtb.sequences.reserve(btb.sequences.size());
      for (const auto& seq : btb.sequences) {
        std::vector<PersistedBoundTransStep> pseq;
        pseq.reserve(seq.size());
        for (const BoundTransStep& step : seq) {
          PersistedBoundTransStep pstep;
          pstep.repeat_kind = step.repeat_kind;
          pstep.min_repeat = step.min_repeat;
          pstep.max_repeat = step.max_repeat;
          pstep.is_const_repeat = step.is_const_repeat;
          pstep.values.reserve(step.values.size());
          for (const BoundBinRange& r : step.values) {
            pstep.values.push_back(PersistedBoundBinRange{
                .low = r.low,
                .high = r.high,
                .is_range = r.is_range,
                .is_open_low = r.is_open_low,
                .is_open_high = r.is_open_high,
                .is_const = r.is_const,
            });
          }
          pseq.push_back(std::move(pstep));
        }
        pbtb.sequences.push_back(std::move(pseq));
      }
      pb.bound_transition_bins.push_back(std::move(pbtb));
    }

    pb.timing_checks.reserve(body.timing_checks.size());
    for (const ElaboratedTimingCheck& tc : body.timing_checks) {
      ElaboratedTimingCheck copy = tc;
      copy.loc = LocalizeLoc(tc.loc);
      pb.timing_checks.push_back(std::move(copy));
    }

    pb.child_specs.reserve(body.child_specs.size());
    for (const CanonicalChildSpec& spec : body.child_specs) {
      const std::string cmod_name =
          spec.child_mod != nullptr
              ? spec.child_mod->name
              : (spec.inst_ast != nullptr ? spec.inst_ast->module_type : std::string{});
      const std::string clib_name =
          (spec.child_mod != nullptr && !spec.child_mod->library_name.empty())
              ? spec.child_mod->library_name
              : std::string("work");
      pb.child_specs.push_back(PersistedChildSpec{
          .inst_name_id = InternString(spec.inst_name),
          .child_module_name_id = InternString(cmod_name),
          .child_library_name_id = InternString(clib_name),
          .gen_ctx_idx = InternGenCtx(spec.gen_ctx.get()),
          .array_elem_index = spec.array_elem_index,
          .array_total_elems = spec.array_total_elems,
          .overrides = PackConstMap(spec.overrides),
          .array_overrides = PackArrayConstMap(spec.array_overrides),
          .aggregate_overrides = PackAggConstMap(spec.aggregate_overrides),
          .type_overrides = PackTypeMap(spec.type_overrides),
      });
    }

    pb.defparams.reserve(body.defparams.size());
    for (const CanonicalDefparam& dp : body.defparams) {
      CanonicalDefparam copy = dp;
      copy.loc = LocalizeLoc(dp.loc);
      pb.defparams.push_back(std::move(copy));
    }

    out.bodies.push_back(std::move(pb));
    out.body_ordinals.push_back(std::move(ordinals));
    return idx;
  }

  Result<uint32_t> PackInstanceRec(const ElaboratedInstance& inst, uint32_t parent_child_spec_idx,
                                   uint32_t depth) {
    if (depth > kMaxSemaPartitionDepth) {
      return std::unexpected(Error::Make(
          ErrorCode::kResourceLimit, "PersistedSemaPartition extraction hierarchy depth exceeded"));
    }
    const auto node_idx = static_cast<uint32_t>(out.instance_nodes.size());
    out.instance_nodes.emplace_back();

    uint32_t bidx = kInvalidPartitionIndex;
    if (inst.canonical_body != nullptr) {
      SV_ASSIGN_OR_RETURN(bidx, InternBody(*inst.canonical_body));
    }

    PersistedInstanceNode node;
    node.inst_name_id = InternString(inst.inst_name);
    node.full_path_id = InternString(inst.full_path);
    node.module_name_id = InternString(inst.module_name);
    node.library_name_id = InternString(inst.library_name);
    node.is_cell = inst.is_cell;
    node.is_interface = inst.is_interface;
    node.is_program = inst.is_program;
    node.is_checker = inst.is_checker;
    node.is_bind = inst.is_bind;
    node.timescale = inst.timescale;
    node.body_idx = bidx;
    node.parent_child_spec_idx = parent_child_spec_idx;
    node.gen_ctx_idx = InternGenCtx(inst.gen_ctx.get());
    node.array_elem_index = inst.array_elem_index;
    node.array_total_elems = inst.array_total_elems;
    node.loc = LocalizeLoc(inst.loc);
    node.port_bindings = inst.port_bindings;

    const auto& specs = inst.Body().child_specs;
    std::vector<uint32_t> child_indices;
    child_indices.reserve(inst.children.size());
    for (size_t ci = 0; ci < inst.children.size(); ++ci) {
      const ElaboratedInstance& ch = inst.children[ci];
      uint32_t spec_idx = kInvalidPartitionIndex;
      if (!ch.is_bind) {
        if (ci < specs.size() && specs[ci].inst_name == ch.inst_name) {
          spec_idx = static_cast<uint32_t>(ci);
        } else {
          for (size_t si = 0; si < specs.size(); ++si) {
            if (specs[si].inst_name == ch.inst_name) {
              spec_idx = static_cast<uint32_t>(si);
              break;
            }
          }
        }
      }
      SV_ASSIGN_OR_RETURN(const uint32_t child_idx, PackInstanceRec(ch, spec_idx, depth + 1u));
      child_indices.push_back(child_idx);
    }
    node.child_node_indices = std::move(child_indices);
    out.instance_nodes[node_idx] = std::move(node);
    return node_idx;
  }
};

}  // namespace

Result<PersistedSemaPartition> ExtractPersistedSemaPartition(
    const CanonicalInstanceBody& root_body, const ElaboratedInstance* root_subtree,
    const Digest256& partition_key, StableHash128 own_body_hash, StableHash128 param_env_hash,
    StableHash128 dep_interface_hash, StableHash128 subtree_hash, std::string_view full_path,
    bool used_hier_lookup, bool thin_elab, const SourceManager* sources,
    std::string_view compiler_abi_tag) {
  PartitionExtractor ex;
  ex.sources = sources;
  ex.out.version = kSemaPartitionFormatVersion;
  ex.out.flags = (root_subtree != nullptr ? kSemaPartitionFlagHasSubtree : 0u) |
                 (used_hier_lookup ? kSemaPartitionFlagUsedHierLookup : 0u) |
                 (thin_elab ? kSemaPartitionFlagThinElab : 0u) |
                 (!root_body.defparams.empty() ? kSemaPartitionFlagHasDefparams : 0u);
  ex.out.partition_key = partition_key;
  ex.out.own_body_hash = own_body_hash;
  ex.out.param_env_hash = param_env_hash;
  ex.out.dep_interface_hash = dep_interface_hash;
  ex.out.subtree_hash = subtree_hash;
  ex.out.module_name = root_body.module_name;
  ex.out.library_name = root_body.library_name.empty() ? "work" : root_body.library_name;
  ex.out.full_path = std::string(full_path);
  ex.out.compiler_abi_tag = std::string(compiler_abi_tag);

  SV_ASSIGN_OR_RETURN(const uint32_t root_bidx, ex.InternBody(root_body));
  (void)root_bidx;
  if (root_subtree != nullptr) {
    SV_ASSIGN_OR_RETURN(const uint32_t root_nidx,
                        ex.PackInstanceRec(*root_subtree, kInvalidPartitionIndex, 0u));
    (void)root_nidx;
  }
  return std::move(ex.out);
}

Result<MaterializedSemaPartition> MaterializePersistedSemaPartition(
    const PersistedSemaPartition& partition, SourceManager* target_sources,
    const SourceManager* readonly_sources) {
  if (partition.version != kSemaPartitionFormatVersion) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        sv::Format("unsupported PersistedSemaPartition version {}", partition.version)));
  }
  if (partition.bodies.size() != partition.body_ordinals.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "PersistedSemaPartition bodies/body_ordinals size mismatch"));
  }

  auto get_str = [&](uint32_t id, std::string_view what) -> Result<std::string> {
    if (id >= partition.strings.size()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format("PersistedSemaPartition {} string id out of bounds", what)));
    }
    return partition.strings[id];
  };

  auto get_type = [&](uint32_t idx, std::string_view what) -> Result<ResolvedType> {
    if (idx >= partition.types.size()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format("PersistedSemaPartition {} type index out of bounds", what)));
    }
    return partition.types[idx];
  };

  // Build local_file_id -> target_file_id map.
  std::vector<uint32_t> file_id_remap(partition.file_paths.size() + 1u, 0u);
  if (target_sources != nullptr) {
    std::unordered_map<std::string, uint32_t> existing;
    for (const syntax::SourceFile& sf : target_sources->Files()) {
      existing.try_emplace(sf.path, sf.id);
    }
    for (size_t i = 0; i < partition.file_paths.size(); ++i) {
      const std::string& fpath = partition.file_paths[i];
      if (const auto it = existing.find(fpath); it != existing.end()) {
        file_id_remap[i + 1u] = it->second;
      } else {
        const uint32_t new_id = target_sources->AddBuffer(fpath, {});
        existing.emplace(fpath, new_id);
        file_id_remap[i + 1u] = new_id;
      }
    }
  } else if (readonly_sources != nullptr) {
    std::unordered_map<std::string, uint32_t> existing;
    for (const syntax::SourceFile& sf : readonly_sources->Files()) {
      existing.try_emplace(sf.path, sf.id);
    }
    for (size_t i = 0; i < partition.file_paths.size(); ++i) {
      if (const auto it = existing.find(partition.file_paths[i]); it != existing.end()) {
        file_id_remap[i + 1u] = it->second;
      }
    }
  }

  auto remap_file = [&](uint32_t local_id) noexcept -> uint32_t {
    return (local_id < file_id_remap.size()) ? file_id_remap[local_id] : 0u;
  };
  auto remap_loc = [&](const SourceLoc& loc) noexcept -> SourceLoc {
    return SourceLoc{
        .file = remap_file(loc.file),
        .line = loc.line,
        .column = loc.column,
        .expansion_file = remap_file(loc.expansion_file),
        .expansion_line = loc.expansion_line,
    };
  };

  auto unpack_const_map = [&](const std::vector<PersistedNamedConst>& src,
                              std::unordered_map<std::string, ConstValue>& dst) -> Status {
    dst.reserve(src.size());
    for (const PersistedNamedConst& item : src) {
      SV_ASSIGN_OR_RETURN(std::string k, get_str(item.name_id, "const_map"));
      dst.emplace(std::move(k), item.value);
    }
    return OkStatus();
  };

  auto unpack_array_map =
      [&](const std::vector<PersistedNamedArrayConst>& src,
          std::unordered_map<std::string, std::vector<ConstValue>>& dst) -> Status {
    dst.reserve(src.size());
    for (const PersistedNamedArrayConst& item : src) {
      SV_ASSIGN_OR_RETURN(std::string k, get_str(item.name_id, "array_map"));
      dst.emplace(std::move(k), item.elements);
    }
    return OkStatus();
  };

  auto unpack_agg_map =
      [&](const std::vector<PersistedNamedAggregateConst>& src,
          std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>& dst)
      -> Status {
    dst.reserve(src.size());
    for (const PersistedNamedAggregateConst& item : src) {
      SV_ASSIGN_OR_RETURN(std::string k, get_str(item.name_id, "agg_map"));
      dst.emplace(std::move(k), std::make_shared<const AggregateConstValue>(item.value));
    }
    return OkStatus();
  };

  auto unpack_type_map = [&](const std::vector<PersistedNamedType>& src,
                             std::unordered_map<std::string, ResolvedType>& dst) -> Status {
    dst.reserve(src.size());
    for (const PersistedNamedType& item : src) {
      SV_ASSIGN_OR_RETURN(std::string k, get_str(item.name_id, "type_map"));
      SV_ASSIGN_OR_RETURN(ResolvedType rt, get_type(item.type_idx, "type_map"));
      dst.emplace(std::move(k), std::move(rt));
    }
    return OkStatus();
  };

  auto unpack_enum_map = [&](const std::vector<PersistedNamedEnum>& src,
                             std::unordered_map<std::string, Logic4>& dst) -> Status {
    dst.reserve(src.size());
    for (const PersistedNamedEnum& item : src) {
      SV_ASSIGN_OR_RETURN(std::string k, get_str(item.name_id, "enum_map"));
      dst.emplace(std::move(k), item.value);
    }
    return OkStatus();
  };

  // Materialize unit scopes.
  std::vector<std::shared_ptr<const UnitScopeTables>> unit_scopes;
  unit_scopes.reserve(partition.unit_scopes.size());
  for (const PersistedUnitScope& pus : partition.unit_scopes) {
    auto us = std::make_shared<UnitScopeTables>();
    SV_RETURN_IF_ERROR(unpack_const_map(pus.params, us->params));
    SV_RETURN_IF_ERROR(unpack_array_map(pus.array_params, us->array_params));
    SV_RETURN_IF_ERROR(unpack_agg_map(pus.aggregate_params, us->aggregate_params));
    SV_RETURN_IF_ERROR(unpack_type_map(pus.param_types, us->param_types));
    SV_RETURN_IF_ERROR(unpack_type_map(pus.typedefs, us->typedefs));
    SV_RETURN_IF_ERROR(unpack_enum_map(pus.enum_constants, us->enum_constants));
    unit_scopes.push_back(std::move(us));
  }

  // Materialize generate contexts (mutable shared_ptr for concurrent_assert_gen_ctxs
  // compatibility).
  std::vector<std::shared_ptr<GenerateContext>> gen_ctxs;
  gen_ctxs.reserve(partition.gen_ctxs.size());
  for (const PersistedGenerateContext& pgc : partition.gen_ctxs) {
    auto gc = std::make_shared<GenerateContext>();
    SV_ASSIGN_OR_RETURN(gc->prefix, get_str(pgc.prefix_id, "gen_ctx.prefix"));
    SV_RETURN_IF_ERROR(unpack_const_map(pgc.params, gc->params));
    SV_RETURN_IF_ERROR(unpack_array_map(pgc.array_params, gc->array_params));
    SV_RETURN_IF_ERROR(unpack_agg_map(pgc.aggregate_params, gc->aggregate_params));
    SV_RETURN_IF_ERROR(unpack_type_map(pgc.param_types, gc->param_types));
    gen_ctxs.push_back(std::move(gc));
  }

  auto get_gen_ctx = [&](uint32_t idx) -> Result<std::shared_ptr<GenerateContext>> {
    if (idx == kInvalidPartitionIndex) {
      return std::shared_ptr<GenerateContext>{};
    }
    if (idx >= gen_ctxs.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "PersistedSemaPartition gen_ctx index out of bounds"));
    }
    return gen_ctxs[idx];
  };

  auto unpack_signal = [&](const PersistedSignal& ps) -> Result<ElaboratedSignal> {
    ElaboratedSignal sig;
    SV_ASSIGN_OR_RETURN(sig.name, get_str(ps.name_id, "signal.name"));
    sig.port_dir = ps.port_dir;
    SV_ASSIGN_OR_RETURN(sig.type, get_type(ps.type_idx, "signal.type"));
    sig.unpacked_dims = ps.unpacked_dims;
    sig.init_expr = nullptr;
    sig.is_static = ps.is_static;
    sig.is_untyped = ps.is_untyped;
    SV_ASSIGN_OR_RETURN(sig.gen_ctx, get_gen_ctx(ps.gen_ctx_idx));
    sig.loc = remap_loc(ps.loc);
    return sig;
  };

  MaterializedSemaPartition result;
  result.bodies.reserve(partition.bodies.size());

  for (const PersistedCanonicalBody& pb : partition.bodies) {
    auto body = std::make_shared<CanonicalInstanceBody>();
    SV_ASSIGN_OR_RETURN(body->module_name, get_str(pb.module_name_id, "body.module_name"));
    SV_ASSIGN_OR_RETURN(body->library_name, get_str(pb.library_name_id, "body.library_name"));
    body->is_cell = pb.is_cell;
    body->is_interface = pb.is_interface;
    body->is_program = pb.is_program;
    body->is_checker = pb.is_checker;
    body->timescale = pb.timescale;
    body->decl = nullptr;
    body->loc = remap_loc(pb.loc);
    if (pb.unit_scope_idx != kInvalidPartitionIndex) {
      if (pb.unit_scope_idx >= unit_scopes.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "PersistedSemaPartition unit_scope index out of bounds"));
      }
      body->unit_scope = unit_scopes[pb.unit_scope_idx];
    }

    SV_RETURN_IF_ERROR(unpack_const_map(pb.params, body->params));
    SV_RETURN_IF_ERROR(unpack_array_map(pb.array_params, body->array_params));
    SV_RETURN_IF_ERROR(unpack_agg_map(pb.aggregate_params, body->aggregate_params));
    SV_RETURN_IF_ERROR(unpack_type_map(pb.param_types, body->param_types));
    SV_RETURN_IF_ERROR(unpack_type_map(pb.typedefs, body->typedefs));
    SV_RETURN_IF_ERROR(unpack_enum_map(pb.enum_constants, body->enum_constants));

    body->ports.reserve(pb.ports.size());
    for (const PersistedSignal& ps : pb.ports) {
      SV_ASSIGN_OR_RETURN(ElaboratedSignal sig, unpack_signal(ps));
      body->ports.push_back(std::move(sig));
    }
    body->signals.reserve(pb.signals.size());
    for (const PersistedSignal& ps : pb.signals) {
      SV_ASSIGN_OR_RETURN(ElaboratedSignal sig, unpack_signal(ps));
      body->signals.push_back(std::move(sig));
    }

    auto unpack_const_gc_vec =
        [&](const std::vector<uint32_t>& src,
            std::vector<std::shared_ptr<const GenerateContext>>& dst) -> Status {
      dst.reserve(src.size());
      for (const uint32_t idx : src) {
        SV_ASSIGN_OR_RETURN(auto gc, get_gen_ctx(idx));
        dst.push_back(std::move(gc));
      }
      return OkStatus();
    };
    SV_RETURN_IF_ERROR(unpack_const_gc_vec(pb.assign_gen_ctx_indices, body->assign_gen_ctxs));
    SV_RETURN_IF_ERROR(unpack_const_gc_vec(pb.alias_gen_ctx_indices, body->alias_gen_ctxs));
    SV_RETURN_IF_ERROR(unpack_const_gc_vec(pb.process_gen_ctx_indices, body->process_gen_ctxs));
    SV_RETURN_IF_ERROR(unpack_const_gc_vec(pb.gate_gen_ctx_indices, body->gate_gen_ctxs));
    SV_RETURN_IF_ERROR(
        unpack_const_gc_vec(pb.subprogram_gen_ctx_indices, body->subprogram_gen_ctxs));
    SV_RETURN_IF_ERROR(unpack_const_gc_vec(pb.sva_decl_gen_ctx_indices, body->sva_decl_gen_ctxs));

    body->concurrent_assert_gen_ctxs.reserve(pb.concurrent_assert_gen_ctx_indices.size());
    for (const uint32_t idx : pb.concurrent_assert_gen_ctx_indices) {
      SV_ASSIGN_OR_RETURN(auto gc, get_gen_ctx(idx));
      body->concurrent_assert_gen_ctxs.push_back(std::move(gc));
    }

    body->active_binds.reserve(pb.active_binds.size());
    for (const PersistedActiveBind& pab : pb.active_binds) {
      ActiveBind ab;
      ab.decl = nullptr;
      SV_ASSIGN_OR_RETURN(ab.gen_prefix, get_str(pab.gen_prefix_id, "active_bind.gen_prefix"));
      SV_ASSIGN_OR_RETURN(ab.resolved_target,
                          get_str(pab.resolved_target_id, "active_bind.resolved_target"));
      ab.resolved_instances.reserve(pab.resolved_instance_ids.size());
      for (const uint32_t rid : pab.resolved_instance_ids) {
        SV_ASSIGN_OR_RETURN(std::string ri, get_str(rid, "active_bind.resolved_instance"));
        ab.resolved_instances.push_back(std::move(ri));
      }
      SV_RETURN_IF_ERROR(unpack_const_map(pab.bind_params, ab.bind_params));
      SV_RETURN_IF_ERROR(unpack_array_map(pab.bind_array_params, ab.bind_array_params));
      SV_RETURN_IF_ERROR(unpack_agg_map(pab.bind_aggregate_params, ab.bind_aggregate_params));
      SV_RETURN_IF_ERROR(unpack_type_map(pab.bind_param_types, ab.bind_param_types));
      body->active_binds.push_back(std::move(ab));
    }

    body->instance_arrays = pb.instance_arrays;

    body->bound_transition_bins.reserve(pb.bound_transition_bins.size());
    for (const PersistedBoundTransitionBin& pbtb : pb.bound_transition_bins) {
      BoundTransitionBin btb;
      SV_ASSIGN_OR_RETURN(btb.covergroup_name,
                          get_str(pbtb.covergroup_name_id, "transition_bin.covergroup"));
      SV_ASSIGN_OR_RETURN(btb.coverpoint_name,
                          get_str(pbtb.coverpoint_name_id, "transition_bin.coverpoint"));
      SV_ASSIGN_OR_RETURN(btb.bin_name, get_str(pbtb.bin_name_id, "transition_bin.name"));
      btb.bin_kind = pbtb.bin_kind;
      btb.is_wildcard = pbtb.is_wildcard;
      btb.fixed_array_size = pbtb.fixed_array_size;
      btb.loc = remap_loc(pbtb.loc);
      btb.sequences.reserve(pbtb.sequences.size());
      for (const auto& pseq : pbtb.sequences) {
        std::vector<BoundTransStep> seq;
        seq.reserve(pseq.size());
        for (const PersistedBoundTransStep& pstep : pseq) {
          BoundTransStep step;
          step.repeat_kind = pstep.repeat_kind;
          step.min_repeat = pstep.min_repeat;
          step.max_repeat = pstep.max_repeat;
          step.is_const_repeat = pstep.is_const_repeat;
          step.values.reserve(pstep.values.size());
          for (const PersistedBoundBinRange& pr : pstep.values) {
            step.values.push_back(BoundBinRange{
                .low = pr.low,
                .high = pr.high,
                .is_range = pr.is_range,
                .is_open_low = pr.is_open_low,
                .is_open_high = pr.is_open_high,
                .is_const = pr.is_const,
            });
          }
          seq.push_back(std::move(step));
        }
        btb.sequences.push_back(std::move(seq));
      }
      body->bound_transition_bins.push_back(std::move(btb));
    }

    body->timing_checks.reserve(pb.timing_checks.size());
    for (const ElaboratedTimingCheck& tc : pb.timing_checks) {
      ElaboratedTimingCheck copy = tc;
      copy.loc = remap_loc(tc.loc);
      body->timing_checks.push_back(std::move(copy));
    }

    body->child_specs.reserve(pb.child_specs.size());
    for (const PersistedChildSpec& pcs : pb.child_specs) {
      CanonicalChildSpec spec;
      spec.child_mod = nullptr;
      spec.inst_ast = nullptr;
      SV_ASSIGN_OR_RETURN(spec.inst_name, get_str(pcs.inst_name_id, "child_spec.inst_name"));
      SV_ASSIGN_OR_RETURN(spec.gen_ctx, get_gen_ctx(pcs.gen_ctx_idx));
      spec.array_elem_index = pcs.array_elem_index;
      spec.array_total_elems = pcs.array_total_elems;
      SV_RETURN_IF_ERROR(unpack_const_map(pcs.overrides, spec.overrides));
      SV_RETURN_IF_ERROR(unpack_array_map(pcs.array_overrides, spec.array_overrides));
      SV_RETURN_IF_ERROR(unpack_agg_map(pcs.aggregate_overrides, spec.aggregate_overrides));
      SV_RETURN_IF_ERROR(unpack_type_map(pcs.type_overrides, spec.type_overrides));
      body->child_specs.push_back(std::move(spec));
    }

    body->defparams.reserve(pb.defparams.size());
    for (const CanonicalDefparam& dp : pb.defparams) {
      CanonicalDefparam copy = dp;
      copy.loc = remap_loc(dp.loc);
      body->defparams.push_back(std::move(copy));
    }

    result.bodies.push_back(std::move(body));
  }

  // Materialize optional flattened instance tree (cycle-checked via visited bitset and depth cap).
  if (!partition.instance_nodes.empty()) {
    std::vector<uint8_t> visited(partition.instance_nodes.size(), 0u);
    auto build_inst = [&](uint32_t node_idx, uint32_t depth,
                          auto& self) -> Result<ElaboratedInstance> {
      if (depth > kMaxSemaPartitionDepth) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, "PersistedSemaPartition instance hierarchy depth exceeded"));
      }
      if (node_idx >= partition.instance_nodes.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "PersistedSemaPartition instance node index out of range"));
      }
      if (visited[node_idx] != 0u) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "PersistedSemaPartition instance graph contains a cycle"));
      }
      visited[node_idx] = 1u;

      const PersistedInstanceNode& pn = partition.instance_nodes[node_idx];
      ElaboratedInstance inst;
      SV_ASSIGN_OR_RETURN(inst.inst_name, get_str(pn.inst_name_id, "node.inst_name"));
      SV_ASSIGN_OR_RETURN(inst.full_path, get_str(pn.full_path_id, "node.full_path"));
      SV_ASSIGN_OR_RETURN(inst.module_name, get_str(pn.module_name_id, "node.module_name"));
      SV_ASSIGN_OR_RETURN(inst.library_name, get_str(pn.library_name_id, "node.library_name"));
      inst.is_cell = pn.is_cell;
      inst.is_interface = pn.is_interface;
      inst.is_program = pn.is_program;
      inst.is_checker = pn.is_checker;
      inst.is_bind = pn.is_bind;
      inst.timescale = pn.timescale;
      inst.decl = nullptr;
      inst.inst_ast = nullptr;
      if (pn.body_idx != kInvalidPartitionIndex) {
        if (pn.body_idx >= result.bodies.size()) {
          return std::unexpected(Error::Make(
              ErrorCode::kIo, "PersistedSemaPartition instance body_idx out of bounds"));
        }
        inst.canonical_body = result.bodies[pn.body_idx];
      }
      SV_ASSIGN_OR_RETURN(inst.gen_ctx, get_gen_ctx(pn.gen_ctx_idx));
      inst.array_elem_index = pn.array_elem_index;
      inst.array_total_elems = pn.array_total_elems;
      inst.loc = remap_loc(pn.loc);
      inst.port_bindings = pn.port_bindings;
      inst.children.reserve(pn.child_node_indices.size());
      for (const uint32_t cidx : pn.child_node_indices) {
        SV_ASSIGN_OR_RETURN(ElaboratedInstance ch, self(cidx, depth + 1u, self));
        inst.children.push_back(std::move(ch));
      }
      return inst;
    };

    SV_ASSIGN_OR_RETURN(ElaboratedInstance root_inst, build_inst(0u, 0u, build_inst));
    result.root_instance = std::move(root_inst);
  }

  return result;
}

bool RebindPartitionAstPointers(
    CanonicalInstanceBody& body, const ModuleDecl& mod, const AstOrdinalTable& ordinals,
    const std::unordered_map<std::string, const ModuleDecl*>* modules,
    const std::unordered_map<std::string, const ModuleDecl*>* modules_by_lib) noexcept {
  if (body.module_name.empty() || body.module_name != mod.name) {
    return false;
  }
  if (ordinals.port_init_indices.size() != body.ports.size() ||
      ordinals.signal_var_paths.size() != body.signals.size() ||
      ordinals.assign_paths.size() != body.assign_gen_ctxs.size() ||
      ordinals.alias_paths.size() != body.alias_gen_ctxs.size() ||
      ordinals.process_paths.size() != body.process_gen_ctxs.size() ||
      ordinals.gate_paths.size() != body.gate_gen_ctxs.size() ||
      ordinals.subprogram_paths.size() != body.subprogram_gen_ctxs.size() ||
      ordinals.sva_decl_paths.size() != body.sva_decl_gen_ctxs.size() ||
      ordinals.concurrent_assert_paths.size() != body.concurrent_assert_gen_ctxs.size() ||
      ordinals.active_bind_paths.size() != body.active_binds.size() ||
      ordinals.child_inst_paths.size() != body.child_specs.size() ||
      ordinals.child_module_names.size() != body.child_specs.size() ||
      ordinals.child_library_names.size() != body.child_specs.size()) {
    return false;
  }

  // Rebind port default init expressions.
  for (size_t i = 0; i < body.ports.size(); ++i) {
    const uint32_t pidx = ordinals.port_init_indices[i];
    if (pidx == kInvalidPartitionIndex) {
      body.ports[i].init_expr = nullptr;
      continue;
    }
    if (pidx >= mod.ports.size() || mod.ports[pidx].default_value == nullptr) {
      return false;
    }
    body.ports[i].init_expr = mod.ports[pidx].default_value.get();
  }

  // Rebind signal VarDecl init expressions.
  for (size_t i = 0; i < body.signals.size(); ++i) {
    const AstItemPath& path = ordinals.signal_var_paths[i];
    if (path.steps.empty()) {
      body.signals[i].init_expr = nullptr;
      continue;
    }
    const syntax::ModuleItem* item = ResolveAstItemPath(mod, path);
    if (item == nullptr) {
      return false;
    }
    const auto* vd = std::get_if<syntax::VarDecl>(&item->node);
    if (vd == nullptr || vd->init == nullptr) {
      return false;
    }
    body.signals[i].init_expr = vd->init.get();
  }

  // Rebind optional DefaultDisableIffDecl.
  if (ordinals.default_disable_iff_path.steps.empty()) {
    body.default_disable_iff = nullptr;
  } else {
    const syntax::ModuleItem* item = ResolveAstItemPath(mod, ordinals.default_disable_iff_path);
    if (item == nullptr) {
      return false;
    }
    const auto* ddi = std::get_if<DefaultDisableIffDecl>(&item->node);
    if (ddi == nullptr) {
      return false;
    }
    body.default_disable_iff = ddi;
  }

  // Rebind all typed AST item pointer vectors.
  if (!RebindTypedPtrVec(mod, ordinals.assign_paths, body.assigns) ||
      !RebindTypedPtrVec(mod, ordinals.alias_paths, body.aliases) ||
      !RebindTypedPtrVec(mod, ordinals.process_paths, body.processes) ||
      !RebindTypedPtrVec(mod, ordinals.gate_paths, body.gates) ||
      !RebindTypedPtrVec(mod, ordinals.subprogram_paths, body.subprograms) ||
      !RebindTypedPtrVec(mod, ordinals.dpi_paths, body.dpi_decls) ||
      !RebindTypedPtrVec(mod, ordinals.modport_paths, body.modports) ||
      !RebindTypedPtrVec(mod, ordinals.clocking_paths, body.clockings) ||
      !RebindTypedPtrVec(mod, ordinals.bind_paths, body.binds) ||
      !RebindTypedPtrVec(mod, ordinals.class_paths, body.classes) ||
      !RebindTypedPtrVec(mod, ordinals.constraint_paths, body.out_of_block_constraints) ||
      !RebindTypedPtrVec(mod, ordinals.covergroup_paths, body.covergroups) ||
      !RebindTypedPtrVec(mod, ordinals.sva_decl_paths, body.sva_decls) ||
      !RebindTypedPtrVec(mod, ordinals.concurrent_assert_paths, body.concurrent_asserts) ||
      !RebindTypedPtrVec(mod, ordinals.specify_block_paths, body.specify_blocks)) {
    return false;
  }

  // Rebind ActiveBind::decl pointers.
  for (size_t i = 0; i < body.active_binds.size(); ++i) {
    const syntax::ModuleItem* item = ResolveAstItemPath(mod, ordinals.active_bind_paths[i]);
    if (item == nullptr) {
      return false;
    }
    const auto* bd = std::get_if<BindDecl>(&item->node);
    if (bd == nullptr) {
      return false;
    }
    body.active_binds[i].decl = bd;
  }

  // Rebind CanonicalChildSpec::inst_ast and optional child_mod pointers.
  static const std::unordered_map<std::string, const ModuleDecl*> kEmptyLibMap;
  for (size_t i = 0; i < body.child_specs.size(); ++i) {
    const syntax::ModuleItem* item = ResolveAstItemPath(mod, ordinals.child_inst_paths[i]);
    if (item == nullptr) {
      return false;
    }
    const auto* mi = std::get_if<ModuleInstDecl>(&item->node);
    if (mi == nullptr) {
      return false;
    }
    body.child_specs[i].inst_ast = mi;
    if (modules != nullptr) {
      const ModuleDecl* cmod = LookupModuleForRebind(
          ordinals.child_module_names[i], ordinals.child_library_names[i], *modules,
          modules_by_lib != nullptr ? *modules_by_lib : kEmptyLibMap);
      if (cmod == nullptr) {
        return false;
      }
      body.child_specs[i].child_mod = cmod;
    }
  }

  body.decl = &mod;
  return true;
}

bool RebindSubtreeAstPointers(
    MaterializedSemaPartition& materialized, const PersistedSemaPartition& partition,
    const ModuleDecl& root_mod, const ModuleInstDecl* root_inst_ast,
    const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const std::unordered_map<std::string, const ModuleDecl*>& modules_by_lib) noexcept {
  if (materialized.bodies.size() != partition.body_ordinals.size() || materialized.bodies.empty()) {
    return false;
  }

  // Rebind body 0 against `root_mod` and all descendant bodies against their live `ModuleDecl`.
  for (size_t bi = 0; bi < materialized.bodies.size(); ++bi) {
    const std::shared_ptr<CanonicalInstanceBody>& body = materialized.bodies[bi];
    if (body == nullptr) {
      return false;
    }
    const ModuleDecl* target_mod =
        (bi == 0u)
            ? &root_mod
            : LookupModuleForRebind(body->module_name, body->library_name, modules, modules_by_lib);
    if (target_mod == nullptr) {
      return false;
    }
    if (!RebindPartitionAstPointers(*body, *target_mod, partition.body_ordinals[bi], &modules,
                                    &modules_by_lib)) {
      return false;
    }
  }

  if (!materialized.root_instance.has_value() || partition.instance_nodes.empty()) {
    return true;
  }

  auto rebind_inst_rec = [&](ElaboratedInstance& inst, uint32_t node_idx,
                             const ModuleInstDecl* inst_ast_ptr, uint32_t depth,
                             auto& self) noexcept -> bool {
    if (depth > kMaxSemaPartitionDepth || node_idx >= partition.instance_nodes.size() ||
        inst.canonical_body == nullptr) {
      return false;
    }
    const PersistedInstanceNode& pn = partition.instance_nodes[node_idx];
    inst.decl = inst.canonical_body->decl;
    inst.inst_ast = inst_ast_ptr;
    if (inst.children.size() != pn.child_node_indices.size()) {
      return false;
    }
    const auto& specs = inst.canonical_body->child_specs;
    for (size_t ci = 0; ci < inst.children.size(); ++ci) {
      const uint32_t child_node_idx = pn.child_node_indices[ci];
      if (child_node_idx >= partition.instance_nodes.size()) {
        return false;
      }
      const PersistedInstanceNode& cpn = partition.instance_nodes[child_node_idx];
      const ModuleInstDecl* child_inst_ast = nullptr;
      if (cpn.parent_child_spec_idx != kInvalidPartitionIndex) {
        if (cpn.parent_child_spec_idx >= specs.size()) {
          return false;
        }
        child_inst_ast = specs[cpn.parent_child_spec_idx].inst_ast;
      } else if (!cpn.is_bind) {
        return false;
      }
      if (!self(inst.children[ci], child_node_idx, child_inst_ast, depth + 1u, self)) {
        return false;
      }
    }
    return true;
  };

  return rebind_inst_rec(*materialized.root_instance, 0u, root_inst_ast, 0u, rebind_inst_rec);
}

}  // namespace sv::sema
