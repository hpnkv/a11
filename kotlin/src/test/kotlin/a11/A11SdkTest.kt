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

package a11

import a11.flow.A11Flow
import java.nio.file.Files
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertTrue
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout

class A11SdkTest {
    @Test
    fun abiInfoAndBuffers() {
        val info = A11AbiInfo.current()
        assertEquals(2, info.abiMajor)
        assertTrue(info.pageSize >= 4096L)
        assertTrue(info.targetOs.isNotEmpty())
        assertTrue(info.targetArch.isNotEmpty())

        val before = A11Runtime.liveHandleCount()
        A11BufferBuilder(16).use { builder ->
            builder.append("hello ".encodeToByteArray())
            builder.append("a11".encodeToByteArray())
            builder.finish().use { buf ->
                assertEquals(9L, buf.size)
                assertContentEquals("hello a11".encodeToByteArray(), buf.toByteArray())
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun chunkMsgpackAndStatusChunkRoundTrip() {
        val before = A11Runtime.liveHandleCount()
        Chunk.text("payload", "text/plain").use { chunk ->
            val packed = chunk.toMsgpack()
            Chunk.fromMsgpack(packed).use { decoded ->
                assertEquals("text/plain", decoded.mimetype())
                assertEquals("payload", decoded.utf8Text())
            }
        }
        val err = Status(StatusCode.PERMISSION_DENIED, "not allowed")
        Chunk.fromStatus(err).use { statusChunk ->
            assertTrue(statusChunk.isStatus())
            assertEquals(Chunk.STATUS_MIMETYPE, statusChunk.mimetype())
            val decoded = statusChunk.toStatus()
            assertEquals(StatusCode.PERMISSION_DENIED, decoded.code)
            assertEquals("not allowed", decoded.message)
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun nodeStreamingAndSqlitePersistence() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        val tempDir = Files.createTempDirectory("a11-kotlin-sqlite-")
        try {
            SQLiteChunkStoreFactory(tempDir.toString()).use { factory ->
                NodeMap(factory).use { map ->
                    map.get("n1").use { node ->
                        assertEquals("n1", node.id)
                        node.putText("one", finalChunk = false)
                        node.putText("two", finalChunk = false)
                        node.finalizeStream(wait = true, closeWriter = true)

                        val items = node.chunks().toList()
                        try {
                            assertEquals(listOf("one", "two"), items.map { it.utf8Text() })
                        } finally {
                            items.forEach { it.close() }
                        }
                        assertEquals(ReadResult.End, node.nextChunk())
                    }
                }
            }
        } finally {
            tempDir.toFile().deleteRecursively()
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun remoteActionEchoOverInProcessAndWebSocket() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        withTimeout(15_000L) {
            ActionRegistry().use { serverReg ->
                ActionSchema.Builder("echo", "Echoes text")
                    .input("in", "text")
                    .output("out", "text")
                    .build()
                    .use { schema ->
                        serverReg.register(schema, this) { action ->
                            action.input("in").use { input ->
                                action.output("out").use { output ->
                                    input.chunks().collect { chunk ->
                                        chunk.use { c ->
                                            output.putText(
                                                "echo:${c.utf8Text()}",
                                                finalChunk = false,
                                            )
                                        }
                                    }
                                    output.finalizeStream(wait = true, closeWriter = true)
                                }
                            }
                        }

                        // 1) In-process compressed stream pair
                        val (serverRaw, clientRaw) = WireStream.inProcessPair()
                        serverRaw.use { sRaw ->
                            clientRaw.use { cRaw ->
                                sRaw.wrapCompressing(CompressionAlgorithm.ZSTD).use { sStream ->
                                    cRaw.wrapCompressing(CompressionAlgorithm.ZSTD).use { cStream ->
                                        NodeMap().use { serverMap ->
                                            NodeMap().use { clientMap ->
                                                Session.create(serverMap, serverReg).use {
                                                    serverSession ->
                                                    Session.create(clientMap, null).use {
                                                        clientSession ->
                                                        val acceptJob =
                                                            launch(Dispatchers.Default) {
                                                                serverSession.addStream(
                                                                    sStream,
                                                                    accept = true,
                                                                )
                                                            }
                                                        clientSession.addStream(
                                                            cStream,
                                                            accept = false,
                                                        )
                                                        acceptJob.join()

                                                        serverReg
                                                            .makeAction(
                                                                "echo",
                                                                nodeMap = clientMap,
                                                                stream = cStream,
                                                                session = clientSession,
                                                            )
                                                            .use { call ->
                                                                call.input("in").use { input ->
                                                                    input.putText(
                                                                        "hello",
                                                                        finalChunk = false,
                                                                    )
                                                                    input.finalizeStream()
                                                                }
                                                                call.call()
                                                                assertTrue(
                                                                    call.waitForDispatch().isOk
                                                                )
                                                                call.output("out").use { out ->
                                                                    val res = out.chunks().toList()
                                                                    try {
                                                                        assertEquals(
                                                                            listOf("echo:hello"),
                                                                            res.map {
                                                                                it.utf8Text()
                                                                            },
                                                                        )
                                                                    } finally {
                                                                        res.forEach { it.close() }
                                                                    }
                                                                }
                                                                call.waitForCompletion()
                                                                call.waitForCleanup()
                                                            }

                                                        val closeServer =
                                                            launch(Dispatchers.Default) {
                                                                serverSession.closeSession()
                                                            }
                                                        clientSession.closeSession()
                                                        closeServer.join()
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        // 2) Live WebSocket server + client
                        WebSocketServer.start(registry = serverReg).use { wsServer ->
                            WireStream.connectWebSocket("ws://127.0.0.1:${wsServer.port}/a11")
                                .use { wsClient ->
                                    NodeMap().use { clientMap ->
                                        Session.create(clientMap, null).use { session ->
                                            session.addStream(wsClient, accept = false)
                                            serverReg
                                                .makeAction(
                                                    "echo",
                                                    nodeMap = clientMap,
                                                    stream = wsClient,
                                                    session = session,
                                                )
                                                .use { call ->
                                                    call.input("in").use { input ->
                                                        input.putText("ws", finalChunk = false)
                                                        input.finalizeStream()
                                                    }
                                                    call.call()
                                                    assertTrue(call.waitForDispatch().isOk)
                                                    call.output("out").use { out ->
                                                        val res = out.chunks().toList()
                                                        try {
                                                            assertEquals(
                                                                listOf("echo:ws"),
                                                                res.map { it.utf8Text() },
                                                            )
                                                        } finally {
                                                            res.forEach { it.close() }
                                                        }
                                                    }
                                                    call.waitForCompletion()
                                                    call.waitForCleanup()
                                                }
                                            session.closeSession()
                                        }
                                    }
                                }
                        }
                    }
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun cancellationAndFlowService() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        val sleeper = launch(Dispatchers.Default) { A11Runtime.sleepNanos(5_000_000_000L) }
        A11Runtime.sleepNanos(20_000_000L)
        sleeper.cancel(CancellationException("stop"))
        sleeper.join()
        assertTrue(sleeper.isCancelled)

        val resp = A11Flow.serviceRequest("""{"method":"check","source":"flow {}\n"}""")
        assertTrue(resp.contains("\"ok\":true"), "unexpected response: $resp")
        assertEquals(0L, A11Flow.run("flow {}\n"))

        assertFailsWith<A11Exception> { A11Flow.serviceRequest("{bad json") }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun sdkAndExpandedTransports() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        withTimeout(15_000L) {
            A11Obs.configure(serviceName = "a11-kotlin-test", exporter = ObsExporter.IN_MEMORY)
            assertTrue(A11Obs.isConfigured())
            assertTrue(A11Obs.recordedSpanCount() >= 0L)
            A11Obs.shutdown()

            val devices = A11Audio.listInputDevices()
            assertTrue(devices.size >= 0)

            val tempDir = Files.createTempDirectory("a11-kotlin-search-")
            try {
                ActionRegistry().use { reg ->
                    A11Audio.registerActions(reg)
                    A11Search.registerActions(reg, tempDir.toString())
                    assertTrue(reg.isRegistered("search_content"))

                    ActionSchema.Builder("echo", "Echoes text")
                        .input("in", "text")
                        .output("out", "text")
                        .build()
                        .use { schema ->
                            reg.register(schema, this) { action ->
                                action.input("in").use { input ->
                                    action.output("out").use { output ->
                                        input.chunks().collect { chunk ->
                                            chunk.use { c ->
                                                output.putText(
                                                    "echo:${c.utf8Text()}",
                                                    finalChunk = false,
                                                )
                                            }
                                        }
                                        output.finalizeStream(wait = true, closeWriter = true)
                                    }
                                }
                            }

                            // 1) HTTP/SSE server + client
                            HttpSseServer.start(registry = reg).use { sseServer ->
                                WireStream.connectHttpSse("http://127.0.0.1:${sseServer.port}/sse")
                                    .use { sseClient ->
                                        NodeMap().use { clientMap ->
                                            Session.create(clientMap, null).use { session ->
                                                session.addStream(sseClient, accept = false)
                                                reg.makeAction(
                                                        "echo",
                                                        nodeMap = clientMap,
                                                        stream = sseClient,
                                                        session = session,
                                                    )
                                                    .use { call ->
                                                        call.input("in").use { input ->
                                                            input.putText("sse", finalChunk = false)
                                                            input.finalizeStream()
                                                        }
                                                        call.call()
                                                        assertTrue(call.waitForDispatch().isOk)
                                                        call.output("out").use { out ->
                                                            val res = out.chunks().toList()
                                                            try {
                                                                assertEquals(
                                                                    listOf("echo:sse"),
                                                                    res.map { it.utf8Text() },
                                                                )
                                                            } finally {
                                                                res.forEach { it.close() }
                                                            }
                                                        }
                                                        call.waitForCompletion()
                                                        call.waitForCleanup()
                                                    }
                                                session.closeSession()
                                            }
                                        }
                                    }
                            }

                            // 2) WebRTC server + client over in-process SignallingService
                            SignallingService.create().use { sig ->
                                WebRtcServer.start("srv", sig, reg).use { _ ->
                                    WireStream.connectWebRtc("cli", "srv", sig).use { rtcClient ->
                                        NodeMap().use { clientMap ->
                                            Session.create(clientMap, null).use { session ->
                                                session.addStream(rtcClient, accept = false)
                                                reg.makeAction(
                                                        "echo",
                                                        nodeMap = clientMap,
                                                        stream = rtcClient,
                                                        session = session,
                                                    )
                                                    .use { call ->
                                                        call.input("in").use { input ->
                                                            input.putText("rtc", finalChunk = false)
                                                            input.finalizeStream()
                                                        }
                                                        call.call()
                                                        assertTrue(call.waitForDispatch().isOk)
                                                        call.output("out").use { out ->
                                                            val res = out.chunks().toList()
                                                            try {
                                                                assertEquals(
                                                                    listOf("echo:rtc"),
                                                                    res.map { it.utf8Text() },
                                                                )
                                                            } finally {
                                                                res.forEach { it.close() }
                                                            }
                                                        }
                                                        call.waitForCompletion()
                                                        call.waitForCleanup()
                                                    }
                                                session.closeSession()
                                            }
                                        }
                                    }
                                }
                            }
                        }
                }
            } finally {
                tempDir.toFile().deleteRecursively()
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }
}
