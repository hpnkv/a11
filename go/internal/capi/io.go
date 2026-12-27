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
#cgo noescape a11_go_buffer_init_copy
#cgo nocallback a11_go_buffer_init_copy
#cgo noescape a11_buffer_clone
#cgo nocallback a11_buffer_clone
#cgo noescape a11_buffer_size
#cgo nocallback a11_buffer_size
#cgo noescape a11_buffer_copy_to
#cgo nocallback a11_buffer_copy_to
#cgo noescape a11_buffer_slice
#cgo nocallback a11_buffer_slice
#cgo noescape a11_buffer_destroy
#cgo nocallback a11_buffer_destroy
#cgo noescape a11_buffer_builder_init
#cgo nocallback a11_buffer_builder_init
#cgo noescape a11_go_buffer_builder_append
#cgo nocallback a11_go_buffer_builder_append
#cgo noescape a11_go_buffer_builder_append_flat
#cgo nocallback a11_go_buffer_builder_append_flat
#cgo noescape a11_buffer_builder_append_buffer
#cgo nocallback a11_buffer_builder_append_buffer
#cgo noescape a11_buffer_builder_reserve
#cgo nocallback a11_buffer_builder_reserve
#cgo noescape a11_buffer_builder_advance
#cgo nocallback a11_buffer_builder_advance
#cgo noescape a11_buffer_builder_commit
#cgo nocallback a11_buffer_builder_commit
#cgo noescape a11_go_buffer_builder_commit_slice_copy_to
#cgo nocallback a11_go_buffer_builder_commit_slice_copy_to
#cgo noescape a11_buffer_builder_destroy
#cgo nocallback a11_buffer_builder_destroy
#include <stdlib.h>
#include "bridge.h"
*/
import "C"

import (
	"runtime"
	"sync"
	"sync/atomic"
	"unsafe"
)

var (
	bufferSlotPool = sync.Pool{
		New: func() any {
			return (*C.a11_buffer_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_buffer_t{}))))
		},
	}
	builderSlotPool = sync.Pool{
		New: func() any {
			return (*C.a11_buffer_builder_t)(C.calloc(1, C.size_t(unsafe.Sizeof(C.a11_buffer_builder_t{}))))
		},
	}
)

// Buffer owns a pooled C-heap a11_buffer_t (absl::Cord).
type Buffer struct {
	closed atomic.Bool
	ptr    *C.a11_buffer_t
}

func allocBuffer() *C.a11_buffer_t {
	return bufferSlotPool.Get().(*C.a11_buffer_t)
}

func recycleBuffer(ptr *C.a11_buffer_t) {
	if ptr != nil {
		bufferSlotPool.Put(ptr)
	}
}

func allocBuilder() *C.a11_buffer_builder_t {
	return builderSlotPool.Get().(*C.a11_buffer_builder_t)
}

func recycleBuilder(ptr *C.a11_buffer_builder_t) {
	if ptr != nil {
		builderSlotPool.Put(ptr)
	}
}

func InitBufferCopy(out *Buffer, data []byte) StatusData {
	raw := allocBuffer()
	dp, dl := bytesPtr(data)
	st := statusFromC(C.a11_go_buffer_init_copy(dp, dl, raw))
	runtime.KeepAlive(data)
	if !st.IsOK() {
		recycleBuffer(raw)
		return st
	}
	out.ptr = raw
	out.closed.Store(false)
	return StatusData{Code: CodeOK}
}

func NewBufferCopy(data []byte) (*Buffer, StatusData) {
	b := &Buffer{}
	st := InitBufferCopy(b, data)
	if !st.IsOK() {
		return nil, st
	}
	return b, StatusData{Code: CodeOK}
}

func (b *Buffer) CloneInto(out *Buffer) StatusData {
	if b.closed.Load() || b.ptr == nil {
		return closedStatus("buffer")
	}
	raw := allocBuffer()
	st := statusFromC(C.a11_buffer_clone(b.ptr, raw))
	if !st.IsOK() {
		recycleBuffer(raw)
		return st
	}
	out.ptr = raw
	out.closed.Store(false)
	return StatusData{Code: CodeOK}
}

func (b *Buffer) Clone() (*Buffer, StatusData) {
	out := &Buffer{}
	if st := b.CloneInto(out); !st.IsOK() {
		return nil, st
	}
	return out, StatusData{Code: CodeOK}
}

