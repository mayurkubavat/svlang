// =============================================================================
// svsdk/session.hpp — Thin Header-Only C++23 RAII Facade over `svsdk/c_api.h`
// =============================================================================
//
// Depends ONLY on `<svsdk/c_api.h>`, `<svsdk/arrow_abi.h>`, and the C++23
// standard library (ZERO internal `sv/*` headers). Compiles cleanly with
// `-fno-exceptions -fno-rtti`.
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "svsdk/arrow_abi.h"
#include "svsdk/c_api.h"

namespace svsdk {

/// Structured error returned across the C++23 RAII wrapper (`-fno-exceptions`).
struct Error {
  svsdk_status_t code = SVSDK_OK;
  std::string message;
};

template <typename T>
using Result = std::expected<T, Error>;

using Status = std::expected<void, Error>;

namespace detail {

[[nodiscard]] inline Error TakeError(svsdk_status_t fallback_code, svsdk_error_t* err) {
  if (err == nullptr) {
    return Error{.code = fallback_code, .message = {}};
  }
  Error out{
      .code = svsdk_error_code(err),
      .message = svsdk_error_message(err),
  };
  svsdk_error_destroy(err);
  return out;
}

[[nodiscard]] inline std::string TakeCString(char* raw) {
  if (raw == nullptr) {
    return {};
  }
  std::string out(raw);
  svsdk_string_destroy(raw);
  return out;
}

}  // namespace detail

/// Owning RAII wrapper over an exported Apache Arrow C Data Interface StructArray.
class ArrowTable {
 public:
  ArrowTable() noexcept = default;

  ArrowTable(ArrowSchema schema, ArrowArray array) noexcept : schema_(schema), array_(array) {}

  ~ArrowTable() noexcept { Release(); }

  ArrowTable(const ArrowTable&) = delete;
  ArrowTable& operator=(const ArrowTable&) = delete;

  ArrowTable(ArrowTable&& other) noexcept : schema_(other.schema_), array_(other.array_) {
    other.schema_ = ArrowSchema{};
    other.array_ = ArrowArray{};
  }

  ArrowTable& operator=(ArrowTable&& other) noexcept {
    if (this != &other) {
      Release();
      schema_ = other.schema_;
      array_ = other.array_;
      other.schema_ = ArrowSchema{};
      other.array_ = ArrowArray{};
    }
    return *this;
  }

  void Release() noexcept {
    if (array_.release != nullptr) {
      array_.release(&array_);
    }
    if (schema_.release != nullptr) {
      schema_.release(&schema_);
    }
    array_ = ArrowArray{};
    schema_ = ArrowSchema{};
  }

  [[nodiscard]] bool Valid() const noexcept {
    return schema_.release != nullptr && array_.release != nullptr;
  }

  [[nodiscard]] const ArrowSchema& Schema() const noexcept { return schema_; }
  [[nodiscard]] const ArrowArray& Array() const noexcept { return array_; }
  [[nodiscard]] ArrowSchema& Schema() noexcept { return schema_; }
  [[nodiscard]] ArrowArray& Array() noexcept { return array_; }

  [[nodiscard]] size_t RowCount() const noexcept {
    return array_.length > 0 ? static_cast<size_t>(array_.length) : 0u;
  }

  [[nodiscard]] size_t ColumnCount() const noexcept {
    return schema_.n_children > 0 ? static_cast<size_t>(schema_.n_children) : 0u;
  }

  [[nodiscard]] std::string_view ColumnName(size_t col) const noexcept {
    if (schema_.children == nullptr || col >= ColumnCount() || schema_.children[col] == nullptr ||
        schema_.children[col]->name == nullptr) {
      return {};
    }
    return schema_.children[col]->name;
  }

  [[nodiscard]] std::string_view ColumnFormat(size_t col) const noexcept {
    if (schema_.children == nullptr || col >= ColumnCount() || schema_.children[col] == nullptr ||
        schema_.children[col]->format == nullptr) {
      return {};
    }
    return schema_.children[col]->format;
  }

  [[nodiscard]] std::optional<uint32_t> Uint32At(size_t col, size_t row) const noexcept {
    if (array_.children == nullptr || col >= ColumnCount() || row >= RowCount()) {
      return std::nullopt;
    }
    const ArrowArray* child = array_.children[col];
    if (child == nullptr || child->n_buffers < 2 || child->buffers == nullptr ||
        child->buffers[1] == nullptr) {
      return std::nullopt;
    }
    const auto* data = static_cast<const uint32_t*>(child->buffers[1]);
    return data[row];
  }

