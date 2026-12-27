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

public typealias A11ActionHandler = @Sendable (A11Action) async throws -> Void

private final class A11ActionHandlerBox: @unchecked Sendable {
  let handler: A11ActionHandler
  init(_ handler: @escaping A11ActionHandler) {
    self.handler = handler
  }
}

private final class A11PromiseUnitBox: @unchecked Sendable {
  private var raw: a11_promise_unit_t
  private var destroyed = false

  init(owned raw: a11_promise_unit_t) {
    self.raw = raw
  }

  func settleAndDestroy(_ error: A11Status?) {
    guard !destroyed else { return }
    var err: a11_status_t
    if let error, !error.isOK {
      err = error.withOwnedCStatus { cStatus in
        a11_promise_unit_set_status(&raw, cStatus)
      }
    } else {
      err = a11_promise_unit_set_ok(&raw)
    }
    if !a11_status_is_ok(err) {
      a11_status_destroy(&err)
    }
    destroyed = true
    a11_promise_unit_destroy(&raw)
  }

  deinit {
    if !destroyed {
      a11_promise_unit_destroy(&raw)
    }
  }
}

public struct A11PortSpec: Sendable, Equatable {
  public let name: String
  public let type: String
  public let required: Bool
  public let unary: Bool

  public init(name: String, type: String, required: Bool = false, unary: Bool = false) {
    self.name = name
    self.type = type
    self.required = required
    self.unary = unary
  }
}

public struct A11ActionSchema: Sendable, Equatable {
  public let name: String
  public let description: String
  public let inputs: [A11PortSpec]
  public let outputs: [A11PortSpec]

  public init(
    name: String,
    description: String = "",
    inputs: [A11PortSpec] = [],
    outputs: [A11PortSpec] = []
  ) {
    self.name = name
    self.description = description
    self.inputs = inputs
    self.outputs = outputs
  }

  internal func withCSchema<R>(_ body: (UnsafePointer<a11_action_schema_t>) throws -> R) throws -> R {
    var raw = a11_action_schema_t()
    try withCStringView(name) { nView in
      try withCStringView(description) { dView in
        try checkStatus(a11_action_schema_init(nView, dView, &raw))
      }
    }
    defer { a11_action_schema_destroy(&raw) }
    for port in inputs {
      try withCStringView(port.name) { pn in
        try withCStringView(port.type) { pt in
          try checkStatus(a11_action_schema_add_input(&raw, pn, pt, port.required, port.unary))
        }
      }
    }
    for port in outputs {
      try withCStringView(port.name) { pn in
        try withCStringView(port.type) { pt in
          try checkStatus(a11_action_schema_add_output(&raw, pn, pt, port.required, port.unary))
        }
      }
    }
    return try withUnsafePointer(to: raw) { try body($0) }
  }
}

public final class A11ActionRegistry: @unchecked Sendable {
  public typealias Handler = A11ActionHandler

  internal var raw = a11_action_registry_t()

  public init() throws {
    try checkStatus(a11_action_registry_init(&raw))
  }

  deinit {
    a11_action_registry_destroy(&raw)
  }

  public func register(
    schema: A11ActionSchema,
    handler: @escaping Handler
  ) throws {
    let box = A11ActionHandlerBox(handler)
    try schema.withCSchema { cSchema in
      let ctx = Unmanaged.passRetained(box).toOpaque()
      try checkStatus(
        a11_action_registry_register_handler(
          &raw,
          cSchema,
          { userCtx, rawActionPtr, rawPromisePtr in
            let promiseBox = A11PromiseUnitBox(owned: rawPromisePtr.pointee)
            guard let userCtx else {
              var act = rawActionPtr.pointee
              a11_action_destroy(&act)
              promiseBox.settleAndDestroy(
                A11Status(code: .internal, message: "Missing Swift action handler context")
              )
              return
            }
            let handlerBox = Unmanaged<A11ActionHandlerBox>
              .fromOpaque(userCtx).takeUnretainedValue()
            let action = A11Action(owned: rawActionPtr.pointee)
            Task {
              var failure: A11Status? = nil
              do {
                try await handlerBox.handler(action)
              } catch let status as A11Status {
                failure = status
              } catch is CancellationError {
                failure = A11Status(code: .cancelled, message: "Swift task cancelled")
              } catch {
                failure = A11Status(code: .internal, message: String(describing: error))
              }
              action.destroyNow()
              promiseBox.settleAndDestroy(failure)
            }
          },
          ctx,
          { userCtx in
            if let userCtx {
              Unmanaged<A11ActionHandlerBox>.fromOpaque(userCtx).release()
            }
          }
        )
      )
    }
  }

