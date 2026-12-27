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
#cgo nocallback a11_go_drain_events
#cgo noescape a11_go_finish_promise_ok
#cgo nocallback a11_go_finish_promise_ok
#cgo noescape a11_go_finish_promise_status
#cgo nocallback a11_go_finish_promise_status
#cgo noescape a11_go_finish_promise_ok_val
#cgo nocallback a11_go_finish_promise_ok_val
#cgo noescape a11_go_finish_promise_status_val
#cgo nocallback a11_go_finish_promise_status_val
#include <stdlib.h>
#include "bridge.h"
*/
import "C"

import (
	"fmt"
	"sync"
	"sync/atomic"
	"unsafe"
)

const (
	driverBatchSize       = 64
	driverPollTimeoutMs   = -1
	maxConcurrentHandlers = 1024
)

type ActionInvokeFunc func(act *Action, settle func(StatusData))

type waitTracker struct {
	active  atomic.Int64
	waiting atomic.Bool
	mu      sync.Mutex
	doneCh  chan struct{}
}

func (w *waitTracker) Add(delta int) {
	if w.active.Add(int64(delta)) == 0 && w.waiting.Load() {
		w.mu.Lock()
		if w.active.Load() == 0 && w.doneCh != nil {
			close(w.doneCh)
			w.doneCh = nil
			w.waiting.Store(false)
		}
		w.mu.Unlock()
	}
}

func (w *waitTracker) Done() {
	w.Add(-1)
}

func (w *waitTracker) Wait() {
	for {
		if w.active.Load() == 0 {
			return
		}
		w.mu.Lock()
		w.waiting.Store(true)
		if w.active.Load() == 0 {
			w.waiting.Store(false)
			w.mu.Unlock()
			return
		}
		if w.doneCh == nil {
			w.doneCh = make(chan struct{})
		}
		ch := w.doneCh
		w.mu.Unlock()
		<-ch
	}
}

type handlerEntry struct {
	fn func(act *Action) StatusData
	wg *waitTracker
}

type taskEntry struct {
	workFn func()
	taskFn func() StatusData
	wg     *waitTracker
}

type callbackEntry struct {
	wireMsgFn  func(msg *WireMessage) StatusData
	wireDoneFn func() StatusData
	streamFn   func(stream *WireStream) StatusData
	sessMsgFn  func(sess *Session, stream *WireStream, msg *WireMessage) StatusData
	sessDoneFn func(sess *Session, stream *WireStream) StatusData
	servConnFn func(sess *Session, stream *WireStream) StatusData
}

type semPermitResult struct {
	permit *SemaphorePermit
	status StatusData
}

var (
	driverOnce sync.Once
	nextToken  atomic.Uint64

	driverMu    sync.Mutex
	waiters     = make(map[uint64]chan struct{})
	semWaiters  = make(map[uint64]chan semPermitResult)
	handlers    = make(map[uint64]*handlerEntry)
	tasks       = make(map[uint64]*taskEntry)
	callbacks   = make(map[uint64]*callbackEntry)
	handlerSem  = make(chan struct{}, maxConcurrentHandlers)
	allHandlers waitTracker
)

func ensureDriver() {
	driverOnce.Do(func() {
		C.a11_go_queue_init()
		go runDriverLoop()
	})
}

func runDriverLoop() {
	buf := (*C.a11_go_event_t)(C.calloc(driverBatchSize, C.size_t(unsafe.Sizeof(C.a11_go_event_t{}))))
	defer C.free(unsafe.Pointer(buf))
	events := unsafe.Slice(buf, driverBatchSize)

	for {
		n := int(C.a11_go_drain_events(buf, driverBatchSize, driverPollTimeoutMs))
		for i := 0; i < n; i++ {
			ev := events[i]
			switch ev.kind {
			case C.A11_GO_EV_FUTURE_READY:
				handleFutureReady(uint64(ev.token))
			case C.A11_GO_EV_ACTION_INVOKE:
				handleActionInvoke(uint64(ev.token), ev.action_val, ev.promise_val)
			case C.A11_GO_EV_HANDLER_DESTROY:
				driverMu.Lock()
				delete(handlers, uint64(ev.token))
				driverMu.Unlock()
			case C.A11_GO_EV_WORK_RUN:
				handleTaskRun(uint64(ev.token), ev.promise, false)
			case C.A11_GO_EV_TASK_RUN:
				handleTaskRun(uint64(ev.token), ev.promise, true)
			case C.A11_GO_EV_TASK_DESTROY:
				driverMu.Lock()
				delete(tasks, uint64(ev.token))
				driverMu.Unlock()
			case C.A11_GO_EV_SEM_PERMIT_READY:
				handleSemPermitReady(uint64(ev.token), ev.status, ev.permit)
			case C.A11_GO_EV_WIRE_MESSAGE:
				handleWireMessage(uint64(ev.token), ev.flags != 0, ev.message, ev.promise)
			case C.A11_GO_EV_WIRE_DONE:
				handleWireDone(uint64(ev.token), ev.promise)
			case C.A11_GO_EV_STREAM_ACCEPT:
				handleStreamAccept(uint64(ev.token), ev.stream, ev.promise)
			case C.A11_GO_EV_SESSION_MESSAGE:
				handleSessionMessage(uint64(ev.token), ev.session, ev.stream, ev.flags != 0, ev.message, ev.promise)
			case C.A11_GO_EV_SESSION_DONE:
				handleSessionDone(uint64(ev.token), ev.session, ev.stream, ev.promise)
			case C.A11_GO_EV_SERVICE_CONNECTION:
				handleServiceConnection(uint64(ev.token), ev.session, ev.stream, ev.promise)
			case C.A11_GO_EV_CALLBACK_DESTROY:
				driverMu.Lock()
				delete(callbacks, uint64(ev.token))
				driverMu.Unlock()
			case C.A11_GO_EV_SHUTDOWN:
				return
			}
		}
	}
}

