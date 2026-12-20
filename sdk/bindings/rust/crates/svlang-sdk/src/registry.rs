//! Microkernel plugin [`Registry`], C Plugin SPI [`PluginDescriptor`], and
//! [`capabilities`] flags for `svlang-sdk`.
//!
//! Supports registering built-in frontends/passes, raw `extern "C"` C ABI v1
//! plugin descriptors, and safe Rust closure passes via [`Registry::register_pass`]
//! (which catch panics before crossing the FFI boundary and pass a non-owning
//! [`GraphView`]).

use core::ffi::{c_char, c_void};
use core::fmt;
use core::mem::size_of;
use core::ptr::{self, NonNull};
use std::panic::{catch_unwind, AssertUnwindSafe};

use svlang_sdk_sys as sys;

use crate::error::{to_cstring, OwnedCString, OwnedError, Result, SdkError};
use crate::graph::{Graph, GraphView};

/// Plugin capability bitmask constants mirroring `enum svsdk_plugin_capability`.
pub mod capabilities {
    use svlang_sdk_sys as sys;

    /// No capabilities declared (`SVSDK_CAP_NONE`).
    pub const NONE: u32 = sys::SVSDK_CAP_NONE;
    /// Plugin contributes a language or constraint frontend (`SVSDK_CAP_FRONTEND`).
    pub const FRONTEND: u32 = sys::SVSDK_CAP_FRONTEND;
    /// Plugin defines one or more overlay metadata schemas (`SVSDK_CAP_OVERLAY_SCHEMA`).
    pub const OVERLAY_SCHEMA: u32 = sys::SVSDK_CAP_OVERLAY_SCHEMA;
    /// Plugin executes an analysis or annotation pass over a design graph (`SVSDK_CAP_PASS`).
    pub const PASS: u32 = sys::SVSDK_CAP_PASS;
    /// Plugin provides an export or code-generation backend (`SVSDK_CAP_BACKEND`).
    pub const BACKEND: u32 = sys::SVSDK_CAP_BACKEND;
    /// Plugin provides an out-of-process or sidecar integration (`SVSDK_CAP_SIDECAR`).
    pub const SIDECAR: u32 = sys::SVSDK_CAP_SIDECAR;
    /// Plugin projects graph data into an external view or table (`SVSDK_CAP_PROJECTION`).
    pub const PROJECTION: u32 = sys::SVSDK_CAP_PROJECTION;
}

/// Safe builder for a frozen v1 C plugin descriptor (`svsdk_plugin_descriptor_v1`).
///
/// Automatically sets `abi_version = SVSDK_PLUGIN_ABI_VERSION`, `struct_size`, and zeroed
/// `reserved[8]` padding when registered via [`Registry::register_c_plugin`].
#[derive(Debug, Clone)]
pub struct PluginDescriptor {
    /// Unique reverse-DNS plugin identifier (for example, `"acme.audit.pass"`).
    pub id: String,
    /// Human-readable display name of the plugin.
    pub name: String,
    /// Semantic version string of the plugin.
    pub version: String,
    /// Bitmask of [`capabilities`] flags advertised by the plugin.
    pub capabilities: u32,
    /// Optional `extern "C"` graph pass callback invoked by [`Registry::run_passes`].
    pub on_pass: sys::svsdk_plugin_pass_fn,
    /// Opaque user-context pointer forwarded to `on_pass`.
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

/// Type-erased Rust graph pass closure stored inside [`OwnedPass`].
type PassBox = Box<dyn Fn(&mut GraphView<'_>) -> Result<()>>;

/// Heap-allocated closure context kept alive by [`Registry`] until C++ registry teardown.
struct OwnedPass {
    /// Safe Rust closure executed inside [`rust_pass_trampoline`].
    callback: PassBox,
}

/// `extern "C"` trampoline bridging C plugin pass invocation to a safe Rust closure.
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
    /// Owned non-null pointer to the underlying C ABI registry handle.
    raw: NonNull<sys::svsdk_registry_t>,
    /// Heap-allocated Rust pass closures freed strictly after `svsdk_registry_destroy`.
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
