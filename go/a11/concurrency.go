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

package a11

import (
	"context"
	"time"

	"github.com/hpnkv/a11/go/internal/capi"
)

// Future represents an asynchronous native operation yielding T.
// Await takes a synchronous fast path when already ready and parks on Done() when pending.
// Cancelling the wait context detaches observation without cancelling the producer; call
// Cancel to request native cancellation.
type Future[T any] struct {
	isReady func() bool
	tryGet  func() (T, bool, error)
	done    func() <-chan struct{}
	await   func(ctx context.Context) (T, error)
	cancel  func() error
	closeFn func()
	rawUnit *capi.FutureUnit
}

// IsReady reports whether the underlying native future has completed.
func (f *Future[T]) IsReady() bool {
	if f == nil {
		return false
	}
	if f.rawUnit != nil {
		return f.rawUnit.IsReady()
	}
	if f.isReady == nil {
		return false
	}
	return f.isReady()
}

// Done returns a channel closed when the underlying native future becomes ready.
func (f *Future[T]) Done() <-chan struct{} {
	if f == nil {
		ch := make(chan struct{})
		close(ch)
		return ch
	}
	if f.rawUnit != nil {
		return f.rawUnit.Done()
	}
	if f.done == nil {
		ch := make(chan struct{})
		close(ch)
		return ch
	}
	return f.done()
}

// TryGet returns the completed value without blocking when the future is ready.
func (f *Future[T]) TryGet() (T, bool, error) {
	var zero T
	if f == nil {
		return zero, true, NewError(CodeFailedPrecondition, "future is closed")
	}
	if f.rawUnit != nil {
		if f.rawUnit.FastSettledOK() {
			return zero, true, nil
		}
		st, ready := f.rawUnit.TryGet()
		if !ready {
			return zero, false, nil
		}
		return zero, true, statusToErr(st)
	}
	if f.tryGet != nil {
		return f.tryGet()
	}
	if !f.IsReady() {
		return zero, false, nil
	}
	v, err := f.Await(context.Background())
	return v, true, err
}

// Await waits for the future to complete or ctx to be cancelled.
func (f *Future[T]) Await(ctx context.Context) (T, error) {
	var zero T
	if f == nil {
		return zero, NewError(CodeFailedPrecondition, "future is closed")
	}
	if f.rawUnit != nil {
		if f.rawUnit.FastSettledOK() {
			return zero, nil
		}
		return zero, statusToErr(f.rawUnit.Await(ctx))
	}
	if f.await == nil {
		return zero, NewError(CodeFailedPrecondition, "future is closed")
	}
	return f.await(ctx)
}

// Cancel requests cooperative cancellation on the underlying native future.
func (f *Future[T]) Cancel() error {
	if f == nil {
		return NewError(CodeFailedPrecondition, "future is closed")
	}
	if f.rawUnit != nil {
		return statusToErr(f.rawUnit.Cancel())
	}
	if f.cancel == nil {
		return NewError(CodeFailedPrecondition, "future is closed")
	}
	return f.cancel()
}

// Close releases the underlying native future handle. Close is idempotent.
func (f *Future[T]) Close() error {
	if f == nil {
		return nil
	}
	if f.rawUnit != nil {
		f.rawUnit.Close()
		return nil
	}
	if f.closeFn != nil {
		f.closeFn()
	}
	return nil
}

func wrapUnitFuture(raw *capi.FutureUnit) *Future[struct{}] {
	return &Future[struct{}]{rawUnit: raw}
}

// CancellationSource signals cooperative cancellation to native A11 operations.
type CancellationSource struct {
	raw *capi.CancellationSource
}

// NewCancellationSource creates an uncancelled CancellationSource.
func NewCancellationSource() (*CancellationSource, error) {
	raw, st := capi.NewCancellationSource()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &CancellationSource{raw: raw}, nil
}

// NewLinkedCancellationSource creates a CancellationSource linked to parent.
func NewLinkedCancellationSource(parent *CancellationSource) (*CancellationSource, error) {
	var parentRaw *capi.CancellationSource
	if parent != nil {
		parentRaw = parent.raw
	}
	raw, st := capi.NewLinkedCancellationSource(parentRaw)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &CancellationSource{raw: raw}, nil
}

// Cancel requests cancellation with code and reason. CodeOK defaults to CodeCancelled.
func (cs *CancellationSource) Cancel(code StatusCode, reason string) {
	if cs == nil || cs.raw == nil {
		return
	}
	cs.raw.RequestCancel(int32(code), reason)
}

