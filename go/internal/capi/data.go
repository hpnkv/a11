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
#cgo noescape a11_go_chunk_init
#cgo nocallback a11_go_chunk_init
#cgo noescape a11_chunk_clone
#cgo nocallback a11_chunk_clone
#cgo noescape a11_go_chunk_data
#cgo nocallback a11_go_chunk_data
#cgo noescape a11_go_chunk_mimetype
#cgo nocallback a11_go_chunk_mimetype
#cgo noescape a11_chunk_destroy
#cgo nocallback a11_chunk_destroy
#cgo noescape a11_chunk_destroy_batch
#cgo nocallback a11_chunk_destroy_batch
#cgo noescape a11_future_optional_chunk_is_ready
#cgo nocallback a11_future_optional_chunk_is_ready
#cgo noescape a11_future_optional_chunk_try_take
#cgo nocallback a11_future_optional_chunk_try_take
#cgo noescape a11_future_optional_chunk_destroy
#cgo nocallback a11_future_optional_chunk_destroy
#cgo noescape a11_go_future_opt_chunk_take_and_destroy
#cgo nocallback a11_go_future_opt_chunk_take_and_destroy
#cgo noescape a11_go_arm_future_opt_chunk
#cgo nocallback a11_go_arm_future_opt_chunk
#include <stdlib.h>
#include "bridge.h"
*/
import "C"

import (
	"context"
	"runtime"
	"sync"
	"sync/atomic"
	"unsafe"
)

const pooledChunkSlabCap = 64

var (
	chunkSlabPool = sync.Pool{
		New: func() any {
			return (*C.a11_chunk_t)(C.calloc(pooledChunkSlabCap, C.size_t(unsafe.Sizeof(C.a11_chunk_t{}))))
		},
	}
	singleChunkPool = sync.Pool{
		New: func() any {
			return (*C.a11_chunk_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_chunk_t{}))))
		},
	}
	futureOptChunkPool = sync.Pool{
		New: func() any {
			return (*C.a11_future_optional_chunk_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_future_optional_chunk_t{}))))
		},
	}
)

func allocChunk() *C.a11_chunk_t {
	return singleChunkPool.Get().(*C.a11_chunk_t)
}

func recycleChunk(ptr *C.a11_chunk_t) {
	if ptr != nil {
		singleChunkPool.Put(ptr)
	}
}

func allocFutureOptChunk() *C.a11_future_optional_chunk_t {
	return futureOptChunkPool.Get().(*C.a11_future_optional_chunk_t)
}

func recycleFutureOptChunk(ptr *C.a11_future_optional_chunk_t) {
	if ptr != nil {
		futureOptChunkPool.Put(ptr)
	}
}

func allocChunkSlab(n int) (*C.a11_chunk_t, int) {
	if n <= pooledChunkSlabCap {
		return chunkSlabPool.Get().(*C.a11_chunk_t), pooledChunkSlabCap
	}
	return (*C.a11_chunk_t)(C.calloc(C.size_t(n), C.size_t(unsafe.Sizeof(C.a11_chunk_t{})))), n
}

func freeChunkSlab(base *C.a11_chunk_t, cap int) {
	if base == nil {
		return
	}
	if cap == pooledChunkSlabCap {
		chunkSlabPool.Put(base)
		return
	}
	C.free(unsafe.Pointer(base))
}

type chunkSlab struct {
	base *C.a11_chunk_t
	cap  int
	live atomic.Int64
}

func (s *chunkSlab) releaseSlot() {
	if s.live.Add(-1) == 0 {
		freeChunkSlab(s.base, s.cap)
	}
}

// Chunk owns a pooled C-heap a11_chunk_t or one slot in a TryTake slab.
type Chunk struct {
	lease Lease
	ptr   *C.a11_chunk_t
	slab  *chunkSlab
}

