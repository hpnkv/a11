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

//! Direct `a11::Future<T>` wrappers implementing `std::future::Future` without
//! a background driver thread.

use std::cell::UnsafeCell;
use std::ffi::c_void;
use std::future::Future;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::pin::Pin;
use std::ptr;
use std::sync::{Arc, Mutex};
use std::task::{Context, Poll, Waker};
use std::time::Duration;

use crate::concurrency::SemaphorePermit;
use crate::data::{Chunk, WireMessage};
use crate::error::{check_status, Error, Status, StatusCode};
use crate::net::Http2Client;
use crate::util::deadline_from_timeout;

struct SlotState<T> {
    result: Option<Result<T, Error>>,
    waker: Option<Waker>,
}

struct SharedSlot<T> {
    state: Mutex<SlotState<T>>,
}

impl<T> SharedSlot<T> {
    fn new(waker: Waker) -> Arc<Self> {
        Arc::new(Self {
            state: Mutex::new(SlotState {
                result: None,
                waker: Some(waker),
            }),
        })
    }

    unsafe fn complete_from_raw(raw_ctx: *mut c_void, result: Result<T, Error>) {
        if raw_ctx.is_null() {
            return;
        }
        let slot = unsafe { Arc::from_raw(raw_ctx.cast::<Self>()) };
        let waker = {
            let mut guard = slot.state.lock().unwrap_or_else(|e| e.into_inner());
            guard.result = Some(result);
            guard.waker.take()
        };
        if let Some(w) = waker {
            let _ = catch_unwind(AssertUnwindSafe(move || w.wake()));
        }
    }

    fn clear_waker(&self) {
        let mut guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
        guard.waker = None;
    }
}

fn poll_native<T, TryFast, Register>(
    slot_field: &mut Option<Arc<SharedSlot<T>>>,
    completed: &mut bool,
    cx: &mut Context<'_>,
    try_fast: TryFast,
    register: Register,
) -> Poll<Result<T, Error>>
where
    TryFast: FnOnce() -> Option<Result<T, Error>>,
    Register: FnOnce(*mut c_void),
{
    if *completed {
        return Poll::Ready(Err(Error::new(
            StatusCode::FailedPrecondition,
            "future polled after completion",
        )));
    }
    if slot_field.is_none() {
        if let Some(res) = try_fast() {
            *completed = true;
            return Poll::Ready(res);
        }
        let slot = SharedSlot::new(cx.waker().clone());
        let raw_ctx = Arc::into_raw(Arc::clone(&slot)) as *mut c_void;
        *slot_field = Some(slot);
        register(raw_ctx);

        let slot_ref = slot_field.as_ref().expect("slot initialized");
        let mut guard = slot_ref.state.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(res) = guard.result.take() {
            *completed = true;
            return Poll::Ready(res);
        }
        return Poll::Pending;
    }

    let slot_ref = slot_field.as_ref().expect("slot initialized");
    let mut guard = slot_ref.state.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(res) = guard.result.take() {
        *completed = true;
        return Poll::Ready(res);
    }
    match &mut guard.waker {
        Some(existing) if existing.will_wake(cx.waker()) => {}
        waker_slot => *waker_slot = Some(cx.waker().clone()),
    }
    Poll::Pending
}

/* --- UnitFuture (a11::Future<a11::Unit>) -------------------------------- */

/// Native future resolving to `Result<(), Error>`.
pub struct UnitFuture {
    raw: a11_sys::a11_future_unit_t,
    slot: Option<Arc<SharedSlot<()>>>,
    completed: bool,
}

unsafe impl Send for UnitFuture {}

impl UnitFuture {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_future_unit_t) -> Self {
        Self {
            raw,
            slot: None,
            completed: false,
        }
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_future_unit_t {
        &self.raw
    }

    /// Returns `true` if the underlying native future holds valid state.
    #[inline]
    pub fn is_valid(&self) -> bool {
        unsafe { a11_sys::a11_future_unit_valid(&self.raw) }
    }

