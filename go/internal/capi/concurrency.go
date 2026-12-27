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

package capi

/*
#cgo noescape a11_future_unit_try_get
#cgo nocallback a11_future_unit_try_get
#cgo noescape a11_future_unit_is_ready
#cgo nocallback a11_future_unit_is_ready
#cgo noescape a11_future_unit_destroy
#cgo nocallback a11_future_unit_destroy
#cgo noescape a11_go_arm_future_unit
#cgo nocallback a11_go_arm_future_unit
#cgo noescape a11_future_status_try_get
#cgo nocallback a11_future_status_try_get
#cgo noescape a11_future_status_is_ready
#cgo nocallback a11_future_status_is_ready
#cgo noescape a11_future_status_destroy
#cgo nocallback a11_future_status_destroy
#cgo noescape a11_go_arm_future_status
#cgo nocallback a11_go_arm_future_status
#include <stdlib.h>
#include "bridge.h"
*/
import "C"

import (
	"context"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
	"unsafe"
)

// CancellationSource owns a C-heap a11_cancellation_source_t.
type CancellationSource struct {
	lease Lease
	ptr   *C.a11_cancellation_source_t
}

func NewCancellationSource() (*CancellationSource, StatusData) {
	raw := (*C.a11_cancellation_source_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_cancellation_source_t{}))))
	st := statusFromC(C.a11_cancellation_source_init(raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &CancellationSource{ptr: raw}, StatusData{Code: CodeOK}
}

func NewLinkedCancellationSource(parent *CancellationSource) (*CancellationSource, StatusData) {
	raw := (*C.a11_cancellation_source_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_cancellation_source_t{}))))
	var st StatusData
	if parent != nil {
		if !parent.lease.acquire() {
			C.free(unsafe.Pointer(raw))
			return nil, closedStatus("parent cancellation source")
		}
		st = statusFromC(C.a11_cancellation_source_init_linked(parent.ptr, raw))
		parent.lease.release()
	} else {
		st = statusFromC(C.a11_cancellation_source_init(raw))
	}
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &CancellationSource{ptr: raw}, StatusData{Code: CodeOK}
}

func (cs *CancellationSource) RequestCancel(code int32, reason string) {
	if !cs.lease.acquire() {
		return
	}
	defer cs.lease.release()
	rp, rl := strPtr(reason)
	C.a11_go_cancellation_source_cancel(cs.ptr, C.int32_t(code), rp, rl)
	runtime.KeepAlive(reason)
}

func (cs *CancellationSource) IsCancelled() bool {
	if !cs.lease.acquire() {
		return false
	}
	defer cs.lease.release()
	return bool(C.a11_cancellation_source_is_cancelled(cs.ptr))
}

func (cs *CancellationSource) Close() {
	cs.lease.closeWith(func() {
		if cs.ptr != nil {
			C.a11_cancellation_source_destroy(cs.ptr)
			C.free(unsafe.Pointer(cs.ptr))
			cs.ptr = nil
		}
	})
}

const (
	shortWaitSliceNanos = 2_000_000
	shortWaitBatchNanos = 2_000_000
)

var directWaitActive atomic.Int32

func acquireDirectWait(ctx context.Context, maxNanos int64) (int64, bool) {
	budget := maxNanos
	if ctx != nil && ctx.Done() != nil {
		if ctx.Err() != nil {
			return 0, false
		}
		if dl, ok := ctx.Deadline(); ok {
			rem := time.Until(dl).Nanoseconds()
			if rem <= 0 {
				return 0, false
			}
			if rem < budget {
				budget = rem
			}
		}
	}
	limit := int32(runtime.GOMAXPROCS(0))
	if limit < 4 {
		limit = 4
	}
	if limit > 16 {
		limit = 16
	}
	if directWaitActive.Add(1) > limit {
		directWaitActive.Add(-1)
		return 0, false
	}
	return budget, true
}

func releaseDirectWait() {
	directWaitActive.Add(-1)
}

