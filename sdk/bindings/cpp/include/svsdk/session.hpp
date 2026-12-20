/// @file
/// @brief Thin header-only C++23 RAII facade over the frozen C11 ABI (`svsdk/c_api.h`).
///
/// Depends ONLY on `<svsdk/c_api.h>`, `<svsdk/arrow_abi.h>`, and the C++23
/// standard library (zero internal `sv/*` headers). Compiles cleanly with
/// `-fno-exceptions -fno-rtti`.
///
/// Ownership and lifetime invariants:
/// - Every RAII wrapper (`Host`, `Snapshot`, `Graph`, `AtomicChange`, `Registry`,
///   `ArrowTable`) is move-only and automatically destroys its underlying C handle
///   (or invokes Arrow `release` callbacks) on destruction or `Reset()`.
/// - `std::string_view` slices returned by `ArrowTable` borrow directly from the
///   table's buffers and remain valid until the `ArrowTable` is moved-from,
///   `Release()`d, or destroyed.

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
  svsdk_status_t code = SVSDK_OK;  ///< Canonical `svsdk_status_code` value.
  std::string message;             ///< Human-readable diagnostic message.
};

/// Value-or-error return alias used across the `svsdk` C++23 facade.
template <typename T>
using Result = std::expected<T, Error>;

/// Void-or-error status alias used across the `svsdk` C++23 facade.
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

/// Owning move-only RAII wrapper over an exported Apache Arrow C Data Interface StructArray.
class ArrowTable {
 public:
  /// Constructs an empty, invalid `ArrowTable`.
  ArrowTable() noexcept = default;

  /// Takes ownership of a populated `(schema, array)` pair returned by
  /// `svsdk_graph_export_entities_arrow`.
  /// @param schema Populated Arrow schema whose `release` callback this table will invoke.
  /// @param array Populated Arrow array whose `release` callback this table will invoke.
  ArrowTable(ArrowSchema schema, ArrowArray array) noexcept : schema_(schema), array_(array) {}

  /// Releases both the Arrow array and schema via their C Data Interface callbacks.
  ~ArrowTable() noexcept { Release(); }

  ArrowTable(const ArrowTable&) = delete;
  ArrowTable& operator=(const ArrowTable&) = delete;

  /// Move-constructs from `other`, leaving `other` empty.
  /// @param other Source table to steal ownership from.
  ArrowTable(ArrowTable&& other) noexcept : schema_(other.schema_), array_(other.array_) {
    other.schema_ = ArrowSchema{};
    other.array_ = ArrowArray{};
  }

  /// Move-assigns from `other`, releasing any currently held Arrow resources first.
  /// @param other Source table to steal ownership from.
  /// @return Reference to `*this`.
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

  /// Invokes `array_.release` and `schema_.release` (if non-null) and resets to empty.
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

  /// Returns `true` when both `schema_` and `array_` hold live Arrow release callbacks.
  [[nodiscard]] bool Valid() const noexcept {
    return schema_.release != nullptr && array_.release != nullptr;
  }

  /// Returns a const reference to the underlying `ArrowSchema`.
  [[nodiscard]] const ArrowSchema& Schema() const noexcept { return schema_; }
  /// Returns a const reference to the underlying `ArrowArray`.
  [[nodiscard]] const ArrowArray& Array() const noexcept { return array_; }
  /// Returns a mutable reference to the underlying `ArrowSchema`.
  [[nodiscard]] ArrowSchema& Schema() noexcept { return schema_; }
  /// Returns a mutable reference to the underlying `ArrowArray`.
  [[nodiscard]] ArrowArray& Array() noexcept { return array_; }

  /// Returns the number of rows in the exported Arrow table.
  [[nodiscard]] size_t RowCount() const noexcept {
    return array_.length > 0 ? static_cast<size_t>(array_.length) : 0u;
  }

  /// Returns the number of columns in the exported Arrow struct schema.
  [[nodiscard]] size_t ColumnCount() const noexcept {
    return schema_.n_children > 0 ? static_cast<size_t>(schema_.n_children) : 0u;
  }

