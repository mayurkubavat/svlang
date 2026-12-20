//! Incremental VFS analysis [`Host`], cancellable [`Snapshot`], file
//! [`Durability`], and [`analysis_flags`] for `svlang-sdk`.
//!
//! A [`Host`] manages virtual file contents, include directories, preprocessor
//! defines, and `-f`/`-F` filelists. Calling [`Host::take_snapshot`] captures
//! an immutable [`Snapshot`] at the current revision; any subsequent mutating
//! host call cooperatively cancels prior snapshots (`SdkError::Cancelled`).

use core::ffi::c_char;
use core::fmt;
use core::ptr::{self, NonNull};
use std::path::Path;

use svlang_sdk_sys as sys;

use crate::error::{path_to_cstring, to_cstring, OwnedCString, OwnedError, Result, SdkError};
use crate::graph::Graph;

/// File durability hint mirroring `svsdk_durability_t`.
#[derive(Debug, Copy, Clone, Eq, PartialEq, Hash, Default)]
#[repr(u8)]
pub enum Durability {
    /// Frequently edited user RTL / working files (`SVSDK_DURABILITY_LOW`).
    #[default]
    Low = sys::SVSDK_DURABILITY_LOW,
    /// Moderately stable project files (`SVSDK_DURABILITY_MEDIUM`).
    Medium = sys::SVSDK_DURABILITY_MEDIUM,
    /// Rarely changing IP / library / UPF constraint files (`SVSDK_DURABILITY_HIGH`).
    High = sys::SVSDK_DURABILITY_HIGH,
}

impl Durability {
    /// Returns the raw C ABI durability tag.
    pub const fn as_raw(self) -> sys::svsdk_durability_t {
        self as sys::svsdk_durability_t
    }
}

/// IEEE 1800-2023 static analysis pass bitmask constants mirroring `enum svsdk_analysis_flag`.
pub mod analysis_flags {
    use svlang_sdk_sys as sys;

    /// Enable all IEEE 1800-2023 static analysis passes (`SVSDK_ANALYSIS_ALL`).
    pub const ALL: u32 = sys::SVSDK_ANALYSIS_ALL;
    /// Enable bit-level multi-driver and driver conflict tracking (`SVSDK_ANALYSIS_DRIVER_TRACKING`).
    pub const DRIVER_TRACKING: u32 = sys::SVSDK_ANALYSIS_DRIVER_TRACKING;
    /// Enable unintended latch and combinational dataflow analysis (`SVSDK_ANALYSIS_LATCH_AND_DATAFLOW`).
    pub const LATCH_AND_DATAFLOW: u32 = sys::SVSDK_ANALYSIS_LATCH_AND_DATAFLOW;
    /// Enable `unique`/`unique0`/`priority` case and decision checks (`SVSDK_ANALYSIS_CASE_DECISION`).
    pub const CASE_DECISION: u32 = sys::SVSDK_ANALYSIS_CASE_DECISION;
    /// Enable assertion and comparison semantic checks (`SVSDK_ANALYSIS_ASSERTION_AND_COMPARE`).
    pub const ASSERTION_AND_COMPARE: u32 = sys::SVSDK_ANALYSIS_ASSERTION_AND_COMPARE;
    /// Enable 4-state `X`/`Z` case item coverage checks (`SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE`).
    pub const FOUR_STATE_CASE_COVERAGE: u32 = sys::SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE;
    /// Permit `initial` block assignments to coexist with sequential drivers (`SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY`).
    pub const ALLOW_INITIAL_OVERLAY: u32 = sys::SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY;
}

/// Owning handle over an incremental VFS analysis host (`svsdk_host_t`).
pub struct Host {
    /// Owned non-null pointer to the underlying C ABI host instance.
    raw: NonNull<sys::svsdk_host_t>,
}

impl fmt::Debug for Host {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Host").field("revision", &self.revision()).finish()
    }
}

impl Host {
    /// Creates a new empty incremental analysis host.
    pub fn new() -> Result<Self> {
        // SAFETY: `svsdk_host_create` takes no arguments and returns a newly allocated handle or null.
        let raw = unsafe { sys::svsdk_host_create() };
        let raw = NonNull::new(raw).ok_or_else(|| SdkError::Internal("svsdk_host_create returned null".to_owned()))?;
        Ok(Self { raw })
    }

