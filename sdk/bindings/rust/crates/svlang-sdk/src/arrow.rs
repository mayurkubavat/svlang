//! Zero-copy Apache Arrow C Data Interface entity table for `svlang-sdk`.
//!
//! Exposes [`ArrowEntityTable`] and borrowed [`ArrowEntityRow`] views backed
//! directly by the producer's Arrow `StructArray` buffers. Column format tags
//! and buffer bounds are checked on every read, `Drop` deterministically calls
//! `array.release` then `schema.release`, and [`ArrowEntityTable::into_raw`]
//! transfers ownership cleanly to downstream Arrow consumers.

use core::ffi::CStr;
use core::fmt;
use core::mem::{self, size_of};

use svlang_sdk_sys as sys;

/// Borrowed row view from an [`ArrowEntityTable`].
#[derive(Debug, Copy, Clone, Eq, PartialEq)]
pub struct ArrowEntityRow<'a> {
    /// Dense entity identifier within the exported design graph.
    pub entity_id: u32,
    /// Parent entity identifier (`0` or self for root entities).
    pub parent_id: u32,
    /// Entity kind label (for example, `"module"`, `"port"`, or `"signal"`).
    pub kind: &'a str,
    /// Unqualified entity name within its parent scope.
    pub name: &'a str,
    /// Canonical hierarchical path (for example, `"/top/u_a"`).
    pub path: &'a str,
    /// Bit width of the entity (`0` for non-bit-vector entities).
    pub width: u32,
}

/// Owning wrapper over an Apache Arrow C Data Interface entity `StructArray`.
///
/// Provides safe zero-copy readback of columns/rows AND [`ArrowEntityTable::into_raw`] for
/// zero-copy ownership transfer into `arrow-rs` (`arrow::ffi::from_ffi`). When dropped without
/// calling `into_raw`, invokes `array.release` then `schema.release` deterministically.
pub struct ArrowEntityTable {
    /// Producer-owned Arrow C Data Interface schema describing the struct columns.
    schema: sys::ArrowSchema,
    /// Producer-owned Arrow C Data Interface array holding the columnar buffers.
    array: sys::ArrowArray,
}

impl fmt::Debug for ArrowEntityTable {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("ArrowEntityTable")
            .field("valid", &self.is_valid())
            .field("rows", &self.row_count())
            .field("columns", &self.column_count())
            .finish()
    }
}

impl ArrowEntityTable {
    /// Constructs an [`ArrowEntityTable`] from initialized raw Arrow C Data Interface structs.
    pub(crate) fn from_parts(schema: sys::ArrowSchema, array: sys::ArrowArray) -> Self {
        Self { schema, array }
    }

    /// Returns `true` if both `schema` and `array` hold active Arrow release callbacks.
    pub fn is_valid(&self) -> bool {
        self.schema.release.is_some() && self.array.release.is_some()
    }

    /// Returns the number of entity rows.
    pub fn row_count(&self) -> usize {
        usize::try_from(self.array.length).unwrap_or(0)
    }

    /// Returns the number of child columns in the struct schema.
    pub fn column_count(&self) -> usize {
        usize::try_from(self.schema.n_children).unwrap_or(0)
    }

    /// Borrows the underlying raw `ArrowSchema` for read-only inspection.
    pub fn schema(&self) -> &sys::ArrowSchema {
        &self.schema
    }

    /// Borrows the underlying raw `ArrowArray` for read-only inspection.
    pub fn array(&self) -> &sys::ArrowArray {
        &self.array
    }

    /// Transfers ownership of the raw `(ArrowSchema, ArrowArray)` without releasing them.
    ///
    /// The caller becomes responsible for invoking the Arrow C Data Interface `release`
    /// callbacks (for example by passing them to `arrow::ffi::from_ffi`).
    pub fn into_raw(mut self) -> (sys::ArrowSchema, sys::ArrowArray) {
        let schema = mem::replace(&mut self.schema, sys::ArrowSchema::empty());
        let array = mem::replace(&mut self.array, sys::ArrowArray::empty());
        mem::forget(self);
        (schema, array)
    }

    /// Returns the name of child column `col`, if present and valid UTF-8.
    pub fn column_name(&self, col: usize) -> Option<&str> {
        let child = self.child_schema(col)?;
        if child.name.is_null() {
            return None;
        }
        // SAFETY: `child.name` is non-null and NUL-terminated for the lifetime of `self`.
        unsafe { CStr::from_ptr(child.name) }.to_str().ok()
    }

    /// Returns the Arrow format string (e.g. `"I"` for `uint32`, `"u"` for `utf8`) of `col`.
    pub fn column_format(&self, col: usize) -> Option<&str> {
        let child = self.child_schema(col)?;
        if child.format.is_null() {
            return None;
        }
        // SAFETY: `child.format` is non-null and NUL-terminated for the lifetime of `self`.
        unsafe { CStr::from_ptr(child.format) }.to_str().ok()
    }

    /// Reads a `u32` cell from column `col` (must have Arrow format `"I"`) at `row`.
    pub fn u32_at(&self, col: usize, row: usize) -> Option<u32> {
        if self.column_format(col)? != "I" || row >= self.row_count() {
            return None;
        }
        let child = self.child_array(col)?;
        let child_len = usize::try_from(child.length).ok()?;
        if row >= child_len || child.n_buffers < 2 || child.buffers.is_null() {
            return None;
        }
        let idx = usize::try_from(child.offset).ok()?.checked_add(row)?;
        // SAFETY: `child.n_buffers >= 2` and `child.buffers` is non-null.
        let data_ptr = unsafe { *child.buffers.add(1) };
        if data_ptr.is_null() {
            return None;
        }
        let byte_off = idx.checked_mul(size_of::<u32>())?;
        // SAFETY: `idx < offset + length` lies within the producer-owned uint32 buffer;
        // `read_unaligned` prevents UB regardless of buffer alignment.
        Some(unsafe { data_ptr.cast::<u8>().add(byte_off).cast::<u32>().read_unaligned() })
    }