func NewChunk(data []byte, mimetype string, attrs map[string][]byte) (*Chunk, StatusData) {
	raw := allocChunk()
	dp, dl := bytesPtr(data)
	mp, ml := strPtr(mimetype)
	kv := packKVBytes(attrs)
	st := statusFromC(C.a11_go_chunk_init(
		dp, dl, mp, ml,
		charSlicePtr(kv.keyBuf), u64SlicePtr(kv.keyOffs), u64SlicePtr(kv.keyLens),
		u8SlicePtr(kv.valBuf), u64SlicePtr(kv.valOffs), u64SlicePtr(kv.valLens),
		C.size_t(kv.count), raw,
	))
	runtime.KeepAlive(data)
	runtime.KeepAlive(mimetype)
	runtime.KeepAlive(kv)
	if !st.IsOK() {
		recycleChunk(raw)
		return nil, st
	}
	return &Chunk{ptr: raw}, StatusData{Code: CodeOK}
}

func (c *Chunk) Clone() (*Chunk, StatusData) {
	if !c.lease.acquire() {
		return nil, closedStatus("chunk")
	}
	defer c.lease.release()
	raw := allocChunk()
	st := statusFromC(C.a11_chunk_clone(c.ptr, raw))
	if !st.IsOK() {
		recycleChunk(raw)
		return nil, st
	}
	return &Chunk{ptr: raw}, StatusData{Code: CodeOK}
}

func (c *Chunk) Data() []byte {
	if !c.lease.acquire() {
		return nil
	}
	defer c.lease.release()
	var p *C.uint8_t
	var n C.size_t
	C.a11_go_chunk_data(c.ptr, &p, &n)
	if p == nil || n == 0 {
		return []byte{}
	}
	out := make([]byte, int(n))
	copy(out, unsafe.Slice((*byte)(unsafe.Pointer(p)), int(n)))
	return out
}

func (c *Chunk) DataLen() int {
	if !c.lease.acquire() {
		return 0
	}
	defer c.lease.release()
	var p *C.uint8_t
	var n C.size_t
	C.a11_go_chunk_data(c.ptr, &p, &n)
	return int(n)
}

func (c *Chunk) CopyDataTo(dst []byte) int {
	if len(dst) == 0 || !c.lease.acquire() {
		return 0
	}
	defer c.lease.release()
	var p *C.uint8_t
	var n C.size_t
	C.a11_go_chunk_data(c.ptr, &p, &n)
	if p == nil || n == 0 {
		return 0
	}
	return copy(dst, unsafe.Slice((*byte)(unsafe.Pointer(p)), int(n)))
}

func (c *Chunk) Mimetype() string {
	if !c.lease.acquire() {
		return ""
	}
	defer c.lease.release()
	var p *C.char
	var n C.size_t
	C.a11_go_chunk_mimetype(c.ptr, &p, &n)
	if p == nil || n == 0 {
		return ""
	}
	return C.GoStringN(p, C.int(n))
}

func (c *Chunk) AttributeCount() int {
	if !c.lease.acquire() {
		return 0
	}
	defer c.lease.release()
	return int(C.a11_chunk_attribute_count(c.ptr))
}

func (c *Chunk) Attributes() map[string][]byte {
	if !c.lease.acquire() {
		return nil
	}
	defer c.lease.release()
	total := int(C.a11_chunk_attribute_count(c.ptr))
	if total == 0 {
		return nil
	}
	kvs := (*C.a11_kv_bytes_t)(C.calloc(C.size_t(total), C.size_t(unsafe.Sizeof(C.a11_kv_bytes_t{}))))
	defer C.free(unsafe.Pointer(kvs))
	var outTotal C.size_t
	written := int(C.a11_chunk_read_attributes(c.ptr, kvs, C.size_t(total), &outTotal))
	slice := unsafe.Slice(kvs, written)
	out := make(map[string][]byte, written)
	for i := 0; i < written; i++ {
		var k string
		if slice[i].key.data != nil && slice[i].key.size > 0 {
			k = C.GoStringN(slice[i].key.data, C.int(slice[i].key.size))
		}
		var v []byte
		if slice[i].value.data != nil && slice[i].value.size > 0 {
			v = make([]byte, int(slice[i].value.size))
			copy(v, unsafe.Slice((*byte)(unsafe.Pointer(slice[i].value.data)), int(slice[i].value.size)))
		} else {
			v = []byte{}
		}
		out[k] = v
	}
	return out
}

