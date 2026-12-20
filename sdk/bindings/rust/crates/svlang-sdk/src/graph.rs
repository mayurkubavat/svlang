//! Multi-domain design [`Graph`], borrowed plugin [`GraphView`], and `.svdb`
//! snapshot inspection for `svlang-sdk`.
//!
//! [`Graph`] owns a `svsdk_graph_t` containing SystemVerilog, RTL netlist,
//! UPF/CPF power intent, SDC timing constraints, SystemRDL 2.0 / IP-XACT
//! register maps, and SystemC entities. [`GraphView`] provides a non-owning
//! mutable borrow inside C plugin `on_pass` callbacks without calling
//! `svsdk_graph_destroy` on drop.

use core::ffi::c_char;
use core::fmt;
use core::marker::PhantomData;
use core::mem::MaybeUninit;
use core::ptr::{self, NonNull};
use std::path::Path;

use svlang_sdk_sys as sys;

use crate::arrow::ArrowEntityTable;
use crate::error::{path_to_cstring, to_cstring, OwnedCString, OwnedError, Result, SdkError};

/// Inspects an immutable `.svdb` snapshot file and returns its JSON summary.
pub fn inspect_svdb_json(path: impl AsRef<Path>) -> Result<String> {
    let c_path = path_to_cstring("file_path", path.as_ref())?;
    let mut raw_json: *mut c_char = ptr::null_mut();
    let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

    // SAFETY: `c_path` is a live NUL-terminated string; out-pointers are valid and non-aliasing.
    let st = unsafe { sys::svsdk_svdb_inspect_json(c_path.as_ptr(), &mut raw_json, &mut raw_err) };
    let json_guard = OwnedCString(raw_json);
    if st != sys::SVSDK_OK {
        return Err(SdkError::take_raw(st, raw_err));
    }
    let _err_guard = OwnedError(raw_err);
    Ok(json_guard.into_string())
}

/// Owning handle over a multi-domain design graph (`svsdk_graph_t`).
pub struct Graph {
    /// Owned non-null pointer to the underlying C ABI design graph.
    raw: NonNull<sys::svsdk_graph_t>,
}

impl fmt::Debug for Graph {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Graph").field("entity_count", &self.entity_count()).finish()
    }
}

impl Graph {
    /// Constructs a [`Graph`] taking ownership of a freshly created non-null C handle.
    pub(crate) fn from_non_null(raw: NonNull<sys::svsdk_graph_t>) -> Self {
        Self { raw }
    }