func (b *Buffer) Len() int {
	if b.closed.Load() || b.ptr == nil {
		return 0
	}
	return int(C.a11_buffer_size(b.ptr))
}

func (b *Buffer) SegmentCount() int {
	if b.closed.Load() || b.ptr == nil {
		return 0
	}
	return int(C.a11_buffer_segment_count(b.ptr))
}

func (b *Buffer) Segments() ([][]byte, StatusData) {
	if b.closed.Load() || b.ptr == nil {
		return nil, closedStatus("buffer")
	}
	total := int(C.a11_buffer_segment_count(b.ptr))
	if total == 0 {
		return nil, StatusData{Code: CodeOK}
	}
	out := make([][]byte, 0, total)
	const batch = 32
	views := (*C.a11_bytes_view_t)(C.calloc(batch, C.size_t(unsafe.Sizeof(C.a11_bytes_view_t{}))))
	defer C.free(unsafe.Pointer(views))
	viewSlice := unsafe.Slice(views, batch)
	for start := 0; start < total; {
		got := int(C.a11_buffer_segments(b.ptr, C.size_t(start), views, batch))
		if got == 0 {
			break
		}
		for i := 0; i < got; i++ {
			v := viewSlice[i]
			seg := make([]byte, int(v.size))
			if v.size > 0 && v.data != nil {
				copy(seg, unsafe.Slice((*byte)(unsafe.Pointer(v.data)), int(v.size)))
			}
			out = append(out, seg)
		}
		start += got
	}
	return out, StatusData{Code: CodeOK}
}

func (b *Buffer) CopyTo(offset int, dst []byte) StatusData {
	if offset < 0 {
		return StatusData{Code: CodeOutOfRange, Message: "negative offset"}
	}
	if b.closed.Load() || b.ptr == nil {
		return closedStatus("buffer")
	}
	dp, dl := bytesPtr(dst)
	st := statusFromC(C.a11_buffer_copy_to(b.ptr, C.size_t(offset), dp, dl))
	runtime.KeepAlive(dst)
	return st
}

func (b *Buffer) Bytes() ([]byte, StatusData) {
	if b.closed.Load() || b.ptr == nil {
		return nil, closedStatus("buffer")
	}
	n := int(C.a11_buffer_size(b.ptr))
	if n == 0 {
		return []byte{}, StatusData{Code: CodeOK}
	}
	out := make([]byte, n)
	st := statusFromC(C.a11_buffer_copy_to(b.ptr, 0, (*C.uint8_t)(unsafe.Pointer(&out[0])), C.size_t(n)))
	runtime.KeepAlive(out)
	if !st.IsOK() {
		return nil, st
	}
	return out, StatusData{Code: CodeOK}
}

func (b *Buffer) SliceInto(offset, length int, detach bool, out *Buffer) StatusData {
	if offset < 0 || length < 0 {
		return StatusData{Code: CodeOutOfRange, Message: "negative slice bounds"}
	}
	if b.closed.Load() || b.ptr == nil {
		return closedStatus("buffer")
	}
	raw := allocBuffer()
	st := statusFromC(C.a11_buffer_slice(b.ptr, C.size_t(offset), C.size_t(length), C.bool(detach), raw))
	if !st.IsOK() {
		recycleBuffer(raw)
		return st
	}
	out.ptr = raw
	out.closed.Store(false)
	return StatusData{Code: CodeOK}
}

func (b *Buffer) Slice(offset, length int, detach bool) (*Buffer, StatusData) {
	out := &Buffer{}
	if st := b.SliceInto(offset, length, detach, out); !st.IsOK() {
		return nil, st
	}
	return out, StatusData{Code: CodeOK}
}

func (b *Buffer) Close() {
	if b.closed.Swap(true) {
		return
	}
	if b.ptr != nil {
		C.a11_buffer_destroy(b.ptr)
		recycleBuffer(b.ptr)
		b.ptr = nil
	}
}

// BufferBuilder owns a pooled C-heap a11_buffer_builder_t.
type BufferBuilder struct {
	closed atomic.Bool
	ptr    *C.a11_buffer_builder_t
}

func InitBufferBuilder(out *BufferBuilder, slabBytes int) StatusData {
	if slabBytes < 0 {
		slabBytes = 0
	}
	raw := allocBuilder()
	st := statusFromC(C.a11_buffer_builder_init(C.size_t(slabBytes), raw))
	if !st.IsOK() {
		recycleBuilder(raw)
		return st
	}
	out.ptr = raw
	out.closed.Store(false)
	return StatusData{Code: CodeOK}
}