    /// Reads a zero-copy UTF-8 string slice from column `col` (must have Arrow format `"u"`) at `row`.
    pub fn utf8_at(&self, col: usize, row: usize) -> Option<&str> {
        if self.column_format(col)? != "u" || row >= self.row_count() {
            return None;
        }
        let child = self.child_array(col)?;
        let child_len = usize::try_from(child.length).ok()?;
        if row >= child_len || child.n_buffers < 3 || child.buffers.is_null() {
            return None;
        }
        let idx = usize::try_from(child.offset).ok()?.checked_add(row)?;
        let next_idx = idx.checked_add(1)?;
        // SAFETY: `child.n_buffers >= 3` and `child.buffers` is non-null.
        let offsets_ptr = unsafe { *child.buffers.add(1) };
        let data_ptr = unsafe { *child.buffers.add(2) };
        if offsets_ptr.is_null() || data_ptr.is_null() {
            return None;
        }
        let off0 = idx.checked_mul(size_of::<i32>())?;
        let off1 = next_idx.checked_mul(size_of::<i32>())?;
        // SAFETY: Arrow utf8 offset buffer has `offset + length + 1` `i32` entries.
        let begin_i32 = unsafe { offsets_ptr.cast::<u8>().add(off0).cast::<i32>().read_unaligned() };
        let end_i32 = unsafe { offsets_ptr.cast::<u8>().add(off1).cast::<i32>().read_unaligned() };
        if begin_i32 < 0 || end_i32 < begin_i32 {
            return None;
        }
        let begin = usize::try_from(begin_i32).ok()?;
        let end = usize::try_from(end_i32).ok()?;
        let len = end - begin;
        if len == 0 {
            return Some("");
        }
        // SAFETY: `[begin..end]` lies within the producer-owned UTF-8 byte buffer for `&self`.
        let bytes = unsafe { core::slice::from_raw_parts(data_ptr.cast::<u8>().add(begin), len) };
        core::str::from_utf8(bytes).ok()
    }

    /// Reads the `entity_id` column (column 0) at `row`.
    pub fn entity_id_at(&self, row: usize) -> Option<u32> {
        self.u32_at(0, row)
    }

    /// Reads the `parent_id` column (column 1) at `row`.
    pub fn parent_id_at(&self, row: usize) -> Option<u32> {
        self.u32_at(1, row)
    }

    /// Reads the `kind` column (column 2) at `row`.
    pub fn kind_at(&self, row: usize) -> Option<&str> {
        self.utf8_at(2, row)
    }

    /// Reads the `name` column (column 3) at `row`.
    pub fn name_at(&self, row: usize) -> Option<&str> {
        self.utf8_at(3, row)
    }

    /// Reads the `path` column (column 4) at `row`.
    pub fn path_at(&self, row: usize) -> Option<&str> {
        self.utf8_at(4, row)
    }

    /// Reads the `width` column (column 5) at `row`.
    pub fn width_at(&self, row: usize) -> Option<u32> {
        self.u32_at(5, row)
    }

    /// Returns a typed zero-copy view of entity `row`.
    pub fn row(&self, row: usize) -> Option<ArrowEntityRow<'_>> {
        Some(ArrowEntityRow {
            entity_id: self.entity_id_at(row)?,
            parent_id: self.parent_id_at(row)?,
            kind: self.kind_at(row)?,
            name: self.name_at(row)?,
            path: self.path_at(row)?,
            width: self.width_at(row)?,
        })
    }

    /// Iterates zero-copy over all entity rows in the table.
    pub fn rows(&self) -> impl Iterator<Item = ArrowEntityRow<'_>> + '_ {
        (0..self.row_count()).filter_map(move |i| self.row(i))
    }

    /// Borrows child schema `col` after verifying bounds and non-null pointers.
    fn child_schema(&self, col: usize) -> Option<&sys::ArrowSchema> {
        if col >= self.column_count() || self.schema.children.is_null() {
            return None;
        }
        // SAFETY: `col < n_children` and `self.schema.children` is non-null.
        let child_ptr = unsafe { *self.schema.children.add(col) };
        if child_ptr.is_null() {
            return None;
        }
        // SAFETY: `child_ptr` points to a valid producer-owned child schema for `&self`.
        Some(unsafe { &*child_ptr })
    }

    /// Borrows child array `col` after verifying bounds and non-null pointers.
    fn child_array(&self, col: usize) -> Option<&sys::ArrowArray> {
        let array_cols = usize::try_from(self.array.n_children).ok()?;
        if col >= array_cols || self.array.children.is_null() {
            return None;
        }
        // SAFETY: `col < array.n_children` and `self.array.children` is non-null.
        let child_ptr = unsafe { *self.array.children.add(col) };
        if child_ptr.is_null() {
            return None;
        }
        // SAFETY: `child_ptr` points to a valid producer-owned child array for `&self`.
        Some(unsafe { &*child_ptr })
    }
}

impl Drop for ArrowEntityTable {
    fn drop(&mut self) {
        if let Some(release) = self.array.release {
            // SAFETY: `self.array` is valid and has not been released or moved out via `into_raw`.
            unsafe { release(&mut self.array) };
        }
        if let Some(release) = self.schema.release {
            // SAFETY: `self.schema` is valid and has not been released or moved out via `into_raw`.
            unsafe { release(&mut self.schema) };
        }
    }
}