  /// Returns the borrowed name of column `col`, or empty if out of bounds.
  /// @param col 0-based column index.
  /// @return Borrowed column name view.
  [[nodiscard]] std::string_view ColumnName(size_t col) const noexcept {
    if (schema_.children == nullptr || col >= ColumnCount() || schema_.children[col] == nullptr ||
        schema_.children[col]->name == nullptr) {
      return {};
    }
    return schema_.children[col]->name;
  }

  /// Returns the borrowed Arrow C format string of column `col`, or empty if out of bounds.
  /// @param col 0-based column index.
  /// @return Borrowed Arrow format string (e.g. `"I"` or `"u"`).
  [[nodiscard]] std::string_view ColumnFormat(size_t col) const noexcept {
    if (schema_.children == nullptr || col >= ColumnCount() || schema_.children[col] == nullptr ||
        schema_.children[col]->format == nullptr) {
      return {};
    }
    return schema_.children[col]->format;
  }

  /// Reads a `uint32_t` cell at `(col, row)`, or `std::nullopt` if out of bounds/malformed.
  /// @param col 0-based column index.
  /// @param row 0-based row index.
  /// @return Unsigned 32-bit cell value, or `std::nullopt`.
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

  /// Reads a zero-copy UTF-8 string view at `(col, row)`, or `std::nullopt` if invalid.
  /// @param col 0-based column index.
  /// @param row 0-based row index.
  /// @return Borrowed `std::string_view` tied to this table's lifetime, or `std::nullopt`.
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

  /// Convenience accessor for column 0 (`entity_id`) at `row`.
  /// @param row 0-based row index.
  /// @return Entity ID at `row`, or `std::nullopt`.
  [[nodiscard]] std::optional<uint32_t> EntityIdAt(size_t row) const noexcept {
    return Uint32At(0, row);
  }
  /// Convenience accessor for column 1 (`parent_id`) at `row`.
  /// @param row 0-based row index.
  /// @return Parent entity ID at `row`, or `std::nullopt`.
  [[nodiscard]] std::optional<uint32_t> ParentIdAt(size_t row) const noexcept {
    return Uint32At(1, row);
  }
  /// Convenience accessor for column 2 (`kind`) at `row`.
  /// @param row 0-based row index.
  /// @return Entity kind string at `row`, or `std::nullopt`.
  [[nodiscard]] std::optional<std::string_view> KindAt(size_t row) const noexcept {
    return Utf8At(2, row);
  }
  /// Convenience accessor for column 3 (`name`) at `row`.
  /// @param row 0-based row index.
  /// @return Entity leaf name at `row`, or `std::nullopt`.
  [[nodiscard]] std::optional<std::string_view> NameAt(size_t row) const noexcept {
    return Utf8At(3, row);
  }
  /// Convenience accessor for column 4 (`path`) at `row`.
  /// @param row 0-based row index.
  /// @return Canonical entity path at `row`, or `std::nullopt`.
  [[nodiscard]] std::optional<std::string_view> PathAt(size_t row) const noexcept {
    return Utf8At(4, row);
  }
  /// Convenience accessor for column 5 (`width`) at `row`.
  /// @param row 0-based row index.
  /// @return Bit width at `row`, or `std::nullopt`.
  [[nodiscard]] std::optional<uint32_t> WidthAt(size_t row) const noexcept {
    return Uint32At(5, row);
  }

 private:
  ArrowSchema schema_{};
  ArrowArray array_{};
};

/// Owning move-only RAII handle over `svsdk_graph_t`.
class Graph {
 public:
  /// Constructs an empty (null) `Graph` handle.
  Graph() noexcept = default;
  /// Takes ownership of a raw `svsdk_graph_t*` handle.
  /// @param raw Owned C graph handle (may be `nullptr`).
  explicit Graph(svsdk_graph_t* raw) noexcept : raw_(raw) {}

  /// Destroys the owned C graph handle via `svsdk_graph_destroy`.
  ~Graph() noexcept { Reset(); }

  Graph(const Graph&) = delete;
  Graph& operator=(const Graph&) = delete;