  [[nodiscard]] std::optional<std::string_view> Utf8At(size_t col, size_t row) const noexcept {
    if (array_.children == nullptr || col >= ColumnCount() || row >= RowCount()) {
      return std::nullopt;
    }
    const ArrowArray* child = array_.children[col];
    if (child == nullptr || child->n_buffers < 3 || child->buffers == nullptr ||
        child->buffers[1] == nullptr || child->buffers[2] == nullptr) {
      return std::nullopt;
    }
    const auto* offsets = static_cast<const int32_t*>(child->buffers[1]);
    const auto* chars = static_cast<const char*>(child->buffers[2]);
    const int32_t begin = offsets[row];
    const int32_t end = offsets[row + 1];
    if (begin < 0 || end < begin) {
      return std::nullopt;
    }
    return std::string_view(chars + begin, static_cast<size_t>(end - begin));
  }

  [[nodiscard]] std::optional<uint32_t> EntityIdAt(size_t row) const noexcept {
    return Uint32At(0, row);
  }
  [[nodiscard]] std::optional<uint32_t> ParentIdAt(size_t row) const noexcept {
    return Uint32At(1, row);
  }
  [[nodiscard]] std::optional<std::string_view> KindAt(size_t row) const noexcept {
    return Utf8At(2, row);
  }
  [[nodiscard]] std::optional<std::string_view> NameAt(size_t row) const noexcept {
    return Utf8At(3, row);
  }
  [[nodiscard]] std::optional<std::string_view> PathAt(size_t row) const noexcept {
    return Utf8At(4, row);
  }
  [[nodiscard]] std::optional<uint32_t> WidthAt(size_t row) const noexcept {
    return Uint32At(5, row);
  }

 private:
  ArrowSchema schema_{};
  ArrowArray array_{};
};

/// Owning RAII handle over `svsdk_graph_t`.
class Graph {
 public:
  Graph() noexcept = default;
  explicit Graph(svsdk_graph_t* raw) noexcept : raw_(raw) {}

  ~Graph() noexcept { Reset(); }

  Graph(const Graph&) = delete;
  Graph& operator=(const Graph&) = delete;

  Graph(Graph&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  Graph& operator=(Graph&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_graph_destroy(raw_);
      raw_ = nullptr;
    }
  }

  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  [[nodiscard]] svsdk_graph_t* Raw() const noexcept { return raw_; }

  [[nodiscard]] size_t EntityCount() const noexcept { return svsdk_graph_entity_count(raw_); }

  [[nodiscard]] std::optional<uint32_t> FindEntity(const std::string& canonical_path) const {
    uint32_t id = 0;
    if (svsdk_graph_find_entity(raw_, canonical_path.c_str(), &id) != SVSDK_OK) {
      return std::nullopt;
    }
    return id;
  }

