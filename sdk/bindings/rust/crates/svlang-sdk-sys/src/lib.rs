//! Raw C11 FFI declarations for `libsvlang_sdk_c` (ABI v1.2).
//!
//! Mirrors the frozen headers:
//! - `svsdk/c_api.h`
//! - `svsdk/arrow_abi.h`
//! - `svsdk/plugin_abi.h`
//!
//! Prefer the safe, RAII-managed `svlang-sdk` crate for application code.

#![allow(non_camel_case_types)]

use core::ffi::{c_char, c_int, c_void};
use core::marker::{PhantomData, PhantomPinned};
use core::ptr;

/// Frozen C ABI major version (`SVSDK_ABI_VERSION_MAJOR`).
pub const SVSDK_ABI_VERSION_MAJOR: u32 = 1;
/// Frozen C ABI minor version (`SVSDK_ABI_VERSION_MINOR`).
pub const SVSDK_ABI_VERSION_MINOR: u32 = 2;
/// Frozen C Plugin SPI version (`SVSDK_PLUGIN_ABI_VERSION`).
pub const SVSDK_PLUGIN_ABI_VERSION: u32 = 1;

/// C ABI status return code (`svsdk_status_t`).
pub type svsdk_status_t = i32;

pub const SVSDK_OK: svsdk_status_t = 0;
pub const SVSDK_ERR_INVALID_ARG: svsdk_status_t = 1;
pub const SVSDK_ERR_CANCELLED: svsdk_status_t = 2;
pub const SVSDK_ERR_PARSE: svsdk_status_t = 3;
pub const SVSDK_ERR_ELAB: svsdk_status_t = 4;
pub const SVSDK_ERR_NOT_FOUND: svsdk_status_t = 5;
pub const SVSDK_ERR_CONFLICT: svsdk_status_t = 6;
pub const SVSDK_ERR_INTERNAL: svsdk_status_t = 7;

/// File durability tier (`svsdk_durability_t`).
pub type svsdk_durability_t = u8;

pub const SVSDK_DURABILITY_LOW: svsdk_durability_t = 0;
pub const SVSDK_DURABILITY_MEDIUM: svsdk_durability_t = 1;
pub const SVSDK_DURABILITY_HIGH: svsdk_durability_t = 2;

/// IEEE 1800-2023 static analysis pass bitmask flags (`enum svsdk_analysis_flag`).
pub const SVSDK_ANALYSIS_ALL: u32 = 0;
pub const SVSDK_ANALYSIS_DRIVER_TRACKING: u32 = 0x01;
pub const SVSDK_ANALYSIS_LATCH_AND_DATAFLOW: u32 = 0x02;
pub const SVSDK_ANALYSIS_CASE_DECISION: u32 = 0x04;
pub const SVSDK_ANALYSIS_ASSERTION_AND_COMPARE: u32 = 0x08;
pub const SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE: u32 = 0x10;
pub const SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY: u32 = 0x20;

/// Plugin capability bitmask flags (`enum svsdk_plugin_capability`).
pub const SVSDK_CAP_NONE: u32 = 0;
pub const SVSDK_CAP_FRONTEND: u32 = 0x01;
pub const SVSDK_CAP_OVERLAY_SCHEMA: u32 = 0x02;
pub const SVSDK_CAP_PASS: u32 = 0x04;
pub const SVSDK_CAP_BACKEND: u32 = 0x08;
pub const SVSDK_CAP_SIDECAR: u32 = 0x10;
pub const SVSDK_CAP_PROJECTION: u32 = 0x20;

/// Apache Arrow C Data Interface schema flags (`svsdk/arrow_abi.h`).
pub const ARROW_FLAG_DICTIONARY_ORDERED: i64 = 1;
pub const ARROW_FLAG_NULLABLE: i64 = 2;
pub const ARROW_FLAG_MAP_KEYS_SORTED: i64 = 4;

