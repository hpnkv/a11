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

public struct A11Features: OptionSet, Sendable, Equatable {
  public let rawValue: UInt64
  public init(rawValue: UInt64) { self.rawValue = rawValue }

  public static let foundations = A11Features(rawValue: 1 << 0)
  public static let search = A11Features(rawValue: 1 << 1)
  public static let searchGit = A11Features(rawValue: 1 << 2)
  public static let runtime = A11Features(rawValue: 1 << 3)
  public static let sqlite = A11Features(rawValue: 1 << 4)
  public static let redis = A11Features(rawValue: 1 << 5)
  public static let http = A11Features(rawValue: 1 << 6)
  public static let webrtc = A11Features(rawValue: 1 << 7)
  public static let audio = A11Features(rawValue: 1 << 8)
  public static let flowActions = A11Features(rawValue: 1 << 9)
  public static let otlpHTTP = A11Features(rawValue: 1 << 10)
  public static let processLocal = A11Features(rawValue: 1 << 11)
  public static let ioShm = A11Features(rawValue: 1 << 12)
  public static let shmWireStream = A11Features(rawValue: 1 << 13)
  public static let zstd = A11Features(rawValue: 1 << 14)
  public static let searchActions = A11Features(rawValue: 1 << 15)
}

public struct A11AbiInfo: Sendable, Equatable {
  public let abiMajor: UInt32
  public let abiMinor: UInt32
  public let pointerSize: UInt32
  public let features: A11Features
  public let pageSize: UInt64
  public let version: String
  public let targetOS: String
  public let targetArch: String
}

public struct A11HandleCounters: Sendable, Equatable {
  public let liveStatuses: UInt64
  public let liveBuffers: UInt64
  public let liveFutures: UInt64
  public let livePromises: UInt64
  public let liveRuntimeHandles: UInt64

  public var total: UInt64 {
    liveStatuses + liveBuffers + liveFutures + livePromises + liveRuntimeHandles
  }
}

public enum A11Runtime {
  public static func abiInfo() throws -> A11AbiInfo {
    var raw = a11_abi_info_t()
    raw.struct_size = UInt32(MemoryLayout<a11_abi_info_t>.size)
    try checkStatus(a11_query_abi_info(&raw))
    return A11AbiInfo(
      abiMajor: raw.abi_major,
      abiMinor: raw.abi_minor,
      pointerSize: raw.pointer_size,
      features: A11Features(rawValue: raw.features),
      pageSize: raw.page_size,
      version: raw.version.map { String(cString: $0) } ?? "",
      targetOS: raw.target_os.map { String(cString: $0) } ?? "",
      targetArch: raw.target_arch.map { String(cString: $0) } ?? ""
    )
  }

  public static func fiberReport() -> String {
    var owned = a11_owned_string_t()
    var status = a11_format_fiber_report(&owned)
    if !a11_status_is_ok(status) {
      a11_status_destroy(&status)
      return ""
    }
    defer { a11_owned_string_destroy(&owned) }
    return stringFromView(a11_owned_string_view(&owned))
  }

  public static func setFiberWatchdog(seconds: UInt32) {
    a11_set_fiber_watchdog_seconds(seconds)
  }

  public static func handleCounters() throws -> A11HandleCounters {
    var raw = a11_handle_counters_t()
    raw.struct_size = UInt32(MemoryLayout<a11_handle_counters_t>.size)
    try checkStatus(a11_get_handle_counters(&raw))
    return A11HandleCounters(
      liveStatuses: raw.live_statuses,
      liveBuffers: raw.live_buffers,
      liveFutures: raw.live_futures,
      livePromises: raw.live_promises,
      liveRuntimeHandles: raw.live_runtime_handles
    )
  }
}