func contextStatus(ctx context.Context) StatusData {
	if ctx.Err() == context.DeadlineExceeded {
		return StatusData{Code: CodeDeadlineExceeded, Message: ctx.Err().Error()}
	}
	return StatusData{Code: CodeCancelled, Message: ctx.Err().Error()}
}

// --- FutureUnit --------------------------------------------------------------

var futureUnitSlotPool = sync.Pool{
	New: func() any {
		return (*C.a11_future_unit_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_future_unit_t{}))))
	},
}

func allocFutureUnit() *C.a11_future_unit_t {
	return futureUnitSlotPool.Get().(*C.a11_future_unit_t)
}

func recycleFutureUnit(ptr *C.a11_future_unit_t) {
	if ptr != nil {
		futureUnitSlotPool.Put(ptr)
	}
}

type FutureUnit struct {
	lease Lease
	ptr   *C.a11_future_unit_t

	settledOK atomic.Bool
	settled   atomic.Bool
	resSt     StatusData

	armMu   sync.Mutex
	readyCh chan struct{}
	tok     uint64
}

func (f *FutureUnit) FastSettledOK() bool {
	return f.settledOK.Load()
}

func (f *FutureUnit) IsSettled() bool {
	return f.settled.Load()
}

func (f *FutureUnit) IsReady() bool {
	if f.settled.Load() {
		return true
	}
	if !f.lease.acquire() {
		return false
	}
	defer f.lease.release()
	return bool(C.a11_future_unit_is_ready(f.ptr))
}

func (f *FutureUnit) TryGet() (StatusData, bool) {
	if f.settledOK.Load() {
		return StatusData{Code: CodeOK}, true
	}
	if f.settled.Load() {
		return f.resSt, true
	}
	if !f.lease.acquire() {
		return closedStatus("future"), true
	}
	var out C.a11_status_t
	ready := bool(C.a11_future_unit_try_get(f.ptr, &out))
	f.lease.release()
	if !ready {
		return StatusData{}, false
	}
	if C.a11_status_is_ok(out) {
		f.settled.Store(true)
		f.settledOK.Store(true)
		return StatusData{Code: CodeOK}, true
	}
	st := statusFromC(out)
	f.armMu.Lock()
	if !f.settled.Load() {
		f.resSt = st
		f.settled.Store(true)
	}
	cached := f.resSt
	f.armMu.Unlock()
	return cached, true
}

func (f *FutureUnit) Done() <-chan struct{} {
	f.armMu.Lock()
	if f.readyCh != nil {
		ch := f.readyCh
		f.armMu.Unlock()
		return ch
	}
	if f.settled.Load() {
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	if !f.lease.acquire() {
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	if bool(C.a11_future_unit_is_ready(f.ptr)) {
		f.lease.release()
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	tok, ch := registerWaiter()
	f.tok = tok
	f.readyCh = ch
	C.a11_go_arm_future_unit(f.ptr, C.uint64_t(tok))
	f.lease.release()
	f.armMu.Unlock()
	return ch
}

func (f *FutureUnit) Await(ctx context.Context) StatusData {
	if f.settled.Load() {
		return f.resSt
	}
	if st, ready := f.TryGet(); ready {
		return st
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return contextStatus(ctx)
	}
	ch := f.Done()
	select {
	case <-ch:
		if st, ready := f.TryGet(); ready {
			return st
		}
		return closedStatus("future")
	case <-ctx.Done():
		return contextStatus(ctx)
	}
}

func (f *FutureUnit) Cancel() StatusData {
	if !f.lease.acquire() {
		return closedStatus("future")
	}
	defer f.lease.release()
	return statusFromC(C.a11_future_unit_cancel(f.ptr))
}

func (f *FutureUnit) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_future_unit_destroy(f.ptr)
			recycleFutureUnit(f.ptr)
			f.ptr = nil
		}
	})
	f.armMu.Lock()
	tok := f.tok
	f.tok = 0
	f.armMu.Unlock()
	if tok != 0 {
		unregisterWaiter(tok)
	}
}

