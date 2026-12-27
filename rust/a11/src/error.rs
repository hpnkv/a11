// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

use std::ffi::c_char;
use std::fmt;
use std::ptr;

use crate::util::{bv, string_from_view, sv};

/// Canonical Abseil status codes exposed across the A11 ABI.
#[repr(i32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq, Hash)]
pub enum StatusCode {
    Ok = a11_sys::A11_STATUS_OK,
    Cancelled = a11_sys::A11_STATUS_CANCELLED,
    Unknown = a11_sys::A11_STATUS_UNKNOWN,
    InvalidArgument = a11_sys::A11_STATUS_INVALID_ARGUMENT,
    DeadlineExceeded = a11_sys::A11_STATUS_DEADLINE_EXCEEDED,
    NotFound = a11_sys::A11_STATUS_NOT_FOUND,
    AlreadyExists = a11_sys::A11_STATUS_ALREADY_EXISTS,
    PermissionDenied = a11_sys::A11_STATUS_PERMISSION_DENIED,
    ResourceExhausted = a11_sys::A11_STATUS_RESOURCE_EXHAUSTED,
    FailedPrecondition = a11_sys::A11_STATUS_FAILED_PRECONDITION,
    Aborted = a11_sys::A11_STATUS_ABORTED,
    OutOfRange = a11_sys::A11_STATUS_OUT_OF_RANGE,
    Unimplemented = a11_sys::A11_STATUS_UNIMPLEMENTED,
    Internal = a11_sys::A11_STATUS_INTERNAL,
    Unavailable = a11_sys::A11_STATUS_UNAVAILABLE,
    DataLoss = a11_sys::A11_STATUS_DATA_LOSS,
    Unauthenticated = a11_sys::A11_STATUS_UNAUTHENTICATED,
}

impl StatusCode {
    /// Converts a raw ABI status integer into a canonical [`StatusCode`].
    pub const fn from_raw(code: i32) -> Self {
        match code {
            a11_sys::A11_STATUS_OK => Self::Ok,
            a11_sys::A11_STATUS_CANCELLED => Self::Cancelled,
            a11_sys::A11_STATUS_INVALID_ARGUMENT => Self::InvalidArgument,
            a11_sys::A11_STATUS_DEADLINE_EXCEEDED => Self::DeadlineExceeded,
            a11_sys::A11_STATUS_NOT_FOUND => Self::NotFound,
            a11_sys::A11_STATUS_ALREADY_EXISTS => Self::AlreadyExists,
            a11_sys::A11_STATUS_PERMISSION_DENIED => Self::PermissionDenied,
            a11_sys::A11_STATUS_RESOURCE_EXHAUSTED => Self::ResourceExhausted,
            a11_sys::A11_STATUS_FAILED_PRECONDITION => Self::FailedPrecondition,
            a11_sys::A11_STATUS_ABORTED => Self::Aborted,
            a11_sys::A11_STATUS_OUT_OF_RANGE => Self::OutOfRange,
            a11_sys::A11_STATUS_UNIMPLEMENTED => Self::Unimplemented,
            a11_sys::A11_STATUS_INTERNAL => Self::Internal,
            a11_sys::A11_STATUS_UNAVAILABLE => Self::Unavailable,
            a11_sys::A11_STATUS_DATA_LOSS => Self::DataLoss,
            a11_sys::A11_STATUS_UNAUTHENTICATED => Self::Unauthenticated,
            _ => Self::Unknown,
        }
    }

    /// Returns the raw ABI integer code.
    pub const fn as_raw(self) -> i32 {
        self as i32
    }

    /// Returns the canonical Abseil code name.
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Ok => "OK",
            Self::Cancelled => "CANCELLED",
            Self::Unknown => "UNKNOWN",
            Self::InvalidArgument => "INVALID_ARGUMENT",
            Self::DeadlineExceeded => "DEADLINE_EXCEEDED",
            Self::NotFound => "NOT_FOUND",
            Self::AlreadyExists => "ALREADY_EXISTS",
            Self::PermissionDenied => "PERMISSION_DENIED",
            Self::ResourceExhausted => "RESOURCE_EXHAUSTED",
            Self::FailedPrecondition => "FAILED_PRECONDITION",
            Self::Aborted => "ABORTED",
            Self::OutOfRange => "OUT_OF_RANGE",
            Self::Unimplemented => "UNIMPLEMENTED",
            Self::Internal => "INTERNAL",
            Self::Unavailable => "UNAVAILABLE",
            Self::DataLoss => "DATA_LOSS",
            Self::Unauthenticated => "UNAUTHENTICATED",
        }
    }
}

