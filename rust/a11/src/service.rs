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

use std::cell::UnsafeCell;
use std::ffi::c_void;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::time::Duration;

use crate::actions::ActionRegistry;
use crate::data::WireMessage;
use crate::error::{check_status, Error, StatusCode};
use crate::future::{OptionalWireMessageFuture, UnitFuture, UnitPromise};
use crate::net::WireStream;
use crate::nodes::NodeMap;
use crate::util::{bv, copy_string, deadline_from_timeout, panic_message, sv};

fn settle_callback_promise(promise: UnitPromise, outcome: std::thread::Result<Result<(), Error>>) {
    match outcome {
        Ok(Ok(())) => {
            let _ = promise.set_ok();
        }
        Ok(Err(err)) => {
            let _ = promise.set_error(&err);
        }
        Err(payload) => {
            let err = Error::new(
                StatusCode::Internal,
                format!("callback panicked: {}", panic_message(payload)),
            );
            let _ = promise.set_error(&err);
        }
    }
    drop(promise);
}

unsafe extern "C" fn destroy_boxed<F>(ctx: *mut c_void) {
    if !ctx.is_null() {
        drop(unsafe { Box::from_raw(ctx.cast::<F>()) });
    }
}

struct RawCallback<FnPtr: Copy> {
    func: Option<FnPtr>,
    ctx: *mut c_void,
    destroy: Option<a11_sys::a11_destroy_ctx_fn>,
}

unsafe impl<FnPtr: Copy> Send for RawCallback<FnPtr> {}

impl<FnPtr: Copy> RawCallback<FnPtr> {
    fn empty() -> Self {
        Self {
            func: None,
            ctx: ptr::null_mut(),
            destroy: None,
        }
    }

    fn new<F: Send + Sync + 'static>(func: FnPtr, closure: F) -> Self {
        Self {
            func: Some(func),
            ctx: Box::into_raw(Box::new(closure)).cast::<c_void>(),
            destroy: Some(destroy_boxed::<F>),
        }
    }

    fn into_parts(
        mut self,
    ) -> (
        Option<FnPtr>,
        *mut c_void,
        Option<a11_sys::a11_destroy_ctx_fn>,
    ) {
        let out = (self.func, self.ctx, self.destroy);
        self.func = None;
        self.ctx = ptr::null_mut();
        self.destroy = None;
        out
    }
}

impl<FnPtr: Copy> Drop for RawCallback<FnPtr> {
    fn drop(&mut self) {
        if let Some(destroy) = self.destroy.take() {
            unsafe { destroy(self.ctx) };
            self.ctx = ptr::null_mut();
        }
    }
}

unsafe extern "C" fn session_msg_sync_trampoline<F>(
    ctx: *mut c_void,
    raw_session: *mut a11_sys::a11_session_t,
    raw_stream: *mut a11_sys::a11_wire_stream_t,
    has_message: bool,
    raw_msg: *mut a11_sys::a11_wire_message_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Session, WireStream, Option<WireMessage>) -> Result<(), Error> + Send + Sync + 'static,
{
    let session = unsafe { Session::from_raw(ptr::read(raw_session)) };
    let stream = unsafe { WireStream::from_raw(ptr::read(raw_stream)) };
    let msg = if has_message && !raw_msg.is_null() {
        Some(unsafe { WireMessage::from_raw(ptr::read(raw_msg)) })
    } else {
        None
    };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(msg);
        drop(stream);
        drop(session);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let outcome = catch_unwind(AssertUnwindSafe(|| f(session, stream, msg)));
    settle_callback_promise(promise, outcome);
}

