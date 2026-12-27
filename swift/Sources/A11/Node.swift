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

public final class A11SQLiteChunkStoreFactory: @unchecked Sendable {
  internal var raw = a11_sqlite_chunk_store_factory_t()

  public init(path: String) throws {
    try withCStringView(path) { view in
      try checkStatus(a11_sqlite_chunk_store_factory_init(view, &raw))
    }
  }

  deinit {
    a11_sqlite_chunk_store_factory_destroy(&raw)
  }
}

public final class A11RedisClient: @unchecked Sendable {
  internal var raw = a11_redis_client_t()

  internal init(owned raw: a11_redis_client_t) {
    self.raw = raw
  }

  public static func connect(url: String) throws -> A11RedisClient {
    var tmp = a11_redis_client_t()
    try withCStringView(url) { view in
      try checkStatus(a11_redis_client_connect_url(view, &tmp))
    }
    return A11RedisClient(owned: tmp)
  }

  public func close() throws {
    try checkStatus(a11_redis_client_close(&raw))
  }

  deinit {
    a11_redis_client_destroy(&raw)
  }
}

public final class A11NodeMap: @unchecked Sendable {
  internal var raw = a11_node_map_t()

  public init() throws {
    try checkStatus(a11_node_map_init(&raw))
  }

  public init(sqliteFactory: A11SQLiteChunkStoreFactory) throws {
    try checkStatus(a11_node_map_init_with_sqlite_factory(&sqliteFactory.raw, &raw))
  }

  public init(redisClient: A11RedisClient, keyPrefix: String = "") throws {
    try withCStringView(keyPrefix) { view in
      try checkStatus(a11_node_map_init_with_redis_client(&redisClient.raw, view, &raw))
    }
  }

  deinit {
    a11_node_map_destroy(&raw)
  }

  public func get(_ id: String) throws -> A11Node {
    var out = a11_async_node_t()
    try withCStringView(id) { view in
      try checkStatus(a11_node_map_get(&raw, view, &out))
    }
    return A11Node(owned: out)
  }

  public func getIfExists(_ id: String) throws -> A11Node? {
    var found = false
    var out = a11_async_node_t()
    try withCStringView(id) { view in
      try checkStatus(a11_node_map_get_if_exists(&raw, view, &found, &out))
    }
    return found ? A11Node(owned: out) : nil
  }

  public func contains(_ id: String) -> Bool {
    withCStringView(id) { view in
      a11_node_map_contains(&raw, view)
    }
  }

  public var count: Int { a11_node_map_size(&raw) }
}

private func withPinnedDataSlice<R>(
  _ items: ArraySlice<Data>,
  index: Int,
  views: UnsafeMutableBufferPointer<a11_bytes_view_t>,
  _ body: (UnsafeBufferPointer<a11_bytes_view_t>) throws -> R
) rethrows -> R {
  if index == views.count {
    return try body(UnsafeBufferPointer(views))
  }
  let data = items[items.startIndex + index]
  if data.isEmpty {
    views[index] = a11_bytes_view_t(data: nil, size: 0)
    return try withPinnedDataSlice(items, index: index + 1, views: views, body)
  }
  return try data.withUnsafeBytes { rawBuf in
    views[index] = a11_bytes_view_t(
      data: rawBuf.bindMemory(to: UInt8.self).baseAddress,
      size: rawBuf.count
    )
    return try withPinnedDataSlice(items, index: index + 1, views: views, body)
  }
}

public final class A11Node: @unchecked Sendable {
  @usableFromInline
  internal let rawPtr: UnsafeMutablePointer<a11_async_node_t>

  internal init(owned: a11_async_node_t) {
    let ptr = UnsafeMutablePointer<a11_async_node_t>.allocate(capacity: 1)
    ptr.initialize(to: owned)
    self.rawPtr = ptr
  }

  deinit {
    a11_async_node_destroy(rawPtr)
    rawPtr.deinitialize(count: 1)
    rawPtr.deallocate()
  }

  public var id: String {
    (try? copyCString { dst, cap, outLen in
      a11_async_node_get_id_copy(rawPtr, dst, cap, outLen)
    }) ?? ""
  }