    /// Inserts or updates a file in the host's virtual file system, bumping revision
    /// and cancelling any previously taken snapshots.
    pub fn set_file(&mut self, path: &str, content: &str, durability: Durability) -> Result<()> {
        self.set_file_bytes(path, content.as_bytes(), durability)
    }

    /// Inserts or updates a raw byte buffer in the host's virtual file system.
    pub fn set_file_bytes(&mut self, path: &str, content: &[u8], durability: Durability) -> Result<()> {
        let c_path = to_cstring("path", path)?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`), `c_path` is NUL-terminated,
        // and `content` is read for exactly `content.len()` bytes (and never dereferenced when empty).
        let st = unsafe {
            sys::svsdk_host_set_file(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                content.as_ptr().cast::<c_char>(),
                content.len(),
                durability.as_raw(),
                &mut raw_err,
            )
        };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Removes a file from the host's virtual file system, bumping revision.
    pub fn remove_file(&mut self, path: &str) -> Result<()> {
        let c_path = to_cstring("path", path)?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`) and `c_path` is NUL-terminated.
        let st = unsafe { sys::svsdk_host_remove_file(self.raw.as_ptr(), c_path.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Adds an include search directory to the host compilation context.
    pub fn add_include_dir(&mut self, dir_path: impl AsRef<Path>) -> Result<()> {
        let c_dir = path_to_cstring("dir_path", dir_path.as_ref())?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`) and `c_dir` is NUL-terminated.
        let st = unsafe { sys::svsdk_host_add_include_dir(self.raw.as_ptr(), c_dir.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Defines a preprocessor macro `name` with an optional `value`.
    pub fn add_define(&mut self, name: &str, value: Option<&str>) -> Result<()> {
        let c_name = to_cstring("name", name)?;
        let c_val = match value {
            Some(v) => Some(to_cstring("value", v)?),
            None => None,
        };
        let val_ptr = c_val.as_ref().map_or(ptr::null(), |c| c.as_ptr());
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`); `c_name` and `c_val` outlive the call.
        let st = unsafe { sys::svsdk_host_add_define(self.raw.as_ptr(), c_name.as_ptr(), val_ptr, &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Ingests a `-f` / `-F` filelist (source files, `+incdir+`, `+define+`) into the host.
    pub fn load_filelist(&mut self, filelist_path: impl AsRef<Path>, relative_to_filelist: bool) -> Result<()> {
        let c_path = path_to_cstring("filelist_path", filelist_path.as_ref())?;
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`) and `c_path` is NUL-terminated.
        let st = unsafe {
            sys::svsdk_host_load_filelist(self.raw.as_ptr(), c_path.as_ptr(), relative_to_filelist, &mut raw_err)
        };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Returns the host's monotonically increasing revision counter.
    pub fn revision(&self) -> u64 {
        // SAFETY: `self.raw` is a valid live `svsdk_host_t`.
        unsafe { sys::svsdk_host_revision(self.raw.as_ptr()) }
    }

    /// Captures an immutable, cooperatively cancellable [`Snapshot`] of the current revision.
    pub fn take_snapshot(&self) -> Result<Snapshot> {
        let mut raw_snap: *mut sys::svsdk_snapshot_t = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; out-pointers are valid and non-aliasing.
        let st = unsafe { sys::svsdk_host_snapshot_take(self.raw.as_ptr(), &mut raw_snap, &mut raw_err) };
        if st != sys::SVSDK_OK {
            if !raw_snap.is_null() {
                // SAFETY: Defensive cleanup if C returned a handle alongside an error.
                unsafe { sys::svsdk_snapshot_destroy(raw_snap) };
            }
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        let raw = NonNull::new(raw_snap)
            .ok_or_else(|| SdkError::Internal("svsdk_host_snapshot_take succeeded with null snapshot".to_owned()))?;
        Ok(Snapshot { raw })
    }

    /// Returns the raw const C handle pointer.
    pub fn as_ptr(&self) -> *const sys::svsdk_host_t {
        self.raw.as_ptr()
    }

    /// Returns the raw mutable C handle pointer.
    pub fn as_mut_ptr(&mut self) -> *mut sys::svsdk_host_t {
        self.raw.as_ptr()
    }
}

impl Drop for Host {
    fn drop(&mut self) {
        // SAFETY: `self.raw` is uniquely owned by `self` and destroyed exactly once.
        unsafe { sys::svsdk_host_destroy(self.raw.as_ptr()) };
    }
}

/// Owning handle over an immutable, cancellable analysis snapshot (`svsdk_snapshot_t`).
pub struct Snapshot {
    /// Owned non-null pointer to the underlying C ABI snapshot instance.
    raw: NonNull<sys::svsdk_snapshot_t>,
}

impl fmt::Debug for Snapshot {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Snapshot").field("revision", &self.revision()).field("cancelled", &self.is_cancelled()).finish()
    }
}

impl Snapshot {
    /// Returns the host revision captured by this snapshot.
    pub fn revision(&self) -> u64 {
        // SAFETY: `self.raw` is a valid live `svsdk_snapshot_t`.
        unsafe { sys::svsdk_snapshot_revision(self.raw.as_ptr()) }
    }

    /// Returns `true` if a subsequent host write has superseded/cancelled this snapshot.
    pub fn is_cancelled(&self) -> bool {
        // SAFETY: `self.raw` is a valid live `svsdk_snapshot_t`.
        unsafe { sys::svsdk_snapshot_is_cancelled(self.raw.as_ptr()) }
    }

    /// Elaborates SV, RTL netlist, UPF power intent, and SystemC (`.sc.h`) files in the snapshot
    /// into a unified multi-domain [`Graph`].
    pub fn build_graph(&self, top_module: Option<&str>) -> Result<Graph> {
        let top_c = match top_module {
            Some(name) => Some(to_cstring("top_module", name)?),
            None => None,
        };
        let top_ptr = top_c.as_ref().map_or(ptr::null(), |c| c.as_ptr());

        let mut raw_graph: *mut sys::svsdk_graph_t = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; `top_c` outlives the call; out-pointers do not alias.
        let st = unsafe { sys::svsdk_snapshot_build_graph(self.raw.as_ptr(), top_ptr, &mut raw_graph, &mut raw_err) };
        if st != sys::SVSDK_OK {
            if !raw_graph.is_null() {
                // SAFETY: Defensive cleanup if C populated handle on error.
                unsafe { sys::svsdk_graph_destroy(raw_graph) };
            }
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        let raw = NonNull::new(raw_graph)
            .ok_or_else(|| SdkError::Internal("svsdk_snapshot_build_graph succeeded with null graph".to_owned()))?;
        Ok(Graph::from_non_null(raw))
    }

    /// Runs the static linter on a VFS file in this snapshot and returns findings as JSON.
    pub fn lint_file_json(&self, path: &str) -> Result<String> {
        let c_path = to_cstring("path", path)?;
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; `c_path` outlives the call; out-pointers do not alias.
        let st = unsafe {
            sys::svsdk_snapshot_lint_file_json(self.raw.as_ptr(), c_path.as_ptr(), &mut raw_json, &mut raw_err)
        };
        let json_guard = OwnedCString(raw_json);
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(json_guard.into_string())
    }

    /// Runs IEEE 1800-2023 static analysis on this snapshot and returns findings as JSON.
    pub fn run_analysis_json(
        &self,
        top_module: Option<&str>,
        analysis_flags: u32,
        worker_count: u32,
    ) -> Result<String> {
        let top_c = match top_module {
            Some(name) => Some(to_cstring("top_module", name)?),
            None => None,
        };
        let top_ptr = top_c.as_ref().map_or(ptr::null(), |c| c.as_ptr());
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; `top_c` outlives the call; out-pointers do not alias.
        let st = unsafe {
            sys::svsdk_snapshot_run_analysis_json(
                self.raw.as_ptr(),
                top_ptr,
                analysis_flags,
                worker_count,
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

    /// Returns the raw const C handle pointer.
    pub fn as_ptr(&self) -> *const sys::svsdk_snapshot_t {
        self.raw.as_ptr()
    }
}

impl Drop for Snapshot {
    fn drop(&mut self) {
        // SAFETY: `self.raw` is uniquely owned by `self` and destroyed exactly once.
        unsafe { sys::svsdk_snapshot_destroy(self.raw.as_ptr()) };
    }
}