unsafe extern "C" fn session_msg_promise_trampoline<F>(
    ctx: *mut c_void,
    raw_session: *mut a11_sys::a11_session_t,
    raw_stream: *mut a11_sys::a11_wire_stream_t,
    has_message: bool,
    raw_msg: *mut a11_sys::a11_wire_message_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Session, WireStream, Option<WireMessage>, UnitPromise) + Send + Sync + 'static,
{
    let session = unsafe { Session::from_raw(ptr::read(raw_session)) };
    let stream = unsafe { WireStream::from_raw(ptr::read(raw_stream)) };
    let msg = if has_message && !raw_msg.is_null() {
        Some(unsafe { WireMessage::from_raw(ptr::read(raw_msg)) })
    } else {
        None
    };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(msg);
        drop(stream);
        drop(session);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let _ = catch_unwind(AssertUnwindSafe(|| f(session, stream, msg, promise)));
}

unsafe extern "C" fn session_stream_sync_trampoline<F>(
    ctx: *mut c_void,
    raw_session: *mut a11_sys::a11_session_t,
    raw_stream: *mut a11_sys::a11_wire_stream_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Session, WireStream) -> Result<(), Error> + Send + Sync + 'static,
{
    let session = unsafe { Session::from_raw(ptr::read(raw_session)) };
    let stream = unsafe { WireStream::from_raw(ptr::read(raw_stream)) };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(stream);
        drop(session);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let outcome = catch_unwind(AssertUnwindSafe(|| f(session, stream)));
    settle_callback_promise(promise, outcome);
}

unsafe extern "C" fn session_stream_promise_trampoline<F>(
    ctx: *mut c_void,
    raw_session: *mut a11_sys::a11_session_t,
    raw_stream: *mut a11_sys::a11_wire_stream_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Session, WireStream, UnitPromise) + Send + Sync + 'static,
{
    let session = unsafe { Session::from_raw(ptr::read(raw_session)) };
    let stream = unsafe { WireStream::from_raw(ptr::read(raw_stream)) };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(stream);
        drop(session);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let _ = catch_unwind(AssertUnwindSafe(|| f(session, stream, promise)));
}

/// Optional callbacks supplied to [`Session::with_callbacks`].
pub struct SessionCallbacks {
    on_message: RawCallback<a11_sys::a11_on_session_stream_message_fn>,
    on_done: RawCallback<a11_sys::a11_on_session_stream_done_fn>,
}

impl Default for SessionCallbacks {
    fn default() -> Self {
        Self::new()
    }
}

impl SessionCallbacks {
    /// Creates an empty callback set (leaving native defaults active).
    pub fn new() -> Self {
        Self {
            on_message: RawCallback::empty(),
            on_done: RawCallback::empty(),
        }
    }

    /// Sets the per-message callback returning `Result<(), Error>`.
    pub fn on_message<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream, Option<WireMessage>) -> Result<(), Error>
            + Send
            + Sync
            + 'static,
    {
        self.on_message = RawCallback::new(session_msg_sync_trampoline::<F>, f);
        self
    }

    /// Sets a promise-settled per-message callback for asynchronous backpressure.
    pub fn on_message_with_promise<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream, Option<WireMessage>, UnitPromise) + Send + Sync + 'static,
    {
        self.on_message = RawCallback::new(session_msg_promise_trampoline::<F>, f);
        self
    }

    /// Sets the stream completion callback returning `Result<(), Error>`.
    pub fn on_done<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        self.on_done = RawCallback::new(session_stream_sync_trampoline::<F>, f);
        self
    }

    /// Sets a promise-settled stream completion callback.
    pub fn on_done_with_promise<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream, UnitPromise) + Send + Sync + 'static,
    {
        self.on_done = RawCallback::new(session_stream_promise_trampoline::<F>, f);
        self
    }
}

/// Optional callbacks supplied to [`Service::with_callbacks`].
pub struct ServiceCallbacks {
    on_connection: RawCallback<a11_sys::a11_on_service_connection_fn>,
    on_message: RawCallback<a11_sys::a11_on_session_stream_message_fn>,
    on_done: RawCallback<a11_sys::a11_on_session_stream_done_fn>,
}

