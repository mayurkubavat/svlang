/// @file
/// @brief Zero-copy Apache Arrow C Data Interface exporter for `DesignGraph` entity tables.
///
/// Invariant: exported `ArrowSchema`/`ArrowArray` buffers are kept alive by `std::shared_ptr`
/// private_data until their release callbacks fire.

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/ids.hpp"
#include "sv/spine/design_graph.hpp"
#include "svsdk/arrow_abi.h"
#include "svsdk/c_api.h"

namespace sv::c_api_detail {
[[nodiscard]] const sv::spine::DesignGraph* UnwrapGraphConst(const svsdk_graph_t* graph) noexcept;
void SetErrorOut(svsdk_error_t** out_err, svsdk_status_t code, std::string message);
}  // namespace sv::c_api_detail

namespace {

constexpr size_t kEntityColumnCount = 6u;

// Non-null sentinel byte for zero-length Arrow variable-width data buffers.
const char kEmptyDataSentinel = '\0';

struct EntityBuffers {
  std::vector<uint32_t> entity_id;
  std::vector<uint32_t> parent_id;

  std::vector<int32_t> kind_offsets;
  std::vector<char> kind_data;

  std::vector<int32_t> name_offsets;
  std::vector<char> name_data;

  std::vector<int32_t> path_offsets;
  std::vector<char> path_data;

  std::vector<uint32_t> width;
};

struct ChildArrayOwner {
  std::shared_ptr<EntityBuffers> storage;
  std::array<const void*, 3> buffers{};
};

struct ParentArrayOwner {
  std::shared_ptr<EntityBuffers> storage;
  std::array<const void*, 1> buffers{nullptr};
  std::array<ArrowArray, kEntityColumnCount> child_arrays{};
  std::array<ArrowArray*, kEntityColumnCount> child_ptrs{};
};

struct ParentSchemaOwner {
  std::array<ArrowSchema, kEntityColumnCount> child_schemas{};
  std::array<ArrowSchema*, kEntityColumnCount> child_ptrs{};
};

void ReleaseChildSchema(ArrowSchema* schema) {
  if (schema == nullptr || schema->release == nullptr) {
    return;
  }
  schema->release = nullptr;
  schema->private_data = nullptr;
}

void ReleaseParentSchema(ArrowSchema* schema) {
  if (schema == nullptr || schema->release == nullptr) {
    return;
  }
  auto* owner = static_cast<ParentSchemaOwner*>(schema->private_data);
  if (owner != nullptr) {
    for (ArrowSchema& child : owner->child_schemas) {
      if (child.release != nullptr) {
        child.release(&child);
      }
    }
    delete owner;
  }
  schema->children = nullptr;
  schema->n_children = 0;
  schema->private_data = nullptr;
  schema->release = nullptr;
}

void ReleaseChildArray(ArrowArray* array) {
  if (array == nullptr || array->release == nullptr) {
    return;
  }
  auto* owner = static_cast<ChildArrayOwner*>(array->private_data);
  delete owner;
  array->buffers = nullptr;
  array->n_buffers = 0;
  array->private_data = nullptr;
  array->release = nullptr;
}

void ReleaseParentArray(ArrowArray* array) {
  if (array == nullptr || array->release == nullptr) {
    return;
  }
  auto* owner = static_cast<ParentArrayOwner*>(array->private_data);
  if (owner != nullptr) {
    for (ArrowArray& child : owner->child_arrays) {
      if (child.release != nullptr) {
        child.release(&child);
      }
    }
    delete owner;
  }
  array->buffers = nullptr;
  array->children = nullptr;
  array->n_buffers = 0;
  array->n_children = 0;
  array->private_data = nullptr;
  array->release = nullptr;
}

bool AppendUtf8Cell(std::vector<int32_t>& offsets, std::vector<char>& data, std::string_view cell) {
  const size_t current = data.size();
  const auto max_i32 = static_cast<size_t>(std::numeric_limits<int32_t>::max());
  if (cell.size() > max_i32 - current) {
    return false;
  }
  data.insert(data.end(), cell.begin(), cell.end());
  offsets.push_back(static_cast<int32_t>(data.size()));
  return true;
}

bool InitUint32ChildArray(ArrowArray& out, int64_t row_count,
                          const std::shared_ptr<EntityBuffers>& storage,
                          const std::vector<uint32_t>& values) {
  auto* owner = new (std::nothrow) ChildArrayOwner{};
  if (owner == nullptr) {
    return false;
  }
  owner->storage = storage;
  owner->buffers[0] = nullptr;
  owner->buffers[1] = values.empty() ? static_cast<const void*>(&kEmptyDataSentinel)
                                     : static_cast<const void*>(values.data());

  out = ArrowArray{};
  out.length = row_count;
  out.null_count = 0;
  out.offset = 0;
  out.n_buffers = 2;
  out.n_children = 0;
  out.buffers = owner->buffers.data();
  out.children = nullptr;
  out.dictionary = nullptr;
  out.release = &ReleaseChildArray;
  out.private_data = owner;
  return true;
}

bool InitUtf8ChildArray(ArrowArray& out, int64_t row_count,
                        const std::shared_ptr<EntityBuffers>& storage,
                        const std::vector<int32_t>& offsets, const std::vector<char>& data) {
  auto* owner = new (std::nothrow) ChildArrayOwner{};
  if (owner == nullptr) {
    return false;
  }
  owner->storage = storage;
  owner->buffers[0] = nullptr;
  owner->buffers[1] = offsets.data();
  owner->buffers[2] = data.empty() ? static_cast<const void*>(&kEmptyDataSentinel)
                                   : static_cast<const void*>(data.data());

  out = ArrowArray{};
  out.length = row_count;
  out.null_count = 0;
  out.offset = 0;
  out.n_buffers = 3;
  out.n_children = 0;
  out.buffers = owner->buffers.data();
  out.children = nullptr;
  out.dictionary = nullptr;
  out.release = &ReleaseChildArray;
  out.private_data = owner;
  return true;
}

void InitChildSchema(ArrowSchema& out, const char* name, const char* format) noexcept {
  out = ArrowSchema{};
  out.format = format;
  out.name = name;
  out.metadata = nullptr;
  out.flags = 0;
  out.n_children = 0;
  out.children = nullptr;
  out.dictionary = nullptr;
  out.release = &ReleaseChildSchema;
  out.private_data = nullptr;
}

}  // namespace

