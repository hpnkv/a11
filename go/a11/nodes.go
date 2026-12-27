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

import (
	"context"
	"iter"
	"sync"

	"github.com/hpnkv/a11/go/internal/capi"
)

// SQLiteChunkStoreFactory opens per-node SQLite chunk stores backed by one database file.
type SQLiteChunkStoreFactory struct {
	raw *capi.SQLiteChunkStoreFactory
}

// NewSQLiteChunkStoreFactory opens or creates a SQLite store at dbPath.
func NewSQLiteChunkStoreFactory(dbPath string) (*SQLiteChunkStoreFactory, error) {
	raw, st := capi.NewSQLiteChunkStoreFactory(dbPath)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &SQLiteChunkStoreFactory{raw: raw}, nil
}

// Close releases the factory handle. Close is idempotent.
func (f *SQLiteChunkStoreFactory) Close() error {
	if f != nil && f.raw != nil {
		f.raw.Close()
	}
	return nil
}

// RedisClient owns a native Redis client connection.
type RedisClient struct {
	raw *capi.RedisClient
}

// ConnectRedis connects to a Redis server specified by url.
func ConnectRedis(url string) (*RedisClient, error) {
	raw, st := capi.ConnectRedis(url)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &RedisClient{raw: raw}, nil
}

// Close closes the connection and releases the native client handle. Close is idempotent.
func (r *RedisClient) Close() error {
	if r == nil || r.raw == nil {
		return nil
	}
	return statusToErr(r.raw.Close())
}

// NodeMap maps node IDs to AsyncNode instances backed by a chunk store factory.
type NodeMap struct {
	raw *capi.NodeMap
}

// NewNodeMap creates an in-memory NodeMap.
func NewNodeMap() (*NodeMap, error) {
	raw, st := capi.NewNodeMap()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &NodeMap{raw: raw}, nil
}

// NewSQLiteNodeMap creates a NodeMap backed by factory.
func NewSQLiteNodeMap(factory *SQLiteChunkStoreFactory) (*NodeMap, error) {
	if factory == nil {
		return nil, NewError(CodeInvalidArgument, "sqlite factory is nil")
	}
	raw, st := capi.NewSQLiteNodeMap(factory.raw)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &NodeMap{raw: raw}, nil
}

// NewRedisNodeMap creates a NodeMap backed by client with an optional key prefix.
func NewRedisNodeMap(client *RedisClient, keyPrefix string) (*NodeMap, error) {
	if client == nil {
		return nil, NewError(CodeInvalidArgument, "redis client is nil")
	}
	raw, st := capi.NewRedisNodeMap(client.raw, keyPrefix)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &NodeMap{raw: raw}, nil
}

// Get returns the AsyncNode for nodeID, creating it if absent.
func (m *NodeMap) Get(nodeID string) (*AsyncNode, error) {
	if m == nil || m.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "node map is closed")
	}
	raw, st := m.raw.Get(nodeID)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &AsyncNode{raw: raw}, nil
}

// GetIfExists returns the AsyncNode for nodeID when present.
func (m *NodeMap) GetIfExists(nodeID string) (*AsyncNode, bool, error) {
	if m == nil || m.raw == nil {
		return nil, false, NewError(CodeFailedPrecondition, "node map is closed")
	}
	raw, found, st := m.raw.GetIfExists(nodeID)
	if err := statusToErr(st); err != nil {
		return nil, false, err
	}
	if !found {
		return nil, false, nil
	}
	return &AsyncNode{raw: raw}, true, nil
}

// Contains reports whether nodeID is present in the map.
func (m *NodeMap) Contains(nodeID string) bool {
	if m == nil || m.raw == nil {
		return false
	}
	return m.raw.Contains(nodeID)
}

// Len returns the number of nodes in the map.
func (m *NodeMap) Len() int {
	if m == nil || m.raw == nil {
		return 0
	}
	return m.raw.Len()
}

