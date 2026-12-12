//! Safe, zero-dependency Rust bindings over the frozen `svlang-sdk` C11 ABI v1.2.
//!
//! Covers:
//! - Incremental VFS [`Host`] (with include dirs, defines, and `-f`/`-F` filelist ingestion) and immutable cancellable [`Snapshot`]s
//! - IEEE 1800-2023 static analysis ([`Snapshot::run_analysis_json`], [`analysis_flags`])
//! - Multi-domain [`Graph`] (SystemVerilog + RTL netlist + IEEE 1801 UPF/CPF + SDC + SystemRDL 2.0 / IEEE 1685 IP-XACT + IEEE 1666 SystemC)
//! - Overlays, fan-in cones, power crossings, unified multi-domain validation, and `.svdb` snapshot persistence
//! - Static linting and macro-aware transactional [`AtomicChange`]
//! - Microkernel plugin [`Registry`] with C11 ABI v1 [`PluginDescriptor`] and safe Rust pass registration
//! - Zero-copy Apache Arrow C Data Interface [`ArrowEntityTable`] with safe readback and [`ArrowEntityTable::into_raw`]

use core::ffi::{c_char, c_void, CStr};
use core::fmt;
use core::marker::PhantomData;
use core::mem::{self, size_of, MaybeUninit};
use core::ptr::{self, NonNull};
use std::ffi::CString;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::Path;

pub use svlang_sdk_sys as sys;

/// Convenience `Result` alias parameterized with [`SdkError`].
pub type Result<T> = std::result::Result<T, SdkError>;

/// Returns the runtime `(major, minor)` version of the linked `libsvlang_sdk_c` C ABI.
pub fn abi_version() -> (u32, u32) {
    let mut major = 0u32;
    let mut minor = 0u32;
    // SAFETY: `major` and `minor` are valid, initialized, non-overlapping stack pointers.
    unsafe { sys::svsdk_abi_version(&mut major, &mut minor) };
    (major, minor)
}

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

/// Plugin capability bitmask constants mirroring `enum svsdk_plugin_capability`.
pub mod capabilities {
    use svlang_sdk_sys as sys;

    pub const NONE: u32 = sys::SVSDK_CAP_NONE;
    pub const FRONTEND: u32 = sys::SVSDK_CAP_FRONTEND;
    pub const OVERLAY_SCHEMA: u32 = sys::SVSDK_CAP_OVERLAY_SCHEMA;
    pub const PASS: u32 = sys::SVSDK_CAP_PASS;
    pub const BACKEND: u32 = sys::SVSDK_CAP_BACKEND;
    pub const SIDECAR: u32 = sys::SVSDK_CAP_SIDECAR;
    pub const PROJECTION: u32 = sys::SVSDK_CAP_PROJECTION;
}

/// IEEE 1800-2023 static analysis pass bitmask constants mirroring `enum svsdk_analysis_flag`.
pub mod analysis_flags {
    use svlang_sdk_sys as sys;

    pub const ALL: u32 = sys::SVSDK_ANALYSIS_ALL;
    pub const DRIVER_TRACKING: u32 = sys::SVSDK_ANALYSIS_DRIVER_TRACKING;
    pub const LATCH_AND_DATAFLOW: u32 = sys::SVSDK_ANALYSIS_LATCH_AND_DATAFLOW;
    pub const CASE_DECISION: u32 = sys::SVSDK_ANALYSIS_CASE_DECISION;
    pub const ASSERTION_AND_COMPARE: u32 = sys::SVSDK_ANALYSIS_ASSERTION_AND_COMPARE;
    pub const FOUR_STATE_CASE_COVERAGE: u32 = sys::SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE;
    pub const ALLOW_INITIAL_OVERLAY: u32 = sys::SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY;
}

/// Structured error returned by all fallible `svlang-sdk` operations.
#[derive(Debug, Clone, Eq, PartialEq)]
pub enum SdkError {
    /// Invalid argument (including interior NUL bytes or non-UTF-8 paths).
    InvalidArg(String),
    /// Operation cooperatively cancelled (e.g. snapshot superseded by a host write).
    Cancelled(String),
    /// Syntax or preprocessing error (`SVSDK_ERR_PARSE`).
    Parse(String),
    /// Semantic / elaboration error (`SVSDK_ERR_ELAB`).
    Elab(String),
    /// Requested file, entity, or resource was not found (`SVSDK_ERR_NOT_FOUND`).
    NotFound(String),
    /// Transactional edit conflict or safety rejection (`SVSDK_ERR_CONFLICT`).
    Conflict(String),
    /// Internal runtime or allocation failure (`SVSDK_ERR_INTERNAL`).
    Internal(String),
    /// Forward-compatible fallback for unrecognized status codes.
    Unknown { code: sys::svsdk_status_t, message: String },
}