func registerWaiter() (uint64, chan struct{}) {
	ensureDriver()
	tok := nextToken.Add(1)
	ch := make(chan struct{})
	driverMu.Lock()
	waiters[tok] = ch
	driverMu.Unlock()
	return tok, ch
}

func unregisterWaiter(tok uint64) {
	driverMu.Lock()
	delete(waiters, tok)
	driverMu.Unlock()
}

func handleFutureReady(tok uint64) {
	driverMu.Lock()
	ch, ok := waiters[tok]
	if ok {
		delete(waiters, tok)
	}
	driverMu.Unlock()
	if ok {
		close(ch)
	}
}

func registerSemWaiter() (uint64, chan semPermitResult) {
	ensureDriver()
	tok := nextToken.Add(1)
	ch := make(chan semPermitResult, 1)
	driverMu.Lock()
	semWaiters[tok] = ch
	driverMu.Unlock()
	return tok, ch
}

func unregisterSemWaiter(tok uint64) {
	driverMu.Lock()
	ch, ok := semWaiters[tok]
	delete(semWaiters, tok)
	driverMu.Unlock()
	if ok {
		select {
		case res := <-ch:
			if res.permit != nil {
				res.permit.Close()
			}
		default:
		}
	}
}

func handleSemPermitReady(tok uint64, cSt C.a11_status_t, rawPermit *C.a11_semaphore_permit_t) {
	st := statusFromC(cSt)
	driverMu.Lock()
	ch, ok := semWaiters[tok]
	if ok {
		delete(semWaiters, tok)
	}
	driverMu.Unlock()
	if !ok {
		if rawPermit != nil {
			C.a11_semaphore_permit_destroy(rawPermit)
			C.free(unsafe.Pointer(rawPermit))
		}
		return
	}
	var p *SemaphorePermit
	if st.IsOK() && rawPermit != nil {
		p = &SemaphorePermit{ptr: rawPermit}
	} else if rawPermit != nil {
		C.a11_semaphore_permit_destroy(rawPermit)
		C.free(unsafe.Pointer(rawPermit))
	}
	ch <- semPermitResult{permit: p, status: st}
	close(ch)
}

func registerHandlerEntry(fn func(act *Action) StatusData, wg *waitTracker) uint64 {
	ensureDriver()
	tok := nextToken.Add(1)
	driverMu.Lock()
	handlers[tok] = &handlerEntry{fn: fn, wg: wg}
	driverMu.Unlock()
	return tok
}

func unregisterHandlerEntry(tok uint64) {
	driverMu.Lock()
	delete(handlers, tok)
	driverMu.Unlock()
}

func registerWorkEntry(fn func(), wg *waitTracker) uint64 {
	ensureDriver()
	tok := nextToken.Add(1)
	driverMu.Lock()
	tasks[tok] = &taskEntry{workFn: fn, wg: wg}
	driverMu.Unlock()
	return tok
}

func registerTaskEntry(fn func() StatusData, wg *waitTracker) uint64 {
	ensureDriver()
	tok := nextToken.Add(1)
	driverMu.Lock()
	tasks[tok] = &taskEntry{taskFn: fn, wg: wg}
	driverMu.Unlock()
	return tok
}

func unregisterTaskEntry(tok uint64) {
	driverMu.Lock()
	delete(tasks, tok)
	driverMu.Unlock()
}

