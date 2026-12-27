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
	"context"
	"runtime"
	"sync"
	"time"
	"unsafe"
)

// --- WireStream --------------------------------------------------------------

type WireStream struct {
	lease Lease
	ptr   *C.a11_wire_stream_t
}

func allocWireStream() *C.a11_wire_stream_t {
	return (*C.a11_wire_stream_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_wire_stream_t{}))))
}

func NewInProcessWireStreamPair() (*WireStream, *WireStream, StatusData) {
	a := allocWireStream()
	b := allocWireStream()
	st := statusFromC(C.a11_in_process_wire_stream_create_pair(a, b))
	if !st.IsOK() {
		C.free(unsafe.Pointer(a))
		C.free(unsafe.Pointer(b))
		return nil, nil, st
	}
	return &WireStream{ptr: a}, &WireStream{ptr: b}, StatusData{Code: CodeOK}
}

func DialWebSocket(url, caPEMFile string, verifyPeer bool) (*WireStream, StatusData) {
	raw := allocWireStream()
	up, ul := strPtr(url)
	cp, cl := strPtr(caPEMFile)
	st := statusFromC(C.a11_go_websocket_client_create(up, ul, cp, cl, C.bool(verifyPeer), raw))
	runtime.KeepAlive(url)
	runtime.KeepAlive(caPEMFile)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireStream{ptr: raw}, StatusData{Code: CodeOK}
}

func DialTCP(host string, port uint16, compactEnvelopes bool) (*WireStream, StatusData) {
	raw := allocWireStream()
	hp, hl := strPtr(host)
	st := statusFromC(C.a11_go_tcp_client_create(hp, hl, C.uint16_t(port), C.bool(compactEnvelopes), raw))
	runtime.KeepAlive(host)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireStream{ptr: raw}, StatusData{Code: CodeOK}
}

func DialUDP(host string, port uint16, reliable, compactEnvelopes bool) (*WireStream, StatusData) {
	raw := allocWireStream()
	hp, hl := strPtr(host)
	st := statusFromC(C.a11_go_udp_client_create(hp, hl, C.uint16_t(port), C.bool(reliable), C.bool(compactEnvelopes), raw))
	runtime.KeepAlive(host)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireStream{ptr: raw}, StatusData{Code: CodeOK}
}

func DialHttpSse(url, caPEMFile string, verifyPeer, streamedOutbound bool) (*WireStream, StatusData) {
	raw := allocWireStream()
	up, ul := strPtr(url)
	cp, cl := strPtr(caPEMFile)
	st := statusFromC(C.a11_go_http_sse_client_create(up, ul, cp, cl, C.bool(verifyPeer), C.bool(streamedOutbound), raw))
	runtime.KeepAlive(url)
	runtime.KeepAlive(caPEMFile)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireStream{ptr: raw}, StatusData{Code: CodeOK}
}

func DialWebRTC(identity, peerIdentity string, signalling *SignallingService) (*WireStream, StatusData) {
	if signalling == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "signalling service is nil"}
	}
	if !signalling.lease.acquire() {
		return nil, closedStatus("signalling service")
	}
	defer signalling.lease.release()
	raw := allocWireStream()
	ip, il := strPtr(identity)
	pp, pl := strPtr(peerIdentity)
	st := statusFromC(C.a11_go_webrtc_client_create(ip, il, pp, pl, signalling.ptr, raw))
	runtime.KeepAlive(identity)
	runtime.KeepAlive(peerIdentity)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireStream{ptr: raw}, StatusData{Code: CodeOK}
}

func NewCompressingWireStream(inner *WireStream, algorithm int32, streamingMode bool) (*WireStream, StatusData) {
	if inner == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "inner wire stream is nil"}
	}
	if !inner.lease.acquire() {
		return nil, closedStatus("wire stream")
	}
	defer inner.lease.release()
	raw := allocWireStream()
	st := statusFromC(C.a11_compressing_wire_stream_create(inner.ptr, C.int32_t(algorithm), C.bool(streamingMode), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireStream{ptr: raw}, StatusData{Code: CodeOK}
}

func (w *WireStream) ID() (string, StatusData) {
	if !w.lease.acquire() {
		return "", closedStatus("wire stream")
	}
	defer w.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_wire_stream_get_id_copy(w.ptr, dst, cap, outLen)
	})
}

func (w *WireStream) HalfClose() StatusData {
	if !w.lease.acquire() {
		return closedStatus("wire stream")
	}
	defer w.lease.release()
	return statusFromC(C.a11_wire_stream_half_close(w.ptr))
}

func (w *WireStream) Send(msg *WireMessage) StatusData {
	if msg == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "wire message is nil"}
	}
	if !w.lease.acquire() {
		return closedStatus("wire stream")
	}
	defer w.lease.release()
	if !msg.lease.acquire() {
		return closedStatus("wire message")
	}
	defer msg.lease.release()
	return statusFromC(C.a11_wire_stream_send(w.ptr, msg.ptr))
}

