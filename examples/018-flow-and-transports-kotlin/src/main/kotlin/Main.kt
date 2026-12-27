/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import a11.A11Obs
import a11.ActionRegistry
import a11.ActionSchema
import a11.HttpSseServer
import a11.NodeMap
import a11.ObsExporter
import a11.SQLiteChunkStoreFactory
import a11.Session
import a11.SignallingService
import a11.WebRtcServer
import a11.WireStream
import a11.flow.A11Flow
import java.nio.file.Files
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.runBlocking

private suspend fun callEcho(
    registry: ActionRegistry,
    stream: WireStream,
    message: String,
): List<String> =
    NodeMap().use { nodeMap ->
        Session.create(nodeMap, null).use { session ->
            session.addStream(stream, accept = false)
            val replies =
                registry
                    .makeAction("echo", nodeMap = nodeMap, stream = stream, session = session)
                    .use { call ->
                        call.input("message").use { input ->
                            input.putText(message, finalChunk = false)
                            input.finalizeStream()
                        }
                        call.call()
                        check(call.waitForDispatch().isOk) { "echo dispatch failed" }
                        val collected =
                            call.output("reply").use { output ->
                                val chunks = output.chunks().toList()
                                try {
                                    chunks.map { it.utf8Text() }
                                } finally {
                                    chunks.forEach { it.close() }
                                }
                            }
                        call.waitForCompletion()
                        call.waitForCleanup()
                        collected
                    }
            session.closeSession()
            replies
        }
    }

fun main() = runBlocking {
    A11Obs.configure(
        serviceName = "a11-flow-and-transports-kotlin",
        exporter = ObsExporter.IN_MEMORY,
    )
    val sqliteDir = Files.createTempDirectory("a11-kotlin-sqlite-")
    try {
        SQLiteChunkStoreFactory(sqliteDir.toString()).use { factory ->
            NodeMap(factory).use { store ->
                store.get("notes").use { node ->
                    node.putText("persisted chunk 1", finalChunk = false)
                    node.putText("persisted chunk 2", finalChunk = false)
                    node.finalizeStream(wait = true, closeWriter = true)
                }
            }
        }
        SQLiteChunkStoreFactory(sqliteDir.toString()).use { factory ->
            NodeMap(factory).use { reopened ->
                reopened.get("notes").use { node ->
                    val chunks = node.chunks().toList()
                    try {
                        println("SQLite chunks: ${chunks.map { it.utf8Text() }}")
                    } finally {
                        chunks.forEach { it.close() }
                    }
                }
            }
        }

        ActionRegistry().use { registry ->
            ActionSchema.Builder("echo", "Echoes text chunks back to the caller")
                .input("message", "str")
                .output("reply", "str")
                .build()
                .use { schema ->
                    registry.register(schema, this) { action ->
                        action.input("message").use { input ->
                            action.output("reply").use { output ->
                                input.chunks().collect { chunk ->
                                    chunk.use { c -> output.putText("Echo: ${c.utf8Text()}") }
                                }
                                output.finalizeStream(wait = true, closeWriter = true)
                            }
                        }
                    }

                    HttpSseServer.start(registry = registry).use { server ->
                        WireStream.connectHttpSse("http://127.0.0.1:${server.port}/sse").use {
                            stream ->
                            val replies = callEcho(registry, stream, "hello over HTTP/SSE")
                            println("HTTP/SSE: $replies")
                        }
                    }

                    SignallingService.create().use { signalling ->
                        WebRtcServer.start("server", signalling, registry).use { _ ->
                            WireStream.connectWebRtc("client", "server", signalling).use { stream ->
                                val replies = callEcho(registry, stream, "hello over WebRTC")
                                println("WebRTC: $replies")
                            }
                        }
                    }

                    val flowSource =
                        """
                        flow {
                          first = run echo(message: "hello from Flow")
                          string reply = take first.reply
                          run echo(message: reply)
                        }
                        """
                            .trimIndent() + "\n"
                    val escaped =
                        flowSource
                            .replace("\\", "\\\\")
                            .replace("\"", "\\\"")
                            .replace("\n", "\\n")
                    val checkResponse =
                        A11Flow.serviceRequest("""{"method":"check","source":"$escaped"}""")
                    println("Flow check: $checkResponse")
                    val exitCode =
                        A11Flow.run(flowSource, sourceName = "echo.flow", registry = registry)
                    println("Flow exit code: $exitCode")
                }
        }
        println(
            "Tracing configured=${A11Obs.isConfigured()} " +
                "recordedSpans=${A11Obs.recordedSpanCount()}"
        )
    } finally {
        A11Obs.shutdown()
        sqliteDir.toFile().deleteRecursively()
    }
}