// --- FutureStatus ------------------------------------------------------------

type FutureStatus struct {
	lease Lease
	ptr   *C.a11_future_status_t

	armMu   sync.Mutex
	readyCh chan struct{}
	tok     uint64
}

var futureStatusSlotPool = sync.Pool{
	New: func() any {
		return (*C.a11_future_status_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_future_status_t{}))))
	},
}

func allocFutureStatus() *C.a11_future_status_t {
	return futureStatusSlotPool.Get().(*C.a11_future_status_t)
}

func recycleFutureStatus(ptr *C.a11_future_status_t) {
	if ptr != nil {
		futureStatusSlotPool.Put(ptr)
	}
}

func (f *FutureStatus) IsReady() bool {
	if !f.lease.acquire() {
		return false
	}
	defer f.lease.release()
	return bool(C.a11_future_status_is_ready(f.ptr))
}

func (f *FutureStatus) TryGet() (inner StatusData, outer StatusData, ready bool) {
	if !f.lease.acquire() {
		return StatusData{}, closedStatus("future"), true
	}
	defer f.lease.release()
	var cOuter, cInner C.a11_status_t
	if !bool(C.a11_future_status_try_get(f.ptr, &cOuter, &cInner)) {
		return StatusData{}, StatusData{}, false
	}
	return statusFromC(cInner), statusFromC(cOuter), true
}

func (f *FutureStatus) Done() <-chan struct{} {
	f.armMu.Lock()
	if f.readyCh != nil {
		ch := f.readyCh
		f.armMu.Unlock()
		return ch
	}
	if !f.lease.acquire() {
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	if bool(C.a11_future_status_is_ready(f.ptr)) {
		f.lease.release()
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	tok, ch := registerWaiter()
	f.tok = tok
	f.readyCh = ch
	C.a11_go_arm_future_status(f.ptr, C.uint64_t(tok))
	f.lease.release()
	f.armMu.Unlock()
	return ch
}

func (f *FutureStatus) Await(ctx context.Context) (StatusData, StatusData) {
	if inner, outer, ready := f.TryGet(); ready {
		return inner, outer
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return StatusData{}, contextStatus(ctx)
	}
	ch := f.Done()
	select {
	case <-ch:
		if inner, outer, ready := f.TryGet(); ready {
			return inner, outer
		}
		return StatusData{}, closedStatus("future")
	case <-ctx.Done():
		return StatusData{}, contextStatus(ctx)
	}
}

func (f *FutureStatus) Cancel() StatusData {
	if !f.lease.acquire() {
		return closedStatus("future")
	}
	defer f.lease.release()
	return statusFromC(C.a11_future_status_cancel(f.ptr))
}

func (f *FutureStatus) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_future_status_destroy(f.ptr)
			recycleFutureStatus(f.ptr)
			f.ptr = nil
		}
	})
	f.armMu.Lock()
	tok := f.tok
	f.tok = 0
	f.armMu.Unlock()
	if tok != 0 {
		unregisterWaiter(tok)
	}
}

// --- FutureInt64 -------------------------------------------------------------

type FutureInt64 struct {
	lease Lease
	ptr   *C.a11_future_int64_t

	armMu   sync.Mutex
	readyCh chan struct{}
	tok     uint64
}

func allocFutureInt64() *C.a11_future_int64_t {
	return (*C.a11_future_int64_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_future_int64_t{}))))
}

func (f *FutureInt64) IsReady() bool {
	if !f.lease.acquire() {
		return false
	}
	defer f.lease.release()
	return bool(C.a11_future_int64_is_ready(f.ptr))
}

func (f *FutureInt64) TryGet() (int64, StatusData, bool) {
	if !f.lease.acquire() {
		return 0, closedStatus("future"), true
	}
	defer f.lease.release()
	var cSt C.a11_status_t
	var val C.int64_t
	if !bool(C.a11_future_int64_try_get(f.ptr, &cSt, &val)) {
		return 0, StatusData{}, false
	}
	return int64(val), statusFromC(cSt), true
}