  /// Move-constructs from `other`, leaving `other` null.
  /// @param other Source graph handle.
  Graph(Graph&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  /// Move-assigns from `other`, destroying any currently owned handle first.
  /// @param other Source graph handle.
  /// @return Reference to `*this`.
  Graph& operator=(Graph&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  /// Releases the owned `svsdk_graph_t*` handle and resets to null.
  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_graph_destroy(raw_);
      raw_ = nullptr;
    }
  }

  /// Returns `true` if this handle owns a non-null `svsdk_graph_t*`.
  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  /// Returns the borrowed underlying `svsdk_graph_t*` pointer.
  [[nodiscard]] svsdk_graph_t* Raw() const noexcept { return raw_; }

  /// Returns the total number of entities in the design graph.
  [[nodiscard]] size_t EntityCount() const noexcept { return svsdk_graph_entity_count(raw_); }

  /// Resolves `canonical_path` to its dense 32-bit entity ID, or `std::nullopt` if absent.
  /// @param canonical_path Canonical slash path or dotted hierarchical path.
  /// @return Dense entity ID, or `std::nullopt`.
  [[nodiscard]] std::optional<uint32_t> FindEntity(const std::string& canonical_path) const {
    uint32_t id = 0;
    if (svsdk_graph_find_entity(raw_, canonical_path.c_str(), &id) != SVSDK_OK) {
      return std::nullopt;
    }
    return id;
  }

  /// Exports up to `max_entities` within `budget_bytes` as UTF-8 JSON.
  /// @param max_entities Maximum entity count to export.
  /// @param budget_bytes Approximate output JSON byte budget.
  /// @return JSON payload string on success, or `Error`.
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

  /// Computes a bounded BFS fanin cone from `entity_id` and returns it as UTF-8 JSON.
  /// @param entity_id Root entity ID.
  /// @param max_depth Maximum BFS hop depth.
  /// @param max_nodes Maximum number of cone nodes.
  /// @param budget_bytes Approximate output JSON byte budget.
  /// @return JSON cone payload on success, or `Error`.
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

  /// Explains overlay precedence for `(entity_id, schema, prop)` as UTF-8 JSON.
  /// @param entity_id Target entity ID.
  /// @param schema Overlay schema identifier.
  /// @param prop Property name within `schema`.
  /// @return JSON explanation string on success, or `Error`.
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

  /// Applies a string overlay value onto `entity_id` in `layer_name`.
  /// @param entity_id Target entity ID.
  /// @param layer_name Overlay layer name.
  /// @param schema Overlay schema identifier.
  /// @param prop Property name.
  /// @param value String property value.
  /// @return `Status` (`{}` on success, or `Error`).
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