impl SdkError {
    /// Returns the underlying C ABI status code (`SVSDK_ERR_*`).
    pub const fn code(&self) -> sys::svsdk_status_t {
        match self {
            Self::InvalidArg(_) => sys::SVSDK_ERR_INVALID_ARG,
            Self::Cancelled(_) => sys::SVSDK_ERR_CANCELLED,
            Self::Parse(_) => sys::SVSDK_ERR_PARSE,
            Self::Elab(_) => sys::SVSDK_ERR_ELAB,
            Self::NotFound(_) => sys::SVSDK_ERR_NOT_FOUND,
            Self::Conflict(_) => sys::SVSDK_ERR_CONFLICT,
            Self::Internal(_) => sys::SVSDK_ERR_INTERNAL,
            Self::Unknown { code, .. } => *code,
        }
    }

    /// Returns the human-readable diagnostic message.
    pub fn message(&self) -> &str {
        match self {
            Self::InvalidArg(m)
            | Self::Cancelled(m)
            | Self::Parse(m)
            | Self::Elab(m)
            | Self::NotFound(m)
            | Self::Conflict(m)
            | Self::Internal(m)
            | Self::Unknown { message: m, .. } => m,
        }
    }

    /// Returns `true` if this error represents cooperative cancellation (`SVSDK_ERR_CANCELLED`).
    pub const fn is_cancelled(&self) -> bool {
        matches!(self, Self::Cancelled(_))
    }

    fn from_code(code: sys::svsdk_status_t, message: String) -> Self {
        match code {
            sys::SVSDK_ERR_INVALID_ARG => Self::InvalidArg(message),
            sys::SVSDK_ERR_CANCELLED => Self::Cancelled(message),
            sys::SVSDK_ERR_PARSE => Self::Parse(message),
            sys::SVSDK_ERR_ELAB => Self::Elab(message),
            sys::SVSDK_ERR_NOT_FOUND => Self::NotFound(message),
            sys::SVSDK_ERR_CONFLICT => Self::Conflict(message),
            sys::SVSDK_ERR_INTERNAL => Self::Internal(message),
            other => Self::Unknown { code: other, message },
        }
    }

    fn take_raw(fallback_status: sys::svsdk_status_t, raw_err: *mut sys::svsdk_error_t) -> Self {
        let guard = OwnedError(raw_err);
        if guard.0.is_null() {
            return Self::from_code(fallback_status, String::new());
        }
        // SAFETY: `guard.0` is a valid non-null `svsdk_error_t*` owned by `guard`.
        let code = unsafe { sys::svsdk_error_code(guard.0) };
        // SAFETY: `svsdk_error_message` returns a valid NUL-terminated borrowed C string
        // valid while `guard.0` remains alive.
        let msg_ptr = unsafe { sys::svsdk_error_message(guard.0) };
        let message = if msg_ptr.is_null() {
            String::new()
        } else {
            // SAFETY: `msg_ptr` is non-null and NUL-terminated per C ABI contract.
            unsafe { CStr::from_ptr(msg_ptr) }.to_string_lossy().into_owned()
        };
        let effective_code = if code == sys::SVSDK_OK { fallback_status } else { code };
        Self::from_code(effective_code, message)
    }
}

impl fmt::Display for SdkError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let label = match self {
            Self::InvalidArg(_) => "invalid argument",
            Self::Cancelled(_) => "cancelled",
            Self::Parse(_) => "parse error",
            Self::Elab(_) => "elaboration error",
            Self::NotFound(_) => "not found",
            Self::Conflict(_) => "conflict",
            Self::Internal(_) => "internal error",
            Self::Unknown { .. } => "unknown error",
        };
        let msg = self.message();
        if msg.is_empty() {
            write!(f, "svlang-sdk {label} (code {})", self.code())
        } else {
            write!(f, "svlang-sdk {label} (code {}): {msg}", self.code())
        }
    }
}

impl std::error::Error for SdkError {}