func finishPromise(prom *C.a11_promise_unit_t, st StatusData) {
	if prom == nil {
		return
	}
	if st.IsOK() {
		C.a11_go_finish_promise_ok(prom)
		return
	}
	C.a11_go_finish_promise_status(prom, statusToC(st))
}

func finishPromiseVal(prom C.a11_promise_unit_t, st StatusData) {
	if st.IsOK() {
		C.a11_go_finish_promise_ok_val(prom)
		return
	}
	C.a11_go_finish_promise_status_val(prom, statusToC(st))
}

func handleActionInvoke(tok uint64, rawActVal C.a11_action_t, prom C.a11_promise_unit_t) {
	driverMu.Lock()
	entry := handlers[tok]
	driverMu.Unlock()
	if entry == nil {
		C.a11_action_destroy(&rawActVal)
		finishPromiseVal(prom, StatusData{Code: CodeNotFound, Message: "action handler unregistered"})
		return
	}
	select {
	case handlerSem <- struct{}{}:
	default:
		C.a11_action_destroy(&rawActVal)
		finishPromiseVal(prom, StatusData{Code: CodeResourceExhausted, Message: "max concurrent Go action handlers reached"})
		return
	}
	rawAct := allocAction()
	*rawAct = rawActVal
	if entry.wg != nil {
		entry.wg.Add(1)
	}
	allHandlers.Add(1)
	act := &Action{ptr: rawAct}
	go func() {
		completed := false
		result := StatusData{Code: CodeOK}
		defer func() {
			if r := recover(); r != nil {
				result = StatusData{
					Code:    CodeInternal,
					Message: fmt.Sprintf("action handler panic: %v", r),
				}
			} else if !completed {
				result = StatusData{
					Code:    CodeInternal,
					Message: "action handler exited abnormally via runtime.Goexit",
				}
			}
			// Release action handle before settling so callers see clean counts.
			act.Close()
			finishPromiseVal(prom, result)
			<-handlerSem
			if entry.wg != nil {
				entry.wg.Done()
			}
			allHandlers.Done()
		}()
		result = entry.fn(act)
		completed = true
	}()
}

func handleTaskRun(tok uint64, prom *C.a11_promise_unit_t, returnsStatus bool) {
	driverMu.Lock()
	entry := tasks[tok]
	driverMu.Unlock()
	if entry == nil {
		finishPromise(prom, StatusData{Code: CodeNotFound, Message: "task callback missing"})
		return
	}
	if entry.wg != nil {
		entry.wg.Add(1)
	}
	allHandlers.Add(1)
	go func() {
		completed := false
		result := StatusData{Code: CodeOK}
		defer func() {
			if r := recover(); r != nil {
				result = StatusData{
					Code:    CodeInternal,
					Message: fmt.Sprintf("callback panic: %v", r),
				}
			} else if !completed {
				result = StatusData{
					Code:    CodeInternal,
					Message: "callback exited abnormally via runtime.Goexit",
				}
			}
			finishPromise(prom, result)
			if entry.wg != nil {
				entry.wg.Done()
			}
			allHandlers.Done()
		}()
		if returnsStatus {
			result = entry.taskFn()
		} else {
			entry.workFn()
		}
		completed = true
	}()
}

// WaitActiveHandlers blocks until all dispatched Go handlers and tasks finish cleanup.
func WaitActiveHandlers() {
	allHandlers.Wait()
}

func registerCallbackEntry(entry *callbackEntry) uint64 {
	ensureDriver()
	tok := nextToken.Add(1)
	driverMu.Lock()
	callbacks[tok] = entry
	driverMu.Unlock()
	return tok
}

func lookupCallback(tok uint64) *callbackEntry {
	driverMu.Lock()
	entry := callbacks[tok]
	driverMu.Unlock()
	return entry
}

func runCallbackWithRecovery(prom *C.a11_promise_unit_t, cleanup func(), fn func() StatusData) {
	select {
	case handlerSem <- struct{}{}:
	default:
		if cleanup != nil {
			cleanup()
		}
		finishPromise(prom, StatusData{Code: CodeResourceExhausted, Message: "max concurrent Go callbacks reached"})
		return
	}
	allHandlers.Add(1)
	go func() {
		completed := false
		result := StatusData{Code: CodeOK}
		defer func() {
			if r := recover(); r != nil {
				result = StatusData{
					Code:    CodeInternal,
					Message: fmt.Sprintf("callback panic: %v", r),
				}
			} else if !completed {
				result = StatusData{
					Code:    CodeInternal,
					Message: "callback exited abnormally via runtime.Goexit",
				}
			}
			if cleanup != nil {
				cleanup()
			}
			finishPromise(prom, result)
			<-handlerSem
			allHandlers.Done()
		}()
		result = fn()
		completed = true
	}()
}