func (w *WireStream) Start(onMessage func(*WireMessage) StatusData, onDone func() StatusData) (*FutureUnit, StatusData) {
	if !w.lease.acquire() {
		return nil, closedStatus("wire stream")
	}
	defer w.lease.release()
	var msgTok, doneTok uint64
	if onMessage != nil {
		msgTok = registerCallbackEntry(&callbackEntry{wireMsgFn: onMessage})
	}
	if onDone != nil {
		doneTok = registerCallbackEntry(&callbackEntry{wireDoneFn: onDone})
	}
	fut := allocFutureUnit()
	st := statusFromC(C.a11_go_wire_stream_start(w.ptr, C.uint64_t(msgTok), C.uint64_t(doneTok), fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (w *WireStream) Accept(onMessage func(*WireMessage) StatusData, onDone func() StatusData) (*FutureUnit, StatusData) {
	if !w.lease.acquire() {
		return nil, closedStatus("wire stream")
	}
	defer w.lease.release()
	var msgTok, doneTok uint64
	if onMessage != nil {
		msgTok = registerCallbackEntry(&callbackEntry{wireMsgFn: onMessage})
	}
	if onDone != nil {
		doneTok = registerCallbackEntry(&callbackEntry{wireDoneFn: onDone})
	}
	fut := allocFutureUnit()
	st := statusFromC(C.a11_go_wire_stream_accept(w.ptr, C.uint64_t(msgTok), C.uint64_t(doneTok), fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (w *WireStream) DrainOutgoing() (*FutureUnit, StatusData) {
	if !w.lease.acquire() {
		return nil, closedStatus("wire stream")
	}
	defer w.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_wire_stream_drain_outgoing(w.ptr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (w *WireStream) Abort(s StatusData) StatusData {
	if !w.lease.acquire() {
		return closedStatus("wire stream")
	}
	defer w.lease.release()
	cst := statusToC(s)
	defer C.a11_status_destroy(&cst)
	return statusFromC(C.a11_wire_stream_abort(w.ptr, cst))
}

func (w *WireStream) Close() {
	w.lease.closeWith(func() {
		if w.ptr != nil {
			C.a11_wire_stream_destroy(w.ptr)
			C.free(unsafe.Pointer(w.ptr))
			w.ptr = nil
		}
	})
}

// --- Session -----------------------------------------------------------------

type Session struct {
	lease Lease
	ptr   *C.a11_session_t
}

func NewSession(nodeMap *NodeMap, registry *ActionRegistry, headers map[string][]byte) (*Session, StatusData) {
	var nmPtr *C.a11_node_map_t
	if nodeMap != nil {
		if !nodeMap.lease.acquire() {
			return nil, closedStatus("node map")
		}
		defer nodeMap.lease.release()
		nmPtr = nodeMap.ptr
	}
	var regPtr *C.a11_action_registry_t
	if registry != nil {
		if !registry.lease.acquire() {
			return nil, closedStatus("action registry")
		}
		defer registry.lease.release()
		regPtr = registry.ptr
	}
	raw := (*C.a11_session_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_session_t{}))))
	kv := packKVBytes(headers)
	st := statusFromC(C.a11_go_session_init(
		nmPtr, regPtr,
		charSlicePtr(kv.keyBuf), u64SlicePtr(kv.keyOffs), u64SlicePtr(kv.keyLens),
		u8SlicePtr(kv.valBuf), u64SlicePtr(kv.valOffs), u64SlicePtr(kv.valLens),
		C.size_t(kv.count), raw,
	))
	runtime.KeepAlive(kv)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &Session{ptr: raw}, StatusData{Code: CodeOK}
}

func NewSessionWithCallbacks(nodeMap *NodeMap, registry *ActionRegistry, headers map[string][]byte, onMessage func(*Session, *WireStream, *WireMessage) StatusData, onDone func(*Session, *WireStream) StatusData) (*Session, StatusData) {
	var nmPtr *C.a11_node_map_t
	if nodeMap != nil {
		if !nodeMap.lease.acquire() {
			return nil, closedStatus("node map")
		}
		defer nodeMap.lease.release()
		nmPtr = nodeMap.ptr
	}
	var regPtr *C.a11_action_registry_t
	if registry != nil {
		if !registry.lease.acquire() {
			return nil, closedStatus("action registry")
		}
		defer registry.lease.release()
		regPtr = registry.ptr
	}
	var msgTok, doneTok uint64
	if onMessage != nil {
		msgTok = registerCallbackEntry(&callbackEntry{sessMsgFn: onMessage})
	}
	if onDone != nil {
		doneTok = registerCallbackEntry(&callbackEntry{sessDoneFn: onDone})
	}
	raw := (*C.a11_session_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_session_t{}))))
	kv := packKVBytes(headers)
	st := statusFromC(C.a11_go_session_init_with_callbacks(
		nmPtr, regPtr,
		charSlicePtr(kv.keyBuf), u64SlicePtr(kv.keyOffs), u64SlicePtr(kv.keyLens),
		u8SlicePtr(kv.valBuf), u64SlicePtr(kv.valOffs), u64SlicePtr(kv.valLens),
		C.size_t(kv.count), C.uint64_t(msgTok), C.uint64_t(doneTok), raw,
	))
	runtime.KeepAlive(kv)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &Session{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *Session) DispatchWireMessage(stream *WireStream, msg *WireMessage) (*FutureUnit, StatusData) {
	if msg == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "wire message is nil"}
	}
	if !s.lease.acquire() {
		return nil, closedStatus("session")
	}
	defer s.lease.release()
	if !msg.lease.acquire() {
		return nil, closedStatus("wire message")
	}
	defer msg.lease.release()
	var wsPtr *C.a11_wire_stream_t
	if stream != nil {
		if !stream.lease.acquire() {
			return nil, closedStatus("wire stream")
		}
		defer stream.lease.release()
		wsPtr = stream.ptr
	}
	fut := allocFutureUnit()
	st := statusFromC(C.a11_session_dispatch_wire_message(s.ptr, msg.ptr, wsPtr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *Session) ID() (string, StatusData) {
	if !s.lease.acquire() {
		return "", closedStatus("session")
	}
	defer s.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_session_get_id_copy(s.ptr, dst, cap, outLen)
	})
}

func (s *Session) SetDeadline(deadline time.Time) StatusData {
	if !s.lease.acquire() {
		return closedStatus("session")
	}
	defer s.lease.release()
	return statusFromC(C.a11_session_set_deadline(s.ptr, timeToC(deadline)))
}

func (s *Session) AddStream(stream *WireStream, acceptMode bool) (*FutureUnit, StatusData) {
	if stream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "wire stream is nil"}
	}
	if !s.lease.acquire() {
		return nil, closedStatus("session")
	}
	defer s.lease.release()
	if !stream.lease.acquire() {
		return nil, closedStatus("wire stream")
	}
	defer stream.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_session_add_stream(s.ptr, stream.ptr, C.bool(acceptMode), fut))
	if !st.IsOK() {
		C.free(unsafe.Pointer(fut))
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *Session) HalfClose() StatusData {
	if !s.lease.acquire() {
		return closedStatus("session")
	}
	defer s.lease.release()
	return statusFromC(C.a11_session_half_close(s.ptr))
}

