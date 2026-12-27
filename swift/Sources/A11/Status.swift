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

public enum A11StatusCode: Int32, Sendable, Equatable, Hashable {
  case ok = 0
  case cancelled = 1
  case unknown = 2
  case invalidArgument = 3
  case deadlineExceeded = 4
  case notFound = 5
  case alreadyExists = 6
  case permissionDenied = 7
  case resourceExhausted = 8
  case failedPrecondition = 9
  case aborted = 10
  case outOfRange = 11
  case unimplemented = 12
  case `internal` = 13
  case unavailable = 14
  case dataLoss = 15
  case unauthenticated = 16
}

public struct A11StatusPayload: Sendable, Equatable {
  public let typeURL: String
  public let data: Data

  public init(typeURL: String, data: Data) {
    self.typeURL = typeURL
    self.data = data
  }
}

/// Structured A11 status used both as thrown error and as status-as-data value.
public struct A11Status: Error, Sendable, Equatable, CustomStringConvertible {
  public let code: A11StatusCode
  public let message: String
  public let payloads: [A11StatusPayload]

  public static let ok = A11Status(code: .ok, message: "")

  public var isOK: Bool { code == .ok }

  public init(
    code: A11StatusCode,
    message: String = "",
    payloads: [A11StatusPayload] = []
  ) {
    self.code = code
    self.message = message
    self.payloads = payloads
  }

  public var description: String {
    if message.isEmpty {
      return "A11Status(\(code))"
    }
    return "A11Status(\(code): \(message))"
  }

  @usableFromInline
  internal static func consume(_ raw: a11_status_t) -> A11Status {
    if a11_status_is_ok(raw) { return .ok }
    var mutable = raw
    defer { a11_status_destroy(&mutable) }
    return copy(from: &mutable)
  }

  internal static func copy(from raw: UnsafePointer<a11_status_t>) -> A11Status {
    if a11_status_is_ok(raw.pointee) { return .ok }
    let code = A11StatusCode(rawValue: a11_status_code(raw.pointee)) ?? .unknown
    let message = stringFromView(a11_status_message(raw))
    let count = a11_status_payload_count(raw)
    var payloads: [A11StatusPayload] = []
    payloads.reserveCapacity(count)
    for idx in 0..<count {
      var urlLen = 0
      var dataLen = 0
      var probe = a11_status_copy_payload_at(
        raw, idx, nil, 0, &urlLen, nil, 0, &dataLen
      )
      if !a11_status_is_ok(probe) && a11_status_code(probe) != A11_STATUS_OUT_OF_RANGE.rawValue {
        a11_status_destroy(&probe)
        continue
      }
      a11_status_destroy(&probe)
      var urlBytes = [CChar](repeating: 0, count: max(1, urlLen))
      var dataBytes = Data(count: dataLen)
      var st = urlBytes.withUnsafeMutableBufferPointer { uBuf in
        dataBytes.withUnsafeMutableBytes { dBuf in
          let dPtr = dBuf.bindMemory(to: UInt8.self).baseAddress
          return a11_status_copy_payload_at(
            raw, idx, uBuf.baseAddress, urlLen, &urlLen, dPtr, dataLen, &dataLen
          )
        }
      }
      if a11_status_is_ok(st) {
        let url = urlBytes.withUnsafeBufferPointer { buf in
          String(decoding: UnsafeRawBufferPointer(buf).prefix(urlLen), as: UTF8.self)
        }
        payloads.append(A11StatusPayload(typeURL: url, data: dataBytes))
      } else {
        a11_status_destroy(&st)
      }
    }
    return A11Status(code: code, message: message, payloads: payloads)
  }

  @usableFromInline
  internal func withOwnedCStatus<R>(_ body: (a11_status_t) throws -> R) rethrows -> R {
    if isOK {
      return try body(a11_status_t(_opaque: 0))
    }
    var raw: a11_status_t = withCStringView(message) { msgView in
      if let first = payloads.first {
        return withCStringView(first.typeURL) { urlView in
          withCBytesView(first.data) { dataView in
            a11_status_make_with_payload(code.rawValue, msgView, urlView, dataView)
          }
        }
      }
      return a11_status_make(code.rawValue, msgView)
    }
    defer { a11_status_destroy(&raw) }
    return try body(raw)
  }
}

@inlinable
@inline(__always)
internal func checkStatus(_ raw: a11_status_t) throws {
  if !a11_status_is_ok(raw) {
    throw A11Status.consume(raw)
  }
}

@inlinable
@inline(__always)
internal func withCStringView<R>(
  _ string: String,
  _ body: (a11_string_view_t) throws -> R
) rethrows -> R {
  if string.isEmpty {
    return try body(a11_string_view_t(data: nil, size: 0))
  }
  var copy = string
  return try copy.withUTF8 { buf in
    let ptr = buf.baseAddress.map { UnsafeRawPointer($0).assumingMemoryBound(to: CChar.self) }
    return try body(a11_string_view_t(data: ptr, size: buf.count))
  }
}

@inlinable
@inline(__always)
internal func withCBytesView<R>(_ data: Data, _ body: (a11_bytes_view_t) throws -> R) rethrows -> R {
  if data.isEmpty {
    return try body(a11_bytes_view_t(data: nil, size: 0))
  }
  return try data.withUnsafeBytes { rawBuf in
    let ptr = rawBuf.baseAddress?.assumingMemoryBound(to: UInt8.self)
    return try body(a11_bytes_view_t(data: ptr, size: rawBuf.count))
  }
}

@usableFromInline
internal func stringFromView(_ view: a11_string_view_t) -> String {
  guard let ptr = view.data, view.size > 0 else { return "" }
  return String(
    decoding: UnsafeBufferPointer(
      start: UnsafeRawPointer(ptr).assumingMemoryBound(to: UInt8.self),
      count: view.size
    ),
    as: UTF8.self
  )
}

@usableFromInline
internal func dataFromView(_ view: a11_bytes_view_t) -> Data {
  guard let ptr = view.data, view.size > 0 else { return Data() }
  return Data(bytes: ptr, count: view.size)
}

internal func copyCString(
  _ fn: (UnsafeMutablePointer<CChar>?, Int, UnsafeMutablePointer<Int>?) -> a11_status_t
) throws -> String {
  var need = 0
  let stackResult: String? = try withUnsafeTemporaryAllocation(of: CChar.self, capacity: 256) { buf in
    var st = fn(buf.baseAddress, buf.count, &need)
    if a11_status_is_ok(st) {
      return String(decoding: UnsafeRawBufferPointer(buf).prefix(need), as: UTF8.self)
    }
    if a11_status_code(st) != A11_STATUS_OUT_OF_RANGE.rawValue {
      throw A11Status.consume(st)
    }
    a11_status_destroy(&st)
    return nil
  }
  if let stackResult {
    return stackResult
  }
  var heap = [CChar](repeating: 0, count: max(1, need))
  try heap.withUnsafeMutableBufferPointer { buf in
    try checkStatus(fn(buf.baseAddress, need, &need))
  }
  return heap.withUnsafeBufferPointer { buf in
    String(decoding: UnsafeRawBufferPointer(buf).prefix(need), as: UTF8.self)
  }
}
