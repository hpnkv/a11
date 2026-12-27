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
use std::fmt;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::time::Duration;

use crate::error::{check_status, Error, StatusCode};
use crate::future::{SemaphorePermitFuture, UnitFuture};
use crate::util::{deadline_from_timeout, duration_to_nanos, panic_message, sv};

/// Returns `true` when the calling thread executes inside an A11 fiber.
#[inline]
pub fn on_fiber() -> bool {
    unsafe { a11_sys::a11_on_fiber() }
}

/// Cooperative cancellation source backed inline by `a11_cancellation_source_t`.
pub struct CancellationSource {
    raw: UnsafeCell<a11_sys::a11_cancellation_source_t>,
}

unsafe impl Send for CancellationSource {}
unsafe impl Sync for CancellationSource {}

impl CancellationSource {
    /// Creates an uncancelled root source.
    pub fn new() -> Result<Self, Error> {
        let mut raw = a11_sys::a11_cancellation_source_t::default();
        check_status(unsafe { a11_sys::a11_cancellation_source_init(&mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Creates a child source that cancels automatically when `parent` cancels.
    pub fn linked(parent: &CancellationSource) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_cancellation_source_t::default();
        check_status(unsafe {
            a11_sys::a11_cancellation_source_init_linked(parent.raw.get(), &mut raw)
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_cancellation_source_t {
        self.raw.get()
    }

    /// Requests cancellation with `code` (defaults to `Cancelled` if `Ok`) and `reason`.
    pub fn request_cancel(&self, code: StatusCode, reason: &str) {
        unsafe {
            a11_sys::a11_cancellation_source_request_cancel(
                self.raw.get(),
                code.as_raw(),
                sv(reason),
            );
        }
    }

    /// Returns `true` if cancellation has been requested.
    pub fn is_cancelled(&self) -> bool {
        unsafe { a11_sys::a11_cancellation_source_is_cancelled(self.raw.get()) }
    }
}

impl Drop for CancellationSource {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_cancellation_source_destroy(self.raw.get_mut()) };
    }
}

/// Timer-backed cancelable sleep returning a direct [`UnitFuture`].
pub fn sleep_for(
    delay: Duration,
    cancel_source: Option<&CancellationSource>,
) -> Result<UnitFuture, Error> {
    let mut fut = a11_sys::a11_future_unit_t::default();
    let cs_ptr = cancel_source.map_or(ptr::null(), CancellationSource::as_raw);
    check_status(unsafe { a11_sys::a11_sleep_for(duration_to_nanos(delay), cs_ptr, &mut fut) })?;
    Ok(unsafe { UnitFuture::from_raw(fut) })
}

struct WorkSlot<F>(Option<F>);

unsafe extern "C" fn run_work_slot<F: FnOnce() + Send + 'static>(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    let slot = unsafe { &mut *ctx.cast::<WorkSlot<F>>() };
    if let Some(work) = slot.0.take() {
        let _ = catch_unwind(AssertUnwindSafe(work));
    }
}

unsafe extern "C" fn destroy_work_slot<F>(ctx: *mut c_void) {
    if !ctx.is_null() {
        drop(unsafe { Box::from_raw(ctx.cast::<WorkSlot<F>>()) });
    }
}

struct TaskSlot<F>(Option<F>);

unsafe extern "C" fn run_task_slot<F: FnOnce() -> Result<(), Error> + Send + 'static>(
    ctx: *mut c_void,
) -> a11_sys::a11_status_t {
    if ctx.is_null() {
        return a11_sys::A11_STATUS_OK_VALUE;
    }
    let slot = unsafe { &mut *ctx.cast::<TaskSlot<F>>() };
    let Some(task) = slot.0.take() else {
        return a11_sys::A11_STATUS_OK_VALUE;
    };
    match catch_unwind(AssertUnwindSafe(task)) {
        Ok(Ok(())) => a11_sys::A11_STATUS_OK_VALUE,
        Ok(Err(err)) => err.to_raw_owned(),
        Err(payload) => Error::new(
            StatusCode::Internal,
            format!("task panicked: {}", panic_message(payload)),
        )
        .to_raw_owned(),
    }
}

unsafe extern "C" fn destroy_task_slot<F>(ctx: *mut c_void) {
    if !ctx.is_null() {
        drop(unsafe { Box::from_raw(ctx.cast::<TaskSlot<F>>()) });
    }
}

/// Schedules fire-and-forget work on A11's cooperative fiber pool.
pub fn schedule<F>(work: F) -> Result<(), Error>
where
    F: FnOnce() + Send + 'static,
{
    let raw_ctx = Box::into_raw(Box::new(WorkSlot(Some(work)))).cast::<c_void>();
    check_status(unsafe {
        a11_sys::a11_schedule(run_work_slot::<F>, raw_ctx, Some(destroy_work_slot::<F>))
    })
}

/// Submits fallible work to A11's cooperative fiber pool and returns a [`UnitFuture`].
pub fn submit_task<F>(task: F) -> Result<UnitFuture, Error>
where
    F: FnOnce() -> Result<(), Error> + Send + 'static,
{
    let raw_ctx = Box::into_raw(Box::new(TaskSlot(Some(task)))).cast::<c_void>();
    let mut fut = a11_sys::a11_future_unit_t::default();
    check_status(unsafe {
        a11_sys::a11_submit_task(
            run_task_slot::<F>,
            raw_ctx,
            Some(destroy_task_slot::<F>),
            &mut fut,
        )
    })?;
    Ok(unsafe { UnitFuture::from_raw(fut) })
}

/// Fixed OS worker pool (`a11::BlockingPool`) backed inline by `a11_blocking_pool_t`.
pub struct BlockingPool {
    raw: UnsafeCell<a11_sys::a11_blocking_pool_t>,
}

unsafe impl Send for BlockingPool {}
unsafe impl Sync for BlockingPool {}

impl BlockingPool {
    /// Creates a worker pool with `workers` OS threads and `queue_capacity`
    /// (0 selects the native default).
    pub fn new(workers: usize, queue_capacity: usize) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_blocking_pool_t::default();
        check_status(unsafe {
            a11_sys::a11_blocking_pool_init(workers, queue_capacity, &mut raw)
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Posts fire-and-forget work without blocking; returns `ResourceExhausted`
    /// if the queue is full.
    pub fn try_post<F>(&self, work: F) -> Result<(), Error>
    where
        F: FnOnce() + Send + 'static,
    {
        let raw_ctx = Box::into_raw(Box::new(WorkSlot(Some(work)))).cast::<c_void>();
        check_status(unsafe {
            a11_sys::a11_blocking_pool_try_post(
                self.raw.get(),
                run_work_slot::<F>,
                raw_ctx,
                Some(destroy_work_slot::<F>),
            )
        })
    }

    /// Executes `task` on a pool worker and waits for completion.
    pub fn execute<F>(&self, task: F) -> Result<(), Error>
    where
        F: FnOnce() -> Result<(), Error> + Send,
    {
        struct BorrowedTask<F>(Option<F>);
        unsafe extern "C" fn run_borrowed<F: FnOnce() -> Result<(), Error>>(
            ctx: *mut c_void,
        ) -> a11_sys::a11_status_t {
            let slot = unsafe { &mut *ctx.cast::<BorrowedTask<F>>() };
            let Some(f) = slot.0.take() else {
                return a11_sys::A11_STATUS_OK_VALUE;
            };
            match catch_unwind(AssertUnwindSafe(f)) {
                Ok(Ok(())) => a11_sys::A11_STATUS_OK_VALUE,
                Ok(Err(err)) => err.to_raw_owned(),
                Err(payload) => Error::new(
                    StatusCode::Internal,
                    format!("blocking pool task panicked: {}", panic_message(payload)),
                )
                .to_raw_owned(),
            }
        }
        let mut slot = BorrowedTask(Some(task));
        check_status(unsafe {
            a11_sys::a11_blocking_pool_execute(
                self.raw.get(),
                run_borrowed::<F>,
                (&mut slot as *mut BorrowedTask<F>).cast::<c_void>(),
            )
        })
    }

    /// Blocks until all queued and active pool tasks complete.
    pub fn wait_idle(&self) {
        unsafe { a11_sys::a11_blocking_pool_wait_idle(self.raw.get()) };
    }

    /// Returns the configured worker count.
    pub fn concurrency(&self) -> usize {
        unsafe { a11_sys::a11_blocking_pool_concurrency(self.raw.get()) }
    }

    /// Returns `true` if called from one of this pool's worker threads.
    pub fn is_worker(&self) -> bool {
        unsafe { a11_sys::a11_blocking_pool_is_worker(self.raw.get()) }
    }
}

impl Drop for BlockingPool {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_blocking_pool_destroy(self.raw.get_mut()) };
    }
}

/// Stackless FIFO serializer (`a11::Strand`) dispatched on A11's fiber pool.
pub struct Strand {
    raw: UnsafeCell<a11_sys::a11_strand_t>,
}

unsafe impl Send for Strand {}
unsafe impl Sync for Strand {}

impl Strand {
    /// Creates a strand with `max_batch_per_turn` (0 selects the native default).
    pub fn new(max_batch_per_turn: usize) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_strand_t::default();
        check_status(unsafe { a11_sys::a11_strand_init(max_batch_per_turn, &mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Enqueues a fallible task for strictly sequential FIFO execution.
    pub fn post_task<F>(&self, task: F) -> Result<UnitFuture, Error>
    where
        F: FnOnce() -> Result<(), Error> + Send + 'static,
    {
        let raw_ctx = Box::into_raw(Box::new(TaskSlot(Some(task)))).cast::<c_void>();
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_strand_post_task(
                self.raw.get(),
                run_task_slot::<F>,
                raw_ctx,
                Some(destroy_task_slot::<F>),
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Returns a future that completes once all previously posted tasks finish.
    pub fn drain_async(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_strand_drain_async(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Closes the strand so subsequent posts fail with `reason`.
    pub fn close(&self, reason: Option<&Error>) {
        if let Some(err) = reason {
            let guard = err.to_raw_guard();
            unsafe { a11_sys::a11_strand_close(self.raw.get(), guard.raw()) };
        } else {
            unsafe { a11_sys::a11_strand_close(self.raw.get(), a11_sys::A11_STATUS_OK_VALUE) };
        }
    }

    /// Returns `true` if the strand has been closed.
    pub fn is_closed(&self) -> bool {
        unsafe { a11_sys::a11_strand_is_closed(self.raw.get()) }
    }
}

impl Drop for Strand {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_strand_destroy(self.raw.get_mut()) };
    }
}

/// Failure-handling policy for [`TaskGroup`].
#[repr(i32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum TaskGroupPolicy {
    RunToCompletion = a11_sys::A11_TASK_GROUP_RUN_TO_COMPLETION,
    FailFast = a11_sys::A11_TASK_GROUP_FAIL_FAST,
}

/// Structured concurrency group (`a11::TaskGroup`) backed inline by
/// `a11_task_group_t`.
pub struct TaskGroup {
    raw: UnsafeCell<a11_sys::a11_task_group_t>,
}

unsafe impl Send for TaskGroup {}
unsafe impl Sync for TaskGroup {}

impl TaskGroup {
    /// Creates an empty task group with `policy`.
    pub fn new(policy: TaskGroupPolicy) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_task_group_t::default();
        check_status(unsafe { a11_sys::a11_task_group_init(policy as i32, &mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Spawns a fallible task on A11's fiber pool tracked by this group.
    pub fn spawn<F>(&self, task: F) -> Result<UnitFuture, Error>
    where
        F: FnOnce() -> Result<(), Error> + Send + 'static,
    {
        let raw_ctx = Box::into_raw(Box::new(TaskSlot(Some(task)))).cast::<c_void>();
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_task_group_spawn(
                self.raw.get(),
                run_task_slot::<F>,
                raw_ctx,
                Some(destroy_task_slot::<F>),
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Tracks an existing [`UnitFuture`] inside this group.
    pub fn track(&self, future: &UnitFuture) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_task_group_track(self.raw.get(), future.as_raw()) })
    }

    /// Prevents new tasks from being spawned or tracked into this group.
    pub fn seal(&self) {
        unsafe { a11_sys::a11_task_group_seal(self.raw.get()) };
    }

    /// Cancels all tracked tasks in this group.
    pub fn cancel_all(&self) {
        unsafe { a11_sys::a11_task_group_cancel_all(self.raw.get()) };
    }

    /// Returns a future that settles once all tracked tasks finish.
    pub fn drain(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe { a11_sys::a11_task_group_drain_async(self.raw.get(), &mut fut) })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Returns the number of currently active tasks in this group.
    pub fn active_count(&self) -> usize {
        unsafe { a11_sys::a11_task_group_active_count(self.raw.get()) }
    }
}

impl Drop for TaskGroup {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_task_group_destroy(self.raw.get_mut()) };
    }
}

/// Owned semaphore permit backed inline by `a11_semaphore_permit_t`.
/// Releases permits automatically on drop.
pub struct SemaphorePermit {
    raw: UnsafeCell<a11_sys::a11_semaphore_permit_t>,
}

unsafe impl Send for SemaphorePermit {}
unsafe impl Sync for SemaphorePermit {}

impl SemaphorePermit {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_semaphore_permit_t) -> Self {
        Self {
            raw: UnsafeCell::new(raw),
        }
    }

    /// Returns `true` while this permit still holds capacity.
    pub fn held(&self) -> bool {
        unsafe { a11_sys::a11_semaphore_permit_held(self.raw.get()) }
    }

    /// Returns the number of permits currently held.
    pub fn count(&self) -> usize {
        unsafe { a11_sys::a11_semaphore_permit_count(self.raw.get()) }
    }

    /// Releases the held permits back to the semaphore immediately.
    pub fn release(&self) {
        unsafe { a11_sys::a11_semaphore_permit_release(self.raw.get()) };
    }
}

impl Drop for SemaphorePermit {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_semaphore_permit_destroy(self.raw.get_mut()) };
    }
}

impl fmt::Debug for SemaphorePermit {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("SemaphorePermit")
            .field("held", &self.held())
            .field("count", &self.count())
            .finish()
    }
}

/// Fair FIFO counting semaphore (`a11::Semaphore`) backed inline by
/// `a11_semaphore_t`.
pub struct Semaphore {
    raw: UnsafeCell<a11_sys::a11_semaphore_t>,
}

unsafe impl Send for Semaphore {}
unsafe impl Sync for Semaphore {}

impl Semaphore {
    /// Creates a semaphore with `capacity` total permits.
    pub fn new(capacity: usize) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_semaphore_t::default();
        check_status(unsafe { a11_sys::a11_semaphore_init(capacity, &mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Returns the total configured capacity.
    pub fn capacity(&self) -> usize {
        unsafe { a11_sys::a11_semaphore_capacity(self.raw.get()) }
    }

    /// Returns the number of permits currently available.
    pub fn available(&self) -> usize {
        unsafe { a11_sys::a11_semaphore_available(self.raw.get()) }
    }

    /// Acquires `count` permits without waiting, returning `None` if unavailable.
    pub fn try_acquire(&self, count: usize) -> Option<SemaphorePermit> {
        let mut permit = a11_sys::a11_semaphore_permit_t::default();
        if unsafe { a11_sys::a11_semaphore_try_acquire(self.raw.get(), count, &mut permit) } {
            Some(unsafe { SemaphorePermit::from_raw(permit) })
        } else {
            None
        }
    }

    /// Acquires `count` permits asynchronously via a direct [`SemaphorePermitFuture`].
    pub fn acquire(&self, count: usize) -> Result<SemaphorePermitFuture, Error> {
        let mut fut = a11_sys::a11_future_semaphore_permit_t::default();
        check_status(unsafe {
            a11_sys::a11_semaphore_acquire_async(self.raw.get(), count, &mut fut)
        })?;
        Ok(unsafe { SemaphorePermitFuture::from_raw(fut) })
    }
}

impl Drop for Semaphore {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_semaphore_destroy(self.raw.get_mut()) };
    }
}

/// One-shot latch (`a11::Notification`) backed inline by `a11_notification_t`.
pub struct Notification {
    raw: UnsafeCell<a11_sys::a11_notification_t>,
}

unsafe impl Send for Notification {}
unsafe impl Sync for Notification {}

impl Notification {
    /// Creates an unnotified latch.
    pub fn new() -> Result<Self, Error> {
        let mut raw = a11_sys::a11_notification_t::default();
        check_status(unsafe { a11_sys::a11_notification_init(&mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Signals the notification; returns `true` on the first transition.
    pub fn notify(&self) -> bool {
        unsafe { a11_sys::a11_notification_notify(self.raw.get()) }
    }

    /// Returns `true` if [`Self::notify`] has already been called.
    #[inline]
    pub fn has_been_notified(&self) -> bool {
        unsafe { a11_sys::a11_notification_has_been_notified(self.raw.get()) }
    }

    /// Waits asynchronously for notification, bounded by optional `timeout` and
    /// `cancel_source`.
    pub fn wait(
        &self,
        timeout: Option<Duration>,
        cancel_source: Option<&CancellationSource>,
    ) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        let cs_ptr = cancel_source.map_or(ptr::null(), CancellationSource::as_raw);
        check_status(unsafe {
            a11_sys::a11_notification_wait(
                self.raw.get(),
                deadline_from_timeout(timeout),
                cs_ptr,
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }
}

impl Drop for Notification {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_notification_destroy(self.raw.get_mut()) };
    }
}
