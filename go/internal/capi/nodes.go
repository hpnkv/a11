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
#cgo noescape a11_go_node_map_get
#cgo nocallback a11_go_node_map_get
#cgo noescape a11_async_node_destroy
#cgo nocallback a11_async_node_destroy
#cgo noescape a11_async_node_try_take_chunks
#cgo nocallback a11_async_node_try_take_chunks
#cgo noescape a11_go_node_put_bytes_batch
#cgo nocallback a11_go_node_put_bytes_batch
#cgo noescape a11_go_node_put_bytes_batch_flat
#cgo nocallback a11_go_node_put_bytes_batch_flat
#cgo noescape a11_go_node_try_take_bytes_into
#cgo nocallback a11_go_node_try_take_bytes_into
#cgo noescape a11_go_node_put_bytes_try
#cgo nocallback a11_go_node_put_bytes_try
#cgo noescape a11_go_node_put_chunk_try
#cgo nocallback a11_go_node_put_chunk_try
#cgo noescape a11_go_node_put_chunk_move_try
#cgo nocallback a11_go_node_put_chunk_move_try
#cgo noescape a11_go_node_put_buffer_try
#cgo nocallback a11_go_node_put_buffer_try
#cgo noescape a11_go_node_finalize_try
#cgo nocallback a11_go_node_finalize_try
#cgo noescape a11_go_node_next_chunk_try
#cgo nocallback a11_go_node_next_chunk_try
#cgo noescape a11_go_node_put_chunks_move_try
#cgo nocallback a11_go_node_put_chunks_move_try
#cgo noescape a11_go_node_next_chunks_try
#cgo nocallback a11_go_node_next_chunks_try
#cgo noescape a11_go_node_next_bytes_into_try
#cgo nocallback a11_go_node_next_bytes_into_try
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

// SQLiteChunkStoreFactory owns a C-heap a11_sqlite_chunk_store_factory_t.
type SQLiteChunkStoreFactory struct {
	lease Lease
	ptr   *C.a11_sqlite_chunk_store_factory_t
}

func NewSQLiteChunkStoreFactory(dbPath string) (*SQLiteChunkStoreFactory, StatusData) {
	raw := (*C.a11_sqlite_chunk_store_factory_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_sqlite_chunk_store_factory_t{}))))
	pp, pl := strPtr(dbPath)
	st := statusFromC(C.a11_go_sqlite_factory_init(pp, pl, raw))
	runtime.KeepAlive(dbPath)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &SQLiteChunkStoreFactory{ptr: raw}, StatusData{Code: CodeOK}
}

func (f *SQLiteChunkStoreFactory) Close() {
	f.lease.closeWith(func() {
		if f.ptr != nil {
			C.a11_sqlite_chunk_store_factory_destroy(f.ptr)
			C.free(unsafe.Pointer(f.ptr))
			f.ptr = nil
		}
	})
}

// RedisClient owns a C-heap a11_redis_client_t.
type RedisClient struct {
	lease Lease
	ptr   *C.a11_redis_client_t
}

func ConnectRedis(url string) (*RedisClient, StatusData) {
	raw := (*C.a11_redis_client_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_redis_client_t{}))))
	up, ul := strPtr(url)
	st := statusFromC(C.a11_go_redis_connect_url(up, ul, raw))
	runtime.KeepAlive(url)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &RedisClient{ptr: raw}, StatusData{Code: CodeOK}
}

func (r *RedisClient) Close() StatusData {
	var closeSt StatusData
	closed := r.lease.closeWith(func() {
		if r.ptr != nil {
			closeSt = statusFromC(C.a11_redis_client_close(r.ptr))
			C.a11_redis_client_destroy(r.ptr)
			C.free(unsafe.Pointer(r.ptr))
			r.ptr = nil
		}
	})
	if !closed {
		return StatusData{Code: CodeOK}
	}
	return closeSt
}

// NodeMap owns a C-heap a11_node_map_t.
type NodeMap struct {
	lease Lease
	ptr   *C.a11_node_map_t
}

func allocNodeMap() *C.a11_node_map_t {
	return (*C.a11_node_map_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_node_map_t{}))))
}

