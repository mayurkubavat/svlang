/* =============================================================================
 * svsdk/arrow_abi.h — Zero-Dependency Apache Arrow C Data & Stream Interface
 * =============================================================================
 *
 * Implements the official Apache Arrow C Data Interface (`ARROW_C_DATA_INTERFACE`)
 * and C Stream Interface (`ARROW_C_STREAM_INTERFACE`) specification byte-for-byte
 * with zero third-party dependencies so `svlang_sdk_c` can export columnar entity
 * tables directly into PyArrow, arrow-rs, DuckDB, Polars, or nanoarrow without
 * copying data across the ABI boundary.
 *
 * Compatible with strict C11 (`-std=c11 -Wall -Wextra -Wpedantic -Werror`) and
 * C++23 (`-std=c++23 -fno-exceptions -fno-rtti -Werror`).
 * =============================================================================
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
#define ARROW_FLAG_DICTIONARY_ORDERED 1
#endif
#ifndef ARROW_FLAG_NULLABLE
#define ARROW_FLAG_NULLABLE 2
#endif
#ifndef ARROW_FLAG_MAP_KEYS_SORTED
#define ARROW_FLAG_MAP_KEYS_SORTED 4
#endif

#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE

struct ArrowSchema {
  /* Array type description */
  const char* format;
  const char* name;
  const char* metadata;
  int64_t flags;
  int64_t n_children;
  struct ArrowSchema** children;
  struct ArrowSchema* dictionary;

  /* Release callback */
  void (*release)(struct ArrowSchema*);
  /* Opaque producer-specific data */
  void* private_data;
};

struct ArrowArray {
  /* Array data description */
  int64_t length;
  int64_t null_count;
  int64_t offset;
  int64_t n_buffers;
  int64_t n_children;
  const void** buffers;
  struct ArrowArray** children;
  struct ArrowArray* dictionary;

  /* Release callback */
  void (*release)(struct ArrowArray*);
  /* Opaque producer-specific data */
  void* private_data;
};

#endif /* ARROW_C_DATA_INTERFACE */

#ifndef ARROW_C_STREAM_INTERFACE
#define ARROW_C_STREAM_INTERFACE

struct ArrowArrayStream {
  /* Callback to get the stream type
   * (will be the same for all arrays in the stream).
   *
   * Return value: 0 if successful, an `errno`-compatible error code otherwise.
   *
   * If successful, the ArrowSchema must be released independently from the stream.
   */
  int (*get_schema)(struct ArrowArrayStream*, struct ArrowSchema* out);

  /* Callback to get the next array
   * (if no error and the array is released, the stream has ended).
   *
   * Return value: 0 if successful, an `errno`-compatible error code otherwise.
   *
   * If successful, the ArrowArray must be released independently from the stream.
   */
  int (*get_next)(struct ArrowArrayStream*, struct ArrowArray* out);

  /* Callback to get optional detailed error information.
   * This must only be called if the last stream operation failed
   * with a non-0 return code.
   *
   * Return value: pointer to a null-terminated character array describing
   * the last error, or NULL if no description is available.
   *
   * The returned pointer is only valid until the next operation on this stream
   * (including release).
   */
  const char* (*get_last_error)(struct ArrowArrayStream*);

  /* Release callback: release the stream's own resources.
   * Note that arrays returned by `get_next` must be individually released.
   */
  void (*release)(struct ArrowArrayStream*);

  /* Opaque producer-specific data */
  void* private_data;
};

#endif /* ARROW_C_STREAM_INTERFACE */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVSDK_ARROW_ABI_H */