// Close releases the NodeMap handle. Close is idempotent.
func (m *NodeMap) Close() error {
	if m != nil && m.raw != nil {
		m.raw.Close()
	}
	return nil
}

// PutBytesItem describes one payload in a batched AsyncNode write.
type PutBytesItem = capi.PutBytesItem

type finalizeConfig struct {
	wait        bool
	closeWriter bool
}

// FinalizeOption configures AsyncNode.Finalize.
type FinalizeOption func(*finalizeConfig)

// WithFinalizeWait controls whether Finalize waits for store confirmation.
func WithFinalizeWait(wait bool) FinalizeOption {
	return func(c *finalizeConfig) { c.wait = wait }
}

// WithFinalizeCloseWriter controls whether Finalize closes the node writer.
func WithFinalizeCloseWriter(closeWriter bool) FinalizeOption {
	return func(c *finalizeConfig) { c.closeWriter = closeWriter }
}

// AsyncNode is a bidirectional streaming channel of ordered Chunks.
type AsyncNode struct {
	raw *capi.AsyncNode

	readMu      sync.Mutex
	pendingRead *capi.FutureOptChunk
}

// ID returns the node's identifier.
func (n *AsyncNode) ID() (string, error) {
	if n == nil || n.raw == nil {
		return "", NewError(CodeFailedPrecondition, "async node is closed")
	}
	id, st := n.raw.ID()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return id, nil
}

func optFinal(final []bool) bool {
	return len(final) > 0 && final[0]
}

// Put writes chunk to the node and awaits admission. Pass true for final to mark end of stream.
func (n *AsyncNode) Put(ctx context.Context, chunk *Chunk, final ...bool) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	if chunk == nil || chunk.raw == nil {
		return NewError(CodeInvalidArgument, "chunk is nil")
	}
	fut, st := n.raw.PutChunkTry(ctx, chunk.raw, optFinal(final))
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// PutMove moves chunk's payload into the node without copying chunk bytes.
func (n *AsyncNode) PutMove(ctx context.Context, chunk *Chunk, final ...bool) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	if chunk == nil || chunk.raw == nil {
		return NewError(CodeInvalidArgument, "chunk is nil")
	}
	fut, st := n.raw.PutChunkMoveTry(ctx, chunk.raw, optFinal(final))
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// PutBuffer writes buf with mimetype to the node.
func (n *AsyncNode) PutBuffer(ctx context.Context, buf *Buffer, mimetype string, final ...bool) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	if buf == nil {
		return NewError(CodeInvalidArgument, "buffer is nil")
	}
	fut, st := n.raw.PutBufferTry(ctx, &buf.raw, mimetype, optFinal(final))
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// PutBytes writes raw bytes with mimetype to the node.
func (n *AsyncNode) PutBytes(ctx context.Context, data []byte, mimetype string, final ...bool) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	fut, st := n.raw.PutBytesTry(ctx, data, mimetype, optFinal(final))
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// PutBytesBatch submits items in bulk across minimal C crossings, awaiting any backpressure.
func (n *AsyncNode) PutBytesBatch(ctx context.Context, items []PutBytesItem) (int, error) {
	if n == nil || n.raw == nil {
		return 0, NewError(CodeFailedPrecondition, "async node is closed")
	}
	if len(items) == 0 {
		return 0, nil
	}
	totalSubmitted := 0
	for totalSubmitted < len(items) {
		submitted, pending, st := n.raw.PutBytesBatch(ctx, items[totalSubmitted:])
		totalSubmitted += submitted
		if err := statusToErr(st); err != nil {
			if pending != nil {
				pending.Close()
			}
			return totalSubmitted, err
		}
		if pending != nil {
			waitSt := pending.Await(ctx)
			pending.Close()
			if err := statusToErr(waitSt); err != nil {
				return totalSubmitted, err
			}
		}
		if submitted == 0 {
			break
		}
	}
	return totalSubmitted, nil
}

