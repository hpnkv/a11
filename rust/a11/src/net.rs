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

use crate::buffer::Buffer;
use crate::data::WireMessage;
use crate::error::{check_status, Error, StatusCode};
use crate::future::{Http2ClientFuture, UnitFuture, UnitPromise};
use crate::service::Service;
use crate::util::{
    bv, copy_string, duration_to_nanos, owned_string_into_string, panic_message, sv,
};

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

unsafe extern "C" fn wire_msg_sync_trampoline<F>(
    ctx: *mut c_void,
    has_message: bool,
    raw_msg: *mut a11_sys::a11_wire_message_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Option<WireMessage>) -> Result<(), Error> + Send + Sync + 'static,
{
    let msg = if has_message && !raw_msg.is_null() {
        Some(unsafe { WireMessage::from_raw(ptr::read(raw_msg)) })
    } else {
        None
    };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(msg);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let outcome = catch_unwind(AssertUnwindSafe(|| f(msg)));
    settle_callback_promise(promise, outcome);
}

unsafe extern "C" fn wire_msg_promise_trampoline<F>(
    ctx: *mut c_void,
    has_message: bool,
    raw_msg: *mut a11_sys::a11_wire_message_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Option<WireMessage>, UnitPromise) + Send + Sync + 'static,
{
    let msg = if has_message && !raw_msg.is_null() {
        Some(unsafe { WireMessage::from_raw(ptr::read(raw_msg)) })
    } else {
        None
    };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(msg);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let _ = catch_unwind(AssertUnwindSafe(|| f(msg, promise)));
}

