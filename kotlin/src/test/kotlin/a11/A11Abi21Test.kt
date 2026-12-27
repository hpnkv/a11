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
import java.net.InetAddress
import java.net.ServerSocket
import java.nio.ByteBuffer
import java.util.concurrent.Executors
import java.util.concurrent.Future
import java.util.concurrent.atomic.AtomicInteger
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotEquals
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout

class A11Abi21Test {
    @Test
    fun abiMinorVersionAndRuntime() {
        val info = A11AbiInfo.current()
        assertEquals(2, info.abiMajor)
        assertTrue(info.abiMinor >= 1, "expected ABI >= 2.1, got ${info.abiMajor}.${info.abiMinor}")
        assertFalse(A11Runtime.onFiber())
    }

    @Test
    fun zeroCopyBufferBuilderSliceAndCopyTo() {
        val before = A11Runtime.liveHandleCount()
        val payload = ByteArray(16 * 1024) { i -> (i and 0xFF).toByte() }
        A11BufferBuilder(16 * 1024L).use { builder ->
            var offset = 0
            while (offset < payload.size) {
                val rem = payload.size - offset
                val direct = builder.reserveDirect(rem, rem)
                assertTrue(direct.isDirect)
                val take = minOf(rem, direct.capacity())
                direct.put(payload, offset, take)
                builder.advance(take)
                offset += take
            }
            builder.finish().use { buf ->
                assertEquals(payload.size.toLong(), buf.size)
                val dst = ByteArray(1024)
                buf.copyTo(4096L, dst, 0, dst.size)
                assertContentEquals(payload.copyOfRange(4096, 5120), dst)

                buf.slice(100L, 256L, detach = false).use { slice ->
                    assertEquals(256L, slice.size)
                    assertContentEquals(payload.copyOfRange(100, 356), slice.toByteArray())
                }

                // copyToDirect into reusable direct ByteBuffer
                val directOut = ByteBuffer.allocateDirect(512)
                buf.copyToDirect(2048L, directOut, 0, 512)
                val outBytes = ByteArray(512)
                directOut.get(outBytes)
                assertContentEquals(payload.copyOfRange(2048, 2560), outBytes)
            }
        }

        // append(ByteArray, offset, length), appendDirect, appendMany, appendSlabs
        val directIn = ByteBuffer.allocateDirect(256)
        val directPayload = ByteArray(256) { i -> (i xor 0x5A).toByte() }
        directIn.put(directPayload)
        directIn.flip()

        A11BufferBuilder(1024L).use { b ->
            b.append(payload, 10, 20)
            b.appendDirect(directIn, 0, 256)
            b.appendMany(payload, intArrayOf(0, 32), intArrayOf(16, 16))
            b.appendSlabs(directPayload, 2)
            b.appendDirectSlabs(directIn, 0, 64, 2)
            b.finish().use { buf ->
                assertEquals(20L + 256L + 32L + 512L + 128L, buf.size)
                val all = buf.toByteArray()
                assertContentEquals(payload.copyOfRange(10, 30), all.copyOfRange(0, 20))
                assertContentEquals(directPayload, all.copyOfRange(20, 276))
                assertContentEquals(payload.copyOfRange(0, 16), all.copyOfRange(276, 292))
                assertContentEquals(payload.copyOfRange(32, 48), all.copyOfRange(292, 308))
            }
        }

        // appendDirectMany, appendDirectChunks, finishSliceCopyTo, finishSliceCopyToDirect
        val directOut = ByteBuffer.allocateDirect(128)
        A11BufferBuilder(128L).use { b ->
            b.appendDirectMany(directIn, intArrayOf(0, 64), intArrayOf(64, 64))
            b.appendDirectChunks(directIn, 128, 64, 2)
            val total = b.finishSliceCopyToDirect(64L, 128L, directOut, 0, detach = false)
            assertEquals(256L, total)
        }
        val sliceDirectBytes = ByteArray(128)
        directOut.get(sliceDirectBytes)
        assertContentEquals(directPayload.copyOfRange(64, 192), sliceDirectBytes)

        val sliceHeapBytes = ByteArray(64)
        A11BufferBuilder(128L).use { b ->
            b.appendDirectChunks(directIn, 0, 64, 4)
            val total = b.finishSliceCopyTo(128L, 64L, sliceHeapBytes, 0, detach = true)
            assertEquals(256L, total)
        }
        assertContentEquals(directPayload.copyOfRange(128, 192), sliceHeapBytes)
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun cancellationSourceBlockingPoolStrandAndTaskGroup() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        withTimeout(15_000L) {
            CancellationSource().use { parent ->
                CancellationSource.linkedTo(parent).use { child ->
                    assertFalse(parent.isCancelled)
                    assertFalse(child.isCancelled)

                    val job =
                        launch(Dispatchers.Default) {
                            A11Runtime.sleepNanos(20_000_000L)
                            parent.cancel(StatusCode.CANCELLED, "parent cancelled")
                        }
                    val err =
                        assertFailsWith<A11Exception> {
                            A11Runtime.sleepNanos(5_000_000_000L, child)
                        }
                    assertEquals(StatusCode.CANCELLED, err.statusCode)
                    job.join()
                    assertTrue(parent.isCancelled)
                    assertTrue(child.isCancelled)
                }
            }

            BlockingPool(workers = 2, queueCapacity = 32).use { pool ->
                assertEquals(2L, pool.concurrency)
                pool.waitIdle()
            }

            Strand(maxBatchPerTurn = 32).use { strand ->
                assertFalse(strand.isClosed)
                strand.drain()
                strand.close(Status(StatusCode.CANCELLED, "done"))
                assertTrue(strand.isClosed)
            }

            TaskGroup(TaskGroupPolicy.FAIL_FAST).use { group ->
                assertEquals(TaskGroupPolicy.FAIL_FAST, group.policy)
                assertEquals(0L, group.activeCount)
                group.seal()
                group.cancelAll()
                group.drain()
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun semaphoreAndNotification() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        withTimeout(15_000L) {
            Semaphore(2L).use { sem ->
                assertEquals(2L, sem.capacity)
                assertEquals(2L, sem.available)

                val first = assertNotNull(sem.tryAcquire(2L))
                first.use { p1 ->
                    assertTrue(p1.held)
                    assertEquals(2L, p1.count)
                    assertEquals(0L, sem.available)
                    assertNull(sem.tryAcquire(1L))

                    val acquired = AtomicInteger(0)
                    val waiter =
                        launch(Dispatchers.Default) {
                            sem.acquire(1L).use { p2 ->
                                assertTrue(p2.held)
                                assertEquals(1L, p2.count)
                                acquired.incrementAndGet()
                                p2.release()
                                assertFalse(p2.held)
                            }
                        }
                    A11Runtime.sleepNanos(20_000_000L)
                    assertEquals(0, acquired.get())
                    p1.release()
                    assertFalse(p1.held)
                    waiter.join()
                    assertEquals(1, acquired.get())
                }
                assertEquals(2L, sem.available)
            }

            Notification().use { notif ->
                assertFalse(notif.hasBeenNotified)
                val done = AtomicInteger(0)
                val waiter =
                    launch(Dispatchers.Default) {
                        notif.wait()
                        done.incrementAndGet()
                    }
                A11Runtime.sleepNanos(20_000_000L)
                assertEquals(0, done.get())
                assertTrue(notif.notify())
                assertFalse(notif.notify())
                assertTrue(notif.hasBeenNotified)
                assertTrue(notif.tryWait())
                waiter.join()
                assertEquals(1, done.get())
                // Already-notified fast path (zero JNI)
                notif.wait()
                assertTrue(notif.tryWait())
            }

            Notification().use { notif ->
                CancellationSource().use { cancel ->
                    val canceller =
                        launch(Dispatchers.Default) {
                            A11Runtime.sleepNanos(20_000_000L)
                            cancel.cancel(StatusCode.CANCELLED, "stop wait")
                        }
                    val err =
                        assertFailsWith<A11Exception> {
                            notif.wait(deadlineNanos = -1L, cancelSource = cancel)
                        }
                    assertEquals(StatusCode.CANCELLED, err.statusCode)
                    canceller.join()
                }
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun nodeBatchPutTakeAndWireMessage() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        withTimeout(15_000L) {
            NodeMap().use { map ->
                // 1) Array<ByteArray> batch put + tryTakeChunks (zero-clone move)
                map.get("batch-node").use { node ->
                    val count = 200
                    val payloads = Array(count) { i -> "item-$i".encodeToByteArray() }
                    node.putBytesBatch(payloads, mimetype = "text/plain", finalChunk = true)

                    val received = mutableListOf<String>()
                    while (received.size < count) {
                        val batch = node.tryTakeChunks(64)
                        if (batch.isEmpty()) {
                            when (val next = node.nextChunk()) {
                                is ReadResult.Item -> next.value.use { received.add(it.utf8Text()) }
                                ReadResult.End -> break
                            }
                        } else {
                            try {
                                batch.forEach { received.add(it.utf8Text()) }
                            } finally {
                                batch.forEach { it.close() }
                            }
                        }
                    }
                    assertEquals((0 until count).map { "item-$it" }, received)
                    assertEquals(ReadResult.End, node.nextChunk())
                }

                // 2) Contiguous flat batch put + packed tryTakeBytes (zero per-chunk handles)
                map.get("flat-batch-node").use { node ->
                    val count = 150
                    val items = (0 until count).map { "flat-$it".encodeToByteArray() }
                    val lengths = IntArray(count) { items[it].size }
                    val flat = ByteArray(lengths.sum())
                    var pos = 0
                    for (b in items) {
                        b.copyInto(flat, pos)
                        pos += b.size
                    }
                    node.putBytesBatch(flat, lengths, mimetype = "text/plain", finalChunk = true)

                    val received = mutableListOf<String>()
                    while (received.size < count) {
                        val batch = node.tryTakeBytes(64)
                        if (batch.isEmpty()) {
                            when (val next = node.nextChunk()) {
                                is ReadResult.Item -> next.value.use { received.add(it.utf8Text()) }
                                ReadResult.End -> break
                            }
                        } else {
                            var off = 0
                            for (len in batch.lengths) {
                                received.add(batch.data.decodeToString(off, off + len))
                                off += len
                            }
                        }
                    }
                    assertEquals((0 until count).map { "flat-$it" }, received)
                    assertEquals(ReadResult.End, node.nextChunk())
                }

                // 3) Zero-allocation tryTakeBytesInto with caller-owned reusable buffers
                map.get("into-batch-node").use { node ->
                    val count = 128
                    val items = (0 until count).map { "into-$it".encodeToByteArray() }
                    val lengths = IntArray(count) { items[it].size }
                    val flat = ByteArray(lengths.sum())
                    var pos = 0
                    for (b in items) {
                        b.copyInto(flat, pos)
                        pos += b.size
                    }
                    node.putBytesBatch(flat, lengths, mimetype = "text/plain", finalChunk = true)

                    val reusableBytes = ByteArray(8192)
                    val reusableLengths = IntArray(64)
                    val received = mutableListOf<String>()
                    while (received.size < count) {
                        val taken = node.tryTakeBytesInto(64, reusableBytes, reusableLengths)
                        assertTrue(taken > 0)
                        var off = 0
                        for (i in 0 until taken) {
                            val len = reusableLengths[i]
                            received.add(reusableBytes.decodeToString(off, off + len))
                            off += len
                        }
                    }
                    assertEquals((0 until count).map { "into-$it" }, received)
                    assertEquals(0, node.tryTakeBytesInto(64, reusableBytes, reusableLengths))
                    assertEquals(ReadResult.End, node.nextChunk())
                }

                // 4) Suspending takeChunks + putMove + putChunksMove + takeBytesInto
                map.get("stream-src").use { src ->
                    map.get("stream-dst").use { dst ->
                        val producer =
                            launch(Dispatchers.Default) {
                                Chunk.text("single").use { c -> src.putMove(c, finalChunk = false) }
                                A11Runtime.sleepNanos(5_000_000L)
                                val batch = List(10) { i -> Chunk.text("moved-$i") }
                                src.putChunksMove(batch, finalChunk = false)
                                src.finalizeStream(wait = false, closeWriter = true)
                            }
                        val forwarder =
                            launch(Dispatchers.Default) {
                                while (true) {
                                    val chunks = src.takeChunks(8)
                                    if (chunks.isEmpty()) {
                                        dst.finalizeStream(wait = true, closeWriter = true)
                                        break
                                    }
                                    dst.putChunksMove(chunks, finalChunk = false)
                                }
                            }
                        val outBytes = ByteArray(1024)
                        val outLengths = IntArray(8)
                        val got = mutableListOf<String>()
                        while (true) {
                            val n = dst.takeBytesInto(8, outBytes, outLengths)
                            if (n < 0) break
                            var off = 0
                            for (i in 0 until n) {
                                val len = outLengths[i]
                                got.add(outBytes.decodeToString(off, off + len))
                                off += len
                            }
                        }
                        producer.join()
                        forwarder.join()
                        assertEquals(listOf("single") + (0 until 10).map { "moved-$it" }, got)
                    }
                }
            }

            WireMessage.empty().use { msg ->
                assertEquals(0L, msg.headerCount)
                assertEquals(0L, msg.fragmentCount)
                assertEquals(0L, msg.actionCount)
                msg.setHeader("x-trace", "abc123")
                assertEquals(1L, msg.headerCount)
                val packed = msg.toMsgpack()
                WireMessage.fromMsgpack(packed).use { decoded ->
                    assertEquals(1L, decoded.headerCount)
                    assertEquals(0L, decoded.fragmentCount)
                    assertEquals(0L, decoded.actionCount)
                }
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun serviceDescribeTcpUdpEchoAndHttp2Client() = runBlocking {
        val before = A11Runtime.liveHandleCount()
        withTimeout(20_000L) {
            ActionRegistry().use { reg ->
                reg.registerHttpActions()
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

                        Service.create(reg).use { service ->
                            assertEquals(0L, service.sessionCount)
                            val desc = service.describe(actionName = "echo")
                            assertTrue(
                                desc.contains("echo"),
                                "expected echo in describe output: $desc",
                            )
                        }

                        // 1) TCP server + client echo (with custom Session headers)
                        TcpServer.start(registry = reg).use { tcpServer ->
                            WireStream.connectTcp("127.0.0.1", tcpServer.port).use { tcpClient ->
                                NodeMap().use { clientMap ->
                                    Session.create(
                                            clientMap,
                                            null,
                                            headers =
                                                mapOf("x-client" to "kotlin".encodeToByteArray()),
                                        )
                                        .use { session ->
                                            session.addStream(tcpClient, accept = false)
                                            reg.makeAction(
                                                    "echo",
                                                    nodeMap = clientMap,
                                                    stream = tcpClient,
                                                    session = session,
                                                )
                                                .use { call ->
                                                    call.input("in").use { input ->
                                                        input.putText("tcp", finalChunk = false)
                                                        input.finalizeStream()
                                                    }
                                                    call.call()
                                                    assertTrue(call.waitForDispatch().isOk)
                                                    call.output("out").use { out ->
                                                        val res = out.chunks().toList()
                                                        try {
                                                            assertEquals(
                                                                listOf("echo:tcp"),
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

                        // 2) UDP server + client echo
                        UdpServer.start(registry = reg, reliable = true).use { udpServer ->
                            WireStream.connectUdp("127.0.0.1", udpServer.port, reliable = true)
                                .use { udpClient ->
                                    NodeMap().use { clientMap ->
                                        Session.create(clientMap, null).use { session ->
                                            session.addStream(udpClient, accept = false)
                                            reg.makeAction(
                                                    "echo",
                                                    nodeMap = clientMap,
                                                    stream = udpClient,
                                                    session = session,
                                                )
                                                .use { call ->
                                                    call.input("in").use { input ->
                                                        input.putText("udp", finalChunk = false)
                                                        input.finalizeStream()
                                                    }
                                                    call.call()
                                                    assertTrue(call.waitForDispatch().isOk)
                                                    call.output("out").use { out ->
                                                        val res = out.chunks().toList()
                                                        try {
                                                            assertEquals(
                                                                listOf("echo:udp"),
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

            // 3) Http2Client against local loopback HTTP/1.1 server
            ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { httpServer ->
                val port = httpServer.localPort
                val serverThread = Thread {
                    runCatching {
                        httpServer.accept().use { sock ->
                            val reader = sock.getInputStream().bufferedReader()
                            while (true) {
                                val line = reader.readLine() ?: break
                                if (line.isEmpty()) break
                            }
                            val body = "hello-http2-client"
                            val resp =
                                "HTTP/1.1 200 OK\r\n" +
                                    "Content-Type: text/plain\r\n" +
                                    "Content-Length: ${body.toByteArray().size}\r\n" +
                                    "Connection: close\r\n\r\n" +
                                    body
                            sock.getOutputStream().write(resp.toByteArray())
                            sock.getOutputStream().flush()
                        }
                    }
                }
                serverThread.start()
                Http2Client.connect(
                        "http://127.0.0.1:$port/",
                        protocolPreference = HttpProtocolPreference.HTTP11,
                    )
                    .use { client ->
                        assertTrue(client.protocol.isNotEmpty())
                        val resp =
                            client.request(
                                method = "GET",
                                path = "/hello",
                                headers = mapOf("x-a11-test" to "1"),
                            )
                        assertEquals(200, resp.statusCode)
                        assertEquals("hello-http2-client", resp.bodyUtf8())
                    }
                serverThread.join(2_000L)
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun observabilitySpans() {
        val before = A11Runtime.liveHandleCount()
        A11Obs.configure(serviceName = "a11-abi21-test", exporter = ObsExporter.IN_MEMORY)
        try {
            A11Obs.clearRecordedSpans()
            A11ObsSpan.startRoot("root-op", ObsSpanKind.SERVER).use { root ->
                assertTrue(root.isRecording)
                assertTrue(root.traceId.isNotEmpty())
                assertTrue(root.spanId.isNotEmpty())
                root.setAttribute("env", "test")
                root.setAttribute("count", 42L)
                root.addEvent("started")
                root.startChild("child-op", ObsSpanKind.CLIENT).use { child ->
                    assertTrue(child.isRecording)
                    assertEquals(root.traceId, child.traceId)
                    assertNotEquals(root.spanId, child.spanId)
                    child.setStatus(Status.OK)
                    child.end()
                }
                root.setStatus(Status.OK)
                root.end()
            }
            assertTrue(
                A11Obs.recordedSpanCount() >= 2L,
                "expected >= 2 spans, got ${A11Obs.recordedSpanCount()}",
            )
        } finally {
            A11Obs.shutdown()
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }

    @Test
    fun jdk21VirtualThreadsUnpinnedCompletableFuture() {
        val before = A11Runtime.liveHandleCount()
        Semaphore(4L).use { sem ->
            Notification().use { gate ->
                NodeMap().use { map ->
                    val virtualCount = AtomicInteger(0)
                    val taskCount = 32
                    Executors.newVirtualThreadPerTaskExecutor().use { executor ->
                        val futures = mutableListOf<Future<Long>>()
                        for (i in 0 until taskCount) {
                            futures.add(
                                executor.submit<Long> {
                                    assertTrue(Thread.currentThread().isVirtual)
                                    virtualCount.incrementAndGet()
                                    A11Async.awaitCompletableFuture(gate.waitAsync())
                                    A11Async.awaitCompletableFuture(sem.acquireAsync(1L)).use {
                                        permit ->
                                        assertTrue(permit.held)
                                        A11Async.awaitCompletableFuture(
                                            A11Runtime.sleepNanosAsync(5_000_000L)
                                        )
                                        permit.release()
                                    }
                                    map.get("vt-$i").use { node ->
                                        A11Async.awaitCompletableFuture(
                                            node.putBytesAsync(
                                                "vt-$i".encodeToByteArray(),
                                                "text/plain",
                                                finalChunk = true,
                                            )
                                        )
                                        val item =
                                            A11Async.awaitCompletableFuture(node.nextChunkAsync())
                                        assertTrue(item is ReadResult.Item)
                                        item.value.use { c -> assertEquals("vt-$i", c.utf8Text()) }
                                    }
                                    A11Async.awaitCompletableFuture(A11Flow.runAsync("flow {}\n"))
                                }
                            )
                        }
                        assertTrue(gate.notify())
                        for (f in futures) {
                            assertEquals(0L, f.get())
                        }
                    }
                    assertEquals(taskCount, virtualCount.get())
                }
            }
        }
        assertEquals(before, A11Runtime.liveHandleCount())
    }
}
