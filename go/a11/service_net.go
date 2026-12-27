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
	"time"

	"github.com/hpnkv/a11/go/internal/capi"
)

// CompressionAlgorithm selects wire-stream payload compression.
type CompressionAlgorithm int32

const (
	CompressNone CompressionAlgorithm = 0
	CompressAuto CompressionAlgorithm = 1
	CompressZstd CompressionAlgorithm = 2
	CompressGzip CompressionAlgorithm = 3
)

// HTTPProtocolPreference selects the negotiated HTTP protocol for Http2Client.
type HTTPProtocolPreference int32

const (
	HTTPProtoAuto HTTPProtocolPreference = 0
	HTTPProtoH11  HTTPProtocolPreference = 1
	HTTPProtoH2   HTTPProtocolPreference = 2
	HTTPProtoH3   HTTPProtocolPreference = 3
)

type tlsClientConfig struct {
	caPEMFile  string
	verifyPeer bool
}

// TLSClientOption configures TLS verification for outbound HTTP, WebSocket, and SSE clients.
type TLSClientOption func(*tlsClientConfig)

// WithCAPEMFile sets the CA certificate PEM file path.
func WithCAPEMFile(path string) TLSClientOption {
	return func(c *tlsClientConfig) { c.caPEMFile = path }
}

// WithVerifyPeer enables or disables TLS peer certificate verification.
func WithVerifyPeer(verify bool) TLSClientOption {
	return func(c *tlsClientConfig) { c.verifyPeer = verify }
}

func resolveTLSConfig(opts []TLSClientOption) tlsClientConfig {
	cfg := tlsClientConfig{verifyPeer: true}
	for _, opt := range opts {
		if opt != nil {
			opt(&cfg)
		}
	}
	return cfg
}

// WireMessageHandler handles one inbound WireMessage on a WireStream.
// A nil msg signals peer half-close (EOF).
type WireMessageHandler func(ctx context.Context, msg *WireMessage) error

// DoneHandler runs when a WireStream finishes.
type DoneHandler func(ctx context.Context) error

// StreamHandler handles an accepted WireStream on a transport server.
type StreamHandler func(ctx context.Context, stream *WireStream) error

// SessionStreamMessageHandler handles one inbound WireMessage on a Session stream.
// A nil msg signals peer half-close (EOF).
type SessionStreamMessageHandler func(ctx context.Context, session *Session, stream *WireStream, msg *WireMessage) error

// SessionStreamDoneHandler runs when a Session stream finishes.
type SessionStreamDoneHandler func(ctx context.Context, session *Session, stream *WireStream) error

// ServiceConnectionHandler runs when a Service accepts a new Session and WireStream.
type ServiceConnectionHandler func(ctx context.Context, session *Session, stream *WireStream) error

func wrapWireMessageHandler(fn WireMessageHandler) func(*capi.WireMessage) capi.StatusData {
	if fn == nil {
		return nil
	}
	return func(raw *capi.WireMessage) capi.StatusData {
		ctx, cancel := context.WithCancelCause(context.Background())
		defer cancel(nil)
		var msg *WireMessage
		if raw != nil {
			msg = &WireMessage{raw: raw}
		}
		return statusToCAPI(StatusFromError(fn(ctx, msg)))
	}
}

func wrapDoneHandler(fn DoneHandler) func() capi.StatusData {
	if fn == nil {
		return nil
	}
	return func() capi.StatusData {
		ctx, cancel := context.WithCancelCause(context.Background())
		defer cancel(nil)
		return statusToCAPI(StatusFromError(fn(ctx)))
	}
}

func wrapStreamHandler(fn StreamHandler) func(*capi.WireStream) capi.StatusData {
	if fn == nil {
		return nil
	}
	return func(raw *capi.WireStream) capi.StatusData {
		ctx, cancel := context.WithCancelCause(context.Background())
		defer cancel(nil)
		var ws *WireStream
		if raw != nil {
			ws = &WireStream{raw: raw}
		}
		return statusToCAPI(StatusFromError(fn(ctx, ws)))
	}
}

