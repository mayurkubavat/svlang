//! Macro-aware transactional source edits ([`AtomicChange`]) for `svlang-sdk`.
//!
//! Collects byte-range edits across one or more VFS files, previews unified
//! diffs against an immutable [`Snapshot`], and atomically verifies and commits
//! edits onto a [`Host`] with optional parse verification and unsafe-edit gating.

use core::ffi::c_char;
use core::fmt;
use core::ptr::{self, NonNull};

use svlang_sdk_sys as sys;

use crate::error::{to_cstring, OwnedCString, OwnedError, Result, SdkError};
use crate::host::{Host, Snapshot};

/// Owning handle over a macro-aware transactional edit set (`svsdk_change_t`).
pub struct AtomicChange {
    /// Owned non-null pointer to the underlying C ABI change handle.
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

        // SAFETY: Both `self.raw` and `snap.as_ptr()` are live read-only handles; out-pointers do not alias.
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
