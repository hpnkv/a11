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

public enum A11ObsExporter: Int32, Sendable {
  case inMemory = 1
  case ostream = 2
  case otlpHttp = 3
}

public enum A11Obs {
  public static func configure(
    serviceName: String = "a11",
    exporter: A11ObsExporter = .inMemory,
    otlpEndpoint: String = "",
    simpleProcessor: Bool = true
  ) throws {
    try withCStringView(serviceName) { svcView in
      try withCStringView(otlpEndpoint) { epView in
        try checkStatus(
          a11_obs_configure(svcView, exporter.rawValue, epView, nil, 0, simpleProcessor)
        )
      }
    }
  }

  public static var isConfigured: Bool { a11_obs_is_configured() }
  public static var recordedSpanCount: Int { a11_obs_recorded_span_count() }

  public static func clearRecordedSpans() {
    a11_obs_clear_recorded_spans()
  }

  public static func shutdown() {
    a11_obs_shutdown()
  }
}

public enum A11ObsSpanKind: Int32, Sendable {
  case `internal` = 0
  case server = 1
  case client = 2
  case producer = 3
  case consumer = 4
}

/// Owned inline OpenTelemetry span (`a11::obs::Span`).
public final class A11ObsSpan: @unchecked Sendable {
  internal var raw: a11_obs_span_t

  internal init(owned raw: a11_obs_span_t) {
    self.raw = raw
  }

  deinit {
    a11_obs_span_destroy(&raw)
  }

  public static func startRoot(
    name: String,
    kind: A11ObsSpanKind = .internal,
    preassignedTraceId: String = ""
  ) throws -> A11ObsSpan {
    var span = a11_obs_span_t()
    try withCStringView(name) { nView in
      try withCStringView(preassignedTraceId) { tView in
        try checkStatus(a11_obs_start_root_span(nView, kind.rawValue, tView, &span))
      }
    }
    return A11ObsSpan(owned: span)
  }

  public static func startChild(
    name: String,
    kind: A11ObsSpanKind = .internal,
    parent: A11ObsSpan
  ) throws -> A11ObsSpan {
    var span = a11_obs_span_t()
    try withCStringView(name) { nView in
      try checkStatus(a11_obs_start_child_span(nView, kind.rawValue, &parent.raw, &span))
    }
    return A11ObsSpan(owned: span)
  }

  public var isRecording: Bool { a11_obs_span_is_recording(&raw) }

  public var traceId: String {
    (try? copyCString { dst, cap, outLen in
      a11_obs_span_trace_id_copy(&raw, dst, cap, outLen)
    }) ?? ""
  }

  public var spanId: String {
    (try? copyCString { dst, cap, outLen in
      a11_obs_span_span_id_copy(&raw, dst, cap, outLen)
    }) ?? ""
  }

  public func setAttribute(_ key: String, value: String) {
    withCStringView(key) { kView in
      withCStringView(value) { vView in
        a11_obs_span_set_string_attribute(&raw, kView, vView)
      }
    }
  }

  public func setAttribute(_ key: String, value: Int64) {
    withCStringView(key) { kView in
      a11_obs_span_set_int_attribute(&raw, kView, value)
    }
  }

  public func addEvent(_ name: String) {
    withCStringView(name) { nView in
      a11_obs_span_add_event(&raw, nView)
    }
  }

  public func setStatus(_ status: A11Status) {
    status.withOwnedCStatus { cStatus in
      a11_obs_span_set_status(&raw, cStatus)
    }
  }

  public func end() {
    a11_obs_span_end(&raw)
  }
}

extension A11ActionRegistry {
  public func registerHttpActions() throws {
    try checkStatus(a11_register_http_actions(&raw))
  }
}

public struct A11AudioDeviceInfo: Sendable, Equatable {
  public let index: Int32
  public let maxInputChannels: Int32
  public let defaultSampleRate: Double
  public let isDefaultInput: Bool
  public let name: String
  public let hostAPI: String
}

public enum A11Audio {
  public static func listInputDevices() throws -> [A11AudioDeviceInfo] {
    var count = 0
    var probe = a11_audio_list_input_devices(nil, 0, &count)
    if !a11_status_is_ok(probe) && a11_status_code(probe) != A11_STATUS_OUT_OF_RANGE.rawValue {
      throw A11Status.consume(probe)
    }
    a11_status_destroy(&probe)
    if count == 0 { return [] }
    var rawDevices = [a11_audio_device_info_t](repeating: a11_audio_device_info_t(), count: count)
    try rawDevices.withUnsafeMutableBufferPointer { buf in
      try checkStatus(a11_audio_list_input_devices(buf.baseAddress, buf.count, &count))
    }
    return rawDevices.prefix(count).map { dev in
      let nameStr = withUnsafeBytes(of: dev.name) { raw in
        String(cString: raw.bindMemory(to: CChar.self).baseAddress!)
      }
      let apiStr = withUnsafeBytes(of: dev.host_api) { raw in
        String(cString: raw.bindMemory(to: CChar.self).baseAddress!)
      }
      return A11AudioDeviceInfo(
        index: dev.index,
        maxInputChannels: dev.max_input_channels,
        defaultSampleRate: dev.default_sample_rate,
        isDefaultInput: dev.is_default_input,
        name: nameStr,
        hostAPI: apiStr
      )
    }
  }