unsafe extern "C" fn wire_done_sync_trampoline<F>(
    ctx: *mut c_void,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn() -> Result<(), Error> + Send + Sync + 'static,
{
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let outcome = catch_unwind(AssertUnwindSafe(f));
    settle_callback_promise(promise, outcome);
}

unsafe extern "C" fn wire_done_promise_trampoline<F>(
    ctx: *mut c_void,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(UnitPromise) + Send + Sync + 'static,
{
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let _ = catch_unwind(AssertUnwindSafe(|| f(promise)));
}

unsafe extern "C" fn on_stream_sync_trampoline<F>(
    ctx: *mut c_void,
    raw_stream: *mut a11_sys::a11_wire_stream_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(WireStream) -> Result<(), Error> + Send + Sync + 'static,
{
    let stream = unsafe { WireStream::from_raw(ptr::read(raw_stream)) };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(stream);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let outcome = catch_unwind(AssertUnwindSafe(|| f(stream)));
    settle_callback_promise(promise, outcome);
}

unsafe extern "C" fn on_stream_promise_trampoline<F>(
    ctx: *mut c_void,
    raw_stream: *mut a11_sys::a11_wire_stream_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(WireStream, UnitPromise) + Send + Sync + 'static,
{
    let stream = unsafe { WireStream::from_raw(ptr::read(raw_stream)) };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if ctx.is_null() {
        drop(stream);
        let _ = promise.set_ok();
        return;
    }
    let f = unsafe { &*ctx.cast::<F>() };
    let _ = catch_unwind(AssertUnwindSafe(|| f(stream, promise)));
}

/// Compression algorithm for [`WireStream::compressing`].
#[repr(i32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum CompressionAlgorithm {
    None = a11_sys::A11_COMPRESS_NONE,
    Auto = a11_sys::A11_COMPRESS_AUTO,
    Zstd = a11_sys::A11_COMPRESS_ZSTD,
    Gzip = a11_sys::A11_COMPRESS_GZIP,
}

/// HTTP protocol preference for [`Http2Client::connect_url`].
#[repr(i32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum HttpProtocolPreference {
    Auto = a11_sys::A11_HTTP_PROTO_AUTO,
    Http11 = a11_sys::A11_HTTP_PROTO_H11,
    Http2 = a11_sys::A11_HTTP_PROTO_H2,
    Http3 = a11_sys::A11_HTTP_PROTO_H3,
}

/// Response returned by [`Http2Client::request`].
#[derive(Debug)]
pub struct HttpResponse {
    pub status_code: i32,
    pub body: Buffer,
    pub protocol: String,
}

/// Bidirectional wire stream backed inline by `a11_wire_stream_t`.
pub struct WireStream {
    raw: UnsafeCell<a11_sys::a11_wire_stream_t>,
}

unsafe impl Send for WireStream {}
unsafe impl Sync for WireStream {}

impl WireStream {
    /// Creates a connected pair of in-process wire streams.
    pub fn in_process_pair() -> Result<(Self, Self), Error> {
        let mut first = a11_sys::a11_wire_stream_t::default();
        let mut second = a11_sys::a11_wire_stream_t::default();
        check_status(unsafe {
            a11_sys::a11_in_process_wire_stream_create_pair(&mut first, &mut second)
        })?;
        Ok((
            Self {
                raw: UnsafeCell::new(first),
            },
            Self {
                raw: UnsafeCell::new(second),
            },
        ))
    }

    /// Connects a WebSocket client wire stream to `url`.
    pub fn connect_websocket(
        url: &str,
        ca_pem_file: Option<&str>,
        verify_peer: bool,
    ) -> Result<Self, Error> {
        let mut out = a11_sys::a11_wire_stream_t::default();
        check_status(unsafe {
            a11_sys::a11_websocket_wire_stream_create_client(
                sv(url),
                sv(ca_pem_file.unwrap_or("")),
                verify_peer,
                &mut out,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(out),
        })
    }

    /// Connects a TCP client wire stream to `host:port`.
    pub fn connect_tcp(host: &str, port: u16, compact_envelopes: bool) -> Result<Self, Error> {
        let mut out = a11_sys::a11_wire_stream_t::default();
        check_status(unsafe {
            a11_sys::a11_tcp_wire_stream_create_client(sv(host), port, compact_envelopes, &mut out)
        })?;
        Ok(Self {
            raw: UnsafeCell::new(out),
        })
    }

    /// Connects a UDP client wire stream to `host:port`.
    pub fn connect_udp(
        host: &str,
        port: u16,
        reliable: bool,
        compact_envelopes: bool,
    ) -> Result<Self, Error> {
        let mut out = a11_sys::a11_wire_stream_t::default();
        check_status(unsafe {
            a11_sys::a11_udp_wire_stream_create_client(
                sv(host),
                port,
                reliable,
                compact_envelopes,
                &mut out,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(out),
        })
    }

    /// Connects an HTTP/SSE client wire stream to `url`.
    pub fn connect_http_sse(
        url: &str,
        ca_pem_file: Option<&str>,
        verify_peer: bool,
        streamed_outbound: bool,
    ) -> Result<Self, Error> {
        let mut out = a11_sys::a11_wire_stream_t::default();
        check_status(unsafe {
            a11_sys::a11_http_sse_client_wire_stream_create(
                sv(url),
                sv(ca_pem_file.unwrap_or("")),
                verify_peer,
                streamed_outbound,
                &mut out,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(out),
        })
    }

    /// Connects a WebRTC data-channel wire stream through `signalling`.
    pub fn connect_webrtc(
        identity: &str,
        peer_identity: &str,
        signalling: &SignallingService,
    ) -> Result<Self, Error> {
        let mut out = a11_sys::a11_wire_stream_t::default();
        check_status(unsafe {
            a11_sys::a11_webrtc_wire_stream_create_client(
                sv(identity),
                sv(peer_identity),
                signalling.as_raw(),
                &mut out,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(out),
        })
    }

    /// Wraps `inner` with transport-level compression.
    pub fn compressing(
        inner: &WireStream,
        algorithm: CompressionAlgorithm,
        streaming_mode: bool,
    ) -> Result<Self, Error> {
        let mut out = a11_sys::a11_wire_stream_t::default();
        check_status(unsafe {
            a11_sys::a11_compressing_wire_stream_create(
                inner.as_raw(),
                algorithm as i32,
                streaming_mode,
                &mut out,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(out),
        })
    }

    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_wire_stream_t) -> Self {
        Self {
            raw: UnsafeCell::new(raw),
        }
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_wire_stream_t {
        self.raw.get()
    }

    /// Returns the stream's identifier.
    pub fn id(&self) -> Result<String, Error> {
        copy_string(|dst, cap, out_len| unsafe {
            a11_sys::a11_wire_stream_get_id_copy(self.raw.get(), dst, cap, out_len)
        })
    }

    /// Sends a [`WireMessage`] over the stream.
    pub fn send(&self, message: &WireMessage) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_wire_stream_send(self.raw.get(), message.as_raw()) })
    }

    /// Starts the stream as initiator with message and completion callbacks.
    pub fn start<M, D>(&self, on_message: M, on_done: D) -> Result<UnitFuture, Error>
    where
        M: Fn(Option<WireMessage>) -> Result<(), Error> + Send + Sync + 'static,
        D: Fn() -> Result<(), Error> + Send + Sync + 'static,
    {
        let msg_ctx = Box::into_raw(Box::new(on_message)).cast::<c_void>();
        let done_ctx = Box::into_raw(Box::new(on_done)).cast::<c_void>();
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_wire_stream_start(
                self.raw.get(),
                Some(wire_msg_sync_trampoline::<M>),
                msg_ctx,
                Some(destroy_boxed::<M>),
                Some(wire_done_sync_trampoline::<D>),
                done_ctx,
                Some(destroy_boxed::<D>),
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Starts the stream as initiator with promise-settled callbacks for
    /// asynchronous backpressure.
    pub fn start_with_promises<M, D>(&self, on_message: M, on_done: D) -> Result<UnitFuture, Error>
    where
        M: Fn(Option<WireMessage>, UnitPromise) + Send + Sync + 'static,
        D: Fn(UnitPromise) + Send + Sync + 'static,
    {
        let msg_ctx = Box::into_raw(Box::new(on_message)).cast::<c_void>();
        let done_ctx = Box::into_raw(Box::new(on_done)).cast::<c_void>();
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_wire_stream_start(
                self.raw.get(),
                Some(wire_msg_promise_trampoline::<M>),
                msg_ctx,
                Some(destroy_boxed::<M>),
                Some(wire_done_promise_trampoline::<D>),
                done_ctx,
                Some(destroy_boxed::<D>),
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Accepts the stream as responder with message and completion callbacks.
    pub fn accept<M, D>(&self, on_message: M, on_done: D) -> Result<UnitFuture, Error>
    where
        M: Fn(Option<WireMessage>) -> Result<(), Error> + Send + Sync + 'static,
        D: Fn() -> Result<(), Error> + Send + Sync + 'static,
    {
        let msg_ctx = Box::into_raw(Box::new(on_message)).cast::<c_void>();
        let done_ctx = Box::into_raw(Box::new(on_done)).cast::<c_void>();
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_wire_stream_accept(
                self.raw.get(),
                Some(wire_msg_sync_trampoline::<M>),
                msg_ctx,
                Some(destroy_boxed::<M>),
                Some(wire_done_sync_trampoline::<D>),
                done_ctx,
                Some(destroy_boxed::<D>),
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Accepts the stream as responder with promise-settled callbacks for
    /// asynchronous backpressure.
    pub fn accept_with_promises<M, D>(&self, on_message: M, on_done: D) -> Result<UnitFuture, Error>
    where
        M: Fn(Option<WireMessage>, UnitPromise) + Send + Sync + 'static,
        D: Fn(UnitPromise) + Send + Sync + 'static,
    {
        let msg_ctx = Box::into_raw(Box::new(on_message)).cast::<c_void>();
        let done_ctx = Box::into_raw(Box::new(on_done)).cast::<c_void>();
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_wire_stream_accept(
                self.raw.get(),
                Some(wire_msg_promise_trampoline::<M>),
                msg_ctx,
                Some(destroy_boxed::<M>),
                Some(wire_done_promise_trampoline::<D>),
                done_ctx,
                Some(destroy_boxed::<D>),
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Sends an outbound half-close on the stream.
    pub fn half_close(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_wire_stream_half_close(self.raw.get()) })
    }

    /// Waits for all queued outbound messages to drain (call after [`Self::half_close`]).
    pub fn drain_outgoing(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_wire_stream_drain_outgoing(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Aborts the stream with `err`.
    pub fn abort(&self, err: &Error) -> Result<(), Error> {
        let guard = err.to_raw_guard();
        check_status(unsafe { a11_sys::a11_wire_stream_abort(self.raw.get(), guard.raw()) })
    }
}

impl Drop for WireStream {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_wire_stream_destroy(self.raw.get_mut()) };
    }
}

/// WebSocket transport server accepting streams into a [`Service`].
pub struct WebSocketServer {
    raw: UnsafeCell<a11_sys::a11_websocket_wire_server_t>,
    bound_port: u16,
}

unsafe impl Send for WebSocketServer {}
unsafe impl Sync for WebSocketServer {}

impl WebSocketServer {
    /// Starts a WebSocket server bound to `bind_address:port` (pass `0` for an
    /// ephemeral port).
    pub fn start(
        service: &Service,
        bind_address: &str,
        port: u16,
        cert_pem_file: Option<&str>,
        key_pem_file: Option<&str>,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_websocket_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_websocket_wire_server_create(
                service.as_raw(),
                sv(bind_address),
                port,
                sv(cert_pem_file.unwrap_or("")),
                sv(key_pem_file.unwrap_or("")),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Starts a WebSocket server invoking `on_stream` for each accepted stream.
    pub fn with_handler<F>(
        bind_address: &str,
        port: u16,
        cert_pem_file: Option<&str>,
        key_pem_file: Option<&str>,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_websocket_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_websocket_wire_server_create_with_handler(
                sv(bind_address),
                port,
                sv(cert_pem_file.unwrap_or("")),
                sv(key_pem_file.unwrap_or("")),
                on_stream_sync_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Starts a WebSocket server with a promise-settled stream handler.
    pub fn with_promise_handler<F>(
        bind_address: &str,
        port: u16,
        cert_pem_file: Option<&str>,
        key_pem_file: Option<&str>,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream, UnitPromise) + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_websocket_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_websocket_wire_server_create_with_handler(
                sv(bind_address),
                port,
                sv(cert_pem_file.unwrap_or("")),
                sv(key_pem_file.unwrap_or("")),
                on_stream_promise_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Returns the TCP port the server is listening on.
    pub fn port(&self) -> u16 {
        self.bound_port
    }

    /// Stops accepting connections and closes the listening socket.
    pub fn stop(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_websocket_wire_server_stop(self.raw.get()) })
    }
}

impl Drop for WebSocketServer {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_websocket_wire_server_destroy(self.raw.get_mut()) };
    }
}

/// HTTP/SSE transport server accepting streams into a [`Service`].
pub struct HttpSseServer {
    raw: UnsafeCell<a11_sys::a11_http_sse_server_t>,
    bound_port: u16,
}

unsafe impl Send for HttpSseServer {}
unsafe impl Sync for HttpSseServer {}

impl HttpSseServer {
    /// Starts an HTTP/SSE server bound to `bind_address:port` (pass `0` for an
    /// ephemeral port).
    pub fn start(
        service: &Service,
        bind_address: &str,
        port: u16,
        cert_pem_file: Option<&str>,
        key_pem_file: Option<&str>,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_http_sse_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_http_sse_server_create(
                service.as_raw(),
                sv(bind_address),
                port,
                sv(cert_pem_file.unwrap_or("")),
                sv(key_pem_file.unwrap_or("")),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Returns the TCP port the server is listening on.
    pub fn port(&self) -> u16 {
        self.bound_port
    }

    /// Starts an HTTP/SSE server invoking `on_stream` for each accepted stream.
    pub fn with_handler<F>(
        bind_address: &str,
        port: u16,
        cert_pem_file: Option<&str>,
        key_pem_file: Option<&str>,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_http_sse_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_http_sse_server_create_with_handler(
                sv(bind_address),
                port,
                sv(cert_pem_file.unwrap_or("")),
                sv(key_pem_file.unwrap_or("")),
                on_stream_sync_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Starts an HTTP/SSE server with a promise-settled stream handler.
    pub fn with_promise_handler<F>(
        bind_address: &str,
        port: u16,
        cert_pem_file: Option<&str>,
        key_pem_file: Option<&str>,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream, UnitPromise) + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_http_sse_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_http_sse_server_create_with_handler(
                sv(bind_address),
                port,
                sv(cert_pem_file.unwrap_or("")),
                sv(key_pem_file.unwrap_or("")),
                on_stream_promise_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Stops the HTTP/SSE server.
    pub fn stop(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_http_sse_server_stop(self.raw.get()) })
    }
}

impl Drop for HttpSseServer {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_http_sse_server_destroy(self.raw.get_mut()) };
    }
}

/// TCP transport server accepting streams into a [`Service`].
pub struct TcpServer {
    raw: UnsafeCell<a11_sys::a11_tcp_wire_server_t>,
    bound_port: u16,
}

unsafe impl Send for TcpServer {}
unsafe impl Sync for TcpServer {}

impl TcpServer {
    /// Binds a TCP transport server to `bind_address:port` (`0` picks an
    /// ephemeral port).
    pub fn bind(
        service: &Service,
        bind_address: &str,
        port: u16,
        compact_envelopes: bool,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_tcp_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_tcp_wire_server_create(
                service.as_raw(),
                sv(bind_address),
                port,
                compact_envelopes,
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Binds a TCP server invoking `on_stream` for each accepted stream.
    pub fn with_handler<F>(
        bind_address: &str,
        port: u16,
        compact_envelopes: bool,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_tcp_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_tcp_wire_server_create_with_handler(
                sv(bind_address),
                port,
                compact_envelopes,
                on_stream_sync_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Binds a TCP server with a promise-settled stream handler.
    pub fn with_promise_handler<F>(
        bind_address: &str,
        port: u16,
        compact_envelopes: bool,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream, UnitPromise) + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_tcp_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_tcp_wire_server_create_with_handler(
                sv(bind_address),
                port,
                compact_envelopes,
                on_stream_promise_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Returns the listening TCP port.
    pub fn port(&self) -> u16 {
        self.bound_port
    }

    /// Stops accepting connections and closes the listening socket.
    pub fn stop(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_tcp_wire_server_stop(self.raw.get()) })
    }
}

impl Drop for TcpServer {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_tcp_wire_server_destroy(self.raw.get_mut()) };
    }
}

/// UDP transport server accepting streams into a [`Service`].
pub struct UdpServer {
    raw: UnsafeCell<a11_sys::a11_udp_wire_server_t>,
    bound_port: u16,
}

unsafe impl Send for UdpServer {}
unsafe impl Sync for UdpServer {}

impl UdpServer {
    /// Binds a UDP transport server to `bind_address:port` (`0` picks an
    /// ephemeral port).
    pub fn bind(
        service: &Service,
        bind_address: &str,
        port: u16,
        reliable: bool,
        compact_envelopes: bool,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_udp_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_udp_wire_server_create(
                service.as_raw(),
                sv(bind_address),
                port,
                reliable,
                compact_envelopes,
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Binds a UDP server invoking `on_stream` for each accepted stream.
    pub fn with_handler<F>(
        bind_address: &str,
        port: u16,
        reliable: bool,
        compact_envelopes: bool,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_udp_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_udp_wire_server_create_with_handler(
                sv(bind_address),
                port,
                reliable,
                compact_envelopes,
                on_stream_sync_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Binds a UDP server with a promise-settled stream handler.
    pub fn with_promise_handler<F>(
        bind_address: &str,
        port: u16,
        reliable: bool,
        compact_envelopes: bool,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream, UnitPromise) + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_udp_wire_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_udp_wire_server_create_with_handler(
                sv(bind_address),
                port,
                reliable,
                compact_envelopes,
                on_stream_promise_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Returns the bound UDP port.
    pub fn port(&self) -> u16 {
        self.bound_port
    }

    /// Stops the UDP transport server.
    pub fn stop(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_udp_wire_server_stop(self.raw.get()) })
    }
}

impl Drop for UdpServer {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_udp_wire_server_destroy(self.raw.get_mut()) };
    }
}

/// HTTP/1.1, HTTP/2, and HTTP/3 client backed inline by `a11_http2_client_t`.
pub struct Http2Client {
    raw: UnsafeCell<a11_sys::a11_http2_client_t>,
}

unsafe impl Send for Http2Client {}
unsafe impl Sync for Http2Client {}

impl Http2Client {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_http2_client_t) -> Self {
        Self {
            raw: UnsafeCell::new(raw),
        }
    }

    /// Connects asynchronously to `url` using the specified protocol preference.
    pub fn connect_url(
        url: &str,
        protocol_preference: HttpProtocolPreference,
        ca_pem_file: Option<&str>,
        verify_peer: bool,
    ) -> Result<Http2ClientFuture, Error> {
        let mut fut = a11_sys::a11_future_http2_client_t::default();
        check_status(unsafe {
            a11_sys::a11_http2_client_connect_url(
                sv(url),
                protocol_preference as i32,
                sv(ca_pem_file.unwrap_or("")),
                verify_peer,
                &mut fut,
            )
        })?;
        Ok(unsafe { Http2ClientFuture::from_raw(fut) })
    }

    /// Returns the negotiated HTTP protocol string (such as `"http/1.1"` or `"h2"`).
    pub fn protocol(&self) -> Result<String, Error> {
        copy_string(|dst, cap, out_len| unsafe {
            a11_sys::a11_http2_client_protocol_copy(self.raw.get(), dst, cap, out_len)
        })
    }

    /// Executes an HTTP request and returns the buffered response.
    pub fn request(
        &self,
        method: &str,
        path: &str,
        headers: &[(&str, &str)],
        body: &[u8],
        timeout: Option<Duration>,
    ) -> Result<HttpResponse, Error> {
        let mut raw_headers = Vec::with_capacity(headers.len());
        for &(k, v) in headers {
            raw_headers.push(a11_sys::a11_kv_string_t {
                key: sv(k),
                value: sv(v),
            });
        }
        let hdr_ptr = if raw_headers.is_empty() {
            ptr::null()
        } else {
            raw_headers.as_ptr()
        };
        let timeout_nanos = timeout.map_or(0, duration_to_nanos);
        let mut raw_resp = a11_sys::a11_http_response_t::default();
        check_status(unsafe {
            a11_sys::a11_http2_client_request(
                self.raw.get(),
                sv(method),
                sv(path),
                hdr_ptr,
                raw_headers.len(),
                bv(body),
                timeout_nanos,
                &mut raw_resp,
            )
        })?;
        let protocol = unsafe { owned_string_into_string(&mut raw_resp.protocol) };
        let body = unsafe { Buffer::from_raw(raw_resp.body) };
        Ok(HttpResponse {
            status_code: raw_resp.status_code,
            body,
            protocol,
        })
    }

    /// Closes the underlying connection.
    pub fn close(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_http2_client_close(self.raw.get()) })
    }
}

impl Drop for Http2Client {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_http2_client_destroy(self.raw.get_mut()) };
    }
}

/// In-process WebRTC signalling coordinator backed inline by
/// `a11_signalling_service_t`.
pub struct SignallingService {
    raw: a11_sys::a11_signalling_service_t,
}

unsafe impl Send for SignallingService {}
unsafe impl Sync for SignallingService {}

impl SignallingService {
    /// Creates an in-process signalling service.
    pub fn new() -> Result<Self, Error> {
        let mut raw = a11_sys::a11_signalling_service_t::default();
        check_status(unsafe { a11_sys::a11_signalling_service_init(&mut raw) })?;
        Ok(Self { raw })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_signalling_service_t {
        &self.raw
    }
}

impl Drop for SignallingService {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_signalling_service_destroy(&mut self.raw) };
    }
}

/// WebSocket server exposing a [`SignallingService`] over the network.
pub struct WebSocketSignallingServer {
    raw: UnsafeCell<a11_sys::a11_websocket_signalling_server_t>,
    bound_port: u16,
}

unsafe impl Send for WebSocketSignallingServer {}
unsafe impl Sync for WebSocketSignallingServer {}

impl WebSocketSignallingServer {
    /// Starts a WebSocket signalling server bound to `bind_address:port`.
    pub fn start(
        service: &SignallingService,
        bind_address: &str,
        port: u16,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_websocket_signalling_server_t::default();
        let mut bound_port: u16 = 0;
        check_status(unsafe {
            a11_sys::a11_websocket_signalling_server_create(
                service.as_raw(),
                sv(bind_address),
                port,
                &mut raw,
                &mut bound_port,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
            bound_port,
        })
    }

    /// Returns the listening TCP port.
    pub fn port(&self) -> u16 {
        self.bound_port
    }

    /// Stops the signalling server.
    pub fn stop(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_websocket_signalling_server_stop(self.raw.get()) })
    }
}

impl Drop for WebSocketSignallingServer {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_websocket_signalling_server_destroy(self.raw.get_mut()) };
    }
}

/// WebRTC transport server accepting data channels into a [`Service`].
pub struct WebRtcServer {
    raw: UnsafeCell<a11_sys::a11_webrtc_wire_server_t>,
}

unsafe impl Send for WebRtcServer {}
unsafe impl Sync for WebRtcServer {}

impl WebRtcServer {
    /// Starts a WebRTC server registered under `identity` on `signalling`.
    pub fn start(
        identity: &str,
        signalling: &SignallingService,
        service: &Service,
    ) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_webrtc_wire_server_t::default();
        check_status(unsafe {
            a11_sys::a11_webrtc_wire_server_create(
                sv(identity),
                signalling.as_raw(),
                service.as_raw(),
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Starts a WebRTC server invoking `on_stream` for each accepted stream.
    pub fn with_handler<F>(
        identity: &str,
        signalling: &SignallingService,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream) -> Result<(), Error> + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_webrtc_wire_server_t::default();
        check_status(unsafe {
            a11_sys::a11_webrtc_wire_server_create_with_handler(
                sv(identity),
                signalling.as_raw(),
                on_stream_sync_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Starts a WebRTC server with a promise-settled stream handler.
    pub fn with_promise_handler<F>(
        identity: &str,
        signalling: &SignallingService,
        on_stream: F,
    ) -> Result<Self, Error>
    where
        F: Fn(WireStream, UnitPromise) + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(on_stream)).cast::<c_void>();
        let mut raw = a11_sys::a11_webrtc_wire_server_t::default();
        check_status(unsafe {
            a11_sys::a11_webrtc_wire_server_create_with_handler(
                sv(identity),
                signalling.as_raw(),
                on_stream_promise_trampoline::<F>,
                ctx,
                Some(destroy_boxed::<F>),
                &mut raw,
            )
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Stops the WebRTC server.
    pub fn stop(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_webrtc_wire_server_stop(self.raw.get()) })
    }
}

impl Drop for WebRtcServer {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_webrtc_wire_server_destroy(self.raw.get_mut()) };
    }
}