/// RAII guard guaranteeing `svsdk_error_destroy` runs on all return paths.
struct OwnedError(*mut sys::svsdk_error_t);

impl Drop for OwnedError {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` was allocated by `libsvlang_sdk_c` and has not been freed.
            unsafe { sys::svsdk_error_destroy(self.0) };
        }
    }
}

/// RAII guard guaranteeing `svsdk_string_destroy` runs on all return paths.
struct OwnedCString(*mut c_char);

impl OwnedCString {
    fn into_string(self) -> String {
        if self.0.is_null() {
            return String::new();
        }
        // SAFETY: `self.0` is a valid, NUL-terminated heap string from `libsvlang_sdk_c`.
        unsafe { CStr::from_ptr(self.0) }.to_string_lossy().into_owned()
    }
}

impl Drop for OwnedCString {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` was allocated by `libsvlang_sdk_c` and has not been freed.
            unsafe { sys::svsdk_string_destroy(self.0) };
        }
    }
}

fn to_cstring(field: &str, value: &str) -> Result<CString> {
    CString::new(value).map_err(|_| SdkError::InvalidArg(format!("{field} contains an interior NUL byte")))
}

fn path_to_cstring(field: &str, path: &Path) -> Result<CString> {
    let s = path.to_str().ok_or_else(|| SdkError::InvalidArg(format!("{field} is not valid UTF-8")))?;
    to_cstring(field, s)
}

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

// =============================================================================
// Host & Snapshot
// =============================================================================

/// Owning handle over an incremental VFS analysis host (`svsdk_host_t`).
pub struct Host {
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
        Ok(Graph { raw })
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

// =============================================================================
// Design Graph & Borrowed Plugin GraphView
// =============================================================================

/// Owning handle over a multi-domain design graph (`svsdk_graph_t`).
pub struct Graph {
    raw: NonNull<sys::svsdk_graph_t>,
}

impl fmt::Debug for Graph {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Graph").field("entity_count", &self.entity_count()).finish()
    }
}

impl Graph {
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
        let st =
            unsafe { sys::svsdk_graph_validate_multi_domain_json(self.raw.as_ptr(), &mut raw_json, &mut raw_err) };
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
        let table = ArrowEntityTable { schema: unsafe { schema.assume_init() }, array: unsafe { array.assume_init() } };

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
    raw: NonNull<sys::svsdk_graph_t>,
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

// =============================================================================
// Zero-Copy Apache Arrow C Data Interface Table
// =============================================================================

/// Borrowed row view from an [`ArrowEntityTable`].
#[derive(Debug, Copy, Clone, Eq, PartialEq)]
pub struct ArrowEntityRow<'a> {
    pub entity_id: u32,
    pub parent_id: u32,
    pub kind: &'a str,
    pub name: &'a str,
    pub path: &'a str,
    pub width: u32,
}

/// Owning wrapper over an Apache Arrow C Data Interface entity `StructArray`.
///
/// Provides safe zero-copy readback of columns/rows AND [`ArrowEntityTable::into_raw`] for
/// zero-copy ownership transfer into `arrow-rs` (`arrow::ffi::from_ffi`). When dropped without
/// calling `into_raw`, invokes `array.release` then `schema.release` deterministically.
pub struct ArrowEntityTable {
    schema: sys::ArrowSchema,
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

// =============================================================================
// Macro-Aware Transactional AtomicChange
// =============================================================================

/// Owning handle over a macro-aware transactional edit set (`svsdk_change_t`).
pub struct AtomicChange {
    raw: NonNull<sys::svsdk_change_t>,
}

impl fmt::Debug for AtomicChange {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("AtomicChange").finish_non_exhaustive()
    }
}

impl AtomicChange {
    /// Creates a new transactional change with the given descriptive `title`.
    pub fn new(title: &str) -> Result<Self> {
        let c_title = to_cstring("title", title)?;
        // SAFETY: `c_title` is a live NUL-terminated string.
        let raw = unsafe { sys::svsdk_change_create(c_title.as_ptr()) };
        let raw =
            NonNull::new(raw).ok_or_else(|| SdkError::Internal("svsdk_change_create returned null".to_owned()))?;
        Ok(Self { raw })
    }