    /// Returns `true` if the future is already settled.
    #[inline]
    pub fn is_ready(&self) -> bool {
        unsafe { a11_sys::a11_future_unit_is_ready(&self.raw) }
    }

    /// Non-consuming lock-free read of an already-settled result (`None` while pending).
    #[inline]
    pub fn try_get(&self) -> Option<Result<(), Error>> {
        let mut st = a11_sys::A11_STATUS_OK_VALUE;
        if unsafe { a11_sys::a11_future_unit_try_get(&self.raw, &mut st) } {
            Some(check_status(st))
        } else {
            None
        }
    }

    /// Requests cooperative cancellation on the underlying native future.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_future_unit_cancel(&self.raw) })
    }

    /// Blocks the current thread or fiber until completion or `timeout`.
    pub fn await_blocking(mut self, timeout: Option<Duration>) -> Result<(), Error> {
        self.completed = true;
        check_status(unsafe {
            a11_sys::a11_future_unit_await(&self.raw, deadline_from_timeout(timeout))
        })
    }

    /// Forwards this future's completion into `promise` without blocking.
    /// Settles immediately on the lock-free fast path when already ready.
    pub fn forward_to(self, promise: UnitPromise) {
        if let Some(res) = self.try_get() {
            match res {
                Ok(()) => {
                    let _ = promise.set_ok();
                }
                Err(err) => {
                    let _ = promise.set_error(&err);
                }
            }
            return;
        }
        let raw_ctx = Box::into_raw(Box::new(promise)).cast::<c_void>();
        unsafe {
            a11_sys::a11_future_unit_on_ready(&self.raw, Self::forward_trampoline, raw_ctx);
        }
    }

    unsafe extern "C" fn forward_trampoline(user_ctx: *mut c_void, status: a11_sys::a11_status_t) {
        if user_ctx.is_null() {
            let _ = check_status(status);
            return;
        }
        let promise = unsafe { Box::from_raw(user_ctx.cast::<UnitPromise>()) };
        match check_status(status) {
            Ok(()) => {
                let _ = promise.set_ok();
            }
            Err(err) => {
                let _ = promise.set_error(&err);
            }
        }
    }

    unsafe extern "C" fn on_ready_trampoline(user_ctx: *mut c_void, status: a11_sys::a11_status_t) {
        let res = check_status(status);
        unsafe { SharedSlot::<()>::complete_from_raw(user_ctx, res) };
    }
}

impl Future for UnitFuture {
    type Output = Result<(), Error>;

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let this = self.get_mut();
        let raw = &this.raw;
        poll_native(
            &mut this.slot,
            &mut this.completed,
            cx,
            || {
                let mut st = a11_sys::A11_STATUS_OK_VALUE;
                if unsafe { a11_sys::a11_future_unit_try_get(raw, &mut st) } {
                    Some(check_status(st))
                } else {
                    None
                }
            },
            |raw_ctx| unsafe {
                a11_sys::a11_future_unit_on_ready(raw, Self::on_ready_trampoline, raw_ctx);
            },
        )
    }
}

impl Drop for UnitFuture {
    fn drop(&mut self) {
        if let Some(slot) = &self.slot {
            slot.clear_waker();
        }
        unsafe { a11_sys::a11_future_unit_destroy(&mut self.raw) };
    }
}

/* --- StatusFuture (a11::Future<absl::Status>) --------------------------- */

/// Native future resolving to `Result<Status, Error>` (distinguishing an outer
/// transport/wait failure from an inner status value).
pub struct StatusFuture {
    raw: a11_sys::a11_future_status_t,
    slot: Option<Arc<SharedSlot<Status>>>,
    completed: bool,
}

unsafe impl Send for StatusFuture {}

