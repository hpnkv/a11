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

/// Cooperative cancellation source (`a11::CancellationSource`).
public final class A11CancellationSource: @unchecked Sendable {
  internal var raw = a11_cancellation_source_t()

  public init() throws {
    try checkStatus(a11_cancellation_source_init(&raw))
  }

  public init(linkedTo parent: A11CancellationSource) throws {
    try checkStatus(a11_cancellation_source_init_linked(&parent.raw, &raw))
  }

  deinit {
    a11_cancellation_source_destroy(&raw)
  }

  public func cancel(code: A11StatusCode = .cancelled, reason: String = "") {
    withCStringView(reason) { view in
      a11_cancellation_source_request_cancel(&raw, code.rawValue, view)
    }
  }

  public var isCancelled: Bool {
    a11_cancellation_source_is_cancelled(&raw)
  }
}

/// Owned handle to an in-flight `a11::Future<a11::Unit>` that can be tracked by `A11TaskGroup`.
public final class A11TaskHandle: @unchecked Sendable {
  private let lock = NSLock()
  internal var raw: a11_future_unit_t
  private var consumed = false

  @usableFromInline
  internal init(owned raw: a11_future_unit_t) {
    self.raw = raw
  }

  deinit {
    if !consumed {
      a11_future_unit_destroy(&raw)
    }
  }

  public var isReady: Bool {
    lock.withLock {
      consumed ? true : a11_future_unit_is_ready(&raw)
    }
  }

  public func cancel() throws {
    let st: a11_status_t? = lock.withLock {
      guard !consumed else { return nil }
      return a11_future_unit_cancel(&raw)
    }
    if let st {
      try checkStatus(st)
    }
  }

  /// Consumes the handle and awaits completion on Swift concurrency.
  public func wait(cancelOnTaskCancel: Bool = false) async throws {
    let taken: a11_future_unit_t? = lock.withLock {
      guard !consumed else { return nil }
      consumed = true
      return raw
    }
    guard let taken else {
      throw A11Status(code: .failedPrecondition, message: "Task handle already awaited")
    }
    try await awaitFutureUnit(taken, cancelOnTaskCancel: cancelOnTaskCancel)
  }

  internal func withRawPointer<R>(_ body: (UnsafePointer<a11_future_unit_t>) throws -> R) throws -> R {
    try lock.withLock {
      guard !consumed else {
        throw A11Status(code: .failedPrecondition, message: "Task handle already awaited")
      }
      return try withUnsafePointer(to: &raw, body)
    }
  }
}

public enum A11TaskGroupPolicy: Int32, Sendable {
  case runToCompletion = 0
  case failFast = 1
}

/// Structured concurrency group (`a11::TaskGroup`) running on A11's fiber pool.
public final class A11TaskGroup: @unchecked Sendable {
  internal var raw = a11_task_group_t()

  public init(policy: A11TaskGroupPolicy = .runToCompletion) throws {
    try checkStatus(a11_task_group_init(policy.rawValue, &raw))
  }

  deinit {
    a11_task_group_destroy(&raw)
  }

  public func spawn(_ task: @escaping @Sendable () throws -> Void) throws {
    let ctx = Unmanaged.passRetained(A11TaskBox(task)).toOpaque()
    try checkStatus(
      a11_task_group_spawn(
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
        nil
      )
    )
  }

  public func track(_ handle: A11TaskHandle) throws {
    try handle.withRawPointer { futPtr in
      try checkStatus(a11_task_group_track(&raw, futPtr))
    }
  }

  public func seal() {
    a11_task_group_seal(&raw)
  }

  public func cancelAll() {
    a11_task_group_cancel_all(&raw)
  }

  public func drain() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_task_group_drain_async(&raw, &fut))
    try await awaitFutureUnit(fut)
  }

  public var activeCount: Int {
    a11_task_group_active_count(&raw)
  }
}

/// Held permit acquired from an `A11Semaphore`. Releases automatically on `deinit`.
public final class A11SemaphorePermit: @unchecked Sendable {
  internal var raw: a11_semaphore_permit_t

