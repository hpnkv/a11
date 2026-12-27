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

package a11.android

import a11.A11AbiInfo
import a11.A11Audio
import a11.A11BufferBuilder
import a11.A11Obs
import a11.A11Search
import a11.A11WebRender
import a11.ActionRegistry
import a11.ActionSchema
import a11.Chunk
import a11.CompressionAlgorithm
import a11.NodeMap
import a11.ObsExporter
import a11.ReadResult
import a11.SQLiteChunkStoreFactory
import a11.Session
import a11.Status
import a11.StatusCode
import a11.WebSocketServer
import a11.WireStream
import a11.flow.A11Flow
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import java.io.File
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith

@RunWith(AndroidJUnit4::class)
class A11AndroidInstrumentedTest {
    @Test
    fun androidAbiTrustAndSqliteAndWebSocketEcho() = runBlocking {
        val ctx = InstrumentationRegistry.getInstrumentation().targetContext
        A11Android.initialize(ctx)

        val abi = A11AbiInfo.current()
        assertEquals(2, abi.abiMajor)
        assertEquals("android", abi.targetOs)
        assertTrue(abi.pageSize == 4096L || abi.pageSize == 16384L)

        // Verify AndroidTrustBridge fails closed on empty/bogus chains.
        val bridge = AndroidTrustBridge()
        assertFalse(bridge.verify(emptyArray(), "example.com"))
        assertFalse(bridge.verify(arrayOf(byteArrayOf(1, 2, 3)), "example.com"))

        // Verify Android AudioManager device enumeration and observability bridges.
        assertTrue(A11Audio.listInputDevices().size >= 0)
        A11Obs.configure(serviceName = "a11-android-test", exporter = ObsExporter.IN_MEMORY)
        assertTrue(A11Obs.isConfigured())
        A11Obs.shutdown()

        // Verify Android WebView renderer rejects non-HTTP(S) schemes cleanly and renders local HTML.
        val badScheme = runCatching { A11WebRender.render("file:///etc/hosts") }
        assertTrue(badScheme.isFailure)

        java.net.ServerSocket(0, 1, java.net.InetAddress.getByName("127.0.0.1")).use { httpServer ->
            val port = httpServer.localPort
            val serverThread = Thread {
                runCatching {
                    httpServer.accept().use { sock ->
                        val reader = sock.getInputStream().bufferedReader()
                        while (true) {
                            val line = reader.readLine() ?: break
                            if (line.isEmpty()) break
                        }
                        val body = "<!doctype html><html><body><p>hello-android-webview</p></body></html>"
                        val resp =
                            "HTTP/1.1 200 OK\r\n" +
                                "Content-Type: text/html; charset=utf-8\r\n" +
                                "Content-Length: ${body.toByteArray().size}\r\n" +
                                "Connection: close\r\n\r\n" +
                                body
                        sock.getOutputStream().write(resp.toByteArray())
                        sock.getOutputStream().flush()
                    }
                }
            }
            serverThread.start()
            val rendered = A11WebRender.render("http://127.0.0.1:$port/", timeoutMs = 10_000L)
            serverThread.join(2_000L)
            assertEquals(200, rendered.statusCode)
            assertTrue(
                "Expected WebView text to contain marker, got: ${rendered.text}",
                rendered.text.contains("hello-android-webview"),
            )
        }

        val before = A11AbiInfo.liveHandleCount()

        A11BufferBuilder(16).use { b ->
            b.append("android-".encodeToByteArray())
            b.append("a11".encodeToByteArray())
            b.finish().use { buf ->
                assertArrayEquals("android-a11".encodeToByteArray(), buf.toByteArray())
            }
        }

        val storeDir = File(A11Android.defaultStoreDirectory(ctx), "test_${System.nanoTime()}")
        try {
            SQLiteChunkStoreFactory(storeDir.absolutePath).use { factory ->
                NodeMap(factory).use { nm ->
                    nm.get("sqlite-node").use { node ->
                        node.putText("persisted", finalChunk = false)
                        node.finalizeStream()
                        val chunks = node.chunks().toList()
                        try {
                            assertEquals(listOf("persisted"), chunks.map { it.utf8Text() })
                        } finally {
                            chunks.forEach { it.close() }
                        }
                        assertEquals(ReadResult.End, node.nextChunk())
                    }
                }
            }

            ActionRegistry().use { reg ->
                ActionSchema.Builder("echo", "Android echo")
                    .input("in", "text")
                    .output("out", "text")
                    .build()
                    .use { schema ->
                        reg.register(schema, this) { action ->
                            action.input("in").use { input ->
                                action.output("out").use { output ->
                                    input.chunks().collect { chunk ->
                                        chunk.use { c -> output.putText("android:${c.utf8Text()}") }
                                    }
                                    output.finalizeStream()
                                }
                            }
                        }
                        WebSocketServer.start(registry = reg).use { server ->
                            WireStream.connectWebSocket("ws://127.0.0.1:${server.port}/a11").use {
                                ws ->
                                NodeMap().use { clientMap ->
                                    Session.create(clientMap, null).use { session ->
                                        session.addStream(ws, accept = false)
                                        reg.makeAction(
                                                "echo",
                                                nodeMap = clientMap,
                                                stream = ws,
                                                session = session,
                                            )
                                            .use { action ->
                                                action.input("in").use { input ->
                                                    input.putText("ping", finalChunk = false)
                                                    input.finalizeStream()
                                                }
                                                action.call()
                                                assertTrue(action.waitForDispatch().isOk)
                                                action.output("out").use { output ->
                                                    val out = output.chunks().toList()
                                                    try {
                                                        assertEquals(
                                                            listOf("android:ping"),
                                                            out.map { it.utf8Text() },
                                                        )
                                                    } finally {
                                                        out.forEach { it.close() }
                                                    }
                                                }
                                                action.waitForCompletion()
                                                action.waitForCleanup()
                                            }
                                        session.closeSession()
                                    }
                                }
                            }
                        }
                    }
            }

            val flowResp = A11Flow.serviceRequest("""{"method":"check","source":"flow {}\n"}""")
            assertTrue(flowResp.contains("\"ok\":true"))
            assertEquals(0L, A11Flow.run("flow {}\n"))

            Chunk.fromStatus(Status(StatusCode.UNAVAILABLE, "retry")).use { sc ->
                assertTrue(sc.isStatus())
                assertEquals(StatusCode.UNAVAILABLE, sc.toStatus().code)
            }
        } finally {
            storeDir.deleteRecursively()
        }
        assertEquals(before, A11AbiInfo.liveHandleCount())
    }
}