impl StatusFuture {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_future_status_t) -> Self {
        Self {
            raw,
            slot: None,
            completed: false,
        }
    }

    /// Returns `true` if the underlying native future holds valid state.
    #[inline]
    pub fn is_valid(&self) -> bool {
        unsafe { a11_sys::a11_future_status_valid(&self.raw) }
    }

    /// Returns `true` if the future is already settled.
    #[inline]
    pub fn is_ready(&self) -> bool {
        unsafe { a11_sys::a11_future_status_is_ready(&self.raw) }
    }

    /// Non-consuming lock-free read of an already-settled status result (`None` while pending).
    #[inline]
    pub fn try_get(&self) -> Option<Result<Status, Error>> {
        let mut outer = a11_sys::A11_STATUS_OK_VALUE;
        let mut inner = a11_sys::A11_STATUS_OK_VALUE;
        if unsafe { a11_sys::a11_future_status_try_get(&self.raw, &mut outer, &mut inner) } {
            if !a11_sys::a11_status_is_ok(outer) {
                if !a11_sys::a11_status_is_ok(inner) {
                    unsafe { a11_sys::a11_status_destroy(&mut inner) };
                }
                Some(Err(Error::from_raw(outer)))
            } else {
                Some(Ok(Status::from_raw(inner)))
            }
        } else {
            None
        }
    }

    /// Requests cooperative cancellation on the underlying native future.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_future_status_cancel(&self.raw) })
    }

    /// Blocks the current thread or fiber until completion or `timeout`.
    pub fn await_blocking(mut self, timeout: Option<Duration>) -> Result<Status, Error> {
        self.completed = true;
        let mut inner = a11_sys::A11_STATUS_OK_VALUE;
        let outer = unsafe {
            a11_sys::a11_future_status_await(&self.raw, deadline_from_timeout(timeout), &mut inner)
        };
        if !a11_sys::a11_status_is_ok(outer) {
            if !a11_sys::a11_status_is_ok(inner) {
                unsafe { a11_sys::a11_status_destroy(&mut inner) };
            }
            return Err(Error::from_raw(outer));
        }
        Ok(Status::from_raw(inner))
    }

    unsafe extern "C" fn on_ready_trampoline(
        user_ctx: *mut c_void,
        outer: a11_sys::a11_status_t,
        mut inner: a11_sys::a11_status_t,
    ) {
        let res = if !a11_sys::a11_status_is_ok(outer) {
            if !a11_sys::a11_status_is_ok(inner) {
                unsafe { a11_sys::a11_status_destroy(&mut inner) };
            }
            Err(Error::from_raw(outer))
        } else {
            Ok(Status::from_raw(inner))
        };
        unsafe { SharedSlot::<Status>::complete_from_raw(user_ctx, res) };
    }
}

impl Future for StatusFuture {
    type Output = Result<Status, Error>;

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let this = self.get_mut();
        let raw = &this.raw;
        poll_native(
            &mut this.slot,
            &mut this.completed,
            cx,
            || {
                let mut outer = a11_sys::A11_STATUS_OK_VALUE;
                let mut inner = a11_sys::A11_STATUS_OK_VALUE;
                if unsafe { a11_sys::a11_future_status_try_get(raw, &mut outer, &mut inner) } {
                    if !a11_sys::a11_status_is_ok(outer) {
                        if !a11_sys::a11_status_is_ok(inner) {
                            unsafe { a11_sys::a11_status_destroy(&mut inner) };
                        }
                        Some(Err(Error::from_raw(outer)))
                    } else {
                        Some(Ok(Status::from_raw(inner)))
                    }
                } else {
                    None
                }
            },
            |raw_ctx| unsafe {
                a11_sys::a11_future_status_on_ready(raw, Self::on_ready_trampoline, raw_ctx);
            },
        )
    }
}

impl Drop for StatusFuture {
    fn drop(&mut self) {
        if let Some(slot) = &self.slot {
            slot.clear_waker();
        }
        unsafe { a11_sys::a11_future_status_destroy(&mut self.raw) };
    }
}

/* --- Int64Future (a11::Future<int64_t>) --------------------------------- */

/// Native future resolving to `Result<i64, Error>`.
pub struct Int64Future {
    raw: a11_sys::a11_future_int64_t,
    slot: Option<Arc<SharedSlot<i64>>>,
    completed: bool,
}