  /// Returns all power-domain crossings in this graph as UTF-8 JSON.
  /// @return JSON array payload on success, or `Error`.
  [[nodiscard]] Result<std::string> PowerCrossingsJson() const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_power_crossings_json(raw_, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  /// Parses IEEE 1801 UPF text and attaches power intent overlays to this graph.
  /// @param upf_text UPF source text.
  /// @return `Status`.
  [[nodiscard]] Status LoadUpf(const std::string& upf_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_upf(raw_, upf_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Parses Common Power Format (CPF) text and attaches power intent overlays to this graph.
  /// @param cpf_text CPF source text.
  /// @return `Status`.
  [[nodiscard]] Status LoadCpf(const std::string& cpf_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_cpf(raw_, cpf_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Parses SDC timing constraints and attaches timing overlays to this graph.
  /// @param sdc_text SDC source text.
  /// @param mode_name Optional timing mode label.
  /// @return `Status`.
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

  /// Parses SystemRDL 2.0 text and attaches CSR address-map overlays to this graph.
  /// @param rdl_text SystemRDL source text.
  /// @return `Status`.
  [[nodiscard]] Status LoadRdl(const std::string& rdl_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_rdl(raw_, rdl_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Parses IEEE 1685 IP-XACT XML text and attaches CSR overlays to this graph.
  /// @param xml_text IP-XACT XML document text.
  /// @return `Status`.
  [[nodiscard]] Status LoadIpXact(const std::string& xml_text) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_ipxact(raw_, xml_text.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Validates cross-domain consistency (RTL + UPF/CPF + SDC + RDL/IP-XACT) and returns JSON.
  /// @return JSON findings report on success, or `Error`.
  [[nodiscard]] Result<std::string> ValidateMultiDomainJson() const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_validate_multi_domain_json(raw_, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  /// Zero-copy exports this graph's entity table as an owning `ArrowTable`.
  /// @return Owning `ArrowTable` on success, or `Error`.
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

  /// Persists this graph (and attached power intent if present) to a checksummed `.svdb` v2 file.
  /// @param file_path Destination path on disk.
  /// @return `Status`.
  [[nodiscard]] Status SaveSvdb(const std::string& file_path) const {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_save_svdb(raw_, file_path.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Loads a `.svdb` v2 container file from disk into a newly owned `Graph`.
  /// @param file_path Path to an existing `.svdb` file.
  /// @return Owning `Graph` on success, or `Error`.
  [[nodiscard]] static Result<Graph> LoadSvdb(const std::string& file_path) {
    svsdk_graph_t* loaded = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_graph_load_svdb(file_path.c_str(), &loaded, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return Graph(loaded);
  }

  /// Inspects a `.svdb` file header in O(sections) time and returns its summary as UTF-8 JSON.
  /// @param file_path Path to an existing `.svdb` file.
  /// @return JSON summary string on success, or `Error`.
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

/// Owning move-only RAII handle over `svsdk_snapshot_t`.
class Snapshot {
 public:
  /// Constructs an empty (null) `Snapshot` handle.
  Snapshot() noexcept = default;
  /// Takes ownership of a raw `svsdk_snapshot_t*` handle.
  /// @param raw Owned C snapshot handle (may be `nullptr`).
  explicit Snapshot(svsdk_snapshot_t* raw) noexcept : raw_(raw) {}

  /// Destroys the owned C snapshot handle via `svsdk_snapshot_destroy`.
  ~Snapshot() noexcept { Reset(); }

  Snapshot(const Snapshot&) = delete;
  Snapshot& operator=(const Snapshot&) = delete;

  /// Move-constructs from `other`, leaving `other` null.
  /// @param other Source snapshot handle.
  Snapshot(Snapshot&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  /// Move-assigns from `other`, destroying any currently owned handle first.
  /// @param other Source snapshot handle.
  /// @return Reference to `*this`.
  Snapshot& operator=(Snapshot&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  /// Releases the owned `svsdk_snapshot_t*` handle and resets to null.
  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_snapshot_destroy(raw_);
      raw_ = nullptr;
    }
  }

  /// Returns `true` if this handle owns a non-null `svsdk_snapshot_t*`.
  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  /// Returns the borrowed underlying `svsdk_snapshot_t*` pointer.
  [[nodiscard]] svsdk_snapshot_t* Raw() const noexcept { return raw_; }

  /// Returns the workspace revision pinned by this snapshot.
  [[nodiscard]] uint64_t Revision() const noexcept { return svsdk_snapshot_revision(raw_); }

  /// Returns `true` if this snapshot was cancelled or superseded by a newer host write.
  [[nodiscard]] bool IsCancelled() const noexcept { return svsdk_snapshot_is_cancelled(raw_); }

  /// Elaborates SystemVerilog and collateral from this snapshot into a `Graph`.
  /// @param top_module Optional top module name (`std::nullopt` auto-selects top).
  /// @return Owning `Graph` on success, or `Error`.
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

  /// Runs IEEE 1800-2023 static analysis on this snapshot and returns a JSON report.
  /// @param top_module Optional top module name.
  /// @param analysis_flags Bitmask of `enum svsdk_analysis_flag` values.
  /// @param worker_count Worker thread count (`0` = automatic).
  /// @return JSON report string on success, or `Error`.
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

  /// Runs `sv::lint` on virtual file `path` using this snapshot's config and returns JSON.
  /// @param path Virtual path of the SystemVerilog file in this snapshot.
  /// @return JSON lint report string on success, or `Error`.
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

/// Owning move-only RAII handle over `svsdk_host_t`.
class Host {
 public:
  /// Allocates and owns a fresh empty workspace host via `svsdk_host_create`.
  Host() noexcept : raw_(svsdk_host_create()) {}
  /// Takes ownership of an existing `svsdk_host_t*` handle.
  /// @param raw Owned C host handle (may be `nullptr`).
  explicit Host(svsdk_host_t* raw) noexcept : raw_(raw) {}

  /// Destroys the owned C host handle via `svsdk_host_destroy`.
  ~Host() noexcept { Reset(); }

  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;

  /// Move-constructs from `other`, leaving `other` null.
  /// @param other Source host handle.
  Host(Host&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  /// Move-assigns from `other`, destroying any currently owned handle first.
  /// @param other Source host handle.
  /// @return Reference to `*this`.
  Host& operator=(Host&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  /// Releases the owned `svsdk_host_t*` handle and resets to null.
  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_host_destroy(raw_);
      raw_ = nullptr;
    }
  }

  /// Returns `true` if this handle owns a non-null `svsdk_host_t*`.
  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  /// Returns the borrowed underlying `svsdk_host_t*` pointer.
  [[nodiscard]] svsdk_host_t* Raw() const noexcept { return raw_; }

  /// Returns the host's current monotonic revision number.
  [[nodiscard]] uint64_t Revision() const noexcept { return svsdk_host_revision(raw_); }

  /// Upserts a virtual file into the host VFS overlay.
  /// @param path Virtual file path.
  /// @param content File contents.
  /// @param durability Salsa durability tier (`SVSDK_DURABILITY_*`).
  /// @return `Status`.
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

  /// Removes a virtual file from the host VFS overlay.
  /// @param path Virtual file path to remove.
  /// @return `Status`.
  [[nodiscard]] Status RemoveFile(const std::string& path) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_host_remove_file(raw_, path.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Adds an `` `include `` search directory to the host compilation configuration.
  /// @param dir_path Directory path.
  /// @return `Status`.
  [[nodiscard]] Status AddIncludeDir(const std::string& dir_path) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_host_add_include_dir(raw_, dir_path.c_str(), &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Adds or overrides a preprocessor macro definition on the host.
  /// @param name Macro identifier.
  /// @param value Optional replacement value (`std::nullopt` defines as empty).
  /// @return `Status`.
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

  /// Loads an EDA `-f` / `-F` filelist from disk into the host.
  /// @param filelist_path Path to the `.f` / `.vc` filelist on disk.
  /// @param relative_to_filelist When `true`, resolves relative entries against the filelist dir.
  /// @return `Status`.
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

  /// Captures an immutable, revision-pinned `Snapshot` of this host.
  /// @return Owning `Snapshot` on success, or `Error`.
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

/// Owning move-only RAII handle over `svsdk_change_t`.
class AtomicChange {
 public:
  /// Constructs a new empty `AtomicChange` builder with an optional human-readable `title`.
  /// @param title Change title.
  explicit AtomicChange(const std::string& title = {}) noexcept
      : raw_(svsdk_change_create(title.c_str())) {}

  /// Destroys the owned C change handle via `svsdk_change_destroy`.
  ~AtomicChange() noexcept { Reset(); }

  AtomicChange(const AtomicChange&) = delete;
  AtomicChange& operator=(const AtomicChange&) = delete;

  /// Move-constructs from `other`, leaving `other` null.
  /// @param other Source change handle.
  AtomicChange(AtomicChange&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  /// Move-assigns from `other`, destroying any currently owned handle first.
  /// @param other Source change handle.
  /// @return Reference to `*this`.
  AtomicChange& operator=(AtomicChange&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  /// Releases the owned `svsdk_change_t*` handle and resets to null.
  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_change_destroy(raw_);
      raw_ = nullptr;
    }
  }

  /// Returns `true` if this handle owns a non-null `svsdk_change_t*`.
  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  /// Returns the borrowed underlying `svsdk_change_t*` pointer.
  [[nodiscard]] svsdk_change_t* Raw() const noexcept { return raw_; }

  /// Appends a byte-range edit to this change.
  /// @param path Target virtual file path.
  /// @param byte_offset 0-based byte offset in `path`.
  /// @param byte_length Number of bytes to replace.
  /// @param replacement Replacement UTF-8 string.
  /// @param unsafe_edit When `true`, marks this edit as unsafe.
  /// @param rule_id Optional lint rule identifier.
  /// @return `Status`.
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

  /// Previews this change non-destructively against `snap` and returns JSON.
  /// @param snap Immutable workspace snapshot.
  /// @param allow_unsafe Permit unsafe edits when `true`.
  /// @param verify_parse Speculatively re-parse modified files when `true`.
  /// @return JSON preview string on success, or `Error`.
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

  /// Previews and atomically applies this change to `host`, rejecting on conflict or revision
  /// drift.
  /// @param host Target mutable workspace host.
  /// @param allow_unsafe Permit unsafe edits when `true`.
  /// @param verify_parse Speculatively re-parse modified files before committing when `true`.
  /// @return JSON preview string on commit, or `Error`.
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

/// Owning move-only RAII handle over `svsdk_registry_t`.
class Registry {
 public:
  /// Allocates and owns a fresh empty plugin registry via `svsdk_registry_create`.
  Registry() noexcept : raw_(svsdk_registry_create()) {}

  /// Destroys the owned C registry handle via `svsdk_registry_destroy`.
  ~Registry() noexcept { Reset(); }

  Registry(const Registry&) = delete;
  Registry& operator=(const Registry&) = delete;

  /// Move-constructs from `other`, leaving `other` null.
  /// @param other Source registry handle.
  Registry(Registry&& other) noexcept : raw_(std::exchange(other.raw_, nullptr)) {}

  /// Move-assigns from `other`, destroying any currently owned handle first.
  /// @param other Source registry handle.
  /// @return Reference to `*this`.
  Registry& operator=(Registry&& other) noexcept {
    if (this != &other) {
      Reset();
      raw_ = std::exchange(other.raw_, nullptr);
    }
    return *this;
  }

  /// Releases the owned `svsdk_registry_t*` handle and resets to null.
  void Reset() noexcept {
    if (raw_ != nullptr) {
      svsdk_registry_destroy(raw_);
      raw_ = nullptr;
    }
  }

  /// Returns `true` if this handle owns a non-null `svsdk_registry_t*`.
  [[nodiscard]] bool Valid() const noexcept { return raw_ != nullptr; }
  /// Returns the borrowed underlying `svsdk_registry_t*` pointer.
  [[nodiscard]] svsdk_registry_t* Raw() const noexcept { return raw_; }

  /// Registers all built-in first-party domain plugins into this registry.
  /// @return `Status`.
  [[nodiscard]] Status RegisterBuiltins() {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_registry_register_builtins(raw_, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Registers a third-party v1 C plugin descriptor into this registry.
  /// @param desc Validated `svsdk_plugin_descriptor_v1` descriptor.
  /// @return `Status`.
  [[nodiscard]] Status RegisterCPlugin(const svsdk_plugin_descriptor_v1& desc) {
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_registry_register_c_plugin(raw_, &desc, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return {};
  }

  /// Lists all registered plugins and their capabilities as deterministic UTF-8 JSON.
  /// @return JSON array payload on success, or `Error`.
  [[nodiscard]] Result<std::string> ListJson() const {
    char* json = nullptr;
    svsdk_error_t* err = nullptr;
    const svsdk_status_t st = svsdk_registry_list_json(raw_, &json, &err);
    if (st != SVSDK_OK) {
      return std::unexpected(detail::TakeError(st, err));
    }
    return detail::TakeCString(json);
  }

  /// Runs all registered `SVSDK_CAP_PASS` plugins in deterministic order on `graph`.
  /// @param graph Target mutable `Graph`.
  /// @return `Status`.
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
