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
use std::future::Future;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::pin::Pin;
use std::ptr;
use std::sync::Arc;
use std::task::{Context, Poll};

use crate::concurrency::schedule;
use crate::error::{check_status, Error, StatusCode};
use crate::future::{StatusFuture, UnitFuture, UnitPromise};
use crate::net::WireStream;
use crate::nodes::{AsyncNode, NodeMap};
use crate::service::Session;
use crate::util::{copy_string, panic_message, sv};

/// Boxed `Send` future accepted by [`ActionSpawner`].
pub type BoxFuture = Pin<Box<dyn Future<Output = ()> + Send + 'static>>;

/// Executor abstraction for spawning async Rust action handlers.
pub trait ActionSpawner: Send + Sync + 'static {
    fn spawn(&self, fut: BoxFuture);
}

impl<F> ActionSpawner for F
where
    F: Fn(BoxFuture) + Send + Sync + 'static,
{
    fn spawn(&self, fut: BoxFuture) {
        (self)(fut);
    }
}

impl<S: ActionSpawner> ActionSpawner for Arc<S> {
    fn spawn(&self, fut: BoxFuture) {
        (**self).spawn(fut);
    }
}

/// Action schema descriptor backed inline by `a11_action_schema_t`.
pub struct ActionSchema {
    raw: a11_sys::a11_action_schema_t,
}

unsafe impl Send for ActionSchema {}
unsafe impl Sync for ActionSchema {}

impl ActionSchema {
    /// Creates an action schema with `name` and `description`.
    pub fn new(name: &str, description: &str) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_action_schema_t::default();
        check_status(unsafe {
            a11_sys::a11_action_schema_init(sv(name), sv(description), &mut raw)
        })?;
        Ok(Self { raw })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_action_schema_t {
        &self.raw
    }

    /// Adds or replaces an input port declaration.
    pub fn add_input(
        &mut self,
        name: &str,
        ty: &str,
        required: bool,
        unary: bool,
    ) -> Result<&mut Self, Error> {
        check_status(unsafe {
            a11_sys::a11_action_schema_add_input(&mut self.raw, sv(name), sv(ty), required, unary)
        })?;
        Ok(self)
    }

    /// Adds or replaces an output port declaration.
    pub fn add_output(
        &mut self,
        name: &str,
        ty: &str,
        required: bool,
        unary: bool,
    ) -> Result<&mut Self, Error> {
        check_status(unsafe {
            a11_sys::a11_action_schema_add_output(&mut self.raw, sv(name), sv(ty), required, unary)
        })?;
        Ok(self)
    }
}

impl Drop for ActionSchema {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_action_schema_destroy(&mut self.raw) };
    }
}

fn settle_outcome(promise: UnitPromise, outcome: std::thread::Result<Result<(), Error>>) {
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
                format!("action handler panicked: {}", panic_message(payload)),
            );
            let _ = promise.set_error(&err);
        }
    }
    drop(promise);
}

struct SyncJob<F> {
    handler: Arc<F>,
    action: Option<Action>,
    promise: Option<UnitPromise>,
}

impl<F> Drop for SyncJob<F> {
    fn drop(&mut self) {
        // Destroy Action before settling Promise so handle counters observe 0.
        self.action = None;
        if let Some(promise) = self.promise.take() {
            let _ = promise.set_error(&Error::new(
                StatusCode::Cancelled,
                "action handler job dropped before running",
            ));
        }
    }
}

struct SyncHandlerCtx<F> {
    handler: Arc<F>,
}