func (s *Session) Done() (*FutureUnit, StatusData) {
	if !s.lease.acquire() {
		return nil, closedStatus("session")
	}
	defer s.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_session_done(s.ptr, fut))
	if !st.IsOK() {
		C.free(unsafe.Pointer(fut))
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *Session) Abort(reason StatusData) StatusData {
	if !s.lease.acquire() {
		return closedStatus("session")
	}
	defer s.lease.release()
	cst := statusToC(reason)
	defer C.a11_status_destroy(&cst)
	return statusFromC(C.a11_session_abort(s.ptr, cst))
}

func (s *Session) Close() {
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_session_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

// --- SessionWithRecv ---------------------------------------------------------

type SessionWithRecv struct {
	lease Lease
	ptr   *C.a11_session_with_recv_t
}

func NewSessionWithRecv(nodeMap *NodeMap, registry *ActionRegistry) (*SessionWithRecv, StatusData) {
	var nmPtr *C.a11_node_map_t
	if nodeMap != nil {
		if !nodeMap.lease.acquire() {
			return nil, closedStatus("node map")
		}
		defer nodeMap.lease.release()
		nmPtr = nodeMap.ptr
	}
	var regPtr *C.a11_action_registry_t
	if registry != nil {
		if !registry.lease.acquire() {
			return nil, closedStatus("action registry")
		}
		defer registry.lease.release()
		regPtr = registry.ptr
	}
	raw := (*C.a11_session_with_recv_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_session_with_recv_t{}))))
	st := statusFromC(C.a11_session_with_recv_init(nmPtr, regPtr, raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &SessionWithRecv{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *SessionWithRecv) AddStream(stream *WireStream, acceptMode bool) (*FutureUnit, StatusData) {
	if stream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "wire stream is nil"}
	}
	if !s.lease.acquire() {
		return nil, closedStatus("session with recv")
	}
	defer s.lease.release()
	if !stream.lease.acquire() {
		return nil, closedStatus("wire stream")
	}
	defer stream.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_session_with_recv_add_stream(s.ptr, stream.ptr, C.bool(acceptMode), fut))
	if !st.IsOK() {
		C.free(unsafe.Pointer(fut))
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *SessionWithRecv) Send(msg *WireMessage) StatusData {
	if msg == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "wire message is nil"}
	}
	if !s.lease.acquire() {
		return closedStatus("session with recv")
	}
	defer s.lease.release()
	if !msg.lease.acquire() {
		return closedStatus("wire message")
	}
	defer msg.lease.release()
	return statusFromC(C.a11_session_with_recv_send(s.ptr, msg.ptr))
}