func (f *FutureInt64) Done() <-chan struct{} {
	f.armMu.Lock()
	if f.readyCh != nil {
		ch := f.readyCh
		f.armMu.Unlock()
		return ch
	}
	if !f.lease.acquire() {
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	if bool(C.a11_future_int64_is_ready(f.ptr)) {
		f.lease.release()
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	tok, ch := registerWaiter()
	f.tok = tok
	f.readyCh = ch
	C.a11_go_arm_future_int64(f.ptr, C.uint64_t(tok))
	f.lease.release()
	f.armMu.Unlock()
	return ch
}

func (f *FutureInt64) Await(ctx context.Context) (int64, StatusData) {
	if v, st, ready := f.TryGet(); ready {
		return v, st
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return 0, contextStatus(ctx)
	}
	ch := f.Done()
	select {
	case <-ch:
		if v, st, ready := f.TryGet(); ready {
			return v, st
		}
		return 0, closedStatus("future")
	case <-ctx.Done():
		return 0, contextStatus(ctx)
	}
}

func (f *FutureInt64) Cancel() StatusData {
	if !f.lease.acquire() {
		return closedStatus("future")
	}
	defer f.lease.release()
	return statusFromC(C.a11_future_int64_cancel(f.ptr))
}

func (f *FutureInt64) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_future_int64_destroy(f.ptr)
			C.free(unsafe.Pointer(f.ptr))
			f.ptr = nil
		}
	})
	f.armMu.Lock()
	tok := f.tok
	f.tok = 0
	f.armMu.Unlock()
	if tok != 0 {
		unregisterWaiter(tok)
	}
}

// --- Sleep, BlockingPool, Strand ---------------------------------------------

func SleepFor(delayNanos int64, cancelSrc *CancellationSource) (*FutureUnit, StatusData) {
	raw := allocFutureUnit()
	var st StatusData
	if cancelSrc != nil {
		if !cancelSrc.lease.acquire() {
			recycleFutureUnit(raw)
			return nil, closedStatus("cancellation source")
		}
		st = statusFromC(C.a11_sleep_for(C.int64_t(delayNanos), cancelSrc.ptr, raw))
		cancelSrc.lease.release()
	} else {
		st = statusFromC(C.a11_sleep_for(C.int64_t(delayNanos), nil, raw))
	}
	if !st.IsOK() {
		recycleFutureUnit(raw)
		return nil, st
	}
	return &FutureUnit{ptr: raw}, StatusData{Code: CodeOK}
}

type BlockingPool struct {
	lease Lease
	ptr   *C.a11_blocking_pool_t
	wg    waitTracker
}

func NewBlockingPool(workers, queueCapacity int) (*BlockingPool, StatusData) {
	if workers < 0 {
		workers = 0
	}
	if queueCapacity < 0 {
		queueCapacity = 0
	}
	raw := (*C.a11_blocking_pool_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_blocking_pool_t{}))))
	st := statusFromC(C.a11_blocking_pool_init(C.size_t(workers), C.size_t(queueCapacity), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &BlockingPool{ptr: raw}, StatusData{Code: CodeOK}
}

func (p *BlockingPool) TryPost(fn func()) StatusData {
	if fn == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "work function is nil"}
	}
	if !p.lease.acquire() {
		return closedStatus("blocking pool")
	}
	defer p.lease.release()
	tok := registerWorkEntry(fn, &p.wg)
	st := statusFromC(C.a11_go_blocking_pool_try_post(p.ptr, C.uint64_t(tok)))
	if !st.IsOK() {
		unregisterTaskEntry(tok)
	}
	return st
}