  internal init(owned raw: a11_semaphore_permit_t) {
    self.raw = raw
  }

  deinit {
    a11_semaphore_permit_destroy(&raw)
  }

  public var held: Bool { a11_semaphore_permit_held(&raw) }
  public var count: Int { a11_semaphore_permit_count(&raw) }

  public func release() {
    a11_semaphore_permit_release(&raw)
  }
}

/// Counting semaphore (`a11::Semaphore`) with direct async permit acquisition.
public final class A11Semaphore: @unchecked Sendable {
  internal var raw = a11_semaphore_t()

  public init(capacity: Int) throws {
    try checkStatus(a11_semaphore_init(max(0, capacity), &raw))
  }

  deinit {
    a11_semaphore_destroy(&raw)
  }

  public var capacity: Int { a11_semaphore_capacity(&raw) }
  public var available: Int { a11_semaphore_available(&raw) }

  public func tryAcquire(count: Int = 1) -> A11SemaphorePermit? {
    guard count >= 0 else { return nil }
    var permit = a11_semaphore_permit_t()
    if a11_semaphore_try_acquire(&raw, count, &permit) {
      return A11SemaphorePermit(owned: permit)
    }
    return nil
  }

  public func acquire(count: Int = 1) async throws -> A11SemaphorePermit {
    guard count >= 0 else {
      throw A11Status(code: .invalidArgument, message: "Negative semaphore permit count")
    }
    var fut = a11_future_semaphore_permit_t()
    try checkStatus(a11_semaphore_acquire_async(&raw, count, &fut))
    return try await awaitFutureSemaphorePermit(fut, cancelOnTaskCancel: true)
  }
}

/// Direct handle to `a11::Future<a11::Unit>` with lock-free synchronous `tryGet()`.
public final class A11FutureUnit: @unchecked Sendable {
  @usableFromInline
  internal let rawPtr: UnsafeMutablePointer<a11_future_unit_t>

  @usableFromInline
  internal init(owned raw: a11_future_unit_t) {
    let ptr = UnsafeMutablePointer<a11_future_unit_t>.allocate(capacity: 1)
    ptr.initialize(to: raw)
    self.rawPtr = ptr
  }

  deinit {
    a11_future_unit_destroy(rawPtr)
    rawPtr.deinitialize(count: 1)
    rawPtr.deallocate()
  }

  @inlinable
  @inline(__always)
  public var isValid: Bool { a11_future_unit_valid(rawPtr) }

  @inlinable
  @inline(__always)
  public var isReady: Bool { a11_future_unit_is_ready(rawPtr) }

  /// Polls completion synchronously without suspending or allocating a task frame.
  @inlinable
  @inline(__always)
  public func tryGet() -> A11Status? {
    var st = a11_status_t(_opaque: 0)
    if !a11_future_unit_try_get(rawPtr, &st) {
      return nil
    }
    return a11_status_is_ok(st) ? .ok : A11Status.consume(st)
  }

  /// Polls completion synchronously, returning `true` on OK, `false` if pending,
  /// or throwing the native `A11Status` on failure with zero allocation on OK.
  @inlinable
  @inline(__always)
  public func tryPoll() throws -> Bool {
    var st = a11_status_t(_opaque: 0)
    if !a11_future_unit_try_get(rawPtr, &st) {
      return false
    }
    try checkStatus(st)
    return true
  }

  @inlinable
  @inline(__always)
  public func cancel() throws {
    try checkStatus(a11_future_unit_cancel(rawPtr))
  }

  public func value(cancelOnTaskCancel: Bool = false) async throws {
    var st = a11_status_t(_opaque: 0)
    if a11_future_unit_try_get(rawPtr, &st) {
      try checkStatus(st)
      return
    }
    try await awaitBorrowedFutureUnit(self, cancelOnTaskCancel: cancelOnTaskCancel)
  }
}

/// Direct handle to `a11::SharedPromise<a11::Unit>`.
public final class A11PromiseUnit: @unchecked Sendable {
  @usableFromInline
  internal let rawPtr: UnsafeMutablePointer<a11_promise_unit_t>