func (s *SessionWithRecv) Recv() (*FutureOptWireMsg, StatusData) {
	if !s.lease.acquire() {
		return nil, closedStatus("session with recv")
	}
	defer s.lease.release()
	fut := allocFutureOptWireMsg()
	st := statusFromC(C.a11_session_with_recv_recv(s.ptr, fut))
	if !st.IsOK() {
		C.free(unsafe.Pointer(fut))
		return nil, st
	}
	return &FutureOptWireMsg{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *SessionWithRecv) HalfClose() StatusData {
	if !s.lease.acquire() {
		return closedStatus("session with recv")
	}
	defer s.lease.release()
	return statusFromC(C.a11_session_with_recv_half_close(s.ptr))
}

func (s *SessionWithRecv) Done() (*FutureUnit, StatusData) {
	if !s.lease.acquire() {
		return nil, closedStatus("session with recv")
	}
	defer s.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_session_with_recv_done(s.ptr, fut))
	if !st.IsOK() {
		C.free(unsafe.Pointer(fut))
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *SessionWithRecv) Close() {
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_session_with_recv_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

// --- Service -----------------------------------------------------------------

type Service struct {
	lease Lease
	ptr   *C.a11_service_t
}

func NewService(registry *ActionRegistry, sharedNodeMap *NodeMap, autoHalfCloseOnPeerClose bool) (*Service, StatusData) {
	if registry == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "action registry is nil"}
	}
	if !registry.lease.acquire() {
		return nil, closedStatus("action registry")
	}
	defer registry.lease.release()
	var nmPtr *C.a11_node_map_t
	if sharedNodeMap != nil {
		if !sharedNodeMap.lease.acquire() {
			return nil, closedStatus("node map")
		}
		defer sharedNodeMap.lease.release()
		nmPtr = sharedNodeMap.ptr
	}
	raw := (*C.a11_service_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_service_t{}))))
	st := statusFromC(C.a11_service_init(registry.ptr, nmPtr, C.bool(autoHalfCloseOnPeerClose), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &Service{ptr: raw}, StatusData{Code: CodeOK}
}

func NewServiceWithCallbacks(registry *ActionRegistry, sharedNodeMap *NodeMap, autoHalfCloseOnPeerClose bool, onConnection func(*Session, *WireStream) StatusData, onMessage func(*Session, *WireStream, *WireMessage) StatusData, onDone func(*Session, *WireStream) StatusData) (*Service, StatusData) {
	if registry == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "action registry is nil"}
	}
	if !registry.lease.acquire() {
		return nil, closedStatus("action registry")
	}
	defer registry.lease.release()
	var nmPtr *C.a11_node_map_t
	if sharedNodeMap != nil {
		if !sharedNodeMap.lease.acquire() {
			return nil, closedStatus("node map")
		}
		defer sharedNodeMap.lease.release()
		nmPtr = sharedNodeMap.ptr
	}
	var connTok, msgTok, doneTok uint64
	if onConnection != nil {
		connTok = registerCallbackEntry(&callbackEntry{servConnFn: onConnection})
	}
	if onMessage != nil {
		msgTok = registerCallbackEntry(&callbackEntry{sessMsgFn: onMessage})
	}
	if onDone != nil {
		doneTok = registerCallbackEntry(&callbackEntry{sessDoneFn: onDone})
	}
	raw := (*C.a11_service_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_service_t{}))))
	st := statusFromC(C.a11_go_service_init_with_callbacks(
		registry.ptr, nmPtr, C.bool(autoHalfCloseOnPeerClose),
		C.uint64_t(connTok), C.uint64_t(msgTok), C.uint64_t(doneTok), raw,
	))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &Service{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *Service) Serve(stream *WireStream, acceptMode bool) (*FutureUnit, StatusData) {
	if stream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "wire stream is nil"}
	}
	if !s.lease.acquire() {
		return nil, closedStatus("service")
	}
	defer s.lease.release()
	if !stream.lease.acquire() {
		return nil, closedStatus("wire stream")
	}
	defer stream.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_service_serve(s.ptr, stream.ptr, C.bool(acceptMode), fut))
	if !st.IsOK() {
		C.free(unsafe.Pointer(fut))
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (s *Service) Describe(actionName, query string) (string, StatusData) {
	if !s.lease.acquire() {
		return "", closedStatus("service")
	}
	defer s.lease.release()
	ap, al := strPtr(actionName)
	qp, ql := strPtr(query)
	out, st := copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_go_service_describe_copy(s.ptr, ap, al, qp, ql, dst, cap, outLen)
	})
	runtime.KeepAlive(actionName)
	runtime.KeepAlive(query)
	return out, st
}

