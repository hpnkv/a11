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
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicLongFieldUpdater

/** Owned immutable native byte buffer backed by `a11_buffer_t`. */
class A11Buffer internal constructor(raw: Long) : AutoCloseable {
    @Volatile private var handle: Long = raw

    private fun requireHandle(): Long {
        val h = handle
        check(h != 0L) { "A11Buffer is already closed" }
        return h
    }

    val size: Long
        get() = NativeApi.bufferSize(requireHandle())

    fun toByteArray(): ByteArray = NativeApi.bufferCopyOut(requireHandle())

    /** Copies `[offset, offset + length)` directly into [dst] without allocating. */
    fun copyTo(
        offset: Long,
        dst: ByteArray,
        dstOffset: Int = 0,
        length: Int = dst.size - dstOffset,
    ) = NativeApi.bufferCopyTo(requireHandle(), offset, dst, dstOffset, length)

    /** Copies `[offset, offset + length)` directly into a direct [ByteBuffer] without pinning. */
    fun copyToDirect(
        offset: Long,
        dst: ByteBuffer,
        dstOffset: Int = 0,
        length: Int = dst.capacity() - dstOffset,
    ) = NativeApi.bufferCopyToDirect(requireHandle(), offset, dst, dstOffset, length)

    /**
     * Returns an owned view over `[offset, offset + length)`, copying only when [detach] is set.
     */
    fun slice(offset: Long, length: Long, detach: Boolean = false): A11Buffer =
        A11Buffer(NativeApi.bufferSlice(requireHandle(), offset, length, detach))

    override fun close() {
        if (handle == 0L) return
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        if (h != 0L) {
            NativeApi.bufferRelease(h)
        }
    }

    companion object {
        private val HANDLE_UPDATER: AtomicLongFieldUpdater<A11Buffer> =
            AtomicLongFieldUpdater.newUpdater(A11Buffer::class.java, "handle")

        fun copyOf(bytes: ByteArray): A11Buffer = A11Buffer(NativeApi.bufferCreateCopy(bytes))
    }
}

/** Mutable builder that transfers ownership into an immutable [A11Buffer] on [finish]. */
class A11BufferBuilder(capacityHint: Long = 0L) : AutoCloseable {
    @Volatile private var handle: Long = NativeApi.builderCreate(capacityHint)

    private fun requireHandle(): Long {
        val h = handle
        check(h != 0L) { "A11BufferBuilder is already finished or closed" }
        return h
    }

    fun append(bytes: ByteArray): A11BufferBuilder {
        NativeApi.builderAppend(requireHandle(), bytes)
        return this
    }

    /** Appends `[offset, offset + length)` of [bytes] without intermediate copies. */
    fun append(bytes: ByteArray, offset: Int, length: Int): A11BufferBuilder {
        NativeApi.builderAppendRange(requireHandle(), bytes, offset, length)
        return this
    }

    /** Appends `[offset, offset + length)` from a direct [ByteBuffer] with zero pinning. */
    fun appendDirect(
        buf: ByteBuffer,
        offset: Int = buf.position(),
        length: Int = buf.remaining(),
    ): A11BufferBuilder {
        NativeApi.builderAppendDirect(requireHandle(), buf, offset, length)
        return this
    }

    /** Appends multiple slices of [flatBytes] in a single JNI crossing. */
    fun appendMany(flatBytes: ByteArray, offsets: IntArray, lengths: IntArray): A11BufferBuilder {
        NativeApi.builderAppendMany(requireHandle(), flatBytes, offsets, lengths)
        return this
    }

    /** Appends [slab] [count] times in a single JNI crossing. */
    fun appendSlabs(slab: ByteArray, count: Int): A11BufferBuilder {
        NativeApi.builderAppendSlabs(requireHandle(), slab, count)
        return this
    }

    /** Appends `[offset, offset + length)` of direct [buf] [count] times in one JNI crossing. */
    fun appendDirectSlabs(buf: ByteBuffer, offset: Int, length: Int, count: Int): A11BufferBuilder {
        NativeApi.builderAppendDirectSlabs(requireHandle(), buf, offset, length, count)
        return this
    }

    /**
     * Appends multiple slices of a direct [ByteBuffer] in a single JNI crossing without pinning.
     */
    fun appendDirectMany(buf: ByteBuffer, offsets: IntArray, lengths: IntArray): A11BufferBuilder {
        NativeApi.builderAppendDirectMany(requireHandle(), buf, offsets, lengths)
        return this
    }

    /**
     * Appends [count] contiguous [chunkSize]-byte slabs starting at [offset] in direct [buf] in a
     * single JNI crossing without pinning.
     */
    fun appendDirectChunks(
        buf: ByteBuffer,
        offset: Int,
        chunkSize: Int,
        count: Int,
    ): A11BufferBuilder {
        NativeApi.builderAppendDirectChunks(requireHandle(), buf, offset, chunkSize, count)
        return this
    }

    /**
     * Reserves a writable native slab slice wrapped as a direct [ByteBuffer].
     *
     * Write directly into the returned buffer and call [advance] with the written byte count before
     * calling [reserveDirect] again or [finish].
     */
    fun reserveDirect(minBytes: Int, maxBytes: Int = minBytes): ByteBuffer =
        NativeApi.builderReserveDirect(requireHandle(), minBytes, maxBytes)

    /** Commits [written] bytes previously written into the buffer returned by [reserveDirect]. */
    fun advance(written: Int): A11BufferBuilder {
        NativeApi.builderAdvance(requireHandle(), written)
        return this
    }

    fun finish(): A11Buffer {
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        check(h != 0L) { "A11BufferBuilder is already finished or closed" }
        return A11Buffer(NativeApi.builderFinish(h))
    }

    /**
     * Commits, slices `[sliceOffset, sliceOffset + sliceLength)`, copies into [dst] at [dstOffset],
     * and releases all temporary native buffers in one JNI crossing, returning total committed
     * size.
     */
    fun finishSliceCopyTo(
        sliceOffset: Long,
        sliceLength: Long,
        dst: ByteArray,
        dstOffset: Int = 0,
        detach: Boolean = false,
    ): Long {
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        check(h != 0L) { "A11BufferBuilder is already finished or closed" }
        return NativeApi.builderFinishSliceCopyTo(
            h,
            sliceOffset,
            sliceLength,
            dst,
            dstOffset,
            detach,
        )
    }

    /**
     * Commits, slices `[sliceOffset, sliceOffset + sliceLength)`, copies into direct [dst] at
     * [dstOffset], and releases all temporary native buffers in one JNI crossing, returning total
     * committed size.
     */
    fun finishSliceCopyToDirect(
        sliceOffset: Long,
        sliceLength: Long,
        dst: ByteBuffer,
        dstOffset: Int = 0,
        detach: Boolean = false,
    ): Long {
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        check(h != 0L) { "A11BufferBuilder is already finished or closed" }
        return NativeApi.builderFinishSliceCopyToDirect(
            h,
            sliceOffset,
            sliceLength,
            dst,
            dstOffset,
            detach,
        )
    }

    override fun close() {
        if (handle == 0L) return
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        if (h != 0L) {
            NativeApi.builderRelease(h)
        }
    }

    companion object {
        private val HANDLE_UPDATER: AtomicLongFieldUpdater<A11BufferBuilder> =
            AtomicLongFieldUpdater.newUpdater(A11BufferBuilder::class.java, "handle")
    }
}
