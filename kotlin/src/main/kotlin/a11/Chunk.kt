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
import java.util.concurrent.atomic.AtomicLongFieldUpdater

/** Owned A11 chunk backed by `a11_chunk_t`. */
class Chunk internal constructor(raw: Long) : AutoCloseable {
    @Volatile private var handle: Long = raw

    internal val rawHandle: Long
        get() {
            val h = handle
            check(h != 0L) { "Chunk is already closed" }
            return h
        }

    internal fun takeRawHandle(): Long {
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        check(h != 0L) { "Chunk is already closed" }
        return h
    }

    fun data(): ByteArray = NativeApi.chunkData(rawHandle)

    fun utf8Text(): String = data().decodeToString()

    fun mimetype(): String = NativeApi.chunkMimetype(rawHandle)

    fun toMsgpack(): ByteArray = NativeApi.chunkToMsgpack(rawHandle)

    fun isStatus(): Boolean = NativeApi.chunkIsStatus(rawHandle)

    /** Decodes a status chunk into a [Status] value (which may itself be non-OK). */
    fun toStatus(): Status {
        val statusHandle = NativeApi.chunkToStatus(rawHandle)
        return try {
            Status(
                code = StatusCode.fromRaw(NativeApi.statusCode(statusHandle)),
                message = NativeApi.statusMessage(statusHandle),
            )
        } finally {
            NativeApi.statusRelease(statusHandle)
        }
    }

    override fun close() {
        if (handle == 0L) return
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        if (h != 0L) {
            NativeApi.chunkRelease(h)
        }
    }

    companion object {
        private val HANDLE_UPDATER: AtomicLongFieldUpdater<Chunk> =
            AtomicLongFieldUpdater.newUpdater(Chunk::class.java, "handle")

        const val STATUS_MIMETYPE = "application/x-a11-status"
        const val CLOSE_ATTRIBUTE = "a11-close"

        fun create(data: ByteArray, mimetype: String = "application/octet-stream"): Chunk =
            Chunk(NativeApi.chunkCreate(data, mimetype))

        fun text(value: String, mimetype: String = "text/plain"): Chunk =
            create(value.encodeToByteArray(), mimetype)

        fun fromMsgpack(bytes: ByteArray): Chunk = Chunk(NativeApi.chunkFromMsgpack(bytes))

        fun fromStatus(status: Status): Chunk =
            Chunk(NativeApi.statusToChunk(status.code.rawValue, status.message))
    }
}

/** Owned A11 wire envelope backed by `a11_wire_message_t`. */
class WireMessage internal constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.wireMessageRelease(it) }

    internal val rawHandle: Long
        get() = owned.require()

    val headerCount: Long
        get() = NativeApi.wireMessageHeaderCount(owned.require())

    val fragmentCount: Long
        get() = NativeApi.wireMessageFragmentCount(owned.require())

    val actionCount: Long
        get() = NativeApi.wireMessageActionCount(owned.require())

    fun setHeader(key: String, value: ByteArray) =
        NativeApi.wireMessageSetHeader(owned.require(), key, value)

    fun setHeader(key: String, value: String) = setHeader(key, value.encodeToByteArray())

    fun addNodeFragment(nodeId: String, chunk: Chunk, seq: Int = 0, continued: Boolean = false) =
        NativeApi.wireMessageAddNodeFragment(
            owned.require(),
            nodeId,
            chunk.rawHandle,
            seq,
            continued,
        )

    fun toMsgpack(): ByteArray = NativeApi.wireMessageToMsgpack(owned.require())

    override fun close() = owned.close()

    companion object {
        fun empty(): WireMessage {
            NativeApi.ensureLoaded()
            return WireMessage(NativeApi.wireMessageCreateEmpty())
        }

        fun fromMsgpack(bytes: ByteArray): WireMessage {
            NativeApi.ensureLoaded()
            return WireMessage(NativeApi.wireMessageFromMsgpack(bytes))
        }
    }
}