// IsCancelled reports whether cancellation has been requested.
func (cs *CancellationSource) IsCancelled() bool {
	if cs == nil || cs.raw == nil {
		return false
	}
	return cs.raw.IsCancelled()
}

// Close releases the native cancellation source. Close is idempotent.
func (cs *CancellationSource) Close() error {
	if cs != nil && cs.raw != nil {
		cs.raw.Close()
	}
	return nil
}

// Sleep waits for d on A11's native timer, cancelling early if ctx is done.
func Sleep(ctx context.Context, d time.Duration) error {
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return StatusFromError(ctx.Err()).Err()
	}
	src, err := NewCancellationSource()
	if err != nil {
		return err
	}
	doneHook := make(chan struct{})
	stop := context.AfterFunc(ctx, func() {
		defer close(doneHook)
		code := CodeCancelled
		if ctx.Err() == context.DeadlineExceeded {
			code = CodeDeadlineExceeded
		}
		src.Cancel(code, ctx.Err().Error())
	})
	defer func() {
		if !stop() {
			<-doneHook
		}
		src.Close()
	}()
	return SleepWithSource(ctx, d, src)
}

// SleepWithSource waits for d on A11's native timer with an explicit CancellationSource.
func SleepWithSource(ctx context.Context, d time.Duration, src *CancellationSource) error {
	var rawSrc *capi.CancellationSource
	if src != nil {
		rawSrc = src.raw
	}
	fut, st := capi.SleepFor(d.Nanoseconds(), rawSrc)
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// BlockingPool wraps a fixed native OS worker pool separate from the fiber pool.
type BlockingPool struct {
	raw *capi.BlockingPool
}

// NewBlockingPool creates a BlockingPool with the given worker count and queue capacity.
func NewBlockingPool(workers, queueCapacity int) (*BlockingPool, error) {
	raw, st := capi.NewBlockingPool(workers, queueCapacity)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &BlockingPool{raw: raw}, nil
}

// TryPost enqueues fn for execution on the pool without blocking.
func (p *BlockingPool) TryPost(fn func()) error {
	if p == nil || p.raw == nil {
		return NewError(CodeFailedPrecondition, "blocking pool is closed")
	}
	return statusToErr(p.raw.TryPost(fn))
}

// Execute runs fn on a pool worker and waits for its error result.
func (p *BlockingPool) Execute(fn func() error) error {
	if p == nil || p.raw == nil {
		return NewError(CodeFailedPrecondition, "blocking pool is closed")
	}
	if fn == nil {
		return NewError(CodeInvalidArgument, "task function is nil")
	}
	return statusToErr(p.raw.Execute(func() capi.StatusData {
		return statusToCAPI(StatusFromError(fn()))
	}))
}

// WaitIdle blocks until all queued and active pool work completes.
func (p *BlockingPool) WaitIdle() {
	if p != nil && p.raw != nil {
		p.raw.WaitIdle()
	}
}

// Concurrency returns the number of OS workers in the pool.
func (p *BlockingPool) Concurrency() int {
	if p == nil || p.raw == nil {
		return 0
	}
	return p.raw.Concurrency()
}

// IsWorker reports whether the calling thread belongs to this pool.
func (p *BlockingPool) IsWorker() bool {
	if p == nil || p.raw == nil {
		return false
	}
	return p.raw.IsWorker()
}

// Close releases the native blocking pool. Close is idempotent.
func (p *BlockingPool) Close() error {
	if p != nil && p.raw != nil {
		p.raw.Close()
	}
	return nil
}

// Strand serializes tasks in strict FIFO order on A11's fiber pool.
type Strand struct {
	raw *capi.Strand
}

// NewStrand creates a Strand with the given maximum batch size per turn (0 uses default).
func NewStrand(maxBatchPerTurn int) (*Strand, error) {
	raw, st := capi.NewStrand(maxBatchPerTurn)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Strand{raw: raw}, nil
}

// PostAsync submits fn to the strand and returns a Future for its completion.
func (s *Strand) PostAsync(fn func() error) (*Future[struct{}], error) {
	if s == nil || s.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "strand is closed")
	}
	if fn == nil {
		return nil, NewError(CodeInvalidArgument, "task function is nil")
	}
	fut, st := s.raw.PostTask(func() capi.StatusData {
		return statusToCAPI(StatusFromError(fn()))
	})
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return wrapUnitFuture(fut), nil
}

