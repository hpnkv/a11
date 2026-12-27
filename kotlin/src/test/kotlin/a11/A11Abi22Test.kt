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

import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertTrue
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.async
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout

class A11Abi22Test {
    private suspend fun awaitZeroLeaks(before: Long) {
        for (i in 0 until 100) {
            if (A11Runtime.liveHandleCount() == before) return
            delay(10)
        }
        assertEquals(before, A11Runtime.liveHandleCount(), "native handles leaked")
    }

    @Test
    fun abiVersionAtLeast22() {
        val info = A11AbiInfo.current()
        assertEquals(2, info.abiMajor)
        assertTrue(info.abiMinor >= 2, "expected ABI minor >= 2, got ${info.abiMinor}")
    }

    @Test
    fun wireStreamStartAcceptSendDrainAndCallbacks() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        val (client, server) = WireStream.inProcessPair()
        val serverMsgFragments = AtomicInteger(0)
        val serverMsgHeaders = AtomicInteger(0)
        val serverEof = CompletableDeferred<Unit>()
        val serverDone = CompletableDeferred<Unit>()
        val clientReplies = AtomicInteger(0)
        val clientEof = CompletableDeferred<Unit>()
        val clientDone = CompletableDeferred<Unit>()

        client.use { c ->
            server.use { s ->
                val serverJob = async {
                    s.accept(
                        onMessage = { msg ->
                            if (msg != null) {
                                serverMsgFragments.addAndGet(msg.fragmentCount.toInt())
                                serverMsgHeaders.addAndGet(msg.headerCount.toInt())
                                WireMessage.empty().use { reply ->
                                    reply.setHeader("kind", "pong")
                                    Chunk.text("world").use { ch ->
                                        reply.addNodeFragment("reply-node", ch, seq = 0)
                                    }
                                    s.send(reply)
                                }
                            } else {
                                serverEof.complete(Unit)
                                s.halfClose()
                            }
                        },
                        onDone = { serverDone.complete(Unit) },
                    )
                }

                val clientJob = async {
                    c.start(
                        onMessage = { msg ->
                            if (msg != null) {
                                clientReplies.addAndGet(msg.fragmentCount.toInt())
                            } else {
                                clientEof.complete(Unit)
                            }
                        },
                        onDone = { clientDone.complete(Unit) },
                    )
                }

                withTimeout(5_000L) {
                    serverJob.await()
                    clientJob.await()
                }

                WireMessage.empty().use { req ->
                    req.setHeader("kind", "ping")
                    Chunk.text("hello").use { ch ->
                        req.addNodeFragment("req-node", ch, seq = 0, continued = false)
                    }
                    assertEquals(1L, req.headerCount)
                    assertEquals(1L, req.fragmentCount)
                    c.send(req)
                }
                c.halfClose()
                c.drainOutgoingAsync().get(5, TimeUnit.SECONDS)

                withTimeout(5_000L) {
                    serverEof.await()
                    serverDone.await()
                    clientEof.await()
                    clientDone.await()
                }
            }
        }