unsafe extern "C" fn sync_handler_trampoline<F>(
    user_ctx: *mut c_void,
    raw_action: *mut a11_sys::a11_action_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Action) -> Result<(), Error> + Send + Sync + 'static,
{
    let action = unsafe { Action::from_raw(ptr::read(raw_action)) };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if user_ctx.is_null() {
        drop(action);
        let _ = promise.set_error(&Error::new(StatusCode::Internal, "null handler context"));
        return;
    }
    let ctx = unsafe { &*user_ctx.cast::<SyncHandlerCtx<F>>() };
    let mut job = SyncJob {
        handler: Arc::clone(&ctx.handler),
        action: Some(action),
        promise: Some(promise),
    };
    let scheduled = schedule(move || {
        let Some(action) = job.action.take() else {
            return;
        };
        let outcome = catch_unwind(AssertUnwindSafe(|| (job.handler)(action)));
        if let Some(promise) = job.promise.take() {
            settle_outcome(promise, outcome);
        }
    });
    if let Err(err) = scheduled {
        // schedule() owns the closure on success; on error it has already
        // dropped `job` and settled `promise` inside SyncJob::drop.
        let _ = err;
    }
}

unsafe extern "C" fn destroy_sync_handler_ctx<F>(user_ctx: *mut c_void) {
    if !user_ctx.is_null() {
        drop(unsafe { Box::from_raw(user_ctx.cast::<SyncHandlerCtx<F>>()) });
    }
}

unsafe extern "C" fn inline_handler_trampoline<F>(
    user_ctx: *mut c_void,
    raw_action: *mut a11_sys::a11_action_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    F: Fn(Action) -> Result<(), Error> + Send + Sync + 'static,
{
    let action = unsafe { Action::from_raw(ptr::read(raw_action)) };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if user_ctx.is_null() {
        drop(action);
        let _ = promise.set_error(&Error::new(StatusCode::Internal, "null handler context"));
        return;
    }
    let ctx = unsafe { &*user_ctx.cast::<SyncHandlerCtx<F>>() };
    let outcome = catch_unwind(AssertUnwindSafe(|| (ctx.handler)(action)));
    settle_outcome(promise, outcome);
}

struct AsyncHandlerTask<Fut> {
    fut: Option<Pin<Box<Fut>>>,
    promise: Option<UnitPromise>,
}

impl<Fut> Future for AsyncHandlerTask<Fut>
where
    Fut: Future<Output = Result<(), Error>> + Send + 'static,
{
    type Output = ();

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let Some(fut) = self.fut.as_mut() else {
            return Poll::Ready(());
        };
        let polled = catch_unwind(AssertUnwindSafe(|| fut.as_mut().poll(cx)));
        match polled {
            Ok(Poll::Pending) => Poll::Pending,
            Ok(Poll::Ready(res)) => {
                // Drop future (and its captured Action/AsyncNode handles) first.
                self.fut = None;
                if let Some(promise) = self.promise.take() {
                    settle_outcome(promise, Ok(res));
                }
                Poll::Ready(())
            }
            Err(payload) => {
                self.fut = None;
                if let Some(promise) = self.promise.take() {
                    settle_outcome(promise, Err(payload));
                }
                Poll::Ready(())
            }
        }
    }
}

impl<Fut> Drop for AsyncHandlerTask<Fut> {
    fn drop(&mut self) {
        self.fut = None;
        if let Some(promise) = self.promise.take() {
            let _ = promise.set_error(&Error::new(
                StatusCode::Cancelled,
                "async action handler dropped before completion",
            ));
        }
    }
}

struct AsyncHandlerCtx<S, F> {
    spawner: S,
    handler: F,
}

unsafe extern "C" fn async_handler_trampoline<S, F, Fut>(
    user_ctx: *mut c_void,
    raw_action: *mut a11_sys::a11_action_t,
    raw_promise: *mut a11_sys::a11_promise_unit_t,
) where
    S: ActionSpawner,
    F: Fn(Action) -> Fut + Send + Sync + 'static,
    Fut: Future<Output = Result<(), Error>> + Send + 'static,
{
    let action = unsafe { Action::from_raw(ptr::read(raw_action)) };
    let promise = unsafe { UnitPromise::from_raw(ptr::read(raw_promise)) };
    if user_ctx.is_null() {
        drop(action);
        let _ = promise.set_error(&Error::new(StatusCode::Internal, "null handler context"));
        return;
    }
    let ctx = unsafe { &*user_ctx.cast::<AsyncHandlerCtx<S, F>>() };
    let created = catch_unwind(AssertUnwindSafe(|| (ctx.handler)(action)));
    match created {
        Ok(fut) => {
            let task = AsyncHandlerTask {
                fut: Some(Box::pin(fut)),
                promise: Some(promise),
            };
            let _ = catch_unwind(AssertUnwindSafe(|| ctx.spawner.spawn(Box::pin(task))));
        }
        Err(payload) => {
            settle_outcome(promise, Err(payload));
        }
    }
}