func (p *BlockingPool) Execute(fn func() StatusData) StatusData {
	if fn == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "task function is nil"}
	}
	if !p.lease.acquire() {
		return closedStatus("blocking pool")
	}
	defer p.lease.release()
	tok := registerTaskEntry(fn, &p.wg)
	defer unregisterTaskEntry(tok)
	st := statusFromC(C.a11_go_blocking_pool_execute(p.ptr, C.uint64_t(tok)))
	p.wg.Wait()
	return st
}

func (p *BlockingPool) WaitIdle() {
	if !p.lease.acquire() {
		return
	}
	C.a11_blocking_pool_wait_idle(p.ptr)
	p.lease.release()
	p.wg.Wait()
}

func (p *BlockingPool) Concurrency() int {
	if !p.lease.acquire() {
		return 0
	}
	defer p.lease.release()
	return int(C.a11_blocking_pool_concurrency(p.ptr))
}

func (p *BlockingPool) IsWorker() bool {
	if !p.lease.acquire() {
		return false
	}
	defer p.lease.release()
	return bool(C.a11_blocking_pool_is_worker(p.ptr))
}

func (p *BlockingPool) Close() {
	p.lease.closeWith(func() {
		if p.ptr != nil {
			C.a11_blocking_pool_destroy(p.ptr)
			C.free(unsafe.Pointer(p.ptr))
			p.ptr = nil
		}
	})
	p.wg.Wait()
}

type Strand struct {
	lease Lease
	ptr   *C.a11_strand_t
	wg    waitTracker
}