func (c *Chunk) ToMsgpackInto(out *Buffer) StatusData {
	if !c.lease.acquire() {
		return closedStatus("chunk")
	}
	defer c.lease.release()
	raw := allocBuffer()
	st := statusFromC(C.a11_chunk_to_msgpack(c.ptr, raw))
	if !st.IsOK() {
		recycleBuffer(raw)
		return st
	}
	out.ptr = raw
	out.closed.Store(false)
	return StatusData{Code: CodeOK}
}

func (c *Chunk) ToMsgpack() (*Buffer, StatusData) {
	out := &Buffer{}
	if st := c.ToMsgpackInto(out); !st.IsOK() {
		return nil, st
	}
	return out, StatusData{Code: CodeOK}
}

func (c *Chunk) ToMsgpackBytes() ([]byte, StatusData) {
	if !c.lease.acquire() {
		return nil, closedStatus("chunk")
	}
	defer c.lease.release()
	var stack [512]byte
	var outLen C.size_t
	st := C.a11_chunk_to_msgpack_copy(c.ptr, (*C.uint8_t)(unsafe.Pointer(&stack[0])), C.size_t(len(stack)), &outLen)
	if C.a11_status_is_ok(st) {
		out := make([]byte, int(outLen))
		copy(out, stack[:int(outLen)])
		return out, StatusData{Code: CodeOK}
	}
	code := int32(C.a11_status_code(st))
	if code != CodeOutOfRange || outLen == 0 {
		return nil, statusFromC(st)
	}
	C.a11_status_destroy(&st)
	out := make([]byte, int(outLen))
	st2 := C.a11_chunk_to_msgpack_copy(c.ptr, (*C.uint8_t)(unsafe.Pointer(&out[0])), C.size_t(len(out)), &outLen)
	runtime.KeepAlive(out)
	if !C.a11_status_is_ok(st2) {
		return nil, statusFromC(st2)
	}
	return out[:int(outLen)], StatusData{Code: CodeOK}
}

func ChunkFromMsgpack(data []byte) (*Chunk, StatusData) {
	raw := allocChunk()
	dp, dl := bytesPtr(data)
	st := statusFromC(C.a11_go_chunk_from_msgpack(dp, dl, raw))
	runtime.KeepAlive(data)
	if !st.IsOK() {
		recycleChunk(raw)
		return nil, st
	}
	return &Chunk{ptr: raw}, StatusData{Code: CodeOK}
}

func StatusToChunk(s StatusData) (*Chunk, StatusData) {
	raw := allocChunk()
	cst := statusToC(s)
	defer C.a11_status_destroy(&cst)
	st := statusFromC(C.a11_status_to_chunk(cst, raw))
	if !st.IsOK() {
		recycleChunk(raw)
		return nil, st
	}
	return &Chunk{ptr: raw}, StatusData{Code: CodeOK}
}

func (c *Chunk) IsStatus() bool {
	if !c.lease.acquire() {
		return false
	}
	defer c.lease.release()
	return bool(C.a11_chunk_is_status(c.ptr))
}

func (c *Chunk) ToStatus() (StatusData, StatusData) {
	if !c.lease.acquire() {
		return StatusData{}, closedStatus("chunk")
	}
	defer c.lease.release()
	var decoded C.a11_status_t
	outer := statusFromC(C.a11_chunk_to_status(c.ptr, &decoded))
	if !outer.IsOK() {
		C.a11_status_destroy(&decoded)
		return StatusData{}, outer
	}
	return statusFromC(decoded), StatusData{Code: CodeOK}
}

func (c *Chunk) Close() {
	c.lease.closeWith(func() {
		if c.ptr != nil {
			C.a11_chunk_destroy(c.ptr)
			if c.slab != nil {
				c.slab.releaseSlot()
				c.slab = nil
			} else {
				recycleChunk(c.ptr)
			}
			c.ptr = nil
		}
	})
}

