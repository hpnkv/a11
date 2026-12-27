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

/// Immutable ARC owner holding an inline `a11_buffer_t` (`absl::Cord`).
public final class A11Buffer: @unchecked Sendable {
  @usableFromInline
  internal var raw: a11_buffer_t

  @usableFromInline
  internal init(owned: a11_buffer_t) {
    self.raw = owned
  }

  @inlinable
  @inline(__always)
  public init(copying data: Data) throws {
    var buf = a11_buffer_t()
    try withCBytesView(data) { view in
      try checkStatus(a11_buffer_init_copy(view, &buf))
    }
    self.raw = buf
  }

  deinit {
    a11_buffer_destroy(&raw)
  }

  @inlinable
  @inline(__always)
  public var count: Int { a11_buffer_size(&raw) }

  @inlinable
  @inline(__always)
  public var segmentCount: Int { a11_buffer_segment_count(&raw) }

  @inlinable
  @inline(__always)
  public func slice(offset: Int, length: Int, detach: Bool = false) throws -> A11Buffer {
    guard offset >= 0, length >= 0 else {
      throw A11Status(code: .invalidArgument, message: "Negative slice bounds")
    }
    var out = a11_buffer_t()
    try checkStatus(a11_buffer_slice(&raw, offset, length, detach, &out))
    return A11Buffer(owned: out)
  }

  @inlinable
  @inline(__always)
  public func copyTo(offset: Int = 0, into dst: UnsafeMutableRawBufferPointer) throws {
    guard offset >= 0 else {
      throw A11Status(code: .invalidArgument, message: "Negative copy offset")
    }
    if dst.isEmpty {
      return
    }
    let ptr = dst.baseAddress?.assumingMemoryBound(to: UInt8.self)
    try checkStatus(a11_buffer_copy_to(&raw, offset, ptr, dst.count))
  }

  public func copyData(offset: Int = 0, length: Int? = nil) throws -> Data {
    let total = count
    let len = length ?? max(0, total - offset)
    guard offset >= 0, len >= 0 else {
      throw A11Status(code: .invalidArgument, message: "Negative copy bounds")
    }
    if len == 0 {
      return Data()
    }
    var result = Data(count: len)
    try result.withUnsafeMutableBytes { buf in
      let ptr = buf.bindMemory(to: UInt8.self).baseAddress
      try checkStatus(a11_buffer_copy_to(&raw, offset, ptr, len))
    }
    return result
  }

  public func forEachSegment(_ body: (UnsafeRawBufferPointer) throws -> Void) rethrows {
    var start = 0
    var views = [a11_bytes_view_t](repeating: a11_bytes_view_t(data: nil, size: 0), count: 16)
    while true {
      let n = views.withUnsafeMutableBufferPointer { buf in
        a11_buffer_segments(&raw, start, buf.baseAddress, buf.count)
      }
      if n == 0 { break }
      for i in 0..<n {
        let seg = UnsafeRawBufferPointer(start: views[i].data, count: views[i].size)
        try body(seg)
      }
      start += n
    }
  }
}

@usableFromInline
internal struct A11BufferBuilderStorage {
  @usableFromInline
  internal var raw: a11_buffer_builder_t
  @usableFromInline
  internal var alive: Bool
}

/// Single-owner slab builder that commits directly into an immutable `A11Buffer`.
public final class A11BufferBuilder {
  @usableFromInline
  internal let storage: UnsafeMutablePointer<A11BufferBuilderStorage>

  @inlinable
  @inline(__always)
  public init(initialCapacity: Int = 0) throws {
    let ptr = UnsafeMutablePointer<A11BufferBuilderStorage>.allocate(capacity: 1)
    ptr.pointer(to: \.alive)!.initialize(to: false)
    self.storage = ptr
    try checkStatus(a11_buffer_builder_init(max(0, initialCapacity), ptr.pointer(to: \.raw)!))
    ptr.pointee.alive = true
  }

  deinit {
    if storage.pointee.alive {
      a11_buffer_builder_destroy(&storage.pointee.raw)
    }
    storage.deinitialize(count: 1)
    storage.deallocate()
  }

  @inlinable
  @inline(__always)
  public func append(_ data: Data) throws {
    guard storage.pointee.alive else {
      throw A11Status(code: .failedPrecondition, message: "Builder already consumed")
    }
    try withCBytesView(data) { view in
      try checkStatus(a11_buffer_builder_append(&storage.pointee.raw, view))
    }
  }

  @inlinable
  @inline(__always)
  public func append(_ bytes: UnsafeRawBufferPointer) throws {
    guard storage.pointee.alive else {
      throw A11Status(code: .failedPrecondition, message: "Builder already consumed")
    }
    let ptr = bytes.baseAddress?.assumingMemoryBound(to: UInt8.self)
    try checkStatus(
      a11_buffer_builder_append(&storage.pointee.raw, a11_bytes_view_t(data: ptr, size: bytes.count))
    )
  }

  @inlinable
  @inline(__always)
  public func writeDirect(
    minBytes: Int,
    maxBytes: Int,
    _ writer: (UnsafeMutableRawBufferPointer) throws -> Int
  ) throws {
    guard storage.pointee.alive else {
      throw A11Status(code: .failedPrecondition, message: "Builder already consumed")
    }
    var ptr: UnsafeMutablePointer<UInt8>?
    var cap = 0
    try checkStatus(
      a11_buffer_builder_reserve(
        &storage.pointee.raw, max(1, minBytes), max(minBytes, maxBytes), &ptr, &cap
      )
    )
    let written = try writer(UnsafeMutableRawBufferPointer(start: ptr, count: cap))
    try checkStatus(a11_buffer_builder_advance(&storage.pointee.raw, max(0, written)))
  }

  @inlinable
  @inline(__always)
  public func commit() throws -> A11Buffer {
    guard storage.pointee.alive else {
      throw A11Status(code: .failedPrecondition, message: "Builder already consumed")
    }
    storage.pointee.alive = false
    var out = a11_buffer_t()
    try checkStatus(a11_buffer_builder_commit(&storage.pointee.raw, &out))
    return A11Buffer(owned: out)
  }
}