  public func put(_ chunk: A11Chunk, final: Bool = false) async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_async_node_put_chunk(rawPtr, &chunk.raw, final, &fut))
    try await awaitFutureUnit(fut)
  }

  public func putChunkMove(_ chunk: A11Chunk, finalChunk: Bool = false) async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_async_node_put_chunk_move(rawPtr, &chunk.raw, finalChunk, &fut))
    try await awaitFutureUnit(fut)
  }

  public func put(buffer: A11Buffer, mimetype: String = "", final: Bool = false) async throws {
    try await putBuffer(buffer, mimetype: mimetype, finalChunk: final)
  }

  public func putBuffer(
    _ buffer: A11Buffer,
    mimetype: String = "",
    finalChunk: Bool = false
  ) async throws {
    var fut = a11_future_unit_t()
    try withCStringView(mimetype) { mView in
      try checkStatus(a11_async_node_put_buffer(rawPtr, &buffer.raw, mView, finalChunk, &fut))
    }
    try await awaitFutureUnit(fut)
  }

  public func put(bytes: Data, mimetype: String = "", final: Bool = false) async throws {
    var fut = a11_future_unit_t()
    try withCBytesView(bytes) { bView in
      try withCStringView(mimetype) { mView in
        try checkStatus(a11_async_node_put_bytes(rawPtr, bView, mView, final, &fut))
      }
    }
    try await awaitFutureUnit(fut)
  }

  /// Submits a batch of byte payloads with zero `Data` copies in minimal C crossings.
  public func putBytesBatch(
    _ items: [Data],
    mimetype: String = "",
    finalChunk: Bool = false
  ) async throws {
    if items.isEmpty { return }
    let windowSize = 64
    var offset = 0
    while offset < items.count {
      let end = min(items.count, offset + windowSize)
      let slice = items[offset..<end]
      let isLastWindow = (end == items.count)

      let (submitted, pendingFuture): (Int, a11_future_unit_t?) = try withCStringView(mimetype) { mView in
        try withUnsafeTemporaryAllocation(of: a11_bytes_view_t.self, capacity: slice.count) { views in
          try withUnsafeTemporaryAllocation(of: a11_put_bytes_item_t.self, capacity: slice.count) { cItems in
            try withPinnedDataSlice(slice, index: 0, views: views) { pinned in
              for i in 0..<pinned.count {
                var item = a11_put_bytes_item_t()
                item.data = pinned[i]
                item.mimetype = mView
                item.final_chunk = isLastWindow && finalChunk && (i == pinned.count - 1)
                cItems[i] = item
              }
              var sub = 0
              var hasPending = false
              var pending = a11_future_unit_t()
              try checkStatus(
                a11_async_node_put_bytes_batch(
                  rawPtr,
                  cItems.baseAddress,
                  pinned.count,
                  &sub,
                  &hasPending,
                  &pending
                )
              )
              return (sub, hasPending ? pending : nil)
            }
          }
        }
      }

      if let pendingFuture {
        try await awaitFutureUnit(pendingFuture)
      }
      offset += max(1, submitted)
    }
  }

  /// Submits slices of a single contiguous `Data` buffer in one loop without recursion.
  public func putBytesBatch(
    contiguous data: Data,
    ranges: [Range<Int>],
    mimetype: String = "",
    finalChunk: Bool = false
  ) async throws {
    if ranges.isEmpty { return }
    let totalBytes = data.count
    let windowSize = 64
    var offset = 0
    while offset < ranges.count {
      let end = min(ranges.count, offset + windowSize)
      let count = end - offset
      let isLastWindow = (end == ranges.count)

      let (submitted, pendingFuture): (Int, a11_future_unit_t?) = try withCStringView(mimetype) { mView in
        try data.withUnsafeBytes { rawBuf in
          let base = rawBuf.baseAddress?.assumingMemoryBound(to: UInt8.self)
          return try withUnsafeTemporaryAllocation(of: a11_put_bytes_item_t.self, capacity: count) { cItems in
            for i in 0..<count {
              let r = ranges[offset + i]
              guard r.lowerBound >= 0, r.upperBound <= totalBytes else {
                throw A11Status(code: .outOfRange, message: "Batch slice range out of bounds")
              }
              var item = a11_put_bytes_item_t()
              let len = r.count
              item.data = a11_bytes_view_t(
                data: (len > 0 && base != nil) ? base!.advanced(by: r.lowerBound) : nil,
                size: len
              )
              item.mimetype = mView
              item.final_chunk = isLastWindow && finalChunk && (i == count - 1)
              cItems[i] = item
            }
            var sub = 0
            var hasPending = false
            var pending = a11_future_unit_t()
            try checkStatus(
              a11_async_node_put_bytes_batch(
                rawPtr,
                cItems.baseAddress,
                count,
                &sub,
                &hasPending,
                &pending
              )
            )
            return (sub, hasPending ? pending : nil)
          }
        }
      }

      if let pendingFuture {
        try await awaitFutureUnit(pendingFuture)
      }
      offset += max(1, submitted)
    }
  }

  /// Submits ready raw byte buffers synchronously in a single C crossing.
  ///
  /// Returns `(submitted, pending)`. When `pending` is non-nil, await it before
  /// submitting the remaining buffers starting at `submitted`.
  @inlinable
  @inline(__always)
  public func tryPutBytesBatch(
    _ buffers: UnsafeBufferPointer<UnsafeRawBufferPointer>,
    mimetype: String = "",
    finalChunk: Bool = false
  ) throws -> (submitted: Int, pending: A11TaskHandle?) {
    if buffers.isEmpty { return (0, nil) }
    return try withCStringView(mimetype) { mView in
      try withUnsafeTemporaryAllocation(of: a11_put_bytes_item_t.self, capacity: buffers.count) { cItems in
        for i in 0..<buffers.count {
          let b = buffers[i]
          var item = a11_put_bytes_item_t()
          item.data = a11_bytes_view_t(
            data: b.baseAddress?.assumingMemoryBound(to: UInt8.self),
            size: b.count
          )
          item.mimetype = mView
          item.final_chunk = finalChunk && (i == buffers.count - 1)
          cItems[i] = item
        }
        var submitted = 0
        var hasPending = false
        var pending = a11_future_unit_t()
        try checkStatus(
          a11_async_node_put_bytes_batch(
            rawPtr,
            cItems.baseAddress,
            buffers.count,
            &submitted,
            &hasPending,
            &pending
          )
        )
        return (submitted, hasPending ? A11TaskHandle(owned: pending) : nil)
      }
    }
  }

  /// Takes up to `maxCount` already-ready chunks synchronously in a single C crossing.
  public func tryTakeChunks(maxCount: Int) throws -> [A11Chunk] {
    guard maxCount > 0 else { return [] }
    return try withUnsafeTemporaryAllocation(of: a11_chunk_t.self, capacity: maxCount) { buf in
      var taken = 0
      var eof = false
      var st = a11_async_node_try_take_chunks(
        rawPtr,
        buf.baseAddress,
        maxCount,
        0,
        &taken,
        &eof,
        nil,
        nil
      )
      if !a11_status_is_ok(st) {
        if taken == 0 && a11_status_code(st) == A11_STATUS_DEADLINE_EXCEEDED.rawValue {
          a11_status_destroy(&st)
          return []
        }
        if taken > 0 {
          a11_chunk_destroy_batch(buf.baseAddress, taken)
        }
        throw A11Status.consume(st)
      }
      var result: [A11Chunk] = []
      result.reserveCapacity(taken)
      for i in 0..<taken {
        result.append(A11Chunk(owned: buf[i]))
      }
      return result
    }
  }

  /// Takes up to `maxCount` ready chunks on the stack, yields each payload
  /// directly without copying or ARC allocation, and destroys the batch in one call.
  @inlinable
  @inline(__always)
  @discardableResult
  public func tryTakeBytes(
    maxCount: Int,
    visit: (UnsafeRawBufferPointer) throws -> Void
  ) throws -> Int {
    guard maxCount > 0 else { return 0 }
    return try withUnsafeTemporaryAllocation(of: a11_chunk_t.self, capacity: maxCount) { buf in
      var taken = 0
      var eof = false
      var st = a11_async_node_try_take_chunks(
        rawPtr,
        buf.baseAddress,
        maxCount,
        0,
        &taken,
        &eof,
        nil,
        nil
      )
      if !a11_status_is_ok(st) {
        if taken == 0 && a11_status_code(st) == A11_STATUS_DEADLINE_EXCEEDED.rawValue {
          a11_status_destroy(&st)
          return 0
        }
        if taken > 0 {
          a11_chunk_destroy_batch(buf.baseAddress, taken)
        }
        throw A11Status.consume(st)
      }
      defer {
        if taken > 0 {
          a11_chunk_destroy_batch(buf.baseAddress, taken)
        }
      }
      if taken > 0, let base = buf.baseAddress {
        for i in 0..<taken {
          let view = a11_chunk_data(base.advanced(by: i))
          try visit(UnsafeRawBufferPointer(start: view.data, count: view.size))
        }
      }
      return taken
    }
  }

  public func finalize(wait: Bool = false, closeWriter: Bool = true) async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_async_node_finalize(rawPtr, wait, closeWriter, &fut))
    try await awaitFutureUnit(fut)
  }

  public func nextChunk(timeoutNanos: Int64 = -1) async throws -> A11Chunk? {
    var fut = a11_future_optional_chunk_t()
    try checkStatus(a11_async_node_next_chunk(rawPtr, timeoutNanos, &fut))
    return try await awaitFutureOptionalChunk(fut)
  }

  public func drain() async throws {
    var fut = a11_future_unit_t()
    try checkStatus(a11_async_node_wait_for_buffer_to_drain(rawPtr, &fut))
    try await awaitFutureUnit(fut)
  }

  public func cancelReader() { a11_async_node_cancel_reader(rawPtr) }
  public func close() { a11_async_node_close(rawPtr) }

  public func abort(_ status: A11Status) {
    status.withOwnedCStatus { cStatus in
      a11_async_node_abort_with_status(rawPtr, cStatus)
    }
  }

  public func chunks() -> A11NodeChunkSequence {
    A11NodeChunkSequence(node: self)
  }
}

public struct A11NodeChunkSequence: AsyncSequence, Sendable {
  public typealias Element = A11Chunk
  private let node: A11Node

  internal init(node: A11Node) {
    self.node = node
  }

  public struct AsyncIterator: AsyncIteratorProtocol {
    private let node: A11Node
    internal init(node: A11Node) { self.node = node }
    public mutating func next() async throws -> A11Chunk? {
      try await node.nextChunk()
    }
  }

  public func makeAsyncIterator() -> AsyncIterator {
    AsyncIterator(node: node)
  }
}