    /// Loads a previously persisted `.svdb` snapshot into a new [`Graph`].
    pub fn load_svdb(file_path: impl AsRef<Path>) -> Result<Self> {
        let c_path = path_to_cstring("file_path", file_path.as_ref())?;
        let mut raw_graph: *mut sys::svsdk_graph_t = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `c_path` is NUL-terminated; out-pointers are valid and non-aliasing.
        let st = unsafe { sys::svsdk_graph_load_svdb(c_path.as_ptr(), &mut raw_graph, &mut raw_err) };
        if st != sys::SVSDK_OK {
            if !raw_graph.is_null() {
                // SAFETY: Defensive cleanup.
                unsafe { sys::svsdk_graph_destroy(raw_graph) };
            }
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        let raw = NonNull::new(raw_graph)
            .ok_or_else(|| SdkError::Internal("svsdk_graph_load_svdb succeeded with null graph".to_owned()))?;
        Ok(Self { raw })
    }

    /// Returns the total number of entities in the design graph.
    pub fn entity_count(&self) -> usize {
        // SAFETY: `self.raw` is a valid live `svsdk_graph_t`.
        unsafe { sys::svsdk_graph_entity_count(self.raw.as_ptr()) }
    }

    /// Looks up an entity ID by canonical hierarchical path (e.g. `"/top/u_a"`).
    ///
    /// Returns `Ok(None)` if no entity exists at `canonical_path`, or `Err(SdkError::InvalidArg(_))`
    /// if `canonical_path` contains an interior NUL byte.
    pub fn find_entity(&self, canonical_path: &str) -> Result<Option<u32>> {
        graph_find_entity_raw(self.raw.as_ptr(), canonical_path)
    }

    /// Exports bounded entity metadata as JSON.
    pub fn export_entities_json(&self, max_entities: usize, budget_bytes: usize) -> Result<String> {
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; out-pointers are valid and non-aliasing.
        let st = unsafe {
            sys::svsdk_graph_export_entities_json(
                self.raw.as_ptr(),
                max_entities,
                budget_bytes,
                &mut raw_json,
                &mut raw_err,
            )
        };
        let json_guard = OwnedCString(raw_json);
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(json_guard.into_string())
    }

    /// Computes a bounded combinational/structural fan-in cone for `entity_id` as JSON.
    pub fn fanin_cone_json(
        &self,
        entity_id: u32,
        max_depth: u32,
        max_nodes: usize,
        budget_bytes: usize,
    ) -> Result<String> {
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; out-pointers are valid and non-aliasing.
        let st = unsafe {
            sys::svsdk_graph_fanin_cone_json(
                self.raw.as_ptr(),
                entity_id,
                max_depth,
                max_nodes,
                budget_bytes,
                &mut raw_json,
                &mut raw_err,
            )
        };
        let json_guard = OwnedCString(raw_json);
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(json_guard.into_string())
    }

    /// Explains the winning overlay value and shadowed provenance layers for `(entity_id, schema, prop)`.
    pub fn explain_overlay_json(&self, entity_id: u32, schema: &str, prop: &str) -> Result<String> {
        graph_explain_overlay_raw(self.raw.as_ptr(), entity_id, schema, prop)
    }

    /// Applies a string overlay opinion to `entity_id` under `layer_name`.
    pub fn apply_overlay_str(
        &mut self,
        entity_id: u32,
        layer_name: &str,
        schema: &str,
        prop: &str,
        value: &str,
    ) -> Result<()> {
        graph_apply_overlay_raw(self.raw.as_ptr(), entity_id, layer_name, schema, prop, value)
    }

    /// Exports detected UPF power-domain crossings and isolation status as JSON.
    pub fn power_crossings_json(&self) -> Result<String> {
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; out-pointers are valid and non-aliasing.
        let st = unsafe { sys::svsdk_graph_power_crossings_json(self.raw.as_ptr(), &mut raw_json, &mut raw_err) };
        let json_guard = OwnedCString(raw_json);
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(json_guard.into_string())
    }

    /// Parses IEEE 1801 UPF power intent text and applies it as an overlay onto this graph.
    pub fn load_upf(&mut self, upf_text: &str) -> Result<()> {
        let c_text = to_cstring("upf_text", upf_text)?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`) and `c_text` is NUL-terminated.
        let st = unsafe { sys::svsdk_graph_load_upf(self.raw.as_ptr(), c_text.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Parses CPF power intent text and applies it as an overlay onto this graph.
    pub fn load_cpf(&mut self, cpf_text: &str) -> Result<()> {
        let c_text = to_cstring("cpf_text", cpf_text)?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`) and `c_text` is NUL-terminated.
        let st = unsafe { sys::svsdk_graph_load_cpf(self.raw.as_ptr(), c_text.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Parses SDC timing constraint text and applies it under an optional `mode_name`.
    pub fn load_sdc(&mut self, sdc_text: &str, mode_name: Option<&str>) -> Result<()> {
        let c_text = to_cstring("sdc_text", sdc_text)?;
        let c_mode = match mode_name {
            Some(m) => Some(to_cstring("mode_name", m)?),
            None => None,
        };
        let mode_ptr = c_mode.as_ref().map_or(ptr::null(), |c| c.as_ptr());
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`); `c_text` and `c_mode` outlive the call.
        let st = unsafe { sys::svsdk_graph_load_sdc(self.raw.as_ptr(), c_text.as_ptr(), mode_ptr, &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Parses SystemRDL 2.0 register description text and ingests it into this graph.
    pub fn load_rdl(&mut self, rdl_text: &str) -> Result<()> {
        let c_text = to_cstring("rdl_text", rdl_text)?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`) and `c_text` is NUL-terminated.
        let st = unsafe { sys::svsdk_graph_load_rdl(self.raw.as_ptr(), c_text.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Parses IEEE 1685 IP-XACT XML register description text and ingests it into this graph.
    pub fn load_ipxact(&mut self, xml_text: &str) -> Result<()> {
        let c_text = to_cstring("xml_text", xml_text)?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`) and `c_text` is NUL-terminated.
        let st = unsafe { sys::svsdk_graph_load_ipxact(self.raw.as_ptr(), c_text.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Runs unified multi-domain validation across RTL, UPF/CPF, SDC, and RDL/IP-XACT and returns JSON.
    pub fn validate_multi_domain_json(&self) -> Result<String> {
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; out-pointers are valid and non-aliasing.
        let st = unsafe { sys::svsdk_graph_validate_multi_domain_json(self.raw.as_ptr(), &mut raw_json, &mut raw_err) };
        let json_guard = OwnedCString(raw_json);
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(json_guard.into_string())
    }

    /// Exports the entity table as a zero-copy Apache Arrow C Data Interface [`ArrowEntityTable`].
    pub fn export_entities_arrow(&self) -> Result<ArrowEntityTable> {
        let mut schema = MaybeUninit::<sys::ArrowSchema>::zeroed();
        let mut array = MaybeUninit::<sys::ArrowArray>::zeroed();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `schema` and `array` are zero-initialized writable pointers that do not alias.
        let st = unsafe {
            sys::svsdk_graph_export_entities_arrow(
                self.raw.as_ptr(),
                schema.as_mut_ptr(),
                array.as_mut_ptr(),
                &mut raw_err,
            )
        };

        // SAFETY: Both structs were zero-initialized before the FFI call and only written with
        // valid C ABI representations.
        let table = ArrowEntityTable::from_parts(unsafe { schema.assume_init() }, unsafe { array.assume_init() });

        if st != sys::SVSDK_OK {
            // `table` drops here, safely invoking `release` if the producer partially populated it.
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(table)
    }

    /// Persists the design graph to an immutable `.svdb` file on disk.
    pub fn save_svdb(&self, file_path: impl AsRef<Path>) -> Result<()> {
        let c_path = path_to_cstring("file_path", file_path.as_ref())?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; `c_path` outlives the call.
        let st = unsafe { sys::svsdk_graph_save_svdb(self.raw.as_ptr(), c_path.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Returns the raw const C handle pointer.
    pub fn as_ptr(&self) -> *const sys::svsdk_graph_t {
        self.raw.as_ptr()
    }

    /// Returns the raw mutable C handle pointer.
    pub fn as_mut_ptr(&mut self) -> *mut sys::svsdk_graph_t {
        self.raw.as_ptr()
    }
}

impl Drop for Graph {
    fn drop(&mut self) {
        // SAFETY: `self.raw` is uniquely owned by `self` and destroyed exactly once.
        unsafe { sys::svsdk_graph_destroy(self.raw.as_ptr()) };
    }
}

/// Non-owning mutable view over a borrowed `svsdk_graph_t*` inside a plugin pass callback.
///
/// Unlike [`Graph`], `GraphView` does **not** call `svsdk_graph_destroy` on drop, preventing
/// double-free or use-after-free when writing custom `extern "C"` plugin passes.
pub struct GraphView<'a> {
    /// Borrowed non-null pointer to the graph owned by the pass caller.
    raw: NonNull<sys::svsdk_graph_t>,
    /// Lifetime marker tying the borrow to `'a`.
    _lifetime: PhantomData<&'a mut sys::svsdk_graph_t>,
}

impl<'a> GraphView<'a> {
    /// Wraps a borrowed `svsdk_graph_t*` passed into a C plugin `on_pass` callback.
    ///
    /// Returns `None` if `raw` is null.
    ///
    /// # Safety
    /// `raw` must either be null or point to a valid `svsdk_graph_t` exclusively borrowed for
    /// at least the lifetime `'a` (e.g. the stack view passed by `svsdk_registry_run_passes`).
    pub unsafe fn from_raw(raw: *mut sys::svsdk_graph_t) -> Option<Self> {
        NonNull::new(raw).map(|nn| Self { raw: nn, _lifetime: PhantomData })
    }

    /// Returns the total number of entities in the graph.
    pub fn entity_count(&self) -> usize {
        // SAFETY: `self.raw` is valid for `'a`.
        unsafe { sys::svsdk_graph_entity_count(self.raw.as_ptr()) }
    }

    /// Looks up an entity ID by canonical path.
    pub fn find_entity(&self, canonical_path: &str) -> Result<Option<u32>> {
        graph_find_entity_raw(self.raw.as_ptr(), canonical_path)
    }

    /// Explains an overlay property on `entity_id`.
    pub fn explain_overlay_json(&self, entity_id: u32, schema: &str, prop: &str) -> Result<String> {
        graph_explain_overlay_raw(self.raw.as_ptr(), entity_id, schema, prop)
    }

    /// Applies a string overlay opinion to `entity_id`.
    pub fn apply_overlay_str(
        &mut self,
        entity_id: u32,
        layer_name: &str,
        schema: &str,
        prop: &str,
        value: &str,
    ) -> Result<()> {
        graph_apply_overlay_raw(self.raw.as_ptr(), entity_id, layer_name, schema, prop, value)
    }

    /// Returns the underlying raw pointer.
    pub fn as_mut_ptr(&mut self) -> *mut sys::svsdk_graph_t {
        self.raw.as_ptr()
    }
}

/// Shared raw FFI helper for `svsdk_graph_find_entity`.
fn graph_find_entity_raw(graph: *const sys::svsdk_graph_t, canonical_path: &str) -> Result<Option<u32>> {
    let c_path = to_cstring("canonical_path", canonical_path)?;
    let mut entity_id = 0u32;

    // SAFETY: `graph` is valid, `c_path` is NUL-terminated, and `entity_id` is initialized.
    let st = unsafe { sys::svsdk_graph_find_entity(graph, c_path.as_ptr(), &mut entity_id) };
    match st {
        sys::SVSDK_OK => Ok(Some(entity_id)),
        sys::SVSDK_ERR_NOT_FOUND => Ok(None),
        other => Err(SdkError::from_code(other, format!("svsdk_graph_find_entity failed for '{canonical_path}'"))),
    }
}

/// Shared raw FFI helper for `svsdk_graph_explain_overlay_json`.
fn graph_explain_overlay_raw(
    graph: *const sys::svsdk_graph_t,
    entity_id: u32,
    schema: &str,
    prop: &str,
) -> Result<String> {
    let c_schema = to_cstring("schema", schema)?;
    let c_prop = to_cstring("prop", prop)?;
    let mut raw_json: *mut c_char = ptr::null_mut();
    let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

    // SAFETY: `graph` is valid; `c_schema` and `c_prop` outlive the call.
    let st = unsafe {
        sys::svsdk_graph_explain_overlay_json(
            graph,
            entity_id,
            c_schema.as_ptr(),
            c_prop.as_ptr(),
            &mut raw_json,
            &mut raw_err,
        )
    };
    let json_guard = OwnedCString(raw_json);
    if st != sys::SVSDK_OK {
        return Err(SdkError::take_raw(st, raw_err));
    }
    let _err_guard = OwnedError(raw_err);
    Ok(json_guard.into_string())
}

/// Shared raw FFI helper for `svsdk_graph_apply_overlay_str`.
fn graph_apply_overlay_raw(
    graph: *mut sys::svsdk_graph_t,
    entity_id: u32,
    layer_name: &str,
    schema: &str,
    prop: &str,
    value: &str,
) -> Result<()> {
    let c_layer = to_cstring("layer_name", layer_name)?;
    let c_schema = to_cstring("schema", schema)?;
    let c_prop = to_cstring("prop", prop)?;
    let c_value = to_cstring("value", value)?;
    let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

    // SAFETY: `graph` is exclusively borrowed; all `CString` bindings outlive the call.
    let st = unsafe {
        sys::svsdk_graph_apply_overlay_str(
            graph,
            entity_id,
            c_layer.as_ptr(),
            c_schema.as_ptr(),
            c_prop.as_ptr(),
            c_value.as_ptr(),
            &mut raw_err,
        )
    };
    if st != sys::SVSDK_OK {
        return Err(SdkError::take_raw(st, raw_err));
    }
    let _err_guard = OwnedError(raw_err);
    Ok(())
}
