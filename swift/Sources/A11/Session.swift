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

import A11C
import Foundation

public enum A11CompressionAlgorithm: Int32, Sendable {
  case none = 0
  case auto = 1
  case zstd = 2
  case gzip = 3
}

public enum A11HttpProtocolPreference: Int32, Sendable {
  case auto = 0
  case http11 = 1
  case http2 = 2
  case http3 = 3
}

public typealias A11WireMessageHandler = @Sendable (A11WireMessage?) async throws -> Void
public typealias A11StreamDoneHandler = @Sendable () async throws -> Void
public typealias A11StreamHandler = @Sendable (A11WireStream) async throws -> Void
public typealias A11SessionStreamMessageHandler =
  @Sendable (A11Session, A11WireStream, A11WireMessage?) async throws -> Void
public typealias A11SessionStreamDoneHandler =
  @Sendable (A11Session, A11WireStream) async throws -> Void
public typealias A11ServiceConnectionHandler =
  @Sendable (A11Session, A11WireStream) async throws -> Void

internal func statusFromSwiftError(_ error: Error) -> A11Status {
  if let st = error as? A11Status { return st }
  if error is CancellationError {
    return A11Status(code: .cancelled, message: "Swift task cancelled")
  }
  return A11Status(code: .internal, message: String(describing: error))
}

internal final class A11WireMessageHandlerBox: @unchecked Sendable {
  let handler: A11WireMessageHandler
  init(_ handler: @escaping A11WireMessageHandler) { self.handler = handler }
}

internal final class A11StreamDoneHandlerBox: @unchecked Sendable {
  let handler: A11StreamDoneHandler
  init(_ handler: @escaping A11StreamDoneHandler) { self.handler = handler }
}

internal final class A11StreamHandlerBox: @unchecked Sendable {
  let handler: A11StreamHandler
  init(_ handler: @escaping A11StreamHandler) { self.handler = handler }
}

internal final class A11SessionStreamMessageHandlerBox: @unchecked Sendable {
  let handler: A11SessionStreamMessageHandler
  init(_ handler: @escaping A11SessionStreamMessageHandler) { self.handler = handler }
}

internal final class A11SessionStreamDoneHandlerBox: @unchecked Sendable {
  let handler: A11SessionStreamDoneHandler
  init(_ handler: @escaping A11SessionStreamDoneHandler) { self.handler = handler }
}

internal final class A11ServiceConnectionHandlerBox: @unchecked Sendable {
  let handler: A11ServiceConnectionHandler
  init(_ handler: @escaping A11ServiceConnectionHandler) { self.handler = handler }
}

internal func wireMessageTrampoline(
  _ userCtx: UnsafeMutableRawPointer?,
  _ hasMessage: Bool,
  _ rawMsgPtr: UnsafeMutablePointer<a11_wire_message_t>?,
  _ rawPromisePtr: UnsafeMutablePointer<a11_promise_unit_t>
) {
  let promise = A11PromiseUnit(owned: rawPromisePtr.pointee)
  let msg = (hasMessage && rawMsgPtr != nil) ? A11WireMessage(owned: rawMsgPtr!.pointee) : nil
  guard let userCtx else {
    promise.settleAndDestroy(A11Status(code: .internal, message: "Missing wire message handler"))
    return
  }
  let box = Unmanaged<A11WireMessageHandlerBox>.fromOpaque(userCtx).takeUnretainedValue()
  Task {
    var optMsg = msg
    var failure: A11Status? = nil
    do {
      try await box.handler(optMsg)
    } catch {
      failure = statusFromSwiftError(error)
    }
    optMsg = nil
    promise.settleAndDestroy(failure)
  }
}

internal func wireMessageDestroy(_ userCtx: UnsafeMutableRawPointer?) {
  if let userCtx {
    Unmanaged<A11WireMessageHandlerBox>.fromOpaque(userCtx).release()
  }
}

internal func streamDoneTrampoline(
  _ userCtx: UnsafeMutableRawPointer?,
  _ rawPromisePtr: UnsafeMutablePointer<a11_promise_unit_t>
) {
  let promise = A11PromiseUnit(owned: rawPromisePtr.pointee)
  guard let userCtx else {
    promise.settleAndDestroy(A11Status(code: .internal, message: "Missing stream done handler"))
    return
  }
  let box = Unmanaged<A11StreamDoneHandlerBox>.fromOpaque(userCtx).takeUnretainedValue()
  Task {
    var failure: A11Status? = nil
    do {
      try await box.handler()
    } catch {
      failure = statusFromSwiftError(error)
    }
    promise.settleAndDestroy(failure)
  }
}