func (s *Service) SessionCount() int {
	if !s.lease.acquire() {
		return 0
	}
	defer s.lease.release()
	return int(C.a11_service_session_count(s.ptr))
}

func (s *Service) StopAccepting() StatusData {
	if !s.lease.acquire() {
		return closedStatus("service")
	}
	defer s.lease.release()
	return statusFromC(C.a11_service_stop_accepting(s.ptr))
}

func (s *Service) Abort(reason StatusData) StatusData {
	if !s.lease.acquire() {
		return closedStatus("service")
	}
	defer s.lease.release()
	cst := statusToC(reason)
	defer C.a11_status_destroy(&cst)
	return statusFromC(C.a11_service_abort(s.ptr, cst))
}

func (s *Service) Close() {
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_service_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

// --- Transport Servers -------------------------------------------------------

type WebSocketServer struct {
	lease     Lease
	ptr       *C.a11_websocket_wire_server_t
	boundPort uint16
	stopMu    sync.Mutex
	stopped   bool
}

func NewWebSocketServer(service *Service, bindAddress string, port uint16, certPEM, keyPEM string) (*WebSocketServer, StatusData) {
	if service == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "service is nil"}
	}
	if !service.lease.acquire() {
		return nil, closedStatus("service")
	}
	defer service.lease.release()
	raw := (*C.a11_websocket_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_websocket_wire_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	cp, cl := strPtr(certPEM)
	kp, kl := strPtr(keyPEM)
	st := statusFromC(C.a11_go_websocket_server_create(service.ptr, bp, bl, C.uint16_t(port), cp, cl, kp, kl, raw, &bound))
	runtime.KeepAlive(bindAddress)
	runtime.KeepAlive(certPEM)
	runtime.KeepAlive(keyPEM)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WebSocketServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func NewWebSocketServerWithHandler(bindAddress string, port uint16, certPEM, keyPEM string, onStream func(*WireStream) StatusData) (*WebSocketServer, StatusData) {
	if onStream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "stream handler is nil"}
	}
	tok := registerCallbackEntry(&callbackEntry{streamFn: onStream})
	raw := (*C.a11_websocket_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_websocket_wire_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	cp, cl := strPtr(certPEM)
	kp, kl := strPtr(keyPEM)
	st := statusFromC(C.a11_go_websocket_server_create_with_handler(bp, bl, C.uint16_t(port), cp, cl, kp, kl, C.uint64_t(tok), raw, &bound))
	runtime.KeepAlive(bindAddress)
	runtime.KeepAlive(certPEM)
	runtime.KeepAlive(keyPEM)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WebSocketServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func (s *WebSocketServer) Port() uint16 { return s.boundPort }

func (s *WebSocketServer) Stop() StatusData {
	s.stopMu.Lock()
	defer s.stopMu.Unlock()
	if s.stopped {
		return StatusData{Code: CodeOK}
	}
	if !s.lease.acquire() {
		return closedStatus("websocket server")
	}
	defer s.lease.release()
	s.stopped = true
	return statusFromC(C.a11_websocket_wire_server_stop(s.ptr))
}

func (s *WebSocketServer) Close() {
	s.Stop()
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_websocket_wire_server_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type HttpSseServer struct {
	lease     Lease
	ptr       *C.a11_http_sse_server_t
	boundPort uint16
	stopMu    sync.Mutex
	stopped   bool
}

func NewHttpSseServer(service *Service, bindAddress string, port uint16, certPEM, keyPEM string) (*HttpSseServer, StatusData) {
	if service == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "service is nil"}
	}
	if !service.lease.acquire() {
		return nil, closedStatus("service")
	}
	defer service.lease.release()
	raw := (*C.a11_http_sse_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_http_sse_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	cp, cl := strPtr(certPEM)
	kp, kl := strPtr(keyPEM)
	st := statusFromC(C.a11_go_http_sse_server_create(service.ptr, bp, bl, C.uint16_t(port), cp, cl, kp, kl, raw, &bound))
	runtime.KeepAlive(bindAddress)
	runtime.KeepAlive(certPEM)
	runtime.KeepAlive(keyPEM)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &HttpSseServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func NewHttpSseServerWithHandler(bindAddress string, port uint16, certPEM, keyPEM string, onStream func(*WireStream) StatusData) (*HttpSseServer, StatusData) {
	if onStream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "stream handler is nil"}
	}
	tok := registerCallbackEntry(&callbackEntry{streamFn: onStream})
	raw := (*C.a11_http_sse_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_http_sse_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	cp, cl := strPtr(certPEM)
	kp, kl := strPtr(keyPEM)
	st := statusFromC(C.a11_go_http_sse_server_create_with_handler(bp, bl, C.uint16_t(port), cp, cl, kp, kl, C.uint64_t(tok), raw, &bound))
	runtime.KeepAlive(bindAddress)
	runtime.KeepAlive(certPEM)
	runtime.KeepAlive(keyPEM)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &HttpSseServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func (s *HttpSseServer) Port() uint16 { return s.boundPort }

func (s *HttpSseServer) Stop() StatusData {
	s.stopMu.Lock()
	defer s.stopMu.Unlock()
	if s.stopped {
		return StatusData{Code: CodeOK}
	}
	if !s.lease.acquire() {
		return closedStatus("http sse server")
	}
	defer s.lease.release()
	s.stopped = true
	return statusFromC(C.a11_http_sse_server_stop(s.ptr))
}

func (s *HttpSseServer) Close() {
	s.Stop()
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_http_sse_server_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type TcpServer struct {
	lease     Lease
	ptr       *C.a11_tcp_wire_server_t
	boundPort uint16
	stopMu    sync.Mutex
	stopped   bool
}

func StartTcpServer(service *Service, bindAddress string, port uint16, compactEnvelopes bool) (*TcpServer, StatusData) {
	if service == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "service is nil"}
	}
	if !service.lease.acquire() {
		return nil, closedStatus("service")
	}
	defer service.lease.release()
	raw := (*C.a11_tcp_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_tcp_wire_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	st := statusFromC(C.a11_go_tcp_server_create(service.ptr, bp, bl, C.uint16_t(port), C.bool(compactEnvelopes), raw, &bound))
	runtime.KeepAlive(bindAddress)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &TcpServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func NewTcpServerWithHandler(bindAddress string, port uint16, compactEnvelopes bool, onStream func(*WireStream) StatusData) (*TcpServer, StatusData) {
	if onStream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "stream handler is nil"}
	}
	tok := registerCallbackEntry(&callbackEntry{streamFn: onStream})
	raw := (*C.a11_tcp_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_tcp_wire_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	st := statusFromC(C.a11_go_tcp_server_create_with_handler(bp, bl, C.uint16_t(port), C.bool(compactEnvelopes), C.uint64_t(tok), raw, &bound))
	runtime.KeepAlive(bindAddress)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &TcpServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func (s *TcpServer) Port() uint16 { return s.boundPort }

func (s *TcpServer) Stop() StatusData {
	s.stopMu.Lock()
	defer s.stopMu.Unlock()
	if s.stopped {
		return StatusData{Code: CodeOK}
	}
	if !s.lease.acquire() {
		return closedStatus("tcp server")
	}
	defer s.lease.release()
	s.stopped = true
	return statusFromC(C.a11_tcp_wire_server_stop(s.ptr))
}

func (s *TcpServer) Close() {
	s.Stop()
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_tcp_wire_server_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type UdpServer struct {
	lease     Lease
	ptr       *C.a11_udp_wire_server_t
	boundPort uint16
	stopMu    sync.Mutex
	stopped   bool
}

func StartUdpServer(service *Service, bindAddress string, port uint16, reliable, compactEnvelopes bool) (*UdpServer, StatusData) {
	if service == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "service is nil"}
	}
	if !service.lease.acquire() {
		return nil, closedStatus("service")
	}
	defer service.lease.release()
	raw := (*C.a11_udp_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_udp_wire_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	st := statusFromC(C.a11_go_udp_server_create(service.ptr, bp, bl, C.uint16_t(port), C.bool(reliable), C.bool(compactEnvelopes), raw, &bound))
	runtime.KeepAlive(bindAddress)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &UdpServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func NewUdpServerWithHandler(bindAddress string, port uint16, reliable, compactEnvelopes bool, onStream func(*WireStream) StatusData) (*UdpServer, StatusData) {
	if onStream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "stream handler is nil"}
	}
	tok := registerCallbackEntry(&callbackEntry{streamFn: onStream})
	raw := (*C.a11_udp_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_udp_wire_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	st := statusFromC(C.a11_go_udp_server_create_with_handler(bp, bl, C.uint16_t(port), C.bool(reliable), C.bool(compactEnvelopes), C.uint64_t(tok), raw, &bound))
	runtime.KeepAlive(bindAddress)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &UdpServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func (s *UdpServer) Port() uint16 { return s.boundPort }

func (s *UdpServer) Stop() StatusData {
	s.stopMu.Lock()
	defer s.stopMu.Unlock()
	if s.stopped {
		return StatusData{Code: CodeOK}
	}
	if !s.lease.acquire() {
		return closedStatus("udp server")
	}
	defer s.lease.release()
	s.stopped = true
	return statusFromC(C.a11_udp_wire_server_stop(s.ptr))
}

func (s *UdpServer) Close() {
	s.Stop()
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_udp_wire_server_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type SignallingService struct {
	lease Lease
	ptr   *C.a11_signalling_service_t
}

func NewSignallingService() (*SignallingService, StatusData) {
	raw := (*C.a11_signalling_service_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_signalling_service_t{}))))
	st := statusFromC(C.a11_signalling_service_init(raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &SignallingService{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *SignallingService) Close() {
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_signalling_service_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type WebSocketSignallingServer struct {
	lease     Lease
	ptr       *C.a11_websocket_signalling_server_t
	boundPort uint16
	stopMu    sync.Mutex
	stopped   bool
}

func NewWebSocketSignallingServer(service *SignallingService, bindAddress string, port uint16) (*WebSocketSignallingServer, StatusData) {
	if service == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "signalling service is nil"}
	}
	if !service.lease.acquire() {
		return nil, closedStatus("signalling service")
	}
	defer service.lease.release()
	raw := (*C.a11_websocket_signalling_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_websocket_signalling_server_t{}))))
	var bound C.uint16_t
	bp, bl := strPtr(bindAddress)
	st := statusFromC(C.a11_go_ws_signalling_server_create(service.ptr, bp, bl, C.uint16_t(port), raw, &bound))
	runtime.KeepAlive(bindAddress)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WebSocketSignallingServer{ptr: raw, boundPort: uint16(bound)}, StatusData{Code: CodeOK}
}

func (s *WebSocketSignallingServer) Port() uint16 { return s.boundPort }

func (s *WebSocketSignallingServer) Stop() StatusData {
	s.stopMu.Lock()
	defer s.stopMu.Unlock()
	if s.stopped {
		return StatusData{Code: CodeOK}
	}
	if !s.lease.acquire() {
		return closedStatus("websocket signalling server")
	}
	defer s.lease.release()
	s.stopped = true
	return statusFromC(C.a11_websocket_signalling_server_stop(s.ptr))
}

func (s *WebSocketSignallingServer) Close() {
	s.Stop()
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_websocket_signalling_server_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

type WebRtcServer struct {
	lease   Lease
	ptr     *C.a11_webrtc_wire_server_t
	stopMu  sync.Mutex
	stopped bool
}

func NewWebRtcServer(identity string, signalling *SignallingService, service *Service) (*WebRtcServer, StatusData) {
	if signalling == nil || service == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "signalling and service must not be nil"}
	}
	if !signalling.lease.acquire() {
		return nil, closedStatus("signalling service")
	}
	defer signalling.lease.release()
	if !service.lease.acquire() {
		return nil, closedStatus("service")
	}
	defer service.lease.release()
	raw := (*C.a11_webrtc_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_webrtc_wire_server_t{}))))
	ip, il := strPtr(identity)
	st := statusFromC(C.a11_go_webrtc_server_create(ip, il, signalling.ptr, service.ptr, raw))
	runtime.KeepAlive(identity)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WebRtcServer{ptr: raw}, StatusData{Code: CodeOK}
}

