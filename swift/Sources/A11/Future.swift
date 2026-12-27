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
#if canImport(os)
import os
#endif

internal struct A11Unit: Sendable {}

/// Bridges a pending `a11::Future<T>` directly to Swift concurrency via `on_ready`.
///
/// The C future handle lives in heap storage accessed through an immutable pointer
/// so concurrent `on_ready` registration and `onCancel` cancellation never violate
/// Swift exclusivity. Every initialized future handle is destroyed exactly once,
/// and the lock is never held across C callbacks or continuation resumption.
internal final class A11FutureWaiter<Raw, Value: Sendable>: @unchecked Sendable {
  #if canImport(os)
  private struct Storage {
    var lock = os_unfair_lock()
    var raw: Raw
  }
  private let storage: UnsafeMutablePointer<Storage>
  private var rawPtr: UnsafeMutablePointer<Raw> { storage.pointer(to: \.raw)! }
  #else
  private let lock = NSLock()
  private let rawPtr: UnsafeMutablePointer<Raw>
  #endif
  private let destroyFn: @Sendable (UnsafeMutablePointer<Raw>) -> Void
  private let cancelFn: (@Sendable (UnsafePointer<Raw>) -> a11_status_t)?

  private var rawUsers: Int = 0
  private var wantsDestroy: Bool = false
  private var rawDestroyed: Bool = false

  private var continuation: UnsafeContinuation<Value, Error>?
  private var result: Result<Value, Error>?
  private var cancelled: Bool = false

  init(
    owned raw: Raw,
    destroy: @escaping @Sendable (UnsafeMutablePointer<Raw>) -> Void,
    cancel: (@Sendable (UnsafePointer<Raw>) -> a11_status_t)?
  ) {
    #if canImport(os)
    let ptr = UnsafeMutablePointer<Storage>.allocate(capacity: 1)
    ptr.initialize(to: Storage(raw: raw))
    self.storage = ptr
    #else
    let ptr = UnsafeMutablePointer<Raw>.allocate(capacity: 1)
    ptr.initialize(to: raw)
    self.rawPtr = ptr
    #endif
    self.destroyFn = destroy
    self.cancelFn = cancel
  }

  deinit {
    if !rawDestroyed {
      rawDestroyed = true
      destroyFn(rawPtr)
    }
    #if canImport(os)
    storage.deinitialize(count: 1)
    storage.deallocate()
    #else
    rawPtr.deinitialize(count: 1)
    rawPtr.deallocate()
    #endif
  }

  @inline(__always)
  private func withLock<R>(_ body: () -> R) -> R {
    #if canImport(os)
    let lockPtr = storage.pointer(to: \.lock)!
    os_unfair_lock_lock(lockPtr)
    defer { os_unfair_lock_unlock(lockPtr) }
    return body()
    #else
    return lock.withLock(body)
    #endif
  }

  private func endRawUse() {
    let shouldDestroy: Bool = withLock {
      rawUsers -= 1
      if wantsDestroy && rawUsers == 0 && !rawDestroyed {
        rawDestroyed = true
        return true
      }
      return false
    }
    if shouldDestroy {
      destroyFn(rawPtr)
    }
  }

  private func requestDestroyRaw() {
    let shouldDestroy: Bool = withLock {
      wantsDestroy = true
      if rawUsers == 0 && !rawDestroyed {
        rawDestroyed = true
        return true
      }
      return false
    }
    if shouldDestroy {
      destroyFn(rawPtr)
    }
  }

  func complete(_ res: Result<Value, Error>) {
    let contToResume: UnsafeContinuation<Value, Error>? = withLock {
      if cancelled {
        return nil
      }
      if let cont = continuation {
        continuation = nil
        return cont
      }
      result = res
      return nil
    }
    contToResume?.resume(with: res)
  }