internal func streamDoneDestroy(_ userCtx: UnsafeMutableRawPointer?) {
  if let userCtx {
    Unmanaged<A11StreamDoneHandlerBox>.fromOpaque(userCtx).release()
  }
}

internal func streamHandlerTrampoline(
  _ userCtx: UnsafeMutableRawPointer?,
  _ rawStreamPtr: UnsafeMutablePointer<a11_wire_stream_t>,
  _ rawPromisePtr: UnsafeMutablePointer<a11_promise_unit_t>
) {
  let promise = A11PromiseUnit(owned: rawPromisePtr.pointee)
  let stream = A11WireStream(owned: rawStreamPtr.pointee)
  guard let userCtx else {
    promise.settleAndDestroy(A11Status(code: .internal, message: "Missing stream handler"))
    return
  }
  let box = Unmanaged<A11StreamHandlerBox>.fromOpaque(userCtx).takeUnretainedValue()
  Task {
    var optStream: A11WireStream? = stream
    var failure: A11Status? = nil
    do {
      if let s = optStream {
        try await box.handler(s)
      }
    } catch {
      failure = statusFromSwiftError(error)
    }
    optStream = nil
    promise.settleAndDestroy(failure)
  }
}

internal func streamHandlerDestroy(_ userCtx: UnsafeMutableRawPointer?) {
  if let userCtx {
    Unmanaged<A11StreamHandlerBox>.fromOpaque(userCtx).release()
  }
}

internal func sessionStreamMessageTrampoline(
  _ userCtx: UnsafeMutableRawPointer?,
  _ rawSessionPtr: UnsafeMutablePointer<a11_session_t>,
  _ rawStreamPtr: UnsafeMutablePointer<a11_wire_stream_t>,
  _ hasMessage: Bool,
  _ rawMsgPtr: UnsafeMutablePointer<a11_wire_message_t>?,
  _ rawPromisePtr: UnsafeMutablePointer<a11_promise_unit_t>
) {
  let promise = A11PromiseUnit(owned: rawPromisePtr.pointee)
  let session = A11Session(owned: rawSessionPtr.pointee)
  let stream = A11WireStream(owned: rawStreamPtr.pointee)
  let msg = (hasMessage && rawMsgPtr != nil) ? A11WireMessage(owned: rawMsgPtr!.pointee) : nil
  guard let userCtx else {
    promise.settleAndDestroy(
      A11Status(code: .internal, message: "Missing session message handler")
    )
    return
  }
  let box = Unmanaged<A11SessionStreamMessageHandlerBox>.fromOpaque(userCtx).takeUnretainedValue()
  Task {
    var optSession: A11Session? = session
    var optStream: A11WireStream? = stream
    var optMsg = msg
    var failure: A11Status? = nil
    do {
      if let s = optSession, let st = optStream {
        try await box.handler(s, st, optMsg)
      }
    } catch {
      failure = statusFromSwiftError(error)
    }
    optMsg = nil
    optStream = nil
    optSession = nil
    promise.settleAndDestroy(failure)
  }
}

internal func sessionStreamMessageDestroy(_ userCtx: UnsafeMutableRawPointer?) {
  if let userCtx {
    Unmanaged<A11SessionStreamMessageHandlerBox>.fromOpaque(userCtx).release()
  }
}

internal func sessionStreamDoneTrampoline(
  _ userCtx: UnsafeMutableRawPointer?,
  _ rawSessionPtr: UnsafeMutablePointer<a11_session_t>,
  _ rawStreamPtr: UnsafeMutablePointer<a11_wire_stream_t>,
  _ rawPromisePtr: UnsafeMutablePointer<a11_promise_unit_t>
) {
  let promise = A11PromiseUnit(owned: rawPromisePtr.pointee)
  let session = A11Session(owned: rawSessionPtr.pointee)
  let stream = A11WireStream(owned: rawStreamPtr.pointee)
  guard let userCtx else {
    promise.settleAndDestroy(A11Status(code: .internal, message: "Missing session done handler"))
    return
  }
  let box = Unmanaged<A11SessionStreamDoneHandlerBox>.fromOpaque(userCtx).takeUnretainedValue()
  Task {
    var optSession: A11Session? = session
    var optStream: A11WireStream? = stream
    var failure: A11Status? = nil
    do {
      if let s = optSession, let st = optStream {
        try await box.handler(s, st)
      }
    } catch {
      failure = statusFromSwiftError(error)
    }
    optStream = nil
    optSession = nil
    promise.settleAndDestroy(failure)
  }
}