// PutBytesBatchFlat submits chunks laid out contiguously in flatData according to lengths
// with a shared mimetype, without packing or allocating intermediate slices in Go.
// When finalChunk is true, the last chunk marks end of stream.
func (n *AsyncNode) PutBytesBatchFlat(ctx context.Context, flatData []byte, lengths []int32, mimetype string, finalChunk bool) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	if len(lengths) == 0 {
		return nil
	}
	idx := 0
	byteOff := 0
	for idx < len(lengths) {
		sub, bytesSub, pending, st := n.raw.PutBytesBatchFlat(ctx, flatData[byteOff:], lengths[idx:], mimetype, finalChunk)
		idx += sub
		byteOff += bytesSub
		if err := statusToErr(st); err != nil {
			if pending != nil {
				pending.Close()
			}
			return err
		}
		if pending != nil {
			waitSt := pending.Await(ctx)
			pending.Close()
			if err := statusToErr(waitSt); err != nil {
				return err
			}
		}
		if sub == 0 {
			break
		}
	}
	return nil
}

// TryTakeBytesInto removes up to min(maxChunks, len(lengthsDst)) already-ready chunks,
// copies their payloads contiguously into dst, records each chunk length in lengthsDst,
// and destroys the native chunks in a single cgo call with zero Go allocations.
func (n *AsyncNode) TryTakeBytesInto(maxChunks int, dst []byte, lengthsDst []int32) (int, int, error) {
	if n == nil || n.raw == nil {
		return 0, 0, NewError(CodeFailedPrecondition, "async node is closed")
	}
	count, totalBytes, _, st := n.raw.TryTakeBytesInto(maxChunks, dst, lengthsDst)
	if err := statusToErr(st); err != nil {
		return count, totalBytes, err
	}
	return count, totalBytes, nil
}

// Next reads the next chunk from the node. It returns (nil, false, nil) at end of stream.
// If ctx is cancelled before the native read completes, the in-flight read is retained on
// the node so a subsequent Next call does not skip an item.
func (n *AsyncNode) Next(ctx context.Context) (*Chunk, bool, error) {
	if n == nil || n.raw == nil {
		return nil, false, NewError(CodeFailedPrecondition, "async node is closed")
	}
	n.readMu.Lock()
	fut := n.pendingRead
	if fut == nil {
		rawChunk, hasVal, pending, st := n.raw.NextChunkTry(ctx, -1)
		if pending == nil {
			n.readMu.Unlock()
			if err := statusToErr(st); err != nil {
				return nil, false, err
			}
			if !hasVal {
				return nil, false, nil
			}
			return &Chunk{raw: rawChunk}, true, nil
		}
		fut = pending
		n.pendingRead = fut
	}
	n.readMu.Unlock()

	rawChunk, hasVal, st, completed := fut.AwaitAndClose(ctx)
	if !completed {
		return nil, false, statusToErr(st)
	}

	n.readMu.Lock()
	if n.pendingRead == fut {
		n.pendingRead = nil
	}
	n.readMu.Unlock()

	if err := statusToErr(st); err != nil {
		return nil, false, err
	}
	if !hasVal {
		return nil, false, nil
	}
	return &Chunk{raw: rawChunk}, true, nil
}

// PutMoveBatch moves chunks into the node in minimal native crossings,
// awaiting any backpressure. When finalChunk is true, the last chunk marks
// end of stream.
func (n *AsyncNode) PutMoveBatch(ctx context.Context, chunks []*Chunk, finalChunk bool) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	if len(chunks) == 0 {
		return nil
	}
	var stack [64]*capi.Chunk
	var raws []*capi.Chunk
	if len(chunks) <= len(stack) {
		raws = stack[:len(chunks)]
	} else {
		raws = make([]*capi.Chunk, len(chunks))
	}
	for i, c := range chunks {
		if c == nil || c.raw == nil {
			return NewError(CodeInvalidArgument, "chunk is nil")
		}
		raws[i] = c.raw
	}
	idx := 0
	for idx < len(raws) {
		sub, pending, st := n.raw.PutChunksMoveTry(ctx, raws[idx:], finalChunk)
		idx += sub
		if err := statusToErr(st); err != nil {
			if pending != nil {
				pending.Close()
			}
			return err
		}
		if pending != nil {
			waitSt := pending.Await(ctx)
			pending.Close()
			if err := statusToErr(waitSt); err != nil {
				return err
			}
		}
		if sub == 0 {
			break
		}
	}
	return nil
}