func NewStrand(maxBatchPerTurn int) (*Strand, StatusData) {
	if maxBatchPerTurn < 0 {
		maxBatchPerTurn = 0
	}
	raw := (*C.a11_strand_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_strand_t{}))))
	st := statusFromC(C.a11_strand_init(C.size_t(maxBatchPerTurn), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &Strand{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *Strand) PostTask(fn func() StatusData) (*FutureUnit, StatusData) {
	if fn == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "task function is nil"}
	}
	if !s.lease.acquire() {
		return nil, closedStatus("strand")
	}
	defer s.lease.release()
	tok := registerTaskEntry(fn, &s.wg)
	fut := allocFutureUnit()
	st := statusFromC(C.a11_go_strand_post_task(s.ptr, C.uint64_t(tok), fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		unregisterTaskEntry(tok)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *Strand) DrainAsync() (*FutureUnit, StatusData) {
	if !s.lease.acquire() {
		return nil, closedStatus("strand")
	}
	defer s.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_strand_drain_async(s.ptr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *Strand) WaitHandlers() {
	s.wg.Wait()
}

func (s *Strand) CloseWithReason(reason StatusData) {
	if !s.lease.acquire() {
		return
	}
	defer s.lease.release()
	cst := statusToC(reason)
	defer C.a11_status_destroy(&cst)
	C.a11_strand_close(s.ptr, cst)
}

func (s *Strand) IsClosed() bool {
	if !s.lease.acquire() {
		return true
	}
	defer s.lease.release()
	return bool(C.a11_strand_is_closed(s.ptr))
}

func (s *Strand) Close() {
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_strand_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
	s.wg.Wait()
}

// --- TaskGroup ---------------------------------------------------------------

const (
	TaskGroupRunToCompletion int32 = int32(C.A11_TASK_GROUP_RUN_TO_COMPLETION)
	TaskGroupFailFast        int32 = int32(C.A11_TASK_GROUP_FAIL_FAST)
)

type TaskGroup struct {
	lease Lease
	ptr   *C.a11_task_group_t
	wg    waitTracker
}

func NewTaskGroup(policy int32) (*TaskGroup, StatusData) {
	raw := (*C.a11_task_group_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_task_group_t{}))))
	st := statusFromC(C.a11_task_group_init(C.int32_t(policy), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &TaskGroup{ptr: raw}, StatusData{Code: CodeOK}
}

func (g *TaskGroup) Spawn(fn func() StatusData) (*FutureUnit, StatusData) {
	if fn == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "task function is nil"}
	}
	if !g.lease.acquire() {
		return nil, closedStatus("task group")
	}
	defer g.lease.release()
	tok := registerTaskEntry(fn, &g.wg)
	fut := allocFutureUnit()
	st := statusFromC(C.a11_go_task_group_spawn(g.ptr, C.uint64_t(tok), fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		unregisterTaskEntry(tok)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (g *TaskGroup) Track(fut *FutureUnit) StatusData {
	if fut == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "future is nil"}
	}
	if !g.lease.acquire() {
		return closedStatus("task group")
	}
	defer g.lease.release()
	if !fut.lease.acquire() {
		return closedStatus("future")
	}
	defer fut.lease.release()
	return statusFromC(C.a11_task_group_track(g.ptr, fut.ptr))
}

func (g *TaskGroup) Seal() {
	if !g.lease.acquire() {
		return
	}
	defer g.lease.release()
	C.a11_task_group_seal(g.ptr)
}

func (g *TaskGroup) CancelAll() {
	if !g.lease.acquire() {
		return
	}
	defer g.lease.release()
	C.a11_task_group_cancel_all(g.ptr)
}

func (g *TaskGroup) DrainAsync() (*FutureUnit, StatusData) {
	if !g.lease.acquire() {
		return nil, closedStatus("task group")
	}
	defer g.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_task_group_drain_async(g.ptr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (g *TaskGroup) WaitHandlers() {
	g.wg.Wait()
}

func (g *TaskGroup) ActiveCount() int {
	if !g.lease.acquire() {
		return 0
	}
	defer g.lease.release()
	return int(C.a11_task_group_active_count(g.ptr))
}

func (g *TaskGroup) Close() {
	g.lease.closeWith(func() {
		if g.ptr != nil {
			C.a11_task_group_destroy(g.ptr)
			C.free(unsafe.Pointer(g.ptr))
			g.ptr = nil
		}
	})
	g.wg.Wait()
}

// --- Semaphore & SemaphorePermit ---------------------------------------------

type Semaphore struct {
	lease Lease
	ptr   *C.a11_semaphore_t
}

func NewSemaphore(capacity int) (*Semaphore, StatusData) {
	if capacity < 0 {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "negative semaphore capacity"}
	}
	raw := (*C.a11_semaphore_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_semaphore_t{}))))
	st := statusFromC(C.a11_semaphore_init(C.size_t(capacity), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &Semaphore{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *Semaphore) Capacity() int {
	if !s.lease.acquire() {
		return 0
	}
	defer s.lease.release()
	return int(C.a11_semaphore_capacity(s.ptr))
}

func (s *Semaphore) Available() int {
	if !s.lease.acquire() {
		return 0
	}
	defer s.lease.release()
	return int(C.a11_semaphore_available(s.ptr))
}

func (s *Semaphore) TryAcquire(count int) (*SemaphorePermit, bool) {
	if count < 0 || !s.lease.acquire() {
		return nil, false
	}
	defer s.lease.release()
	raw := (*C.a11_semaphore_permit_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_semaphore_permit_t{}))))
	if !bool(C.a11_semaphore_try_acquire(s.ptr, C.size_t(count), raw)) {
		C.free(unsafe.Pointer(raw))
		return nil, false
	}
	return &SemaphorePermit{ptr: raw}, true
}