// CloseChunks destroys a slice of chunks, using batch destroy when all share one live slab.
func CloseChunks(chunks []*Chunk) {
	if len(chunks) == 0 {
		return
	}
	slab := chunks[0].slab
	if slab != nil && int(slab.live.Load()) == len(chunks) {
		sameSlab := true
		for i, c := range chunks {
			if c == nil || c.slab != slab || c.ptr == nil {
				sameSlab = false
				break
			}
			expected := (*C.a11_chunk_t)(unsafe.Add(unsafe.Pointer(slab.base), uintptr(i)*unsafe.Sizeof(C.a11_chunk_t{})))
			if c.ptr != expected {
				sameSlab = false
				break
			}
		}
		if sameSlab {
			allLocked := true
			for i, c := range chunks {
				c.lease.mu.Lock()
				if c.lease.closed {
					for j := 0; j <= i; j++ {
						chunks[j].lease.mu.Unlock()
					}
					allLocked = false
					break
				}
			}
			if allLocked {
				C.a11_chunk_destroy_batch(slab.base, C.size_t(len(chunks)))
				freeChunkSlab(slab.base, slab.cap)
				slab.live.Store(0)
				for _, c := range chunks {
					c.lease.closed = true
					c.ptr = nil
					c.slab = nil
					c.lease.mu.Unlock()
				}
				return
			}
		}
	}
	for _, c := range chunks {
		if c != nil {
			c.Close()
		}
	}
}

// --- WireMessage -------------------------------------------------------------

type WireMessage struct {
	lease Lease
	ptr   *C.a11_wire_message_t
}

func allocWireMessage() *C.a11_wire_message_t {
	return (*C.a11_wire_message_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_wire_message_t{}))))
}

func NewWireMessage() (*WireMessage, StatusData) {
	raw := allocWireMessage()
	st := statusFromC(C.a11_wire_message_init_empty(raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireMessage{ptr: raw}, StatusData{Code: CodeOK}
}

func WireMessageFromMsgpack(data []byte) (*WireMessage, StatusData) {
	raw := allocWireMessage()
	dp, dl := bytesPtr(data)
	st := statusFromC(C.a11_go_wire_message_from_msgpack(dp, dl, raw))
	runtime.KeepAlive(data)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &WireMessage{ptr: raw}, StatusData{Code: CodeOK}
}

func (m *WireMessage) ToMsgpackInto(out *Buffer) StatusData {
	if !m.lease.acquire() {
		return closedStatus("wire message")
	}
	defer m.lease.release()
	raw := allocBuffer()
	st := statusFromC(C.a11_wire_message_to_msgpack(m.ptr, raw))
	if !st.IsOK() {
		recycleBuffer(raw)
		return st
	}
	out.ptr = raw
	out.closed.Store(false)
	return StatusData{Code: CodeOK}
}

func (m *WireMessage) ToMsgpack() (*Buffer, StatusData) {
	out := &Buffer{}
	if st := m.ToMsgpackInto(out); !st.IsOK() {
		return nil, st
	}
	return out, StatusData{Code: CodeOK}
}

func (m *WireMessage) SetHeader(key string, value []byte) StatusData {
	if !m.lease.acquire() {
		return closedStatus("wire message")
	}
	defer m.lease.release()
	kp, kl := strPtr(key)
	vp, vl := bytesPtr(value)
	st := statusFromC(C.a11_go_wire_message_set_header(m.ptr, kp, kl, vp, vl))
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
	return st
}

func (m *WireMessage) AddNodeFragment(nodeID string, chunk *Chunk, seq int32, continued bool) StatusData {
	if chunk == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "chunk is nil"}
	}
	if !m.lease.acquire() {
		return closedStatus("wire message")
	}
	defer m.lease.release()
	if !chunk.lease.acquire() {
		return closedStatus("chunk")
	}
	defer chunk.lease.release()
	np, nl := strPtr(nodeID)
	st := statusFromC(C.a11_go_wire_message_add_node_fragment(m.ptr, np, nl, chunk.ptr, C.int32_t(seq), C.bool(continued)))
	runtime.KeepAlive(nodeID)
	return st
}

func (m *WireMessage) HeaderCount() int {
	if !m.lease.acquire() {
		return 0
	}
	defer m.lease.release()
	return int(C.a11_wire_message_header_count(m.ptr))
}

func (m *WireMessage) FragmentCount() int {
	if !m.lease.acquire() {
		return 0
	}
	defer m.lease.release()
	return int(C.a11_wire_message_fragment_count(m.ptr))
}

