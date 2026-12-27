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
#cgo noescape a11_go_action_registry_make_action
#cgo nocallback a11_go_action_registry_make_action
#cgo noescape a11_go_action_get_input
#cgo nocallback a11_go_action_get_input
#cgo noescape a11_go_action_get_output
#cgo nocallback a11_go_action_get_output
#cgo noescape a11_action_run
#cgo nocallback a11_action_run
#cgo noescape a11_go_action_call_try
#cgo nocallback a11_go_action_call_try
#cgo noescape a11_go_action_wait_for_dispatch_try
#cgo nocallback a11_go_action_wait_for_dispatch_try
#cgo noescape a11_go_action_wait_try
#cgo nocallback a11_go_action_wait_try
#cgo noescape a11_go_action_wait_for_cleanup_try
#cgo nocallback a11_go_action_wait_for_cleanup_try
#cgo noescape a11_action_destroy
#cgo nocallback a11_action_destroy
#include <stdlib.h>
#include "bridge.h"
*/
import "C"

import (
	"context"
	"runtime"
	"sync"
	"unsafe"
)

var actionSlotPool = sync.Pool{
	New: func() any {
		return (*C.a11_action_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_action_t{}))))
	},
}

func allocAction() *C.a11_action_t {
	return actionSlotPool.Get().(*C.a11_action_t)
}

func recycleAction(ptr *C.a11_action_t) {
	if ptr != nil {
		actionSlotPool.Put(ptr)
	}
}

type PortSpec struct {
	Name     string
	Type     string
	Required bool
	Unary    bool
}

type ActionSchemaSpec struct {
	Name        string
	Description string
	Inputs      []PortSpec
	Outputs     []PortSpec
}

// ActionRegistry owns a C-heap a11_action_registry_t.
type ActionRegistry struct {
	lease Lease
	ptr   *C.a11_action_registry_t
	wg    waitTracker
}

func NewActionRegistry() (*ActionRegistry, StatusData) {
	raw := (*C.a11_action_registry_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_action_registry_t{}))))
	st := statusFromC(C.a11_action_registry_init(raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &ActionRegistry{ptr: raw}, StatusData{Code: CodeOK}
}

func (r *ActionRegistry) Register(spec ActionSchemaSpec, fn func(*Action) StatusData) StatusData {
	if fn == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "handler is nil"}
	}
	if !r.lease.acquire() {
		return closedStatus("action registry")
	}
	defer r.lease.release()

	schema := (*C.a11_action_schema_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_action_schema_t{}))))
	defer C.free(unsafe.Pointer(schema))
	np, nl := strPtr(spec.Name)
	dp, dl := strPtr(spec.Description)
	st := statusFromC(C.a11_go_action_schema_init(np, nl, dp, dl, schema))
	runtime.KeepAlive(spec.Name)
	runtime.KeepAlive(spec.Description)
	if !st.IsOK() {
		return st
	}
	defer C.a11_action_schema_destroy(schema)

	for _, in := range spec.Inputs {
		pnp, pnl := strPtr(in.Name)
		ptp, ptl := strPtr(in.Type)
		ist := statusFromC(C.a11_go_action_schema_add_input(schema, pnp, pnl, ptp, ptl, C.bool(in.Required), C.bool(in.Unary)))
		runtime.KeepAlive(in.Name)
		runtime.KeepAlive(in.Type)
		if !ist.IsOK() {
			return ist
		}
	}
	for _, out := range spec.Outputs {
		pnp, pnl := strPtr(out.Name)
		ptp, ptl := strPtr(out.Type)
		ost := statusFromC(C.a11_go_action_schema_add_output(schema, pnp, pnl, ptp, ptl, C.bool(out.Required), C.bool(out.Unary)))
		runtime.KeepAlive(out.Name)
		runtime.KeepAlive(out.Type)
		if !ost.IsOK() {
			return ost
		}
	}

	tok := registerHandlerEntry(fn, &r.wg)
	regSt := statusFromC(C.a11_go_register_action_handler(r.ptr, schema, C.uint64_t(tok)))
	if !regSt.IsOK() {
		unregisterHandlerEntry(tok)
	}
	return regSt
}

func (r *ActionRegistry) Unregister(name string) StatusData {
	if !r.lease.acquire() {
		return closedStatus("action registry")
	}
	defer r.lease.release()
	np, nl := strPtr(name)
	st := statusFromC(C.a11_go_action_registry_unregister(r.ptr, np, nl))
	runtime.KeepAlive(name)
	return st
}

func (r *ActionRegistry) IsRegistered(name string) bool {
	if !r.lease.acquire() {
		return false
	}
	defer r.lease.release()
	np, nl := strPtr(name)
	ok := bool(C.a11_go_action_registry_is_registered(r.ptr, np, nl))
	runtime.KeepAlive(name)
	return ok
}

