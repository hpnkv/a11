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
#include <stdlib.h>
#include "bridge.h"
*/
import "C"

import (
	"runtime"
	"unsafe"
)

func (r *ActionRegistry) RegisterFlowActions(rootDir string, writable bool) StatusData {
	if !r.lease.acquire() {
		return closedStatus("action registry")
	}
	defer r.lease.release()
	rp, rl := strPtr(rootDir)
	st := statusFromC(C.a11_go_register_flow_actions(r.ptr, rp, rl, C.bool(writable)))
	runtime.KeepAlive(rootDir)
	return st
}

func (r *ActionRegistry) RegisterAudioActions() StatusData {
	if !r.lease.acquire() {
		return closedStatus("action registry")
	}
	defer r.lease.release()
	return statusFromC(C.a11_register_audio_actions(r.ptr))
}

func (r *ActionRegistry) RegisterSearchActions(rootDir string) StatusData {
	if !r.lease.acquire() {
		return closedStatus("action registry")
	}
	defer r.lease.release()
	rp, rl := strPtr(rootDir)
	st := statusFromC(C.a11_go_register_search_actions(r.ptr, rp, rl))
	runtime.KeepAlive(rootDir)
	return st
}

func (r *ActionRegistry) RegisterHttpActions() StatusData {
	if !r.lease.acquire() {
		return closedStatus("action registry")
	}
	defer r.lease.release()
	return statusFromC(C.a11_register_http_actions(r.ptr))
}

func FlowServiceHandle(requestJSON string) (string, StatusData) {
	raw := (*C.a11_owned_string_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_owned_string_t{}))))
	defer C.free(unsafe.Pointer(raw))
	rp, rl := strPtr(requestJSON)
	st := statusFromC(C.a11_go_flow_service_handle(rp, rl, raw))
	runtime.KeepAlive(requestJSON)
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

func FlowInterpreterRun(sourceText, sourceName string, registry *ActionRegistry, rootDir string, writable bool, dispatchStream *WireStream, session *Session, timeoutNanos int64) (*FutureInt64, StatusData) {
	var regPtr *C.a11_action_registry_t
	if registry != nil {
		if !registry.lease.acquire() {
			return nil, closedStatus("action registry")
		}
		defer registry.lease.release()
		regPtr = registry.ptr
	}
	var wsPtr *C.a11_wire_stream_t
	if dispatchStream != nil {
		if !dispatchStream.lease.acquire() {
			return nil, closedStatus("wire stream")
		}
		defer dispatchStream.lease.release()
		wsPtr = dispatchStream.ptr
	}
	var sessPtr *C.a11_session_t
	if session != nil {
		if !session.lease.acquire() {
			return nil, closedStatus("session")
		}
		defer session.lease.release()
		sessPtr = session.ptr
	}
	fut := allocFutureInt64()
	sp, sl := strPtr(sourceText)
	np, nl := strPtr(sourceName)
	rp, rl := strPtr(rootDir)
	st := statusFromC(C.a11_go_flow_interpreter_run(
		sp, sl, np, nl, regPtr, rp, rl, C.bool(writable),
		wsPtr, sessPtr, C.int64_t(timeoutNanos), fut,
	))
	runtime.KeepAlive(sourceText)
	runtime.KeepAlive(sourceName)
	runtime.KeepAlive(rootDir)
	if !st.IsOK() {
		C.free(unsafe.Pointer(fut))
		return nil, st
	}
	return &FutureInt64{ptr: fut}, StatusData{Code: CodeOK}
}

func ObsConfigure(serviceName string, exporter int32, otlpEndpoint string, otlpHeaders map[string]string, simpleProcessor bool) StatusData {
	sp, sl := strPtr(serviceName)
	ep, el := strPtr(otlpEndpoint)
	kv := packKVStrings(otlpHeaders)
	st := statusFromC(C.a11_go_obs_configure(
		sp, sl, C.int32_t(exporter), ep, el,
		charSlicePtr(kv.keyBuf), u64SlicePtr(kv.keyOffs), u64SlicePtr(kv.keyLens),
		charSlicePtr(kv.valBuf), u64SlicePtr(kv.valOffs), u64SlicePtr(kv.valLens),
		C.size_t(kv.count), C.bool(simpleProcessor),
	))
	runtime.KeepAlive(serviceName)
	runtime.KeepAlive(otlpEndpoint)
	runtime.KeepAlive(kv)
	return st
}

func ObsIsConfigured() bool {
	return bool(C.a11_obs_is_configured())
}

func ObsRecordedSpanCount() int {
	return int(C.a11_obs_recorded_span_count())
}

func ObsClearRecordedSpans() {
	C.a11_obs_clear_recorded_spans()
}

func ObsShutdown() {
	C.a11_obs_shutdown()
}

// ObsSpan owns a 16-byte-aligned C-heap a11_obs_span_t.
type ObsSpan struct {
	lease Lease
	ptr   *C.a11_obs_span_t
}