func NewNodeMap() (*NodeMap, StatusData) {
	raw := allocNodeMap()
	st := statusFromC(C.a11_node_map_init(raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &NodeMap{ptr: raw}, StatusData{Code: CodeOK}
}

func NewSQLiteNodeMap(factory *SQLiteChunkStoreFactory) (*NodeMap, StatusData) {
	if factory == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "sqlite factory is nil"}
	}
	if !factory.lease.acquire() {
		return nil, closedStatus("sqlite factory")
	}
	defer factory.lease.release()
	raw := allocNodeMap()
	st := statusFromC(C.a11_node_map_init_with_sqlite_factory(factory.ptr, raw))
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &NodeMap{ptr: raw}, StatusData{Code: CodeOK}
}

func NewRedisNodeMap(client *RedisClient, keyPrefix string) (*NodeMap, StatusData) {
	if client == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "redis client is nil"}
	}
	if !client.lease.acquire() {
		return nil, closedStatus("redis client")
	}
	defer client.lease.release()
	raw := allocNodeMap()
	pp, pl := strPtr(keyPrefix)
	st := statusFromC(C.a11_go_node_map_init_redis(client.ptr, pp, pl, raw))
	runtime.KeepAlive(keyPrefix)
	if !st.IsOK() {
		C.free(unsafe.Pointer(raw))
		return nil, st
	}
	return &NodeMap{ptr: raw}, StatusData{Code: CodeOK}
}

func (m *NodeMap) Get(nodeID string) (*AsyncNode, StatusData) {
	if !m.lease.acquire() {
		return nil, closedStatus("node map")
	}
	defer m.lease.release()
	raw := allocAsyncNode()
	ip, il := strPtr(nodeID)
	st := statusFromC(C.a11_go_node_map_get(m.ptr, ip, il, raw))
	runtime.KeepAlive(nodeID)
	if !st.IsOK() {
		recycleAsyncNode(raw)
		return nil, st
	}
	return &AsyncNode{ptr: raw}, StatusData{Code: CodeOK}
}

func (m *NodeMap) GetIfExists(nodeID string) (*AsyncNode, bool, StatusData) {
	if !m.lease.acquire() {
		return nil, false, closedStatus("node map")
	}
	defer m.lease.release()
	raw := allocAsyncNode()
	var found C.bool
	ip, il := strPtr(nodeID)
	st := statusFromC(C.a11_go_node_map_get_if_exists(m.ptr, ip, il, &found, raw))
	runtime.KeepAlive(nodeID)
	if !st.IsOK() || !bool(found) {
		recycleAsyncNode(raw)
		return nil, false, st
	}
	return &AsyncNode{ptr: raw}, true, StatusData{Code: CodeOK}
}

func (m *NodeMap) Contains(nodeID string) bool {
	if !m.lease.acquire() {
		return false
	}
	defer m.lease.release()
	ip, il := strPtr(nodeID)
	ok := bool(C.a11_go_node_map_contains(m.ptr, ip, il))
	runtime.KeepAlive(nodeID)
	return ok
}

func (m *NodeMap) Len() int {
	if !m.lease.acquire() {
		return 0
	}
	defer m.lease.release()
	return int(C.a11_node_map_size(m.ptr))
}

func (m *NodeMap) Close() {
	m.lease.closeWith(func() {
		if m.ptr != nil {
			C.a11_node_map_destroy(m.ptr)
			C.free(unsafe.Pointer(m.ptr))
			m.ptr = nil
		}
	})
}

// AsyncNode owns a C-heap a11_async_node_t.
type AsyncNode struct {
	lease Lease
	ptr   *C.a11_async_node_t
}

type batchPackScratch struct {
	dataBuf  []byte
	dataOffs []uint64
	dataLens []uint64
	mimeBuf  []byte
	mimeOffs []uint64
	mimeLens []uint64
	finals   []byte
}

var batchPackPool = sync.Pool{
	New: func() any {
		return &batchPackScratch{
			dataBuf:  make([]byte, 0, 4096),
			dataOffs: make([]uint64, 0, 64),
			dataLens: make([]uint64, 0, 64),
			mimeBuf:  make([]byte, 0, 256),
			mimeOffs: make([]uint64, 0, 64),
			mimeLens: make([]uint64, 0, 64),
			finals:   make([]byte, 0, 64),
		}
	},
}