        assertEquals(1, serverMsgFragments.get())
        assertEquals(1, serverMsgHeaders.get())
        assertEquals(1, clientReplies.get())
        awaitZeroLeaks(before)
    }

    @Test
    fun tcpWireServerCustomOnStreamHandler() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        val serverStreamSeen = CompletableDeferred<String>()
        val serverReceived = AtomicInteger(0)
        val serverDone = CompletableDeferred<Unit>()
        val clientReplies = AtomicInteger(0)
        val clientDone = CompletableDeferred<Unit>()

        TcpWireServer.createWithHandler(host = "127.0.0.1", port = 0) { stream ->
                serverStreamSeen.complete(stream.id)
                stream.accept(
                    onMessage = { msg ->
                        if (msg != null) {
                            serverReceived.addAndGet(msg.fragmentCount.toInt())
                            WireMessage.empty().use { reply ->
                                Chunk.text("tcp-ack").use { ch ->
                                    reply.addNodeFragment("ack", ch, seq = 0)
                                }
                                stream.send(reply)
                            }
                        } else {
                            stream.halfClose()
                        }
                    },
                    onDone = { serverDone.complete(Unit) },
                )
                serverDone.await()
            }
            .use { server ->
                assertTrue(server.port > 0)
                WireStream.connectTcp("127.0.0.1", server.port).use { client ->
                    client.start(
                        onMessage = { msg ->
                            if (msg != null) {
                                clientReplies.addAndGet(msg.fragmentCount.toInt())
                            }
                        },
                        onDone = { clientDone.complete(Unit) },
                    )

                    WireMessage.empty().use { req ->
                        Chunk.text("tcp-hello").use { ch -> req.addNodeFragment("n1", ch, seq = 0) }
                        client.send(req)
                    }
                    client.halfClose()
                    client.drainOutgoing()

                    withTimeout(10_000L) {
                        assertTrue(serverStreamSeen.await().isNotEmpty())
                        serverDone.await()
                        clientDone.await()
                    }
                }
            }

        assertEquals(1, serverReceived.get())
        assertEquals(1, clientReplies.get())
        awaitZeroLeaks(before)
    }

    @Test
    fun serviceCustomOnConnectionCallback() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        val connectedSessionId = CompletableDeferred<String>()
        val connectedStreamId = CompletableDeferred<String>()
        val msgCount = AtomicInteger(0)
        val doneSeen = CompletableDeferred<Unit>()

        ActionRegistry().use { registry ->
            NodeMap().use { sharedNodes ->
                Service.createWithCallbacks(
                        registry = registry,
                        sharedNodeMap = sharedNodes,
                        onConnection = { session, stream ->
                            connectedSessionId.complete(session.id)
                            connectedStreamId.complete(stream.id)
                        },
                        onStreamMessage = { session, stream, msg ->
                            if (msg != null) {
                                msgCount.incrementAndGet()
                                session.dispatchWireMessage(stream, msg)
                            } else {
                                session.halfClose()
                            }
                        },
                        onStreamDone = { _, _ -> doneSeen.complete(Unit) },
                    )
                    .use { service ->
                        val (client, server) = WireStream.inProcessPair()
                        client.use { c ->
                            server.use { s ->
                                val serveJob = async { service.serve(s, accept = true) }
                                c.start()
                                withTimeout(5_000L) {
                                    assertTrue(connectedSessionId.await().isNotEmpty())
                                    assertTrue(connectedStreamId.await().isNotEmpty())
                                }

                                WireMessage.empty().use { wm ->
                                    Chunk.text("via-service").use { ch ->
                                        wm.addNodeFragment("svc-node", ch, seq = 0)
                                    }
                                    c.send(wm)
                                }
                                c.halfClose()
                                c.drainOutgoing()

                                withTimeout(5_000L) {
                                    doneSeen.await()
                                    serveJob.await()
                                }

                                sharedNodes.get("svc-node").use { node ->
                                    when (
                                        val item = node.nextChunk(timeoutNanos = 2_000_000_000L)
                                    ) {
                                        is ReadResult.Item ->
                                            item.value.use { ch ->
                                                assertEquals("via-service", ch.utf8Text())
                                            }
                                        ReadResult.End ->
                                            throw AssertionError("expected chunk on svc-node")
                                    }
                                }
                            }
                        }
                    }
            }
        }

        assertEquals(1, msgCount.get())
        awaitZeroLeaks(before)
    }

    @Test
    fun sessionCallbacksInterceptAndDispatchWireMessage() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        val interceptedMessages = AtomicInteger(0)
        val eofSeen = CompletableDeferred<Unit>()
        val doneSeen = CompletableDeferred<Unit>()

        NodeMap().use { serverNodes ->
            ActionRegistry().use { registry ->
                Session.createWithCallbacks(
                        nodeMap = serverNodes,
                        registry = registry,
                        onStreamMessage = { session, stream, msg ->
                            if (msg != null) {
                                interceptedMessages.incrementAndGet()
                                session.dispatchWireMessage(stream, msg)
                            } else {
                                eofSeen.complete(Unit)
                                stream.halfClose()
                            }
                        },
                        onStreamDone = { _, _ -> doneSeen.complete(Unit) },
                    )
                    .use { serverSession ->
                        assertTrue(serverSession.id.isNotEmpty())
                        val (client, server) = WireStream.inProcessPair()
                        client.use { c ->
                            server.use { s ->
                                val addJob = async { serverSession.addStream(s, accept = true) }
                                val clientJob = async { c.start() }
                                withTimeout(5_000L) {
                                    addJob.await()
                                    clientJob.await()
                                }

                                WireMessage.empty().use { wm ->
                                    Chunk.text("dispatched-payload").use { ch ->
                                        wm.addNodeFragment("inbox", ch, seq = 0)
                                    }
                                    c.send(wm)
                                }
                                c.halfClose()
                                c.drainOutgoing()

                                withTimeout(5_000L) {
                                    eofSeen.await()
                                    doneSeen.await()
                                }
                                serverSession.closeSession()

                                serverNodes.get("inbox").use { node ->
                                    when (
                                        val item = node.nextChunk(timeoutNanos = 2_000_000_000L)
                                    ) {
                                        is ReadResult.Item ->
                                            item.value.use { ch ->
                                                assertEquals("dispatched-payload", ch.utf8Text())
                                            }
                                        ReadResult.End ->
                                            throw AssertionError("expected chunk on inbox node")
                                    }
                                }
                            }
                        }
                    }
            }
        }

        assertEquals(1, interceptedMessages.get())
        awaitZeroLeaks(before)
    }
}