// NextBatch reads up to maxChunks ready chunks in one native crossing, waiting
// when empty for at least one chunk or EOF. Process any returned chunks before
// checking eof, and release them with Close or CloseChunks.
func (n *AsyncNode) NextBatch(ctx context.Context, maxChunks int) ([]*Chunk, bool, error) {
	if n == nil || n.raw == nil {
		return nil, false, NewError(CodeFailedPrecondition, "async node is closed")
	}
	if maxChunks <= 0 {
		return nil, false, nil
	}
	n.readMu.Lock()
	raws, eof, pending, st := n.raw.NextChunksTry(ctx, maxChunks, -1, n.pendingRead)
	n.pendingRead = pending
	if len(raws) > 0 || eof || pending == nil || !st.IsOK() {
		n.readMu.Unlock()
		if err := statusToErr(st); err != nil {
			capi.CloseChunks(raws)
			return nil, eof, err
		}
		if len(raws) == 0 {
			return nil, eof, nil
		}
		backing := make([]Chunk, len(raws))
		out := make([]*Chunk, len(raws))
		for i, r := range raws {
			backing[i].raw = r
			out[i] = &backing[i]
		}
		return out, eof, nil
	}
	fut := pending
	n.readMu.Unlock()

	rawChunk, hasVal, st, completed := fut.AwaitAndClose(ctx)
	if !completed {
		return nil, false, statusToErr(st)
	}
	n.readMu.Lock()
	if n.pendingRead == fut {
		n.pendingRead = nil
	}
	n.readMu.Unlock()

	if err := statusToErr(st); err != nil {
		return nil, false, err
	}
	if !hasVal {
		return nil, true, nil
	}
	return []*Chunk{{raw: rawChunk}}, false, nil
}

// NextBytesInto reads up to min(maxChunks, len(lengthsDst)) chunks directly
// into dst and lengthsDst without allocating per-chunk Go handles, waiting
// when empty. Process the count returned chunks before checking eof.
func (n *AsyncNode) NextBytesInto(ctx context.Context, maxChunks int, dst []byte, lengthsDst []int32) (int, int, bool, error) {
	if n == nil || n.raw == nil {
		return 0, 0, false, NewError(CodeFailedPrecondition, "async node is closed")
	}
	if maxChunks <= 0 || len(lengthsDst) == 0 {
		return 0, 0, false, nil
	}
	n.readMu.Lock()
	count, totalBytes, eof, pending, st := n.raw.NextBytesIntoTry(ctx, maxChunks, -1, dst, lengthsDst, n.pendingRead)
	n.pendingRead = pending
	if count > 0 || eof || pending == nil || !st.IsOK() {
		n.readMu.Unlock()
		if err := statusToErr(st); err != nil {
			return count, totalBytes, eof, err
		}
		return count, totalBytes, eof, nil
	}
	fut := pending
	n.readMu.Unlock()

	rawChunk, hasVal, st, completed := fut.AwaitAndClose(ctx)
	if !completed {
		return 0, 0, false, statusToErr(st)
	}
	n.readMu.Lock()
	if n.pendingRead == fut {
		n.pendingRead = nil
	}
	n.readMu.Unlock()

	if err := statusToErr(st); err != nil {
		return 0, 0, false, err
	}
	if !hasVal {
		return 0, 0, true, nil
	}
	ln := rawChunk.DataLen()
	if ln > len(dst) {
		rawChunk.Close()
		return 0, 0, false, NewError(CodeOutOfRange, "destination buffer too small")
	}
	if ln > 0 {
		rawChunk.CopyDataTo(dst[:ln])
	}
	rawChunk.Close()
	lengthsDst[0] = int32(ln)
	return 1, ln, false, nil
}

