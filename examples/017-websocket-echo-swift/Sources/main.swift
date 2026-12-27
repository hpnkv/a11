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

let port: UInt16 = CommandLine.arguments.dropFirst().first.flatMap(UInt16.init) ?? 0

let registry = try A11ActionRegistry()
let schema = A11ActionSchema(
  name: "echo",
  description: "Echoes text chunks back to the caller",
  inputs: [A11PortSpec(name: "message", type: "str", required: true)],
  outputs: [A11PortSpec(name: "reply", type: "str", required: true)]
)

try registry.register(schema: schema) { action in
  let input = try action.input("message")
  let output = try action.output("reply")
  for try await chunk in input.chunks() {
    try await output.put(A11Chunk(text: "Echo: \(chunk.text)"))
  }
  try await output.finalize(wait: true, closeWriter: true)
}

do {
  let server = try A11WebSocketServer(port: port, registry: registry)
  defer { try? server.stop() }

  let stream = try A11WireStream.websocket(url: "ws://127.0.0.1:\(server.port)/a11")
  let nodeMap = try A11NodeMap()
  let session = try A11Session(nodeMap: nodeMap, registry: nil)
  try await session.addStream(stream, accept: false)

  let action = try registry.makeAction(
    name: "echo",
    nodeMap: nodeMap,
    stream: stream,
    session: session
  )
  let input = try action.input("message")
  try await input.put(A11Chunk(text: "hello from Swift"))
  try await input.put(A11Chunk(text: "streaming chunk"), final: true)

  try await action.call()
  let dispatch = try await action.waitForDispatch()
  guard dispatch.isOK else {
    throw dispatch
  }

  let output = try action.output("reply")
  for try await chunk in output.chunks() {
    print(chunk.text)
  }

  try await action.wait()
  try await action.waitForCleanup()
  try await session.close()
}

let flowSource = """
  flow {
    first = run echo(message: "hello from Flow")
    string reply = take first.reply
    run echo(message: reply)
  }
  """

let checkRequestData = try JSONSerialization.data(
  withJSONObject: ["method": "check", "source": flowSource]
)
let checkResponse = try A11Flow.serviceRequest(
  json: String(decoding: checkRequestData, as: UTF8.self)
)
print("Flow check: \(checkResponse)")

let exitCode = try await A11Flow.run(
  source: flowSource,
  name: "echo.flow",
  registry: registry
)
print("Flow exit code: \(exitCode)")