  public func registerFlowStdlib(rootDir: String = "", writable: Bool = false) throws {
    try withCStringView(rootDir) { rView in
      try checkStatus(a11_register_flow_actions(&raw, rView, writable))
    }
  }

  public func unregister(_ actionName: String) throws {
    try withCStringView(actionName) { view in
      try checkStatus(a11_action_registry_unregister(&raw, view))
    }
  }

  public func isRegistered(_ actionName: String) -> Bool {
    withCStringView(actionName) { view in
      a11_action_registry_is_registered(&raw, view)
    }
  }

  public func makeAction(
    name: String,
    id: String = "",
    nodeMap: A11NodeMap? = nil,
    stream: A11WireStream? = nil,
    session: A11Session? = nil
  ) throws -> A11Action {
    var out = a11_action_t()
    try withCStringView(name) { nView in
      try withCStringView(id) { idView in
        let nmCopy = nodeMap?.raw
        let stCopy = stream?.raw
        let sessCopy = session?.raw
        try withOptionalCPointer(nmCopy) { nmPtr in
          try withOptionalCPointer(stCopy) { stPtr in
            try withOptionalCPointer(sessCopy) { sessPtr in
              try checkStatus(
                a11_action_registry_make_action(
                  &raw, nView, idView, nmPtr, stPtr, sessPtr, &out
                )
              )
            }
          }
        }
      }
    }
    return A11Action(owned: out)
  }
}

public final class A11Action: @unchecked Sendable {
  internal var raw: a11_action_t

  internal init(owned: a11_action_t) {
    self.raw = owned
  }

  internal func destroyNow() {
    a11_action_destroy(&raw)
  }

  deinit {
    a11_action_destroy(&raw)
  }

  public var id: String {
    (try? copyCString { dst, cap, outLen in
      a11_action_get_id_copy(&raw, dst, cap, outLen)
    }) ?? ""
  }

  public var name: String {
    (try? copyCString { dst, cap, outLen in
      a11_action_get_name_copy(&raw, dst, cap, outLen)
    }) ?? ""
  }

  public func input(_ portName: String) throws -> A11Node {
    var out = a11_async_node_t()
    try withCStringView(portName) { view in
      try checkStatus(a11_action_get_input(&raw, view, &out))
    }
    return A11Node(owned: out)
  }

  public func output(_ portName: String) throws -> A11Node {
    var out = a11_async_node_t()
    try withCStringView(portName) { view in
      try checkStatus(a11_action_get_output(&raw, view, &out))
    }
    return A11Node(owned: out)
  }

  public func run() async throws {
    try checkStatus(a11_action_run(&raw))
  }

  public func call() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_action_call(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public func waitForDispatch() async throws -> A11Status {
    var fut = a11_future_status_t()
    try checkStatus(a11_action_wait_for_dispatch(&raw, &fut))
    return try await awaitFutureStatus(fut)
  }

  public func wait() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_action_wait(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public func waitForCleanup() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_action_wait_for_cleanup(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public func cancel() throws {
    try checkStatus(a11_action_cancel(&raw))
  }
}

internal func withOptionalCPointer<T, R>(
  _ value: T?,
  _ body: (UnsafePointer<T>?) throws -> R
) rethrows -> R {
  if let value {
    return try withUnsafePointer(to: value) { try body($0) }
  }
  return try body(nil)
}
