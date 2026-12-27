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

use std::any::Any;
use std::ffi::{c_char, CStr};
use std::ptr;
use std::slice;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use crate::error::{check_status, Error, StatusCode};

#[inline]
pub(crate) fn sv(s: &str) -> a11_sys::a11_string_view_t {
    if s.is_empty() {
        a11_sys::a11_string_view_t {
            data: ptr::null(),
            size: 0,
        }
    } else {
        a11_sys::a11_string_view_t {
            data: s.as_ptr().cast::<c_char>(),
            size: s.len(),
        }
    }
}

#[inline]
pub(crate) fn bv(b: &[u8]) -> a11_sys::a11_bytes_view_t {
    if b.is_empty() {
        a11_sys::a11_bytes_view_t {
            data: ptr::null(),
            size: 0,
        }
    } else {
        a11_sys::a11_bytes_view_t {
            data: b.as_ptr(),
            size: b.len(),
        }
    }
}

#[inline]
pub(crate) unsafe fn bytes_from_view<'a>(view: a11_sys::a11_bytes_view_t) -> &'a [u8] {
    if view.size == 0 || view.data.is_null() {
        &[]
    } else {
        unsafe { slice::from_raw_parts(view.data, view.size) }
    }
}

#[inline]
pub(crate) unsafe fn str_from_view<'a>(view: a11_sys::a11_string_view_t) -> &'a str {
    if view.size == 0 || view.data.is_null() {
        ""
    } else {
        let bytes = unsafe { slice::from_raw_parts(view.data.cast::<u8>(), view.size) };
        std::str::from_utf8(bytes).unwrap_or("")
    }
}

#[inline]
pub(crate) unsafe fn string_from_view(view: a11_sys::a11_string_view_t) -> String {
    if view.size == 0 || view.data.is_null() {
        String::new()
    } else {
        let bytes = unsafe { slice::from_raw_parts(view.data.cast::<u8>(), view.size) };
        String::from_utf8_lossy(bytes).into_owned()
    }
}

pub(crate) unsafe fn owned_string_into_string(raw: &mut a11_sys::a11_owned_string_t) -> String {
    let view = unsafe { a11_sys::a11_owned_string_view(raw) };
    let out = unsafe { string_from_view(view) };
    unsafe { a11_sys::a11_owned_string_destroy(raw) };
    out
}

pub(crate) unsafe fn owned_string_into_bytes(raw: &mut a11_sys::a11_owned_string_t) -> Vec<u8> {
    let view = unsafe { a11_sys::a11_owned_string_view(raw) };
    let out = if view.size == 0 || view.data.is_null() {
        Vec::new()
    } else {
        unsafe { slice::from_raw_parts(view.data.cast::<u8>(), view.size) }.to_vec()
    };
    unsafe { a11_sys::a11_owned_string_destroy(raw) };
    out
}

pub(crate) unsafe fn c_str_lossy(ptr: *const c_char) -> String {
    if ptr.is_null() {
        String::new()
    } else {
        unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned()
    }
}

pub(crate) fn fixed_c_str(buf: &[c_char]) -> String {
    let bytes: Vec<u8> = buf
        .iter()
        .take_while(|&&c| c != 0)
        .map(|&c| c as u8)
        .collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

pub(crate) fn copy_string<F>(mut call: F) -> Result<String, Error>
where
    F: FnMut(*mut c_char, usize, *mut usize) -> a11_sys::a11_status_t,
{
    let mut stack_buf = [0u8; 256];
    let mut out_len: usize = 0;
    let st = call(
        stack_buf.as_mut_ptr().cast::<c_char>(),
        stack_buf.len(),
        &mut out_len,
    );
    if a11_sys::a11_status_is_ok(st) {
        return Ok(String::from_utf8_lossy(&stack_buf[..out_len]).into_owned());
    }
    let err = Error::from_raw(st);
    if err.code() != StatusCode::OutOfRange || out_len <= stack_buf.len() {
        return Err(err);
    }
    let mut heap_buf = vec![0u8; out_len];
    let mut actual_len: usize = 0;
    check_status(call(
        heap_buf.as_mut_ptr().cast::<c_char>(),
        heap_buf.len(),
        &mut actual_len,
    ))?;
    heap_buf.truncate(actual_len);
    Ok(String::from_utf8_lossy(&heap_buf).into_owned())
}

pub(crate) fn deadline_from_timeout(timeout: Option<Duration>) -> a11_sys::a11_time_t {
    match timeout {
        None => a11_sys::a11_time_infinite_future(),
        Some(d) => {
            let target = SystemTime::now()
                .checked_add(d)
                .unwrap_or(SystemTime::now());
            let nanos = target
                .duration_since(UNIX_EPOCH)
                .map(|dur| dur.as_nanos().min(i64::MAX as u128) as i64)
                .unwrap_or(0);
            a11_sys::a11_time_from_unix_nanos(nanos)
        }
    }
}

pub(crate) fn timeout_to_nanos(timeout: Option<Duration>) -> i64 {
    match timeout {
        None => -1,
        Some(d) => d.as_nanos().min(i64::MAX as u128) as i64,
    }
}

pub(crate) fn duration_to_nanos(duration: Duration) -> i64 {
    duration.as_nanos().min(i64::MAX as u128) as i64
}

pub(crate) fn panic_message(payload: Box<dyn Any + Send>) -> String {
    if let Some(s) = payload.downcast_ref::<&str>() {
        (*s).to_string()
    } else if let Some(s) = payload.downcast_ref::<String>() {
        s.clone()
    } else {
        "non-string panic payload".to_string()
    }
}