func wrapSessionMessageHandler(fn SessionStreamMessageHandler) func(*capi.Session, *capi.WireStream, *capi.WireMessage) capi.StatusData {
	if fn == nil {
		return nil
	}
	return func(rawSess *capi.Session, rawStream *capi.WireStream, rawMsg *capi.WireMessage) capi.StatusData {
		ctx, cancel := context.WithCancelCause(context.Background())
		defer cancel(nil)
		var sess *Session
		if rawSess != nil {
			sess = &Session{raw: rawSess}
		}
		var ws *WireStream
		if rawStream != nil {
			ws = &WireStream{raw: rawStream}
		}
		var msg *WireMessage
		if rawMsg != nil {
			msg = &WireMessage{raw: rawMsg}
		}
		return statusToCAPI(StatusFromError(fn(ctx, sess, ws, msg)))
	}
}

func wrapSessionDoneHandler(fn SessionStreamDoneHandler) func(*capi.Session, *capi.WireStream) capi.StatusData {
	if fn == nil {
		return nil
	}
	return func(rawSess *capi.Session, rawStream *capi.WireStream) capi.StatusData {
		ctx, cancel := context.WithCancelCause(context.Background())
		defer cancel(nil)
		var sess *Session
		if rawSess != nil {
			sess = &Session{raw: rawSess}
		}
		var ws *WireStream
		if rawStream != nil {
			ws = &WireStream{raw: rawStream}
		}
		return statusToCAPI(StatusFromError(fn(ctx, sess, ws)))
	}
}

func wrapServiceConnHandler(fn ServiceConnectionHandler) func(*capi.Session, *capi.WireStream) capi.StatusData {
	if fn == nil {
		return nil
	}
	return func(rawSess *capi.Session, rawStream *capi.WireStream) capi.StatusData {
		ctx, cancel := context.WithCancelCause(context.Background())
		defer cancel(nil)
		var sess *Session
		if rawSess != nil {
			sess = &Session{raw: rawSess}
		}
		var ws *WireStream
		if rawStream != nil {
			ws = &WireStream{raw: rawStream}
		}
		return statusToCAPI(StatusFromError(fn(ctx, sess, ws)))
	}
}

// WireStream is a bidirectional transport for A11 WireMessages.
type WireStream struct {
	raw *capi.WireStream
}

// NewInProcessWireStreamPair creates a connected pair of in-process WireStreams.
func NewInProcessWireStreamPair() (*WireStream, *WireStream, error) {
	a, b, st := capi.NewInProcessWireStreamPair()
	if err := statusToErr(st); err != nil {
		return nil, nil, err
	}
	return &WireStream{raw: a}, &WireStream{raw: b}, nil
}

// DialWebSocket opens a client WebSocket WireStream to url.
func DialWebSocket(url string, opts ...TLSClientOption) (*WireStream, error) {
	cfg := resolveTLSConfig(opts)
	raw, st := capi.DialWebSocket(url, cfg.caPEMFile, cfg.verifyPeer)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireStream{raw: raw}, nil
}

// DialTCP opens a client TCP WireStream to host:port.
func DialTCP(host string, port uint16, compactEnvelopes bool) (*WireStream, error) {
	raw, st := capi.DialTCP(host, port, compactEnvelopes)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireStream{raw: raw}, nil
}

// DialUDP opens a client UDP WireStream to host:port.
func DialUDP(host string, port uint16, reliable, compactEnvelopes bool) (*WireStream, error) {
	raw, st := capi.DialUDP(host, port, reliable, compactEnvelopes)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireStream{raw: raw}, nil
}

// DialHttpSse opens an HTTP/SSE client WireStream to url.
func DialHttpSse(url string, streamedOutbound bool, opts ...TLSClientOption) (*WireStream, error) {
	cfg := resolveTLSConfig(opts)
	raw, st := capi.DialHttpSse(url, cfg.caPEMFile, cfg.verifyPeer, streamedOutbound)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireStream{raw: raw}, nil
}

// DialWebRTC opens a WebRTC data-channel client WireStream through signalling.
func DialWebRTC(identity, peerIdentity string, signalling *SignallingService) (*WireStream, error) {
	if signalling == nil {
		return nil, NewError(CodeInvalidArgument, "signalling service is nil")
	}
	raw, st := capi.DialWebRTC(identity, peerIdentity, signalling.raw)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireStream{raw: raw}, nil
}