  @inlinable
  @inline(__always)
  public init() throws {
    let ptr = UnsafeMutablePointer<a11_promise_unit_t>.allocate(capacity: 1)
    let st = a11_promise_unit_init(ptr)
    if !a11_status_is_ok(st) {
      ptr.deallocate()
      throw A11Status.consume(st)
    }
    self.rawPtr = ptr
  }

  @usableFromInline
  internal init(owned raw: a11_promise_unit_t) {
    let ptr = UnsafeMutablePointer<a11_promise_unit_t>.allocate(capacity: 1)
    ptr.initialize(to: raw)
    self.rawPtr = ptr
  }

  deinit {
    a11_promise_unit_destroy(rawPtr)
    rawPtr.deinitialize(count: 1)
    rawPtr.deallocate()
  }

  @inlinable
  @inline(__always)
  public func future() throws -> A11FutureUnit {
    var fut = a11_future_unit_t()
    try checkStatus(a11_promise_unit_get_future(rawPtr, &fut))
    return A11FutureUnit(owned: fut)
  }

  @inlinable
  @inline(__always)
  public func setOK() throws {
    try checkStatus(a11_promise_unit_set_ok(rawPtr))
  }

  @inlinable
  @inline(__always)
  public func setOk() throws {
    try setOK()
  }

  @inlinable
  public func setStatus(_ status: A11Status) throws {
    try status.withOwnedCStatus { cStatus in
      try checkStatus(a11_promise_unit_set_status(rawPtr, cStatus))
    }
  }

  internal func settleAndDestroy(_ error: A11Status?) {
    var err: a11_status_t
    if let error, !error.isOK {
      err = error.withOwnedCStatus { cStatus in
        a11_promise_unit_set_status(rawPtr, cStatus)
      }
    } else {
      err = a11_promise_unit_set_ok(rawPtr)
    }
    if !a11_status_is_ok(err) {
      a11_status_destroy(&err)
    }
    a11_promise_unit_destroy(rawPtr)
  }
}

/// One-shot broadcast notification (`a11::Notification`).
public final class A11Notification: @unchecked Sendable {
  @usableFromInline
  internal let rawPtr: UnsafeMutablePointer<a11_notification_t>

  @inlinable
  @inline(__always)
  public init() throws {
    let ptr = UnsafeMutablePointer<a11_notification_t>.allocate(capacity: 1)
    let st = a11_notification_init(ptr)
    if !a11_status_is_ok(st) {
      ptr.deallocate()
      throw A11Status.consume(st)
    }
    self.rawPtr = ptr
  }

  deinit {
    a11_notification_destroy(rawPtr)
    rawPtr.deinitialize(count: 1)
    rawPtr.deallocate()
  }

  @inlinable
  @inline(__always)
  @discardableResult
  public func notify() -> Bool {
    a11_notification_notify(rawPtr)
  }

  @inlinable
  @inline(__always)
  public var hasBeenNotified: Bool {
    a11_notification_has_been_notified(rawPtr)
  }

  /// Lock-free synchronous check returning `true` once notified.
  @inlinable
  @inline(__always)
  public func tryWait() -> Bool {
    a11_notification_has_been_notified(rawPtr)
  }

  /// Waits until notified, `deadlineNanos` (Unix epoch nanoseconds, or `nil` for infinite),
  /// or cancellation via `cancelSource` / Swift task cancellation.
  public func wait(
    deadlineNanos: Int64? = nil,
    cancelSource: A11CancellationSource? = nil
  ) async throws {
    if hasBeenNotified {
      return
    }
    let deadline = deadlineNanos.map(a11_time_from_unix_nanos) ?? a11_time_infinite_future()
    var fut = a11_future_unit_t()
    if let cancelSource {
      try withUnsafePointer(to: cancelSource.raw) { csPtr in
        try checkStatus(a11_notification_wait(rawPtr, deadline, csPtr, &fut))
      }
    } else {
      try checkStatus(a11_notification_wait(rawPtr, deadline, nil, &fut))
    }
    try await awaitFutureUnit(fut, cancelOnTaskCancel: true)
  }
}