internal func sessionStreamDoneDestroy(_ userCtx: UnsafeMutableRawPointer?) {
  if let userCtx {
    Unmanaged<A11SessionStreamDoneHandlerBox>.fromOpaque(userCtx).release()
  }
}

internal func serviceConnectionTrampoline(
  _ userCtx: UnsafeMutableRawPointer?,
  _ rawSessionPtr: UnsafeMutablePointer<a11_session_t>,
  _ rawStreamPtr: UnsafeMutablePointer<a11_wire_stream_t>,
  _ rawPromisePtr: UnsafeMutablePointer<a11_promise_unit_t>
) {
  let promise = A11PromiseUnit(owned: rawPromisePtr.pointee)
  let session = A11Session(owned: rawSessionPtr.pointee)
  let stream = A11WireStream(owned: rawStreamPtr.pointee)
  guard let userCtx else {
    promise.settleAndDestroy(
      A11Status(code: .internal, message: "Missing service connection handler")
    )
    return
  }
  let box = Unmanaged<A11ServiceConnectionHandlerBox>.fromOpaque(userCtx).takeUnretainedValue()
  Task {
    var optSession: A11Session? = session
    var optStream: A11WireStream? = stream
    var failure: A11Status? = nil
    do {
      if let s = optSession, let st = optStream {
        try await box.handler(s, st)
      }
    } catch {
      failure = statusFromSwiftError(error)
    }
    optStream = nil
    optSession = nil
    promise.settleAndDestroy(failure)
  }
}

internal func serviceConnectionDestroy(_ userCtx: UnsafeMutableRawPointer?) {
  if let userCtx {
    Unmanaged<A11ServiceConnectionHandlerBox>.fromOpaque(userCtx).release()
  }
}

public final class A11WireStream: @unchecked Sendable {
  internal var raw: a11_wire_stream_t

  internal init(owned: a11_wire_stream_t) {
    self.raw = owned
  }

  deinit {
    a11_wire_stream_destroy(&raw)
  }

  public static func inProcessPair() throws -> (A11WireStream, A11WireStream) {
    var first = a11_wire_stream_t()
    var second = a11_wire_stream_t()
    try checkStatus(a11_in_process_wire_stream_create_pair(&first, &second))
    return (A11WireStream(owned: first), A11WireStream(owned: second))
  }

  public static func createInProcessPair() throws -> (A11WireStream, A11WireStream) {
    try inProcessPair()
  }

  public static func websocket(
    url: String,
    caPemFile: String = "",
    verifyPeer: Bool = true
  ) throws -> A11WireStream {
    var out = a11_wire_stream_t()
    try withCStringView(url) { uView in
      try withCStringView(caPemFile) { caView in
        try checkStatus(a11_websocket_wire_stream_create_client(uView, caView, verifyPeer, &out))
      }
    }
    return A11WireStream(owned: out)
  }

  public static func tcp(
    host: String,
    port: UInt16,
    compactEnvelopes: Bool = true
  ) throws -> A11WireStream {
    var out = a11_wire_stream_t()
    try withCStringView(host) { hView in
      try checkStatus(a11_tcp_wire_stream_create_client(hView, port, compactEnvelopes, &out))
    }
    return A11WireStream(owned: out)
  }

  public static func udp(
    host: String,
    port: UInt16,
    reliable: Bool = true,
    compactEnvelopes: Bool = true
  ) throws -> A11WireStream {
    var out = a11_wire_stream_t()
    try withCStringView(host) { hView in
      try checkStatus(
        a11_udp_wire_stream_create_client(hView, port, reliable, compactEnvelopes, &out)
      )
    }
    return A11WireStream(owned: out)
  }

  public static func httpSse(
    url: String,
    caPemFile: String = "",
    verifyPeer: Bool = true,
    streamedOutbound: Bool = false
  ) throws -> A11WireStream {
    var out = a11_wire_stream_t()
    try withCStringView(url) { uView in
      try withCStringView(caPemFile) { caView in
        try checkStatus(
          a11_http_sse_client_wire_stream_create(uView, caView, verifyPeer, streamedOutbound, &out)
        )
      }
    }
    return A11WireStream(owned: out)
  }