// NewCompressingWireStream wraps inner with negotiated payload compression.
func NewCompressingWireStream(inner *WireStream, algo CompressionAlgorithm, streamingMode bool) (*WireStream, error) {
	if inner == nil {
		return nil, NewError(CodeInvalidArgument, "inner wire stream is nil")
	}
	raw, st := capi.NewCompressingWireStream(inner.raw, int32(algo), streamingMode)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WireStream{raw: raw}, nil
}

// ID returns the stream's identifier.
func (w *WireStream) ID() (string, error) {
	if w == nil || w.raw == nil {
		return "", NewError(CodeFailedPrecondition, "wire stream is closed")
	}
	id, st := w.raw.ID()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return id, nil
}

// HalfClose signals that no more outbound messages will be sent on the stream.
func (w *WireStream) HalfClose() error {
	if w == nil || w.raw == nil {
		return NewError(CodeFailedPrecondition, "wire stream is closed")
	}
	return statusToErr(w.raw.HalfClose())
}

// Send transmits msg over the WireStream.
func (w *WireStream) Send(msg *WireMessage) error {
	if w == nil || w.raw == nil {
		return NewError(CodeFailedPrecondition, "wire stream is closed")
	}
	if msg == nil || msg.raw == nil {
		return NewError(CodeInvalidArgument, "wire message is nil")
	}
	return statusToErr(w.raw.Send(msg.raw))
}

// StartAsync starts the stream in client (initiator) mode with programmable callbacks.
func (w *WireStream) StartAsync(onMessage WireMessageHandler, onDone DoneHandler) (*Future[struct{}], error) {
	if w == nil || w.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "wire stream is closed")
	}
	fut, st := w.raw.Start(wrapWireMessageHandler(onMessage), wrapDoneHandler(onDone))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return wrapUnitFuture(fut), nil
}

// Start starts the stream in client mode and waits for handshake completion.
func (w *WireStream) Start(ctx context.Context, onMessage WireMessageHandler, onDone DoneHandler) error {
	fut, err := w.StartAsync(onMessage, onDone)
	if err != nil {
		return err
	}
	defer fut.Close()
	_, err = fut.Await(ctx)
	return err
}

// AcceptAsync starts the stream in server (acceptor) mode with programmable callbacks.
func (w *WireStream) AcceptAsync(onMessage WireMessageHandler, onDone DoneHandler) (*Future[struct{}], error) {
	if w == nil || w.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "wire stream is closed")
	}
	fut, st := w.raw.Accept(wrapWireMessageHandler(onMessage), wrapDoneHandler(onDone))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return wrapUnitFuture(fut), nil
}

// Accept starts the stream in server mode and waits for handshake completion.
func (w *WireStream) Accept(ctx context.Context, onMessage WireMessageHandler, onDone DoneHandler) error {
	fut, err := w.AcceptAsync(onMessage, onDone)
	if err != nil {
		return err
	}
	defer fut.Close()
	_, err = fut.Await(ctx)
	return err
}