func (r *ActionRegistry) MakeAction(name, actionID string, nodeMap *NodeMap, stream *WireStream, session *Session) (*Action, StatusData) {
	if !r.lease.acquire() {
		return nil, closedStatus("action registry")
	}
	defer r.lease.release()

	var nmPtr *C.a11_node_map_t
	if nodeMap != nil {
		if !nodeMap.lease.acquire() {
			return nil, closedStatus("node map")
		}
		defer nodeMap.lease.release()
		nmPtr = nodeMap.ptr
	}
	var wsPtr *C.a11_wire_stream_t
	if stream != nil {
		if !stream.lease.acquire() {
			return nil, closedStatus("wire stream")
		}
		defer stream.lease.release()
		wsPtr = stream.ptr
	}
	var sessPtr *C.a11_session_t
	if session != nil {
		if !session.lease.acquire() {
			return nil, closedStatus("session")
		}
		defer session.lease.release()
		sessPtr = session.ptr
	}

	raw := allocAction()
	np, nl := strPtr(name)
	ip, il := strPtr(actionID)
	st := statusFromC(C.a11_go_action_registry_make_action(r.ptr, np, nl, ip, il, nmPtr, wsPtr, sessPtr, raw))
	runtime.KeepAlive(name)
	runtime.KeepAlive(actionID)
	if !st.IsOK() {
		recycleAction(raw)
		return nil, st
	}
	return &Action{ptr: raw}, StatusData{Code: CodeOK}
}

func (r *ActionRegistry) WaitHandlers() {
	r.wg.Wait()
}

func (r *ActionRegistry) Close() {
	r.lease.closeWith(func() {
		if r.ptr != nil {
			C.a11_action_registry_destroy(r.ptr)
			C.free(unsafe.Pointer(r.ptr))
			r.ptr = nil
		}
	})
	r.wg.Wait()
}

// Action owns a C-heap a11_action_t.
type Action struct {
	lease Lease
	ptr   *C.a11_action_t
}

func (a *Action) ID() (string, StatusData) {
	if !a.lease.acquire() {
		return "", closedStatus("action")
	}
	defer a.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_action_get_id_copy(a.ptr, dst, cap, outLen)
	})
}

func (a *Action) Name() (string, StatusData) {
	if !a.lease.acquire() {
		return "", closedStatus("action")
	}
	defer a.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_action_get_name_copy(a.ptr, dst, cap, outLen)
	})
}

func (a *Action) Input(portName string) (*AsyncNode, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	raw := allocAsyncNode()
	pp, pl := strPtr(portName)
	st := statusFromC(C.a11_go_action_get_input(a.ptr, pp, pl, raw))
	runtime.KeepAlive(portName)
	if !st.IsOK() {
		recycleAsyncNode(raw)
		return nil, st
	}
	return &AsyncNode{ptr: raw}, StatusData{Code: CodeOK}
}

func (a *Action) Output(portName string) (*AsyncNode, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	raw := allocAsyncNode()
	pp, pl := strPtr(portName)
	st := statusFromC(C.a11_go_action_get_output(a.ptr, pp, pl, raw))
	runtime.KeepAlive(portName)
	if !st.IsOK() {
		recycleAsyncNode(raw)
		return nil, st
	}
	return &AsyncNode{ptr: raw}, StatusData{Code: CodeOK}
}

func (a *Action) Run() StatusData {
	if !a.lease.acquire() {
		return closedStatus("action")
	}
	defer a.lease.release()
	return statusFromC(C.a11_action_run(a.ptr))
}

func (a *Action) CallTry(ctx context.Context) (*FutureUnit, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	st := statusFromC(C.a11_go_action_call_try(a.ptr, C.int64_t(shortWait), fut, &hasPending))
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (a *Action) Call() (*FutureUnit, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_action_call(a.ptr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (a *Action) WaitForDispatchTry(ctx context.Context) (inner StatusData, pending *FutureStatus, outer StatusData) {
	if !a.lease.acquire() {
		return StatusData{}, nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureStatus()
	var cInner C.a11_status_t
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	outerSt := statusFromC(C.a11_go_action_wait_for_dispatch_try(a.ptr, C.int64_t(shortWait), fut, &cInner, &hasPending))
	if !bool(hasPending) {
		recycleFutureStatus(fut)
		return statusFromC(cInner), nil, outerSt
	}
	return StatusData{}, &FutureStatus{ptr: fut}, outerSt
}

func (a *Action) WaitForDispatch() (*FutureStatus, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureStatus()
	st := statusFromC(C.a11_action_wait_for_dispatch(a.ptr, fut))
	if !st.IsOK() {
		recycleFutureStatus(fut)
		return nil, st
	}
	return &FutureStatus{ptr: fut}, StatusData{Code: CodeOK}
}

func (a *Action) WaitTry(ctx context.Context) (*FutureUnit, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	st := statusFromC(C.a11_go_action_wait_try(a.ptr, C.int64_t(shortWait), fut, &hasPending))
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (a *Action) Wait() (*FutureUnit, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_action_wait(a.ptr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (a *Action) WaitForCleanupTry(ctx context.Context) (*FutureUnit, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	st := statusFromC(C.a11_go_action_wait_for_cleanup_try(a.ptr, C.int64_t(shortWait), fut, &hasPending))
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (a *Action) WaitForCleanup() (*FutureUnit, StatusData) {
	if !a.lease.acquire() {
		return nil, closedStatus("action")
	}
	defer a.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_action_wait_for_cleanup(a.ptr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (a *Action) Cancel() StatusData {
	if !a.lease.acquire() {
		return closedStatus("action")
	}
	defer a.lease.release()
	return statusFromC(C.a11_action_cancel(a.ptr))
}

func (a *Action) Close() {
	a.lease.closeWith(func() {
		if a.ptr != nil {
			C.a11_action_destroy(a.ptr)
			recycleAction(a.ptr)
			a.ptr = nil
		}
	})
}