  [[nodiscard]] Result<std::string> ExportEntitiesJson(size_t max_entities = 256,
                                                       size_t budget_bytes = 65536) const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st =
        svsdk_graph_export_entities_json(raw_, max_entities, budget_bytes, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Result<std::string> FaninConeJson(uint32_t entity_id, uint32_t max_depth = 8,
                                                  size_t max_nodes = 256,
                                                  size_t budget_bytes = 65536) const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_fanin_cone_json(raw_, entity_id, max_depth, max_nodes,
                                                          budget_bytes, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Result<std::string> ExplainOverlayJson(uint32_t entity_id,
                                                       const std::string& schema,
                                                       const std::string& prop) const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_explain_overlay_json(raw_, entity_id, schema.c_str(),
                                                               prop.c_str(), &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Status ApplyOverlayStr(uint32_t entity_id, const std::string& layer_name,
                                       const std::string& schema, const std::string& prop,
                                       const std::string& value) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_apply_overlay_str(
        raw_, entity_id, layer_name.c_str(), schema.c_str(), prop.c_str(), value.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Result<std::string> PowerCrossingsJson() const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_power_crossings_json(raw_, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Status LoadUpf(const std::string& upf_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_upf(raw_, upf_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status LoadCpf(const std::string& cpf_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_cpf(raw_, cpf_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status LoadSdc(const std::string& sdc_text,
                               std::optional<std::string_view> mode_name = std::nullopt) {
    svsdk_error_t* err = nullptr;
    const std::string mode_owned = mode_name.has_value() ? std::string(*mode_name) : std::string{};
    const char* mode_cstr = mode_name.has_value() ? mode_owned.c_str() : nullptr;
    const svsdk_status_t st = svsdk_graph_load_sdc(raw_, sdc_text.c_str(), mode_cstr, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status LoadRdl(const std::string& rdl_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_rdl(raw_, rdl_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status LoadIpXact(const std::string& xml_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_ipxact(raw_, xml_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Result<std::string> ValidateMultiDomainJson() const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_validate_multi_domain_json(raw_, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Result<ArrowTable> ExportEntitiesArrow() const {
    ArrowSchema schema{};
    ArrowArray array{};
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_export_entities_arrow(raw_, &schema, &array, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return ArrowTable(schema, array);
  }

  [[nodiscard]] Status SaveSvdb(const std::string& file_path) const {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_save_svdb(raw_, file_path.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] static Result<Graph> LoadSvdb(const std::string& file_path) {
    svsdk_graph_t* loaded = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_svdb(file_path.c_str(), &loaded, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return Graph(loaded);
  }

  [[nodiscard]] static Result<std::string> InspectSvdbJson(const std::string& file_path) {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_svdb_inspect_json(file_path.c_str(), &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

 private:
  svsdk_graph_t* raw_ = nullptr;
};

/// Owning RAII handle over `svsdk_snapshot_t`.
class Snapshot {
 public:
  Snapshot() noexcept = default;
  explicit Snapshot(svsdk_snapshot_t* raw) noexcept : raw_(raw) {}

  ~Snapshot() noexcept { Reset(); }

  Snapshot(const Snapshot&) = delete;
  Snapshot& operator=(const Snapshot&) = delete;

  Snapshot(Snapshot&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  Snapshot& operator=(Snapshot&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_snapshot_destroy(raw_);
      raw_ = nullptr;
    }
  }

  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  [[nodiscard]] svsdk_snapshot_t* Raw() const noexcept { return raw_; }

  [[nodiscard]] uint64_t Revision() const noexcept { return svsdk_snapshot_revision(raw_); }

  [[nodiscard]] bool IsCancelled() const noexcept { return svsdk_snapshot_is_cancelled(raw_); }

  [[nodiscard]] Result<Graph> BuildGraph(
      std::optional<std::string_view> top_module = std::nullopt) const {
    svsdk_graph_t* graph = nullptr;
    svsdk_error_t* err = nullptr;
    const std::string top_owned = top_module.has_value() ? std::string(*top_module) : std::string{};
    const char* top_cstr = top_module.has_value() ? top_owned.c_str() : nullptr;
    const svsdk_status_t st = svsdk_snapshot_build_graph(raw_, top_cstr, &graph, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return Graph(graph);
  }

  [[nodiscard]] Result<std::string> RunAnalysisJson(
      std::optional<std::string_view> top_module = std::nullopt,
      uint32_t analysis_flags = SVSDK_ANALYSIS_ALL, uint32_t worker_count = 0u) const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const std::string top_owned = top_module.has_value() ? std::string(*top_module) : std::string{};
    const char* top_cstr = top_module.has_value() ? top_owned.c_str() : nullptr;
    const svsdk_status_t st =
        svsdk_snapshot_run_analysis_json(raw_, top_cstr, analysis_flags, worker_count, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Result<std::string> LintFileJson(const std::string& path) const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_snapshot_lint_file_json(raw_, path.c_str(), &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

 private:
  svsdk_snapshot_t* raw_ = nullptr;
};

/// Owning RAII handle over `svsdk_host_t`.
class Host {
 public:
  Host() noexcept : raw_(svsdk_host_create()) {}
  explicit Host(svsdk_host_t* raw) noexcept : raw_(raw) {}

  ~Host() noexcept { Reset(); }

  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;

  Host(Host&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  Host& operator=(Host&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_host_destroy(raw_);
      raw_ = nullptr;
    }
  }

  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  [[nodiscard]] svsdk_host_t* Raw() const noexcept { return raw_; }

  [[nodiscard]] uint64_t Revision() const noexcept { return svsdk_host_revision(raw_); }

  [[nodiscard]] Status SetFile(const std::string& path, std::string_view content,
                               svsdk_durability_t durability = SVSDK_DURABILITY_LOW) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st =
        svsdk_host_set_file(raw_, path.c_str(), content.data(), content.size(), durability, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status RemoveFile(const std::string& path) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_host_remove_file(raw_, path.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status AddIncludeDir(const std::string& dir_path) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_host_add_include_dir(raw_, dir_path.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status AddDefine(const std::string& name,
                                 std::optional<std::string_view> value = std::nullopt) {
    svsdk_error_t* err = nullptr;
    const std::string val_owned = value.has_value() ? std::string(*value) : std::string{};
    const char* val_cstr = value.has_value() ? val_owned.c_str() : nullptr;
    const svsdk_status_t st = svsdk_host_add_define(raw_, name.c_str(), val_cstr, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status LoadFilelist(const std::string& filelist_path,
                                    bool relative_to_filelist = false) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st =
        svsdk_host_load_filelist(raw_, filelist_path.c_str(), relative_to_filelist, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Result<Snapshot> TakeSnapshot() const {
    svsdk_snapshot_t* snap = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_host_snapshot_take(raw_, &snap, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return Snapshot(snap);
  }

 private:
  svsdk_host_t* raw_ = nullptr;
};

/// Owning RAII handle over `svsdk_change_t`.
class AtomicChange {
 public:
  explicit AtomicChange(const std::string& title = {}) noexcept
      : raw_(svsdk_change_create(title.c_str())) {}

  ~AtomicChange() noexcept { Reset(); }

  AtomicChange(const AtomicChange&) = delete;
  AtomicChange& operator=(const AtomicChange&) = delete;

  AtomicChange(AtomicChange&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  AtomicChange& operator=(AtomicChange&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_change_destroy(raw_);
      raw_ = nullptr;
    }
  }

  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  [[nodiscard]] svsdk_change_t* Raw() const noexcept { return raw_; }

  [[nodiscard]] Status AddEdit(const std::string& path, uint32_t byte_offset, uint32_t byte_length,
                               const std::string& replacement, bool unsafe_edit = false,
                               const std::string& rule_id = {}) {
    const svsdk_status_t st =
        svsdk_change_add_edit(raw_, path.c_str(), byte_offset, byte_length, replacement.c_str(),
                              unsafe_edit, rule_id.c_str());
    if (st != SVSDK_OK) {
      return std::unexpected(Error{.code = st, .message = "svsdk_change_add_edit failed"});
    }
    return {};
  }

  [[nodiscard]] Result<std::string> PreviewJson(const Snapshot& snap, bool allow_unsafe = false,
                                                bool verify_parse = true) const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st =
        svsdk_change_preview_json(raw_, snap.Raw(), allow_unsafe, verify_parse, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Result<std::string> ApplyToHost(Host& host, bool allow_unsafe = false,
                                                bool verify_parse = true) const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st =
        svsdk_change_apply_to_host(raw_, host.Raw(), allow_unsafe, verify_parse, &json, &err);
    std::string preview_json = detail::TakeCString(json);
    if (st != SVSDK_OK) {
      Error e = detail::TakeError(st, err);
      if (e.message.empty()) {
        e.message = std::move(preview_json);
      }
      return std::unexpected(std::move(e));
    }
    return preview_json;
  }

 private:
  svsdk_change_t* raw_ = nullptr;
};

/// Owning RAII handle over `svsdk_registry_t`.
class Registry {
 public:
  Registry() noexcept : raw_(svsdk_registry_create()) {}

  ~Registry() noexcept { Reset(); }

  Registry(const Registry&) = delete;
  Registry& operator=(const Registry&) = delete;

  Registry(Registry&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  Registry& operator=(Registry&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_registry_destroy(raw_);
      raw_ = nullptr;
    }
  }

  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  [[nodiscard]] svsdk_registry_t* Raw() const noexcept { return raw_; }

  [[nodiscard]] Status RegisterBuiltins() {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_registry_register_builtins(raw_, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Status RegisterCPlugin(const svsdk_plugin_descriptor_v1& desc) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_registry_register_c_plugin(raw_, &desc, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  [[nodiscard]] Result<std::string> ListJson() const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_registry_list_json(raw_, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  [[nodiscard]] Status RunPasses(Graph& graph) const {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_registry_run_passes(raw_, graph.Raw(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

 private:
  svsdk_registry_t* raw_ = nullptr;
};

}  // namespace svsdk