  func cancel() {
    var shouldCancelRaw = false
    let contToResume: UnsafeContinuation<Value, Error>? = withLock {
      if cancelled { return nil }
      cancelled = true
      result = nil
      if cancelFn != nil && !wantsDestroy && !rawDestroyed {
        rawUsers += 1
        shouldCancelRaw = true
      }
      let cont = continuation
      continuation = nil
      return cont
    }
    if shouldCancelRaw, let cancelFn {
      var err = cancelFn(UnsafePointer(rawPtr))
      if !a11_status_is_ok(err) {
        a11_status_destroy(&err)
      }
      endRawUse()
    }
    contToResume?.resume(throwing: CancellationError())
  }

  func awaitValue(
    registerOnReady: @Sendable (UnsafePointer<Raw>, UnsafeMutableRawPointer) -> Void
  ) async throws -> Value {
    defer { requestDestroyRaw() }
    return try await withTaskCancellationHandler {
      try await withUnsafeThrowingContinuation { (cont: UnsafeContinuation<Value, Error>) in
        let shouldAttach: Bool = withLock {
          if cancelled { return false }
          rawUsers += 1
          return true
        }
        if !shouldAttach {
          cont.resume(throwing: CancellationError())
          return
        }
        let ctx = Unmanaged.passRetained(self).toOpaque()
        registerOnReady(UnsafePointer(rawPtr), ctx)
        endRawUse()

        let immediate: Result<Value, Error>? = withLock {
          if cancelled {
            result = nil
            return .failure(CancellationError())
          }
          if let done = result {
            result = nil
            return done
          }
          continuation = cont
          return nil
        }
        if let immediate {
          cont.resume(with: immediate)
        }
      }
    } onCancel: {
      self.cancel()
    }
  }
}

internal func awaitFutureUnit(
  _ future: a11_future_unit_t,
  cancelOnTaskCancel: Bool = false
) async throws {
  var raw = future
  var status = a11_status_t(_opaque: 0)
  if a11_future_unit_try_get(&raw, &status) {
    a11_future_unit_destroy(&raw)
    try checkStatus(status)
    return
  }
  let cancelFn: (@Sendable (UnsafePointer<a11_future_unit_t>) -> a11_status_t)? =
    cancelOnTaskCancel ? { @Sendable ptr in a11_future_unit_cancel(ptr) } : nil
  let waiter = A11FutureWaiter<a11_future_unit_t, A11Unit>(
    owned: raw,
    destroy: { a11_future_unit_destroy($0) },
    cancel: cancelFn
  )
  _ = try await waiter.awaitValue { ptr, ctx in
    a11_future_unit_on_ready(
      ptr,
      { userCtx, st in
        guard let userCtx else {
          var s = st
          if !a11_status_is_ok(s) { a11_status_destroy(&s) }
          return
        }
        let w = Unmanaged<A11FutureWaiter<a11_future_unit_t, A11Unit>>
          .fromOpaque(userCtx).takeRetainedValue()
        if !a11_status_is_ok(st) {
          w.complete(.failure(A11Status.consume(st)))
        } else {
          w.complete(.success(A11Unit()))
        }
      },
      ctx
    )
  }
}

internal func awaitFutureStatus(
  _ future: a11_future_status_t,
  cancelOnTaskCancel: Bool = false
) async throws -> A11Status {
  var raw = future
  var outer = a11_status_t(_opaque: 0)
  var inner = a11_status_t(_opaque: 0)
  if a11_future_status_try_get(&raw, &outer, &inner) {
    a11_future_status_destroy(&raw)
    if !a11_status_is_ok(outer) {
      if !a11_status_is_ok(inner) {
        a11_status_destroy(&inner)
      }
      throw A11Status.consume(outer)
    }
    return A11Status.consume(inner)
  }
  let cancelFn: (@Sendable (UnsafePointer<a11_future_status_t>) -> a11_status_t)? =
    cancelOnTaskCancel ? { @Sendable ptr in a11_future_status_cancel(ptr) } : nil
  let waiter = A11FutureWaiter<a11_future_status_t, A11Status>(
    owned: raw,
    destroy: { a11_future_status_destroy($0) },
    cancel: cancelFn
  )
  return try await waiter.awaitValue { ptr, ctx in
    a11_future_status_on_ready(
      ptr,
      { userCtx, outerSt, innerSt in
        guard let userCtx else {
          var o = outerSt
          var i = innerSt
          if !a11_status_is_ok(o) { a11_status_destroy(&o) }
          if !a11_status_is_ok(i) { a11_status_destroy(&i) }
          return
        }
        let w = Unmanaged<A11FutureWaiter<a11_future_status_t, A11Status>>
          .fromOpaque(userCtx).takeRetainedValue()
        if !a11_status_is_ok(outerSt) {
          var i = innerSt
          if !a11_status_is_ok(i) { a11_status_destroy(&i) }
          w.complete(.failure(A11Status.consume(outerSt)))
        } else {
          w.complete(.success(A11Status.consume(innerSt)))
        }
      },
      ctx
    )
  }
}