func (m *WireMessage) ActionCount() int {
	if !m.lease.acquire() {
		return 0
	}
	defer m.lease.release()
	return int(C.a11_wire_message_action_count(m.ptr))
}

func (m *WireMessage) Close() {
	m.lease.closeWith(func() {
		if m.ptr != nil {
			C.a11_wire_message_destroy(m.ptr)
			C.free(unsafe.Pointer(m.ptr))
			m.ptr = nil
		}
	})
}

// --- FutureOptChunk ----------------------------------------------------------

type FutureOptChunk struct {
	lease Lease
	ptr   *C.a11_future_optional_chunk_t

	armMu   sync.Mutex
	readyCh chan struct{}
	tok     uint64
}

func (f *FutureOptChunk) detachIfUnarmed() (*C.a11_future_optional_chunk_t, bool) {
	f.armMu.Lock()
	if f.readyCh != nil || f.tok != 0 {
		f.armMu.Unlock()
		return nil, false
	}
	f.lease.mu.Lock()
	if f.lease.closed || f.ptr == nil {
		f.lease.mu.Unlock()
		f.armMu.Unlock()
		return nil, false
	}
	ptr := f.ptr
	f.ptr = nil
	f.lease.closed = true
	f.lease.mu.Unlock()
	f.armMu.Unlock()
	return ptr, true
}

func (f *FutureOptChunk) IsReady() bool {
	if !f.lease.acquire() {
		return false
	}
	defer f.lease.release()
	return bool(C.a11_future_optional_chunk_is_ready(f.ptr))
}

func (f *FutureOptChunk) TryTake() (chunk *Chunk, hasVal bool, st StatusData, ready bool) {
	if !f.lease.acquire() {
		return nil, false, closedStatus("future"), true
	}
	defer f.lease.release()
	raw := allocChunk()
	var cSt C.a11_status_t
	var cHas C.bool
	if !bool(C.a11_future_optional_chunk_try_take(f.ptr, &cSt, &cHas, raw)) {
		recycleChunk(raw)
		return nil, false, StatusData{}, false
	}
	resSt := statusFromC(cSt)
	if !resSt.IsOK() || !bool(cHas) {
		recycleChunk(raw)
		return nil, false, resSt, true
	}
	return &Chunk{ptr: raw}, true, resSt, true
}

// AwaitAndClose waits for the chunk, taking and destroying the native future in one C call
// when complete. Returns (chunk, hasVal, status, completed); if completed is false (ctx
// cancelled before ready), the future stays alive for a subsequent retry.
func (f *FutureOptChunk) AwaitAndClose(ctx context.Context) (*Chunk, bool, StatusData, bool) {
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil && !f.IsReady() {
		return nil, false, contextStatus(ctx), false
	}
	if c, has, st, ok := f.tryTakeAndClose(false); ok {
		return c, has, st, true
	}
	ch := f.Done()
	select {
	case <-ch:
		if c, has, st, ok := f.tryTakeAndClose(true); ok {
			return c, has, st, true
		}
		return nil, false, closedStatus("future"), true
	case <-ctx.Done():
		if c, has, st, ok := f.tryTakeAndClose(false); ok {
			return c, has, st, true
		}
		return nil, false, contextStatus(ctx), false
	}
}

func (f *FutureOptChunk) tryTakeAndClose(waiterFired bool) (*Chunk, bool, StatusData, bool) {
	var raw *C.a11_chunk_t
	var cSt C.a11_status_t
	var cHas C.bool
	took := false
	f.lease.mu.Lock()
	if f.lease.closed || f.ptr == nil {
		f.lease.mu.Unlock()
		return nil, false, closedStatus("future"), true
	}
	raw = allocChunk()
	if bool(C.a11_go_future_opt_chunk_take_and_destroy(f.ptr, &cSt, &cHas, raw)) {
		recycleFutureOptChunk(f.ptr)
		f.ptr = nil
		f.lease.closed = true
		took = true
	}
	f.lease.mu.Unlock()
	if !took {
		recycleChunk(raw)
		return nil, false, StatusData{}, false
	}
	f.armMu.Lock()
	tok := f.tok
	f.tok = 0
	f.armMu.Unlock()
	if tok != 0 && !waiterFired {
		unregisterWaiter(tok)
	}
	resSt := statusFromC(cSt)
	if !resSt.IsOK() || !bool(cHas) {
		recycleChunk(raw)
		return nil, false, resSt, true
	}
	return &Chunk{ptr: raw}, true, resSt, true
}