  public static func webrtc(
    identity: String,
    peerIdentity: String,
    signalling: A11SignallingService
  ) throws -> A11WireStream {
    var out = a11_wire_stream_t()
    try withCStringView(identity) { idView in
      try withCStringView(peerIdentity) { peerView in
        try checkStatus(
          a11_webrtc_wire_stream_create_client(idView, peerView, &signalling.raw, &out)
        )
      }
    }
    return A11WireStream(owned: out)
  }

  public func compressing(
    algorithm: A11CompressionAlgorithm = .auto,
    streaming: Bool = true
  ) throws -> A11WireStream {
    var out = a11_wire_stream_t()
    try checkStatus(a11_compressing_wire_stream_create(&raw, algorithm.rawValue, streaming, &out))
    return A11WireStream(owned: out)
  }

  public var id: String {
    (try? copyCString { dst, cap, outLen in
      a11_wire_stream_get_id_copy(&raw, dst, cap, outLen)
    }) ?? ""
  }

  public func send(_ message: A11WireMessage) throws {
    try checkStatus(a11_wire_stream_send(&raw, &message.raw))
  }

  public func start(
    onMessage: A11WireMessageHandler? = nil,
    onDone: A11StreamDoneHandler? = nil
  ) async throws {
    var fut = a11_future_unit_t()
    let msgFn: a11_on_wire_message_fn? = onMessage != nil ? wireMessageTrampoline : nil
    let msgCtx: UnsafeMutableRawPointer? = onMessage.map {
      Unmanaged.passRetained(A11WireMessageHandlerBox($0)).toOpaque()
    }
    let msgDestroy: a11_destroy_ctx_fn? = onMessage != nil ? wireMessageDestroy : nil

    let doneFn: a11_on_done_fn? = onDone != nil ? streamDoneTrampoline : nil
    let doneCtx: UnsafeMutableRawPointer? = onDone.map {
      Unmanaged.passRetained(A11StreamDoneHandlerBox($0)).toOpaque()
    }
    let doneDestroy: a11_destroy_ctx_fn? = onDone != nil ? streamDoneDestroy : nil

    try checkStatus(
      a11_wire_stream_start(&raw, msgFn, msgCtx, msgDestroy, doneFn, doneCtx, doneDestroy, &fut)
    )
    try await awaitFutureUnit(fut)
  }

  public func accept(
    onMessage: A11WireMessageHandler? = nil,
    onDone: A11StreamDoneHandler? = nil
  ) async throws {
    var fut = a11_future_unit_t()
    let msgFn: a11_on_wire_message_fn? = onMessage != nil ? wireMessageTrampoline : nil
    let msgCtx: UnsafeMutableRawPointer? = onMessage.map {
      Unmanaged.passRetained(A11WireMessageHandlerBox($0)).toOpaque()
    }
    let msgDestroy: a11_destroy_ctx_fn? = onMessage != nil ? wireMessageDestroy : nil

    let doneFn: a11_on_done_fn? = onDone != nil ? streamDoneTrampoline : nil
    let doneCtx: UnsafeMutableRawPointer? = onDone.map {
      Unmanaged.passRetained(A11StreamDoneHandlerBox($0)).toOpaque()
    }
    let doneDestroy: a11_destroy_ctx_fn? = onDone != nil ? streamDoneDestroy : nil

    try checkStatus(
      a11_wire_stream_accept(&raw, msgFn, msgCtx, msgDestroy, doneFn, doneCtx, doneDestroy, &fut)
    )
    try await awaitFutureUnit(fut)
  }

  public func halfClose() throws {
    try checkStatus(a11_wire_stream_half_close(&raw))
  }

  public func drainOutgoing() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_wire_stream_drain_outgoing(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public func abort(_ status: A11Status) throws {
    try status.withOwnedCStatus { cStatus in
      try checkStatus(a11_wire_stream_abort(&raw, cStatus))
    }
  }
}

public final class A11Session: @unchecked Sendable {
  internal var raw = a11_session_t()

  internal init(owned raw: a11_session_t) {
    self.raw = raw
  }