internal func awaitFutureInt64(
  _ future: a11_future_int64_t,
  cancelOnTaskCancel: Bool = false
) async throws -> Int64 {
  var raw = future
  var status = a11_status_t(_opaque: 0)
  var value: Int64 = 0
  if a11_future_int64_try_get(&raw, &status, &value) {
    a11_future_int64_destroy(&raw)
    try checkStatus(status)
    return value
  }
  let cancelFn: (@Sendable (UnsafePointer<a11_future_int64_t>) -> a11_status_t)? =
    cancelOnTaskCancel ? { @Sendable ptr in a11_future_int64_cancel(ptr) } : nil
  let waiter = A11FutureWaiter<a11_future_int64_t, Int64>(
    owned: raw,
    destroy: { a11_future_int64_destroy($0) },
    cancel: cancelFn
  )
  return try await waiter.awaitValue { ptr, ctx in
    a11_future_int64_on_ready(
      ptr,
      { userCtx, st, val in
        guard let userCtx else {
          var s = st
          if !a11_status_is_ok(s) { a11_status_destroy(&s) }
          return
        }
        let w = Unmanaged<A11FutureWaiter<a11_future_int64_t, Int64>>
          .fromOpaque(userCtx).takeRetainedValue()
        if !a11_status_is_ok(st) {
          w.complete(.failure(A11Status.consume(st)))
        } else {
          w.complete(.success(val))
        }
      },
      ctx
    )
  }
}

internal func awaitFutureOptionalChunk(
  _ future: a11_future_optional_chunk_t,
  cancelOnTaskCancel: Bool = false
) async throws -> A11Chunk? {
  var raw = future
  var status = a11_status_t(_opaque: 0)
  var hasValue = false
  var chunkRaw = a11_chunk_t()
  if a11_future_optional_chunk_try_take(&raw, &status, &hasValue, &chunkRaw) {
    a11_future_optional_chunk_destroy(&raw)
    if !a11_status_is_ok(status) {
      if hasValue {
        a11_chunk_destroy(&chunkRaw)
      }
      throw A11Status.consume(status)
    }
    return hasValue ? A11Chunk(owned: chunkRaw) : nil
  }
  let cancelFn: (@Sendable (UnsafePointer<a11_future_optional_chunk_t>) -> a11_status_t)? =
    cancelOnTaskCancel ? { @Sendable ptr in a11_future_optional_chunk_cancel(ptr) } : nil
  let waiter = A11FutureWaiter<a11_future_optional_chunk_t, A11Chunk?>(
    owned: raw,
    destroy: { a11_future_optional_chunk_destroy($0) },
    cancel: cancelFn
  )
  return try await waiter.awaitValue { ptr, ctx in
    a11_future_optional_chunk_on_ready(
      ptr,
      { userCtx, st, hasVal, chunkPtr in
        guard let userCtx else {
          var s = st
          if !a11_status_is_ok(s) { a11_status_destroy(&s) }
          if hasVal, let chunkPtr { a11_chunk_destroy(chunkPtr) }
          return
        }
        let w = Unmanaged<A11FutureWaiter<a11_future_optional_chunk_t, A11Chunk?>>
          .fromOpaque(userCtx).takeRetainedValue()
        if !a11_status_is_ok(st) {
          if hasVal, let chunkPtr { a11_chunk_destroy(chunkPtr) }
          w.complete(.failure(A11Status.consume(st)))
        } else if hasVal, let chunkPtr {
          w.complete(.success(A11Chunk(owned: chunkPtr.pointee)))
        } else {
          w.complete(.success(nil))
        }
      },
      ctx
    )
  }
}