// DrainOutgoing waits until all queued outbound messages on the stream are flushed.
func (w *WireStream) DrainOutgoing(ctx context.Context) error {
	if w == nil || w.raw == nil {
		return NewError(CodeFailedPrecondition, "wire stream is closed")
	}
	fut, st := w.raw.DrainOutgoing()
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// Abort immediately terminates the stream with status.
func (w *WireStream) Abort(status Status) error {
	if w == nil || w.raw == nil {
		return NewError(CodeFailedPrecondition, "wire stream is closed")
	}
	return statusToErr(w.raw.Abort(statusToCAPI(status)))
}

// Close releases the WireStream handle. Close is idempotent.
func (w *WireStream) Close() error {
	if w != nil && w.raw != nil {
		w.raw.Close()
	}
	return nil
}

// Session manages multiplexed actions and streams with a remote peer.
type Session struct {
	raw *capi.Session
}

// NewSession creates a Session using optional nodeMap, registry, and binary headers.
func NewSession(nodeMap *NodeMap, registry *ActionRegistry, headers map[string][]byte) (*Session, error) {
	var nm *capi.NodeMap
	if nodeMap != nil {
		nm = nodeMap.raw
	}
	var reg *capi.ActionRegistry
	if registry != nil {
		reg = registry.raw
	}
	raw, st := capi.NewSession(nm, reg, headers)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Session{raw: raw}, nil
}

// SessionCallbacks configures programmable callbacks and headers for NewSessionWithCallbacks.
type SessionCallbacks struct {
	Headers   map[string][]byte
	OnMessage SessionStreamMessageHandler
	OnDone    SessionStreamDoneHandler
}

// NewSessionWithCallbacks creates a Session with programmable stream message and done hooks.
func NewSessionWithCallbacks(registry *ActionRegistry, nodeMap *NodeMap, opts SessionCallbacks) (*Session, error) {
	var nm *capi.NodeMap
	if nodeMap != nil {
		nm = nodeMap.raw
	}
	var reg *capi.ActionRegistry
	if registry != nil {
		reg = registry.raw
	}
	raw, st := capi.NewSessionWithCallbacks(nm, reg, opts.Headers, wrapSessionMessageHandler(opts.OnMessage), wrapSessionDoneHandler(opts.OnDone))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Session{raw: raw}, nil
}

// DispatchWireMessage runs the Session's default dispatch logic for an inbound WireMessage.
func (s *Session) DispatchWireMessage(ctx context.Context, stream *WireStream, msg *WireMessage) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session is closed")
	}
	if msg == nil || msg.raw == nil {
		return NewError(CodeInvalidArgument, "wire message is nil")
	}
	var ws *capi.WireStream
	if stream != nil {
		ws = stream.raw
	}
	fut, st := s.raw.DispatchWireMessage(ws, msg.raw)
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// ID returns the session's identifier.
func (s *Session) ID() (string, error) {
	if s == nil || s.raw == nil {
		return "", NewError(CodeFailedPrecondition, "session is closed")
	}
	id, st := s.raw.ID()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return id, nil
}

// SetDeadline applies an absolute deadline to the session.
func (s *Session) SetDeadline(deadline time.Time) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session is closed")
	}
	return statusToErr(s.raw.SetDeadline(deadline))
}

// AddStream attaches stream to the session and waits for the stream handshake.
func (s *Session) AddStream(ctx context.Context, stream *WireStream, acceptMode bool) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session is closed")
	}
	if stream == nil || stream.raw == nil {
		return NewError(CodeInvalidArgument, "wire stream is nil")
	}
	fut, st := s.raw.AddStream(stream.raw, acceptMode)
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// HalfClose initiates orderly session half-close.
func (s *Session) HalfClose() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session is closed")
	}
	return statusToErr(s.raw.HalfClose())
}

// Done waits until the session finishes shutting down.
func (s *Session) Done(ctx context.Context) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session is closed")
	}
	fut, st := s.raw.Done()
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// Abort aborts the session with status.
func (s *Session) Abort(status Status) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session is closed")
	}
	return statusToErr(s.raw.Abort(statusToCAPI(status)))
}

// Close releases the session handle. Close is idempotent.
func (s *Session) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// SessionWithRecv exposes explicit WireMessage send and receive on a session.
type SessionWithRecv struct {
	raw *capi.SessionWithRecv
}

// NewSessionWithRecv creates a SessionWithRecv using optional nodeMap and registry.
func NewSessionWithRecv(nodeMap *NodeMap, registry *ActionRegistry) (*SessionWithRecv, error) {
	var nm *capi.NodeMap
	if nodeMap != nil {
		nm = nodeMap.raw
	}
	var reg *capi.ActionRegistry
	if registry != nil {
		reg = registry.raw
	}
	raw, st := capi.NewSessionWithRecv(nm, reg)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &SessionWithRecv{raw: raw}, nil
}

// AddStream attaches stream to the session.
func (s *SessionWithRecv) AddStream(ctx context.Context, stream *WireStream, acceptMode bool) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session with recv is closed")
	}
	if stream == nil || stream.raw == nil {
		return NewError(CodeInvalidArgument, "wire stream is nil")
	}
	fut, st := s.raw.AddStream(stream.raw, acceptMode)
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// Send transmits msg over the session.
func (s *SessionWithRecv) Send(msg *WireMessage) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session with recv is closed")
	}
	if msg == nil || msg.raw == nil {
		return NewError(CodeInvalidArgument, "wire message is nil")
	}
	return statusToErr(s.raw.Send(msg.raw))
}