func NewWebRtcServerWithHandler(identity string, signalling *SignallingService, onStream func(*WireStream) StatusData) (*WebRtcServer, StatusData) {
	if signalling == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "signalling service is nil"}
	}
	if onStream == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "stream handler is nil"}
	}
	if !signalling.lease.acquire() {
		return nil, closedStatus("signalling service")
	}
	defer signalling.lease.release()
	tok := registerCallbackEntry(&callbackEntry{streamFn: onStream})
	raw := (*C.a11_webrtc_wire_server_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_webrtc_wire_server_t{}))))
	ip, il := strPtr(identity)
	st := statusFromC(C.a11_go_webrtc_server_create_with_handler(ip, il, signalling.ptr, C.uint64_t(tok), raw))
	runtime.KeepAlive(identity)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WebRtcServer{ptr: raw}, StatusData{Code: CodeOK}
}

func (s *WebRtcServer) Stop() StatusData {
	s.stopMu.Lock()
	defer s.stopMu.Unlock()
	if s.stopped {
		return StatusData{Code: CodeOK}
	}
	if !s.lease.acquire() {
		return closedStatus("webrtc server")
	}
	defer s.lease.release()
	s.stopped = true
	return statusFromC(C.a11_webrtc_wire_server_stop(s.ptr))
}