  public init(
    nodeMap: A11NodeMap? = nil,
    registry: A11ActionRegistry? = nil,
    onStreamMessage: A11SessionStreamMessageHandler? = nil,
    onStreamDone: A11SessionStreamDoneHandler? = nil
  ) throws {
    var tmp = a11_session_t()
    let nmCopy = nodeMap?.raw
    let regCopy = registry?.raw
    if onStreamMessage == nil && onStreamDone == nil {
      try withOptionalCPointer(nmCopy) { nmPtr in
        try withOptionalCPointer(regCopy) { regPtr in
          try checkStatus(a11_session_init(nmPtr, regPtr, nil, 0, &tmp))
        }
      }
    } else {
      try withOptionalCPointer(nmCopy) { nmPtr in
        try withOptionalCPointer(regCopy) { regPtr in
          let msgFn: a11_on_session_stream_message_fn? =
            onStreamMessage != nil ? sessionStreamMessageTrampoline : nil
          let msgCtx: UnsafeMutableRawPointer? = onStreamMessage.map {
            Unmanaged.passRetained(A11SessionStreamMessageHandlerBox($0)).toOpaque()
          }
          let msgDestroy: a11_destroy_ctx_fn? =
            onStreamMessage != nil ? sessionStreamMessageDestroy : nil

          let doneFn: a11_on_session_stream_done_fn? =
            onStreamDone != nil ? sessionStreamDoneTrampoline : nil
          let doneCtx: UnsafeMutableRawPointer? = onStreamDone.map {
            Unmanaged.passRetained(A11SessionStreamDoneHandlerBox($0)).toOpaque()
          }
          let doneDestroy: a11_destroy_ctx_fn? =
            onStreamDone != nil ? sessionStreamDoneDestroy : nil

          try checkStatus(
            a11_session_init_with_callbacks(
              nmPtr, regPtr, nil, 0,
              msgFn, msgCtx, msgDestroy,
              doneFn, doneCtx, doneDestroy,
              &tmp
            )
          )
        }
      }
    }
    self.raw = tmp
  }

  deinit {
    a11_session_destroy(&raw)
  }

  public var id: String {
    (try? copyCString { dst, cap, outLen in
      a11_session_get_id_copy(&raw, dst, cap, outLen)
    }) ?? ""
  }

  public func setDeadline(unixNanos: Int64) throws {
    try checkStatus(a11_session_set_deadline(&raw, a11_time_from_unix_nanos(unixNanos)))
  }

  public func addStream(_ stream: A11WireStream, accept: Bool = false) async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_session_add_stream(&raw, &stream.raw, accept, &fut))
    try await awaitFutureUnit(fut)
  }

  public func dispatchWireMessage(
    _ message: A11WireMessage,
    stream: A11WireStream? = nil
  ) async throws {
    var fut = a11_future_unit_t()
    let stCopy = stream?.raw
    try withOptionalCPointer(stCopy) { stPtr in
      try checkStatus(a11_session_dispatch_wire_message(&raw, &message.raw, stPtr, &fut))
    }
    try await awaitFutureUnit(fut)
  }

  public func halfClose() throws {
    try checkStatus(a11_session_half_close(&raw))
  }

  public func done() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_session_done(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public func abort(_ status: A11Status) throws {
    try status.withOwnedCStatus { cStatus in
      try checkStatus(a11_session_abort(&raw, cStatus))
    }
  }

  public func close() async throws {
    try halfClose()
    try await done()
  }
}

public final class A11SessionWithRecv: @unchecked Sendable {
  internal var raw = a11_session_with_recv_t()

  public init(
    nodeMap: A11NodeMap? = nil,
    registry: A11ActionRegistry? = nil
  ) throws {
    var tmp = a11_session_with_recv_t()
    let nmCopy = nodeMap?.raw
    let regCopy = registry?.raw
    try withOptionalCPointer(nmCopy) { nmPtr in
      try withOptionalCPointer(regCopy) { regPtr in
        try checkStatus(a11_session_with_recv_init(nmPtr, regPtr, &tmp))
      }
    }
    self.raw = tmp
  }

  deinit {
    a11_session_with_recv_destroy(&raw)
  }

  public func addStream(_ stream: A11WireStream, accept: Bool = false) async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_session_with_recv_add_stream(&raw, &stream.raw, accept, &fut))
    try await awaitFutureUnit(fut)
  }

  public func send(_ message: A11WireMessage) throws {
    try checkStatus(a11_session_with_recv_send(&raw, &message.raw))
  }

  public func recv() async throws -> A11WireMessage? {
    var fut = a11_future_optional_wire_message_t()
    try checkStatus(a11_session_with_recv_recv(&raw, &fut))
    return try await awaitFutureOptionalWireMessage(fut)
  }

  public func halfClose() throws {
    try checkStatus(a11_session_with_recv_half_close(&raw))
  }

  public func done() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_session_with_recv_done(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public func close() async throws {
    try halfClose()
    try await done()
  }
}