impl fmt::Display for StatusCode {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// A structured binary payload attached to an A11 status or error.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StatusPayload {
    pub type_url: String,
    pub payload: Vec<u8>,
}

/// Structured error returned by fallible A11 operations.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Error {
    code: StatusCode,
    message: String,
    payloads: Vec<StatusPayload>,
}

impl Error {
    /// Creates an error with a canonical status code and message.
    pub fn new(code: StatusCode, message: impl Into<String>) -> Self {
        let code = if code == StatusCode::Ok {
            StatusCode::Unknown
        } else {
            code
        };
        Self {
            code,
            message: message.into(),
            payloads: Vec::new(),
        }
    }

    /// Creates an error carrying a structured binary payload.
    pub fn with_payload(
        code: StatusCode,
        message: impl Into<String>,
        type_url: impl Into<String>,
        payload: impl Into<Vec<u8>>,
    ) -> Self {
        let mut err = Self::new(code, message);
        let url = type_url.into();
        if !url.is_empty() {
            err.payloads.push(StatusPayload {
                type_url: url,
                payload: payload.into(),
            });
        }
        err
    }

    /// Returns the canonical status code.
    pub fn code(&self) -> StatusCode {
        self.code
    }

    /// Returns the human-readable error message.
    pub fn message(&self) -> &str {
        &self.message
    }

    /// Returns structured binary payloads attached to this error.
    pub fn payloads(&self) -> &[StatusPayload] {
        &self.payloads
    }

    /// Consumes an owned C `a11_status_t` and extracts its fields.
    pub(crate) fn from_raw(mut raw: a11_sys::a11_status_t) -> Self {
        let (code, message, payloads) = extract_status(&raw);
        unsafe { a11_sys::a11_status_destroy(&mut raw) };
        Self {
            code: if code == StatusCode::Ok {
                StatusCode::Unknown
            } else {
                code
            },
            message,
            payloads,
        }
    }

    /// Converts this error into an owned C status guarded by RAII drop.
    pub(crate) fn to_raw_guard(&self) -> RawStatusGuard {
        build_raw_status(self.code, &self.message, &self.payloads)
    }

    /// Converts this error into a raw owned `a11_status_t` (caller owns it).
    pub(crate) fn to_raw_owned(&self) -> a11_sys::a11_status_t {
        self.to_raw_guard().into_raw()
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.message.is_empty() {
            write!(f, "{}", self.code)
        } else {
            write!(f, "{}: {}", self.code, self.message)
        }
    }
}

impl std::error::Error for Error {}

/// Status value carried as data (may be OK or carry a non-OK code and payloads).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Status {
    code: StatusCode,
    message: String,
    payloads: Vec<StatusPayload>,
}

impl Status {
    /// Creates an OK status value.
    pub fn ok() -> Self {
        Self {
            code: StatusCode::Ok,
            message: String::new(),
            payloads: Vec::new(),
        }
    }

    /// Creates a status value with the given code and message.
    pub fn new(code: StatusCode, message: impl Into<String>) -> Self {
        if code == StatusCode::Ok {
            return Self::ok();
        }
        Self {
            code,
            message: message.into(),
            payloads: Vec::new(),
        }
    }

    /// Creates a status value carrying a structured binary payload.
    pub fn with_payload(
        code: StatusCode,
        message: impl Into<String>,
        type_url: impl Into<String>,
        payload: impl Into<Vec<u8>>,
    ) -> Self {
        if code == StatusCode::Ok {
            return Self::ok();
        }
        let mut st = Self::new(code, message);
        let url = type_url.into();
        if !url.is_empty() {
            st.payloads.push(StatusPayload {
                type_url: url,
                payload: payload.into(),
            });
        }
        st
    }

    /// Returns `true` when this status represents `OK`.
    pub fn is_ok(&self) -> bool {
        self.code == StatusCode::Ok
    }

    /// Returns the canonical status code.
    pub fn code(&self) -> StatusCode {
        self.code
    }

    /// Returns the status message.
    pub fn message(&self) -> &str {
        &self.message
    }

    /// Returns structured binary payloads attached to this status.
    pub fn payloads(&self) -> &[StatusPayload] {
        &self.payloads
    }

    /// Converts an OK status into `Ok(())` and a non-OK status into `Err(Error)`.
    pub fn into_result(self) -> Result<(), Error> {
        if self.is_ok() {
            Ok(())
        } else {
            Err(Error {
                code: self.code,
                message: self.message,
                payloads: self.payloads,
            })
        }
    }