// Post submits fn to the strand and waits for completion.
func (s *Strand) Post(ctx context.Context, fn func() error) error {
	fut, err := s.PostAsync(fn)
	if err != nil {
		return err
	}
	defer fut.Close()
	_, err = fut.Await(ctx)
	return err
}

// Drain waits until all tasks previously posted to the strand finish.
func (s *Strand) Drain(ctx context.Context) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "strand is closed")
	}
	fut, st := s.raw.DrainAsync()
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	if err := statusToErr(fut.Await(ctx)); err != nil {
		return err
	}
	s.raw.WaitHandlers()
	return nil
}

// CloseWithReason closes the strand with the given status reason for subsequent posts.
func (s *Strand) CloseWithReason(reason Status) {
	if s != nil && s.raw != nil {
		s.raw.CloseWithReason(statusToCAPI(reason))
	}
}

// IsClosed reports whether the strand has been closed.
func (s *Strand) IsClosed() bool {
	if s == nil || s.raw == nil {
		return true
	}
	return s.raw.IsClosed()
}

// Close releases the native strand handle. Close is idempotent.
func (s *Strand) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// TaskGroupPolicy selects error handling behavior for a TaskGroup.
type TaskGroupPolicy int32

const (
	TaskGroupRunToCompletion TaskGroupPolicy = 0
	TaskGroupFailFast        TaskGroupPolicy = 1
)

// TaskGroup manages a set of concurrent tasks with sealing, cancellation, and draining.
type TaskGroup struct {
	raw *capi.TaskGroup
}

// NewTaskGroup creates a TaskGroup with the given policy.
func NewTaskGroup(policy TaskGroupPolicy) (*TaskGroup, error) {
	raw, st := capi.NewTaskGroup(int32(policy))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &TaskGroup{raw: raw}, nil
}

// Spawn schedules fn on A11's cooperative fiber pool under the group.
func (g *TaskGroup) Spawn(fn func() error) (*Future[struct{}], error) {
	if g == nil || g.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "task group is closed")
	}
	if fn == nil {
		return nil, NewError(CodeInvalidArgument, "task function is nil")
	}
	fut, st := g.raw.Spawn(func() capi.StatusData {
		return statusToCAPI(StatusFromError(fn()))
	})
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return wrapUnitFuture(fut), nil
}

// Track registers an existing unit Future with the group.
func (g *TaskGroup) Track(fut *Future[struct{}]) error {
	if g == nil || g.raw == nil {
		return NewError(CodeFailedPrecondition, "task group is closed")
	}
	if fut == nil || fut.rawUnit == nil {
		return NewError(CodeInvalidArgument, "future is nil or unsupported")
	}
	return statusToErr(g.raw.Track(fut.rawUnit))
}

// Seal prevents new tasks from being spawned or tracked on the group.
func (g *TaskGroup) Seal() {
	if g != nil && g.raw != nil {
		g.raw.Seal()
	}
}

// CancelAll requests cancellation of all active tasks in the group.
func (g *TaskGroup) CancelAll() {
	if g != nil && g.raw != nil {
		g.raw.CancelAll()
	}
}

// Drain waits until all tracked tasks finish and returns the group's aggregate status.
func (g *TaskGroup) Drain(ctx context.Context) error {
	if g == nil || g.raw == nil {
		return NewError(CodeFailedPrecondition, "task group is closed")
	}
	fut, st := g.raw.DrainAsync()
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	if err := statusToErr(fut.Await(ctx)); err != nil {
		g.raw.WaitHandlers()
		return err
	}
	g.raw.WaitHandlers()
	return nil
}

// ActiveCount returns the number of tasks currently active in the group.
func (g *TaskGroup) ActiveCount() int {
	if g == nil || g.raw == nil {
		return 0
	}
	return g.raw.ActiveCount()
}

// Close releases the TaskGroup handle. Close is idempotent.
func (g *TaskGroup) Close() error {
	if g != nil && g.raw != nil {
		g.raw.Close()
	}
	return nil
}

// SemaphorePermit represents acquired capacity on a Semaphore.
type SemaphorePermit struct {
	raw *capi.SemaphorePermit
}

// Held reports whether the permit still holds semaphore capacity.
func (p *SemaphorePermit) Held() bool {
	if p == nil || p.raw == nil {
		return false
	}
	return p.raw.Held()
}

// Count returns the number of units held by the permit.
func (p *SemaphorePermit) Count() int {
	if p == nil || p.raw == nil {
		return 0
	}
	return p.raw.Count()
}