  public static func registerActions(in registry: A11ActionRegistry) throws {
    try checkStatus(a11_register_audio_actions(&registry.raw))
  }
}

public enum A11Search {
  public static func registerActions(in registry: A11ActionRegistry, rootDir: String) throws {
    try withCStringView(rootDir) { rView in
      try checkStatus(a11_register_search_actions(&registry.raw, rView))
    }
  }
}

public struct A11WebRenderResult: Sendable, Equatable {
  public let statusCode: Int32
  public let finalURL: String
  public let html: String
  public let text: String
}

public enum A11WebRender {
  public static func render(
    url: String,
    userAgent: String = "",
    maxRedirects: Int32 = 5,
    timeoutMillis: Int64 = 15_000,
    includeImage: Bool = false
  ) throws -> A11WebRenderResult {
    var raw = a11_web_render_result_t()
    try withCStringView(url) { uView in
      try withCStringView(userAgent) { uaView in
        try checkStatus(
          a11_render_web_page(uView, uaView, maxRedirects, timeoutMillis, includeImage, &raw)
        )
      }
    }
    defer { a11_web_render_result_destroy(&raw) }
    return A11WebRenderResult(
      statusCode: raw.status_code,
      finalURL: stringFromView(a11_owned_string_view(&raw.final_url)),
      html: stringFromView(a11_owned_string_view(&raw.html)),
      text: stringFromView(a11_owned_string_view(&raw.text))
    )
  }
}

public final class A11SignallingService: @unchecked Sendable {
  internal var raw = a11_signalling_service_t()

  public init() throws {
    try checkStatus(a11_signalling_service_init(&raw))
  }

  deinit {
    a11_signalling_service_destroy(&raw)
  }
}

public typealias A11WebRtcWireServer = A11WebRtcServer

public final class A11WebRtcServer: @unchecked Sendable {
  private var service: A11Service?
  private var raw = a11_webrtc_wire_server_t()

  public init(
    identity: String,
    signalling: A11SignallingService,
    service: A11Service
  ) throws {
    self.service = service
    try withCStringView(identity) { idView in
      try checkStatus(a11_webrtc_wire_server_create(idView, &signalling.raw, &service.raw, &raw))
    }
  }

  public convenience init(
    identity: String,
    signalling: A11SignallingService,
    registry: A11ActionRegistry,
    nodeMap: A11NodeMap? = nil
  ) throws {
    let svc = try A11Service(registry: registry, sharedNodeMap: nodeMap)
    try self.init(identity: identity, signalling: signalling, service: svc)
  }

  public init(
    identity: String,
    signalling: A11SignallingService,
    onStream: @escaping A11StreamHandler
  ) throws {
    self.service = nil
    let box = A11StreamHandlerBox(onStream)
    try withCStringView(identity) { idView in
      let ctx = Unmanaged.passRetained(box).toOpaque()
      try checkStatus(
        a11_webrtc_wire_server_create_with_handler(
          idView, &signalling.raw,
          streamHandlerTrampoline, ctx, streamHandlerDestroy,
          &raw
        )
      )
    }
  }

  deinit {
    var st = a11_webrtc_wire_server_stop(&raw)
    if !a11_status_is_ok(st) { a11_status_destroy(&st) }
    a11_webrtc_wire_server_destroy(&raw)
  }

  public func stop() throws {
    try checkStatus(a11_webrtc_wire_server_stop(&raw))
  }
}

public final class A11HttpSseServer: @unchecked Sendable {
  private var service: A11Service?
  private var raw = a11_http_sse_server_t()
  public let port: UInt16

  public init(
    host: String = "127.0.0.1",
    port: UInt16 = 0,
    service: A11Service,
    certPemFile: String = "",
    keyPemFile: String = ""
  ) throws {
    var tmp = a11_http_sse_server_t()
    var boundPort: UInt16 = 0
    try withCStringView(host) { hView in
      try withCStringView(certPemFile) { cView in
        try withCStringView(keyPemFile) { kView in
          try checkStatus(
            a11_http_sse_server_create(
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
    var tmp = a11_http_sse_server_t()
    var boundPort: UInt16 = 0
    let box = A11StreamHandlerBox(onStream)
    try withCStringView(host) { hView in
      try withCStringView(certPemFile) { cView in
        try withCStringView(keyPemFile) { kView in
          let ctx = Unmanaged.passRetained(box).toOpaque()
          try checkStatus(
            a11_http_sse_server_create_with_handler(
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
    var st = a11_http_sse_server_stop(&raw)
    if !a11_status_is_ok(st) { a11_status_destroy(&st) }
    a11_http_sse_server_destroy(&raw)
  }

  public func stop() throws {
    try checkStatus(a11_http_sse_server_stop(&raw))
  }
}
