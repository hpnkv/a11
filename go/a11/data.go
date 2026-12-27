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

// Chunk owns a native A11 chunk with payload bytes, MIME type, and metadata attributes.
type Chunk struct {
	raw *capi.Chunk
}

// NewChunk creates a Chunk from payload bytes, MIME type, and optional attributes.
func NewChunk(data []byte, mimetype string, attrs map[string][]byte) (*Chunk, error) {
	raw, st := capi.NewChunk(data, mimetype, attrs)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Chunk{raw: raw}, nil
}

// Clone returns an owned copy of the chunk.
func (c *Chunk) Clone() (*Chunk, error) {
	if c == nil || c.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "chunk is closed")
	}
	raw, st := c.raw.Clone()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Chunk{raw: raw}, nil
}

// Data returns a copy of the chunk's payload bytes.
func (c *Chunk) Data() []byte {
	if c == nil || c.raw == nil {
		return nil
	}
	return c.raw.Data()
}

// DataLen returns the byte length of the chunk's payload without copying.
func (c *Chunk) DataLen() int {
	if c == nil || c.raw == nil {
		return 0
	}
	return c.raw.DataLen()
}

// CopyDataTo copies the chunk's payload directly into dst and returns the number of bytes copied.
func (c *Chunk) CopyDataTo(dst []byte) int {
	if c == nil || c.raw == nil {
		return 0
	}
	return c.raw.CopyDataTo(dst)
}

// Mimetype returns the chunk's media type metadata.
func (c *Chunk) Mimetype() string {
	if c == nil || c.raw == nil {
		return ""
	}
	return c.raw.Mimetype()
}

// AttributeCount returns the number of metadata attributes attached to the chunk.
func (c *Chunk) AttributeCount() int {
	if c == nil || c.raw == nil {
		return 0
	}
	return c.raw.AttributeCount()
}

// Attributes returns copies of all metadata attributes on the chunk.
func (c *Chunk) Attributes() map[string][]byte {
	if c == nil || c.raw == nil {
		return nil
	}
	return c.raw.Attributes()
}

// ToMsgpack encodes the chunk as MessagePack into a Buffer.
func (c *Chunk) ToMsgpack() (*Buffer, error) {
	if c == nil || c.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "chunk is closed")
	}
	out := &Buffer{}
	if err := statusToErr(c.raw.ToMsgpackInto(&out.raw)); err != nil {
		return nil, err
	}
	return out, nil
}

// ToMsgpackBytes encodes the chunk directly into a Go byte slice.
func (c *Chunk) ToMsgpackBytes() ([]byte, error) {
	if c == nil || c.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "chunk is closed")
	}
	b, st := c.raw.ToMsgpackBytes()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return b, nil
}

// ChunkFromMsgpack decodes a MessagePack-encoded chunk.
func ChunkFromMsgpack(data []byte) (*Chunk, error) {
	raw, st := capi.ChunkFromMsgpack(data)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Chunk{raw: raw}, nil
}

// StatusToChunk encodes a Status into A11's canonical application/x-a11-status chunk.
func StatusToChunk(s Status) (*Chunk, error) {
	raw, st := capi.StatusToChunk(statusToCAPI(s))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Chunk{raw: raw}, nil
}

// ToChunk encodes s into a canonical status chunk.
func (s Status) ToChunk() (*Chunk, error) {
	return StatusToChunk(s)
}

// IsStatus reports whether the chunk carries an encoded A11 status record.
func (c *Chunk) IsStatus() bool {
	if c == nil || c.raw == nil {
		return false
	}
	return c.raw.IsStatus()
}

// ToStatus decodes a status chunk. Outer decoding failures return a non-nil error;
// a decoded non-OK status is returned as the Status value with a nil error.
func (c *Chunk) ToStatus() (Status, error) {
	if c == nil || c.raw == nil {
		return Status{}, NewError(CodeFailedPrecondition, "chunk is closed")
	}
	decoded, outer := c.raw.ToStatus()
	if err := statusToErr(outer); err != nil {
		return Status{}, err
	}
	return statusFromCAPI(decoded), nil
}

// Close releases the native chunk handle. Close is idempotent.
func (c *Chunk) Close() error {
	if c != nil && c.raw != nil {
		c.raw.Close()
	}
	return nil
}

// CloseChunks releases a batch of chunks, using native batch destruction when applicable.
func CloseChunks(chunks []*Chunk) {
	if len(chunks) == 0 {
		return
	}
	var stack [64]*capi.Chunk
	var raws []*capi.Chunk
	if len(chunks) <= len(stack) {
		raws = stack[:len(chunks)]
	} else {
		raws = make([]*capi.Chunk, len(chunks))
	}
	for i, c := range chunks {
		if c != nil {
			raws[i] = c.raw
		}
	}
	capi.CloseChunks(raws)
}

// WireMessage owns a native A11 protocol envelope.
type WireMessage struct {
	raw *capi.WireMessage
}

// NewWireMessage creates an empty WireMessage.
func NewWireMessage() (*WireMessage, error) {
	raw, st := capi.NewWireMessage()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireMessage{raw: raw}, nil
}

// WireMessageFromMsgpack decodes a MessagePack-encoded WireMessage.
func WireMessageFromMsgpack(data []byte) (*WireMessage, error) {
	raw, st := capi.WireMessageFromMsgpack(data)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireMessage{raw: raw}, nil
}

// ToMsgpack encodes the WireMessage into a Buffer.
func (m *WireMessage) ToMsgpack() (*Buffer, error) {
	if m == nil || m.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "wire message is closed")
	}
	out := &Buffer{}
	if err := statusToErr(m.raw.ToMsgpackInto(&out.raw)); err != nil {
		return nil, err
	}
	return out, nil
}

// SetHeader sets a binary header entry on the WireMessage.
func (m *WireMessage) SetHeader(key string, value []byte) error {
	if m == nil || m.raw == nil {
		return NewError(CodeFailedPrecondition, "wire message is closed")
	}
	return statusToErr(m.raw.SetHeader(key, value))
}

// AddNodeFragment appends a NodeFragment carrying chunk at seq to the WireMessage.
func (m *WireMessage) AddNodeFragment(nodeID string, chunk *Chunk, seq int32, continued bool) error {
	if m == nil || m.raw == nil {
		return NewError(CodeFailedPrecondition, "wire message is closed")
	}
	if chunk == nil || chunk.raw == nil {
		return NewError(CodeInvalidArgument, "chunk is nil")
	}
	return statusToErr(m.raw.AddNodeFragment(nodeID, chunk.raw, seq, continued))
}

// HeaderCount returns the number of headers on the message.
func (m *WireMessage) HeaderCount() int {
	if m == nil || m.raw == nil {
		return 0
	}
	return m.raw.HeaderCount()
}

// FragmentCount returns the number of node fragments on the message.
func (m *WireMessage) FragmentCount() int {
	if m == nil || m.raw == nil {
		return 0
	}
	return m.raw.FragmentCount()
}

// ActionCount returns the number of action messages on the message.
func (m *WireMessage) ActionCount() int {
	if m == nil || m.raw == nil {
		return 0
	}
	return m.raw.ActionCount()
}

// Close releases the native wire message handle. Close is idempotent.
func (m *WireMessage) Close() error {
	if m != nil && m.raw != nil {
		m.raw.Close()
	}
	return nil
}