internal func awaitFutureOptionalWireMessage(
  _ future: a11_future_optional_wire_message_t,
  cancelOnTaskCancel: Bool = false
) async throws -> A11WireMessage? {
  var raw = future
  var status = a11_status_t(_opaque: 0)
  var hasValue = false
  var msgRaw = a11_wire_message_t()
  if a11_future_optional_wire_message_try_take(&raw, &status, &hasValue, &msgRaw) {
    a11_future_optional_wire_message_destroy(&raw)
    if !a11_status_is_ok(status) {
      if hasValue {
        a11_wire_message_destroy(&msgRaw)
      }
      throw A11Status.consume(status)
    }
    return hasValue ? A11WireMessage(owned: msgRaw) : nil
  }
  let cancelFn: (@Sendable (UnsafePointer<a11_future_optional_wire_message_t>) -> a11_status_t)? =
    cancelOnTaskCancel
      ? { @Sendable ptr in a11_future_optional_wire_message_cancel(ptr) }
      : nil
  let waiter = A11FutureWaiter<a11_future_optional_wire_message_t, A11WireMessage?>(
    owned: raw,
    destroy: { a11_future_optional_wire_message_destroy($0) },
    cancel: cancelFn
  )
  return try await waiter.awaitValue { ptr, ctx in
    a11_future_optional_wire_message_on_ready(
      ptr,
      { userCtx, st, hasVal, msgPtr in
        guard let userCtx else {
          var s = st
          if !a11_status_is_ok(s) { a11_status_destroy(&s) }
          if hasVal, let msgPtr { a11_wire_message_destroy(msgPtr) }
          return
        }
        let w = Unmanaged<A11FutureWaiter<a11_future_optional_wire_message_t, A11WireMessage?>>
          .fromOpaque(userCtx).takeRetainedValue()
        if !a11_status_is_ok(st) {
          if hasVal, let msgPtr { a11_wire_message_destroy(msgPtr) }
          w.complete(.failure(A11Status.consume(st)))
        } else if hasVal, let msgPtr {
          w.complete(.success(A11WireMessage(owned: msgPtr.pointee)))
        } else {
          w.complete(.success(nil))
        }
      },
      ctx
    )
  }
}

internal func awaitFutureSemaphorePermit(
  _ future: a11_future_semaphore_permit_t,
  cancelOnTaskCancel: Bool = true
) async throws -> A11SemaphorePermit {
  var raw = future
  var status = a11_status_t(_opaque: 0)
  var permitRaw = a11_semaphore_permit_t()
  if a11_future_semaphore_permit_try_take(&raw, &status, &permitRaw) {
    a11_future_semaphore_permit_destroy(&raw)
    if !a11_status_is_ok(status) {
      throw A11Status.consume(status)
    }
    return A11SemaphorePermit(owned: permitRaw)
  }
  let cancelFn: (@Sendable (UnsafePointer<a11_future_semaphore_permit_t>) -> a11_status_t)? =
    cancelOnTaskCancel
      ? { @Sendable ptr in a11_future_semaphore_permit_cancel(ptr) }
      : nil
  let waiter = A11FutureWaiter<a11_future_semaphore_permit_t, A11SemaphorePermit>(
    owned: raw,
    destroy: { a11_future_semaphore_permit_destroy($0) },
    cancel: cancelFn
  )
  return try await waiter.awaitValue { ptr, ctx in
    a11_future_semaphore_permit_on_ready(
      ptr,
      { userCtx, st, permitPtr in
        guard let userCtx else {
          var s = st
          if !a11_status_is_ok(s) { a11_status_destroy(&s) }
          if let permitPtr { a11_semaphore_permit_destroy(permitPtr) }
          return
        }
        let w = Unmanaged<A11FutureWaiter<a11_future_semaphore_permit_t, A11SemaphorePermit>>
          .fromOpaque(userCtx).takeRetainedValue()
        if !a11_status_is_ok(st) {
          if let permitPtr { a11_semaphore_permit_destroy(permitPtr) }
          w.complete(.failure(A11Status.consume(st)))
        } else if let permitPtr {
          w.complete(.success(A11SemaphorePermit(owned: permitPtr.pointee)))
        } else {
          w.complete(.failure(A11Status(code: .internal, message: "Missing semaphore permit")))
        }
      },
      ctx
    )
  }
}