func StartRootSpan(name string, kind int32, traceID string) (*ObsSpan, StatusData) {
	raw := C.a11_go_alloc_obs_span()
	if raw == nil {
		return nil, StatusData{Code: CodeResourceExhausted, Message: "out of memory"}
	}
	np, nl := strPtr(name)
	tp, tl := strPtr(traceID)
	st := statusFromC(C.a11_go_obs_start_root_span(np, nl, C.int32_t(kind), tp, tl, raw))
	runtime.KeepAlive(name)
	runtime.KeepAlive(traceID)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &ObsSpan{ptr: raw}, StatusData{Code: CodeOK}
}

func StartChildSpan(name string, kind int32, parent *ObsSpan) (*ObsSpan, StatusData) {
	if parent == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "parent span is nil"}
	}
	if !parent.lease.acquire() {
		return nil, closedStatus("parent obs span")
	}
	defer parent.lease.release()
	raw := C.a11_go_alloc_obs_span()
	if raw == nil {
		return nil, StatusData{Code: CodeResourceExhausted, Message: "out of memory"}
	}
	np, nl := strPtr(name)
	st := statusFromC(C.a11_go_obs_start_child_span(np, nl, C.int32_t(kind), parent.ptr, raw))
	runtime.KeepAlive(name)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &ObsSpan{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *ObsSpan) IsRecording() bool {
	if !s.lease.acquire() {
		return false
	}
	defer s.lease.release()
	return bool(C.a11_obs_span_is_recording(s.ptr))
}

func (s *ObsSpan) TraceID() (string, StatusData) {
	if !s.lease.acquire() {
		return "", closedStatus("obs span")
	}
	defer s.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_obs_span_trace_id_copy(s.ptr, dst, cap, outLen)
	})
}

func (s *ObsSpan) SpanID() (string, StatusData) {
	if !s.lease.acquire() {
		return "", closedStatus("obs span")
	}
	defer s.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_obs_span_span_id_copy(s.ptr, dst, cap, outLen)
	})
}

func (s *ObsSpan) SetStringAttribute(key, value string) {
	if !s.lease.acquire() {
		return
	}
	defer s.lease.release()
	kp, kl := strPtr(key)
	vp, vl := strPtr(value)
	C.a11_go_obs_span_set_string_attr(s.ptr, kp, kl, vp, vl)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
}

func (s *ObsSpan) SetIntAttribute(key string, value int64) {
	if !s.lease.acquire() {
		return
	}
	defer s.lease.release()
	kp, kl := strPtr(key)
	C.a11_go_obs_span_set_int_attr(s.ptr, kp, kl, C.int64_t(value))
	runtime.KeepAlive(key)
}

func (s *ObsSpan) AddEvent(name string) {
	if !s.lease.acquire() {
		return
	}
	defer s.lease.release()
	np, nl := strPtr(name)
	C.a11_go_obs_span_add_event(s.ptr, np, nl)
	runtime.KeepAlive(name)
}

func (s *ObsSpan) SetStatus(status StatusData) {
	if !s.lease.acquire() {
		return
	}
	defer s.lease.release()
	cst := statusToC(status)
	defer C.a11_status_destroy(&cst)
	C.a11_obs_span_set_status(s.ptr, cst)
}

func (s *ObsSpan) End() {
	if !s.lease.acquire() {
		return
	}
	defer s.lease.release()
	C.a11_obs_span_end(s.ptr)
}

func (s *ObsSpan) Close() {
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_obs_span_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type AudioDeviceInfo struct {
	Index             int
	MaxInputChannels  int
	DefaultSampleRate float64
	IsDefaultInput    bool
	Name              string
	HostAPI           string
}

func AudioListInputDevices() ([]AudioDeviceInfo, StatusData) {
	var count C.size_t
	st := statusFromC(C.a11_audio_list_input_devices(nil, 0, &count))
	if !st.IsOK() {
		return nil, st
	}
	if count == 0 {
		return []AudioDeviceInfo{}, StatusData{Code: CodeOK}
	}
	buf := (*C.a11_audio_device_info_t)(C.calloc(count, C.size_t(unsafe.Sizeof(C.a11_audio_device_info_t{}))))
	defer C.free(unsafe.Pointer(buf))
	var actual C.size_t
	st = statusFromC(C.a11_audio_list_input_devices(buf, count, &actual))
	if !st.IsOK() {
		return nil, st
	}
	n := int(actual)
	if n > int(count) {
		n = int(count)
	}
	slice := unsafe.Slice(buf, n)
	out := make([]AudioDeviceInfo, n)
	for i := 0; i < n; i++ {
		out[i] = AudioDeviceInfo{
			Index:             int(slice[i].index),
			MaxInputChannels:  int(slice[i].max_input_channels),
			DefaultSampleRate: float64(slice[i].default_sample_rate),
			IsDefaultInput:    bool(slice[i].is_default_input),
			Name:              C.GoString(&slice[i].name[0]),
			HostAPI:           C.GoString(&slice[i].host_api[0]),
		}
	}
	return out, StatusData{Code: CodeOK}
}