    /// Appends a byte-range edit targeting `path`.
    pub fn add_edit(
        &mut self,
        path: &str,
        byte_offset: u32,
        byte_length: u32,
        replacement: &str,
        unsafe_edit: bool,
        rule_id: Option<&str>,
    ) -> Result<()> {
        let c_path = to_cstring("path", path)?;
        let c_replacement = to_cstring("replacement", replacement)?;
        let c_rule = match rule_id {
            Some(r) => Some(to_cstring("rule_id", r)?),
            None => None,
        };
        let rule_ptr = c_rule.as_ref().map_or(ptr::null(), |c| c.as_ptr());

        // SAFETY: `self.raw` is exclusively borrowed; all `CString` bindings outlive the call.
        let st = unsafe {
            sys::svsdk_change_add_edit(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                byte_offset,
                byte_length,
                c_replacement.as_ptr(),
                unsafe_edit,
                rule_ptr,
            )
        };
        if st != sys::SVSDK_OK {
            return Err(SdkError::from_code(st, "svsdk_change_add_edit rejected edit arguments".to_owned()));
        }
        Ok(())
    }

    /// Previews the edits against an immutable [`Snapshot`] without mutating the host.
    pub fn preview_json(&self, snap: &Snapshot, allow_unsafe: bool, verify_parse: bool) -> Result<String> {
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: Both `self.raw` and `snap.raw` are live read-only handles; out-pointers do not alias.
        let st = unsafe {
            sys::svsdk_change_preview_json(
                self.raw.as_ptr(),
                snap.as_ptr(),
                allow_unsafe,
                verify_parse,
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

    /// Atomically verifies and applies all edits to `host`, returning the preview JSON on success.
    pub fn apply_to_host(&self, host: &mut Host, allow_unsafe: bool, verify_parse: bool) -> Result<String> {
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid and `host` is exclusively borrowed; out-pointers do not alias.
        let st = unsafe {
            sys::svsdk_change_apply_to_host(
                self.raw.as_ptr(),
                host.as_mut_ptr(),
                allow_unsafe,
                verify_parse,
                &mut raw_json,
                &mut raw_err,
            )
        };
        // Always wrap `raw_json` so it is freed even when `st == SVSDK_ERR_CONFLICT`.
        let json_guard = OwnedCString(raw_json);
        let preview_json = json_guard.into_string();
        if st != sys::SVSDK_OK {
            let err = SdkError::take_raw(st, raw_err);
            if err.message().is_empty() && !preview_json.is_empty() {
                return Err(SdkError::from_code(err.code(), preview_json));
            }
            return Err(err);
        }
        let _err_guard = OwnedError(raw_err);
        Ok(preview_json)
    }

    /// Returns the raw const C handle pointer.
    pub fn as_ptr(&self) -> *const sys::svsdk_change_t {
        self.raw.as_ptr()
    }

    /// Returns the raw mutable C handle pointer.
    pub fn as_mut_ptr(&mut self) -> *mut sys::svsdk_change_t {
        self.raw.as_ptr()
    }
}

impl Drop for AtomicChange {
    fn drop(&mut self) {
        // SAFETY: `self.raw` is uniquely owned by `self` and destroyed exactly once.
        unsafe { sys::svsdk_change_destroy(self.raw.as_ptr()) };
    }
}

// =============================================================================
// Microkernel Plugin Registry & C Plugin SPI Wrapper
// =============================================================================

/// Safe builder for a frozen v1 C plugin descriptor (`svsdk_plugin_descriptor_v1`).
///
/// Automatically sets `abi_version = SVSDK_PLUGIN_ABI_VERSION`, `struct_size`, and zeroed
/// `reserved[8]` padding when registered via [`Registry::register_c_plugin`].
#[derive(Debug, Clone)]
pub struct PluginDescriptor {
    pub id: String,
    pub name: String,
    pub version: String,
    pub capabilities: u32,
    pub on_pass: sys::svsdk_plugin_pass_fn,
    pub user_data: *mut c_void,
}

impl PluginDescriptor {
    /// Creates a descriptor with no pass callback attached (`on_pass = None`, `user_data = null`).
    pub fn new(id: impl Into<String>, name: impl Into<String>, version: impl Into<String>, capabilities: u32) -> Self {
        Self {
            id: id.into(),
            name: name.into(),
            version: version.into(),
            capabilities,
            on_pass: None,
            user_data: ptr::null_mut(),
        }
    }

    /// Attaches an `extern "C"` pass callback and opaque `user_data` pointer.
    pub fn with_pass(
        mut self,
        on_pass: unsafe extern "C" fn(*mut sys::svsdk_graph_t, *mut c_void) -> sys::svsdk_status_t,
        user_data: *mut c_void,
    ) -> Self {
        self.on_pass = Some(on_pass);
        self.user_data = user_data;
        self
    }
}

type PassBox = Box<dyn Fn(&mut GraphView<'_>) -> Result<()>>;

struct OwnedPass {
    callback: PassBox,
}

unsafe extern "C" fn rust_pass_trampoline(
    graph: *mut sys::svsdk_graph_t,
    user_data: *mut c_void,
) -> sys::svsdk_status_t {
    if graph.is_null() || user_data.is_null() {
        return sys::SVSDK_ERR_INVALID_ARG;
    }
    // SAFETY: `user_data` was produced by `Box::into_raw(Box::new(OwnedPass { .. }))` and stays
    // alive until after `svsdk_registry_destroy` in `Registry::drop`.
    let owned = unsafe { &*(user_data as *const OwnedPass) };
    // SAFETY: `graph` is exclusively borrowed for the duration of this pass callback.
    let Some(mut view) = (unsafe { GraphView::from_raw(graph) }) else {
        return sys::SVSDK_ERR_INVALID_ARG;
    };
    match catch_unwind(AssertUnwindSafe(|| (owned.callback)(&mut view))) {
        Ok(Ok(())) => sys::SVSDK_OK,
        Ok(Err(err)) => err.code(),
        Err(_) => sys::SVSDK_ERR_INTERNAL,
    }
}

/// Owning handle over a microkernel plugin registry (`svsdk_registry_t`).
pub struct Registry {
    raw: NonNull<sys::svsdk_registry_t>,
    owned_passes: Vec<NonNull<OwnedPass>>,
}

impl fmt::Debug for Registry {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Registry").field("owned_rust_passes", &self.owned_passes.len()).finish()
    }
}

impl Registry {
    /// Creates a new empty plugin registry.
    pub fn new() -> Result<Self> {
        // SAFETY: `svsdk_registry_create` takes no arguments and returns a handle or null.
        let raw = unsafe { sys::svsdk_registry_create() };
        let raw =
            NonNull::new(raw).ok_or_else(|| SdkError::Internal("svsdk_registry_create returned null".to_owned()))?;
        Ok(Self { raw, owned_passes: Vec::new() })
    }

    /// Registers all core built-in frontends and passes (SV, UPF, SystemC, power crossings, etc.).
    pub fn register_builtins(&mut self) -> Result<()> {
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is exclusively borrowed (`&mut self`).
        let st = unsafe { sys::svsdk_registry_register_builtins(self.raw.as_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Registers a C ABI v1 plugin from a [`PluginDescriptor`].
    ///
    /// Populates `abi_version`, `struct_size`, and zeroed `reserved[8]` automatically and
    /// validates all descriptor strings for interior NUL bytes.
    ///
    /// # Safety
    /// If `desc.on_pass` is `Some(...)`:
    /// - The callback must not unwind across the `extern "C"` boundary.
    /// - `desc.user_data` must remain valid for whatever dereferences `on_pass` performs for
    ///   every subsequent [`Registry::run_passes`] call while this `Registry` is alive.
    /// - `on_pass` must treat its `svsdk_graph_t*` argument as borrowed (never calling
    ///   `svsdk_graph_destroy` on it).
    pub unsafe fn register_c_plugin(&mut self, desc: &PluginDescriptor) -> Result<()> {
        let c_id = to_cstring("plugin.id", &desc.id)?;
        let c_name = to_cstring("plugin.name", &desc.name)?;
        let c_version = to_cstring("plugin.version", &desc.version)?;

        let raw_desc = sys::svsdk_plugin_descriptor_v1 {
            abi_version: sys::SVSDK_PLUGIN_ABI_VERSION,
            struct_size: size_of::<sys::svsdk_plugin_descriptor_v1>() as u32,
            id: c_id.as_ptr(),
            name: c_name.as_ptr(),
            version: c_version.as_ptr(),
            capabilities: desc.capabilities,
            on_pass: desc.on_pass,
            user_data: desc.user_data,
            reserved: [0u64; 8],
        };

        // SAFETY: Caller guarantees `on_pass`/`user_data` invariants; all `CString`s live across
        // the registration call (C++ copies them into `std::string`).
        unsafe { self.register_raw_c_plugin(&raw_desc) }
    }

    /// Registers a pre-built raw `svsdk_plugin_descriptor_v1`.
    ///
    /// # Safety
    /// All string pointers in `desc` must be null or valid NUL-terminated C strings for the
    /// duration of this call, and `desc.on_pass`/`desc.user_data` must satisfy the same lifetime
    /// and no-unwind invariants as [`Registry::register_c_plugin`].
    pub unsafe fn register_raw_c_plugin(&mut self, desc: &sys::svsdk_plugin_descriptor_v1) -> Result<()> {
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();
        // SAFETY: `self.raw` is exclusively borrowed and `desc` is valid per caller contract.
        let st = unsafe { sys::svsdk_registry_register_c_plugin(self.raw.as_ptr(), desc, &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Safely registers a Rust closure as a C ABI v1 graph pass plugin.
    ///
    /// The closure is owned by this [`Registry`], receives a borrowed [`GraphView`], and is
    /// wrapped in `catch_unwind` so panics map to [`SdkError::Internal`] instead of unwinding
    /// across FFI.
    pub fn register_pass<F>(&mut self, id: &str, name: &str, version: &str, capabilities: u32, pass: F) -> Result<()>
    where
        F: Fn(&mut GraphView<'_>) -> Result<()> + 'static,
    {
        let boxed = Box::new(OwnedPass { callback: Box::new(pass) });
        let raw_pass = Box::into_raw(boxed);
        let desc = PluginDescriptor::new(id, name, version, capabilities | capabilities::PASS)
            .with_pass(rust_pass_trampoline, raw_pass.cast::<c_void>());

        // SAFETY: `rust_pass_trampoline` catches panics, treats the graph as borrowed, and
        // `raw_pass` is kept alive in `self.owned_passes` until after `svsdk_registry_destroy`.
        match unsafe { self.register_c_plugin(&desc) } {
            Ok(()) => {
                // SAFETY: `Box::into_raw` never returns null.
                self.owned_passes.push(unsafe { NonNull::new_unchecked(raw_pass) });
                Ok(())
            }
            Err(err) => {
                // SAFETY: Registration failed, so C++ did not retain `raw_pass`.
                unsafe { drop(Box::from_raw(raw_pass)) };
                Err(err)
            }
        }
    }

    /// Returns JSON describing all registered built-in and C ABI plugins.
    pub fn list_json(&self) -> Result<String> {
        let mut raw_json: *mut c_char = ptr::null_mut();
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid; out-pointers are valid and non-aliasing.
        let st = unsafe { sys::svsdk_registry_list_json(self.raw.as_ptr(), &mut raw_json, &mut raw_err) };
        let json_guard = OwnedCString(raw_json);
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(json_guard.into_string())
    }

    /// Executes all registered graph passes in deterministic order over `graph`.
    pub fn run_passes(&self, graph: &mut Graph) -> Result<()> {
        let mut raw_err: *mut sys::svsdk_error_t = ptr::null_mut();

        // SAFETY: `self.raw` is valid and `graph` is exclusively borrowed (`&mut Graph`).
        let st = unsafe { sys::svsdk_registry_run_passes(self.raw.as_ptr(), graph.as_mut_ptr(), &mut raw_err) };
        if st != sys::SVSDK_OK {
            return Err(SdkError::take_raw(st, raw_err));
        }
        let _err_guard = OwnedError(raw_err);
        Ok(())
    }

    /// Returns the raw const C handle pointer.
    pub fn as_ptr(&self) -> *const sys::svsdk_registry_t {
        self.raw.as_ptr()
    }

    /// Returns the raw mutable C handle pointer.
    pub fn as_mut_ptr(&mut self) -> *mut sys::svsdk_registry_t {
        self.raw.as_ptr()
    }
}

impl Drop for Registry {
    fn drop(&mut self) {
        // Destroy the C++ registry FIRST so no registered lambda can reference `owned_passes`.
        // SAFETY: `self.raw` is uniquely owned by `self` and destroyed exactly once.
        unsafe { sys::svsdk_registry_destroy(self.raw.as_ptr()) };

        for ptr in self.owned_passes.drain(..) {
            // SAFETY: Each pointer came from `Box::into_raw` and is no longer referenced by C++.
            unsafe { drop(Box::from_raw(ptr.as_ptr())) };
        }
    }
}