macro_rules! opaque_handle {
    ($(#[$meta:meta])* $name:ident) => {
        $(#[$meta])*
        #[repr(C)]
        pub struct $name {
            _data: [u8; 0],
            _marker: PhantomData<(*mut u8, PhantomPinned)>,
        }
    };
}

opaque_handle!(
    /// Opaque incremental analysis host handle (`svsdk_host_t`).
    svsdk_host_t
);
opaque_handle!(
    /// Opaque immutable cancellable snapshot handle (`svsdk_snapshot_t`).
    svsdk_snapshot_t
);
opaque_handle!(
    /// Opaque multi-domain design graph handle (`svsdk_graph_t`).
    svsdk_graph_t
);
opaque_handle!(
    /// Opaque macro-aware transactional edit handle (`svsdk_change_t`).
    svsdk_change_t
);
opaque_handle!(
    /// Opaque structured error handle (`svsdk_error_t`).
    svsdk_error_t
);
opaque_handle!(
    /// Opaque microkernel plugin registry handle (`svsdk_registry_t`).
    svsdk_registry_t
);

/// Release callback for `ArrowSchema`.
pub type ArrowSchemaReleaseFn = unsafe extern "C" fn(*mut ArrowSchema);
/// Release callback for `ArrowArray`.
pub type ArrowArrayReleaseFn = unsafe extern "C" fn(*mut ArrowArray);
/// Stream `get_schema` callback for `ArrowArrayStream`.
pub type ArrowStreamGetSchemaFn = unsafe extern "C" fn(*mut ArrowArrayStream, *mut ArrowSchema) -> c_int;
/// Stream `get_next` callback for `ArrowArrayStream`.
pub type ArrowStreamGetNextFn = unsafe extern "C" fn(*mut ArrowArrayStream, *mut ArrowArray) -> c_int;
/// Stream `get_last_error` callback for `ArrowArrayStream`.
pub type ArrowStreamGetLastErrorFn = unsafe extern "C" fn(*mut ArrowArrayStream) -> *const c_char;
/// Stream `release` callback for `ArrowArrayStream`.
pub type ArrowStreamReleaseFn = unsafe extern "C" fn(*mut ArrowArrayStream);

/// Apache Arrow C Data Interface schema (`struct ArrowSchema`).
///
/// Intentionally neither `Copy` nor `Clone` to prevent accidental double-release.
#[repr(C)]
#[derive(Debug)]
pub struct ArrowSchema {
    pub format: *const c_char,
    pub name: *const c_char,
    pub metadata: *const c_char,
    pub flags: i64,
    pub n_children: i64,
    pub children: *mut *mut ArrowSchema,
    pub dictionary: *mut ArrowSchema,
    pub release: Option<ArrowSchemaReleaseFn>,
    pub private_data: *mut c_void,
}

impl ArrowSchema {
    /// Returns a zero-initialized, released `ArrowSchema` (`release == None`).
    pub const fn empty() -> Self {
        Self {
            format: ptr::null(),
            name: ptr::null(),
            metadata: ptr::null(),
            flags: 0,
            n_children: 0,
            children: ptr::null_mut(),
            dictionary: ptr::null_mut(),
            release: None,
            private_data: ptr::null_mut(),
        }
    }
}

impl Default for ArrowSchema {
    fn default() -> Self {
        Self::empty()
    }
}

/// Apache Arrow C Data Interface array (`struct ArrowArray`).
///
/// Intentionally neither `Copy` nor `Clone` to prevent accidental double-release.
#[repr(C)]
#[derive(Debug)]
pub struct ArrowArray {
    pub length: i64,
    pub null_count: i64,
    pub offset: i64,
    pub n_buffers: i64,
    pub n_children: i64,
    pub buffers: *mut *const c_void,
    pub children: *mut *mut ArrowArray,
    pub dictionary: *mut ArrowArray,
    pub release: Option<ArrowArrayReleaseFn>,
    pub private_data: *mut c_void,
}

impl ArrowArray {
    /// Returns a zero-initialized, released `ArrowArray` (`release == None`).
    pub const fn empty() -> Self {
        Self {
            length: 0,
            null_count: 0,
            offset: 0,
            n_buffers: 0,
            n_children: 0,
            buffers: ptr::null_mut(),
            children: ptr::null_mut(),
            dictionary: ptr::null_mut(),
            release: None,
            private_data: ptr::null_mut(),
        }
    }
}

impl Default for ArrowArray {
    fn default() -> Self {
        Self::empty()
    }
}

/// Apache Arrow C Stream Interface (`struct ArrowArrayStream`).
#[repr(C)]
#[derive(Debug)]
pub struct ArrowArrayStream {
    pub get_schema: Option<ArrowStreamGetSchemaFn>,
    pub get_next: Option<ArrowStreamGetNextFn>,
    pub get_last_error: Option<ArrowStreamGetLastErrorFn>,
    pub release: Option<ArrowStreamReleaseFn>,
    pub private_data: *mut c_void,
}

impl ArrowArrayStream {
    /// Returns a zero-initialized, released `ArrowArrayStream` (`release == None`).
    pub const fn empty() -> Self {
        Self { get_schema: None, get_next: None, get_last_error: None, release: None, private_data: ptr::null_mut() }
    }
}

impl Default for ArrowArrayStream {
    fn default() -> Self {
        Self::empty()
    }
}

/// Pass callback signature invoked by `svsdk_registry_run_passes`.
pub type svsdk_plugin_pass_fn =
    Option<unsafe extern "C" fn(graph: *mut svsdk_graph_t, user_data: *mut c_void) -> svsdk_status_t>;

/// Frozen v1 C plugin descriptor (`struct svsdk_plugin_descriptor_v1`).
#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct svsdk_plugin_descriptor_v1 {
    pub abi_version: u32,
    pub struct_size: u32,
    pub id: *const c_char,
    pub name: *const c_char,
    pub version: *const c_char,
    pub capabilities: u32,
    pub on_pass: svsdk_plugin_pass_fn,
    pub user_data: *mut c_void,
    pub reserved: [u64; 8],
}

impl svsdk_plugin_descriptor_v1 {
    /// Returns a zeroed v1 descriptor pre-populated with `abi_version` and `struct_size`.
    pub const fn zeroed() -> Self {
        Self {
            abi_version: SVSDK_PLUGIN_ABI_VERSION,
            struct_size: core::mem::size_of::<Self>() as u32,
            id: ptr::null(),
            name: ptr::null(),
            version: ptr::null(),
            capabilities: SVSDK_CAP_NONE,
            on_pass: None,
            user_data: ptr::null_mut(),
            reserved: [0u64; 8],
        }
    }
}

impl Default for svsdk_plugin_descriptor_v1 {
    fn default() -> Self {
        Self::zeroed()
    }
}

extern "C" {
    /* -------------------------------------------------------------------------
     * Version, Error, and Heap String Lifecycle
     * ------------------------------------------------------------------------- */

    pub fn svsdk_abi_version(major: *mut u32, minor: *mut u32);

    pub fn svsdk_error_code(err: *const svsdk_error_t) -> svsdk_status_t;
    pub fn svsdk_error_message(err: *const svsdk_error_t) -> *const c_char;
    pub fn svsdk_error_destroy(err: *mut svsdk_error_t);

    pub fn svsdk_string_destroy(str_: *mut c_char);

    /* -------------------------------------------------------------------------
     * Incremental Analysis Host & Immutable Snapshots
     * ------------------------------------------------------------------------- */

    pub fn svsdk_host_create() -> *mut svsdk_host_t;
    pub fn svsdk_host_destroy(host: *mut svsdk_host_t);

    pub fn svsdk_host_set_file(
        host: *mut svsdk_host_t,
        path: *const c_char,
        content: *const c_char,
        content_len: usize,
        durability: svsdk_durability_t,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_host_remove_file(
        host: *mut svsdk_host_t,
        path: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    /* Compilation Context & Filelist Ingestion (ABI v1.2 Additive) */
    pub fn svsdk_host_add_include_dir(
        host: *mut svsdk_host_t,
        dir_path: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_host_add_define(
        host: *mut svsdk_host_t,
        name: *const c_char,
        value_or_null: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_host_load_filelist(
        host: *mut svsdk_host_t,
        filelist_path: *const c_char,
        relative_to_filelist: bool,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_host_revision(host: *const svsdk_host_t) -> u64;

    pub fn svsdk_host_snapshot_take(
        host: *const svsdk_host_t,
        out_snap: *mut *mut svsdk_snapshot_t,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_snapshot_destroy(snap: *mut svsdk_snapshot_t);
    pub fn svsdk_snapshot_revision(snap: *const svsdk_snapshot_t) -> u64;
    pub fn svsdk_snapshot_is_cancelled(snap: *const svsdk_snapshot_t) -> bool;

    /* -------------------------------------------------------------------------
     * IEEE 1800-2023 Static Analysis (ABI v1.2 Additive)
     * ------------------------------------------------------------------------- */

    pub fn svsdk_snapshot_run_analysis_json(
        snap: *const svsdk_snapshot_t,
        top_module_or_null: *const c_char,
        analysis_flags: u32,
        worker_count: u32,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    /* -------------------------------------------------------------------------
     * Multi-Domain Design Graph, Overlays & Arrow Export
     * ------------------------------------------------------------------------- */

    pub fn svsdk_snapshot_build_graph(
        snap: *const svsdk_snapshot_t,
        top_module_or_null: *const c_char,
        out_graph: *mut *mut svsdk_graph_t,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_destroy(graph: *mut svsdk_graph_t);
    pub fn svsdk_graph_entity_count(graph: *const svsdk_graph_t) -> usize;

    pub fn svsdk_graph_find_entity(
        graph: *const svsdk_graph_t,
        canonical_path: *const c_char,
        out_entity_id: *mut u32,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_export_entities_json(
        graph: *const svsdk_graph_t,
        max_entities: usize,
        budget_bytes: usize,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_fanin_cone_json(
        graph: *const svsdk_graph_t,
        entity_id: u32,
        max_depth: u32,
        max_nodes: usize,
        budget_bytes: usize,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_explain_overlay_json(
        graph: *const svsdk_graph_t,
        entity_id: u32,
        schema: *const c_char,
        prop: *const c_char,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_apply_overlay_str(
        graph: *mut svsdk_graph_t,
        entity_id: u32,
        layer_name: *const c_char,
        schema: *const c_char,
        prop: *const c_char,
        value: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_power_crossings_json(
        graph: *const svsdk_graph_t,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    /* First-Class Multi-Domain Collateral Loaders & Validation (ABI v1.2 Additive) */
    pub fn svsdk_graph_load_upf(
        graph: *mut svsdk_graph_t,
        upf_text: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_load_cpf(
        graph: *mut svsdk_graph_t,
        cpf_text: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_load_sdc(
        graph: *mut svsdk_graph_t,
        sdc_text: *const c_char,
        mode_name_or_null: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_load_rdl(
        graph: *mut svsdk_graph_t,
        rdl_text: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_load_ipxact(
        graph: *mut svsdk_graph_t,
        xml_text: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_validate_multi_domain_json(
        graph: *const svsdk_graph_t,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_export_entities_arrow(
        graph: *const svsdk_graph_t,
        out_schema: *mut ArrowSchema,
        out_array: *mut ArrowArray,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    /* -------------------------------------------------------------------------
     * Opt-In Immutable `.svdb` Snapshot Persistence (ABI v1.1 Additive)
     * ------------------------------------------------------------------------- */

    pub fn svsdk_graph_save_svdb(
        graph: *const svsdk_graph_t,
        file_path: *const c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_graph_load_svdb(
        file_path: *const c_char,
        out_graph: *mut *mut svsdk_graph_t,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_svdb_inspect_json(
        file_path: *const c_char,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    /* -------------------------------------------------------------------------
     * Static Linting & Macro-Aware Transactional AtomicChange
     * ------------------------------------------------------------------------- */

    pub fn svsdk_snapshot_lint_file_json(
        snap: *const svsdk_snapshot_t,
        path: *const c_char,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_change_create(title: *const c_char) -> *mut svsdk_change_t;
    pub fn svsdk_change_destroy(change: *mut svsdk_change_t);

    pub fn svsdk_change_add_edit(
        change: *mut svsdk_change_t,
        path: *const c_char,
        byte_offset: u32,
        byte_length: u32,
        replacement: *const c_char,
        unsafe_edit: bool,
        rule_id: *const c_char,
    ) -> svsdk_status_t;

    pub fn svsdk_change_preview_json(
        change: *const svsdk_change_t,
        snap: *const svsdk_snapshot_t,
        allow_unsafe: bool,
        verify_parse: bool,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_change_apply_to_host(
        change: *const svsdk_change_t,
        host: *mut svsdk_host_t,
        allow_unsafe: bool,
        verify_parse: bool,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    /* -------------------------------------------------------------------------
     * Microkernel Plugin Registry & C Plugin SPI
     * ------------------------------------------------------------------------- */

    pub fn svsdk_registry_create() -> *mut svsdk_registry_t;
    pub fn svsdk_registry_destroy(reg: *mut svsdk_registry_t);

    pub fn svsdk_registry_register_builtins(
        reg: *mut svsdk_registry_t,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_registry_register_c_plugin(
        reg: *mut svsdk_registry_t,
        desc: *const svsdk_plugin_descriptor_v1,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_registry_list_json(
        reg: *const svsdk_registry_t,
        out_json: *mut *mut c_char,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;

    pub fn svsdk_registry_run_passes(
        reg: *const svsdk_registry_t,
        graph: *mut svsdk_graph_t,
        out_err: *mut *mut svsdk_error_t,
    ) -> svsdk_status_t;
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::mem::{align_of, size_of};

    #[test]
    fn abi_version_matches_header() {
        let mut major = 0u32;
        let mut minor = 0u32;
        // SAFETY: Both pointers refer to valid initialized stack integers.
        unsafe { svsdk_abi_version(&mut major, &mut minor) };
        assert_eq!(major, SVSDK_ABI_VERSION_MAJOR);
        assert_eq!(minor, SVSDK_ABI_VERSION_MINOR);
    }

    #[test]
    fn repr_c_struct_layouts_match_c11() {
        let ptr_size = size_of::<*const c_void>();
        // ArrowSchema: 3 ptrs + 2 i64 + 2 ptrs + 1 fn ptr + 1 ptr = 7 ptrs + 16 bytes
        assert_eq!(size_of::<ArrowSchema>(), 7 * ptr_size + 16);
        assert_eq!(align_of::<ArrowSchema>(), align_of::<i64>().max(ptr_size));

        // ArrowArray: 5 i64 + 3 ptrs + 1 fn ptr + 1 ptr = 5 ptrs + 40 bytes
        assert_eq!(size_of::<ArrowArray>(), 5 * ptr_size + 40);
        assert_eq!(align_of::<ArrowArray>(), align_of::<i64>().max(ptr_size));

        // ArrowArrayStream: 5 pointers
        assert_eq!(size_of::<ArrowArrayStream>(), 5 * ptr_size);

        let desc = svsdk_plugin_descriptor_v1::zeroed();
        assert_eq!(desc.abi_version, SVSDK_PLUGIN_ABI_VERSION);
        assert_eq!(desc.struct_size as usize, size_of::<svsdk_plugin_descriptor_v1>());
        assert_eq!(desc.reserved, [0u64; 8]);
    }
}
