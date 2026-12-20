/**
 * @file
 * @brief Zero-dependency Apache Arrow C Data Interface and C Stream Interface ABI.
 *
 * Implements the official Apache Arrow C Data Interface (`ARROW_C_DATA_INTERFACE`)
 * and C Stream Interface (`ARROW_C_STREAM_INTERFACE`) specification byte-for-byte
 * with zero third-party dependencies so `svlang_sdk_c` can export columnar entity
 * tables directly into PyArrow, arrow-rs, DuckDB, Polars, or nanoarrow without
 * copying data across the ABI boundary.
 *
 * Ownership invariant: consumers take ownership of populated `ArrowSchema` and
 * `ArrowArray` structs and MUST invoke their non-NULL `release` callback exactly
 * once when finished.
 *
 * Compatible with strict C11 (`-std=c11 -Wall -Wextra -Wpedantic -Werror`) and
 * C++23 (`-std=c++23 -fno-exceptions -fno-rtti -Werror`).
 */

#ifndef SVSDK_ARROW_ABI_H
#define SVSDK_ARROW_ABI_H

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ARROW_FLAG_DICTIONARY_ORDERED
/** @brief Schema flag indicating that dictionary values are ordered. */
#define ARROW_FLAG_DICTIONARY_ORDERED 1
#endif
#ifndef ARROW_FLAG_NULLABLE
/** @brief Schema flag indicating that the field or column permits null values. */
#define ARROW_FLAG_NULLABLE 2
#endif
#ifndef ARROW_FLAG_MAP_KEYS_SORTED
/** @brief Schema flag indicating that map keys are sorted in ascending order. */
#define ARROW_FLAG_MAP_KEYS_SORTED 4
#endif

#ifndef ARROW_C_DATA_INTERFACE
/** @brief Standard guard macro defined when the Arrow C Data Interface structs are declared. */
#define ARROW_C_DATA_INTERFACE

/**
 * @brief Apache Arrow C Data Interface schema descriptor.
 *
 * Owned by the consumer once populated; call `release(schema)` if `release != NULL`.
 */
struct ArrowSchema {
  const char* format;             /**< Arrow C format string describing the logical type. */
  const char* name;               /**< Optional null-terminated field name (may be NULL). */
  const char* metadata;           /**< Optional binary-encoded key/value metadata (may be NULL). */
  int64_t flags;                  /**< Bitmask of `ARROW_FLAG_*` flags. */
  int64_t n_children;             /**< Number of child schemas in `children`. */
  struct ArrowSchema** children;  /**< Array of `n_children` child schema pointers. */
  struct ArrowSchema* dictionary; /**< Optional dictionary value schema (may be NULL). */
  void (*release)(struct ArrowSchema*); /**< Producer release callback (`NULL` once released). */
  void* private_data;                   /**< Opaque producer-private state released by `release`. */
};

/**
 * @brief Apache Arrow C Data Interface columnar array descriptor.
 *
 * Owned by the consumer once populated; call `release(array)` if `release != NULL`.
 */
struct ArrowArray {
  int64_t length;                      /**< Logical element count (number of rows). */
  int64_t null_count;                  /**< Number of null entries (`-1` if unknown). */
  int64_t offset;                      /**< Logical starting offset into the underlying buffers. */
  int64_t n_buffers;                   /**< Number of buffer pointers in `buffers`. */
  int64_t n_children;                  /**< Number of child arrays in `children`. */
  const void** buffers;                /**< Array of `n_buffers` non-owning buffer pointers. */
  struct ArrowArray** children;        /**< Array of `n_children` child array pointers. */
  struct ArrowArray* dictionary;       /**< Optional dictionary array (may be NULL). */
  void (*release)(struct ArrowArray*); /**< Producer release callback (`NULL` once released). */
  void* private_data;                  /**< Opaque producer-private state released by `release`. */
};

#endif /* ARROW_C_DATA_INTERFACE */

#ifndef ARROW_C_STREAM_INTERFACE
/** @brief Standard guard macro defined when the Arrow C Stream Interface struct is declared. */
#define ARROW_C_STREAM_INTERFACE

/**
 * @brief Apache Arrow C Stream Interface iterator over batches of `ArrowArray` values.
 *
 * Owned by the consumer; call `release(stream)` when done. Every `ArrowSchema` and
 * `ArrowArray` produced by `get_schema` / `get_next` must be released independently.
 */
struct ArrowArrayStream {
  /**
   * @brief Retrieves the shared schema for all batches in the stream.
   *
   * Returns `0` on success or an `errno`-compatible error code on failure.
   */
  int (*get_schema)(struct ArrowArrayStream*, struct ArrowSchema* out);

  /**
   * @brief Advances the stream and writes the next batch into `out`.
   *
   * Returns `0` on success (end-of-stream is signaled by `out->release == NULL`)
   * or an `errno`-compatible error code on failure.
   */
  int (*get_next)(struct ArrowArrayStream*, struct ArrowArray* out);

  /**
   * @brief Returns a borrowed error message for the most recent failed operation, or NULL.
   *
   * The returned pointer remains valid only until the next call on this stream.
   */
  const char* (*get_last_error)(struct ArrowArrayStream*);

  /** @brief Releases stream-owned resources (`NULL` once released). */
  void (*release)(struct ArrowArrayStream*);

  /** @brief Opaque producer-private state released by `release`. */
  void* private_data;
};

#endif /* ARROW_C_STREAM_INTERFACE */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVSDK_ARROW_ABI_H */
