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
#cgo CFLAGS: -std=c11 -O3 -DA11_C_API_WITH_RUNTIME=1
#cgo darwin LDFLAGS: -lc++ -lz -framework Foundation -framework CoreServices -framework Security -framework CoreFoundation -framework SystemConfiguration -framework CoreAudio -framework AudioToolbox -framework AVFoundation -framework Accelerate -framework Metal -framework MetalKit -framework WebKit -framework GSS
#cgo linux LDFLAGS: -lstdc++ -lm -lpthread -ldl -lz
#cgo nocallback a11_on_fiber
#cgo noescape a11_get_handle_counters
#cgo nocallback a11_get_handle_counters
#cgo noescape a11_status_is_ok
#cgo nocallback a11_status_is_ok
#cgo noescape a11_status_code
#cgo nocallback a11_status_code
#cgo noescape a11_status_destroy
#cgo nocallback a11_status_destroy
#cgo noescape a11_go_status_make
#cgo nocallback a11_go_status_make
#cgo noescape a11_go_status_message
#cgo nocallback a11_go_status_message
#include <stdlib.h>
#include <string.h>
#include "bridge.h"
*/
import "C"

import (
	"runtime"
	"sync"
	"time"
	"unsafe"
)

const (
	ABIMajor = uint32(C.A11_C_ABI_MAJOR)
	ABIMinor = uint32(C.A11_C_ABI_MINOR)

	CodeOK                 int32 = int32(C.A11_STATUS_OK)
	CodeCancelled          int32 = int32(C.A11_STATUS_CANCELLED)
	CodeUnknown            int32 = int32(C.A11_STATUS_UNKNOWN)
	CodeInvalidArgument    int32 = int32(C.A11_STATUS_INVALID_ARGUMENT)
	CodeDeadlineExceeded   int32 = int32(C.A11_STATUS_DEADLINE_EXCEEDED)
	CodeNotFound           int32 = int32(C.A11_STATUS_NOT_FOUND)
	CodeAlreadyExists      int32 = int32(C.A11_STATUS_ALREADY_EXISTS)
	CodePermissionDenied   int32 = int32(C.A11_STATUS_PERMISSION_DENIED)
	CodeResourceExhausted  int32 = int32(C.A11_STATUS_RESOURCE_EXHAUSTED)
	CodeFailedPrecondition int32 = int32(C.A11_STATUS_FAILED_PRECONDITION)
	CodeAborted            int32 = int32(C.A11_STATUS_ABORTED)
	CodeOutOfRange         int32 = int32(C.A11_STATUS_OUT_OF_RANGE)
	CodeUnimplemented      int32 = int32(C.A11_STATUS_UNIMPLEMENTED)
	CodeInternal           int32 = int32(C.A11_STATUS_INTERNAL)
	CodeUnavailable        int32 = int32(C.A11_STATUS_UNAVAILABLE)
	CodeDataLoss           int32 = int32(C.A11_STATUS_DATA_LOSS)
	CodeUnauthenticated    int32 = int32(C.A11_STATUS_UNAUTHENTICATED)
)

// Lease serializes Close against concurrent bounded native calls.
type Lease struct {
	mu     sync.RWMutex
	closed bool
}

func (l *Lease) acquire() bool {
	l.mu.RLock()
	if l.closed {
		l.mu.RUnlock()
		return false
	}
	return true
}

func (l *Lease) release() {
	l.mu.RUnlock()
}

func (l *Lease) closeWith(fn func()) bool {
	l.mu.Lock()
	if l.closed {
		l.mu.Unlock()
		return false
	}
	l.closed = true
	fn()
	l.mu.Unlock()
	return true
}

// StatusPayload holds one type-URL-keyed attachment from absl::Status.
type StatusPayload struct {
	TypeURL string
	Data    []byte
}

// StatusData is the Go value extracted from an owned a11_status_t.
type StatusData struct {
	Code     int32
	Message  string
	Payloads []StatusPayload
}

func (s StatusData) IsOK() bool {
	return s.Code == CodeOK
}

func closedStatus(name string) StatusData {
	return StatusData{Code: CodeFailedPrecondition, Message: name + " is closed"}
}