func (s *Semaphore) AcquireAsync(count int) (*FutureSemaphorePermit, StatusData) {
	if count < 0 {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "negative acquire count"}
	}
	if !s.lease.acquire() {
		return nil, closedStatus("semaphore")
	}
	defer s.lease.release()
	raw := (*C.a11_future_semaphore_permit_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_future_semaphore_permit_t{}))))
	st := statusFromC(C.a11_semaphore_acquire_async(s.ptr, C.size_t(count), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &FutureSemaphorePermit{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *Semaphore) Close() {
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_semaphore_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type SemaphorePermit struct {
	lease Lease
	ptr   *C.a11_semaphore_permit_t
}

func (p *SemaphorePermit) Held() bool {
	if !p.lease.acquire() {
		return false
	}
	defer p.lease.release()
	return bool(C.a11_semaphore_permit_held(p.ptr))
}

func (p *SemaphorePermit) Count() int {
	if !p.lease.acquire() {
		return 0
	}
	defer p.lease.release()
	return int(C.a11_semaphore_permit_count(p.ptr))
}

func (p *SemaphorePermit) Release() {
	if !p.lease.acquire() {
		return
	}
	defer p.lease.release()
	C.a11_semaphore_permit_release(p.ptr)
}

func (p *SemaphorePermit) Close() {
	p.lease.closeWith(func() {
		if p.ptr != nil {
			C.a11_semaphore_permit_destroy(p.ptr)
			C.free(unsafe.Pointer(p.ptr))
			p.ptr = nil
		}
	})
}

type FutureSemaphorePermit struct {
	lease Lease
	ptr   *C.a11_future_semaphore_permit_t

	armMu   sync.Mutex
	readyCh chan struct{}
	resCh   chan semPermitResult
	tok     uint64
	taken   bool
	cached  semPermitResult
}

func (f *FutureSemaphorePermit) IsReady() bool {
	if !f.lease.acquire() {
		return false
	}
	defer f.lease.release()
	return bool(C.a11_future_semaphore_permit_is_ready(f.ptr))
}

func (f *FutureSemaphorePermit) TryTake() (*SemaphorePermit, StatusData, bool) {
	f.armMu.Lock()
	if f.resCh != nil {
		select {
		case res := <-f.resCh:
			f.cached = res
			f.taken = true
			f.resCh = nil
			p := f.cached.permit
			f.cached.permit = nil
			st := f.cached.status
			f.armMu.Unlock()
			return p, st, true
		default:
			f.armMu.Unlock()
			return nil, StatusData{}, false
		}
	}
	if f.taken {
		st := f.cached.status
		p := f.cached.permit
		f.cached.permit = nil
		f.armMu.Unlock()
		return p, st, true
	}
	f.armMu.Unlock()

	if !f.lease.acquire() {
		return nil, closedStatus("semaphore permit future"), true
	}
	defer f.lease.release()
	raw := (*C.a11_semaphore_permit_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_semaphore_permit_t{}))))
	var cSt C.a11_status_t
	if !bool(C.a11_future_semaphore_permit_try_take(f.ptr, &cSt, raw)) {
		C.free(unsafe.Pointer(raw))
		return nil, StatusData{}, false
	}
	st := statusFromC(cSt)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st, true
	}
	return &SemaphorePermit{ptr: raw}, st, true
}

