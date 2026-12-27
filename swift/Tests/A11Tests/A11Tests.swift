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

import A11
import Foundation
import XCTest

private final class LockedList<Element: Sendable>: @unchecked Sendable {
  private let lock = NSLock()
  private var items: [Element] = []

  func append(_ item: Element) {
    lock.withLock { items.append(item) }
  }

  var snapshot: [Element] {
    lock.withLock { items }
  }
}

private func repoTestdataURL(_ filename: String) -> URL {
  URL(fileURLWithPath: #filePath)
    .deletingLastPathComponent()  // A11Tests
    .deletingLastPathComponent()  // Tests
    .deletingLastPathComponent()  // swift
    .deletingLastPathComponent()  // repo root
    .appendingPathComponent("testdata")
    .appendingPathComponent(filename)
}

private func unixNanosFromNow(_ offsetNanos: Int64) -> Int64 {
  Int64(Date().timeIntervalSince1970 * 1_000_000_000) + offsetNanos
}

final class A11Tests: XCTestCase {
  func testAbiStatusAndFiberReport() throws {
    let before = try A11Runtime.handleCounters().total
    do {
      let info = try A11Runtime.abiInfo()
      XCTAssertEqual(info.abiMajor, 2)
      XCTAssertEqual(info.abiMinor, 2)
      XCTAssertGreaterThanOrEqual(info.pageSize, 4096)
      XCTAssertTrue(info.features.contains(.foundations))
      XCTAssertFalse(A11Runtime.onFiber)

      let report = A11Runtime.fiberReport()
      XCTAssertFalse(report.isEmpty)

      let orig = A11Status(
        code: .aborted,
        message: "stream cancelled",
        payloads: [A11StatusPayload(typeURL: "type.a11.test/p", data: Data("ok".utf8))]
      )
      let chunk = try A11Chunk.fromStatus(orig)
      XCTAssertTrue(chunk.isStatus)
      let decoded = try chunk.decodeStatus()
      XCTAssertEqual(decoded.code, .aborted)
      XCTAssertEqual(decoded.message, "stream cancelled")
      XCTAssertEqual(decoded.payloads.count, 1)
      XCTAssertEqual(decoded.payloads[0].typeURL, "type.a11.test/p")
      XCTAssertEqual(decoded.payloads[0].data, Data("ok".utf8))
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testSerialTagsAndStatusChunkParity() throws {
    let before = try A11Runtime.handleCounters().total
    do {
      let tagsData = try Data(contentsOf: repoTestdataURL("serial_tags.json"))
      let tagsObj = try XCTUnwrap(
        try JSONSerialization.jsonObject(with: tagsData) as? [String: Any]
      )

      let mediaTypes = try XCTUnwrap(tagsObj["media_types"] as? [String: String])
      let swiftMedia: [String: String] = [
        "json": A11SerialTags.MediaTypes.json,
        "msgpack": A11SerialTags.MediaTypes.msgpack,
        "text": A11SerialTags.MediaTypes.text,
        "bytes": A11SerialTags.MediaTypes.bytes,
      ]
      XCTAssertEqual(swiftMedia, mediaTypes)

      let coreTags = try XCTUnwrap(tagsObj["core"] as? [String: String])
      let swiftCore: [String: String] = [
        "chunk_metadata": A11SerialTags.Core.chunkMetadata,
        "chunk": A11SerialTags.Core.chunk,
        "node_ref": A11SerialTags.Core.nodeRef,
        "node_fragment": A11SerialTags.Core.nodeFragment,
        "port": A11SerialTags.Core.port,
        "action_message": A11SerialTags.Core.actionMessage,
        "wire_message": A11SerialTags.Core.wireMessage,
        "status": A11SerialTags.Core.status,
        "time": A11SerialTags.Core.time,
        "duration": A11SerialTags.Core.duration,
      ]
      XCTAssertEqual(swiftCore, coreTags)

      let sdkTags = try XCTUnwrap(tagsObj["sdk"] as? [String: String])
      let swiftSdk: [String: String] = [
        "interaction": A11SerialTags.SDK.interaction,
        "peer": A11SerialTags.SDK.peer,
        "action_config": A11SerialTags.SDK.actionConfig,
        "usage_metadata": A11SerialTags.SDK.usageMetadata,
        "interact_with_antigravity_config": A11SerialTags.SDK.interactWithAntigravityConfig,
        "interact_with_claude_config": A11SerialTags.SDK.interactWithClaudeConfig,
        "interact_with_claude_code_config": A11SerialTags.SDK.interactWithClaudeCodeConfig,
        "interact_with_gemini_config": A11SerialTags.SDK.interactWithGeminiConfig,
        "interact_with_gpt_config": A11SerialTags.SDK.interactWithGptConfig,
        "interact_with_codex_config": A11SerialTags.SDK.interactWithCodexConfig,
        "interact_with_ollama_config": A11SerialTags.SDK.interactWithOllamaConfig,
        "interact_with_openrouter_config": A11SerialTags.SDK.interactWithOpenRouterConfig,
        "interact_with_vllm_config": A11SerialTags.SDK.interactWithVllmConfig,
        "interact_with_gemma_config": A11SerialTags.SDK.interactWithGemmaConfig,
      ]
      XCTAssertEqual(swiftSdk, sdkTags)

      let audioTags = try XCTUnwrap(tagsObj["audio"] as? [String: String])
      let swiftAudio: [String: String] = [
        "audio_buffer": A11SerialTags.Audio.audioBuffer,
        "audio_input_options": A11SerialTags.Audio.audioInputOptions,
        "speech_recognizer_options": A11SerialTags.Audio.speechRecognizerOptions,
        "audio_device_info": A11SerialTags.Audio.audioDeviceInfo,
        "audio_control_event": A11SerialTags.Audio.audioControlEvent,
        "audio_capture_event": A11SerialTags.Audio.audioCaptureEvent,
        "transcription_event": A11SerialTags.Audio.transcriptionEvent,
      ]
      XCTAssertEqual(swiftAudio, audioTags)

      let statusData = try Data(contentsOf: repoTestdataURL("status_chunk.json"))
      let statusObj = try XCTUnwrap(
        try JSONSerialization.jsonObject(with: statusData) as? [String: Any]
      )
      XCTAssertEqual(statusObj["mimetype"] as? String, A11StatusChunk.mimetype)
      XCTAssertEqual(statusObj["close_attribute"] as? String, A11StatusChunk.closeAttribute)

      let cases = try XCTUnwrap(statusObj["cases"] as? [[String: Any]])
      for tc in cases {
        let codeNum = try XCTUnwrap(tc["code"] as? Int)
        let message = try XCTUnwrap(tc["message"] as? String)
        let details = try XCTUnwrap(tc["details"] as? [Any])
        let expectedBase64 = try XCTUnwrap(tc["base64"] as? String)
        let code = try XCTUnwrap(A11StatusCode(rawValue: Int32(codeNum)))

        var payloads: [A11StatusPayload] = []
        if !details.isEmpty {
          let detailsJSON = try JSONSerialization.data(withJSONObject: details, options: [])
          payloads.append(
            A11StatusPayload(
              typeURL: A11StatusChunk.detailsPayloadTypeURL,
              data: detailsJSON
            )
          )
        }
        let st = A11Status(code: code, message: message, payloads: payloads)
        let chunk = try A11Chunk.fromStatus(st)
        XCTAssertTrue(chunk.isStatus)
        XCTAssertEqual(chunk.mimetype, A11StatusChunk.mimetype)
        XCTAssertEqual(chunk.data.base64EncodedString(), expectedBase64)

        let roundTripped = try chunk.decodeStatus()
        XCTAssertEqual(roundTripped.code, code)
        XCTAssertEqual(roundTripped.message, message)
      }
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testBufferBuilderReserveAdvanceAndSlicing() throws {
    let before = try A11Runtime.handleCounters().total
    do {
      let builder = try A11BufferBuilder(initialCapacity: 64)
      try builder.append(Data("hello ".utf8))
      try builder.writeDirect(minBytes: 5, maxBytes: 16) { dst in
        let bytes = Array("swift".utf8)
        for i in 0..<bytes.count { dst[i] = bytes[i] }
        return bytes.count
      }
      let buf = try builder.commit()
      XCTAssertEqual(buf.count, 11)
      var rawDst = [UInt8](repeating: 0, count: 5)
      try rawDst.withUnsafeMutableBytes { dst in
        try buf.copyTo(offset: 6, into: dst)
      }
      XCTAssertEqual(Data(rawDst), Data("swift".utf8))
      let slice = try buf.slice(offset: 6, length: 5, detach: true)
      XCTAssertEqual(try slice.copyData(), Data("swift".utf8))
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testSleepCancellationBlockingPoolStrandAndAbi21Concurrency() async throws {
    let before = try A11Runtime.handleCounters().total
    do {
      // Short sleep completes normally.
      try await A11Runtime.sleep(nanoseconds: 5_000_000)

      // Long sleep cancels promptly on Swift Task cancellation.
      let sleepTask = Task {
        try await A11Runtime.sleep(nanoseconds: 30_000_000_000)
      }
      try await Task.sleep(nanoseconds: 10_000_000)
      sleepTask.cancel()
      do {
        try await sleepTask.value
        XCTFail("Expected sleep cancellation to throw")
      } catch is CancellationError {
        // Expected.
      } catch let st as A11Status where st.code == .cancelled {
        // Also expected if native cancellation settles first.
      }

      // CancellationSource parent -> linked child propagation + sleep cancel.
      do {
        let parent = try A11CancellationSource()
        let child = try A11CancellationSource(linkedTo: parent)
        XCTAssertFalse(parent.isCancelled)
        XCTAssertFalse(child.isCancelled)

        let cancelSleepTask = Task {
          try await A11Runtime.sleep(nanoseconds: 30_000_000_000, cancelSource: child)
        }
        try await Task.sleep(nanoseconds: 10_000_000)
        parent.cancel(code: .cancelled, reason: "parent stop")
        XCTAssertTrue(parent.isCancelled)
        XCTAssertTrue(child.isCancelled)
        do {
          try await cancelSleepTask.value
          XCTFail("Expected linked CancellationSource to cancel sleep")
        } catch let st as A11Status where st.code == .cancelled {
          // Expected.
        }
      }

      // BlockingPool executes on OS worker threads separate from Swift/fiber threads.
      do {
        let pool = try A11BlockingPool(workers: 2, queueCapacity: 16)
        XCTAssertEqual(pool.concurrency, 2)
        XCTAssertFalse(pool.isWorker)
        let seen = LockedList<Bool>()
        try pool.execute {
          seen.append(pool.isWorker)
        }
        try pool.post {
          seen.append(pool.isWorker)
        }
        pool.waitIdle()
        XCTAssertEqual(seen.snapshot, [true, true])
      }

      // Strand serializes FIFO tasks on A11 fibers and supports drain/close.
      do {
        let strand = try A11Strand(maxBatchPerTurn: 8)
        XCTAssertFalse(strand.isClosed)
        let order = LockedList<Int>()
        for i in 0..<5 {
          try await strand.post {
            order.append(i)
          }
        }
        try await strand.drain()
        XCTAssertEqual(order.snapshot, [0, 1, 2, 3, 4])
        strand.close()
        XCTAssertTrue(strand.isClosed)
      }

      // TaskGroup: spawn, track, seal, drain, and cancelAll.
      do {
        let group = try A11TaskGroup(policy: .runToCompletion)
        let hits = LockedList<Int>()
        for i in 0..<4 {
          try group.spawn {
            hits.append(i)
          }
        }
        let tracked = try A11Runtime.submitTask {
          hits.append(99)
        }
        try group.track(tracked)
        group.seal()
        try await group.drain()
        try await tracked.wait()
        XCTAssertEqual(group.activeCount, 0)
        XCTAssertEqual(Set(hits.snapshot), Set([0, 1, 2, 3, 99]))
      }

      // Semaphore + SemaphorePermit: sync tryAcquire + async contended acquire.
      do {
        let sem = try A11Semaphore(capacity: 2)
        XCTAssertEqual(sem.capacity, 2)
        XCTAssertEqual(sem.available, 2)

        let p1 = try XCTUnwrap(sem.tryAcquire(count: 2))
        XCTAssertTrue(p1.held)
        XCTAssertEqual(p1.count, 2)
        XCTAssertEqual(sem.available, 0)
        XCTAssertNil(sem.tryAcquire(count: 1))

        let waiter = Task {
          try await sem.acquire(count: 1)
        }
        try await Task.sleep(nanoseconds: 10_000_000)
        p1.release()
        XCTAssertFalse(p1.held)

        let p2 = try await waiter.value
        XCTAssertTrue(p2.held)
        XCTAssertEqual(p2.count, 1)
        XCTAssertEqual(sem.available, 1)
        p2.release()
        XCTAssertEqual(sem.available, 2)
      }

      // Notification: async wait woken by notify() + deadline expiry.
      do {
        let notif = try A11Notification()
        XCTAssertFalse(notif.hasBeenNotified)

        let waiter = Task {
          try await notif.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        }
        try await Task.sleep(nanoseconds: 10_000_000)
        XCTAssertTrue(notif.notify())
        XCTAssertFalse(notif.notify())
        XCTAssertTrue(notif.hasBeenNotified)
        XCTAssertTrue(notif.tryWait())
        try await waiter.value
        // Lock-free fast path when already notified.
        try await notif.wait()

        let cancelNotif = try A11Notification()
        let cs = try A11CancellationSource()
        let cancelWaiter = Task {
          try await cancelNotif.wait(cancelSource: cs)
        }
        try await Task.sleep(nanoseconds: 10_000_000)
        cs.cancel(code: .cancelled, reason: "abort wait")
        do {
          try await cancelWaiter.value
          XCTFail("Expected cancelled notification wait to throw")
        } catch let st as A11Status where st.code == .cancelled {
          // Expected.
        }
      }
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testNodeBatchPutTakePutBufferPutChunkMoveAndWireMessage() async throws {
    let before = try A11Runtime.handleCounters().total
    do {
      let nm = try A11NodeMap()
      let node = try nm.get("batch-node")
      let payloads = (0..<64).map { Data("chunk-\($0)".utf8) }
      try await node.putBytesBatch(payloads, mimetype: A11SerialTags.MediaTypes.text, finalChunk: true)

      let taken = try node.tryTakeChunks(maxCount: 64)
      XCTAssertEqual(taken.count, 64)
      XCTAssertEqual(taken.first?.text, "chunk-0")
      XCTAssertEqual(taken.last?.text, "chunk-63")
      XCTAssertEqual(taken.first?.mimetype, A11SerialTags.MediaTypes.text)
      let firstZeroCopy = taken.first?.withUnsafeBytes { raw in
        String(decoding: raw, as: UTF8.self)
      }
      XCTAssertEqual(firstZeroCopy, "chunk-0")
      let eofChunk = try await node.nextChunk()
      XCTAssertNil(eofChunk)

      // Zero-copy contiguous batch put + zero-ARC tryTakeBytes.
      let nodeZeroCopy = try nm.get("zero-copy-batch")
      var packed = Data()
      var ranges: [Range<Int>] = []
      for i in 0..<16 {
        let start = packed.count
        packed.append(Data("item-\(i)".utf8))
        ranges.append(start..<packed.count)
      }
      try await nodeZeroCopy.putBytesBatch(
        contiguous: packed,
        ranges: ranges,
        mimetype: A11SerialTags.MediaTypes.text,
        finalChunk: true
      )
      var visited: [String] = []
      let takenCount = try nodeZeroCopy.tryTakeBytes(maxCount: 16) { bytes in
        visited.append(String(decoding: bytes, as: UTF8.self))
      }
      XCTAssertEqual(takenCount, 16)
      XCTAssertEqual(visited.first, "item-0")
      XCTAssertEqual(visited.last, "item-15")
      let zeroCopyEof = try await nodeZeroCopy.nextChunk()
      XCTAssertNil(zeroCopyEof)

      // putBuffer + putChunkMove
      let node2 = try nm.get("move-node")
      let buf = try A11Buffer(copying: Data("from-buffer".utf8))
      try await node2.putBuffer(buf, mimetype: "text/plain", finalChunk: false)
      let movable = try A11Chunk(text: "moved-chunk", mimetype: "text/plain")
      try await node2.putChunkMove(movable, finalChunk: true)

      let c1 = try await node2.nextChunk()
      let c2 = try await node2.nextChunk()
      let c3 = try await node2.nextChunk()
      XCTAssertEqual(c1?.text, "from-buffer")
      XCTAssertEqual(c2?.text, "moved-chunk")
      XCTAssertNil(c3)

      // WireMessage msgpack round-trip + SessionWithRecv send/recv/halfClose/done
      let hdrMsg = try A11WireMessage()
      try hdrMsg.setHeader("x-trace", value: Data("abc".utf8))
      XCTAssertEqual(hdrMsg.headerCount, 1)
      XCTAssertEqual(hdrMsg.fragmentCount, 0)
      XCTAssertEqual(hdrMsg.actionCount, 0)
      let encoded = try hdrMsg.toMsgpack()
      let decoded = try A11WireMessage(msgpack: try encoded.copyData())
      XCTAssertEqual(decoded.headerCount, 1)

      // Produce a non-empty WireMessage (carrying an action call) and relay it
      // through SessionWithRecv.send / recv / halfClose / done.
      let pingReg = try A11ActionRegistry()
      try pingReg.register(schema: A11ActionSchema(name: "ping", description: "Ping")) { _ in }
      let (p1, p2) = try A11WireStream.inProcessPair()
      let producerSess = try A11Session(nodeMap: nm, registry: pingReg)
      let captureSess = try A11SessionWithRecv()
      try await producerSess.addStream(p1, accept: false)
      try await captureSess.addStream(p2, accept: true)
      let pingCall = try pingReg.makeAction(
        name: "ping", nodeMap: nm, stream: p1, session: producerSess
      )
      try await pingCall.call()
      let rawActionMsg = try await captureSess.recv()
      let actionMsg = try XCTUnwrap(rawActionMsg)
      XCTAssertEqual(actionMsg.actionCount, 1)
      try pingCall.cancel()
      try producerSess.abort(A11Status(code: .cancelled, message: "captured"))
      _ = try? await producerSess.done()
      _ = try? await captureSess.done()

      let (s1, s2) = try A11WireStream.inProcessPair()
      let sess1 = try A11SessionWithRecv()
      let sess2 = try A11SessionWithRecv()
      try await sess1.addStream(s1, accept: false)
      try await sess2.addStream(s2, accept: true)
      try sess1.send(actionMsg)
      try sess1.halfClose()

      let gotMsg = try await sess2.recv()
      XCTAssertNotNil(gotMsg)
      XCTAssertEqual(gotMsg?.actionCount, 1)
      let eofMsg = try await sess2.recv()
      XCTAssertNil(eofMsg)
      try sess2.halfClose()
      try await sess1.done()
      try await sess2.done()
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testStreamingEchoSQLiteFlowAndExpandedTransports() async throws {
    let before = try A11Runtime.handleCounters().total
    let tmpDir = FileManager.default.temporaryDirectory
      .appendingPathComponent("a11-swift-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: tmpDir) }
    let tmpDb = tmpDir.appendingPathComponent("store.sqlite").path

    do {
      let reg = try A11ActionRegistry()
      try A11Audio.registerActions(in: reg)
      try A11Search.registerActions(in: reg, rootDir: tmpDir.path)
      try reg.registerHttpActions()
      XCTAssertTrue(reg.isRegistered("search_content"))
      XCTAssertTrue(reg.isRegistered("make_http_request"))
      XCTAssertTrue(reg.isRegistered("web-fetch"))
      XCTAssertTrue(reg.isRegistered("web-render"))

      let schema = A11ActionSchema(
        name: "echo",
        description: "Swift echo",
        inputs: [A11PortSpec(name: "in", type: "text/plain", required: true)],
        outputs: [A11PortSpec(name: "out", type: "text/plain", required: true)]
      )
      try reg.register(schema: schema) { action in
        let input = try action.input("in")
        let output = try action.output("out")
        for try await chunk in input.chunks() {
          try await output.put(chunk)
        }
        try await output.finalize(wait: true, closeWriter: true)
      }

      // Service.describe check
      do {
        let svc = try A11Service(registry: reg)
        let desc = try svc.describe(actionName: "echo")
        XCTAssertTrue(desc.contains("echo"))
      }

      // 1) Local SQLite-backed run + reopen (explicit SQLiteChunkStoreFactory)
      do {
        let factory = try A11SQLiteChunkStoreFactory(path: tmpDb)
        let nm = try A11NodeMap(sqliteFactory: factory)
        let act = try reg.makeAction(name: "echo", nodeMap: nm)
        let input = try act.input("in")
        let output = try act.output("out")

        let runTask = Task { try await act.run() }
        try await input.put(bytes: Data("alpha".utf8), mimetype: "text/plain")
        try await input.put(bytes: Data("beta".utf8), mimetype: "text/plain", final: true)

        var received: [String] = []
        for try await chunk in output.chunks() {
          received.append(chunk.text)
        }
        XCTAssertEqual(received, ["alpha", "beta"])
        try await runTask.value
        try await act.waitForCleanup()
      }
      do {
        let reopenedFactory = try A11SQLiteChunkStoreFactory(path: tmpDb)
        let reopened = try A11NodeMap(sqliteFactory: reopenedFactory)
        XCTAssertNotNil(reopened)
      }

      // 2) Live WebSocket server + client
      do {
        let wsServer = try A11WebSocketServer(registry: reg)
        defer { try? wsServer.stop() }
        let wsClient = try A11WireStream.websocket(url: "ws://127.0.0.1:\(wsServer.port)/a11")
        let clientMap = try A11NodeMap()
        let session = try A11Session(nodeMap: clientMap, registry: nil)
        try await session.addStream(wsClient, accept: false)
        let call = try reg.makeAction(
          name: "echo", nodeMap: clientMap, stream: wsClient, session: session
        )
        let input = try call.input("in")
        try await input.put(bytes: Data("ws".utf8), mimetype: "text/plain", final: true)
        try await call.call()
        let disp = try await call.waitForDispatch()
        XCTAssertTrue(disp.isOK)
        var got: [String] = []
        for try await chunk in try call.output("out").chunks() {
          got.append(chunk.text)
        }
        XCTAssertEqual(got, ["ws"])
        try await call.wait()
        try await call.waitForCleanup()
        try await session.close()
      }

      // 3) Live HTTP/SSE server + client + Http2Client request
      do {
        let sseServer = try A11HttpSseServer(registry: reg)
        defer { try? sseServer.stop() }
        let sseClient = try A11WireStream.httpSse(url: "http://127.0.0.1:\(sseServer.port)/sse")
        let clientMap = try A11NodeMap()
        let session = try A11Session(nodeMap: clientMap, registry: nil)
        try await session.addStream(sseClient, accept: false)
        let call = try reg.makeAction(
          name: "echo", nodeMap: clientMap, stream: sseClient, session: session
        )
        let input = try call.input("in")
        try await input.put(bytes: Data("sse".utf8), mimetype: "text/plain", final: true)
        try await call.call()
        let disp = try await call.waitForDispatch()
        XCTAssertTrue(disp.isOK)
        var got: [String] = []
        for try await chunk in try call.output("out").chunks() {
          got.append(chunk.text)
        }
        XCTAssertEqual(got, ["sse"])
        try await call.wait()
        try await call.waitForCleanup()
        try await session.close()

        // Direct Http2Client against the live local HTTP server.
        let httpClient = try await A11Http2Client.connect(
          url: "http://127.0.0.1:\(sseServer.port)",
          protocolPreference: .http11,
          verifyPeer: false
        )
        XCTAssertFalse(httpClient.protocolName.isEmpty)
        let resp = try httpClient.request(
          method: "GET",
          path: "/healthz",
          headers: [("x-client", "a11-swift")],
          timeoutNanos: 5_000_000_000
        )
        XCTAssertGreaterThan(resp.statusCode, 0)
        XCTAssertFalse(resp.protocolName.isEmpty)
        try httpClient.close()
      }

      // 4) Live TCP server + client (with zstd/auto compressing stream)
      do {
        let tcpServer = try A11TcpServer(registry: reg)
        defer { try? tcpServer.stop() }
        let tcpClient = try A11WireStream.tcp(host: "127.0.0.1", port: tcpServer.port)
        let clientMap = try A11NodeMap()
        let session = try A11Session(nodeMap: clientMap, registry: nil)
        try await session.addStream(tcpClient, accept: false)
        let call = try reg.makeAction(
          name: "echo", nodeMap: clientMap, stream: tcpClient, session: session
        )
        let input = try call.input("in")
        try await input.put(bytes: Data("tcp".utf8), mimetype: "text/plain", final: true)
        try await call.call()
        let disp = try await call.waitForDispatch()
        XCTAssertTrue(disp.isOK)
        var got: [String] = []
        for try await chunk in try call.output("out").chunks() {
          got.append(chunk.text)
        }
        XCTAssertEqual(got, ["tcp"])
        try await call.wait()
        try await call.waitForCleanup()
        try await session.close()
      }

      // 5) Live UDP server + client
      do {
        let udpServer = try A11UdpServer(registry: reg)
        defer { try? udpServer.stop() }
        let udpClient = try A11WireStream.udp(host: "127.0.0.1", port: udpServer.port)
        let clientMap = try A11NodeMap()
        let session = try A11Session(nodeMap: clientMap, registry: nil)
        try await session.addStream(udpClient, accept: false)
        let call = try reg.makeAction(
          name: "echo", nodeMap: clientMap, stream: udpClient, session: session
        )
        let input = try call.input("in")
        try await input.put(bytes: Data("udp".utf8), mimetype: "text/plain", final: true)
        try await call.call()
        let disp = try await call.waitForDispatch()
        XCTAssertTrue(disp.isOK)
        var got: [String] = []
        for try await chunk in try call.output("out").chunks() {
          got.append(chunk.text)
        }
        XCTAssertEqual(got, ["udp"])
        try await call.wait()
        try await call.waitForCleanup()
        try await session.close()
      }

      // 6) Live WebRTC server + client over in-process SignallingService
      do {
        let sig = try A11SignallingService()
        let rtcServer = try A11WebRtcServer(identity: "srv", signalling: sig, registry: reg)
        defer { try? rtcServer.stop() }
        let rtcClient = try A11WireStream.webrtc(
          identity: "cli", peerIdentity: "srv", signalling: sig
        )
        let clientMap = try A11NodeMap()
        let session = try A11Session(nodeMap: clientMap, registry: nil)
        try await session.addStream(rtcClient, accept: false)
        let call = try reg.makeAction(
          name: "echo", nodeMap: clientMap, stream: rtcClient, session: session
        )
        let input = try call.input("in")
        try await input.put(bytes: Data("rtc".utf8), mimetype: "text/plain", final: true)
        try await call.call()
        let disp = try await call.waitForDispatch()
        XCTAssertTrue(disp.isOK)
        var got: [String] = []
        for try await chunk in try call.output("out").chunks() {
          got.append(chunk.text)
        }
        XCTAssertEqual(got, ["rtc"])
        try await call.wait()
        try await call.waitForCleanup()
        try await session.close()
      }

      // 7) Observability + A11ObsSpan, Audio device list, and Flow service + runtime
      try A11Obs.configure(serviceName: "a11-swift-test", exporter: .inMemory)
      XCTAssertTrue(A11Obs.isConfigured)
      A11Obs.clearRecordedSpans()
      do {
        let root = try A11ObsSpan.startRoot(name: "swift-root", kind: .server)
        XCTAssertTrue(root.isRecording)
        XCTAssertEqual(root.traceId.count, 32)
        XCTAssertEqual(root.spanId.count, 16)
        root.setAttribute("component", value: "swift")
        root.setAttribute("items", value: Int64(42))
        root.addEvent("started")

        let child = try A11ObsSpan.startChild(name: "swift-child", kind: .internal, parent: root)
        XCTAssertEqual(child.traceId, root.traceId)
        XCTAssertEqual(child.spanId.count, 16)
        XCTAssertNotEqual(child.spanId, root.spanId)
        child.setStatus(.ok)
        child.end()

        root.setStatus(.ok)
        root.end()
      }
      XCTAssertGreaterThanOrEqual(A11Obs.recordedSpanCount, 2)
      A11Obs.shutdown()

      let devices = try A11Audio.listInputDevices()
      XCTAssertGreaterThanOrEqual(devices.count, 0)

      let flowResp = try A11Flow.serviceRequest(
        json: #"{"method":"check","source":"flow main {}\n"}"#
      )
      XCTAssertTrue(flowResp.contains(#""ok":true"#))

      let exitCode = try await A11Flow.run(
        source: "flow {}\n",
        registry: reg
      )
      XCTAssertEqual(exitCode, 0)
    }

    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testLifecycleRedisClientAndWebRendererRegistration() async throws {
    let before = try A11Runtime.handleCounters().total
    do {
      let roots = try A11AppRoots.defaultRoots(appSubdirectory: "a11-test-\(UUID().uuidString)")
      defer {
        try? FileManager.default.removeItem(at: roots.durableDirectory)
        try? FileManager.default.removeItem(at: roots.cacheDirectory)
        try? FileManager.default.removeItem(at: roots.temporaryDirectory)
      }
      let cacheVals = try roots.cacheDirectory.resourceValues(forKeys: [.isExcludedFromBackupKey])
      let tmpVals = try roots.temporaryDirectory.resourceValues(forKeys: [.isExcludedFromBackupKey])
      XCTAssertEqual(cacheVals.isExcludedFromBackup, true)
      XCTAssertEqual(tmpVals.isExcludedFromBackup, true)

      let lifecycle = A11Lifecycle(watchdogSeconds: 0)
      lifecycle.start()
      lifecycle.stop()

      // Verify A11RedisClient error path cleans up with zero leaked handles.
      XCTAssertThrowsError(try A11RedisClient.connect(url: "not-a-valid-redis-url"))

      #if canImport(WebKit)
      await MainActor.run {
        A11WebRenderer.install()
      }
      defer {
        Task { @MainActor in
          A11WebRenderer.uninstall()
        }
      }
      // Non-HTTP schemes are rejected before invoking WKWebView.
      XCTAssertThrowsError(
        try A11WebRender.render(url: "file:///etc/hosts", timeoutMillis: 1000)
      )
      await MainActor.run {
        A11WebRenderer.uninstall()
      }
      #endif
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testPromiseUnitAndFutureUnitSyncAndAsync() async throws {
    let before = try A11Runtime.handleCounters().total
    do {
      // 1) Sync tryGet: pending -> ok, plus ready value() fast path.
      let p1 = try A11PromiseUnit()
      let f1 = try p1.future()
      XCTAssertTrue(f1.isValid)
      XCTAssertFalse(f1.isReady)
      XCTAssertNil(f1.tryGet())
      try p1.setOK()
      XCTAssertTrue(f1.isReady)
      XCTAssertEqual(f1.tryGet(), .ok)
      try await f1.value()

      // 2) Sync tryGet: pending -> error status, plus throwing value().
      let p2 = try A11PromiseUnit()
      let f2 = try p2.future()
      XCTAssertNil(f2.tryGet())
      try p2.setStatus(A11Status(code: .permissionDenied, message: "denied"))
      let errSt = try XCTUnwrap(f2.tryGet())
      XCTAssertEqual(errSt.code, .permissionDenied)
      XCTAssertEqual(errSt.message, "denied")
      do {
        try await f2.value()
        XCTFail("Expected f2.value() to throw")
      } catch let st as A11Status {
        XCTAssertEqual(st.code, .permissionDenied)
      }

      // 3) Pending async value() woken by promise settlement.
      let p3 = try A11PromiseUnit()
      let f3 = try p3.future()
      let waiter = Task {
        try await f3.value()
      }
      try await Task.sleep(nanoseconds: 5_000_000)
      try p3.setOK()
      try await waiter.value
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }

  func testAbi22WireStreamCallbacksTcpHandlerAndServiceSessionHooks() async throws {
    let before = try A11Runtime.handleCounters().total
    do {
      // 1) A11WireStream.createInProcessPair + start / accept / send / drainOutgoing / onMessage / onDone
      do {
        let (client, server) = try A11WireStream.createInProcessPair()
        let serverFragments = LockedList<Int>()
        let serverDone = try A11Notification()
        let clientDone = try A11Notification()
        let serverEof = try A11Notification()

        try await server.accept(
          onMessage: { [weak server] msg in
            if let msg {
              serverFragments.append(msg.fragmentCount)
            } else {
              serverEof.notify()
              try server?.halfClose()
            }
          },
          onDone: {
            serverDone.notify()
          }
        )
        try await client.start(
          onMessage: { _ in },
          onDone: {
            clientDone.notify()
          }
        )

        let chunk = try A11Chunk(text: "hello-wire", mimetype: "text/plain")
        let msg = try A11WireMessage()
        try msg.addNodeFragment(nodeId: "n1", chunk: chunk, seq: 0, continued: false)
        XCTAssertEqual(msg.fragmentCount, 1)
        try client.send(msg)
        try client.halfClose()
        try await client.drainOutgoing()

        try await serverEof.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        try await serverDone.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        try await clientDone.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        XCTAssertEqual(serverFragments.snapshot, [1])
      }

      // 2) A11TcpWireServer with custom onStream handler
      do {
        let acceptedCount = LockedList<Int>()
        let retainedStreams = LockedList<A11WireStream>()
        let serverStreamDone = try A11Notification()
        let tcpServer = try A11TcpWireServer(onStream: { stream in
          acceptedCount.append(1)
          retainedStreams.append(stream)
          try await stream.accept(
            onMessage: { [weak stream] msg in
              if let msg {
                try stream?.send(msg)
              } else {
                try stream?.halfClose()
              }
            },
            onDone: {
              serverStreamDone.notify()
            }
          )
        })
        defer { try? tcpServer.stop() }

        let echoedFragments = LockedList<Int>()
        let clientDone = try A11Notification()
        let client = try A11WireStream.tcp(host: "127.0.0.1", port: tcpServer.port)
        try await client.start(
          onMessage: { msg in
            if let msg {
              echoedFragments.append(msg.fragmentCount)
            }
          },
          onDone: {
            clientDone.notify()
          }
        )
        let chunk = try A11Chunk(text: "tcp-custom", mimetype: "text/plain")
        let msg = try A11WireMessage()
        try msg.addNodeFragment(nodeId: "echo-node", chunk: chunk, seq: 0, continued: false)
        try client.send(msg)
        try client.halfClose()
        try await client.drainOutgoing()

        try await clientDone.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        try await serverStreamDone.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        XCTAssertEqual(acceptedCount.snapshot, [1])
        XCTAssertEqual(echoedFragments.snapshot, [1])
      }

      // 3) A11Session with onStreamMessage (calling dispatchWireMessage) & onStreamDone
      do {
        let reg = try A11ActionRegistry()
        let schema = A11ActionSchema(
          name: "echo22",
          description: "ABI 2.2 echo",
          inputs: [A11PortSpec(name: "in", type: "text/plain", required: true)],
          outputs: [A11PortSpec(name: "out", type: "text/plain", required: true)]
        )
        try reg.register(schema: schema) { action in
          let input = try action.input("in")
          let output = try action.output("out")
          for try await c in input.chunks() {
            try await output.put(c)
          }
          try await output.finalize(wait: true, closeWriter: true)
        }

        let observedMsgs = LockedList<Int>()
        let sessionStreamDone = try A11Notification()
        let serverMap = try A11NodeMap()
        let serverSession = try A11Session(
          nodeMap: serverMap,
          registry: reg,
          onStreamMessage: { session, stream, msg in
            if let msg {
              observedMsgs.append(msg.actionCount + msg.fragmentCount)
              try await session.dispatchWireMessage(msg, stream: stream)
            } else {
              try session.halfClose()
            }
          },
          onStreamDone: { _, _ in
            sessionStreamDone.notify()
          }
        )

        let (cStream, sStream) = try A11WireStream.createInProcessPair()
        let clientMap = try A11NodeMap()
        let clientSession = try A11Session(nodeMap: clientMap, registry: nil)
        try await serverSession.addStream(sStream, accept: true)
        try await clientSession.addStream(cStream, accept: false)

        let call = try reg.makeAction(
          name: "echo22", nodeMap: clientMap, stream: cStream, session: clientSession
        )
        try await call.input("in").put(bytes: Data("sess-cb".utf8), mimetype: "text/plain", final: true)
        try await call.call()
        let disp = try await call.waitForDispatch()
        XCTAssertTrue(disp.isOK)
        var got: [String] = []
        for try await c in try call.output("out").chunks() {
          got.append(c.text)
        }
        XCTAssertEqual(got, ["sess-cb"])
        try await call.wait()
        try await call.waitForCleanup()
        try await clientSession.close()
        try await serverSession.done()
        try await sessionStreamDone.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        XCTAssertFalse(observedMsgs.snapshot.isEmpty)
      }

      // 4) A11Service with custom onConnection, onStreamMessage, onStreamDone
      do {
        let reg = try A11ActionRegistry()
        let schema = A11ActionSchema(
          name: "ping22",
          description: "ABI 2.2 ping",
          inputs: [A11PortSpec(name: "in", type: "text/plain", required: true)],
          outputs: [A11PortSpec(name: "out", type: "text/plain", required: true)]
        )
        try reg.register(schema: schema) { action in
          let input = try action.input("in")
          let output = try action.output("out")
          for try await c in input.chunks() {
            try await output.put(c)
          }
          try await output.finalize(wait: true, closeWriter: true)
        }

        let connIds = LockedList<String>()
        let svcDone = try A11Notification()
        let svc = try A11Service(
          registry: reg,
          autoHalfCloseOnPeerClose: true,
          onConnection: { session, _ in
            connIds.append(session.id)
          },
          onStreamMessage: { session, stream, msg in
            if let msg {
              try await session.dispatchWireMessage(msg, stream: stream)
            } else {
              try session.halfClose()
            }
          },
          onStreamDone: { _, _ in
            svcDone.notify()
          }
        )

        let tcpServer = try A11TcpServer(service: svc)
        defer { try? tcpServer.stop() }

        let clientStream = try A11WireStream.tcp(host: "127.0.0.1", port: tcpServer.port)
        let clientMap = try A11NodeMap()
        let clientSession = try A11Session(nodeMap: clientMap, registry: nil)
        try await clientSession.addStream(clientStream, accept: false)
        let call = try reg.makeAction(
          name: "ping22", nodeMap: clientMap, stream: clientStream, session: clientSession
        )
        try await call.input("in").put(bytes: Data("svc-cb".utf8), mimetype: "text/plain", final: true)
        try await call.call()
        let disp = try await call.waitForDispatch()
        XCTAssertTrue(disp.isOK)
        var got: [String] = []
        for try await c in try call.output("out").chunks() {
          got.append(c.text)
        }
        XCTAssertEqual(got, ["svc-cb"])
        try await call.wait()
        try await call.waitForCleanup()
        try await clientSession.close()
        try await svcDone.wait(deadlineNanos: unixNanosFromNow(5_000_000_000))
        XCTAssertEqual(connIds.snapshot.count, 1)
        XCTAssertFalse(connIds.snapshot[0].isEmpty)
      }
    }
    XCTAssertEqual(try A11Runtime.handleCounters().total, before)
  }
}