public final class A11Service: @unchecked Sendable {
  internal var raw = a11_service_t()

  public init(
    registry: A11ActionRegistry,
    sharedNodeMap: A11NodeMap? = nil,
    autoHalfCloseOnPeerClose: Bool = true,
    onConnection: A11ServiceConnectionHandler? = nil,
    onStreamMessage: A11SessionStreamMessageHandler? = nil,
    onStreamDone: A11SessionStreamDoneHandler? = nil
  ) throws {
    let nmCopy = sharedNodeMap?.raw
    if onConnection == nil && onStreamMessage == nil && onStreamDone == nil {
      try withOptionalCPointer(nmCopy) { nmPtr in
        try checkStatus(a11_service_init(&registry.raw, nmPtr, autoHalfCloseOnPeerClose, &raw))
      }
    } else {
      try withOptionalCPointer(nmCopy) { nmPtr in
        let connFn: a11_on_service_connection_fn? =
          onConnection != nil ? serviceConnectionTrampoline : nil
        let connCtx: UnsafeMutableRawPointer? = onConnection.map {
          Unmanaged.passRetained(A11ServiceConnectionHandlerBox($0)).toOpaque()
        }
        let connDestroy: a11_destroy_ctx_fn? =
          onConnection != nil ? serviceConnectionDestroy : nil

        let msgFn: a11_on_session_stream_message_fn? =
          onStreamMessage != nil ? sessionStreamMessageTrampoline : nil
        let msgCtx: UnsafeMutableRawPointer? = onStreamMessage.map {
          Unmanaged.passRetained(A11SessionStreamMessageHandlerBox($0)).toOpaque()
        }
        let msgDestroy: a11_destroy_ctx_fn? =
          onStreamMessage != nil ? sessionStreamMessageDestroy : nil

        let doneFn: a11_on_session_stream_done_fn? =
          onStreamDone != nil ? sessionStreamDoneTrampoline : nil
        let doneCtx: UnsafeMutableRawPointer? = onStreamDone.map {
          Unmanaged.passRetained(A11SessionStreamDoneHandlerBox($0)).toOpaque()
        }
        let doneDestroy: a11_destroy_ctx_fn? =
          onStreamDone != nil ? sessionStreamDoneDestroy : nil

        try checkStatus(
          a11_service_init_with_callbacks(
            &registry.raw, nmPtr, autoHalfCloseOnPeerClose,
            connFn, connCtx, connDestroy,
            msgFn, msgCtx, msgDestroy,
            doneFn, doneCtx, doneDestroy,
            &raw
          )
        )
      }
    }
  }

  deinit {
    a11_service_destroy(&raw)
  }

  public func serve(_ stream: A11WireStream, accept: Bool = true) async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_service_serve(&raw, &stream.raw, accept, &fut))
    try await awaitFutureUnit(fut)
  }

  public func describe(actionName: String = "", query: String = "") throws -> String {
    try withCStringView(actionName) { aView in
      try withCStringView(query) { qView in
        try copyCString { dst, cap, outLen in
          a11_service_describe_copy(&raw, aView, qView, dst, cap, outLen)
        }
      }
    }
  }

  public var sessionCount: Int { a11_service_session_count(&raw) }

  public func stopAccepting() throws {
    try checkStatus(a11_service_stop_accepting(&raw))
  }

  public func abort(_ status: A11Status) throws {
    try status.withOwnedCStatus { cStatus in
      try checkStatus(a11_service_abort(&raw, cStatus))
    }
  }
}

public typealias A11WebSocketWireServer = A11WebSocketServer
public typealias A11TcpWireServer = A11TcpServer
public typealias A11UdpWireServer = A11UdpServer

public final class A11WebSocketServer: @unchecked Sendable {
  private var service: A11Service?
  private var raw = a11_websocket_wire_server_t()
  public let port: UInt16