unsafe impl Send for Int64Future {}

impl Int64Future {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_future_int64_t) -> Self {
        Self {
            raw,
            slot: None,
            completed: false,
        }
    }

    /// Returns `true` if the underlying native future holds valid state.
    #[inline]
    pub fn is_valid(&self) -> bool {
        unsafe { a11_sys::a11_future_int64_valid(&self.raw) }
    }

    /// Returns `true` if the future is already settled.
    #[inline]
    pub fn is_ready(&self) -> bool {
        unsafe { a11_sys::a11_future_int64_is_ready(&self.raw) }
    }

    /// Non-consuming lock-free read of an already-settled integer result (`None` while pending).
    #[inline]
    pub fn try_get(&self) -> Option<Result<i64, Error>> {
        let mut st = a11_sys::A11_STATUS_OK_VALUE;
        let mut val: i64 = 0;
        if unsafe { a11_sys::a11_future_int64_try_get(&self.raw, &mut st, &mut val) } {
            Some(check_status(st).map(|()| val))
        } else {
            None
        }
    }

    /// Requests cooperative cancellation on the underlying native future.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_future_int64_cancel(&self.raw) })
    }

    /// Blocks the current thread or fiber until completion or `timeout`.
    pub fn await_blocking(mut self, timeout: Option<Duration>) -> Result<i64, Error> {
        self.completed = true;
        let mut val: i64 = 0;
        check_status(unsafe {
            a11_sys::a11_future_int64_await(&self.raw, deadline_from_timeout(timeout), &mut val)
        })?;
        Ok(val)
    }

    unsafe extern "C" fn on_ready_trampoline(
        user_ctx: *mut c_void,
        status: a11_sys::a11_status_t,
        value: i64,
    ) {
        let res = check_status(status).map(|()| value);
        unsafe { SharedSlot::<i64>::complete_from_raw(user_ctx, res) };
    }
}

impl Future for Int64Future {
    type Output = Result<i64, Error>;

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let this = self.get_mut();
        let raw = &this.raw;
        poll_native(
            &mut this.slot,
            &mut this.completed,
            cx,
            || {
                let mut st = a11_sys::A11_STATUS_OK_VALUE;
                let mut val: i64 = 0;
                if unsafe { a11_sys::a11_future_int64_try_get(raw, &mut st, &mut val) } {
                    Some(check_status(st).map(|()| val))
                } else {
                    None
                }
            },
            |raw_ctx| unsafe {
                a11_sys::a11_future_int64_on_ready(raw, Self::on_ready_trampoline, raw_ctx);
            },
        )
    }
}

impl Drop for Int64Future {
    fn drop(&mut self) {
        if let Some(slot) = &self.slot {
            slot.clear_waker();
        }
        unsafe { a11_sys::a11_future_int64_destroy(&mut self.raw) };
    }
}

/* --- OptionalChunkFuture (a11::Future<std::optional<Chunk>>) ------------ */

/// Native future resolving to `Result<Option<Chunk>, Error>` (`Ok(None)` is EOF).
pub struct OptionalChunkFuture {
    raw: a11_sys::a11_future_optional_chunk_t,
    slot: Option<Arc<SharedSlot<Option<Chunk>>>>,
    completed: bool,
}

unsafe impl Send for OptionalChunkFuture {}

