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

import a11.internal.NativeApi
import a11.internal.NativeCleaner
import a11.internal.NativeDispatcher
import java.util.concurrent.atomic.AtomicIntegerFieldUpdater
import java.util.concurrent.atomic.AtomicLongFieldUpdater
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.flow

/** Outcome of a single cursor read, keeping end-of-stream distinct from null and errors. */
sealed interface ReadResult<out T> {
    data class Item<T>(val value: T) : ReadResult<T>

    data object End : ReadResult<Nothing>
}

/** Packed batch of raw chunk payloads returned by [AsyncNode.tryTakeBytes] in one JNI crossing. */
class TakenBytesBatch(val data: ByteArray, val lengths: IntArray) {
    val size: Int
        get() = lengths.size

    fun isEmpty(): Boolean = lengths.isEmpty()

    companion object {
        val EMPTY = TakenBytesBatch(ByteArray(0), IntArray(0))
    }
}

/** Thread-safe collection of [AsyncNode] streams keyed by node identifier. */
class NodeMap private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.nodeMapRelease(it) }

    /** Creates an in-memory [NodeMap] backed by local chunk stores. */
    constructor() : this(createLocalRaw())

    /** Creates a durable [NodeMap] backed by [sqliteFactory]. */
    constructor(
        sqliteFactory: SQLiteChunkStoreFactory
    ) : this(NativeApi.nodeMapCreateWithSqliteFactory(sqliteFactory.rawHandle))

    /** Creates a [NodeMap] backed by [redisClient] using [keyPrefix]. */
    constructor(
        redisClient: RedisClient,
        keyPrefix: String = "",
    ) : this(NativeApi.nodeMapCreateWithRedisClient(redisClient.rawHandle, keyPrefix))

    internal val rawHandle: Long
        get() = owned.require()

    fun get(nodeId: String): AsyncNode = AsyncNode(NativeApi.nodeMapGet(owned.require(), nodeId))

    fun getIfExists(nodeId: String): AsyncNode? {
        val h = NativeApi.nodeMapGetIfExists(owned.require(), nodeId)
        return if (h == 0L) null else AsyncNode(h)
    }

    fun contains(nodeId: String): Boolean = NativeApi.nodeMapContains(owned.require(), nodeId)

    fun size(): Long = NativeApi.nodeMapSize(owned.require())

    override fun close() = owned.close()

    companion object {
        private fun createLocalRaw(): Long {
            NativeApi.ensureLoaded()
            return NativeApi.nodeMapCreateLocal()
        }
    }
}

/**
 * Bidirectional streaming node backed by `a11_async_node_t`.
 *
 * Supports single and batched writes, finalization, drain backpressure, and a single-collector
 * pull-based coroutine [Flow].
 */
class AsyncNode internal constructor(raw: Long) : AutoCloseable {
    @Volatile private var handle: Long = raw
    @Volatile private var pendingNextOp: Long = 0L
    @Volatile private var collectorActive: Int = 0

    internal val rawHandle: Long
        get() {
            val h = handle
            check(h != 0L) { "AsyncNode is already closed" }
            return h
        }

    val id: String
        get() = NativeApi.nodeId(rawHandle)