impl Default for ServiceCallbacks {
    fn default() -> Self {
        Self::new()
    }
}

impl ServiceCallbacks {
    /// Creates an empty callback set (leaving native defaults active).
    pub fn new() -> Self {
        Self {
            on_connection: RawCallback::empty(),
            on_message: RawCallback::empty(),
            on_done: RawCallback::empty(),
        }
    }

    /// Sets the per-connection callback returning `Result<(), Error>`.
    pub fn on_connection<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        self.on_connection = RawCallback::new(session_stream_sync_trampoline::<F>, f);
        self
    }

    /// Sets a promise-settled per-connection callback.
    pub fn on_connection_with_promise<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream, UnitPromise) + Send + Sync + 'static,
    {
        self.on_connection = RawCallback::new(session_stream_promise_trampoline::<F>, f);
        self
    }

    /// Sets the per-message callback for accepted sessions.
    pub fn on_message<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream, Option<WireMessage>) -> Result<(), Error>
            + Send
            + Sync
            + 'static,
    {
        self.on_message = RawCallback::new(session_msg_sync_trampoline::<F>, f);
        self
    }

    /// Sets a promise-settled per-message callback for accepted sessions.
    pub fn on_message_with_promise<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream, Option<WireMessage>, UnitPromise) + Send + Sync + 'static,
    {
        self.on_message = RawCallback::new(session_msg_promise_trampoline::<F>, f);
        self
    }

    /// Sets the per-stream completion callback for accepted sessions.
    pub fn on_done<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        self.on_done = RawCallback::new(session_stream_sync_trampoline::<F>, f);
        self
    }

    /// Sets a promise-settled per-stream completion callback.
    pub fn on_done_with_promise<F>(mut self, f: F) -> Self
    where
        F: Fn(Session, WireStream, UnitPromise) + Send + Sync + 'static,
    {
        self.on_done = RawCallback::new(session_stream_promise_trampoline::<F>, f);
        self
    }
}

/// Bidirectional A11 session backed inline by `a11_session_t`.
pub struct Session {
    raw: UnsafeCell<a11_sys::a11_session_t>,
}

unsafe impl Send for Session {}
unsafe impl Sync for Session {}