impl OptionalChunkFuture {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_future_optional_chunk_t) -> Self {
        Self {
            raw,
            slot: None,
            completed: false,
        }
    }

    /// Returns `true` if the underlying native future holds valid state.
    pub fn is_valid(&self) -> bool {
        unsafe { a11_sys::a11_future_optional_chunk_valid(&self.raw) }
    }

    /// Returns `true` if the future is already settled.
    pub fn is_ready(&self) -> bool {
        unsafe { a11_sys::a11_future_optional_chunk_is_ready(&self.raw) }
    }

    /// Requests cooperative cancellation on the underlying native future.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_future_optional_chunk_cancel(&self.raw) })
    }

    /// Blocks the current thread or fiber until completion or `timeout`.
    pub fn await_blocking(mut self, timeout: Option<Duration>) -> Result<Option<Chunk>, Error> {
        self.completed = true;
        let mut has_value = false;
        let mut chunk = a11_sys::a11_chunk_t::default();
        check_status(unsafe {
            a11_sys::a11_future_optional_chunk_await(
                &mut self.raw,
                deadline_from_timeout(timeout),
                &mut has_value,
                &mut chunk,
            )
        })?;
        if has_value {
            Ok(Some(unsafe { Chunk::from_raw(chunk) }))
        } else {
            Ok(None)
        }
    }

    unsafe extern "C" fn on_ready_trampoline(
        user_ctx: *mut c_void,
        status: a11_sys::a11_status_t,
        has_value: bool,
        value: *mut a11_sys::a11_chunk_t,
    ) {
        let res = if !a11_sys::a11_status_is_ok(status) {
            if has_value && !value.is_null() {
                unsafe { a11_sys::a11_chunk_destroy(value) };
            }
            Err(Error::from_raw(status))
        } else if has_value && !value.is_null() {
            // Ownership of the initialized a11_chunk_t transfers from C.
            let owned = unsafe { ptr::read(value) };
            Ok(Some(unsafe { Chunk::from_raw(owned) }))
        } else {
            Ok(None)
        };
        unsafe { SharedSlot::<Option<Chunk>>::complete_from_raw(user_ctx, res) };
    }
}

impl Future for OptionalChunkFuture {
    type Output = Result<Option<Chunk>, Error>;

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let this = self.get_mut();
        let raw_ptr: *mut a11_sys::a11_future_optional_chunk_t = &mut this.raw;
        poll_native(
            &mut this.slot,
            &mut this.completed,
            cx,
            || {
                let mut st = a11_sys::A11_STATUS_OK_VALUE;
                let mut has_value = false;
                let mut chunk = a11_sys::a11_chunk_t::default();
                if unsafe {
                    a11_sys::a11_future_optional_chunk_try_take(
                        raw_ptr,
                        &mut st,
                        &mut has_value,
                        &mut chunk,
                    )
                } {
                    if !a11_sys::a11_status_is_ok(st) {
                        Some(Err(Error::from_raw(st)))
                    } else if has_value {
                        Some(Ok(Some(unsafe { Chunk::from_raw(chunk) })))
                    } else {
                        Some(Ok(None))
                    }
                } else {
                    None
                }
            },
            |raw_ctx| unsafe {
                a11_sys::a11_future_optional_chunk_on_ready(
                    raw_ptr,
                    Self::on_ready_trampoline,
                    raw_ctx,
                );
            },
        )
    }
}

impl Drop for OptionalChunkFuture {
    fn drop(&mut self) {
        if let Some(slot) = &self.slot {
            slot.clear_waker();
        }
        unsafe { a11_sys::a11_future_optional_chunk_destroy(&mut self.raw) };
    }
}

/* --- OptionalWireMessageFuture ------------------------------------------ */

/// Native future resolving to `Result<Option<WireMessage>, Error>`.
pub struct OptionalWireMessageFuture {
    raw: a11_sys::a11_future_optional_wire_message_t,
    slot: Option<Arc<SharedSlot<Option<WireMessage>>>>,
    completed: bool,
}

unsafe impl Send for OptionalWireMessageFuture {}