func NewBufferBuilder(slabBytes int) (*BufferBuilder, StatusData) {
	bb := &BufferBuilder{}
	if st := InitBufferBuilder(bb, slabBytes); !st.IsOK() {
		return nil, st
	}
	return bb, StatusData{Code: CodeOK}
}

func (bb *BufferBuilder) Append(data []byte) StatusData {
	if bb.closed.Load() || bb.ptr == nil {
		return closedStatus("buffer builder")
	}
	dp, dl := bytesPtr(data)
	st := statusFromC(C.a11_go_buffer_builder_append(bb.ptr, dp, dl))
	runtime.KeepAlive(data)
	return st
}

func (bb *BufferBuilder) AppendChunks(flatData []byte, lengths []int32) StatusData {
	if len(lengths) == 0 {
		return StatusData{Code: CodeOK}
	}
	if bb.closed.Load() || bb.ptr == nil {
		return closedStatus("buffer builder")
	}
	dp, dl := bytesPtr(flatData)
	st := statusFromC(C.a11_go_buffer_builder_append_flat(
		bb.ptr, dp, dl, (*C.int32_t)(unsafe.Pointer(&lengths[0])), C.size_t(len(lengths)),
	))
	runtime.KeepAlive(flatData)
	runtime.KeepAlive(lengths)
	return st
}

func (bb *BufferBuilder) AppendMany(slices [][]byte) StatusData {
	if len(slices) == 0 {
		return StatusData{Code: CodeOK}
	}
	if len(slices) == 1 {
		return bb.Append(slices[0])
	}
	if bb.closed.Load() || bb.ptr == nil {
		return closedStatus("buffer builder")
	}

	// Fast path: when all non-empty slices lie contiguously within slices[0]'s
	// backing array, pass one flat view + lengths in a single cgo crossing.
	firstIdx := -1
	for i, s := range slices {
		if len(s) > 0 {
			firstIdx = i
			break
		}
	}
	if firstIdx < 0 {
		return StatusData{Code: CodeOK}
	}
	first := slices[firstIdx]
	base := unsafe.Pointer(&first[0])
	baseCap := cap(first)
	off := len(first)
	contiguous := true
	for i := firstIdx + 1; i < len(slices); i++ {
		ln := len(slices[i])
		if ln == 0 {
			continue
		}
		if off+ln > baseCap || unsafe.Pointer(&slices[i][0]) != unsafe.Add(base, off) {
			contiguous = false
			break
		}
		off += ln
	}
	if contiguous {
		var stackLens [64]int32
		var lens []int32
		if len(slices) <= len(stackLens) {
			lens = stackLens[:len(slices)]
		} else {
			lens = make([]int32, len(slices))
		}
		n := 0
		for i := firstIdx; i < len(slices); i++ {
			if len(slices[i]) > 0 {
				lens[n] = int32(len(slices[i]))
				n++
			}
		}
		st := statusFromC(C.a11_go_buffer_builder_append_flat(
			bb.ptr, (*C.uint8_t)(base), C.size_t(off),
			(*C.int32_t)(unsafe.Pointer(&lens[0])), C.size_t(n),
		))
		runtime.KeepAlive(first)
		runtime.KeepAlive(lens)
		return st
	}

	// General path: append large slices directly and pack small ones.
	const packThreshold = 512
	var sc *batchPackScratch
	for _, s := range slices {
		if len(s) == 0 {
			continue
		}
		if len(s) >= packThreshold {
			if sc != nil && len(sc.dataBuf) > 0 {
				st := statusFromC(C.a11_go_buffer_builder_append(
					bb.ptr, u8SlicePtr(sc.dataBuf), C.size_t(len(sc.dataBuf)),
				))
				sc.dataBuf = sc.dataBuf[:0]
				if !st.IsOK() {
					if cap(sc.dataBuf) <= 1<<20 && cap(sc.dataOffs) <= 4096 {
						batchPackPool.Put(sc)
					}
					return st
				}
			}
			dp, dl := bytesPtr(s)
			st := statusFromC(C.a11_go_buffer_builder_append(bb.ptr, dp, dl))
			runtime.KeepAlive(s)
			if !st.IsOK() {
				if sc != nil && cap(sc.dataBuf) <= 1<<20 && cap(sc.dataOffs) <= 4096 {
					batchPackPool.Put(sc)
				}
				return st
			}
			continue
		}
		if sc == nil {
			sc = batchPackPool.Get().(*batchPackScratch)
			sc.dataBuf = sc.dataBuf[:0]
		}
		sc.dataBuf = append(sc.dataBuf, s...)
	}
	var st StatusData
	if sc != nil {
		if len(sc.dataBuf) > 0 {
			st = statusFromC(C.a11_go_buffer_builder_append(
				bb.ptr, u8SlicePtr(sc.dataBuf), C.size_t(len(sc.dataBuf)),
			))
		}
		if cap(sc.dataBuf) <= 1<<20 && cap(sc.dataOffs) <= 4096 {
			batchPackPool.Put(sc)
		}
	}
	return st
}

