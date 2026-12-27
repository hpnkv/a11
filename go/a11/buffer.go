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

import "github.com/hpnkv/a11/go/internal/capi"

// Buffer owns an immutable native segmented byte buffer (absl::Cord).
type Buffer struct {
	raw capi.Buffer
}

// NewBuffer creates a Buffer copied from data.
func NewBuffer(data []byte) (*Buffer, error) {
	b := &Buffer{}
	if err := statusToErr(capi.InitBufferCopy(&b.raw, data)); err != nil {
		return nil, err
	}
	return b, nil
}

// Clone returns a shallow retained copy of the underlying native buffer.
func (b *Buffer) Clone() (*Buffer, error) {
	if b == nil {
		return nil, NewError(CodeFailedPrecondition, "buffer is closed")
	}
	out := &Buffer{}
	if err := statusToErr(b.raw.CloneInto(&out.raw)); err != nil {
		return nil, err
	}
	return out, nil
}

// Len returns the total byte length of the buffer.
func (b *Buffer) Len() int {
	if b == nil {
		return 0
	}
	return b.raw.Len()
}

// SegmentCount returns the number of non-empty contiguous Cord segments.
func (b *Buffer) SegmentCount() int {
	if b == nil {
		return 0
	}
	return b.raw.SegmentCount()
}

// Segments returns copies of the buffer's contiguous segments.
func (b *Buffer) Segments() ([][]byte, error) {
	if b == nil {
		return nil, NewError(CodeFailedPrecondition, "buffer is closed")
	}
	segs, st := b.raw.Segments()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return segs, nil
}

// Bytes copies the entire buffer into a contiguous Go byte slice.
func (b *Buffer) Bytes() ([]byte, error) {
	if b == nil {
		return nil, NewError(CodeFailedPrecondition, "buffer is closed")
	}
	out, st := b.raw.Bytes()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return out, nil
}

// CopyTo copies [offset, offset+len(dst)) into dst.
func (b *Buffer) CopyTo(offset int, dst []byte) error {
	if b == nil {
		return NewError(CodeFailedPrecondition, "buffer is closed")
	}
	return statusToErr(b.raw.CopyTo(offset, dst))
}

// Slice returns a sub-buffer for [offset, offset+length). Set detach to copy small
// slices out of a larger parent allocation.
func (b *Buffer) Slice(offset, length int, detach bool) (*Buffer, error) {
	if b == nil {
		return nil, NewError(CodeFailedPrecondition, "buffer is closed")
	}
	out := &Buffer{}
	if err := statusToErr(b.raw.SliceInto(offset, length, detach, &out.raw)); err != nil {
		return nil, err
	}
	return out, nil
}

// Close releases the native buffer handle. Close is idempotent.
func (b *Buffer) Close() error {
	if b != nil {
		b.raw.Close()
	}
	return nil
}

// BufferBuilder constructs a Buffer across native slabs without coalescing copies.
type BufferBuilder struct {
	raw capi.BufferBuilder
}

// NewBufferBuilder initializes a builder with the given slab size (0 uses the default).
func NewBufferBuilder(slabBytes int) (*BufferBuilder, error) {
	bb := &BufferBuilder{}
	if err := statusToErr(capi.InitBufferBuilder(&bb.raw, slabBytes)); err != nil {
		return nil, err
	}
	return bb, nil
}

// Append appends bytes to the builder.
func (bb *BufferBuilder) Append(data []byte) error {
	if bb == nil {
		return NewError(CodeFailedPrecondition, "buffer builder is closed")
	}
	return statusToErr(bb.raw.Append(data))
}

// AppendMany appends multiple byte slices in a single native crossing.
func (bb *BufferBuilder) AppendMany(slices ...[]byte) error {
	if bb == nil {
		return NewError(CodeFailedPrecondition, "buffer builder is closed")
	}
	return statusToErr(bb.raw.AppendMany(slices))
}

// AppendChunks appends len(lengths) contiguous slices from flatData into the
// builder in a single native crossing without intermediate copying.
func (bb *BufferBuilder) AppendChunks(flatData []byte, lengths []int32) error {
	if bb == nil {
		return NewError(CodeFailedPrecondition, "buffer builder is closed")
	}
	return statusToErr(bb.raw.AppendChunks(flatData, lengths))
}

// Write implements io.Writer by appending data to the builder.
func (bb *BufferBuilder) Write(data []byte) (int, error) {
	if err := bb.Append(data); err != nil {
		return 0, err
	}
	return len(data), nil
}

// AppendBuffer moves and consumes buf into the builder.
func (bb *BufferBuilder) AppendBuffer(buf *Buffer) error {
	if bb == nil {
		return NewError(CodeFailedPrecondition, "buffer builder is closed")
	}
	if buf == nil {
		return NewError(CodeInvalidArgument, "buffer is nil")
	}
	return statusToErr(bb.raw.AppendBuffer(&buf.raw))
}

// ReserveWrite reserves [minBytes, maxBytes] in a native slab and invokes fn with the
// writable slice for the duration of the call, advancing the builder by the bytes written.
// Callers must not retain dst after fn returns.
func (bb *BufferBuilder) ReserveWrite(minBytes, maxBytes int, fn func(dst []byte) (int, error)) (int, error) {
	if bb == nil {
		return 0, NewError(CodeFailedPrecondition, "buffer builder is closed")
	}
	written, userErr, st := bb.raw.ReserveWrite(minBytes, maxBytes, fn)
	if err := statusToErr(st); err != nil {
		return written, err
	}
	return written, userErr
}

// Commit finishes the builder and returns the resulting Buffer. The builder is consumed.
func (bb *BufferBuilder) Commit() (*Buffer, error) {
	if bb == nil {
		return nil, NewError(CodeFailedPrecondition, "buffer builder is closed")
	}
	out := &Buffer{}
	if err := statusToErr(bb.raw.CommitInto(&out.raw)); err != nil {
		return nil, err
	}
	return out, nil
}

// CommitSliceCopyTo commits the builder, copies [offset, offset+length) into dst, and
// destroys the resulting native buffer in a single cgo call. The builder is consumed.
func (bb *BufferBuilder) CommitSliceCopyTo(offset, length int, dst []byte) error {
	if bb == nil {
		return NewError(CodeFailedPrecondition, "buffer builder is closed")
	}
	return statusToErr(bb.raw.CommitSliceCopyTo(offset, length, dst))
}

// Close discards an uncommitted builder. Close is idempotent.
func (bb *BufferBuilder) Close() error {
	if bb != nil {
		bb.raw.Close()
	}
	return nil
}