impl OptionalWireMessageFuture {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_future_optional_wire_message_t) -> Self {
        Self {
            raw,
            slot: None,
            completed: false,
        }
    }

    /// Returns `true` if the underlying native future holds valid state.
    pub fn is_valid(&self) -> bool {
        unsafe { a11_sys::a11_future_optional_wire_message_valid(&self.raw) }
    }

    /// Returns `true` if the future is already settled.
    pub fn is_ready(&self) -> bool {
        unsafe { a11_sys::a11_future_optional_wire_message_is_ready(&self.raw) }
    }

    /// Requests cooperative cancellation on the underlying native future.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_future_optional_wire_message_cancel(&self.raw) })
    }

    /// Blocks the current thread or fiber until completion or `timeout`.
    pub fn await_blocking(
        mut self,
        timeout: Option<Duration>,
    ) -> Result<Option<WireMessage>, Error> {
        self.completed = true;
        let mut has_value = false;
        let mut msg = a11_sys::a11_wire_message_t::default();
        check_status(unsafe {
            a11_sys::a11_future_optional_wire_message_await(
                &mut self.raw,
                deadline_from_timeout(timeout),
                &mut has_value,
                &mut msg,
            )
        })?;
        if has_value {
            Ok(Some(unsafe { WireMessage::from_raw(msg) }))
        } else {
            Ok(None)
        }
    }

    unsafe extern "C" fn on_ready_trampoline(
        user_ctx: *mut c_void,
        status: a11_sys::a11_status_t,
        has_value: bool,
        value: *mut a11_sys::a11_wire_message_t,
    ) {
        let res = if !a11_sys::a11_status_is_ok(status) {
            if has_value && !value.is_null() {
                unsafe { a11_sys::a11_wire_message_destroy(value) };
            }
            Err(Error::from_raw(status))
        } else if has_value && !value.is_null() {
            let owned = unsafe { ptr::read(value) };
            Ok(Some(unsafe { WireMessage::from_raw(owned) }))
        } else {
            Ok(None)
        };
        unsafe { SharedSlot::<Option<WireMessage>>::complete_from_raw(user_ctx, res) };
    }
}

impl Future for OptionalWireMessageFuture {
    type Output = Result<Option<WireMessage>, Error>;

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let this = self.get_mut();
        let raw_ptr: *mut a11_sys::a11_future_optional_wire_message_t = &mut this.raw;
        poll_native(
            &mut this.slot,
            &mut this.completed,
            cx,
            || {
                let mut st = a11_sys::A11_STATUS_OK_VALUE;
                let mut has_value = false;
                let mut msg = a11_sys::a11_wire_message_t::default();
                if unsafe {
                    a11_sys::a11_future_optional_wire_message_try_take(
                        raw_ptr,
                        &mut st,
                        &mut has_value,
                        &mut msg,
                    )
                } {
                    if !a11_sys::a11_status_is_ok(st) {
                        Some(Err(Error::from_raw(st)))
                    } else if has_value {
                        Some(Ok(Some(unsafe { WireMessage::from_raw(msg) })))
                    } else {
                        Some(Ok(None))
                    }
                } else {
                    None
                }
            },
            |raw_ctx| unsafe {
                a11_sys::a11_future_optional_wire_message_on_ready(
                    raw_ptr,
                    Self::on_ready_trampoline,
                    raw_ctx,
                );
            },
        )
    }
}

impl Drop for OptionalWireMessageFuture {
    fn drop(&mut self) {
        if let Some(slot) = &self.slot {
            slot.clear_waker();
        }
        unsafe { a11_sys::a11_future_optional_wire_message_destroy(&mut self.raw) };
    }
}

/* --- Http2ClientFuture -------------------------------------------------- */

/// Native future resolving to `Result<Http2Client, Error>`.
pub struct Http2ClientFuture {
    raw: a11_sys::a11_future_http2_client_t,
    slot: Option<Arc<SharedSlot<Http2Client>>>,
    completed: bool,
}

unsafe impl Send for Http2ClientFuture {}

