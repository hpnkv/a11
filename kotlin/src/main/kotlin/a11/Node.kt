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
import java.util.concurrent.atomic.AtomicBoolean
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
    private val owned = NativeCleaner.own(this, raw) { NativeApi.nodeRelease(it) }
    private val collectorActive = AtomicBoolean(false)

    internal val rawHandle: Long
        get() = owned.require()

    val id: String
        get() = NativeApi.nodeId(owned.require())

    suspend fun put(chunk: Chunk, finalChunk: Boolean = false) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodePutChunkStart(owned.require(), chunk.rawHandle, finalChunk, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    suspend fun putBytes(
        data: ByteArray,
        mimetype: String = "application/octet-stream",
        finalChunk: Boolean = false,
    ) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodePutBytesStart(owned.require(), data, mimetype, finalChunk, out)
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
            NativeApi.nodePutBytesBatchStart(
                owned.require(),
                payloads,
                offset,
                mimetype,
                finalChunk,
                out,
            )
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
                owned.require(),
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
        val handles = NativeApi.nodeTryTakeChunks(owned.require(), maxCount)
        if (handles.isEmpty()) return emptyList()
        return handles.map { Chunk(it) }
    }

    /**
     * Takes up to [maxCount] already-ready chunk payloads into a single packed [TakenBytesBatch] in
     * one JNI crossing, avoiding per-chunk native handles and cleaners.
     */
    fun tryTakeBytes(maxCount: Int = 64): TakenBytesBatch {
        if (maxCount <= 0) return TakenBytesBatch.EMPTY
        val outLengths = arrayOfNulls<IntArray>(1)
        val data =
            NativeApi.nodeTryTakeBytes(owned.require(), maxCount, outLengths)
                ?: return TakenBytesBatch.EMPTY
        return TakenBytesBatch(data, outLengths[0] ?: IntArray(0))
    }

    /**
     * Takes up to [maxCount] already-ready chunk payloads directly into caller-owned [dstBytes] and
     * [dstLengths] in one JNI crossing with zero JVM allocations, returning the chunk count taken.
     */
    fun tryTakeBytesInto(maxCount: Int, dstBytes: ByteArray, dstLengths: IntArray): Int {
        if (maxCount <= 0) return 0
        return NativeApi.nodeTryTakeBytesInto(owned.require(), maxCount, dstBytes, dstLengths)
    }

    suspend fun finalizeStream(wait: Boolean = true, closeWriter: Boolean = true) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodeFinalizeStart(owned.require(), wait, closeWriter, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /** Reads the next chunk on this node's cursor, returning [ReadResult.End] at end of stream. */
    suspend fun nextChunk(timeoutNanos: Long = -1L): ReadResult<Chunk> {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodeNextChunkStart(owned.require(), timeoutNanos, out)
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
                NativeDispatcher.awaitOp(
                    opHandle = opHandle,
                    decode = { ev ->
                        if (ev.present && ev.handle != 0L) {
                            ReadResult.Item(Chunk(ev.handle))
                        } else {
                            ReadResult.End
                        }
                    },
                    releaseDecoded = { result ->
                        if (result is ReadResult.Item) {
                            result.value.close()
                        }
                    },
                )
            }
            else -> throw A11Exception(StatusCode.INTERNAL.rawValue, "unexpected start state")
        }
    }

    /** Pull-based coroutine Flow over this node's cursor (one active collector at a time). */
    fun chunks(timeoutNanos: Long = -1L): Flow<Chunk> = flow {
        check(collectorActive.compareAndSet(false, true)) {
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
            collectorActive.set(false)
        }
    }

    suspend fun drain() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.nodeDrainStart(owned.require(), out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    fun cancelReader() = NativeApi.nodeCancelReader(owned.require())

    fun abort(status: Status) =
        NativeApi.nodeAbort(owned.require(), status.code.rawValue, status.message)

    fun closeWriter() = NativeApi.nodeClose(owned.require())

    override fun close() = owned.close()
}