func (bb *BufferBuilder) AppendBuffer(buf *Buffer) StatusData {
	if buf == nil {
		return StatusData{Code: CodeInvalidArgument, Message: "buffer is nil"}
	}
	if bb.closed.Load() || bb.ptr == nil {
		return closedStatus("buffer builder")
	}
	if buf.closed.Swap(true) || buf.ptr == nil {
		return closedStatus("buffer")
	}
	st := statusFromC(C.a11_buffer_builder_append_buffer(bb.ptr, buf.ptr))
	recycleBuffer(buf.ptr)
	buf.ptr = nil
	return st
}

func (bb *BufferBuilder) ReserveWrite(minBytes, maxBytes int, fn func(dst []byte) (int, error)) (int, error, StatusData) {
	if minBytes < 0 || maxBytes < 0 {
		return 0, nil, StatusData{Code: CodeInvalidArgument, Message: "negative reserve size"}
	}
	if bb.closed.Load() || bb.ptr == nil {
		return 0, nil, closedStatus("buffer builder")
	}
	var writable *C.uint8_t
	var capBytes C.size_t
	st := statusFromC(C.a11_buffer_builder_reserve(bb.ptr, C.size_t(minBytes), C.size_t(maxBytes), &writable, &capBytes))
	if !st.IsOK() {
		return 0, nil, st
	}
	var dst []byte
	if writable != nil && capBytes > 0 {
		dst = unsafe.Slice((*byte)(unsafe.Pointer(writable)), int(capBytes))
	}
	written, userErr := fn(dst)
	if written < 0 || written > int(capBytes) {
		return 0, userErr, StatusData{Code: CodeOutOfRange, Message: "written byte count exceeds reserved capacity"}
	}
	if written > 0 {
		adv := statusFromC(C.a11_buffer_builder_advance(bb.ptr, C.size_t(written)))
		if !adv.IsOK() {
			return 0, userErr, adv
		}
	}
	return written, userErr, StatusData{Code: CodeOK}
}

func (bb *BufferBuilder) CommitInto(out *Buffer) StatusData {
	if bb.closed.Swap(true) || bb.ptr == nil {
		return closedStatus("buffer builder")
	}
	raw := allocBuffer()
	st := statusFromC(C.a11_buffer_builder_commit(bb.ptr, raw))
	recycleBuilder(bb.ptr)
	bb.ptr = nil
	if !st.IsOK() {
		recycleBuffer(raw)
		return st
	}
	out.ptr = raw
	out.closed.Store(false)
	return StatusData{Code: CodeOK}
}

func (bb *BufferBuilder) Commit() (*Buffer, StatusData) {
	out := &Buffer{}
	if st := bb.CommitInto(out); !st.IsOK() {
		return nil, st
	}
	return out, StatusData{Code: CodeOK}
}

func (bb *BufferBuilder) CommitSliceCopyTo(offset, length int, dst []byte) StatusData {
	if offset < 0 || length < 0 {
		return StatusData{Code: CodeOutOfRange, Message: "negative slice bounds"}
	}
	if bb.closed.Swap(true) || bb.ptr == nil {
		return closedStatus("buffer builder")
	}
	dp, dl := bytesPtr(dst)
	st := statusFromC(C.a11_go_buffer_builder_commit_slice_copy_to(bb.ptr, C.size_t(offset), C.size_t(length), dp, dl))
	runtime.KeepAlive(dst)
	recycleBuilder(bb.ptr)
	bb.ptr = nil
	return st
}

func (bb *BufferBuilder) Close() {
	if bb.closed.Swap(true) {
		return
	}
	if bb.ptr != nil {
		C.a11_buffer_builder_destroy(bb.ptr)
		recycleBuilder(bb.ptr)
		bb.ptr = nil
	}
}