// Chunks returns a Go range iterator over chunks from the node until EOF, error, or
// early loop exit. Callers own each non-nil yielded *Chunk and must call Close on it.
func (n *AsyncNode) Chunks(ctx context.Context) iter.Seq2[*Chunk, error] {
	return func(yield func(*Chunk, error) bool) {
		for {
			chunk, ok, err := n.Next(ctx)
			if err != nil {
				yield(nil, err)
				return
			}
			if !ok {
				return
			}
			if !yield(chunk, nil) {
				return
			}
		}
	}
}

// TryTake removes up to maxChunks already-ready chunks in one native call without blocking.
// The returned bool reports whether end of stream was reached.
func (n *AsyncNode) TryTake(maxChunks int) ([]*Chunk, bool, error) {
	if n == nil || n.raw == nil {
		return nil, false, NewError(CodeFailedPrecondition, "async node is closed")
	}
	if maxChunks <= 0 {
		return nil, false, nil
	}
	raws, eof, _, st := n.raw.TryTakeChunks(maxChunks, 0, false)
	if err := statusToErr(st); err != nil {
		capi.CloseChunks(raws)
		return nil, eof, err
	}
	if len(raws) == 0 {
		return nil, eof, nil
	}
	backing := make([]Chunk, len(raws))
	out := make([]*Chunk, len(raws))
	for i, r := range raws {
		backing[i].raw = r
		out[i] = &backing[i]
	}
	return out, eof, nil
}

// TryTakeBytes removes up to maxChunks already-ready chunks and returns their payload
// byte slices directly in one native crossing without allocating per-chunk handles.
func (n *AsyncNode) TryTakeBytes(maxChunks int) ([][]byte, bool, error) {
	if n == nil || n.raw == nil {
		return nil, false, NewError(CodeFailedPrecondition, "async node is closed")
	}
	if maxChunks <= 0 {
		return nil, false, nil
	}
	payloads, eof, st := n.raw.TryTakeBytes(maxChunks)
	if err := statusToErr(st); err != nil {
		return nil, eof, err
	}
	return payloads, eof, nil
}

// Finalize writes the end-of-stream marker. By default it waits and closes the writer.
func (n *AsyncNode) Finalize(ctx context.Context, opts ...FinalizeOption) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	cfg := finalizeConfig{wait: true, closeWriter: true}
	for _, opt := range opts {
		if opt != nil {
			opt(&cfg)
		}
	}
	fut, st := n.raw.FinalizeTry(ctx, cfg.wait, cfg.closeWriter)
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// WaitForDrain waits until all buffered writes on the node have drained.
func (n *AsyncNode) WaitForDrain(ctx context.Context) error {
	if n == nil || n.raw == nil {
		return NewError(CodeFailedPrecondition, "async node is closed")
	}
	fut, st := n.raw.WaitForBufferToDrain()
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// CancelReader cancels the active reader on the node, causing blocked reads to return ABORTED.
func (n *AsyncNode) CancelReader() {
	if n == nil || n.raw == nil {
		return
	}
	n.raw.CancelReader()
}

// Abort aborts the node with the given status.
func (n *AsyncNode) Abort(status Status) {
	if n == nil || n.raw == nil {
		return
	}
	n.raw.AbortWithStatus(statusToCAPI(status))
}

// CloseNode closes the underlying native node streams.
func (n *AsyncNode) CloseNode() {
	if n == nil || n.raw == nil {
		return
	}
	n.raw.CloseNode()
}

// Close releases this Go handle and any retained pending read future. Close is idempotent.
func (n *AsyncNode) Close() error {
	if n == nil || n.raw == nil {
		return nil
	}
	n.readMu.Lock()
	pending := n.pendingRead
	n.pendingRead = nil
	n.readMu.Unlock()
	if pending != nil {
		pending.Close()
	}
	n.raw.Close()
	return nil
}