internal func awaitFutureHttp2Client(
  _ future: a11_future_http2_client_t,
  cancelOnTaskCancel: Bool = true
) async throws -> A11Http2Client {
  var raw = future
  if a11_future_http2_client_is_ready(&raw) {
    var clientRaw = a11_http2_client_t()
    let st = a11_future_http2_client_await(&raw, a11_time_infinite_future(), &clientRaw)
    a11_future_http2_client_destroy(&raw)
    try checkStatus(st)
    return A11Http2Client(owned: clientRaw)
  }
  let cancelFn: (@Sendable (UnsafePointer<a11_future_http2_client_t>) -> a11_status_t)? =
    cancelOnTaskCancel ? { @Sendable ptr in a11_future_http2_client_cancel(ptr) } : nil
  let waiter = A11FutureWaiter<a11_future_http2_client_t, A11Http2Client>(
    owned: raw,
    destroy: { a11_future_http2_client_destroy($0) },
    cancel: cancelFn
  )
  return try await waiter.awaitValue { ptr, ctx in
    a11_future_http2_client_on_ready(
      ptr,
      { userCtx, st, clientPtr in
        guard let userCtx else {
          var s = st
          if !a11_status_is_ok(s) { a11_status_destroy(&s) }
          if let clientPtr { a11_http2_client_destroy(clientPtr) }
          return
        }
        let w = Unmanaged<A11FutureWaiter<a11_future_http2_client_t, A11Http2Client>>
          .fromOpaque(userCtx).takeRetainedValue()
        if !a11_status_is_ok(st) {
          if let clientPtr { a11_http2_client_destroy(clientPtr) }
          w.complete(.failure(A11Status.consume(st)))
        } else if let clientPtr {
          w.complete(.success(A11Http2Client(owned: clientPtr.pointee)))
        } else {
          w.complete(.failure(A11Status(code: .internal, message: "Missing Http2Client")))
        }
      },
      ctx
    )
  }
}

private final class A11BorrowedUnitWaiter: @unchecked Sendable {
  private let lock = NSLock()
  private let owner: A11FutureUnit
  private let cancelOnTaskCancel: Bool
  private var continuation: UnsafeContinuation<Void, Error>?
  private var result: Result<Void, Error>?
  private var cancelled = false

  init(owner: A11FutureUnit, cancelOnTaskCancel: Bool) {
    self.owner = owner
    self.cancelOnTaskCancel = cancelOnTaskCancel
  }

  func complete(_ res: Result<Void, Error>) {
    let contToResume: UnsafeContinuation<Void, Error>? = lock.withLock {
      if cancelled { return nil }
      if let cont = continuation {
        continuation = nil
        return cont
      }
      result = res
      return nil
    }
    contToResume?.resume(with: res)
  }

  func cancel() {
    let (shouldCancel, contToResume): (Bool, UnsafeContinuation<Void, Error>?) = lock.withLock {
      if cancelled { return (false, nil) }
      cancelled = true
      result = nil
      let cont = continuation
      continuation = nil
      return (cancelOnTaskCancel, cont)
    }
    if shouldCancel {
      var err = a11_future_unit_cancel(owner.rawPtr)
      if !a11_status_is_ok(err) {
        a11_status_destroy(&err)
      }
    }
    contToResume?.resume(throwing: CancellationError())
  }

