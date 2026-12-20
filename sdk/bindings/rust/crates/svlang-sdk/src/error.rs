//! Structured errors and FFI string/error RAII guards for `svlang-sdk`.
//!
//! Defines [`SdkError`], the crate-wide [`Result`] alias, and internal RAII
//! helpers ([`OwnedError`], [`OwnedCString`], [`to_cstring`], and
//! [`path_to_cstring`]) that guarantee deterministic cleanup across all FFI
//! return paths and prevent panics on interior NUL bytes or non-UTF-8 paths.

use core::ffi::{c_char, CStr};
use core::fmt;
use std::ffi::CString;
use std::path::Path;

use svlang_sdk_sys as sys;

/// Convenience `Result` alias parameterized with [`SdkError`].
pub type Result<T> = std::result::Result<T, SdkError>;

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
    Unknown {
        /// Raw C ABI status code returned by `libsvlang_sdk_c`.
        code: sys::svsdk_status_t,
        /// Human-readable error message, if supplied by the C ABI.
        message: String,
    },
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

    /// Maps a raw C ABI status code and owned message into the matching [`SdkError`] variant.
    pub(crate) fn from_code(code: sys::svsdk_status_t, message: String) -> Self {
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

    /// Consumes a raw `svsdk_error_t*` out-parameter, destroying it on exit, and constructs [`SdkError`].
    pub(crate) fn take_raw(fallback_status: sys::svsdk_status_t, raw_err: *mut sys::svsdk_error_t) -> Self {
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
pub(crate) struct OwnedError(pub(crate) *mut sys::svsdk_error_t);

impl Drop for OwnedError {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` was allocated by `libsvlang_sdk_c` and has not been freed.
            unsafe { sys::svsdk_error_destroy(self.0) };
        }
    }
}

/// RAII guard guaranteeing `svsdk_string_destroy` runs on all return paths.
pub(crate) struct OwnedCString(pub(crate) *mut c_char);

impl OwnedCString {
    /// Copies the owned NUL-terminated C string into a Rust `String` before dropping it.
    pub(crate) fn into_string(self) -> String {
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

/// Converts a Rust `&str` into a `CString`, returning [`SdkError::InvalidArg`] on interior NULs.
pub(crate) fn to_cstring(field: &str, value: &str) -> Result<CString> {
    CString::new(value).map_err(|_| SdkError::InvalidArg(format!("{field} contains an interior NUL byte")))
}

/// Converts a UTF-8 filesystem [`Path`] into a `CString`, rejecting non-UTF-8 or interior NULs.
pub(crate) fn path_to_cstring(field: &str, path: &Path) -> Result<CString> {
    let s = path.to_str().ok_or_else(|| SdkError::InvalidArg(format!("{field} is not valid UTF-8")))?;
    to_cstring(field, s)
}