func (f *FutureOptChunk) Done() <-chan struct{} {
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
	if bool(C.a11_future_optional_chunk_is_ready(f.ptr)) {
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
	C.a11_go_arm_future_opt_chunk(f.ptr, C.uint64_t(tok))
	f.lease.release()
	f.armMu.Unlock()
	return ch
}

func (f *FutureOptChunk) Await(ctx context.Context) (*Chunk, bool, StatusData) {
	if c, has, st, ready := f.TryTake(); ready {
		return c, has, st
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return nil, false, contextStatus(ctx)
	}
	ch := f.Done()
	select {
	case <-ch:
		if c, has, st, ready := f.TryTake(); ready {
			return c, has, st
		}
		return nil, false, closedStatus("future")
	case <-ctx.Done():
		return nil, false, contextStatus(ctx)
	}
}

func (f *FutureOptChunk) Cancel() StatusData {
	if !f.lease.acquire() {
		return closedStatus("future")
	}
	defer f.lease.release()
	return statusFromC(C.a11_future_optional_chunk_cancel(f.ptr))
}

func (f *FutureOptChunk) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_future_optional_chunk_destroy(f.ptr)
			recycleFutureOptChunk(f.ptr)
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

// --- FutureOptWireMsg --------------------------------------------------------

type FutureOptWireMsg struct {
	lease Lease
	ptr   *C.a11_future_optional_wire_message_t

	armMu   sync.Mutex
	readyCh chan struct{}
	tok     uint64
}

func allocFutureOptWireMsg() *C.a11_future_optional_wire_message_t {
	return (*C.a11_future_optional_wire_message_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_future_optional_wire_message_t{}))))
}

func (f *FutureOptWireMsg) IsReady() bool {
	if !f.lease.acquire() {
		return false
	}
	defer f.lease.release()
	return bool(C.a11_future_optional_wire_message_is_ready(f.ptr))
}

func (f *FutureOptWireMsg) TryTake() (msg *WireMessage, hasVal bool, st StatusData, ready bool) {
	if !f.lease.acquire() {
		return nil, false, closedStatus("future"), true
	}
	defer f.lease.release()
	raw := allocWireMessage()
	var cSt C.a11_status_t
	var cHas C.bool
	if !bool(C.a11_future_optional_wire_message_try_take(f.ptr, &cSt, &cHas, raw)) {
		C.free(unsafe.Pointer(raw))
		return nil, false, StatusData{}, false
	}
	resSt := statusFromC(cSt)
	if !resSt.IsOK() || !bool(cHas) {
		C.free(unsafe.Pointer(raw))
		return nil, false, resSt, true
	}
	return &WireMessage{ptr: raw}, true, resSt, true
}

func (f *FutureOptWireMsg) Done() <-chan struct{} {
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
	if bool(C.a11_future_optional_wire_message_is_ready(f.ptr)) {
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
	C.a11_go_arm_future_opt_wire_msg(f.ptr, C.uint64_t(tok))
	f.lease.release()
	f.armMu.Unlock()
	return ch
}

func (f *FutureOptWireMsg) Await(ctx context.Context) (*WireMessage, bool, StatusData) {
	if m, has, st, ready := f.TryTake(); ready {
		return m, has, st
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ctx.Err() != nil {
		return nil, false, contextStatus(ctx)
	}
	ch := f.Done()
	select {
	case <-ch:
		if m, has, st, ready := f.TryTake(); ready {
			return m, has, st
		}
		return nil, false, closedStatus("future")
	case <-ctx.Done():
		return nil, false, contextStatus(ctx)
	}
}

func (f *FutureOptWireMsg) Cancel() StatusData {
	if !f.lease.acquire() {
		return closedStatus("future")
	}
	defer f.lease.release()
	return statusFromC(C.a11_future_optional_wire_message_cancel(f.ptr))
}

func (f *FutureOptWireMsg) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_future_optional_wire_message_destroy(f.ptr)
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