extern "C" {

svsdk_status_t svsdk_graph_export_entities_arrow(const svsdk_graph_t* graph,
                                                 struct ArrowSchema* out_schema,
                                                 struct ArrowArray* out_array,
                                                 svsdk_error_t** out_err) {
  if (out_err != nullptr) {
    *out_err = nullptr;
  }
  if (out_schema != nullptr) {
    *out_schema = ArrowSchema{};
  }
  if (out_array != nullptr) {
    *out_array = ArrowArray{};
  }

  const auto* g = sv::c_api_detail::UnwrapGraphConst(graph);
  if (g == nullptr || out_schema == nullptr || out_array == nullptr) {
    sv::c_api_detail::SetErrorOut(
        out_err, SVSDK_ERR_INVALID_ARG,
        "svsdk_graph_export_entities_arrow requires non-null graph, out_schema, out_array");
    return SVSDK_ERR_INVALID_ARG;
  }

  const size_t n = g->EntityCount();
  if (n > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
    sv::c_api_detail::SetErrorOut(out_err, SVSDK_ERR_INTERNAL,
                                  "entity count exceeds uint32_t EntityId limit");
    return SVSDK_ERR_INTERNAL;
  }

  auto storage = std::make_shared<EntityBuffers>();
  storage->entity_id.reserve(n);
  storage->parent_id.reserve(n);
  storage->width.reserve(n);
  storage->kind_offsets.reserve(n + 1);
  storage->name_offsets.reserve(n + 1);
  storage->path_offsets.reserve(n + 1);
  storage->kind_offsets.push_back(0);
  storage->name_offsets.push_back(0);
  storage->path_offsets.push_back(0);

  for (size_t i = 0; i < n; ++i) {
    const auto* rec = g->GetEntity(sv::EntityId(static_cast<uint32_t>(i)));
    if (rec == nullptr) {
      sv::c_api_detail::SetErrorOut(out_err, SVSDK_ERR_INTERNAL,
                                    "design graph entity table invariant violated");
      return SVSDK_ERR_INTERNAL;
    }
    storage->entity_id.push_back(rec->id.raw);
    storage->parent_id.push_back(rec->parent.raw);
    storage->width.push_back(rec->width);
    if (!AppendUtf8Cell(storage->kind_offsets, storage->kind_data,
                        sv::spine::EntityKindName(rec->kind)) ||
        !AppendUtf8Cell(storage->name_offsets, storage->name_data, rec->name) ||
        !AppendUtf8Cell(storage->path_offsets, storage->path_data, rec->path.Str())) {
      sv::c_api_detail::SetErrorOut(out_err, SVSDK_ERR_INTERNAL,
                                    "Arrow utf8 buffer exceeded 32-bit offset limit");
      return SVSDK_ERR_INTERNAL;
    }
  }

  auto* schema_owner = new (std::nothrow) ParentSchemaOwner{};
  auto* array_owner = new (std::nothrow) ParentArrayOwner{};
  if (schema_owner == nullptr || array_owner == nullptr) {
    delete schema_owner;
    delete array_owner;
    sv::c_api_detail::SetErrorOut(out_err, SVSDK_ERR_INTERNAL,
                                  "failed to allocate Arrow C Data Interface owners");
    return SVSDK_ERR_INTERNAL;
  }

  InitChildSchema(schema_owner->child_schemas[0], "entity_id", "I");
  InitChildSchema(schema_owner->child_schemas[1], "parent_id", "I");
  InitChildSchema(schema_owner->child_schemas[2], "kind", "u");
  InitChildSchema(schema_owner->child_schemas[3], "name", "u");
  InitChildSchema(schema_owner->child_schemas[4], "path", "u");
  InitChildSchema(schema_owner->child_schemas[5], "width", "I");
  for (size_t i = 0; i < kEntityColumnCount; ++i) {
    schema_owner->child_ptrs[i] = &schema_owner->child_schemas[i];
  }

  const auto row_count = static_cast<int64_t>(n);
  array_owner->storage = storage;
  const bool ok =
      InitUint32ChildArray(array_owner->child_arrays[0], row_count, storage, storage->entity_id) &&
      InitUint32ChildArray(array_owner->child_arrays[1], row_count, storage, storage->parent_id) &&
      InitUtf8ChildArray(array_owner->child_arrays[2], row_count, storage, storage->kind_offsets,
                         storage->kind_data) &&
      InitUtf8ChildArray(array_owner->child_arrays[3], row_count, storage, storage->name_offsets,
                         storage->name_data) &&
      InitUtf8ChildArray(array_owner->child_arrays[4], row_count, storage, storage->path_offsets,
                         storage->path_data) &&
      InitUint32ChildArray(array_owner->child_arrays[5], row_count, storage, storage->width);

  if (!ok) {
    for (ArrowArray& child : array_owner->child_arrays) {
      if (child.release != nullptr) {
        child.release(&child);
      }
    }
    delete schema_owner;
    delete array_owner;
    sv::c_api_detail::SetErrorOut(out_err, SVSDK_ERR_INTERNAL,
                                  "failed to initialize Arrow child array owners");
    return SVSDK_ERR_INTERNAL;
  }

  for (size_t i = 0; i < kEntityColumnCount; ++i) {
    array_owner->child_ptrs[i] = &array_owner->child_arrays[i];
  }

  out_schema->format = "+s";
  out_schema->name = "entities";
  out_schema->metadata = nullptr;
  out_schema->flags = 0;
  out_schema->n_children = static_cast<int64_t>(kEntityColumnCount);
  out_schema->children = schema_owner->child_ptrs.data();
  out_schema->dictionary = nullptr;
  out_schema->release = &ReleaseParentSchema;
  out_schema->private_data = schema_owner;

  out_array->length = row_count;
  out_array->null_count = 0;
  out_array->offset = 0;
  out_array->n_buffers = 1;
  out_array->n_children = static_cast<int64_t>(kEntityColumnCount);
  out_array->buffers = array_owner->buffers.data();
  out_array->children = array_owner->child_ptrs.data();
  out_array->dictionary = nullptr;
  out_array->release = &ReleaseParentArray;
  out_array->private_data = array_owner;

  return SVSDK_OK;
}

}  // extern "C"
