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

/// Immutable ARC owner holding an inline `a11_chunk_t` (`a11::data::Chunk`).
public final class A11Chunk: @unchecked Sendable {
  @usableFromInline
  internal var raw: a11_chunk_t

  @usableFromInline
  internal init(owned: a11_chunk_t) {
    self.raw = owned
  }

  public init(
    data: Data,
    mimetype: String = "",
    attributes: [String: Data] = [:]
  ) throws {
    var chunk = a11_chunk_t()
    if attributes.isEmpty {
      try withCBytesView(data) { dView in
        try withCStringView(mimetype) { mView in
          try checkStatus(a11_chunk_init(dView, mView, nil, 0, &chunk))
        }
      }
    } else {
      let pairs = Array(attributes)
      let keyBytes = pairs.map { Array($0.key.utf8) }
      let valBytes = pairs.map { [UInt8]($0.value) }
      try withCBytesView(data) { dView in
        try withCStringView(mimetype) { mView in
          var cAttrs: [a11_kv_bytes_t] = []
          cAttrs.reserveCapacity(pairs.count)
          try withExtendedLifetime((keyBytes, valBytes)) {
            for i in 0..<pairs.count {
              let kv = keyBytes[i].withUnsafeBufferPointer { kb in
                valBytes[i].withUnsafeBufferPointer { vb in
                  a11_kv_bytes_t(
                    key: a11_string_view_t(
                      data: kb.baseAddress.map { UnsafeRawPointer($0).assumingMemoryBound(to: CChar.self) },
                      size: kb.count
                    ),
                    value: a11_bytes_view_t(data: vb.baseAddress, size: vb.count)
                  )
                }
              }
              cAttrs.append(kv)
            }
            try cAttrs.withUnsafeBufferPointer { buf in
              try checkStatus(a11_chunk_init(dView, mView, buf.baseAddress, buf.count, &chunk))
            }
          }
        }
      }
    }
    self.raw = chunk
  }

  public convenience init(text: String, mimetype: String = "text/plain") throws {
    try self.init(data: Data(text.utf8), mimetype: mimetype)
  }

  public static func fromStatus(_ status: A11Status) throws -> A11Chunk {
    var chunk = a11_chunk_t()
    try status.withOwnedCStatus { cStatus in
      try checkStatus(a11_status_to_chunk(cStatus, &chunk))
    }
    return A11Chunk(owned: chunk)
  }

  public static func fromMsgpack(_ bytes: Data) throws -> A11Chunk {
    var chunk = a11_chunk_t()
    try withCBytesView(bytes) { view in
      try checkStatus(a11_chunk_from_msgpack(view, &chunk))
    }
    return A11Chunk(owned: chunk)
  }

  deinit {
    a11_chunk_destroy(&raw)
  }

  @inlinable
  @inline(__always)
  public var data: Data { dataFromView(a11_chunk_data(&raw)) }

  public var text: String { String(decoding: data, as: UTF8.self) }

  @inlinable
  @inline(__always)
  public var mimetype: String { stringFromView(a11_chunk_mimetype(&raw)) }

  @inlinable
  @inline(__always)
  public var isStatus: Bool { a11_chunk_is_status(&raw) }

  /// Exposes the chunk payload bytes directly without copying into `Data`.
  @inlinable
  @inline(__always)
  public func withUnsafeBytes<R>(_ body: (UnsafeRawBufferPointer) throws -> R) rethrows -> R {
    let view = a11_chunk_data(&raw)
    return try withExtendedLifetime(self) {
      try body(UnsafeRawBufferPointer(start: view.data, count: view.size))
    }
  }

  public var attributes: [String: Data] {
    let total = a11_chunk_attribute_count(&raw)
    if total == 0 { return [:] }
    var attrs = [a11_kv_bytes_t](
      repeating: a11_kv_bytes_t(
        key: a11_string_view_t(data: nil, size: 0),
        value: a11_bytes_view_t(data: nil, size: 0)
      ),
      count: total
    )
    var reported = 0
    let written = attrs.withUnsafeMutableBufferPointer { buf in
      a11_chunk_read_attributes(&raw, buf.baseAddress, buf.count, &reported)
    }
    var out: [String: Data] = [:]
    out.reserveCapacity(written)
    for i in 0..<written {
      out[stringFromView(attrs[i].key)] = dataFromView(attrs[i].value)
    }
    return out
  }

  public func toMsgpack() throws -> A11Buffer {
    var out = a11_buffer_t()
    try checkStatus(a11_chunk_to_msgpack(&raw, &out))
    return A11Buffer(owned: out)
  }

  public func toStatus() throws -> A11Status {
    var decoded = a11_status_t(_opaque: 0)
    try checkStatus(a11_chunk_to_status(&raw, &decoded))
    return A11Status.consume(decoded)
  }

  public func decodeStatus() throws -> A11Status {
    try toStatus()
  }
}

/// Immutable/mutable ARC owner holding an inline `a11_wire_message_t` (`a11::data::WireMessage`).
public final class A11WireMessage: @unchecked Sendable {
  internal var raw: a11_wire_message_t

  internal init(owned raw: a11_wire_message_t) {
    self.raw = raw
  }

  public init() throws {
    var msg = a11_wire_message_t()
    try checkStatus(a11_wire_message_init_empty(&msg))
    self.raw = msg
  }

  public init(msgpack bytes: Data) throws {
    var msg = a11_wire_message_t()
    try withCBytesView(bytes) { view in
      try checkStatus(a11_wire_message_from_msgpack(view, &msg))
    }
    self.raw = msg
  }

  deinit {
    a11_wire_message_destroy(&raw)
  }

  public func toMsgpack() throws -> A11Buffer {
    var out = a11_buffer_t()
    try checkStatus(a11_wire_message_to_msgpack(&raw, &out))
    return A11Buffer(owned: out)
  }

  public func setHeader(_ key: String, value: Data) throws {
    try withCStringView(key) { kView in
      try withCBytesView(value) { vView in
        try checkStatus(a11_wire_message_set_header(&raw, kView, vView))
      }
    }
  }

  public func addNodeFragment(
    nodeId: String,
    chunk: A11Chunk,
    seq: Int32 = 0,
    continued: Bool = false
  ) throws {
    try withCStringView(nodeId) { idView in
      try checkStatus(
        a11_wire_message_add_node_fragment(&raw, idView, &chunk.raw, seq, continued)
      )
    }
  }

  public var headerCount: Int { a11_wire_message_header_count(&raw) }
  public var fragmentCount: Int { a11_wire_message_fragment_count(&raw) }
  public var actionCount: Int { a11_wire_message_action_count(&raw) }
}