  func awaitValue() async throws {
    try await withTaskCancellationHandler {
      try await withUnsafeThrowingContinuation { (cont: UnsafeContinuation<Void, Error>) in
        let shouldAttach: Bool = lock.withLock { !cancelled }
        if !shouldAttach {
          cont.resume(throwing: CancellationError())
          return
        }
        let ctx = Unmanaged.passRetained(self).toOpaque()
        a11_future_unit_on_ready(
          owner.rawPtr,
          { userCtx, st in
            guard let userCtx else {
              var s = st
              if !a11_status_is_ok(s) { a11_status_destroy(&s) }
              return
            }
            let w = Unmanaged<A11BorrowedUnitWaiter>.fromOpaque(userCtx).takeRetainedValue()
            if !a11_status_is_ok(st) {
              w.complete(.failure(A11Status.consume(st)))
            } else {
              w.complete(.success(()))
            }
          },
          ctx
        )
        let immediate: Result<Void, Error>? = lock.withLock {
          if cancelled {
            result = nil
            return .failure(CancellationError())
          }
          if let done = result {
            result = nil
            return done
          }
          continuation = cont
          return nil
        }
        if let immediate {
          cont.resume(with: immediate)
        }
      }
    } onCancel: {
      self.cancel()
    }
  }
}

internal func awaitBorrowedFutureUnit(
  _ owner: A11FutureUnit,
  cancelOnTaskCancel: Bool = false
) async throws {
  let waiter = A11BorrowedUnitWaiter(owner: owner, cancelOnTaskCancel: cancelOnTaskCancel)
  try await waiter.awaitValue()
}

extension A11Runtime {
  @inlinable
  @inline(__always)
  public static var onFiber: Bool {
    a11_on_fiber()
  }

  public static func sleep(
    nanoseconds: Int64,
    cancelSource: A11CancellationSource? = nil
  ) async throws {
    var fut = a11_future_unit_t()
    if let cancelSource {
      try withUnsafePointer(to: cancelSource.raw) { csPtr in
        try checkStatus(a11_sleep_for(nanoseconds, csPtr, &fut))
      }
    } else {
      try checkStatus(a11_sleep_for(nanoseconds, nil, &fut))
    }
    try await awaitFutureUnit(fut, cancelOnTaskCancel: true)
  }

  /// Submits work to A11's cooperative fiber pool and returns a trackable handle.
  public static func submitTask(
    _ task: @escaping @Sendable () throws -> Void
  ) throws -> A11TaskHandle {
    let ctx = Unmanaged.passRetained(A11TaskBox(task)).toOpaque()
    var fut = a11_future_unit_t()
    try checkStatus(
      a11_submit_task(
        { userCtx in
          guard let userCtx else { return a11_status_t(_opaque: 0) }
          let b = Unmanaged<A11TaskBox>.fromOpaque(userCtx).takeUnretainedValue()
          return runSwiftTaskToCStatus(b.task)
        },
        ctx,
        { userCtx in
          if let userCtx {
            Unmanaged<A11TaskBox>.fromOpaque(userCtx).release()
          }
        },
        &fut
      )
    )
    return A11TaskHandle(owned: fut)
  }
}

internal final class A11WorkBox: @unchecked Sendable {
  let work: @Sendable () -> Void
  init(_ work: @escaping @Sendable () -> Void) { self.work = work }
}

internal final class A11TaskBox: @unchecked Sendable {
  let task: @Sendable () throws -> Void
  init(_ task: @escaping @Sendable () throws -> Void) { self.task = task }
}

internal func runSwiftTaskToCStatus(_ task: () throws -> Void) -> a11_status_t {
  do {
    try task()
    return a11_status_t(_opaque: 0)
  } catch let status as A11Status {
    return makeOwnedCStatus(status)
  } catch is CancellationError {
    return makeOwnedCStatus(A11Status(code: .cancelled, message: "Swift task cancelled"))
  } catch {
    return makeOwnedCStatus(A11Status(code: .internal, message: String(describing: error)))
  }
}