func handleWireMessage(tok uint64, hasMsg bool, rawMsg *C.a11_wire_message_t, prom *C.a11_promise_unit_t) {
	var msg *WireMessage
	if hasMsg && rawMsg != nil {
		msg = &WireMessage{ptr: rawMsg}
	}
	cleanup := func() {
		if msg != nil {
			msg.Close()
		}
	}
	entry := lookupCallback(tok)
	if entry == nil || entry.wireMsgFn == nil {
		cleanup()
		finishPromise(prom, StatusData{Code: CodeOK})
		return
	}
	runCallbackWithRecovery(prom, cleanup, func() StatusData {
		return entry.wireMsgFn(msg)
	})
}

func handleWireDone(tok uint64, prom *C.a11_promise_unit_t) {
	entry := lookupCallback(tok)
	if entry == nil || entry.wireDoneFn == nil {
		finishPromise(prom, StatusData{Code: CodeOK})
		return
	}
	runCallbackWithRecovery(prom, nil, entry.wireDoneFn)
}

func handleStreamAccept(tok uint64, rawStream *C.a11_wire_stream_t, prom *C.a11_promise_unit_t) {
	var stream *WireStream
	if rawStream != nil {
		stream = &WireStream{ptr: rawStream}
	}
	cleanup := func() {
		if stream != nil {
			stream.Close()
		}
	}
	entry := lookupCallback(tok)
	if entry == nil || entry.streamFn == nil {
		cleanup()
		finishPromise(prom, StatusData{Code: CodeNotFound, Message: "stream handler unregistered"})
		return
	}
	runCallbackWithRecovery(prom, cleanup, func() StatusData {
		return entry.streamFn(stream)
	})
}

func handleSessionMessage(tok uint64, rawSess *C.a11_session_t, rawStream *C.a11_wire_stream_t, hasMsg bool, rawMsg *C.a11_wire_message_t, prom *C.a11_promise_unit_t) {
	var sess *Session
	if rawSess != nil {
		sess = &Session{ptr: rawSess}
	}
	var stream *WireStream
	if rawStream != nil {
		stream = &WireStream{ptr: rawStream}
	}
	var msg *WireMessage
	if hasMsg && rawMsg != nil {
		msg = &WireMessage{ptr: rawMsg}
	}
	cleanup := func() {
		if msg != nil {
			msg.Close()
		}
		if stream != nil {
			stream.Close()
		}
		if sess != nil {
			sess.Close()
		}
	}
	entry := lookupCallback(tok)
	if entry == nil || entry.sessMsgFn == nil {
		cleanup()
		finishPromise(prom, StatusData{Code: CodeOK})
		return
	}
	runCallbackWithRecovery(prom, cleanup, func() StatusData {
		return entry.sessMsgFn(sess, stream, msg)
	})
}

func handleSessionDone(tok uint64, rawSess *C.a11_session_t, rawStream *C.a11_wire_stream_t, prom *C.a11_promise_unit_t) {
	var sess *Session
	if rawSess != nil {
		sess = &Session{ptr: rawSess}
	}
	var stream *WireStream
	if rawStream != nil {
		stream = &WireStream{ptr: rawStream}
	}
	cleanup := func() {
		if stream != nil {
			stream.Close()
		}
		if sess != nil {
			sess.Close()
		}
	}
	entry := lookupCallback(tok)
	if entry == nil || entry.sessDoneFn == nil {
		cleanup()
		finishPromise(prom, StatusData{Code: CodeOK})
		return
	}
	runCallbackWithRecovery(prom, cleanup, func() StatusData {
		return entry.sessDoneFn(sess, stream)
	})
}

func handleServiceConnection(tok uint64, rawSess *C.a11_session_t, rawStream *C.a11_wire_stream_t, prom *C.a11_promise_unit_t) {
	var sess *Session
	if rawSess != nil {
		sess = &Session{ptr: rawSess}
	}
	var stream *WireStream
	if rawStream != nil {
		stream = &WireStream{ptr: rawStream}
	}
	cleanup := func() {
		if stream != nil {
			stream.Close()
		}
		if sess != nil {
			sess.Close()
		}
	}
	entry := lookupCallback(tok)
	if entry == nil || entry.servConnFn == nil {
		cleanup()
		finishPromise(prom, StatusData{Code: CodeOK})
		return
	}
	runCallbackWithRecovery(prom, cleanup, func() StatusData {
		return entry.servConnFn(sess, stream)
	})
}