// Recv receives the next WireMessage or returns (nil, false, nil) on end of stream.
func (s *SessionWithRecv) Recv(ctx context.Context) (*WireMessage, bool, error) {
	if s == nil || s.raw == nil {
		return nil, false, NewError(CodeFailedPrecondition, "session with recv is closed")
	}
	fut, st := s.raw.Recv()
	if err := statusToErr(st); err != nil {
		return nil, false, err
	}
	defer fut.Close()
	rawMsg, hasVal, waitSt := fut.Await(ctx)
	if err := statusToErr(waitSt); err != nil {
		return nil, false, err
	}
	if !hasVal {
		return nil, false, nil
	}
	return &WireMessage{raw: rawMsg}, true, nil
}

// HalfClose signals end of outbound messages on the session.
func (s *SessionWithRecv) HalfClose() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session with recv is closed")
	}
	return statusToErr(s.raw.HalfClose())
}

// Done waits for the session to finish closing.
func (s *SessionWithRecv) Done(ctx context.Context) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "session with recv is closed")
	}
	fut, st := s.raw.Done()
	if err := statusToErr(st); err != nil {
		return err
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// Close releases the session handle. Close is idempotent.
func (s *SessionWithRecv) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// Service serves registered actions over accepted WireStreams.
type Service struct {
	raw *capi.Service
}

// NewService creates a Service serving actions from registry.
func NewService(registry *ActionRegistry, sharedNodeMap *NodeMap, autoHalfCloseOnPeerClose bool) (*Service, error) {
	if registry == nil || registry.raw == nil {
		return nil, NewError(CodeInvalidArgument, "action registry is nil")
	}
	var nm *capi.NodeMap
	if sharedNodeMap != nil {
		nm = sharedNodeMap.raw
	}
	raw, st := capi.NewService(registry.raw, nm, autoHalfCloseOnPeerClose)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Service{raw: raw}, nil
}

// ServiceCallbacks configures programmable connection, message, and done hooks on a Service.
type ServiceCallbacks struct {
	OnConnection ServiceConnectionHandler
	OnMessage    SessionStreamMessageHandler
	OnDone       SessionStreamDoneHandler
}

// NewServiceWithCallbacks creates a Service with custom connection and session stream hooks.
func NewServiceWithCallbacks(registry *ActionRegistry, sharedNodeMap *NodeMap, autoHalfCloseOnPeerClose bool, opts ServiceCallbacks) (*Service, error) {
	if registry == nil || registry.raw == nil {
		return nil, NewError(CodeInvalidArgument, "action registry is nil")
	}
	var nm *capi.NodeMap
	if sharedNodeMap != nil {
		nm = sharedNodeMap.raw
	}
	raw, st := capi.NewServiceWithCallbacks(
		registry.raw, nm, autoHalfCloseOnPeerClose,
		wrapServiceConnHandler(opts.OnConnection),
		wrapSessionMessageHandler(opts.OnMessage),
		wrapSessionDoneHandler(opts.OnDone),
	)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Service{raw: raw}, nil
}

// ServeAsync begins serving stream and returns a Future for session completion.
func (s *Service) ServeAsync(stream *WireStream, acceptMode bool) (*Future[struct{}], error) {
	if s == nil || s.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "service is closed")
	}
	if stream == nil || stream.raw == nil {
		return nil, NewError(CodeInvalidArgument, "wire stream is nil")
	}
	fut, st := s.raw.Serve(stream.raw, acceptMode)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return wrapUnitFuture(fut), nil
}

// Serve serves stream until completion or ctx cancellation.
func (s *Service) Serve(ctx context.Context, stream *WireStream, acceptMode bool) error {
	fut, err := s.ServeAsync(stream, acceptMode)
	if err != nil {
		return err
	}
	defer fut.Close()
	_, err = fut.Await(ctx)
	return err
}

// Describe returns a JSON description of registered actions matching actionName and query.
func (s *Service) Describe(actionName, query string) (string, error) {
	if s == nil || s.raw == nil {
		return "", NewError(CodeFailedPrecondition, "service is closed")
	}
	out, st := s.raw.Describe(actionName, query)
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return out, nil
}

// SessionCount returns the number of active sessions served by s.
func (s *Service) SessionCount() int {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.SessionCount()
}

// StopAccepting stops accepting new streams while allowing active sessions to finish.
func (s *Service) StopAccepting() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "service is closed")
	}
	return statusToErr(s.raw.StopAccepting())
}