func (f *FutureSemaphorePermit) Done() <-chan struct{} {
	f.armMu.Lock()
	if f.readyCh != nil {
		ch := f.readyCh
		f.armMu.Unlock()
		return ch
	}
	if !f.lease.acquire() {
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	if bool(C.a11_future_semaphore_permit_is_ready(f.ptr)) {
		f.lease.release()
		ch := make(chan struct{})
		close(ch)
		f.readyCh = ch
		f.armMu.Unlock()
		return ch
	}
	tok, resCh := registerSemWaiter()
	readyCh := make(chan struct{})
	f.tok = tok
	f.resCh = resCh
	f.readyCh = readyCh
	C.a11_go_arm_future_sem_permit(f.ptr, C.uint64_t(tok))
	f.lease.release()
	f.armMu.Unlock()
	go func() {
		res, ok := <-resCh
		f.armMu.Lock()
		if ok {
			f.cached = res
			f.taken = true
			f.resCh = nil
		}
		f.armMu.Unlock()
		close(readyCh)
	}()
	return readyCh
}

func (f *FutureSemaphorePermit) Await(ctx context.Context) (*SemaphorePermit, StatusData) {
	if p, st, ready := f.TryTake(); ready {
		return p, st
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return nil, contextStatus(ctx)
	}
	f.armMu.Lock()
	if f.resCh == nil && !f.taken && f.readyCh == nil {
		if !f.lease.acquire() {
			f.armMu.Unlock()
			return nil, closedStatus("semaphore permit future")
		}
		// Direct channel wait without extra goroutine when Done() was not requested.
		tok, resCh := registerSemWaiter()
		f.tok = tok
		f.resCh = resCh
		C.a11_go_arm_future_sem_permit(f.ptr, C.uint64_t(tok))
		f.lease.release()
		f.armMu.Unlock()
		select {
		case res := <-resCh:
			f.armMu.Lock()
			f.resCh = nil
			f.taken = true
			f.armMu.Unlock()
			return res.permit, res.status
		case <-ctx.Done():
			return nil, contextStatus(ctx)
		}
	}
	f.armMu.Unlock()

	ch := f.Done()
	select {
	case <-ch:
		p, st, _ := f.TryTake()
		return p, st
	case <-ctx.Done():
		return nil, contextStatus(ctx)
	}
}

func (f *FutureSemaphorePermit) Cancel() StatusData {
	if !f.lease.acquire() {
		return closedStatus("semaphore permit future")
	}
	defer f.lease.release()
	return statusFromC(C.a11_future_semaphore_permit_cancel(f.ptr))
}

func (f *FutureSemaphorePermit) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_future_semaphore_permit_destroy(f.ptr)
			C.free(unsafe.Pointer(f.ptr))
			f.ptr = nil
		}
	})
	f.armMu.Lock()
	tok := f.tok
	f.tok = 0
	leftover := f.cached.permit
	f.cached.permit = nil
	resCh := f.resCh
	f.resCh = nil
	f.armMu.Unlock()
	if leftover != nil {
		leftover.Close()
	}
	if tok != 0 {
		unregisterSemWaiter(tok)
	}
	if resCh != nil {
		select {
		case res := <-resCh:
			if res.permit != nil {
				res.permit.Close()
			}
		default:
		}
	}
}

// --- Notification ------------------------------------------------------------

type Notification struct {
	lease    Lease
	ptr      *C.a11_notification_t
	notified atomic.Bool
}

func NewNotification() (*Notification, StatusData) {
	raw := (*C.a11_notification_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_notification_t{}))))
	st := statusFromC(C.a11_notification_init(raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &Notification{ptr: raw}, StatusData{Code: CodeOK}
}

func (n *Notification) Notify() bool {
	if !n.lease.acquire() {
		return false
	}
	defer n.lease.release()
	first := bool(C.a11_notification_notify(n.ptr))
	n.notified.Store(true)
	return first
}

func (n *Notification) HasBeenNotified() bool {
	if n.notified.Load() {
		return true
	}
	if !n.lease.acquire() {
		return false
	}
	defer n.lease.release()
	ok := bool(C.a11_notification_has_been_notified(n.ptr))
	if ok {
		n.notified.Store(true)
	}
	return ok
}

func (n *Notification) WaitFuture(deadline time.Time, cancelSrc *CancellationSource) (*FutureUnit, StatusData) {
	if !n.lease.acquire() {
		return nil, closedStatus("notification")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	var st StatusData
	if cancelSrc != nil {
		if !cancelSrc.lease.acquire() {
			recycleFutureUnit(fut)
			return nil, closedStatus("cancellation source")
		}
		st = statusFromC(C.a11_notification_wait(n.ptr, timeToC(deadline), cancelSrc.ptr, fut))
		cancelSrc.lease.release()
	} else {
		st = statusFromC(C.a11_notification_wait(n.ptr, timeToC(deadline), nil, fut))
	}
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (n *Notification) Close() {
	n.lease.closeWith(func() {
		if n.ptr != nil {
			C.a11_notification_destroy(n.ptr)
			C.free(unsafe.Pointer(n.ptr))
			n.ptr = nil
		}
	})
}