impl Http2ClientFuture {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_future_http2_client_t) -> Self {
        Self {
            raw,
            slot: None,
            completed: false,
        }
    }

    /// Returns `true` if the underlying native future holds valid state.
    pub fn is_valid(&self) -> bool {
        unsafe { a11_sys::a11_future_http2_client_valid(&self.raw) }
    }

    /// Returns `true` if the future is already settled.
    pub fn is_ready(&self) -> bool {
        unsafe { a11_sys::a11_future_http2_client_is_ready(&self.raw) }
    }

    /// Requests cooperative cancellation on the underlying native future.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_future_http2_client_cancel(&self.raw) })
    }

    /// Blocks the current thread or fiber until completion or `timeout`.
    pub fn await_blocking(mut self, timeout: Option<Duration>) -> Result<Http2Client, Error> {
        self.completed = true;
        let mut client = a11_sys::a11_http2_client_t::default();
        check_status(unsafe {
            a11_sys::a11_future_http2_client_await(
                &mut self.raw,
                deadline_from_timeout(timeout),
                &mut client,
            )
        })?;
        Ok(unsafe { Http2Client::from_raw(client) })
    }

    unsafe extern "C" fn on_ready_trampoline(
        user_ctx: *mut c_void,
        status: a11_sys::a11_status_t,
        client: *mut a11_sys::a11_http2_client_t,
    ) {
        let res = if !a11_sys::a11_status_is_ok(status) {
            if !client.is_null() {
                unsafe { a11_sys::a11_http2_client_destroy(client) };
            }
            Err(Error::from_raw(status))
        } else if !client.is_null() {
            let owned = unsafe { ptr::read(client) };
            Ok(unsafe { Http2Client::from_raw(owned) })
        } else {
            Err(Error::new(
                StatusCode::Internal,
                "http2 client future resolved with null client",
            ))
        };
        unsafe { SharedSlot::<Http2Client>::complete_from_raw(user_ctx, res) };
    }
}

impl Future for Http2ClientFuture {
    type Output = Result<Http2Client, Error>;

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let this = self.get_mut();
        let raw_ptr: *mut a11_sys::a11_future_http2_client_t = &mut this.raw;
        poll_native(
            &mut this.slot,
            &mut this.completed,
            cx,
            || {
                if unsafe { a11_sys::a11_future_http2_client_is_ready(raw_ptr) } {
                    let mut client = a11_sys::a11_http2_client_t::default();
                    let st = unsafe {
                        a11_sys::a11_future_http2_client_await(
                            raw_ptr,
                            a11_sys::a11_time_infinite_future(),
                            &mut client,
                        )
                    };
                    Some(check_status(st).map(|()| unsafe { Http2Client::from_raw(client) }))
                } else {
                    None
                }
            },
            |raw_ctx| unsafe {
                a11_sys::a11_future_http2_client_on_ready(
                    raw_ptr,
                    Self::on_ready_trampoline,
                    raw_ctx,
                );
            },
        )
    }
}

impl Drop for Http2ClientFuture {
    fn drop(&mut self) {
        if let Some(slot) = &self.slot {
            slot.clear_waker();
        }
        unsafe { a11_sys::a11_future_http2_client_destroy(&mut self.raw) };
    }
}

/* --- SemaphorePermitFuture ---------------------------------------------- */

/// Native future resolving to `Result<SemaphorePermit, Error>`.
pub struct SemaphorePermitFuture {
    raw: a11_sys::a11_future_semaphore_permit_t,
    slot: Option<Arc<SharedSlot<SemaphorePermit>>>,
    completed: bool,
}

unsafe impl Send for SemaphorePermitFuture {}