// Abort aborts the service and its active sessions with status.
func (s *Service) Abort(status Status) error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "service is closed")
	}
	return statusToErr(s.raw.Abort(statusToCAPI(status)))
}

// Close releases the Service handle. Close is idempotent.
func (s *Service) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// WebSocketServer accepts WebSocket connections into a Service.
type WebSocketServer struct {
	raw *capi.WebSocketServer
}

// NewWebSocketServer starts a WebSocket server on bindAddress:port (port 0 picks an ephemeral port).
func NewWebSocketServer(service *Service, bindAddress string, port uint16, certPEMFile, keyPEMFile string) (*WebSocketServer, error) {
	if service == nil || service.raw == nil {
		return nil, NewError(CodeInvalidArgument, "service is nil")
	}
	raw, st := capi.NewWebSocketServer(service.raw, bindAddress, port, certPEMFile, keyPEMFile)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WebSocketServer{raw: raw}, nil
}

// NewWebSocketServerWithHandler starts a WebSocket server invoking onStream for each peer.
func NewWebSocketServerWithHandler(bindAddress string, port uint16, certPEMFile, keyPEMFile string, onStream StreamHandler) (*WebSocketServer, error) {
	if onStream == nil {
		return nil, NewError(CodeInvalidArgument, "stream handler is nil")
	}
	raw, st := capi.NewWebSocketServerWithHandler(bindAddress, port, certPEMFile, keyPEMFile, wrapStreamHandler(onStream))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WebSocketServer{raw: raw}, nil
}

// Port returns the bound TCP port.
func (s *WebSocketServer) Port() uint16 {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.Port()
}

// Stop stops the listening server.
func (s *WebSocketServer) Stop() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "websocket server is closed")
	}
	return statusToErr(s.raw.Stop())
}

// Close stops (if still running) and destroys the server handle. Close is idempotent.
func (s *WebSocketServer) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// HttpSseServer accepts HTTP/SSE connections into a Service.
type HttpSseServer struct {
	raw *capi.HttpSseServer
}

// NewHttpSseServer starts an HTTP/SSE server on bindAddress:port.
func NewHttpSseServer(service *Service, bindAddress string, port uint16, certPEMFile, keyPEMFile string) (*HttpSseServer, error) {
	if service == nil || service.raw == nil {
		return nil, NewError(CodeInvalidArgument, "service is nil")
	}
	raw, st := capi.NewHttpSseServer(service.raw, bindAddress, port, certPEMFile, keyPEMFile)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &HttpSseServer{raw: raw}, nil
}

// NewHttpSseServerWithHandler starts an HTTP/SSE server invoking onStream for each peer.
func NewHttpSseServerWithHandler(bindAddress string, port uint16, certPEMFile, keyPEMFile string, onStream StreamHandler) (*HttpSseServer, error) {
	if onStream == nil {
		return nil, NewError(CodeInvalidArgument, "stream handler is nil")
	}
	raw, st := capi.NewHttpSseServerWithHandler(bindAddress, port, certPEMFile, keyPEMFile, wrapStreamHandler(onStream))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &HttpSseServer{raw: raw}, nil
}

// Port returns the bound TCP port.
func (s *HttpSseServer) Port() uint16 {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.Port()
}

// Stop stops the listening server.
func (s *HttpSseServer) Stop() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "http sse server is closed")
	}
	return statusToErr(s.raw.Stop())
}

// Close stops (if still running) and destroys the server handle. Close is idempotent.
func (s *HttpSseServer) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// TcpServer accepts TCP WireStream connections into a Service or custom StreamHandler.
type TcpServer struct {
	raw *capi.TcpServer
}

// TCPWireServer aliases TcpServer.
type TCPWireServer = TcpServer

// StartTcpServer starts a TCP wire server on bindAddress:port (port 0 picks an ephemeral port).
func StartTcpServer(service *Service, bindAddress string, port uint16, compactEnvelopes bool) (*TcpServer, error) {
	if service == nil || service.raw == nil {
		return nil, NewError(CodeInvalidArgument, "service is nil")
	}
	raw, st := capi.StartTcpServer(service.raw, bindAddress, port, compactEnvelopes)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &TcpServer{raw: raw}, nil
}