internal func makeOwnedCStatus(_ status: A11Status) -> a11_status_t {
  if status.isOK {
    return a11_status_t(_opaque: 0)
  }
  return withCStringView(status.message) { msgView in
    if let first = status.payloads.first {
      return withCStringView(first.typeURL) { urlView in
        withCBytesView(first.data) { dataView in
          a11_status_make_with_payload(status.code.rawValue, msgView, urlView, dataView)
        }
      }
    }
    return a11_status_make(status.code.rawValue, msgView)
  }
}

/// Fixed OS worker pool (`a11::BlockingPool`) separate from A11's fiber pool.
public final class A11BlockingPool: @unchecked Sendable {
  internal var raw = a11_blocking_pool_t()

  public init(workers: Int = 2, queueCapacity: Int = 64) throws {
    try checkStatus(a11_blocking_pool_init(max(0, workers), max(0, queueCapacity), &raw))
  }

  deinit {
    a11_blocking_pool_destroy(&raw)
  }

  public var concurrency: Int { a11_blocking_pool_concurrency(&raw) }
  public var isWorker: Bool { a11_blocking_pool_is_worker(&raw) }

  public func waitIdle() {
    a11_blocking_pool_wait_idle(&raw)
  }

  public func post(_ work: @escaping @Sendable () -> Void) throws {
    let ctx = Unmanaged.passRetained(A11WorkBox(work)).toOpaque()
    try checkStatus(
      a11_blocking_pool_try_post(
        &raw,
        { userCtx in
          guard let userCtx else { return }
          let box = Unmanaged<A11WorkBox>.fromOpaque(userCtx).takeUnretainedValue()
          box.work()
        },
        ctx,
        { userCtx in
          if let userCtx {
            Unmanaged<A11WorkBox>.fromOpaque(userCtx).release()
          }
        }
      )
    )
  }

  public func execute(_ task: @Sendable () throws -> Void) throws {
    try withoutActuallyEscaping(task) { escapingTask in
      let box = A11TaskBox(escapingTask)
      try withExtendedLifetime(box) {
        let ctx = Unmanaged.passUnretained(box).toOpaque()
        try checkStatus(
          a11_blocking_pool_execute(
            &raw,
            { userCtx in
              guard let userCtx else { return a11_status_t(_opaque: 0) }
              let b = Unmanaged<A11TaskBox>.fromOpaque(userCtx).takeUnretainedValue()
              return runSwiftTaskToCStatus(b.task)
            },
            ctx
          )
        )
      }
    }
  }
}

/// Stackless FIFO serializer (`a11::Strand`) dispatched on A11's fiber pool.
public final class A11Strand: @unchecked Sendable {
  internal var raw = a11_strand_t()

  public init(maxBatchPerTurn: Int = 64) throws {
    try checkStatus(a11_strand_init(max(0, maxBatchPerTurn), &raw))
  }

  deinit {
    a11_strand_destroy(&raw)
  }

  public func post(_ task: @escaping @Sendable () throws -> Void) async throws {
    let ctx = Unmanaged.passRetained(A11TaskBox(task)).toOpaque()
    var fut = a11_future_unit_t()
    try checkStatus(
      a11_strand_post_task(
        &raw,
        { userCtx in
          guard let userCtx else { return a11_status_t(_opaque: 0) }
          let b = Unmanaged<A11TaskBox>.fromOpaque(userCtx).takeUnretainedValue()
          return runSwiftTaskToCStatus(b.task)
        },
        ctx,
        { userCtx in
          if let userCtx {
            Unmanaged<A11TaskBox>.fromOpaque(userCtx).release()
          }
        },
        &fut
      )
    )
    try await awaitFutureUnit(fut)
  }

  public func drain() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_strand_drain_async(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public func close(reason: A11Status = A11Status(code: .cancelled, message: "Strand closed")) {
    reason.withOwnedCStatus { cStatus in
      a11_strand_close(&raw, cStatus)
    }
  }

  public var isClosed: Bool { a11_strand_is_closed(&raw) }
}