type takeBytesScratch struct {
	offs []uint64
	lens []uint64
}

var takeBytesPool = sync.Pool{
	New: func() any {
		return &takeBytesScratch{
			offs: make([]uint64, 64),
			lens: make([]uint64, 64),
		}
	},
}

var asyncNodeSlotPool = sync.Pool{
	New: func() any {
		return (*C.a11_async_node_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_async_node_t{}))))
	},
}

func allocAsyncNode() *C.a11_async_node_t {
	return asyncNodeSlotPool.Get().(*C.a11_async_node_t)
}

func recycleAsyncNode(ptr *C.a11_async_node_t) {
	if ptr != nil {
		asyncNodeSlotPool.Put(ptr)
	}
}

func (n *AsyncNode) ID() (string, StatusData) {
	if !n.lease.acquire() {
		return "", closedStatus("async node")
	}
	defer n.lease.release()
	return copyDynamicString(func(dst *C.char, cap C.size_t, outLen *C.size_t) C.a11_status_t {
		return C.a11_async_node_get_id_copy(n.ptr, dst, cap, outLen)
	})
}

func (n *AsyncNode) PutChunkTry(ctx context.Context, chunk *Chunk, finalChunk bool) (*FutureUnit, StatusData) {
	if chunk == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "chunk is nil"}
	}
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	if !chunk.lease.acquire() {
		return nil, closedStatus("chunk")
	}
	defer chunk.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	st := statusFromC(C.a11_go_node_put_chunk_try(n.ptr, chunk.ptr, C.bool(finalChunk), C.int64_t(shortWait), fut, &hasPending))
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (n *AsyncNode) PutChunkMoveTry(ctx context.Context, chunk *Chunk, finalChunk bool) (*FutureUnit, StatusData) {
	if chunk == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "chunk is nil"}
	}
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	if !chunk.lease.acquire() {
		return nil, closedStatus("chunk")
	}
	defer chunk.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	st := statusFromC(C.a11_go_node_put_chunk_move_try(n.ptr, chunk.ptr, C.bool(finalChunk), C.int64_t(shortWait), fut, &hasPending))
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (n *AsyncNode) PutBufferTry(ctx context.Context, buf *Buffer, mimetype string, finalChunk bool) (*FutureUnit, StatusData) {
	if buf == nil || buf.closed.Load() || buf.ptr == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "buffer is nil or closed"}
	}
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	mp, ml := strPtr(mimetype)
	st := statusFromC(C.a11_go_node_put_buffer_try(n.ptr, buf.ptr, mp, ml, C.bool(finalChunk), C.int64_t(shortWait), fut, &hasPending))
	runtime.KeepAlive(mimetype)
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (n *AsyncNode) PutBytesTry(ctx context.Context, data []byte, mimetype string, finalChunk bool) (*FutureUnit, StatusData) {
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	dp, dl := bytesPtr(data)
	mp, ml := strPtr(mimetype)
	st := statusFromC(C.a11_go_node_put_bytes_try(n.ptr, dp, dl, mp, ml, C.bool(finalChunk), C.int64_t(shortWait), fut, &hasPending))
	runtime.KeepAlive(data)
	runtime.KeepAlive(mimetype)
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (n *AsyncNode) PutChunk(chunk *Chunk, finalChunk bool) (*FutureUnit, StatusData) {
	if chunk == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "chunk is nil"}
	}
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	if !chunk.lease.acquire() {
		return nil, closedStatus("chunk")
	}
	defer chunk.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_async_node_put_chunk(n.ptr, chunk.ptr, C.bool(finalChunk), fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (n *AsyncNode) PutChunkMove(chunk *Chunk, finalChunk bool) (*FutureUnit, StatusData) {
	if chunk == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "chunk is nil"}
	}
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	if !chunk.lease.acquire() {
		return nil, closedStatus("chunk")
	}
	defer chunk.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_async_node_put_chunk_move(n.ptr, chunk.ptr, C.bool(finalChunk), fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (n *AsyncNode) PutBuffer(buf *Buffer, mimetype string, finalChunk bool) (*FutureUnit, StatusData) {
	if buf == nil || buf.closed.Load() || buf.ptr == nil {
		return nil, StatusData{Code: CodeInvalidArgument, Message: "buffer is nil or closed"}
	}
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	mp, ml := strPtr(mimetype)
	st := statusFromC(C.a11_go_node_put_buffer(n.ptr, buf.ptr, mp, ml, C.bool(finalChunk), fut))
	runtime.KeepAlive(mimetype)
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (n *AsyncNode) PutBytes(data []byte, mimetype string, finalChunk bool) (*FutureUnit, StatusData) {
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	dp, dl := bytesPtr(data)
	mp, ml := strPtr(mimetype)
	st := statusFromC(C.a11_go_node_put_bytes(n.ptr, dp, dl, mp, ml, C.bool(finalChunk), fut))
	runtime.KeepAlive(data)
	runtime.KeepAlive(mimetype)
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

// PutBytesItem describes one chunk payload for batched submission.
type PutBytesItem struct {
	Data     []byte
	Mimetype string
	Final    bool
}

func (n *AsyncNode) PutBytesBatch(ctx context.Context, items []PutBytesItem) (submitted int, pending *FutureUnit, st StatusData) {
	if len(items) == 0 {
		return 0, nil, StatusData{Code: CodeOK}
	}
	if !n.lease.acquire() {
		return 0, nil, closedStatus("async node")
	}
	defer n.lease.release()

	count := len(items)
	sc := batchPackPool.Get().(*batchPackScratch)
	sc.dataBuf = sc.dataBuf[:0]
	sc.mimeBuf = sc.mimeBuf[:0]
	if cap(sc.dataOffs) < count {
		sc.dataOffs = make([]uint64, count)
		sc.dataLens = make([]uint64, count)
		sc.mimeOffs = make([]uint64, count)
		sc.mimeLens = make([]uint64, count)
		sc.finals = make([]byte, count)
	} else {
		sc.dataOffs = sc.dataOffs[:count]
		sc.dataLens = sc.dataLens[:count]
		sc.mimeOffs = sc.mimeOffs[:count]
		sc.mimeLens = sc.mimeLens[:count]
		sc.finals = sc.finals[:count]
	}

	var prevMime string
	var prevMimeOff, prevMimeLen uint64
	for i := range items {
		sc.dataOffs[i] = uint64(len(sc.dataBuf))
		sc.dataLens[i] = uint64(len(items[i].Data))
		sc.dataBuf = append(sc.dataBuf, items[i].Data...)
		m := items[i].Mimetype
		if i > 0 && m == prevMime {
			sc.mimeOffs[i] = prevMimeOff
			sc.mimeLens[i] = prevMimeLen
		} else {
			prevMime = m
			prevMimeOff = uint64(len(sc.mimeBuf))
			prevMimeLen = uint64(len(m))
			sc.mimeBuf = append(sc.mimeBuf, m...)
			sc.mimeOffs[i] = prevMimeOff
			sc.mimeLens[i] = prevMimeLen
		}
		if items[i].Final {
			sc.finals[i] = 1
		} else {
			sc.finals[i] = 0
		}
	}

	fut := allocFutureUnit()
	shortWait, acquired := acquireDirectWait(ctx, shortWaitBatchNanos)
	if acquired {
		defer releaseDirectWait()
	}

	var cSubmitted C.size_t
	var cHasPending C.bool
	res := statusFromC(C.a11_go_node_put_bytes_batch(
		n.ptr,
		u8SlicePtr(sc.dataBuf), u64SlicePtr(sc.dataOffs), u64SlicePtr(sc.dataLens),
		charSlicePtr(sc.mimeBuf), u64SlicePtr(sc.mimeOffs), u64SlicePtr(sc.mimeLens),
		u8SlicePtr(sc.finals), C.size_t(count), C.int64_t(shortWait),
		&cSubmitted, &cHasPending, fut,
	))
	runtime.KeepAlive(sc)
	if cap(sc.dataBuf) <= 1<<20 && cap(sc.dataOffs) <= 4096 {
		batchPackPool.Put(sc)
	}

	if !bool(cHasPending) {
		recycleFutureUnit(fut)
		return int(cSubmitted), nil, res
	}
	return int(cSubmitted), &FutureUnit{ptr: fut}, res
}

func (n *AsyncNode) PutBytesBatchFlat(ctx context.Context, flatData []byte, lengths []int32, mimetype string, finalChunk bool) (submitted int, bytesSubmitted int, pending *FutureUnit, st StatusData) {
	if len(lengths) == 0 {
		return 0, 0, nil, StatusData{Code: CodeOK}
	}
	if !n.lease.acquire() {
		return 0, 0, nil, closedStatus("async node")
	}
	defer n.lease.release()

	fut := allocFutureUnit()
	shortWait, acquired := acquireDirectWait(ctx, shortWaitBatchNanos)
	if acquired {
		defer releaseDirectWait()
	}
	dp, dl := bytesPtr(flatData)
	mp, ml := strPtr(mimetype)
	res := C.a11_go_node_put_bytes_batch_flat(
		n.ptr, dp, dl,
		(*C.int32_t)(unsafe.Pointer(&lengths[0])), C.size_t(len(lengths)),
		mp, ml, C.bool(finalChunk), C.int64_t(shortWait), fut,
	)
	runtime.KeepAlive(flatData)
	runtime.KeepAlive(lengths)
	runtime.KeepAlive(mimetype)
	outSt := statusFromC(res.status)
	if !bool(res.has_pending) {
		recycleFutureUnit(fut)
		return int(res.submitted), int(res.bytes_submitted), nil, outSt
	}
	return int(res.submitted), int(res.bytes_submitted), &FutureUnit{ptr: fut}, outSt
}

func (n *AsyncNode) TryTakeBytesInto(maxChunks int, dst []byte, lengthsDst []int32) (count int, totalBytes int, eof bool, st StatusData) {
	if maxChunks <= 0 || len(lengthsDst) == 0 {
		return 0, 0, false, StatusData{Code: CodeOK}
	}
	if !n.lease.acquire() {
		return 0, 0, false, closedStatus("async node")
	}
	defer n.lease.release()

	dp, dc := bytesPtr(dst)
	res := C.a11_go_node_try_take_bytes_into(
		n.ptr, C.size_t(maxChunks), dp, dc,
		(*C.int32_t)(unsafe.Pointer(&lengthsDst[0])), C.size_t(len(lengthsDst)),
	)
	runtime.KeepAlive(dst)
	runtime.KeepAlive(lengthsDst)
	return int(res.count), int(res.total_bytes), bool(res.eof), statusFromC(res.status)
}

func (n *AsyncNode) PutChunksMoveTry(ctx context.Context, chunks []*Chunk, finalChunk bool) (submitted int, pending *FutureUnit, st StatusData) {
	if len(chunks) == 0 {
		return 0, nil, StatusData{Code: CodeOK}
	}
	if len(chunks) == 1 {
		fut, s := n.PutChunkMoveTry(ctx, chunks[0], finalChunk)
		if !s.IsOK() && fut == nil {
			return 0, nil, s
		}
		return 1, fut, s
	}
	// Fast path: chunks from one contiguous slab share contiguous C storage.
	var slab *chunkSlab
	if chunks[0] != nil {
		slab = chunks[0].slab
	}
	if slab != nil && chunks[0].ptr != nil {
		basePtr := chunks[0].ptr
		stride := unsafe.Sizeof(C.a11_chunk_t{})
		contiguous := true
		for i, c := range chunks {
			if c == nil || c.slab != slab || c.ptr != (*C.a11_chunk_t)(unsafe.Add(unsafe.Pointer(basePtr), uintptr(i)*stride)) {
				contiguous = false
				break
			}
		}
		if contiguous {
			if !n.lease.acquire() {
				return 0, nil, closedStatus("async node")
			}
			defer n.lease.release()
			for i, c := range chunks {
				if !c.lease.acquire() {
					for j := 0; j < i; j++ {
						chunks[j].lease.release()
					}
					return 0, nil, closedStatus("chunk")
				}
			}
			fut := allocFutureUnit()
			shortWait, acquired := acquireDirectWait(ctx, shortWaitBatchNanos)
			var cSubmitted C.size_t
			var cHasPending C.bool
			res := statusFromC(C.a11_go_node_put_chunks_move_try(
				n.ptr, basePtr, C.size_t(len(chunks)), C.bool(finalChunk),
				C.int64_t(shortWait), &cSubmitted, &cHasPending, fut,
			))
			if acquired {
				releaseDirectWait()
			}
			for _, c := range chunks {
				c.lease.release()
			}
			if !bool(cHasPending) {
				recycleFutureUnit(fut)
				return int(cSubmitted), nil, res
			}
			return int(cSubmitted), &FutureUnit{ptr: fut}, res
		}
	}

	for i, c := range chunks {
		isFinal := finalChunk && i == len(chunks)-1
		fut, s := n.PutChunkMoveTry(ctx, c, isFinal)
		if !s.IsOK() {
			return i, fut, s
		}
		if fut != nil {
			return i + 1, fut, s
		}
	}
	return len(chunks), nil, StatusData{Code: CodeOK}
}

func (n *AsyncNode) NextChunksTry(ctx context.Context, maxChunks int, timeoutNanos int64, existingPending *FutureOptChunk) (chunks []*Chunk, eof bool, pending *FutureOptChunk, st StatusData) {
	if maxChunks <= 0 {
		return nil, false, existingPending, StatusData{Code: CodeOK}
	}
	if !n.lease.acquire() {
		return nil, false, existingPending, closedStatus("async node")
	}
	defer n.lease.release()

	var pendingFut *C.a11_future_optional_chunk_t
	hasExisting := false
	if existingPending != nil {
		if ptr, ok := existingPending.detachIfUnarmed(); ok {
			pendingFut = ptr
			hasExisting = true
		} else {
			return nil, false, existingPending, StatusData{Code: CodeOK}
		}
	} else {
		pendingFut = allocFutureOptChunk()
	}

	slab, slabCap := allocChunkSlab(maxChunks)
	var outCount C.size_t
	var outEOF C.bool
	var outHasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	res := statusFromC(C.a11_go_node_next_chunks_try(
		n.ptr, slab, C.size_t(maxChunks), C.int64_t(timeoutNanos),
		C.int64_t(shortWait), C.bool(hasExisting), &outCount, &outEOF,
		&outHasPending, pendingFut,
	))
	if acquired {
		releaseDirectWait()
	}
	taken := int(outCount)
	var outPending *FutureOptChunk
	if bool(outHasPending) {
		outPending = &FutureOptChunk{ptr: pendingFut}
	} else {
		recycleFutureOptChunk(pendingFut)
	}
	if taken == 0 {
		freeChunkSlab(slab, slabCap)
		return nil, bool(outEOF), outPending, res
	}
	owner := &chunkSlab{base: slab, cap: slabCap}
	owner.live.Store(int64(taken))
	backing := make([]Chunk, taken)
	out := make([]*Chunk, taken)
	stride := unsafe.Sizeof(C.a11_chunk_t{})
	for i := 0; i < taken; i++ {
		backing[i].ptr = (*C.a11_chunk_t)(unsafe.Add(unsafe.Pointer(slab), uintptr(i)*stride))
		backing[i].slab = owner
		out[i] = &backing[i]
	}
	return out, bool(outEOF), outPending, res
}

func (n *AsyncNode) NextBytesIntoTry(ctx context.Context, maxChunks int, timeoutNanos int64, dst []byte, lengthsDst []int32, existingPending *FutureOptChunk) (count int, totalBytes int, eof bool, pending *FutureOptChunk, st StatusData) {
	if maxChunks <= 0 || len(lengthsDst) == 0 {
		return 0, 0, false, existingPending, StatusData{Code: CodeOK}
	}
	if !n.lease.acquire() {
		return 0, 0, false, existingPending, closedStatus("async node")
	}
	defer n.lease.release()

	var pendingFut *C.a11_future_optional_chunk_t
	hasExisting := false
	if existingPending != nil {
		if ptr, ok := existingPending.detachIfUnarmed(); ok {
			pendingFut = ptr
			hasExisting = true
		} else {
			return 0, 0, false, existingPending, StatusData{Code: CodeOK}
		}
	} else {
		pendingFut = allocFutureOptChunk()
	}

	var outHasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	dp, dc := bytesPtr(dst)
	res := C.a11_go_node_next_bytes_into_try(
		n.ptr, C.size_t(maxChunks), C.int64_t(timeoutNanos),
		C.int64_t(shortWait), C.bool(hasExisting), dp, dc,
		(*C.int32_t)(unsafe.Pointer(&lengthsDst[0])), C.size_t(len(lengthsDst)),
		&outHasPending, pendingFut,
	)
	if acquired {
		releaseDirectWait()
	}
	runtime.KeepAlive(dst)
	runtime.KeepAlive(lengthsDst)
	outSt := statusFromC(res.status)
	var outPending *FutureOptChunk
	if bool(outHasPending) {
		outPending = &FutureOptChunk{ptr: pendingFut}
	} else {
		recycleFutureOptChunk(pendingFut)
	}
	return int(res.count), int(res.total_bytes), bool(res.eof), outPending, outSt
}

func (n *AsyncNode) FinalizeTry(ctx context.Context, wait, closeWriter bool) (*FutureUnit, StatusData) {
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	var hasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	st := statusFromC(C.a11_go_node_finalize_try(n.ptr, C.bool(wait), C.bool(closeWriter), C.int64_t(shortWait), fut, &hasPending))
	if !bool(hasPending) {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, st
}

func (n *AsyncNode) NextChunkTry(ctx context.Context, timeoutNanos int64) (chunk *Chunk, hasVal bool, pending *FutureOptChunk, st StatusData) {
	if !n.lease.acquire() {
		return nil, false, nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureOptChunk()
	rawChunk := allocChunk()
	var cHasVal C.bool
	var cHasPending C.bool
	shortWait, acquired := acquireDirectWait(ctx, shortWaitSliceNanos)
	if acquired {
		defer releaseDirectWait()
	}
	res := statusFromC(C.a11_go_node_next_chunk_try(n.ptr, C.int64_t(timeoutNanos), C.int64_t(shortWait), fut, rawChunk, &cHasVal, &cHasPending))
	if bool(cHasPending) {
		recycleChunk(rawChunk)
		return nil, false, &FutureOptChunk{ptr: fut}, res
	}
	recycleFutureOptChunk(fut)
	if !res.IsOK() || !bool(cHasVal) {
		recycleChunk(rawChunk)
		return nil, false, nil, res
	}
	return &Chunk{ptr: rawChunk}, true, nil, res
}

func (n *AsyncNode) Finalize(wait, closeWriter bool) (*FutureUnit, StatusData) {
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_async_node_finalize(n.ptr, C.bool(wait), C.bool(closeWriter), fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (n *AsyncNode) NextChunk(timeoutNanos int64) (*FutureOptChunk, StatusData) {
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureOptChunk()
	st := statusFromC(C.a11_async_node_next_chunk(n.ptr, C.int64_t(timeoutNanos), fut))
	if !st.IsOK() {
		recycleFutureOptChunk(fut)
		return nil, st
	}
	return &FutureOptChunk{ptr: fut}, StatusData{Code: CodeOK}
}

func (n *AsyncNode) TryTakeChunks(maxChunks int, pendingTimeoutNanos int64, wantPending bool) ([]*Chunk, bool, *FutureOptChunk, StatusData) {
	if maxChunks <= 0 {
		return nil, false, nil, StatusData{Code: CodeOK}
	}
	if !n.lease.acquire() {
		return nil, false, nil, closedStatus("async node")
	}
	defer n.lease.release()

	slab, slabCap := allocChunkSlab(maxChunks)
	var outCount C.size_t
	var outEOF C.bool
	var outHasPending C.bool
	var pendingFut *C.a11_future_optional_chunk_t
	if wantPending {
		pendingFut = allocFutureOptChunk()
	}
	st := statusFromC(C.a11_async_node_try_take_chunks(
		n.ptr, slab, C.size_t(maxChunks), C.int64_t(pendingTimeoutNanos),
		&outCount, &outEOF, &outHasPending, pendingFut,
	))
	taken := int(outCount)
	var outPending *FutureOptChunk
	if wantPending {
		if bool(outHasPending) {
			outPending = &FutureOptChunk{ptr: pendingFut}
		} else {
			recycleFutureOptChunk(pendingFut)
		}
	}
	if taken == 0 {
		freeChunkSlab(slab, slabCap)
		return nil, bool(outEOF), outPending, st
	}
	owner := &chunkSlab{base: slab, cap: slabCap}
	owner.live.Store(int64(taken))
	backing := make([]Chunk, taken)
	chunks := make([]*Chunk, taken)
	stride := unsafe.Sizeof(C.a11_chunk_t{})
	for i := 0; i < taken; i++ {
		backing[i].ptr = (*C.a11_chunk_t)(unsafe.Add(unsafe.Pointer(slab), uintptr(i)*stride))
		backing[i].slab = owner
		chunks[i] = &backing[i]
	}
	return chunks, bool(outEOF), outPending, st
}

func (n *AsyncNode) TryTakeBytes(maxChunks int) ([][]byte, bool, StatusData) {
	if maxChunks <= 0 {
		return nil, false, StatusData{Code: CodeOK}
	}
	if !n.lease.acquire() {
		return nil, false, closedStatus("async node")
	}
	defer n.lease.release()

	sc := takeBytesPool.Get().(*takeBytesScratch)
	if cap(sc.offs) < maxChunks {
		sc.offs = make([]uint64, maxChunks)
		sc.lens = make([]uint64, maxChunks)
	} else {
		sc.offs = sc.offs[:maxChunks]
		sc.lens = sc.lens[:maxChunks]
	}

	var flatPtr *C.uint8_t
	var flatLen C.size_t
	var outCount C.size_t
	var outEOF C.bool
	st := statusFromC(C.a11_go_node_try_take_bytes(
		n.ptr, C.size_t(maxChunks), &flatPtr, &flatLen,
		u64SlicePtr(sc.offs), u64SlicePtr(sc.lens), &outCount, &outEOF,
	))
	runtime.KeepAlive(sc)
	taken := int(outCount)
	if !st.IsOK() || taken == 0 {
		if flatPtr != nil {
			C.free(unsafe.Pointer(flatPtr))
		}
		if cap(sc.offs) <= 4096 {
			takeBytesPool.Put(sc)
		}
		return nil, bool(outEOF), st
	}

	var flatGo []byte
	if flatPtr != nil && flatLen > 0 {
		flatGo = make([]byte, int(flatLen))
		copy(flatGo, unsafe.Slice((*byte)(unsafe.Pointer(flatPtr)), int(flatLen)))
		C.free(unsafe.Pointer(flatPtr))
	}
	out := make([][]byte, taken)
	for i := 0; i < taken; i++ {
		off := int(sc.offs[i])
		ln := int(sc.lens[i])
		if ln == 0 {
			out[i] = []byte{}
		} else {
			out[i] = flatGo[off : off+ln : off+ln]
		}
	}
	if cap(sc.offs) <= 4096 {
		takeBytesPool.Put(sc)
	}
	return out, bool(outEOF), StatusData{Code: CodeOK}
}

func (n *AsyncNode) WaitForBufferToDrain() (*FutureUnit, StatusData) {
	if !n.lease.acquire() {
		return nil, closedStatus("async node")
	}
	defer n.lease.release()
	fut := allocFutureUnit()
	st := statusFromC(C.a11_async_node_wait_for_buffer_to_drain(n.ptr, fut))
	if !st.IsOK() {
		recycleFutureUnit(fut)
		return nil, st
	}
	return &FutureUnit{ptr: fut}, StatusData{Code: CodeOK}
}

func (n *AsyncNode) CancelReader() {
	if !n.lease.acquire() {
		return
	}
	defer n.lease.release()
	C.a11_async_node_cancel_reader(n.ptr)
}

func (n *AsyncNode) AbortWithStatus(s StatusData) {
	if !n.lease.acquire() {
		return
	}
	defer n.lease.release()
	cst := statusToC(s)
	defer C.a11_status_destroy(&cst)
	C.a11_async_node_abort_with_status(n.ptr, cst)
}

func (n *AsyncNode) CloseNode() {
	if !n.lease.acquire() {
		return
	}
	defer n.lease.release()
	C.a11_async_node_close(n.ptr)
}

func (n *AsyncNode) Close() {
	n.lease.closeWith(func() {
		if n.ptr != nil {
			C.a11_async_node_destroy(n.ptr)
			recycleAsyncNode(n.ptr)
			n.ptr = nil
		}
	})
}