func statusFromC(st C.a11_status_t) StatusData {
	if C.a11_status_is_ok(st) {
		return StatusData{Code: CodeOK}
	}
	defer C.a11_status_destroy(&st)
	out := StatusData{
		Code: int32(C.a11_status_code(st)),
	}
	var msgPtr *C.char
	var msgLen C.size_t
	C.a11_go_status_message(&st, &msgPtr, &msgLen)
	if msgPtr != nil && msgLen > 0 {
		out.Message = C.GoStringN(msgPtr, C.int(msgLen))
	}
	count := int(C.a11_status_payload_count(&st))
	if count > 0 {
		out.Payloads = make([]StatusPayload, 0, count)
		for i := 0; i < count; i++ {
			var urlLen, dataLen C.size_t
			q := C.a11_status_copy_payload_at(&st, C.size_t(i), nil, 0, &urlLen, nil, 0, &dataLen)
			if !C.a11_status_is_ok(q) {
				C.a11_status_destroy(&q)
				continue
			}
			var urlBuf []byte
			var dataBuf []byte
			if urlLen > 0 {
				urlBuf = make([]byte, int(urlLen))
			}
			if dataLen > 0 {
				dataBuf = make([]byte, int(dataLen))
			}
			var uPtr *C.char
			if len(urlBuf) > 0 {
				uPtr = (*C.char)(unsafe.Pointer(&urlBuf[0]))
			}
			var dPtr *C.uint8_t
			if len(dataBuf) > 0 {
				dPtr = (*C.uint8_t)(unsafe.Pointer(&dataBuf[0]))
			}
			c := C.a11_status_copy_payload_at(
				&st, C.size_t(i),
				uPtr, C.size_t(len(urlBuf)), &urlLen,
				dPtr, C.size_t(len(dataBuf)), &dataLen,
			)
			runtime.KeepAlive(urlBuf)
			runtime.KeepAlive(dataBuf)
			if C.a11_status_is_ok(c) {
				out.Payloads = append(out.Payloads, StatusPayload{
					TypeURL: string(urlBuf),
					Data:    dataBuf,
				})
			} else {
				C.a11_status_destroy(&c)
			}
		}
	}
	return out
}

func statusToC(s StatusData) C.a11_status_t {
	if s.Code == CodeOK {
		return C.a11_status_t{}
	}
	mp, ml := strPtr(s.Message)
	if len(s.Payloads) > 0 {
		p := s.Payloads[0]
		up, ul := strPtr(p.TypeURL)
		dp, dl := bytesPtr(p.Data)
		st := C.a11_go_status_make_with_payload(C.int32_t(s.Code), mp, ml, up, ul, dp, dl)
		runtime.KeepAlive(s.Message)
		runtime.KeepAlive(p.TypeURL)
		runtime.KeepAlive(p.Data)
		return st
	}
	st := C.a11_go_status_make(C.int32_t(s.Code), mp, ml)
	runtime.KeepAlive(s.Message)
	return st
}

// RoundTripStatus exercises native status and payload construction.
func RoundTripStatus(s StatusData) StatusData {
	return statusFromC(statusToC(s))
}

func strPtr(s string) (*C.char, C.size_t) {
	if len(s) == 0 {
		return nil, 0
	}
	return (*C.char)(unsafe.Pointer(unsafe.StringData(s))), C.size_t(len(s))
}

func bytesPtr(b []byte) (*C.uint8_t, C.size_t) {
	if len(b) == 0 {
		return nil, 0
	}
	return (*C.uint8_t)(unsafe.Pointer(&b[0])), C.size_t(len(b))
}

func charSlicePtr(b []byte) *C.char {
	if len(b) == 0 {
		return nil
	}
	return (*C.char)(unsafe.Pointer(&b[0]))
}

func u8SlicePtr(b []byte) *C.uint8_t {
	if len(b) == 0 {
		return nil
	}
	return (*C.uint8_t)(unsafe.Pointer(&b[0]))
}

func u64SlicePtr(s []uint64) *C.uint64_t {
	if len(s) == 0 {
		return nil
	}
	return (*C.uint64_t)(unsafe.Pointer(&s[0]))
}

type packedKVBytes struct {
	keyBuf  []byte
	keyOffs []uint64
	keyLens []uint64
	valBuf  []byte
	valOffs []uint64
	valLens []uint64
	count   int
}

func packKVBytes(m map[string][]byte) packedKVBytes {
	n := len(m)
	if n == 0 {
		return packedKVBytes{}
	}
	p := packedKVBytes{
		keyOffs: make([]uint64, 0, n),
		keyLens: make([]uint64, 0, n),
		valOffs: make([]uint64, 0, n),
		valLens: make([]uint64, 0, n),
		count:   n,
	}
	for k, v := range m {
		p.keyOffs = append(p.keyOffs, uint64(len(p.keyBuf)))
		p.keyLens = append(p.keyLens, uint64(len(k)))
		p.keyBuf = append(p.keyBuf, k...)
		p.valOffs = append(p.valOffs, uint64(len(p.valBuf)))
		p.valLens = append(p.valLens, uint64(len(v)))
		p.valBuf = append(p.valBuf, v...)
	}
	return p
}

type packedKVStrings struct {
	keyBuf  []byte
	keyOffs []uint64
	keyLens []uint64
	valBuf  []byte
	valOffs []uint64
	valLens []uint64
	count   int
}

func packKVStrings(m map[string]string) packedKVStrings {
	n := len(m)
	if n == 0 {
		return packedKVStrings{}
	}
	p := packedKVStrings{
		keyOffs: make([]uint64, 0, n),
		keyLens: make([]uint64, 0, n),
		valOffs: make([]uint64, 0, n),
		valLens: make([]uint64, 0, n),
		count:   n,
	}
	for k, v := range m {
		p.keyOffs = append(p.keyOffs, uint64(len(p.keyBuf)))
		p.keyLens = append(p.keyLens, uint64(len(k)))
		p.keyBuf = append(p.keyBuf, k...)
		p.valOffs = append(p.valOffs, uint64(len(p.valBuf)))
		p.valLens = append(p.valLens, uint64(len(v)))
		p.valBuf = append(p.valBuf, v...)
	}
	return p
}