// NewTCPWireServerWithHandler starts a TCP wire server invoking onStream for each connection.
func NewTCPWireServerWithHandler(bindAddress string, port uint16, compactEnvelopes bool, onStream StreamHandler) (*TCPWireServer, error) {
	if onStream == nil {
		return nil, NewError(CodeInvalidArgument, "stream handler is nil")
	}
	raw, st := capi.NewTcpServerWithHandler(bindAddress, port, compactEnvelopes, wrapStreamHandler(onStream))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &TcpServer{raw: raw}, nil
}

// Port returns the bound TCP port.
func (s *TcpServer) Port() uint16 {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.Port()
}

// Stop stops the listening TCP server.
func (s *TcpServer) Stop() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "tcp server is closed")
	}
	return statusToErr(s.raw.Stop())
}

// Close stops (if still running) and releases the TCP server handle. Close is idempotent.
func (s *TcpServer) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// UdpServer accepts UDP WireStream connections into a Service or custom StreamHandler.
type UdpServer struct {
	raw *capi.UdpServer
}

// UDPWireServer aliases UdpServer.
type UDPWireServer = UdpServer

// StartUdpServer starts a UDP wire server on bindAddress:port (port 0 picks an ephemeral port).
func StartUdpServer(service *Service, bindAddress string, port uint16, reliable, compactEnvelopes bool) (*UdpServer, error) {
	if service == nil || service.raw == nil {
		return nil, NewError(CodeInvalidArgument, "service is nil")
	}
	raw, st := capi.StartUdpServer(service.raw, bindAddress, port, reliable, compactEnvelopes)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &UdpServer{raw: raw}, nil
}

// NewUDPWireServerWithHandler starts a UDP wire server invoking onStream for each peer.
func NewUDPWireServerWithHandler(bindAddress string, port uint16, reliable, compactEnvelopes bool, onStream StreamHandler) (*UDPWireServer, error) {
	if onStream == nil {
		return nil, NewError(CodeInvalidArgument, "stream handler is nil")
	}
	raw, st := capi.NewUdpServerWithHandler(bindAddress, port, reliable, compactEnvelopes, wrapStreamHandler(onStream))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &UdpServer{raw: raw}, nil
}

// Port returns the bound UDP port.
func (s *UdpServer) Port() uint16 {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.Port()
}

// Stop stops the listening UDP server.
func (s *UdpServer) Stop() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "udp server is closed")
	}
	return statusToErr(s.raw.Stop())
}

// Close stops (if still running) and releases the UDP server handle. Close is idempotent.
func (s *UdpServer) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// SignallingService coordinates WebRTC session descriptions and ICE candidates.
type SignallingService struct {
	raw *capi.SignallingService
}

// NewSignallingService creates an in-process SignallingService.
func NewSignallingService() (*SignallingService, error) {
	raw, st := capi.NewSignallingService()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &SignallingService{raw: raw}, nil
}

// Close releases the SignallingService handle. Close is idempotent.
func (s *SignallingService) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// WebSocketSignallingServer exposes a SignallingService over WebSockets.
type WebSocketSignallingServer struct {
	raw *capi.WebSocketSignallingServer
}

// NewWebSocketSignallingServer starts a WebSocket signalling server on bindAddress:port.
func NewWebSocketSignallingServer(service *SignallingService, bindAddress string, port uint16) (*WebSocketSignallingServer, error) {
	if service == nil || service.raw == nil {
		return nil, NewError(CodeInvalidArgument, "signalling service is nil")
	}
	raw, st := capi.NewWebSocketSignallingServer(service.raw, bindAddress, port)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WebSocketSignallingServer{raw: raw}, nil
}

// Port returns the bound TCP port.
func (s *WebSocketSignallingServer) Port() uint16 {
	if s == nil || s.raw == nil {
		return 0
	}
	return s.raw.Port()
}

// Stop stops the signalling server.
func (s *WebSocketSignallingServer) Stop() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "websocket signalling server is closed")
	}
	return statusToErr(s.raw.Stop())
}

// Close stops (if still running) and releases the handle. Close is idempotent.
func (s *WebSocketSignallingServer) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// WebRtcServer accepts WebRTC data-channel connections into a Service.
type WebRtcServer struct {
	raw *capi.WebRtcServer
}