  public init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    service: A11Service,
    certPemFile: String = "",
    keyPemFile: String = ""
  ) throws {
    var tmp = a11_websocket_wire_server_t()
    var boundPort: UInt16 = 0
    try withCStringView(host) { hView in
      try withCStringView(certPemFile) { cView in
        try withCStringView(keyPemFile) { kView in
          try checkStatus(
            a11_websocket_wire_server_create(
              &service.raw, hView, port, cView, kView, &tmp, &boundPort
            )
          )
        }
      }
    }
    self.service = service
    self.raw = tmp
    self.port = boundPort
  }

  public convenience init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    registry: A11ActionRegistry,
    nodeMap: A11NodeMap? = nil,
    certPemFile: String = "",
    keyPemFile: String = ""
  ) throws {
    let svc = try A11Service(registry: registry, sharedNodeMap: nodeMap)
    try self.init(
      host: host, port: port, service: svc, certPemFile: certPemFile, keyPemFile: keyPemFile
    )
  }

  public init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    certPemFile: String = "",
    keyPemFile: String = "",
    onStream: @escaping A11StreamHandler
  ) throws {
    var tmp = a11_websocket_wire_server_t()
    var boundPort: UInt16 = 0
    let box = A11StreamHandlerBox(onStream)
    try withCStringView(host) { hView in
      try withCStringView(certPemFile) { cView in
        try withCStringView(keyPemFile) { kView in
          let ctx = Unmanaged.passRetained(box).toOpaque()
          try checkStatus(
            a11_websocket_wire_server_create_with_handler(
              hView, port, cView, kView,
              streamHandlerTrampoline, ctx, streamHandlerDestroy,
              &tmp, &boundPort
            )
          )
        }
      }
    }
    self.service = nil
    self.raw = tmp
    self.port = boundPort
  }

  deinit {
    var st = a11_websocket_wire_server_stop(&raw)
    if !a11_status_is_ok(st) { a11_status_destroy(&st) }
    a11_websocket_wire_server_destroy(&raw)
  }

  public func stop() throws {
    try checkStatus(a11_websocket_wire_server_stop(&raw))
  }
}

public final class A11TcpServer: @unchecked Sendable {
  private var service: A11Service?
  private var raw = a11_tcp_wire_server_t()
  public let port: UInt16

  public init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    service: A11Service,
    compactEnvelopes: Bool = true
  ) throws {
    var tmp = a11_tcp_wire_server_t()
    var boundPort: UInt16 = 0
    try withCStringView(host) { hView in
      try checkStatus(
        a11_tcp_wire_server_create(&service.raw, hView, port, compactEnvelopes, &tmp, &boundPort)
      )
    }
    self.service = service
    self.raw = tmp
    self.port = boundPort
  }

  public convenience init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    registry: A11ActionRegistry,
    nodeMap: A11NodeMap? = nil,
    compactEnvelopes: Bool = true
  ) throws {
    let svc = try A11Service(registry: registry, sharedNodeMap: nodeMap)
    try self.init(host: host, port: port, service: svc, compactEnvelopes: compactEnvelopes)
  }

  public init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    compactEnvelopes: Bool = true,
    onStream: @escaping A11StreamHandler
  ) throws {
    var tmp = a11_tcp_wire_server_t()
    var boundPort: UInt16 = 0
    let box = A11StreamHandlerBox(onStream)
    try withCStringView(host) { hView in
      let ctx = Unmanaged.passRetained(box).toOpaque()
      try checkStatus(
        a11_tcp_wire_server_create_with_handler(
          hView, port, compactEnvelopes,
          streamHandlerTrampoline, ctx, streamHandlerDestroy,
          &tmp, &boundPort
        )
      )
    }
    self.service = nil
    self.raw = tmp
    self.port = boundPort
  }

  deinit {
    var st = a11_tcp_wire_server_stop(&raw)
    if !a11_status_is_ok(st) { a11_status_destroy(&st) }
    a11_tcp_wire_server_destroy(&raw)
  }

  public func stop() throws {
    try checkStatus(a11_tcp_wire_server_stop(&raw))
  }
}

public final class A11UdpServer: @unchecked Sendable {
  private var service: A11Service?
  private var raw = a11_udp_wire_server_t()
  public let port: UInt16