// Release returns the permit's units to the semaphore immediately.
func (p *SemaphorePermit) Release() {
	if p != nil && p.raw != nil {
		p.raw.Release()
	}
}

// Close releases the permit (if still held) and frees its native handle. Close is idempotent.
func (p *SemaphorePermit) Close() error {
	if p != nil && p.raw != nil {
		p.raw.Close()
	}
	return nil
}

// Semaphore bounds concurrency with FIFO permit acquisition.
type Semaphore struct {
	raw *capi.Semaphore
}

// NewSemaphore creates a Semaphore with the given capacity.
func NewSemaphore(capacity int) (*Semaphore, error) {
	raw, st := capi.NewSemaphore(capacity)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Semaphore{raw: raw}, nil
}

// Capacity returns the total capacity of the semaphore.
func (s *Semaphore) Capacity() int {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.Capacity()
}

// Available returns the number of units currently available.
func (s *Semaphore) Available() int {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.Available()
}

// TryAcquire acquires count units immediately without blocking.
func (s *Semaphore) TryAcquire(count int) (*SemaphorePermit, bool) {
	if s == nil || s.raw == nil {
		return nil, false
	}
	raw, ok := s.raw.TryAcquire(count)
	if !ok {
		return nil, false
	}
	return &SemaphorePermit{raw: raw}, true
}

// Acquire acquires count units, taking a synchronous fast path when available and
// waiting asynchronously on A11's FIFO queue otherwise.
func (s *Semaphore) Acquire(ctx context.Context, count int) (*SemaphorePermit, error) {
	if s == nil || s.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "semaphore is closed")
	}
	if ctx != nil && ctx.Err() != nil {
		return nil, StatusFromError(ctx.Err()).Err()
	}
	if p, ok := s.TryAcquire(count); ok {
		return p, nil
	}
	fut, st := s.raw.AcquireAsync(count)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	defer fut.Close()
	rawPermit, waitSt := fut.Await(ctx)
	if err := statusToErr(waitSt); err != nil {
		if ctx != nil && ctx.Err() != nil {
			_ = fut.Cancel()
		}
		return nil, err
	}
	return &SemaphorePermit{raw: rawPermit}, nil
}

// Close releases the Semaphore handle. Close is idempotent.
func (s *Semaphore) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// Notification is a one-shot thread- and fiber-safe broadcast signal.
type Notification struct {
	raw *capi.Notification
}

// NewNotification creates an unsignaled Notification.
func NewNotification() (*Notification, error) {
	raw, st := capi.NewNotification()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Notification{raw: raw}, nil
}

// Notify signals the notification. It returns true on the first call only.
func (n *Notification) Notify() bool {
	if n == nil || n.raw == nil {
		return false
	}
	return n.raw.Notify()
}

// HasBeenNotified reports whether Notify has been called.
func (n *Notification) HasBeenNotified() bool {
	if n == nil || n.raw == nil {
		return false
	}
	return n.raw.HasBeenNotified()
}

// Wait blocks until the notification is signaled or ctx expires.
func (n *Notification) Wait(ctx context.Context) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "notification is closed")
	}
	if n.raw.HasBeenNotified() {
		return nil
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return StatusFromError(ctx.Err()).Err()
	}
	var deadline time.Time
	if dl, ok := ctx.Deadline(); ok {
		deadline = dl
	}
	var cancelSrc *CancellationSource
	var stopHook func() bool
	var doneHook chan struct{}
	if ctx.Done() != nil {
		var err error
		cancelSrc, err = NewCancellationSource()
		if err != nil {
			return err
		}
		doneHook = make(chan struct{})
		stopHook = context.AfterFunc(ctx, func() {
			defer close(doneHook)
			code := CodeCancelled
			if ctx.Err() == context.DeadlineExceeded {
				code = CodeDeadlineExceeded
			}
			cancelSrc.Cancel(code, ctx.Err().Error())
		})
		defer func() {
			if !stopHook() {
				<-doneHook
			}
			cancelSrc.Close()
		}()
	}
	var rawCancel *capi.CancellationSource
	if cancelSrc != nil {
		rawCancel = cancelSrc.raw
	}
	fut, st := n.raw.WaitFuture(deadline, rawCancel)
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// Close releases the Notification handle. Close is idempotent.
func (n *Notification) Close() error {
	if n != nil && n.raw != nil {
		n.raw.Close()
	}
	return nil
}