// NewWebRtcServer registers identity with signalling and serves peers using service.
func NewWebRtcServer(identity string, signalling *SignallingService, service *Service) (*WebRtcServer, error) {
	if signalling == nil || signalling.raw == nil {
		return nil, NewError(CodeInvalidArgument, "signalling service is nil")
	}
	if service == nil || service.raw == nil {
		return nil, NewError(CodeInvalidArgument, "service is nil")
	}
	raw, st := capi.NewWebRtcServer(identity, signalling.raw, service.raw)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WebRtcServer{raw: raw}, nil
}

// NewWebRtcServerWithHandler starts a WebRTC server invoking onStream for each peer.
func NewWebRtcServerWithHandler(identity string, signalling *SignallingService, onStream StreamHandler) (*WebRtcServer, error) {
	if signalling == nil || signalling.raw == nil {
		return nil, NewError(CodeInvalidArgument, "signalling service is nil")
	}
	if onStream == nil {
		return nil, NewError(CodeInvalidArgument, "stream handler is nil")
	}
	raw, st := capi.NewWebRtcServerWithHandler(identity, signalling.raw, wrapStreamHandler(onStream))
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &WebRtcServer{raw: raw}, nil
}

// Stop stops accepting WebRTC connections.
func (s *WebRtcServer) Stop() error {
	if s == nil || s.raw == nil {
		return NewError(CodeFailedPrecondition, "webrtc server is closed")
	}
	return statusToErr(s.raw.Stop())
}

// Close stops (if still running) and releases the handle. Close is idempotent.
func (s *WebRtcServer) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// HttpResponse owns the status, negotiated protocol, and body buffer of an HTTP response.
type HttpResponse struct {
	StatusCode int
	Protocol   string
	Body       *Buffer
}

// Close releases the response's body buffer. Close is idempotent.
func (r *HttpResponse) Close() error {
	if r != nil && r.Body != nil {
		return r.Body.Close()
	}
	return nil
}

// Http2Client is an HTTP/1.1, HTTP/2, and HTTP/3 client backed by A11's native HTTP stack.
type Http2Client struct {
	raw *capi.Http2Client
}

// ConnectHttp2 connects to url using pref and optional TLS settings.
func ConnectHttp2(ctx context.Context, url string, pref HTTPProtocolPreference, opts ...TLSClientOption) (*Http2Client, error) {
	cfg := resolveTLSConfig(opts)
	fut, st := capi.ConnectHttp2(url, int32(pref), cfg.caPEMFile, cfg.verifyPeer)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	defer fut.Close()
	raw, waitSt := fut.Await(ctx)
	if err := statusToErr(waitSt); err != nil {
		return nil, err
	}
	return &Http2Client{raw: raw}, nil
}

// Protocol returns the negotiated protocol string (for example "http/1.1", "h2", or "h3").
func (c *Http2Client) Protocol() (string, error) {
	if c == nil || c.raw == nil {
		return "", NewError(CodeFailedPrecondition, "http2 client is closed")
	}
	p, st := c.raw.Protocol()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return p, nil
}

// Request performs an HTTP request using ctx's deadline when present.
func (c *Http2Client) Request(ctx context.Context, method, path string, headers map[string]string, body []byte) (*HttpResponse, error) {
	if c == nil || c.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "http2 client is closed")
	}
	var timeoutNanos int64
	if ctx != nil {
		if ctx.Err() != nil {
			return nil, StatusFromError(ctx.Err()).Err()
		}
		if dl, ok := ctx.Deadline(); ok {
			rem := time.Until(dl)
			if rem <= 0 {
				return nil, NewError(CodeDeadlineExceeded, context.DeadlineExceeded.Error())
			}
			timeoutNanos = rem.Nanoseconds()
		}
	}
	bodyBuf := &Buffer{}
	statusCode, proto, st := c.raw.Request(method, path, headers, body, timeoutNanos, &bodyBuf.raw)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &HttpResponse{
		StatusCode: statusCode,
		Protocol:   proto,
		Body:       bodyBuf,
	}, nil
}

// Close closes the client connection and releases the native handle. Close is idempotent.
func (c *Http2Client) Close() error {
	if c == nil || c.raw == nil {
		return nil
	}
	return statusToErr(c.raw.Close())
}
