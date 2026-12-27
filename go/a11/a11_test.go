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

package a11_test

import (
	"bytes"
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/hpnkv/a11/go/a11"
)

func mustCounters(t testing.TB) a11.HandleStats {
	t.Helper()
	stats, err := a11.HandleCounters()
	if err != nil {
		t.Fatalf("HandleCounters failed: %v", err)
	}
	return stats
}

func assertNoLeaks(t *testing.T, before a11.HandleStats) {
	t.Helper()
	// Allow brief settle for async C++ session/stream teardowns when needed.
	deadline := time.Now().Add(2 * time.Second)
	for {
		after := mustCounters(t)
		if after.Total() == before.Total() {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("handle leak detected: before=%+v (total=%d) after=%+v (total=%d)",
				before, before.Total(), after, after.Total())
		}
		time.Sleep(5 * time.Millisecond)
	}
}

func registerEcho(t *testing.T, reg *a11.ActionRegistry) {
	t.Helper()
	schema := a11.NewActionSchema("echo", "Go streaming echo").
		AddInput("in", "text", true, false).
		AddOutput("out", "text", true, false)
	err := reg.Register(schema, func(ctx context.Context, act *a11.Action) error {
		in, err := act.Input("in")
		if err != nil {
			return err
		}
		defer in.Close()
		out, err := act.Output("out")
		if err != nil {
			return err
		}
		defer out.Close()

		for {
			chunk, ok, err := in.Next(ctx)
			if err != nil {
				return err
			}
			if !ok {
				return out.Finalize(ctx)
			}
			putErr := out.PutMove(ctx, chunk)
			chunk.Close()
			if putErr != nil {
				return putErr
			}
		}
	})
	if err != nil {
		t.Fatalf("Register echo failed: %v", err)
	}
}

func runRemoteEchoRoundTrip(t *testing.T, reg *a11.ActionRegistry, clientStream *a11.WireStream, payloads []string) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()

	cliMap, err := a11.NewNodeMap()
	if err != nil {
		t.Fatalf("NewNodeMap: %v", err)
	}
	defer cliMap.Close()

	sess, err := a11.NewSession(cliMap, nil, map[string][]byte{"x-client": []byte("go")})
	if err != nil {
		t.Fatalf("NewSession: %v", err)
	}
	defer sess.Close()

	if id, err := sess.ID(); err != nil || id == "" {
		t.Fatalf("Session.ID: id=%q err=%v", id, err)
	}
	if err := sess.AddStream(ctx, clientStream, false); err != nil {
		t.Fatalf("Session.AddStream: %v", err)
	}

	act, err := reg.MakeAction("echo", "", a11.WithNodeMap(cliMap), a11.WithWireStream(clientStream), a11.WithSession(sess))
	if err != nil {
		t.Fatalf("MakeAction: %v", err)
	}
	defer act.Close()

	if name, err := act.Name(); err != nil || name != "echo" {
		t.Fatalf("Action.Name: got %q err=%v", name, err)
	}
	if id, err := act.ID(); err != nil || id == "" {
		t.Fatalf("Action.ID: got %q err=%v", id, err)
	}

	inNode, err := act.Input("in")
	if err != nil {
		t.Fatalf("Input: %v", err)
	}
	defer inNode.Close()
	outNode, err := act.Output("out")
	if err != nil {
		t.Fatalf("Output: %v", err)
	}
	defer outNode.Close()

	for _, p := range payloads {
		if err := inNode.PutBytes(ctx, []byte(p), a11.MediaTypeText); err != nil {
			t.Fatalf("PutBytes(%q): %v", p, err)
		}
	}
	if err := inNode.Finalize(ctx, a11.WithFinalizeWait(false), a11.WithFinalizeCloseWriter(true)); err != nil {
		t.Fatalf("Finalize in: %v", err)
	}

	if err := act.Call(ctx); err != nil {
		t.Fatalf("Action.Call: %v", err)
	}
	dispStatus, err := act.WaitForDispatch(ctx)
	if err != nil {
		t.Fatalf("WaitForDispatch outer error: %v", err)
	}
	if !dispStatus.IsOK() {
		t.Fatalf("WaitForDispatch status not OK: %v", dispStatus)
	}

	var received []string
	for {
		c, ok, err := outNode.Next(ctx)
		if err != nil {
			t.Fatalf("outNode.Next: %v", err)
		}
		if !ok {
			break
		}
		received = append(received, string(c.Data()))
		c.Close()
	}
	if len(received) != len(payloads) {
		t.Fatalf("expected %d echoed payloads, got %d (%v)", len(payloads), len(received), received)
	}
	for i := range payloads {
		if received[i] != payloads[i] {
			t.Fatalf("payload[%d]: want %q got %q", i, payloads[i], received[i])
		}
	}

	if err := act.Wait(ctx); err != nil {
		t.Fatalf("Action.Wait: %v", err)
	}
	if err := act.WaitForCleanup(ctx); err != nil {
		t.Fatalf("Action.WaitForCleanup: %v", err)
	}
	if err := sess.HalfClose(); err != nil {
		t.Fatalf("Session.HalfClose: %v", err)
	}
	if err := sess.Done(ctx); err != nil {
		t.Fatalf("Session.Done: %v", err)
	}
}

func TestABIAndDiagnostics(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	info, err := a11.QueryAbiInfo()
	if err != nil {
		t.Fatalf("QueryAbiInfo: %v", err)
	}
	if info.Major != 2 || info.Minor < 2 {
		t.Fatalf("expected ABI >= 2.2, got %d.%d", info.Major, info.Minor)
	}
	if !info.HasFeature(a11.FeatureFoundations | a11.FeatureRuntime) {
		t.Fatalf("expected foundations and runtime features, got 0x%x", uint64(info.Features))
	}
	if info.PageSize < 4096 || info.PointerSize != 8 {
		t.Fatalf("unexpected page=%d ptr=%d", info.PageSize, info.PointerSize)
	}
	if a11.OnFiber() {
		t.Fatalf("Go test goroutine must not run on an A11 fiber")
	}
	report, err := a11.FiberReport()
	if err != nil {
		t.Fatalf("FiberReport: %v", err)
	}
	if report == "" {
		t.Fatalf("expected non-empty fiber report")
	}
	a11.SetFiberWatchdog(0)
	t.Logf("ABI %d.%d version=%s os=%s arch=%s features=0x%x",
		info.Major, info.Minor, info.Version, info.TargetOS, info.TargetArch, uint64(info.Features))
}

func TestStatusAndPayloads(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ok := a11.RoundTripStatus(a11.NewStatus(a11.CodeOK, "ignored"))
	if !ok.IsOK() || ok.Err() != nil {
		t.Fatalf("expected OK status, got %+v", ok)
	}

	orig := a11.NewStatus(
		a11.CodePermissionDenied,
		"access denied",
		a11.StatusPayload{TypeURL: "type.a11.test/detail", Data: []byte("secret-bytes")},
	)
	got := a11.RoundTripStatus(orig)
	if got.Code != a11.CodePermissionDenied || got.Message != "access denied" {
		t.Fatalf("status mismatch: %+v", got)
	}
	if len(got.Payloads) != 1 || got.Payloads[0].TypeURL != "type.a11.test/detail" || !bytes.Equal(got.Payloads[0].Data, []byte("secret-bytes")) {
		t.Fatalf("payload mismatch: %+v", got.Payloads)
	}

	err := got.Err()
	if !errors.Is(err, a11.ErrPermissionDenied) {
		t.Fatalf("errors.Is(err, ErrPermissionDenied) = false")
	}
	var a11Err *a11.Error
	if !errors.As(err, &a11Err) || a11Err.Code != a11.CodePermissionDenied {
		t.Fatalf("errors.As failed: %v", a11Err)
	}
	cancelErr := a11.NewError(a11.CodeCancelled, "cancelled")
	if !errors.Is(cancelErr, context.Canceled) {
		t.Fatalf("CodeCancelled must match context.Canceled")
	}
	dlErr := a11.NewError(a11.CodeDeadlineExceeded, "timed out")
	if !errors.Is(dlErr, context.DeadlineExceeded) {
		t.Fatalf("CodeDeadlineExceeded must match context.DeadlineExceeded")
	}
}