impl Session {
    /// Creates a session with optional node map, action registry, and headers.
    pub fn new(
        node_map: Option<&NodeMap>,
        registry: Option<&ActionRegistry>,
        headers: &[(&str, &[u8])],
    ) -> Result<Self, Error> {
        let mut raw_headers = Vec::with_capacity(headers.len());
        for &(k, v) in headers {
            raw_headers.push(a11_sys::a11_kv_bytes_t {
                key: sv(k),
                value: bv(v),
            });
        }
        let hdr_ptr = if raw_headers.is_empty() {
            ptr::null()
        } else {
            raw_headers.as_ptr()
        };
        let mut raw = a11_sys::a11_session_t::default();
        check_status(unsafe {
            a11_sys::a11_session_init(
                node_map.map_or(ptr::null(), NodeMap::as_raw),
                registry.map_or(ptr::null(), ActionRegistry::as_raw),
                hdr_ptr,
                raw_headers.len(),
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Creates a session with custom stream message and completion callbacks.
    pub fn with_callbacks(
        node_map: Option<&NodeMap>,
        registry: Option<&ActionRegistry>,
        headers: &[(&str, &[u8])],
        callbacks: SessionCallbacks,
    ) -> Result<Self, Error> {
        let mut raw_headers = Vec::with_capacity(headers.len());
        for &(k, v) in headers {
            raw_headers.push(a11_sys::a11_kv_bytes_t {
                key: sv(k),
                value: bv(v),
            });
        }
        let hdr_ptr = if raw_headers.is_empty() {
            ptr::null()
        } else {
            raw_headers.as_ptr()
        };
        let (on_msg, on_msg_ctx, on_msg_destroy) = callbacks.on_message.into_parts();
        let (on_done, on_done_ctx, on_done_destroy) = callbacks.on_done.into_parts();
        let mut raw = a11_sys::a11_session_t::default();
        check_status(unsafe {
            a11_sys::a11_session_init_with_callbacks(
                node_map.map_or(ptr::null(), NodeMap::as_raw),
                registry.map_or(ptr::null(), ActionRegistry::as_raw),
                hdr_ptr,
                raw_headers.len(),
                on_msg,
                on_msg_ctx,
                on_msg_destroy,
                on_done,
                on_done_ctx,
                on_done_destroy,
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_session_t) -> Self {
        Self {
            raw: UnsafeCell::new(raw),
        }
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_session_t {
        self.raw.get()
    }

    /// Dispatches an inbound [`WireMessage`] through the session's native
    /// action and fragment router.
    pub fn dispatch_wire_message(
        &self,
        message: &WireMessage,
        stream: Option<&WireStream>,
    ) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_session_dispatch_wire_message(
                self.raw.get(),
                message.as_raw(),
                stream.map_or(ptr::null(), WireStream::as_raw),
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Returns this session's identifier.
    pub fn id(&self) -> Result<String, Error> {
        copy_string(|dst, cap, out_len| unsafe {
            a11_sys::a11_session_get_id_copy(self.raw.get(), dst, cap, out_len)
        })
    }

    /// Sets the session deadline (`None` for infinite future).
    pub fn set_deadline(&self, timeout: Option<Duration>) -> Result<(), Error> {
        check_status(unsafe {
            a11_sys::a11_session_set_deadline(self.raw.get(), deadline_from_timeout(timeout))
        })
    }

    /// Attaches a [`WireStream`] in start (`accept_mode = false`) or accept mode.
    pub fn add_stream(&self, stream: &WireStream, accept_mode: bool) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_session_add_stream(self.raw.get(), stream.as_raw(), accept_mode, &mut fut)
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Initiates graceful outbound half-close on the session.
    pub fn half_close(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_session_half_close(self.raw.get()) })
    }

    /// Returns a future that settles when the session completes.
    pub fn done(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_session_done(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Aborts the session with a terminal error status.
    pub fn abort(&self, err: &Error) -> Result<(), Error> {
        let guard = err.to_raw_guard();
        check_status(unsafe { a11_sys::a11_session_abort(self.raw.get(), guard.raw()) })
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_session_destroy(self.raw.get_mut()) };
    }
}

/// Session supporting explicit raw [`WireMessage`] send/receive.
pub struct SessionWithRecv {
    raw: UnsafeCell<a11_sys::a11_session_with_recv_t>,
}

unsafe impl Send for SessionWithRecv {}
unsafe impl Sync for SessionWithRecv {}

impl SessionWithRecv {
    /// Creates a `SessionWithRecv` with optional node map and action registry.
    pub fn new(
        node_map: Option<&NodeMap>,
        registry: Option<&ActionRegistry>,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_session_with_recv_t::default();
        check_status(unsafe {
            a11_sys::a11_session_with_recv_init(
                node_map.map_or(ptr::null(), NodeMap::as_raw),
                registry.map_or(ptr::null(), ActionRegistry::as_raw),
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Attaches a [`WireStream`] in start or accept mode.
    pub fn add_stream(&self, stream: &WireStream, accept_mode: bool) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_session_with_recv_add_stream(
                self.raw.get(),
                stream.as_raw(),
                accept_mode,
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Sends a [`WireMessage`] over the session.
    pub fn send(&self, message: &WireMessage) -> Result<(), Error> {
        check_status(unsafe {
            a11_sys::a11_session_with_recv_send(self.raw.get(), message.as_raw())
        })
    }

    /// Receives the next [`WireMessage`] (`Ok(None)` indicates EOF).
    pub fn recv(&self) -> Result<OptionalWireMessageFuture, Error> {
        let mut fut = a11_sys::a11_future_optional_wire_message_t::default();
        check_status(unsafe { a11_sys::a11_session_with_recv_recv(self.raw.get(), &mut fut) })?;
        Ok(unsafe { OptionalWireMessageFuture::from_raw(fut) })
    }

    /// Initiates graceful outbound half-close.
    pub fn half_close(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_session_with_recv_half_close(self.raw.get()) })
    }

    /// Returns a future that settles when the session completes.
    pub fn done(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_session_with_recv_done(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }
}

impl Drop for SessionWithRecv {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_session_with_recv_destroy(self.raw.get_mut()) };
    }
}

/// Multi-session action service backed inline by `a11_service_t`.
pub struct Service {
    raw: UnsafeCell<a11_sys::a11_service_t>,
}

unsafe impl Send for Service {}
unsafe impl Sync for Service {}

impl Service {
    /// Creates a service backed by `registry` and an optional shared [`NodeMap`].
    pub fn new(
        registry: &ActionRegistry,
        shared_node_map: Option<&NodeMap>,
        auto_half_close_on_peer_close: bool,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_service_t::default();
        check_status(unsafe {
            a11_sys::a11_service_init(
                registry.as_raw(),
                shared_node_map.map_or(ptr::null(), NodeMap::as_raw),
                auto_half_close_on_peer_close,
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Creates a service with custom connection, message, and stream-done
    /// callbacks.
    pub fn with_callbacks(
        registry: &ActionRegistry,
        shared_node_map: Option<&NodeMap>,
        auto_half_close_on_peer_close: bool,
        callbacks: ServiceCallbacks,
    ) -> Result<Self, Error> {
        let (on_conn, on_conn_ctx, on_conn_destroy) = callbacks.on_connection.into_parts();
        let (on_msg, on_msg_ctx, on_msg_destroy) = callbacks.on_message.into_parts();
        let (on_done, on_done_ctx, on_done_destroy) = callbacks.on_done.into_parts();
        let mut raw = a11_sys::a11_service_t::default();
        check_status(unsafe {
            a11_sys::a11_service_init_with_callbacks(
                registry.as_raw(),
                shared_node_map.map_or(ptr::null(), NodeMap::as_raw),
                auto_half_close_on_peer_close,
                on_conn,
                on_conn_ctx,
                on_conn_destroy,
                on_msg,
                on_msg_ctx,
                on_msg_destroy,
                on_done,
                on_done_ctx,
                on_done_destroy,
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_service_t {
        self.raw.get()
    }

    /// Serves a single accepted or initiated [`WireStream`].
    pub fn serve(&self, stream: &WireStream, accept_mode: bool) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_service_serve(self.raw.get(), stream.as_raw(), accept_mode, &mut fut)
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Returns a human-readable description of registered actions matching
    /// `action_name` and `query`.
    pub fn describe(&self, action_name: &str, query: &str) -> Result<String, Error> {
        copy_string(|dst, cap, out_len| unsafe {
            a11_sys::a11_service_describe_copy(
                self.raw.get(),
                sv(action_name),
                sv(query),
                dst,
                cap,
                out_len,
            )
        })
    }

    /// Returns the number of currently active sessions.
    pub fn session_count(&self) -> usize {
        unsafe { a11_sys::a11_service_session_count(self.raw.get()) }
    }

    /// Stops accepting new sessions while allowing active sessions to finish.
    pub fn stop_accepting(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_service_stop_accepting(self.raw.get()) })
    }

    /// Aborts all active sessions with `err`.
    pub fn abort(&self, err: &Error) -> Result<(), Error> {
        let guard = err.to_raw_guard();
        check_status(unsafe { a11_sys::a11_service_abort(self.raw.get(), guard.raw()) })
    }
}

impl Drop for Service {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_service_destroy(self.raw.get_mut()) };
    }
}