unsafe extern "C" fn destroy_async_handler_ctx<S, F>(user_ctx: *mut c_void) {
    if !user_ctx.is_null() {
        drop(unsafe { Box::from_raw(user_ctx.cast::<AsyncHandlerCtx<S, F>>()) });
    }
}

/// Thread-safe action registry backed inline by `a11_action_registry_t`.
pub struct ActionRegistry {
    raw: UnsafeCell<a11_sys::a11_action_registry_t>,
}

unsafe impl Send for ActionRegistry {}
unsafe impl Sync for ActionRegistry {}

impl ActionRegistry {
    /// Creates an empty action registry.
    pub fn new() -> Result<Self, Error> {
        let mut raw = a11_sys::a11_action_registry_t::default();
        check_status(unsafe { a11_sys::a11_action_registry_init(&mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_action_registry_t {
        self.raw.get()
    }

    pub(crate) fn as_raw_mut(&self) -> *mut a11_sys::a11_action_registry_t {
        self.raw.get()
    }

    /// Registers a synchronous action handler dispatched onto A11's cooperative
    /// fiber pool. Panics inside `handler` are caught and reported as `INTERNAL`.
    pub fn register<F>(&self, schema: &ActionSchema, handler: F) -> Result<(), Error>
    where
        F: Fn(Action) -> Result<(), Error> + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(SyncHandlerCtx {
            handler: Arc::new(handler),
        }))
        .cast::<c_void>();
        check_status(unsafe {
            a11_sys::a11_action_registry_register_handler(
                self.raw.get(),
                schema.as_raw(),
                sync_handler_trampoline::<F>,
                ctx,
                Some(destroy_sync_handler_ctx::<F>),
            )
        })
    }

    /// Registers a synchronous handler that runs directly on the invoking
    /// thread or fiber without extra scheduling. Panics are caught as `INTERNAL`.
    pub fn register_inline<F>(&self, schema: &ActionSchema, handler: F) -> Result<(), Error>
    where
        F: Fn(Action) -> Result<(), Error> + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(SyncHandlerCtx {
            handler: Arc::new(handler),
        }))
        .cast::<c_void>();
        check_status(unsafe {
            a11_sys::a11_action_registry_register_handler(
                self.raw.get(),
                schema.as_raw(),
                inline_handler_trampoline::<F>,
                ctx,
                Some(destroy_sync_handler_ctx::<F>),
            )
        })
    }

    /// Registers an async action handler spawned onto `spawner`.
    pub fn register_async<S, F, Fut>(
        &self,
        schema: &ActionSchema,
        spawner: S,
        handler: F,
    ) -> Result<(), Error>
    where
        S: ActionSpawner,
        F: Fn(Action) -> Fut + Send + Sync + 'static,
        Fut: Future<Output = Result<(), Error>> + Send + 'static,
    {
        let ctx = Box::into_raw(Box::new(AsyncHandlerCtx { spawner, handler })).cast::<c_void>();
        check_status(unsafe {
            a11_sys::a11_action_registry_register_handler(
                self.raw.get(),
                schema.as_raw(),
                async_handler_trampoline::<S, F, Fut>,
                ctx,
                Some(destroy_async_handler_ctx::<S, F>),
            )
        })
    }

    /// Removes the handler registered under `action_name`.
    pub fn unregister(&self, action_name: &str) -> Result<(), Error> {
        check_status(unsafe {
            a11_sys::a11_action_registry_unregister(self.raw.get(), sv(action_name))
        })
    }