func TestSerialTagsParity(t *testing.T) {
	raw, err := os.ReadFile(filepath.Join("..", "..", "testdata", "serial_tags.json"))
	if err != nil {
		t.Fatalf("read serial_tags.json: %v", err)
	}
	var doc struct {
		MediaTypes map[string]string `json:"media_types"`
		Core       map[string]string `json:"core"`
		SDK        map[string]string `json:"sdk"`
		Audio      map[string]string `json:"audio"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil {
		t.Fatalf("unmarshal serial_tags.json: %v", err)
	}
	compare := func(section string, want, got map[string]string) {
		t.Helper()
		if len(want) != len(got) {
			t.Fatalf("%s count mismatch: want %d got %d", section, len(want), len(got))
		}
		for k, v := range want {
			if got[k] != v {
				t.Fatalf("%s[%q]: want %q got %q", section, k, v, got[k])
			}
		}
	}
	compare("media_types", doc.MediaTypes, a11.SerialTags.MediaTypes)
	compare("core", doc.Core, a11.SerialTags.Core)
	compare("sdk", doc.SDK, a11.SerialTags.SDK)
	compare("audio", doc.Audio, a11.SerialTags.Audio)
}

func TestStatusChunkVectorParity(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	raw, err := os.ReadFile(filepath.Join("..", "..", "testdata", "status_chunk.json"))
	if err != nil {
		t.Fatalf("read status_chunk.json: %v", err)
	}
	var doc struct {
		Mimetype       string `json:"mimetype"`
		CloseAttribute string `json:"close_attribute"`
		Cases          []struct {
			Name    string            `json:"name"`
			Code    int32             `json:"code"`
			Message string            `json:"message"`
			Details []json.RawMessage `json:"details"`
			Base64  string            `json:"base64"`
		} `json:"cases"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil {
		t.Fatalf("unmarshal status_chunk.json: %v", err)
	}
	if a11.StatusChunkMimetype != doc.Mimetype {
		t.Fatalf("mimetype: want %q got %q", doc.Mimetype, a11.StatusChunkMimetype)
	}
	if a11.StatusChunkCloseAttribute != doc.CloseAttribute {
		t.Fatalf("close_attribute: want %q got %q", doc.CloseAttribute, a11.StatusChunkCloseAttribute)
	}

	for _, tc := range doc.Cases {
		t.Run(tc.Name, func(t *testing.T) {
			var payloads []a11.StatusPayload
			if len(tc.Details) > 0 {
				detailsJSON, err := json.Marshal(tc.Details)
				if err != nil {
					t.Fatalf("marshal details: %v", err)
				}
				payloads = append(payloads, a11.StatusPayload{
					TypeURL: a11.StatusDetailsPayloadURL,
					Data:    detailsJSON,
				})
			}
			st := a11.NewStatus(a11.StatusCode(tc.Code), tc.Message, payloads...)
			chunk, err := a11.StatusToChunk(st)
			if err != nil {
				t.Fatalf("StatusToChunk: %v", err)
			}
			defer chunk.Close()

			if !chunk.IsStatus() {
				t.Fatalf("expected IsStatus() == true")
			}
			if chunk.Mimetype() != doc.Mimetype {
				t.Fatalf("chunk mimetype: want %q got %q", doc.Mimetype, chunk.Mimetype())
			}
			wantBytes, err := base64.StdEncoding.DecodeString(tc.Base64)
			if err != nil {
				t.Fatalf("decode base64: %v", err)
			}
			gotBytes := chunk.Data()
			if !bytes.Equal(gotBytes, wantBytes) {
				t.Fatalf("payload bytes mismatch:\nwant=%x (%s)\ngot =%x (%s)",
					wantBytes, tc.Base64, gotBytes, base64.StdEncoding.EncodeToString(gotBytes))
			}

			decoded, err := chunk.ToStatus()
			if err != nil {
				t.Fatalf("ToStatus: %v", err)
			}
			if decoded.Code != a11.StatusCode(tc.Code) || decoded.Message != tc.Message {
				t.Fatalf("decoded status mismatch: want (%d, %q), got (%d, %q)",
					tc.Code, tc.Message, decoded.Code, decoded.Message)
			}
			if len(tc.Details) > 0 {
				if len(decoded.Payloads) == 0 || decoded.Payloads[0].TypeURL != a11.StatusDetailsPayloadURL {
					t.Fatalf("expected structured details payload, got %+v", decoded.Payloads)
				}
			}
		})
	}
}

func TestBufferAndChunkCodecs(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	bb, err := a11.NewBufferBuilder(32)
	if err != nil {
		t.Fatalf("NewBufferBuilder: %v", err)
	}
	defer bb.Close()

	if _, err := bb.Write([]byte("hello ")); err != nil {
		t.Fatalf("Write: %v", err)
	}
	n, err := bb.ReserveWrite(5, 16, func(dst []byte) (int, error) {
		return copy(dst, "world"), nil
	})
	if err != nil || n != 5 {
		t.Fatalf("ReserveWrite: n=%d err=%v", n, err)
	}
	extra, err := a11.NewBuffer([]byte("!"))
	if err != nil {
		t.Fatalf("NewBuffer: %v", err)
	}
	if err := bb.AppendBuffer(extra); err != nil {
		t.Fatalf("AppendBuffer: %v", err)
	}
	buf, err := bb.Commit()
	if err != nil {
		t.Fatalf("Commit: %v", err)
	}
	defer buf.Close()

	if buf.Len() != 12 {
		t.Fatalf("Len: want 12 got %d", buf.Len())
	}
	all, err := buf.Bytes()
	if err != nil || string(all) != "hello world!" {
		t.Fatalf("Bytes: %q err=%v", string(all), err)
	}
	segs, err := buf.Segments()
	if err != nil || len(segs) != buf.SegmentCount() {
		t.Fatalf("Segments: len=%d count=%d err=%v", len(segs), buf.SegmentCount(), err)
	}
	if !bytes.Equal(bytes.Join(segs, nil), []byte("hello world!")) {
		t.Fatalf("joined segments mismatch")
	}

	slice, err := buf.Slice(6, 5, true)
	if err != nil {
		t.Fatalf("Slice: %v", err)
	}
	defer slice.Close()
	sb, err := slice.Bytes()
	if err != nil || string(sb) != "world" {
		t.Fatalf("slice bytes: %q err=%v", string(sb), err)
	}

	cloned, err := slice.Clone()
	if err != nil {
		t.Fatalf("Clone: %v", err)
	}
	defer cloned.Close()
	dst := make([]byte, 5)
	if err := cloned.CopyTo(0, dst); err != nil || string(dst) != "world" {
		t.Fatalf("CopyTo: %q err=%v", string(dst), err)
	}

	// Chunk + attributes + msgpack round-trip.
	ch, err := a11.NewChunk([]byte("payload"), a11.MediaTypeText, map[string][]byte{"k": []byte("v")})
	if err != nil {
		t.Fatalf("NewChunk: %v", err)
	}
	defer ch.Close()
	if ch.AttributeCount() != 1 || string(ch.Attributes()["k"]) != "v" {
		t.Fatalf("attributes mismatch: %+v", ch.Attributes())
	}
	mpBytes, err := ch.ToMsgpackBytes()
	if err != nil {
		t.Fatalf("ToMsgpackBytes: %v", err)
	}
	ch2, err := a11.ChunkFromMsgpack(mpBytes)
	if err != nil {
		t.Fatalf("ChunkFromMsgpack: %v", err)
	}
	defer ch2.Close()
	if string(ch2.Data()) != "payload" || ch2.Mimetype() != a11.MediaTypeText || string(ch2.Attributes()["k"]) != "v" {
		t.Fatalf("chunk msgpack round-trip mismatch")
	}

	// WireMessage headers + msgpack round-trip.
	wm, err := a11.NewWireMessage()
	if err != nil {
		t.Fatalf("NewWireMessage: %v", err)
	}
	defer wm.Close()
	if err := wm.SetHeader("trace", []byte("abc")); err != nil {
		t.Fatalf("SetHeader: %v", err)
	}
	if wm.HeaderCount() != 1 {
		t.Fatalf("HeaderCount: want 1 got %d", wm.HeaderCount())
	}
	wmBuf, err := wm.ToMsgpack()
	if err != nil {
		t.Fatalf("WireMessage.ToMsgpack: %v", err)
	}
	defer wmBuf.Close()
	wmBytes, _ := wmBuf.Bytes()
	wm2, err := a11.WireMessageFromMsgpack(wmBytes)
	if err != nil {
		t.Fatalf("WireMessageFromMsgpack: %v", err)
	}
	defer wm2.Close()
	if wm2.HeaderCount() != 1 || wm2.FragmentCount() != 0 || wm2.ActionCount() != 0 {
		t.Fatalf("decoded WireMessage counts mismatch")
	}
}

func TestCancellationAndSleep(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	root, err := a11.NewCancellationSource()
	if err != nil {
		t.Fatalf("NewCancellationSource: %v", err)
	}
	defer root.Close()
	child, err := a11.NewLinkedCancellationSource(root)
	if err != nil {
		t.Fatalf("NewLinkedCancellationSource: %v", err)
	}
	defer child.Close()

	done := make(chan error, 1)
	go func() {
		done <- a11.SleepWithSource(context.Background(), 10*time.Second, child)
	}()
	time.Sleep(15 * time.Millisecond)
	root.Cancel(a11.CodeCancelled, "parent stopped")
	if !child.IsCancelled() {
		t.Fatalf("linked child should be cancelled")
	}
	if err := <-done; !errors.Is(err, a11.ErrCancelled) {
		t.Fatalf("expected ErrCancelled, got %v", err)
	}

	// Sleep cancelled by Go context.
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	defer cancel()
	start := time.Now()
	err = a11.Sleep(ctx, 5*time.Second)
	if !errors.Is(err, context.DeadlineExceeded) && !errors.Is(err, a11.ErrCancelled) {
		t.Fatalf("expected cancel/deadline error, got %v", err)
	}
	if time.Since(start) > time.Second {
		t.Fatalf("Sleep did not cancel promptly: %v", time.Since(start))
	}
}

func TestBlockingPoolAndStrand(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	pool, err := a11.NewBlockingPool(2, 16)
	if err != nil {
		t.Fatalf("NewBlockingPool: %v", err)
	}
	defer pool.Close()
	if pool.Concurrency() != 2 {
		t.Fatalf("Concurrency: want 2 got %d", pool.Concurrency())
	}
	var hits atomic.Int32
	if err := pool.Execute(func() error {
		hits.Add(1)
		return nil
	}); err != nil {
		t.Fatalf("Execute: %v", err)
	}
	for i := 0; i < 4; i++ {
		if err := pool.TryPost(func() { hits.Add(1) }); err != nil {
			t.Fatalf("TryPost: %v", err)
		}
	}
	pool.WaitIdle()
	if hits.Load() != 5 {
		t.Fatalf("BlockingPool hits: want 5 got %d", hits.Load())
	}

	// Strand FIFO ordering.
	strand, err := a11.NewStrand(8)
	if err != nil {
		t.Fatalf("NewStrand: %v", err)
	}
	defer strand.Close()

	const count = 20
	var mu sync.Mutex
	order := make([]int, 0, count)
	futs := make([]*a11.Future[struct{}], 0, count)
	for i := 0; i < count; i++ {
		idx := i
		f, err := strand.PostAsync(func() error {
			mu.Lock()
			order = append(order, idx)
			mu.Unlock()
			return nil
		})
		if err != nil {
			t.Fatalf("PostAsync(%d): %v", idx, err)
		}
		futs = append(futs, f)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	for _, f := range futs {
		if _, err := f.Await(ctx); err != nil {
			t.Fatalf("strand future Await: %v", err)
		}
		f.Close()
	}
	if err := strand.Drain(ctx); err != nil {
		t.Fatalf("Strand.Drain: %v", err)
	}
	if len(order) != count {
		t.Fatalf("expected %d items, got %d", count, len(order))
	}
	for i, v := range order {
		if v != i {
			t.Fatalf("FIFO violated at index %d: got %d (order=%v)", i, v, order)
		}
	}
	strand.CloseWithReason(a11.NewStatus(a11.CodeCancelled, "done"))
	if !strand.IsClosed() {
		t.Fatalf("expected strand.IsClosed() == true")
	}
}

func TestSQLitePersistenceAndReopen(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	dbPath := filepath.Join(t.TempDir(), "a11_go_test.sqlite")
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	// Write phase.
	func() {
		factory, err := a11.NewSQLiteChunkStoreFactory(dbPath)
		if err != nil {
			t.Fatalf("NewSQLiteChunkStoreFactory: %v", err)
		}
		defer factory.Close()

		nm, err := a11.NewSQLiteNodeMap(factory)
		if err != nil {
			t.Fatalf("NewSQLiteNodeMap: %v", err)
		}
		defer nm.Close()

		node, err := nm.Get("persisted-stream")
		if err != nil {
			t.Fatalf("NodeMap.Get: %v", err)
		}
		defer node.Close()

		for i := 0; i < 3; i++ {
			if err := node.PutBytes(ctx, []byte(fmt.Sprintf("item-%d", i)), a11.MediaTypeText); err != nil {
				t.Fatalf("PutBytes(%d): %v", i, err)
			}
		}
		if err := node.Finalize(ctx); err != nil {
			t.Fatalf("Finalize: %v", err)
		}
		if err := node.WaitForDrain(ctx); err != nil {
			t.Fatalf("WaitForDrain: %v", err)
		}
	}()

	// Reopen phase.
	factory, err := a11.NewSQLiteChunkStoreFactory(dbPath)
	if err != nil {
		t.Fatalf("reopen factory: %v", err)
	}
	defer factory.Close()

	nm, err := a11.NewSQLiteNodeMap(factory)
	if err != nil {
		t.Fatalf("reopen node map: %v", err)
	}
	defer nm.Close()

	node, err := nm.Get("persisted-stream")
	if err != nil {
		t.Fatalf("reopen Get: %v", err)
	}
	defer node.Close()

	var got []string
	for {
		c, ok, err := node.Next(ctx)
		if err != nil {
			t.Fatalf("Next: %v", err)
		}
		if !ok {
			break
		}
		got = append(got, string(c.Data()))
		c.Close()
	}
	want := []string{"item-0", "item-1", "item-2"}
	if strings.Join(got, ",") != strings.Join(want, ",") {
		t.Fatalf("reopened items: want %v got %v", want, got)
	}
}

func TestBatchPutAndTryTake(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	nm, err := a11.NewNodeMap()
	if err != nil {
		t.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	node, err := nm.Get("batch-node")
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	defer node.Close()

	const n = 64
	items := make([]a11.PutBytesItem, n)
	for i := 0; i < n; i++ {
		items[i] = a11.PutBytesItem{
			Data:     []byte("0123456789abcdef"),
			Mimetype: a11.MediaTypeBytes,
			Final:    i == n-1,
		}
	}

	ctx := context.Background()
	t0 := time.Now()
	submitted, err := node.PutBytesBatch(ctx, items)
	if err != nil || submitted != n {
		t.Fatalf("PutBytesBatch: submitted=%d err=%v", submitted, err)
	}
	taken, _, err := node.TryTake(n)
	if err != nil || len(taken) != n {
		t.Fatalf("TryTake: len=%d err=%v", len(taken), err)
	}
	elapsed := time.Since(t0)
	t.Logf("Batch %d put+take: %v (%.1f ns/chunk)", n, elapsed, float64(elapsed.Nanoseconds())/float64(n))

	if string(taken[0].Data()) != "0123456789abcdef" || string(taken[n-1].Data()) != "0123456789abcdef" {
		t.Fatalf("batch chunk payload mismatch")
	}
	a11.CloseChunks(taken)
}

func TestEchoLocalInProcessWebSocketHttpSseWebRTC(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	reg, err := a11.NewActionRegistry()
	if err != nil {
		t.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()
	registerEcho(t, reg)
	if !reg.IsRegistered("echo") {
		t.Fatalf("echo must be registered")
	}

	// 1) Local action Run.
	t.Run("local", func(t *testing.T) {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		nm, err := a11.NewNodeMap()
		if err != nil {
			t.Fatalf("NewNodeMap: %v", err)
		}
		defer nm.Close()

		act, err := reg.MakeAction("echo", "", a11.WithNodeMap(nm))
		if err != nil {
			t.Fatalf("MakeAction: %v", err)
		}
		defer act.Close()
		if err := act.Run(ctx); err != nil {
			t.Fatalf("Run: %v", err)
		}
		in, _ := act.Input("in")
		defer in.Close()
		out, _ := act.Output("out")
		defer out.Close()

		if err := in.PutBytes(ctx, []byte("local-1"), a11.MediaTypeText); err != nil {
			t.Fatalf("PutBytes: %v", err)
		}
		if err := in.Finalize(ctx); err != nil {
			t.Fatalf("Finalize: %v", err)
		}
		c, ok, err := out.Next(ctx)
		if err != nil || !ok || string(c.Data()) != "local-1" {
			t.Fatalf("Next: ok=%v err=%v", ok, err)
		}
		c.Close()
		if _, ok, err := out.Next(ctx); err != nil || ok {
			t.Fatalf("expected EOF: ok=%v err=%v", ok, err)
		}
		if err := act.Wait(ctx); err != nil {
			t.Fatalf("Wait: %v", err)
		}
		if err := act.WaitForCleanup(ctx); err != nil {
			t.Fatalf("WaitForCleanup: %v", err)
		}
	})

	// 2) In-process WireStream pair (+ Service.ServeAsync + Describe).
	t.Run("in_process", func(t *testing.T) {
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()

		svc, err := a11.NewService(reg, nil, true)
		if err != nil {
			t.Fatalf("NewService: %v", err)
		}
		defer svc.Close()

		desc, err := svc.Describe("echo", "")
		if err != nil || !strings.Contains(desc, "echo") {
			t.Fatalf("Describe: %q err=%v", desc, err)
		}

		srvStream, cliStream, err := a11.NewInProcessWireStreamPair()
		if err != nil {
			t.Fatalf("NewInProcessWireStreamPair: %v", err)
		}
		defer srvStream.Close()
		defer cliStream.Close()

		serveFut, err := svc.ServeAsync(srvStream, true)
		if err != nil {
			t.Fatalf("ServeAsync: %v", err)
		}
		defer serveFut.Close()

		runRemoteEchoRoundTrip(t, reg, cliStream, []string{"inproc-1", "inproc-2"})
		if _, err := serveFut.Await(ctx); err != nil {
			t.Fatalf("ServeAsync Await: %v", err)
		}
	})

	// 3) SessionWithRecv receive + half-close EOF over in-process pair.
	t.Run("session_with_recv", func(t *testing.T) {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()

		aStream, bStream, err := a11.NewInProcessWireStreamPair()
		if err != nil {
			t.Fatalf("NewInProcessWireStreamPair: %v", err)
		}
		defer aStream.Close()
		defer bStream.Close()

		cliMap, err := a11.NewNodeMap()
		if err != nil {
			t.Fatalf("NewNodeMap: %v", err)
		}
		defer cliMap.Close()

		client, err := a11.NewSession(cliMap, nil, nil)
		if err != nil {
			t.Fatalf("NewSession: %v", err)
		}
		defer client.Close()

		peer, err := a11.NewSessionWithRecv(nil, nil)
		if err != nil {
			t.Fatalf("NewSessionWithRecv: %v", err)
		}
		defer peer.Close()

		if err := client.AddStream(ctx, aStream, false); err != nil {
			t.Fatalf("client.AddStream: %v", err)
		}
		if err := peer.AddStream(ctx, bStream, true); err != nil {
			t.Fatalf("peer.AddStream: %v", err)
		}

		act, err := reg.MakeAction("echo", "recv-test", a11.WithNodeMap(cliMap), a11.WithWireStream(aStream), a11.WithSession(client))
		if err != nil {
			t.Fatalf("MakeAction: %v", err)
		}
		defer act.Close()
		if err := act.Call(ctx); err != nil {
			t.Fatalf("act.Call: %v", err)
		}

		got, ok, err := peer.Recv(ctx)
		if err != nil || !ok {
			t.Fatalf("peer.Recv: ok=%v err=%v", ok, err)
		}
		if got.ActionCount() != 1 {
			t.Fatalf("expected 1 action in received WireMessage, got %d", got.ActionCount())
		}
		got.Close()

		// Round-trip Send on SessionWithRecv with an empty WireMessage.
		reply, err := a11.NewWireMessage()
		if err != nil {
			t.Fatalf("NewWireMessage: %v", err)
		}
		defer reply.Close()
		if err := reply.SetHeader("ack", []byte("1")); err != nil {
			t.Fatalf("SetHeader: %v", err)
		}
		if err := peer.Send(reply); err != nil {
			t.Fatalf("peer.Send: %v", err)
		}

		if err := client.Abort(a11.NewStatus(a11.CodeCancelled, "done")); err != nil {
			t.Fatalf("client.Abort: %v", err)
		}
		_ = peer.HalfClose()
		_ = client.Done(ctx)
		_ = peer.Done(ctx)
	})

	// 4) WebSocket server + client.
	t.Run("websocket", func(t *testing.T) {
		svc, err := a11.NewService(reg, nil, true)
		if err != nil {
			t.Fatalf("NewService: %v", err)
		}
		defer svc.Close()

		srv, err := a11.NewWebSocketServer(svc, "127.0.0.1", 0, "", "")
		if err != nil {
			t.Fatalf("NewWebSocketServer: %v", err)
		}
		defer srv.Close()

		url := fmt.Sprintf("ws://127.0.0.1:%d/a11", srv.Port())
		cli, err := a11.DialWebSocket(url, a11.WithVerifyPeer(false))
		if err != nil {
			t.Fatalf("DialWebSocket: %v", err)
		}
		defer cli.Close()

		runRemoteEchoRoundTrip(t, reg, cli, []string{"ws-alpha", "ws-beta"})
		if err := srv.Stop(); err != nil {
			t.Fatalf("WebSocketServer.Stop: %v", err)
		}
	})

	// 5) HTTP/SSE server + client.
	t.Run("http_sse", func(t *testing.T) {
		svc, err := a11.NewService(reg, nil, true)
		if err != nil {
			t.Fatalf("NewService: %v", err)
		}
		defer svc.Close()

		srv, err := a11.NewHttpSseServer(svc, "127.0.0.1", 0, "", "")
		if err != nil {
			t.Fatalf("NewHttpSseServer: %v", err)
		}
		defer srv.Close()

		url := fmt.Sprintf("http://127.0.0.1:%d/a11", srv.Port())
		cli, err := a11.DialHttpSse(url, false, a11.WithVerifyPeer(false))
		if err != nil {
			t.Fatalf("DialHttpSse: %v", err)
		}
		defer cli.Close()

		runRemoteEchoRoundTrip(t, reg, cli, []string{"sse-1", "sse-2"})
		if err := srv.Stop(); err != nil {
			t.Fatalf("HttpSseServer.Stop: %v", err)
		}
	})

	// 6) WebRTC server + client over in-process SignallingService.
	t.Run("webrtc", func(t *testing.T) {
		info, err := a11.QueryAbiInfo()
		if err != nil || !info.HasFeature(a11.FeatureWebRTC) {
			t.Skip("WebRTC not enabled in build")
		}
		svc, err := a11.NewService(reg, nil, true)
		if err != nil {
			t.Fatalf("NewService: %v", err)
		}
		defer svc.Close()

		sig, err := a11.NewSignallingService()
		if err != nil {
			t.Fatalf("NewSignallingService: %v", err)
		}
		defer sig.Close()

		rtcSrv, err := a11.NewWebRtcServer("go-srv", sig, svc)
		if err != nil {
			t.Fatalf("NewWebRtcServer: %v", err)
		}
		defer rtcSrv.Close()

		rtcCli, err := a11.DialWebRTC("go-cli", "go-srv", sig)
		if err != nil {
			t.Fatalf("DialWebRTC: %v", err)
		}
		defer rtcCli.Close()

		runRemoteEchoRoundTrip(t, reg, rtcCli, []string{"webrtc-hello"})
		if err := rtcSrv.Stop(); err != nil {
			t.Fatalf("WebRtcServer.Stop: %v", err)
		}
	})
}

func TestHandlerPanicAndGoexitRecovery(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	reg, err := a11.NewActionRegistry()
	if err != nil {
		t.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()

	if err := reg.Register(a11.NewActionSchema("panicker", "panics"), func(ctx context.Context, act *a11.Action) error {
		panic("boom from Go handler")
	}); err != nil {
		t.Fatalf("Register panicker: %v", err)
	}
	if err := reg.Register(a11.NewActionSchema("goexiter", "calls Goexit"), func(ctx context.Context, act *a11.Action) error {
		runtime.Goexit()
		return nil
	}); err != nil {
		t.Fatalf("Register goexiter: %v", err)
	}

	nm, err := a11.NewNodeMap()
	if err != nil {
		t.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	for _, name := range []string{"panicker", "goexiter"} {
		act, err := reg.MakeAction(name, "", a11.WithNodeMap(nm))
		if err != nil {
			t.Fatalf("MakeAction(%s): %v", name, err)
		}
		if err := act.Run(ctx); err != nil {
			t.Fatalf("Run(%s): %v", name, err)
		}
		err = act.Wait(ctx)
		if !errors.Is(err, a11.ErrInternal) {
			t.Fatalf("%s: expected ErrInternal, got %v", name, err)
		}
		if err := act.WaitForCleanup(ctx); err != nil {
			t.Fatalf("WaitForCleanup(%s): %v", name, err)
		}
		act.Close()
	}
}

func TestFlowServiceAndInterpreter(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	resp, err := a11.FlowServiceHandle(`{"method":"check","source":"flow {}\n"}`)
	if err != nil {
		t.Fatalf("FlowServiceHandle: %v", err)
	}
	if !strings.Contains(resp, "diagnostics") {
		t.Fatalf("unexpected flow service response: %s", resp)
	}

	reg, err := a11.NewActionRegistry()
	if err != nil {
		t.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()
	if err := reg.RegisterFlowActions(t.TempDir(), false); err != nil {
		t.Fatalf("RegisterFlowActions: %v", err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	exitCode, err := a11.FlowRun(ctx, "flow {}\n", &a11.FlowRunOptions{
		SourceName: "go_test.flow",
		Registry:   reg,
	})
	if err != nil {
		t.Fatalf("FlowRun: %v", err)
	}
	if exitCode != 0 {
		t.Fatalf("FlowRun exitCode: want 0 got %d", exitCode)
	}
}

func TestObsAudioAndSearchSDK(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	if err := a11.ObsConfigure("a11-go-test", a11.ObsExporterInMemory, "", nil, true); err != nil {
		t.Fatalf("ObsConfigure: %v", err)
	}
	defer a11.ObsShutdown()
	if !a11.ObsIsConfigured() {
		t.Fatalf("expected ObsIsConfigured() == true")
	}
	a11.ObsClearRecordedSpans()
	if got := a11.ObsRecordedSpanCount(); got < 0 {
		t.Fatalf("unexpected negative span count: %d", got)
	}

	reg, err := a11.NewActionRegistry()
	if err != nil {
		t.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()

	info, err := a11.QueryAbiInfo()
	if err != nil {
		t.Fatalf("QueryAbiInfo: %v", err)
	}
	if info.HasFeature(a11.FeatureAudio) {
		if err := reg.RegisterAudioActions(); err != nil {
			t.Fatalf("RegisterAudioActions: %v", err)
		}
		devs, err := a11.AudioListInputDevices()
		if err != nil {
			t.Fatalf("AudioListInputDevices: %v", err)
		}
		t.Logf("Audio input devices: %d", len(devs))
	}
	if info.HasFeature(a11.FeatureSearchActions) {
		if err := reg.RegisterSearchActions(t.TempDir()); err != nil {
			t.Fatalf("RegisterSearchActions: %v", err)
		}
	}
}

func BenchmarkBatchPutTake64(b *testing.B) {
	nm, err := a11.NewNodeMap()
	if err != nil {
		b.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	node, err := nm.Get("bench")
	if err != nil {
		b.Fatalf("Get: %v", err)
	}
	defer node.Close()

	const batchSize = 64
	items := make([]a11.PutBytesItem, batchSize)
	payload := []byte("0123456789abcdef")
	for i := 0; i < batchSize; i++ {
		items[i] = a11.PutBytesItem{Data: payload, Mimetype: a11.MediaTypeBytes}
	}

	ctx := context.Background()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		submitted, err := node.PutBytesBatch(ctx, items)
		if err != nil || submitted != batchSize {
			b.Fatalf("PutBytesBatch: %d %v", submitted, err)
		}
		taken, _, err := node.TryTake(batchSize)
		if err != nil || len(taken) != batchSize {
			b.Fatalf("TryTake: %d %v", len(taken), err)
		}
		a11.CloseChunks(taken)
	}
	b.StopTimer()
	b.ReportMetric(float64(b.Elapsed().Nanoseconds())/float64(b.N*batchSize), "ns/chunk")
}

func TestTaskGroup(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	// RunToCompletion: Spawn + Track + Seal + Drain.
	tg, err := a11.NewTaskGroup(a11.TaskGroupRunToCompletion)
	if err != nil {
		t.Fatalf("NewTaskGroup: %v", err)
	}
	defer tg.Close()

	var ran atomic.Int32
	f1, err := tg.Spawn(func() error {
		ran.Add(1)
		return nil
	})
	if err != nil {
		t.Fatalf("Spawn 1: %v", err)
	}
	defer f1.Close()

	f2, err := tg.Spawn(func() error {
		ran.Add(1)
		return nil
	})
	if err != nil {
		t.Fatalf("Spawn 2: %v", err)
	}
	defer f2.Close()

	// Track an external unit future from a Strand.
	strand, err := a11.NewStrand(4)
	if err != nil {
		t.Fatalf("NewStrand: %v", err)
	}
	defer strand.Close()
	extFut, err := strand.PostAsync(func() error {
		ran.Add(1)
		return nil
	})
	if err != nil {
		t.Fatalf("PostAsync: %v", err)
	}
	defer extFut.Close()
	if err := tg.Track(extFut); err != nil {
		t.Fatalf("Track: %v", err)
	}

	tg.Seal()
	if err := tg.Drain(ctx); err != nil {
		t.Fatalf("Drain: %v", err)
	}
	if tg.ActiveCount() != 0 || ran.Load() != 3 {
		t.Fatalf("active=%d ran=%d", tg.ActiveCount(), ran.Load())
	}

	// FailFast + CancelAll.
	ff, err := a11.NewTaskGroup(a11.TaskGroupFailFast)
	if err != nil {
		t.Fatalf("NewTaskGroup fail-fast: %v", err)
	}
	defer ff.Close()

	ffFut, err := ff.Spawn(func() error {
		return a11.NewError(a11.CodeFailedPrecondition, "boom")
	})
	if err != nil {
		t.Fatalf("Spawn fail-fast: %v", err)
	}
	defer ffFut.Close()

	ff.CancelAll()
	ff.Seal()
	if err := ff.Drain(ctx); err == nil {
		t.Fatalf("expected non-nil error from failing TaskGroup")
	}
}

func TestSemaphoreAndPermits(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	sem, err := a11.NewSemaphore(3)
	if err != nil {
		t.Fatalf("NewSemaphore: %v", err)
	}
	defer sem.Close()

	if sem.Capacity() != 3 || sem.Available() != 3 {
		t.Fatalf("cap=%d avail=%d", sem.Capacity(), sem.Available())
	}

	p1, ok := sem.TryAcquire(2)
	if !ok || !p1.Held() || p1.Count() != 2 || sem.Available() != 1 {
		t.Fatalf("TryAcquire(2) failed: ok=%v avail=%d", ok, sem.Available())
	}
	if pFail, ok := sem.TryAcquire(2); ok || pFail != nil {
		t.Fatalf("TryAcquire(2) should fail with 1 available")
	}

	// Pending async Acquire(2) unblocks when p1 releases.
	gotPermit := make(chan *a11.SemaphorePermit, 1)
	gotErr := make(chan error, 1)
	go func() {
		p, err := sem.Acquire(ctx, 2)
		if err != nil {
			gotErr <- err
			return
		}
		gotPermit <- p
	}()

	time.Sleep(15 * time.Millisecond)
	p1.Release()
	if p1.Held() {
		t.Fatalf("p1 should no longer be held after Release")
	}
	p1.Close()

	select {
	case err := <-gotErr:
		t.Fatalf("Acquire(2): %v", err)
	case p2 := <-gotPermit:
		if !p2.Held() || p2.Count() != 2 || sem.Available() != 1 {
			t.Fatalf("p2 state mismatch: held=%v count=%d avail=%d", p2.Held(), p2.Count(), sem.Available())
		}
		// Cancelled Acquire while saturated must not steal or leak capacity.
		shortCtx, shortCancel := context.WithTimeout(ctx, 20*time.Millisecond)
		if _, err := sem.Acquire(shortCtx, 2); !errors.Is(err, context.DeadlineExceeded) && !errors.Is(err, a11.ErrCancelled) {
			shortCancel()
			p2.Close()
			t.Fatalf("expected deadline/cancel on saturated Acquire, got %v", err)
		}
		shortCancel()
		p2.Close()
	case <-ctx.Done():
		t.Fatalf("timed out waiting for Acquire(2)")
	}

	if sem.Available() != 3 {
		t.Fatalf("expected full capacity 3 restored, got %d", sem.Available())
	}
}

func TestNotification(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	n, err := a11.NewNotification()
	if err != nil {
		t.Fatalf("NewNotification: %v", err)
	}
	defer n.Close()

	if n.HasBeenNotified() {
		t.Fatalf("fresh notification must not be notified")
	}

	shortCtx, shortCancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	err = n.Wait(shortCtx)
	shortCancel()
	if !errors.Is(err, context.DeadlineExceeded) && !errors.Is(err, a11.ErrCancelled) {
		t.Fatalf("expected deadline/cancel on unnotified Wait, got %v", err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	var wg sync.WaitGroup
	errs := make(chan error, 2)
	for i := 0; i < 2; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			errs <- n.Wait(ctx)
		}()
	}
	time.Sleep(15 * time.Millisecond)
	if !n.Notify() {
		t.Fatalf("first Notify() must return true")
	}
	if n.Notify() {
		t.Fatalf("second Notify() must return false")
	}
	if !n.HasBeenNotified() {
		t.Fatalf("HasBeenNotified() must be true")
	}
	wg.Wait()
	close(errs)
	for e := range errs {
		if e != nil {
			t.Fatalf("Notification.Wait failed: %v", e)
		}
	}
	// Fast-path already-notified Wait.
	if err := n.Wait(ctx); err != nil {
		t.Fatalf("already-notified Wait failed: %v", err)
	}
}

func TestTcpAndUdpEcho(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	reg, err := a11.NewActionRegistry()
	if err != nil {
		t.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()
	registerEcho(t, reg)

	t.Run("tcp", func(t *testing.T) {
		svc, err := a11.NewService(reg, nil, true)
		if err != nil {
			t.Fatalf("NewService: %v", err)
		}
		defer svc.Close()

		srv, err := a11.StartTcpServer(svc, "127.0.0.1", 0, true)
		if err != nil {
			t.Fatalf("StartTcpServer: %v", err)
		}
		defer srv.Close()

		cli, err := a11.DialTCP("127.0.0.1", srv.Port(), true)
		if err != nil {
			t.Fatalf("DialTCP: %v", err)
		}
		defer cli.Close()

		runRemoteEchoRoundTrip(t, reg, cli, []string{"tcp-one", "tcp-two"})
		if err := srv.Stop(); err != nil {
			t.Fatalf("TcpServer.Stop: %v", err)
		}
	})

	t.Run("udp", func(t *testing.T) {
		svc, err := a11.NewService(reg, nil, true)
		if err != nil {
			t.Fatalf("NewService: %v", err)
		}
		defer svc.Close()

		srv, err := a11.StartUdpServer(svc, "127.0.0.1", 0, true, true)
		if err != nil {
			t.Fatalf("StartUdpServer: %v", err)
		}
		defer srv.Close()

		cli, err := a11.DialUDP("127.0.0.1", srv.Port(), true, true)
		if err != nil {
			t.Fatalf("DialUDP: %v", err)
		}
		defer cli.Close()

		runRemoteEchoRoundTrip(t, reg, cli, []string{"udp-one", "udp-two"})
		if err := srv.Stop(); err != nil {
			t.Fatalf("UdpServer.Stop: %v", err)
		}
	})
}

func TestObsSpanAndHttpActions(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	if err := a11.ObsConfigure("a11-go-span-test", a11.ObsExporterInMemory, "", nil, true); err != nil {
		t.Fatalf("ObsConfigure: %v", err)
	}
	defer a11.ObsShutdown()
	a11.ObsClearRecordedSpans()

	root, err := a11.StartRootSpan("go.root", a11.ObsSpanServer, "")
	if err != nil {
		t.Fatalf("StartRootSpan: %v", err)
	}
	if !root.IsRecording() {
		root.Close()
		t.Fatalf("expected root span to be recording")
	}
	rootTraceID, err := root.TraceID()
	if err != nil || len(rootTraceID) == 0 {
		root.Close()
		t.Fatalf("root TraceID: %q err=%v", rootTraceID, err)
	}
	rootSpanID, err := root.SpanID()
	if err != nil || len(rootSpanID) == 0 {
		root.Close()
		t.Fatalf("root SpanID: %q err=%v", rootSpanID, err)
	}
	root.SetStringAttribute("lang", "go")
	root.SetIntAttribute("items", 42)
	root.AddEvent("started")

	child, err := a11.StartChildSpan("go.child", a11.ObsSpanClient, root)
	if err != nil {
		root.Close()
		t.Fatalf("StartChildSpan: %v", err)
	}
	childTraceID, err := child.TraceID()
	if err != nil || childTraceID != rootTraceID {
		child.Close()
		root.Close()
		t.Fatalf("child traceID %q != root %q (err=%v)", childTraceID, rootTraceID, err)
	}
	child.SetStatus(a11.NewStatus(a11.CodeOK, ""))
	child.End()
	child.Close()

	root.SetStatus(a11.NewStatus(a11.CodeOK, ""))
	root.End()
	root.Close()

	if count := a11.ObsRecordedSpanCount(); count < 2 {
		t.Fatalf("expected >= 2 recorded spans, got %d", count)
	}

	reg, err := a11.NewActionRegistry()
	if err != nil {
		t.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()
	if err := reg.RegisterHttpActions(); err != nil {
		t.Fatalf("RegisterHttpActions: %v", err)
	}
}

func TestNodeChunksIteratorAndTryTakeBytes(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	nm, err := a11.NewNodeMap()
	if err != nil {
		t.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	// 1) range node.Chunks(ctx) with early break followed by remaining items.
	node, err := nm.Get("iter-node")
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	defer node.Close()

	items := []a11.PutBytesItem{
		{Data: []byte("c0"), Mimetype: a11.MediaTypeText},
		{Data: []byte("c1"), Mimetype: a11.MediaTypeText},
		{Data: []byte("c2"), Mimetype: a11.MediaTypeText, Final: true},
	}
	if n, err := node.PutBytesBatch(ctx, items); err != nil || n != 3 {
		t.Fatalf("PutBytesBatch: n=%d err=%v", n, err)
	}

	var firstTwo []string
	var buf [16]byte
	for chunk, err := range node.Chunks(ctx) {
		if err != nil {
			t.Fatalf("Chunks error: %v", err)
		}
		k := chunk.CopyDataTo(buf[:])
		if k != chunk.DataLen() {
			chunk.Close()
			t.Fatalf("CopyDataTo=%d DataLen=%d", k, chunk.DataLen())
		}
		firstTwo = append(firstTwo, string(buf[:k]))
		chunk.Close()
		if len(firstTwo) == 2 {
			break
		}
	}
	if strings.Join(firstTwo, ",") != "c0,c1" {
		t.Fatalf("firstTwo=%v", firstTwo)
	}
	var rest []string
	for chunk, err := range node.Chunks(ctx) {
		if err != nil {
			t.Fatalf("Chunks rest error: %v", err)
		}
		rest = append(rest, string(chunk.Data()))
		chunk.Close()
	}
	if strings.Join(rest, ",") != "c2" {
		t.Fatalf("rest=%v", rest)
	}

	// 2) TryTakeBytes single-crossing path.
	bNode, err := nm.Get("take-bytes-node")
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	defer bNode.Close()
	if n, err := bNode.PutBytesBatch(ctx, items); err != nil || n != 3 {
		t.Fatalf("PutBytesBatch: n=%d err=%v", n, err)
	}
	payloads, eof, err := bNode.TryTakeBytes(8)
	if err != nil || !eof || len(payloads) != 3 {
		t.Fatalf("TryTakeBytes: len=%d eof=%v err=%v", len(payloads), eof, err)
	}
	if string(payloads[0]) != "c0" || string(payloads[1]) != "c1" || string(payloads[2]) != "c2" {
		t.Fatalf("TryTakeBytes payloads mismatch: %q %q %q", payloads[0], payloads[1], payloads[2])
	}
}

func BenchmarkBatchPutTakeBytes64(b *testing.B) {
	nm, err := a11.NewNodeMap()
	if err != nil {
		b.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	node, err := nm.Get("bench-bytes")
	if err != nil {
		b.Fatalf("Get: %v", err)
	}
	defer node.Close()

	const batchSize = 64
	items := make([]a11.PutBytesItem, batchSize)
	payload := []byte("0123456789abcdef")
	for i := 0; i < batchSize; i++ {
		items[i] = a11.PutBytesItem{Data: payload, Mimetype: a11.MediaTypeBytes}
	}

	ctx := context.Background()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		submitted, err := node.PutBytesBatch(ctx, items)
		if err != nil || submitted != batchSize {
			b.Fatalf("PutBytesBatch: %d %v", submitted, err)
		}
		taken, _, err := node.TryTakeBytes(batchSize)
		if err != nil || len(taken) != batchSize {
			b.Fatalf("TryTakeBytes: %d %v", len(taken), err)
		}
	}
	b.StopTimer()
	b.ReportMetric(float64(b.Elapsed().Nanoseconds())/float64(b.N*batchSize), "ns/chunk")
}

func BenchmarkReadyNotificationWait(b *testing.B) {
	n, err := a11.NewNotification()
	if err != nil {
		b.Fatalf("NewNotification: %v", err)
	}
	defer n.Close()
	n.Notify()
	ctx := context.Background()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := n.Wait(ctx); err != nil {
			b.Fatalf("Wait: %v", err)
		}
	}
}

func BenchmarkReadyFutureAwait(b *testing.B) {
	strand, err := a11.NewStrand(16)
	if err != nil {
		b.Fatalf("NewStrand: %v", err)
	}
	defer strand.Close()
	fut, err := strand.PostAsync(func() error { return nil })
	if err != nil {
		b.Fatalf("PostAsync: %v", err)
	}
	defer fut.Close()
	ctx := context.Background()
	if _, err := fut.Await(ctx); err != nil {
		b.Fatalf("initial Await: %v", err)
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := fut.Await(ctx); err != nil {
			b.Fatalf("Await: %v", err)
		}
	}
}

func BenchmarkBufferBuilder64K(b *testing.B) {
	slab := bytes.Repeat([]byte("a"), 4096)
	out := make([]byte, 65536)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		bb, err := a11.NewBufferBuilder(65536)
		if err != nil {
			b.Fatalf("NewBufferBuilder: %v", err)
		}
		for j := 0; j < 16; j++ {
			if err := bb.Append(slab); err != nil {
				b.Fatalf("Append: %v", err)
			}
		}
		buf, err := bb.Commit()
		if err != nil {
			b.Fatalf("Commit: %v", err)
		}
		if err := buf.CopyTo(0, out); err != nil {
			b.Fatalf("CopyTo: %v", err)
		}
		buf.Close()
	}
}

func BenchmarkLocalStreamingEcho64(b *testing.B) {
	reg, err := a11.NewActionRegistry()
	if err != nil {
		b.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()
	schema := a11.NewActionSchema("echo", "bench").
		AddInput("in", "bytes", true, false).
		AddOutput("out", "bytes", true, false)
	if err := reg.Register(schema, func(ctx context.Context, act *a11.Action) error {
		in, err := act.Input("in")
		if err != nil {
			return err
		}
		defer in.Close()
		out, err := act.Output("out")
		if err != nil {
			return err
		}
		defer out.Close()
		for {
			c, ok, err := in.Next(ctx)
			if err != nil {
				return err
			}
			if !ok {
				return out.Finalize(ctx)
			}
			putErr := out.PutMove(ctx, c)
			c.Close()
			if putErr != nil {
				return putErr
			}
		}
	}); err != nil {
		b.Fatalf("Register: %v", err)
	}

	nm, err := a11.NewNodeMap()
	if err != nil {
		b.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	ctx := context.Background()
	act, err := reg.MakeAction("echo", "", a11.WithNodeMap(nm))
	if err != nil {
		b.Fatalf("MakeAction: %v", err)
	}
	defer act.Close()
	if err := act.Run(ctx); err != nil {
		b.Fatalf("Run: %v", err)
	}
	in, _ := act.Input("in")
	defer in.Close()
	out, _ := act.Output("out")
	defer out.Close()

	payload := bytes.Repeat([]byte("x"), 64)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := in.PutBytes(ctx, payload, a11.MediaTypeBytes); err != nil {
			b.Fatalf("PutBytes: %v", err)
		}
		c, ok, err := out.Next(ctx)
		if err != nil || !ok {
			b.Fatalf("Next: ok=%v err=%v", ok, err)
		}
		c.Close()
	}
	b.StopTimer()
	_ = in.Finalize(ctx)
	_, _, _ = out.Next(ctx)
	_ = act.Wait(ctx)
	_ = act.WaitForCleanup(ctx)
}

func TestFutureTryGet(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	strand, err := a11.NewStrand(4)
	if err != nil {
		t.Fatalf("NewStrand: %v", err)
	}
	defer strand.Close()

	fut, err := strand.PostAsync(func() error { return nil })
	if err != nil {
		t.Fatalf("PostAsync: %v", err)
	}
	defer fut.Close()

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	if _, err := fut.Await(ctx); err != nil {
		t.Fatalf("Await: %v", err)
	}
	if _, ok, err := fut.TryGet(); !ok || err != nil {
		t.Fatalf("TryGet after Await: ok=%v err=%v", ok, err)
	}
	// Repeat fast-path settled OK Await and TryGet.
	if _, err := fut.Await(ctx); err != nil {
		t.Fatalf("second Await: %v", err)
	}
	if _, ok, err := fut.TryGet(); !ok || err != nil {
		t.Fatalf("second TryGet: ok=%v err=%v", ok, err)
	}

	// Error status TryGet.
	errFut, err := strand.PostAsync(func() error {
		return a11.NewError(a11.CodeInvalidArgument, "bad input")
	})
	if err != nil {
		t.Fatalf("PostAsync err: %v", err)
	}
	defer errFut.Close()
	if _, err := errFut.Await(ctx); !errors.Is(err, a11.ErrInvalidArgument) {
		t.Fatalf("expected ErrInvalidArgument, got %v", err)
	}
	if _, ok, err := errFut.TryGet(); !ok || !errors.Is(err, a11.ErrInvalidArgument) {
		t.Fatalf("TryGet error: ok=%v err=%v", ok, err)
	}
	if err := strand.Drain(ctx); err != nil {
		t.Fatalf("Drain: %v", err)
	}
}

func TestPutBytesBatchFlatAndTryTakeBytesInto(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	nm, err := a11.NewNodeMap()
	if err != nil {
		t.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	node, err := nm.Get("flat-batch")
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	defer node.Close()

	const count = 64
	const chunkLen = 16
	flat := make([]byte, count*chunkLen)
	lengths := make([]int32, count)
	for i := 0; i < count; i++ {
		copy(flat[i*chunkLen:], fmt.Sprintf("chunk-%010d", i))
		lengths[i] = chunkLen
	}

	ctx := context.Background()
	// Invalid length bounds rejected cleanly.
	if err := node.PutBytesBatchFlat(ctx, flat[:4], []int32{8}, a11.MediaTypeBytes, false); !errors.Is(err, a11.ErrInvalidArgument) {
		t.Fatalf("expected ErrInvalidArgument on bad lengths, got %v", err)
	}

	if err := node.PutBytesBatchFlat(ctx, flat, lengths, a11.MediaTypeBytes, true); err != nil {
		t.Fatalf("PutBytesBatchFlat: %v", err)
	}

	dst := make([]byte, count*chunkLen)
	dstLens := make([]int32, count)
	gotN, gotBytes, err := node.TryTakeBytesInto(count, dst, dstLens)
	if err != nil || gotN != count || gotBytes != count*chunkLen {
		t.Fatalf("TryTakeBytesInto: n=%d bytes=%d err=%v", gotN, gotBytes, err)
	}
	if !bytes.Equal(dst, flat) {
		t.Fatalf("flat round-trip bytes mismatch")
	}
	for i, ln := range dstLens {
		if ln != chunkLen {
			t.Fatalf("dstLens[%d]=%d want %d", i, ln, chunkLen)
		}
	}

	// Undersized dst returns ErrOutOfRange without leaking chunks.
	node2, err := nm.Get("flat-small-dst")
	if err != nil {
		t.Fatalf("Get node2: %v", err)
	}
	defer node2.Close()
	if err := node2.PutBytesBatchFlat(ctx, []byte("0123456789"), []int32{10}, a11.MediaTypeBytes, true); err != nil {
		t.Fatalf("PutBytesBatchFlat node2: %v", err)
	}
	smallDst := make([]byte, 4)
	smallLens := make([]int32, 1)
	if _, _, err := node2.TryTakeBytesInto(1, smallDst, smallLens); !errors.Is(err, a11.ErrOutOfRange) {
		t.Fatalf("expected ErrOutOfRange on small dst, got %v", err)
	}
}

func TestBufferBuilderCommitSliceCopyTo(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	bb, err := a11.NewBufferBuilder(4096)
	if err != nil {
		t.Fatalf("NewBufferBuilder: %v", err)
	}
	defer bb.Close()
	if err := bb.AppendMany([]byte("alpha-"), []byte("beta-"), []byte("gamma")); err != nil {
		t.Fatalf("AppendMany: %v", err)
	}
	out := make([]byte, 4)
	if err := bb.CommitSliceCopyTo(6, 4, out); err != nil {
		t.Fatalf("CommitSliceCopyTo: %v", err)
	}
	if string(out) != "beta" {
		t.Fatalf("CommitSliceCopyTo got %q want %q", string(out), "beta")
	}
}

func BenchmarkReadyFutureTryGet(b *testing.B) {
	strand, err := a11.NewStrand(16)
	if err != nil {
		b.Fatalf("NewStrand: %v", err)
	}
	defer strand.Close()
	fut, err := strand.PostAsync(func() error { return nil })
	if err != nil {
		b.Fatalf("PostAsync: %v", err)
	}
	defer fut.Close()
	if _, err := fut.Await(context.Background()); err != nil {
		b.Fatalf("initial Await: %v", err)
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, ok, err := fut.TryGet(); !ok || err != nil {
			b.Fatalf("TryGet: ok=%v err=%v", ok, err)
		}
	}
}

func BenchmarkBufferBuilder64KCommitSliceCopy(b *testing.B) {
	slab := bytes.Repeat([]byte("a"), 4096)
	out := make([]byte, 32768)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		bb, err := a11.NewBufferBuilder(65536)
		if err != nil {
			b.Fatalf("NewBufferBuilder: %v", err)
		}
		for j := 0; j < 16; j++ {
			if err := bb.Append(slab); err != nil {
				b.Fatalf("Append: %v", err)
			}
		}
		if err := bb.CommitSliceCopyTo(16384, 32768, out); err != nil {
			b.Fatalf("CommitSliceCopyTo: %v", err)
		}
	}
}

func BenchmarkBatchPutFlatTakeInto64(b *testing.B) {
	nm, err := a11.NewNodeMap()
	if err != nil {
		b.Fatalf("NewNodeMap: %v", err)
	}
	defer nm.Close()

	node, err := nm.Get("bench-flat")
	if err != nil {
		b.Fatalf("Get: %v", err)
	}
	defer node.Close()

	const batchSize = 64
	const chunkLen = 16
	flat := bytes.Repeat([]byte("0123456789abcdef"), batchSize)
	lengths := make([]int32, batchSize)
	for i := range lengths {
		lengths[i] = chunkLen
	}
	dst := make([]byte, batchSize*chunkLen)
	dstLens := make([]int32, batchSize)

	ctx := context.Background()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := node.PutBytesBatchFlat(ctx, flat, lengths, a11.MediaTypeBytes, false); err != nil {
			b.Fatalf("PutBytesBatchFlat: %v", err)
		}
		n, total, err := node.TryTakeBytesInto(batchSize, dst, dstLens)
		if err != nil || n != batchSize || total != batchSize*chunkLen {
			b.Fatalf("TryTakeBytesInto: n=%d total=%d err=%v", n, total, err)
		}
	}
	b.StopTimer()
	b.ReportMetric(float64(b.Elapsed().Nanoseconds())/float64(b.N*batchSize), "ns/chunk")
}

func TestWireStreamStartAcceptSendDrain(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	client, server, err := a11.NewInProcessWireStreamPair()
	if err != nil {
		t.Fatalf("NewInProcessWireStreamPair: %v", err)
	}
	defer client.Close()
	defer server.Close()

	var srvMsgs atomic.Int32
	var srvEOF atomic.Bool
	srvDone := make(chan struct{})
	cliDone := make(chan struct{})

	if err := server.Accept(ctx,
		func(cbCtx context.Context, msg *a11.WireMessage) error {
			if msg == nil {
				srvEOF.Store(true)
				return server.HalfClose()
			}
			if msg.FragmentCount() == 1 {
				srvMsgs.Add(1)
			}
			return nil
		},
		func(cbCtx context.Context) error {
			close(srvDone)
			return nil
		},
	); err != nil {
		t.Fatalf("server.Accept: %v", err)
	}

	var cliEOF atomic.Bool
	if err := client.Start(ctx,
		func(cbCtx context.Context, msg *a11.WireMessage) error {
			if msg == nil {
				cliEOF.Store(true)
			}
			return nil
		},
		func(cbCtx context.Context) error {
			close(cliDone)
			return nil
		},
	); err != nil {
		t.Fatalf("client.Start: %v", err)
	}

	chunk, err := a11.NewChunk([]byte("hello-wire"), a11.MediaTypeText, nil)
	if err != nil {
		t.Fatalf("NewChunk: %v", err)
	}
	defer chunk.Close()

	wm, err := a11.NewWireMessage()
	if err != nil {
		t.Fatalf("NewWireMessage: %v", err)
	}
	defer wm.Close()
	if err := wm.AddNodeFragment("node-1", chunk, 0, false); err != nil {
		t.Fatalf("AddNodeFragment: %v", err)
	}
	if wm.FragmentCount() != 1 {
		t.Fatalf("FragmentCount: want 1 got %d", wm.FragmentCount())
	}
	if err := client.Send(wm); err != nil {
		t.Fatalf("client.Send: %v", err)
	}
	if err := client.HalfClose(); err != nil {
		t.Fatalf("client.HalfClose: %v", err)
	}
	if err := client.DrainOutgoing(ctx); err != nil {
		t.Fatalf("client.DrainOutgoing: %v", err)
	}

	select {
	case <-srvDone:
	case <-ctx.Done():
		t.Fatalf("timed out waiting for server OnDone")
	}
	select {
	case <-cliDone:
	case <-ctx.Done():
		t.Fatalf("timed out waiting for client OnDone")
	}
	if srvMsgs.Load() != 1 || !srvEOF.Load() || !cliEOF.Load() {
		t.Fatalf("srvMsgs=%d srvEOF=%v cliEOF=%v", srvMsgs.Load(), srvEOF.Load(), cliEOF.Load())
	}
}

func TestTCPWireServerCustomOnStream(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	var accepted atomic.Int32
	var echoed atomic.Int32

	srv, err := a11.NewTCPWireServerWithHandler("127.0.0.1", 0, true, func(cbCtx context.Context, stream *a11.WireStream) error {
		accepted.Add(1)
		doneCh := make(chan struct{})
		if err := stream.Accept(cbCtx,
			func(mCtx context.Context, msg *a11.WireMessage) error {
				if msg == nil {
					return stream.HalfClose()
				}
				echoed.Add(1)
				return stream.Send(msg)
			},
			func(dCtx context.Context) error {
				close(doneCh)
				return nil
			},
		); err != nil {
			return err
		}
		select {
		case <-doneCh:
			return nil
		case <-ctx.Done():
			return ctx.Err()
		}
	})
	if err != nil {
		t.Fatalf("NewTCPWireServerWithHandler: %v", err)
	}
	defer srv.Close()

	cli, err := a11.DialTCP("127.0.0.1", srv.Port(), true)
	if err != nil {
		t.Fatalf("DialTCP: %v", err)
	}
	defer cli.Close()

	var cliReceived atomic.Int32
	cliDone := make(chan struct{})
	if err := cli.Start(ctx,
		func(mCtx context.Context, msg *a11.WireMessage) error {
			if msg != nil && msg.FragmentCount() == 1 {
				cliReceived.Add(1)
			}
			return nil
		},
		func(dCtx context.Context) error {
			close(cliDone)
			return nil
		},
	); err != nil {
		t.Fatalf("cli.Start: %v", err)
	}

	ch, err := a11.NewChunk([]byte("tcp-custom"), a11.MediaTypeText, nil)
	if err != nil {
		t.Fatalf("NewChunk: %v", err)
	}
	defer ch.Close()
	wm, err := a11.NewWireMessage()
	if err != nil {
		t.Fatalf("NewWireMessage: %v", err)
	}
	defer wm.Close()
	if err := wm.AddNodeFragment("tcp-node", ch, 0, false); err != nil {
		t.Fatalf("AddNodeFragment: %v", err)
	}
	if err := cli.Send(wm); err != nil {
		t.Fatalf("cli.Send: %v", err)
	}
	if err := cli.HalfClose(); err != nil {
		t.Fatalf("cli.HalfClose: %v", err)
	}
	if err := cli.DrainOutgoing(ctx); err != nil {
		t.Fatalf("cli.DrainOutgoing: %v", err)
	}

	select {
	case <-cliDone:
	case <-ctx.Done():
		t.Fatalf("timed out waiting for TCP client done")
	}
	if err := srv.Stop(); err != nil {
		t.Fatalf("srv.Stop: %v", err)
	}
	if accepted.Load() != 1 || echoed.Load() != 1 || cliReceived.Load() != 1 {
		t.Fatalf("accepted=%d echoed=%d cliReceived=%d", accepted.Load(), echoed.Load(), cliReceived.Load())
	}
}

func TestServiceAndSessionCallbacks(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	reg, err := a11.NewActionRegistry()
	if err != nil {
		t.Fatalf("NewActionRegistry: %v", err)
	}
	defer reg.Close()
	registerEcho(t, reg)

	// 1) Service with OnConnection + OnMessage (calling DispatchWireMessage) + OnDone.
	t.Run("service_callbacks", func(t *testing.T) {
		var connCount atomic.Int32
		var msgCount atomic.Int32
		var doneCount atomic.Int32

		svc, err := a11.NewServiceWithCallbacks(reg, nil, true, a11.ServiceCallbacks{
			OnConnection: func(cbCtx context.Context, sess *a11.Session, stream *a11.WireStream) error {
				connCount.Add(1)
				return nil
			},
			OnMessage: func(cbCtx context.Context, sess *a11.Session, stream *a11.WireStream, msg *a11.WireMessage) error {
				if msg == nil {
					return sess.HalfClose()
				}
				msgCount.Add(1)
				return sess.DispatchWireMessage(cbCtx, stream, msg)
			},
			OnDone: func(cbCtx context.Context, sess *a11.Session, stream *a11.WireStream) error {
				doneCount.Add(1)
				return nil
			},
		})
		if err != nil {
			t.Fatalf("NewServiceWithCallbacks: %v", err)
		}
		defer svc.Close()

		srvStream, cliStream, err := a11.NewInProcessWireStreamPair()
		if err != nil {
			t.Fatalf("NewInProcessWireStreamPair: %v", err)
		}
		defer srvStream.Close()
		defer cliStream.Close()

		serveFut, err := svc.ServeAsync(srvStream, true)
		if err != nil {
			t.Fatalf("ServeAsync: %v", err)
		}
		defer serveFut.Close()

		runRemoteEchoRoundTrip(t, reg, cliStream, []string{"svc-cb-1", "svc-cb-2"})
		if _, err := serveFut.Await(ctx); err != nil {
			t.Fatalf("serveFut.Await: %v", err)
		}
		if connCount.Load() != 1 || msgCount.Load() == 0 || doneCount.Load() != 1 {
			t.Fatalf("conn=%d msg=%d done=%d", connCount.Load(), msgCount.Load(), doneCount.Load())
		}
	})

	// 2) Standalone Session with OnMessage (calling DispatchWireMessage) + OnDone.
	t.Run("session_callbacks", func(t *testing.T) {
		var msgCount atomic.Int32
		var doneCount atomic.Int32

		srvMap, err := a11.NewNodeMap()
		if err != nil {
			t.Fatalf("NewNodeMap: %v", err)
		}
		defer srvMap.Close()

		srvSess, err := a11.NewSessionWithCallbacks(reg, srvMap, a11.SessionCallbacks{
			Headers: map[string][]byte{"x-role": []byte("server")},
			OnMessage: func(cbCtx context.Context, sess *a11.Session, stream *a11.WireStream, msg *a11.WireMessage) error {
				if msg == nil {
					return sess.HalfClose()
				}
				msgCount.Add(1)
				return sess.DispatchWireMessage(cbCtx, stream, msg)
			},
			OnDone: func(cbCtx context.Context, sess *a11.Session, stream *a11.WireStream) error {
				doneCount.Add(1)
				return nil
			},
		})
		if err != nil {
			t.Fatalf("NewSessionWithCallbacks: %v", err)
		}
		defer srvSess.Close()

		srvStream, cliStream, err := a11.NewInProcessWireStreamPair()
		if err != nil {
			t.Fatalf("NewInProcessWireStreamPair: %v", err)
		}
		defer srvStream.Close()
		defer cliStream.Close()

		addErrCh := make(chan error, 1)
		go func() {
			addErrCh <- srvSess.AddStream(ctx, srvStream, true)
		}()

		runRemoteEchoRoundTrip(t, reg, cliStream, []string{"sess-cb-hello"})
		if err := <-addErrCh; err != nil {
			t.Fatalf("srvSess.AddStream: %v", err)
		}
		if err := srvSess.Done(ctx); err != nil {
			t.Fatalf("srvSess.Done: %v", err)
		}
		if msgCount.Load() == 0 || doneCount.Load() != 1 {
			t.Fatalf("msg=%d done=%d", msgCount.Load(), doneCount.Load())
		}
	})
}

func TestWebSocketServerWithHandlerAndCallbackPanic(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	// 1) WebSocket server with custom StreamHandler echoing a fragment.
	t.Run("websocket_with_handler", func(t *testing.T) {
		var echoed atomic.Int32
		srv, err := a11.NewWebSocketServerWithHandler("127.0.0.1", 0, "", "", func(cbCtx context.Context, stream *a11.WireStream) error {
			doneCh := make(chan struct{})
			if err := stream.Accept(cbCtx,
				func(mCtx context.Context, msg *a11.WireMessage) error {
					if msg == nil {
						return stream.HalfClose()
					}
					echoed.Add(1)
					return stream.Send(msg)
				},
				func(dCtx context.Context) error {
					close(doneCh)
					return nil
				},
			); err != nil {
				return err
			}
			select {
			case <-doneCh:
				return nil
			case <-ctx.Done():
				return ctx.Err()
			}
		})
		if err != nil {
			t.Fatalf("NewWebSocketServerWithHandler: %v", err)
		}
		defer srv.Close()

		cli, err := a11.DialWebSocket(fmt.Sprintf("ws://127.0.0.1:%d/a11", srv.Port()), a11.WithVerifyPeer(false))
		if err != nil {
			t.Fatalf("DialWebSocket: %v", err)
		}
		defer cli.Close()

		var received atomic.Int32
		cliDone := make(chan struct{})
		if err := cli.Start(ctx,
			func(mCtx context.Context, msg *a11.WireMessage) error {
				if msg != nil && msg.FragmentCount() == 1 {
					received.Add(1)
				}
				return nil
			},
			func(dCtx context.Context) error {
				close(cliDone)
				return nil
			},
		); err != nil {
			t.Fatalf("cli.Start: %v", err)
		}

		ch, err := a11.NewChunk([]byte("ws-custom"), a11.MediaTypeText, nil)
		if err != nil {
			t.Fatalf("NewChunk: %v", err)
		}
		defer ch.Close()
		wm, err := a11.NewWireMessage()
		if err != nil {
			t.Fatalf("NewWireMessage: %v", err)
		}
		defer wm.Close()
		if err := wm.AddNodeFragment("ws-node", ch, 0, false); err != nil {
			t.Fatalf("AddNodeFragment: %v", err)
		}
		if err := cli.Send(wm); err != nil {
			t.Fatalf("cli.Send: %v", err)
		}
		if err := cli.HalfClose(); err != nil {
			t.Fatalf("cli.HalfClose: %v", err)
		}
		if err := cli.DrainOutgoing(ctx); err != nil {
			t.Fatalf("cli.DrainOutgoing: %v", err)
		}

		select {
		case <-cliDone:
		case <-ctx.Done():
			t.Fatalf("timed out waiting for WS client done")
		}
		if err := srv.Stop(); err != nil {
			t.Fatalf("srv.Stop: %v", err)
		}
		if echoed.Load() != 1 || received.Load() != 1 {
			t.Fatalf("echoed=%d received=%d", echoed.Load(), received.Load())
		}
	})

	// 2) Panic inside WireStream OnMessage callback is recovered into INTERNAL error without leaking handles.
	t.Run("callback_panic_recovery", func(t *testing.T) {
		client, server, err := a11.NewInProcessWireStreamPair()
		if err != nil {
			t.Fatalf("NewInProcessWireStreamPair: %v", err)
		}
		defer client.Close()
		defer server.Close()

		srvDone := make(chan struct{})
		cliDone := make(chan struct{})

		if err := server.Accept(ctx,
			func(cbCtx context.Context, msg *a11.WireMessage) error {
				if msg != nil {
					panic("boom in wire message callback")
				}
				return server.HalfClose()
			},
			func(cbCtx context.Context) error {
				close(srvDone)
				return nil
			},
		); err != nil {
			t.Fatalf("server.Accept: %v", err)
		}

		if err := client.Start(ctx,
			func(cbCtx context.Context, msg *a11.WireMessage) error {
				return nil
			},
			func(cbCtx context.Context) error {
				close(cliDone)
				return nil
			},
		); err != nil {
			t.Fatalf("client.Start: %v", err)
		}

		ch, err := a11.NewChunk([]byte("trigger-panic"), a11.MediaTypeText, nil)
		if err != nil {
			t.Fatalf("NewChunk: %v", err)
		}
		defer ch.Close()
		wm, err := a11.NewWireMessage()
		if err != nil {
			t.Fatalf("NewWireMessage: %v", err)
		}
		defer wm.Close()
		if err := wm.AddNodeFragment("panic-node", ch, 0, false); err != nil {
			t.Fatalf("AddNodeFragment: %v", err)
		}
		_ = client.Send(wm)
		_ = client.HalfClose()

		select {
		case <-srvDone:
		case <-ctx.Done():
			t.Fatalf("timed out waiting for server done after callback panic")
		}
		select {
		case <-cliDone:
		case <-ctx.Done():
			t.Fatalf("timed out waiting for client done after callback panic")
		}
	})
}

func TestBufferBuilderAppendChunksAndAppendMany(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	// 1) AppendChunks with contiguous flat buffer.
	flat := make([]byte, 4*4096)
	for i := range flat {
		flat[i] = byte((i*17 + 3) & 0xff)
	}
	bb, err := a11.NewBufferBuilder(4096)
	if err != nil {
		t.Fatalf("NewBufferBuilder: %v", err)
	}
	if err := bb.AppendChunks(flat, []int32{4096, 4096, 4096, 4096}); err != nil {
		bb.Close()
		t.Fatalf("AppendChunks: %v", err)
	}
	out := make([]byte, 8192)
	if err := bb.CommitSliceCopyTo(4096, 8192, out); err != nil {
		t.Fatalf("CommitSliceCopyTo: %v", err)
	}
	if !bytes.Equal(out, flat[4096:12288]) {
		t.Fatalf("AppendChunks slice mismatch")
	}

	// 2) AppendChunks rejects out-of-bounds lengths cleanly.
	bbErr, err := a11.NewBufferBuilder(4096)
	if err != nil {
		t.Fatalf("NewBufferBuilder: %v", err)
	}
	if err := bbErr.AppendChunks(flat[:10], []int32{20}); !errors.Is(err, a11.ErrInvalidArgument) {
		bbErr.Close()
		t.Fatalf("expected ErrInvalidArgument, got %v", err)
	}
	bbErr.Close()

	// 3) AppendMany contiguous sub-slices + non-contiguous mixed sizes.
	bb2, err := a11.NewBufferBuilder(4096)
	if err != nil {
		t.Fatalf("NewBufferBuilder: %v", err)
	}
	contig := [][]byte{flat[0:4096], flat[4096:8192]}
	if err := bb2.AppendMany(contig...); err != nil {
		bb2.Close()
		t.Fatalf("AppendMany contiguous: %v", err)
	}
	small1 := []byte("abc")
	large := bytes.Repeat([]byte("Z"), 1024)
	small2 := []byte("def")
	if err := bb2.AppendMany(small1, large, small2); err != nil {
		bb2.Close()
		t.Fatalf("AppendMany mixed: %v", err)
	}
	buf, err := bb2.Commit()
	if err != nil {
		t.Fatalf("Commit: %v", err)
	}
	defer buf.Close()
	got, err := buf.Bytes()
	if err != nil {
		t.Fatalf("Bytes: %v", err)
	}
	want := append(append(append(append([]byte{}, flat[:8192]...), small1...), large...), small2...)
	if !bytes.Equal(got, want) {
		t.Fatalf("AppendMany content mismatch: len=%d want=%d", len(got), len(want))
	}
}

func TestAsyncNodeBatchedAsyncMethods(t *testing.T) {
	before := mustCounters(t)
	defer assertNoLeaks(t, before)

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	// 1) Concurrent producer + NextBatch + PutMoveBatch + NextBytesInto.
	t.Run("concurrent_pipeline", func(t *testing.T) {
		nm, err := a11.NewNodeMap()
		if err != nil {
			t.Fatalf("NewNodeMap: %v", err)
		}
		defer nm.Close()

		src, err := nm.Get("batch-src")
		if err != nil {
			t.Fatalf("Get src: %v", err)
		}
		defer src.Close()
		dst, err := nm.Get("batch-dst")
		if err != nil {
			t.Fatalf("Get dst: %v", err)
		}
		defer dst.Close()

		const total = 128
		errCh := make(chan error, 2)
		go func() {
			for i := 0; i < total; i++ {
				payload := []byte(fmt.Sprintf("msg-%03d", i))
				if err := src.PutBytes(ctx, payload, a11.MediaTypeText); err != nil {
					errCh <- err
					return
				}
				if i%32 == 15 {
					// Exceed short-wait slice to exercise async driver fallback.
					time.Sleep(4 * time.Millisecond)
				}
			}
			errCh <- src.Finalize(ctx)
		}()

		go func() {
			for {
				chunks, eof, err := src.NextBatch(ctx, 16)
				if err != nil {
					errCh <- err
					return
				}
				if len(chunks) > 0 {
					putErr := dst.PutMoveBatch(ctx, chunks, false)
					a11.CloseChunks(chunks)
					if putErr != nil {
						errCh <- putErr
						return
					}
				}
				if eof {
					errCh <- dst.Finalize(ctx)
					return
				}
			}
		}()

		buf := make([]byte, 16*32)
		lens := make([]int32, 16)
		var got []string
		for {
			n, _, eof, err := dst.NextBytesInto(ctx, 16, buf, lens)
			if err != nil {
				t.Fatalf("NextBytesInto: %v", err)
			}
			pos := 0
			for i := 0; i < n; i++ {
				ln := int(lens[i])
				got = append(got, string(buf[pos:pos+ln]))
				pos += ln
			}
			if eof {
				break
			}
		}
		for i := 0; i < 2; i++ {
			if err := <-errCh; err != nil {
				t.Fatalf("worker err: %v", err)
			}
		}
		if len(got) != total {
			t.Fatalf("got %d chunks want %d", len(got), total)
		}
		for i := 0; i < total; i++ {
			want := fmt.Sprintf("msg-%03d", i)
			if got[i] != want {
				t.Fatalf("chunk[%d]: got %q want %q", i, got[i], want)
			}
		}
	})

	// 2) Context cancellation retains pending read without dropping chunks.
	t.Run("cancel_retains_pending_read", func(t *testing.T) {
		nm, err := a11.NewNodeMap()
		if err != nil {
			t.Fatalf("NewNodeMap: %v", err)
		}
		defer nm.Close()

		node, err := nm.Get("cancel-batch-node")
		if err != nil {
			t.Fatalf("Get: %v", err)
		}
		defer node.Close()

		shortCtx, shortCancel := context.WithTimeout(ctx, 10*time.Millisecond)
		_, _, err = node.NextBatch(shortCtx, 8)
		shortCancel()
		if !errors.Is(err, context.DeadlineExceeded) {
			t.Fatalf("NextBatch expected DeadlineExceeded, got %v", err)
		}

		if err := node.PutBytes(ctx, []byte("after-cancel-1"), a11.MediaTypeText); err != nil {
			t.Fatalf("PutBytes 1: %v", err)
		}
		if err := node.PutBytes(ctx, []byte("after-cancel-2"), a11.MediaTypeText); err != nil {
			t.Fatalf("PutBytes 2: %v", err)
		}
		if err := node.Finalize(ctx); err != nil {
			t.Fatalf("Finalize: %v", err)
		}

		var got []string
		buf := make([]byte, 256)
		lens := make([]int32, 8)
		for {
			n, _, eof, err := node.NextBytesInto(ctx, 8, buf, lens)
			if err != nil {
				t.Fatalf("NextBytesInto: %v", err)
			}
			pos := 0
			for i := 0; i < n; i++ {
				ln := int(lens[i])
				got = append(got, string(buf[pos:pos+ln]))
				pos += ln
			}
			if eof {
				break
			}
		}
		if strings.Join(got, ",") != "after-cancel-1,after-cancel-2" {
			t.Fatalf("retained chunks mismatch: got %v", got)
		}
	})

	// 3) PutMoveBatch with non-slab chunks + NextBytesInto undersized dst.
	t.Run("nonslab_and_small_dst", func(t *testing.T) {
		nm, err := a11.NewNodeMap()
		if err != nil {
			t.Fatalf("NewNodeMap: %v", err)
		}
		defer nm.Close()

		node, err := nm.Get("nonslab-node")
		if err != nil {
			t.Fatalf("Get: %v", err)
		}
		defer node.Close()

		c1, _ := a11.NewChunk([]byte("hello-world"), a11.MediaTypeText, nil)
		c2, _ := a11.NewChunk([]byte("second"), a11.MediaTypeText, nil)
		err = node.PutMoveBatch(ctx, []*a11.Chunk{c1, c2}, true)
		c1.Close()
		c2.Close()
		if err != nil {
			t.Fatalf("PutMoveBatch: %v", err)
		}

		tinyBuf := make([]byte, 4)
		lens := make([]int32, 2)
		if _, _, _, err := node.NextBytesInto(ctx, 2, tinyBuf, lens); !errors.Is(err, a11.ErrOutOfRange) {
			t.Fatalf("expected ErrOutOfRange for tiny dst, got %v", err)
		}
	})
}