func (s *WebRtcServer) Close() {
	s.Stop()
	s.lease.closeWith(func() {
		if s.ptr != nil {
			C.a11_webrtc_wire_server_destroy(s.ptr)
			C.free(unsafe.Pointer(s.ptr))
			s.ptr = nil
		}
	})
}

// --- Http2Client -------------------------------------------------------------

type Http2Client struct {
	lease  Lease
	ptr    *C.a11_http2_client_t
	closed bool
}

type FutureHttp2Client struct {
	lease Lease
	ptr   *C.a11_future_http2_client_t

	armMu   sync.Mutex
	readyCh chan struct{}
	tok     uint64
}

func ConnectHttp2(url string, pref int32, caPEM string, verifyPeer bool) (*FutureHttp2Client, StatusData) {
	raw := (*C.a11_future_http2_client_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_future_http2_client_t{}))))
	up, ul := strPtr(url)
	cp, cl := strPtr(caPEM)
	st := statusFromC(C.a11_go_http2_connect_url(up, ul, C.int32_t(pref), cp, cl, C.bool(verifyPeer), raw))
	runtime.KeepAlive(url)
	runtime.KeepAlive(caPEM)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &FutureHttp2Client{ptr: raw}, StatusData{Code: CodeOK}
}

func (f *FutureHttp2Client) takeReady() (*Http2Client, StatusData, bool) {
	if !f.lease.acquire() {
		return nil, closedStatus("future"), true
	}
	defer f.lease.release()
	if !bool(C.a11_future_http2_client_is_ready(f.ptr)) {
		return nil, StatusData{}, false
	}
	raw := (*C.a11_http2_client_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_http2_client_t{}))))
	st := statusFromC(C.a11_future_http2_client_await(f.ptr, C.a11_time_infinite_future(), raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st, true
	}
	return &Http2Client{ptr: raw}, StatusData{Code: CodeOK}, true
}