    /// Consumes an owned C `a11_status_t` into a [`Status`].
    pub(crate) fn from_raw(mut raw: a11_sys::a11_status_t) -> Self {
        if a11_sys::a11_status_is_ok(raw) {
            return Self::ok();
        }
        let (code, message, payloads) = extract_status(&raw);
        unsafe { a11_sys::a11_status_destroy(&mut raw) };
        Self {
            code,
            message,
            payloads,
        }
    }

    /// Converts this status into an owned C status guarded by RAII drop.
    pub(crate) fn to_raw_guard(&self) -> RawStatusGuard {
        build_raw_status(self.code, &self.message, &self.payloads)
    }
}

impl From<Error> for Status {
    fn from(err: Error) -> Self {
        Self {
            code: err.code,
            message: err.message,
            payloads: err.payloads,
        }
    }
}

impl fmt::Display for Status {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.message.is_empty() {
            write!(f, "{}", self.code)
        } else {
            write!(f, "{}: {}", self.code, self.message)
        }
    }
}

/// RAII owner for a temporary `a11_status_t` passed by value into C calls.
pub(crate) struct RawStatusGuard {
    raw: a11_sys::a11_status_t,
}

impl RawStatusGuard {
    pub(crate) fn raw(&self) -> a11_sys::a11_status_t {
        self.raw
    }

    pub(crate) fn into_raw(mut self) -> a11_sys::a11_status_t {
        let out = self.raw;
        self.raw = a11_sys::A11_STATUS_OK_VALUE;
        out
    }
}

impl Drop for RawStatusGuard {
    fn drop(&mut self) {
        if !a11_sys::a11_status_is_ok(self.raw) {
            unsafe { a11_sys::a11_status_destroy(&mut self.raw) };
        }
    }
}

#[inline]
pub(crate) fn check_status(raw: a11_sys::a11_status_t) -> Result<(), Error> {
    if a11_sys::a11_status_is_ok(raw) {
        Ok(())
    } else {
        Err(Error::from_raw(raw))
    }
}

fn extract_status(raw: &a11_sys::a11_status_t) -> (StatusCode, String, Vec<StatusPayload>) {
    if a11_sys::a11_status_is_ok(*raw) {
        return (StatusCode::Ok, String::new(), Vec::new());
    }
    let code = StatusCode::from_raw(unsafe { a11_sys::a11_status_code(*raw) });
    let msg_view = unsafe { a11_sys::a11_status_message(raw) };
    let message = unsafe { string_from_view(msg_view) };
    let count = unsafe { a11_sys::a11_status_payload_count(raw) };
    let mut payloads = Vec::with_capacity(count);
    for idx in 0..count {
        let mut url_len: usize = 0;
        let mut payload_len: usize = 0;
        let probe = unsafe {
            a11_sys::a11_status_copy_payload_at(
                raw,
                idx,
                ptr::null_mut(),
                0,
                &mut url_len,
                ptr::null_mut(),
                0,
                &mut payload_len,
            )
        };
        if !a11_sys::a11_status_is_ok(probe) {
            let mut p = probe;
            unsafe { a11_sys::a11_status_destroy(&mut p) };
            break;
        }
        let mut url_buf = vec![0u8; url_len];
        let mut data_buf = vec![0u8; payload_len];
        let copy = unsafe {
            a11_sys::a11_status_copy_payload_at(
                raw,
                idx,
                if url_buf.is_empty() {
                    ptr::null_mut()
                } else {
                    url_buf.as_mut_ptr().cast::<c_char>()
                },
                url_buf.len(),
                &mut url_len,
                if data_buf.is_empty() {
                    ptr::null_mut()
                } else {
                    data_buf.as_mut_ptr()
                },
                data_buf.len(),
                &mut payload_len,
            )
        };
        if a11_sys::a11_status_is_ok(copy) {
            url_buf.truncate(url_len);
            data_buf.truncate(payload_len);
            payloads.push(StatusPayload {
                type_url: String::from_utf8_lossy(&url_buf).into_owned(),
                payload: data_buf,
            });
        } else {
            let mut c = copy;
            unsafe { a11_sys::a11_status_destroy(&mut c) };
        }
    }
    (code, message, payloads)
}

fn build_raw_status(code: StatusCode, message: &str, payloads: &[StatusPayload]) -> RawStatusGuard {
    if code == StatusCode::Ok {
        return RawStatusGuard {
            raw: a11_sys::A11_STATUS_OK_VALUE,
        };
    }
    let raw = if let Some(first) = payloads.first() {
        unsafe {
            a11_sys::a11_status_make_with_payload(
                code.as_raw(),
                sv(message),
                sv(&first.type_url),
                bv(&first.payload),
            )
        }
    } else {
        unsafe { a11_sys::a11_status_make(code.as_raw(), sv(message)) }
    };
    RawStatusGuard { raw }
}