func copyDynamicString(fn func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t) (string, StatusData) {
	var stack [256]byte
	var outLen C.size_t
	st := fn((*C.char)(unsafe.Pointer(&stack[0])), C.size_t(len(stack)), &outLen)
	if C.a11_status_is_ok(st) {
		return string(stack[:int(outLen)]), StatusData{Code: CodeOK}
	}
	code := int32(C.a11_status_code(st))
	if code != CodeOutOfRange || outLen == 0 {
		return "", statusFromC(st)
	}
	C.a11_status_destroy(&st)
	buf := make([]byte, int(outLen))
	st2 := fn((*C.char)(unsafe.Pointer(&buf[0])), C.size_t(len(buf)), &outLen)
	runtime.KeepAlive(buf)
	if !C.a11_status_is_ok(st2) {
		return "", statusFromC(st2)
	}
	return string(buf[:int(outLen)]), StatusData{Code: CodeOK}
}

func timeToC(t time.Time) C.a11_time_t {
	if t.IsZero() {
		return C.a11_time_infinite_future()
	}
	return C.a11_time_from_unix_nanos(C.int64_t(t.UnixNano()))
}

// AbiInfo holds native ABI metadata.
type AbiInfo struct {
	Major       uint32
	Minor       uint32
	PointerSize uint32
	Features    uint64
	PageSize    uint64
	Version     string
	TargetOS    string
	TargetArch  string
}

// QueryAbiInfo queries the linked native C ABI version and capabilities.
func QueryAbiInfo() (AbiInfo, StatusData) {
	var raw C.a11_abi_info_t
	raw.struct_size = C.uint32_t(unsafe.Sizeof(raw))
	st := statusFromC(C.a11_query_abi_info(&raw))
	if !st.IsOK() {
		return AbiInfo{}, st
	}
	info := AbiInfo{
		Major:       uint32(raw.abi_major),
		Minor:       uint32(raw.abi_minor),
		PointerSize: uint32(raw.pointer_size),
		Features:    uint64(raw.features),
		PageSize:    uint64(raw.page_size),
	}
	if raw.version != nil {
		info.Version = C.GoString(raw.version)
	}
	if raw.target_os != nil {
		info.TargetOS = C.GoString(raw.target_os)
	}
	if raw.target_arch != nil {
		info.TargetArch = C.GoString(raw.target_arch)
	}
	return info, StatusData{Code: CodeOK}
}

// HandleStats reports live C ABI handles for leak checks.
type HandleStats struct {
	LiveStatuses       uint64
	LiveBuffers        uint64
	LiveFutures        uint64
	LivePromises       uint64
	LiveRuntimeHandles uint64
}

func (h HandleStats) Total() uint64 {
	return h.LiveStatuses + h.LiveBuffers + h.LiveFutures + h.LivePromises + h.LiveRuntimeHandles
}

// GetHandleCounters reads current live handle counts from the native library.
func GetHandleCounters() (HandleStats, StatusData) {
	var raw C.a11_handle_counters_t
	raw.struct_size = C.uint32_t(unsafe.Sizeof(raw))
	st := statusFromC(C.a11_get_handle_counters(&raw))
	if !st.IsOK() {
		return HandleStats{}, st
	}
	return HandleStats{
		LiveStatuses:       uint64(raw.live_statuses),
		LiveBuffers:        uint64(raw.live_buffers),
		LiveFutures:        uint64(raw.live_futures),
		LivePromises:       uint64(raw.live_promises),
		LiveRuntimeHandles: uint64(raw.live_runtime_handles),
	}, StatusData{Code: CodeOK}
}

// FiberReport returns the live parked-fiber introspection report.
func FiberReport() (string, StatusData) {
	raw := (*C.a11_owned_string_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_owned_string_t{}))))
	defer C.free(unsafe.Pointer(raw))
	st := statusFromC(C.a11_format_fiber_report(raw))
	if !st.IsOK() {
		return "", st
	}
	defer C.a11_owned_string_destroy(raw)
	var data *C.char
	var n C.size_t
	C.a11_go_owned_string_view(raw, &data, &n)
	if data == nil || n == 0 {
		return "", StatusData{Code: CodeOK}
	}
	return C.GoStringN(data, C.int(n)), StatusData{Code: CodeOK}
}

// SetFiberWatchdog enables or disables the native fiber stall watchdog.
func SetFiberWatchdog(seconds uint32) {
	C.a11_set_fiber_watchdog_seconds(C.uint32_t(seconds))
}

// OnFiber reports whether the caller executes on an A11 fiber.
func OnFiber() bool {
	return bool(C.a11_on_fiber())
}