func (f *FutureHttp2Client) Done() <-chan struct{} {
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
	if bool(C.a11_future_http2_client_is_ready(f.ptr)) {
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
	C.a11_go_arm_future_http2_client(f.ptr, C.uint64_t(tok))
	f.lease.release()
	f.armMu.Unlock()
	return ch
}

func (f *FutureHttp2Client) Await(ctx context.Context) (*Http2Client, StatusData) {
	if cli, st, ready := f.takeReady(); ready {
		return cli, st
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return nil, contextStatus(ctx)
	}
	ch := f.Done()
	select {
	case <-ch:
		if cli, st, ready := f.takeReady(); ready {
			return cli, st
		}
		return nil, closedStatus("future")
	case <-ctx.Done():
		return nil, contextStatus(ctx)
	}
}

func (f *FutureHttp2Client) Cancel() StatusData {
	if !f.lease.acquire() {
		return closedStatus("future")
	}
	defer f.lease.release()
	return statusFromC(C.a11_future_http2_client_cancel(f.ptr))
}

func (f *FutureHttp2Client) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_future_http2_client_destroy(f.ptr)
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

type HttpResponse struct {
	StatusCode int
	Protocol   string
	Body       Buffer
}

func (c *Http2Client) Protocol() (string, StatusData) {
	if !c.lease.acquire() {
		return "", closedStatus("http2 client")
	}
	defer c.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_http2_client_protocol_copy(c.ptr, dst, cap, outLen)
	})
}

func (c *Http2Client) Request(method, path string, headers map[string]string, body []byte, timeoutNanos int64, outBody *Buffer) (int, string, StatusData) {
	if !c.lease.acquire() {
		return 0, "", closedStatus("http2 client")
	}
	defer c.lease.release()

	resp := (*C.a11_http_response_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_http_response_t{}))))
	defer C.free(unsafe.Pointer(resp))

	mp, ml := strPtr(method)
	pp, pl := strPtr(path)
	kv := packKVStrings(headers)
	bp, bl := bytesPtr(body)
	st := statusFromC(C.a11_go_http2_request(
		c.ptr, mp, ml, pp, pl,
		charSlicePtr(kv.keyBuf), u64SlicePtr(kv.keyOffs), u64SlicePtr(kv.keyLens),
		charSlicePtr(kv.valBuf), u64SlicePtr(kv.valOffs), u64SlicePtr(kv.valLens),
		C.size_t(kv.count), bp, bl, C.int64_t(timeoutNanos), resp,
	))
	runtime.KeepAlive(method)
	runtime.KeepAlive(path)
	runtime.KeepAlive(kv)
	runtime.KeepAlive(body)
	if !st.IsOK() {
		C.a11_http_response_destroy(resp)
		return 0, "", st
	}
	defer C.a11_http_response_destroy(resp)

	var protoPtr *C.char
	var protoLen C.size_t
	C.a11_go_http_response_protocol(resp, &protoPtr, &protoLen)
	var proto string
	if protoPtr != nil && protoLen > 0 {
		proto = C.GoStringN(protoPtr, C.int(protoLen))
	}
	bodyBuf := allocBuffer()
	cloneSt := statusFromC(C.a11_buffer_clone(&resp.body, bodyBuf))
	if !cloneSt.IsOK() {
		recycleBuffer(bodyBuf)
		return 0, "", cloneSt
	}
	outBody.ptr = bodyBuf
	outBody.closed.Store(false)
	return int(resp.status_code), proto, StatusData{Code: CodeOK}
}

func (c *Http2Client) Close() StatusData {
	var closeSt StatusData
	closed := c.lease.closeWith(func() {
		if c.ptr != nil {
			closeSt = statusFromC(C.a11_http2_client_close(c.ptr))
			C.a11_http2_client_destroy(c.ptr)
			C.free(unsafe.Pointer(c.ptr))
			c.ptr = nil
		}
	})
	if !closed {
		return StatusData{Code: CodeOK}
	}
	return closeSt
}