    /// Returns `true` if `action_name` is registered.
    pub fn is_registered(&self, action_name: &str) -> bool {
        unsafe { a11_sys::a11_action_registry_is_registered(self.raw.get(), sv(action_name)) }
    }

    /// Registers A11's native HTTP SDK actions on this registry.
    pub fn register_http_actions(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_register_http_actions(self.raw.get()) })
    }

    /// Instantiates an [`Action`] bound to optional node map, wire stream, and session.
    pub fn make_action(
        &self,
        action_name: &str,
        action_id: &str,
        node_map: Option<&NodeMap>,
        stream: Option<&WireStream>,
        session: Option<&Session>,
    ) -> Result<Action, Error> {
        let mut out = a11_sys::a11_action_t::default();
        check_status(unsafe {
            a11_sys::a11_action_registry_make_action(
                self.raw.get(),
                sv(action_name),
                sv(action_id),
                node_map.map_or(ptr::null(), NodeMap::as_raw),
                stream.map_or(ptr::null(), WireStream::as_raw),
                session.map_or(ptr::null(), Session::as_raw),
                &mut out,
            )
        })?;
        Ok(unsafe { Action::from_raw(out) })
    }
}

impl Drop for ActionRegistry {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_action_registry_destroy(self.raw.get_mut()) };
    }
}

/// Active or prepared action instance backed inline by `a11_action_t`.
pub struct Action {
    raw: UnsafeCell<a11_sys::a11_action_t>,
}

unsafe impl Send for Action {}
unsafe impl Sync for Action {}

impl Action {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_action_t) -> Self {
        Self {
            raw: UnsafeCell::new(raw),
        }
    }

    /// Returns this action instance's unique identifier.
    pub fn id(&self) -> Result<String, Error> {
        copy_string(|dst, cap, out_len| unsafe {
            a11_sys::a11_action_get_id_copy(self.raw.get(), dst, cap, out_len)
        })
    }

    /// Returns the registered action name from its schema.
    pub fn name(&self) -> Result<String, Error> {
        copy_string(|dst, cap, out_len| unsafe {
            a11_sys::a11_action_get_name_copy(self.raw.get(), dst, cap, out_len)
        })
    }

    /// Returns the [`AsyncNode`] bound to input port `port_name`.
    pub fn input(&self, port_name: &str) -> Result<AsyncNode, Error> {
        let mut node = a11_sys::a11_async_node_t::default();
        check_status(unsafe {
            a11_sys::a11_action_get_input(self.raw.get(), sv(port_name), &mut node)
        })?;
        Ok(unsafe { AsyncNode::from_raw(node) })
    }

    /// Returns the [`AsyncNode`] bound to output port `port_name`.
    pub fn output(&self, port_name: &str) -> Result<AsyncNode, Error> {
        let mut node = a11_sys::a11_async_node_t::default();
        check_status(unsafe {
            a11_sys::a11_action_get_output(self.raw.get(), sv(port_name), &mut node)
        })?;
        Ok(unsafe { AsyncNode::from_raw(node) })
    }

    /// Starts the action locally on its bound registry.
    pub fn run(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_action_run(self.raw.get()) })
    }

    /// Dispatches the action across its bound stream/session.
    pub fn call(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_action_call(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Returns a future for peer admission status (`Result<Status, Error>`).
    pub fn wait_for_dispatch(&self) -> Result<StatusFuture, Error> {
        let mut fut = a11_sys::a11_future_status_t::default();
        check_status(unsafe { a11_sys::a11_action_wait_for_dispatch(self.raw.get(), &mut fut) })?;
        Ok(unsafe { StatusFuture::from_raw(fut) })
    }

    /// Returns a future that settles when the action completes.
    pub fn wait(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_action_wait(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Returns a future that settles once action cleanup finishes.
    pub fn wait_for_cleanup(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_action_wait_for_cleanup(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Requests cooperative cancellation of this action.
    pub fn cancel(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_action_cancel(self.raw.get()) })
    }
}

impl Drop for Action {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_action_destroy(self.raw.get_mut()) };
    }
}