  public init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    service: A11Service,
    reliable: Bool = true,
    compactEnvelopes: Bool = true
  ) throws {
    var tmp = a11_udp_wire_server_t()
    var boundPort: UInt16 = 0
    try withCStringView(host) { hView in
      try checkStatus(
        a11_udp_wire_server_create(
          &service.raw, hView, port, reliable, compactEnvelopes, &tmp, &boundPort
        )
      )
    }
    self.service = service
    self.raw = tmp
    self.port = boundPort
  }

  public convenience init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    registry: A11ActionRegistry,
    nodeMap: A11NodeMap? = nil,
    reliable: Bool = true,
    compactEnvelopes: Bool = true
  ) throws {
    let svc = try A11Service(registry: registry, sharedNodeMap: nodeMap)
    try self.init(
      host: host, port: port, service: svc, reliable: reliable, compactEnvelopes: compactEnvelopes
    )
  }

  public init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    reliable: Bool = true,
    compactEnvelopes: Bool = true,
    onStream: @escaping A11StreamHandler
  ) throws {
    var tmp = a11_udp_wire_server_t()
    var boundPort: UInt16 = 0
    let box = A11StreamHandlerBox(onStream)
    try withCStringView(host) { hView in
      let ctx = Unmanaged.passRetained(box).toOpaque()
      try checkStatus(
        a11_udp_wire_server_create_with_handler(
          hView, port, reliable, compactEnvelopes,
          streamHandlerTrampoline, ctx, streamHandlerDestroy,
          &tmp, &boundPort
        )
      )
    }
    self.service = nil
    self.raw = tmp
    self.port = boundPort
  }

  deinit {
    var st = a11_udp_wire_server_stop(&raw)
    if !a11_status_is_ok(st) { a11_status_destroy(&st) }
    a11_udp_wire_server_destroy(&raw)
  }

  public func stop() throws {
    try checkStatus(a11_udp_wire_server_stop(&raw))
  }
}

public struct A11HttpResponse: Sendable {
  public let statusCode: Int32
  public let body: A11Buffer
  public let protocolName: String
}

private func withPinnedHeaderPairs<R>(
  _ headers: [(String, String)],
  index: Int,
  out: UnsafeMutableBufferPointer<a11_kv_string_t>,
  _ body: (UnsafeBufferPointer<a11_kv_string_t>) throws -> R
) rethrows -> R {
  if index == headers.count {
    return try body(UnsafeBufferPointer(out))
  }
  let (key, val) = headers[index]
  return try withCStringView(key) { kView in
    try withCStringView(val) { vView in
      out[index] = a11_kv_string_t(key: kView, value: vView)
      return try withPinnedHeaderPairs(headers, index: index + 1, out: out, body)
    }
  }
}

public final class A11Http2Client: @unchecked Sendable {
  internal var raw: a11_http2_client_t

  internal init(owned raw: a11_http2_client_t) {
    self.raw = raw
  }

  deinit {
    a11_http2_client_destroy(&raw)
  }

  public static func connect(
    url: String,
    protocolPreference: A11HttpProtocolPreference = .auto,
    caPemFile: String = "",
    verifyPeer: Bool = true
  ) async throws -> A11Http2Client {
    var fut = a11_future_http2_client_t()
    try withCStringView(url) { uView in
      try withCStringView(caPemFile) { caView in
        try checkStatus(
          a11_http2_client_connect_url(
            uView, protocolPreference.rawValue, caView, verifyPeer, &fut
          )
        )
      }
    }
    return try await awaitFutureHttp2Client(fut, cancelOnTaskCancel: true)
  }

  public var protocolName: String {
    (try? copyCString { dst, cap, outLen in
      a11_http2_client_protocol_copy(&raw, dst, cap, outLen)
    }) ?? ""
  }

  public func request(
    method: String = "GET",
    path: String = "/",
    headers: [(String, String)] = [],
    body: Data = Data(),
    timeoutNanos: Int64 = 15_000_000_000
  ) throws -> A11HttpResponse {
    var resp = a11_http_response_t()
    try withCStringView(method) { mView in
      try withCStringView(path) { pView in
        try withCBytesView(body) { bView in
          if headers.isEmpty {
            try checkStatus(
              a11_http2_client_request(&raw, mView, pView, nil, 0, bView, timeoutNanos, &resp)
            )
          } else {
            try withUnsafeTemporaryAllocation(of: a11_kv_string_t.self, capacity: headers.count) { buf in
              try withPinnedHeaderPairs(headers, index: 0, out: buf) { pinned in
                try checkStatus(
                  a11_http2_client_request(
                    &raw, mView, pView, pinned.baseAddress, pinned.count, bView, timeoutNanos, &resp
                  )
                )
              }
            }
          }
        }
      }
    }
    let proto = stringFromView(a11_owned_string_view(&resp.protocol))
    a11_owned_string_destroy(&resp.protocol)
    return A11HttpResponse(
      statusCode: resp.status_code,
      body: A11Buffer(owned: resp.body),
      protocolName: proto
    )
  }

  public func close() throws {
    try checkStatus(a11_http2_client_close(&raw))
  }
}