    suspend fun put(chunk: Chunk, finalChunk: Boolean = false) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodePutChunkStart(rawHandle, chunk.rawHandle, finalChunk, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /** Moves [chunk] into this node without copying its payload, consuming [chunk]. */
    suspend fun putMove(chunk: Chunk, finalChunk: Boolean = false) {
        val out = NativeDispatcher.scratchOut()
        val chunkHandle = chunk.takeRawHandle()
        NativeApi.nodePutChunkMoveStart(rawHandle, chunkHandle, finalChunk, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /**
     * Moves all [chunks] into this node in a single JNI crossing, consuming each chunk handle and
     * suspending only if backpressure pauses mid-batch.
     */
    suspend fun putChunksMove(chunks: List<Chunk>, finalChunk: Boolean = false) {
        val total = chunks.size
        if (total == 0) return
        val handles = LongArray(total)
        var taken = 0
        try {
            while (taken < total) {
                handles[taken] = chunks[taken].takeRawHandle()
                taken++
            }
        } catch (t: Throwable) {
            for (i in 0 until taken) {
                if (handles[i] != 0L) NativeApi.chunkRelease(handles[i])
            }
            throw t
        }
        var offset = 0
        try {
            while (offset < total) {
                val out = NativeDispatcher.scratchOut()
                NativeApi.nodePutChunksMoveStart(
                    rawHandle,
                    handles,
                    offset,
                    total - offset,
                    finalChunk,
                    out,
                )
                val state = out[0]
                val opHandle = out[1]
                val submitted = out[2].toInt()
                offset += submitted
                if (state == NativeApi.START_PENDING) {
                    NativeDispatcher.awaitVoidOp(opHandle)
                }
                if (submitted <= 0) break
            }
        } catch (t: Throwable) {
            for (i in offset until total) {
                if (handles[i] != 0L) NativeApi.chunkRelease(handles[i])
            }
            throw t
        }
    }

    suspend fun putBytes(
        data: ByteArray,
        mimetype: String = "application/octet-stream",
        finalChunk: Boolean = false,
    ) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodePutBytesStart(rawHandle, data, mimetype, finalChunk, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    suspend fun putText(
        text: String,
        mimetype: String = "text/plain",
        finalChunk: Boolean = false,
    ) = putBytes(text.encodeToByteArray(), mimetype, finalChunk)

    /**
     * Submits a batch of byte payloads in a single JNI crossing, suspending only if backpressure
     * pauses mid-batch.
     */
    suspend fun putBytesBatch(
        payloads: Array<ByteArray>,
        mimetype: String = "application/octet-stream",
        finalChunk: Boolean = false,
    ) {
        if (payloads.isEmpty()) return
        var offset = 0
        while (offset < payloads.size) {
            val out = NativeDispatcher.scratchOut()
            NativeApi.nodePutBytesBatchStart(rawHandle, payloads, offset, mimetype, finalChunk, out)
            val state = out[0]
            val opHandle = out[1]
            val submitted = out[2].toInt()
            if (state == NativeApi.START_PENDING) {
                NativeDispatcher.awaitVoidOp(opHandle)
            }
            if (submitted <= 0) break
            offset += submitted
        }
    }

    /**
     * Submits a flat contiguous byte array sliced by [lengths] in a single JNI crossing with zero
     * per-chunk array extraction.
     */
    suspend fun putBytesBatch(
        flatBytes: ByteArray,
        lengths: IntArray,
        mimetype: String = "application/octet-stream",
        finalChunk: Boolean = false,
    ) {
        if (lengths.isEmpty()) return
        var itemOffset = 0
        var byteOffset = 0
        while (itemOffset < lengths.size) {
            val out = NativeDispatcher.scratchOut()
            NativeApi.nodePutBytesBatchFlatStart(
                rawHandle,
                flatBytes,
                lengths,
                itemOffset,
                byteOffset,
                mimetype,
                finalChunk,
                out,
            )
            val state = out[0]
            val opHandle = out[1]
            val submitted = out[2].toInt()
            val bytesSubmitted = out[3].toInt()
            if (state == NativeApi.START_PENDING) {
                NativeDispatcher.awaitVoidOp(opHandle)
            }
            if (submitted <= 0) break
            itemOffset += submitted
            byteOffset += bytesSubmitted
        }
    }

    /** Takes up to [maxCount] already-ready chunks synchronously in a single JNI crossing. */
    fun tryTakeChunks(maxCount: Int = 64): List<Chunk> {
        if (maxCount <= 0) return emptyList()
        val handles = NativeApi.nodeTryTakeChunks(rawHandle, maxCount)
        if (handles.isEmpty()) return emptyList()
        return handles.map { Chunk(it) }
    }

    /**
     * Takes up to [maxCount] chunks in one JNI crossing, suspending until at least one chunk is
     * available. Returns an empty list at end of stream.
     */
    suspend fun takeChunks(maxCount: Int = 64, timeoutNanos: Long = -1L): List<Chunk> {
        if (maxCount <= 0) return emptyList()
        val handles = if (maxCount <= 64) NativeDispatcher.scratchHandles() else LongArray(maxCount)
        val out = NativeDispatcher.scratchOut()
        val cachedOp = PENDING_OP_UPDATER.getAndSet(this, 0L)
        NativeApi.nodeTakeChunksStart(rawHandle, cachedOp, maxCount, timeoutNanos, handles, out)
        val state = out[0]
        val opHandle = out[1]
        val readyCount = out[2].toInt()
        return when (state) {
            NativeApi.START_READY_OK -> {
                if (opHandle != 0L) {
                    storePendingOp(opHandle)
                }
                if (readyCount <= 0) {
                    emptyList()
                } else {
                    val list = ArrayList<Chunk>(readyCount)
                    for (i in 0 until readyCount) {
                        list.add(Chunk(handles[i]))
                    }
                    list
                }
            }
            NativeApi.START_PENDING -> {
                val firstHandle = NativeDispatcher.awaitOptionalChunkHandle(opHandle)
                if (firstHandle == 0L) {
                    emptyList()
                } else {
                    val buf =
                        if (maxCount <= 64) NativeDispatcher.scratchHandles()
                        else LongArray(maxCount)
                    val meta = NativeDispatcher.scratchOut()
                    val total =
                        NativeApi.nodeFinishPendingChunks(
                            rawHandle,
                            firstHandle,
                            maxCount,
                            timeoutNanos,
                            buf,
                            meta,
                        )
                    val nextOp = meta[1]
                    if (nextOp != 0L) {
                        storePendingOp(nextOp)
                    }
                    val list = ArrayList<Chunk>(total)
                    for (i in 0 until total) {
                        list.add(Chunk(buf[i]))
                    }
                    list
                }
            }
            else -> throw A11Exception(StatusCode.INTERNAL.rawValue, "unexpected start state")
        }
    }

    /**
     * Takes up to [maxCount] already-ready chunk payloads into a single packed [TakenBytesBatch] in
     * one JNI crossing, avoiding per-chunk native handles and cleaners.
     */
    fun tryTakeBytes(maxCount: Int = 64): TakenBytesBatch {
        if (maxCount <= 0) return TakenBytesBatch.EMPTY
        val outLengths = arrayOfNulls<IntArray>(1)
        val data =
            NativeApi.nodeTryTakeBytes(rawHandle, maxCount, outLengths)
                ?: return TakenBytesBatch.EMPTY
        return TakenBytesBatch(data, outLengths[0] ?: IntArray(0))
    }

    /**
     * Takes up to [maxCount] already-ready chunk payloads directly into caller-owned [dstBytes] and
     * [dstLengths] in one JNI crossing with zero JVM allocations, returning the chunk count taken.
     */
    fun tryTakeBytesInto(maxCount: Int, dstBytes: ByteArray, dstLengths: IntArray): Int {
        if (maxCount <= 0) return 0
        return NativeApi.nodeTryTakeBytesInto(rawHandle, maxCount, dstBytes, dstLengths)
    }

    /**
     * Takes up to [maxCount] chunk payloads directly into caller-owned [dstBytes] and [dstLengths],
     * suspending until at least one chunk arrives. Returns the chunk count taken, or `-1` at EOF.
     */
    suspend fun takeBytesInto(
        maxCount: Int,
        dstBytes: ByteArray,
        dstLengths: IntArray,
        timeoutNanos: Long = -1L,
    ): Int {
        if (maxCount <= 0) return 0
        val out = NativeDispatcher.scratchOut()
        val cachedOp = PENDING_OP_UPDATER.getAndSet(this, 0L)
        NativeApi.nodeTakeBytesIntoStart(
            rawHandle,
            cachedOp,
            maxCount,
            timeoutNanos,
            dstBytes,
            dstLengths,
            out,
        )
        val state = out[0]
        val opHandle = out[1]
        val countOrEof = out[2].toInt()
        return when (state) {
            NativeApi.START_READY_OK -> {
                if (opHandle != 0L) {
                    storePendingOp(opHandle)
                }
                countOrEof
            }
            NativeApi.START_PENDING -> {
                val chunkHandle = NativeDispatcher.awaitOptionalChunkHandle(opHandle)
                if (chunkHandle == 0L) {
                    -1
                } else {
                    val meta = NativeDispatcher.scratchOut()
                    val copied =
                        NativeApi.nodeFinishPendingBytesInto(
                            rawHandle,
                            chunkHandle,
                            maxCount,
                            timeoutNanos,
                            dstBytes,
                            dstLengths,
                            meta,
                        )
                    val nextOp = meta[1]
                    if (nextOp != 0L) {
                        storePendingOp(nextOp)
                    }
                    copied
                }
            }
            else -> throw A11Exception(StatusCode.INTERNAL.rawValue, "unexpected start state")
        }
    }

    suspend fun finalizeStream(wait: Boolean = true, closeWriter: Boolean = true) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodeFinalizeStart(rawHandle, wait, closeWriter, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /** Reads the next chunk on this node's cursor, returning [ReadResult.End] at end of stream. */
    suspend fun nextChunk(timeoutNanos: Long = -1L): ReadResult<Chunk> {
        val out = NativeDispatcher.scratchOut()
        val cachedOp = PENDING_OP_UPDATER.getAndSet(this, 0L)
        if (cachedOp != 0L) {
            NativeApi.nodePollPendingChunk(cachedOp, out)
        } else {
            NativeApi.nodeNextChunkStart(rawHandle, timeoutNanos, out)
        }
        val state = out[0]
        val opHandle = out[1]
        val chunkHandle = out[2]
        val present = out[3]
        return when (state) {
            NativeApi.START_READY_OK -> {
                if (present != 0L && chunkHandle != 0L) ReadResult.Item(Chunk(chunkHandle))
                else ReadResult.End
            }
            NativeApi.START_PENDING -> {
                val h = NativeDispatcher.awaitOptionalChunkHandle(opHandle)
                if (h != 0L) ReadResult.Item(Chunk(h)) else ReadResult.End
            }
            else -> throw A11Exception(StatusCode.INTERNAL.rawValue, "unexpected start state")
        }
    }

    private fun storePendingOp(opHandle: Long) {
        val prev = PENDING_OP_UPDATER.getAndSet(this, opHandle)
        if (prev != 0L) {
            runCatching { NativeApi.opCancel(prev) }
            NativeApi.opRelease(prev)
        }
    }

    /** Pull-based coroutine Flow over this node's cursor (one active collector at a time). */
    fun chunks(timeoutNanos: Long = -1L): Flow<Chunk> = flow {
        check(COLLECTOR_UPDATER.compareAndSet(this@AsyncNode, 0, 1)) {
            "AsyncNode.chunks() admits only one collector at a time"
        }
        try {
            while (true) {
                when (val result = nextChunk(timeoutNanos)) {
                    is ReadResult.Item -> emit(result.value)
                    ReadResult.End -> break
                }
            }
        } finally {
            collectorActive = 0
        }
    }

    suspend fun drain() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodeDrainStart(rawHandle, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    fun cancelReader() = NativeApi.nodeCancelReader(rawHandle)

    fun abort(status: Status) = NativeApi.nodeAbort(rawHandle, status.code.rawValue, status.message)

    fun closeWriter() = NativeApi.nodeClose(rawHandle)

    override fun close() {
        val pending = PENDING_OP_UPDATER.getAndSet(this, 0L)
        if (pending != 0L) {
            runCatching { NativeApi.opCancel(pending) }
            NativeApi.opRelease(pending)
        }
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        if (h != 0L) {
            NativeApi.nodeRelease(h)
        }
    }

    companion object {
        private val HANDLE_UPDATER: AtomicLongFieldUpdater<AsyncNode> =
            AtomicLongFieldUpdater.newUpdater(AsyncNode::class.java, "handle")
        private val PENDING_OP_UPDATER: AtomicLongFieldUpdater<AsyncNode> =
            AtomicLongFieldUpdater.newUpdater(AsyncNode::class.java, "pendingNextOp")
        private val COLLECTOR_UPDATER: AtomicIntegerFieldUpdater<AsyncNode> =
            AtomicIntegerFieldUpdater.newUpdater(AsyncNode::class.java, "collectorActive")
    }
}