impl SemaphorePermitFuture {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_future_semaphore_permit_t) -> Self {
        Self {
            raw,
            slot: None,
            completed: false,
        }
    }

    /// Returns `true` if the underlying native future holds valid state.
    pub fn is_valid(&self) -> bool {
        unsafe { a11_sys::a11_future_semaphore_permit_valid(&self.raw) }
    }

    /// Returns `true` if the future is already settled.
    pub fn is_ready(&self) -> bool {
        unsafe { a11_sys::a11_future_semaphore_permit_is_ready(&self.raw) }
    }

    /// Requests cooperative cancellation on the underlying native future.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_future_semaphore_permit_cancel(&self.raw) })
    }

    /// Blocks the current thread or fiber until completion or `timeout`.
    pub fn await_blocking(mut self, timeout: Option<Duration>) -> Result<SemaphorePermit, Error> {
        self.completed = true;
        let mut permit = a11_sys::a11_semaphore_permit_t::default();
        check_status(unsafe {
            a11_sys::a11_future_semaphore_permit_await(
                &mut self.raw,
                deadline_from_timeout(timeout),
                &mut permit,
            )
        })?;
        Ok(unsafe { SemaphorePermit::from_raw(permit) })
    }

    unsafe extern "C" fn on_ready_trampoline(
        user_ctx: *mut c_void,
        status: a11_sys::a11_status_t,
        permit: *mut a11_sys::a11_semaphore_permit_t,
    ) {
        let res = if !a11_sys::a11_status_is_ok(status) {
            if !permit.is_null() {
                unsafe { a11_sys::a11_semaphore_permit_destroy(permit) };
            }
            Err(Error::from_raw(status))
        } else if !permit.is_null() {
            let owned = unsafe { ptr::read(permit) };
            Ok(unsafe { SemaphorePermit::from_raw(owned) })
        } else {
            Err(Error::new(
                StatusCode::Internal,
                "semaphore permit future resolved with null permit",
            ))
        };
        unsafe { SharedSlot::<SemaphorePermit>::complete_from_raw(user_ctx, res) };
    }
}

impl Future for SemaphorePermitFuture {
    type Output = Result<SemaphorePermit, Error>;

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let this = self.get_mut();
        let raw_ptr: *mut a11_sys::a11_future_semaphore_permit_t = &mut this.raw;
        poll_native(
            &mut this.slot,
            &mut this.completed,
            cx,
            || {
                let mut st = a11_sys::A11_STATUS_OK_VALUE;
                let mut permit = a11_sys::a11_semaphore_permit_t::default();
                if unsafe {
                    a11_sys::a11_future_semaphore_permit_try_take(raw_ptr, &mut st, &mut permit)
                } {
                    Some(check_status(st).map(|()| unsafe { SemaphorePermit::from_raw(permit) }))
                } else {
                    None
                }
            },
            |raw_ctx| unsafe {
                a11_sys::a11_future_semaphore_permit_on_ready(
                    raw_ptr,
                    Self::on_ready_trampoline,
                    raw_ctx,
                );
            },
        )
    }
}

impl Drop for SemaphorePermitFuture {
    fn drop(&mut self) {
        if let Some(slot) = &self.slot {
            slot.clear_waker();
        }
        unsafe { a11_sys::a11_future_semaphore_permit_destroy(&mut self.raw) };
    }
}

/* --- UnitPromise (a11::SharedPromise<a11::Unit>) ------------------------ */

/// Thread-safe promise backing one or more [`UnitFuture`] instances.
pub struct UnitPromise {
    raw: UnsafeCell<a11_sys::a11_promise_unit_t>,
}

unsafe impl Send for UnitPromise {}
unsafe impl Sync for UnitPromise {}

impl UnitPromise {
    /// Creates an unsettled promise.
    pub fn new() -> Result<Self, Error> {
        let mut raw = a11_sys::a11_promise_unit_t::default();
        check_status(unsafe { a11_sys::a11_promise_unit_init(&mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_promise_unit_t) -> Self {
        Self {
            raw: UnsafeCell::new(raw),
        }
    }

    /// Returns a [`UnitFuture`] linked to this promise.
    pub fn future(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_promise_unit_get_future(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Settles the promise with `OK`.
    pub fn set_ok(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_promise_unit_set_ok(self.raw.get()) })
    }

    /// Settles the promise with a structured [`Error`].
    pub fn set_error(&self, err: &Error) -> Result<(), Error> {
        let guard = err.to_raw_guard();
        check_status(unsafe { a11_sys::a11_promise_unit_set_status(self.raw.get(), guard.raw()) })
    }

    /// Settles the promise with a [`Status`] value (`OK` settles cleanly).
    pub fn set_status(&self, status: &Status) -> Result<(), Error> {
        let guard = status.to_raw_guard();
        check_status(unsafe { a11_sys::a11_promise_unit_set_status(self.raw.get(), guard.raw()) })
    }
}

impl Drop for UnitPromise {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_promise_unit_destroy(self.raw.get_mut()) };
    }
}
