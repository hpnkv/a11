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
import a11.internal.CompletedEvent
import a11.internal.NativeApi
import a11.internal.NativeDispatcher
import java.util.concurrent.CompletableFuture
import kotlinx.coroutines.CoroutineScope

/**
 * Unpinned [CompletableFuture] interop for Java callers and JDK 21 virtual threads.
 *
 * Each helper translates a native non-blocking start call directly into a [CompletableFuture]
 * resolved by the internal native event pump, so calling [CompletableFuture.get] or
 * [CompletableFuture.join] on a JDK 21 virtual thread unmounts cleanly without carrier pinning.
 */
object A11Async {
    internal fun <T> startToCompletableFuture(
        start: (LongArray) -> Unit,
        onReady: (LongArray) -> T,
        decode: (CompletedEvent) -> T,
        releaseDecoded: (T) -> Unit = {},
        onCancelOp: Boolean = true,
    ): CompletableFuture<T> {
        val out = NativeDispatcher.scratchOut()
        try {
            start(out)
        } catch (t: Throwable) {
            return CompletableFuture<T>().apply { completeExceptionally(t) }
        }
        return when (out[0]) {
            NativeApi.START_READY_OK -> CompletableFuture.completedFuture(onReady(out))
            NativeApi.START_PENDING ->
                NativeDispatcher.opToCompletableFuture(
                    opHandle = out[1],
                    onCancelOp = onCancelOp,
                    decode = decode,
                    releaseDecoded = releaseDecoded,
                )
            else ->
                CompletableFuture<T>().apply {
                    completeExceptionally(
                        A11Exception(StatusCode.INTERNAL.rawValue, "unexpected start state")
                    )
                }
        }
    }

    /** Convenience helper for awaiting a [CompletableFuture] from a virtual thread. */
    fun <T> awaitCompletableFuture(future: CompletableFuture<T>): T = future.get()
}

fun A11Runtime.sleepNanosAsync(
    delayNanos: Long,
    cancelSource: CancellationSource? = null,
): CompletableFuture<Unit> {
    NativeApi.ensureLoaded()
    return A11Async.startToCompletableFuture(
        start = { out -> NativeApi.sleepOpStart(delayNanos, cancelSource?.rawHandle ?: 0L, out) },
        onReady = { Unit },
        decode = { Unit },
    )
}

fun AsyncNode.putBytesAsync(
    data: ByteArray,
    mimetype: String = "application/octet-stream",
    finalChunk: Boolean = false,
): CompletableFuture<Unit> =
    A11Async.startToCompletableFuture(
        start = { out -> NativeApi.nodePutBytesStart(rawHandle, data, mimetype, finalChunk, out) },
        onReady = { Unit },
        decode = { Unit },
    )

fun AsyncNode.finalizeStreamAsync(
    wait: Boolean = true,
    closeWriter: Boolean = true,
): CompletableFuture<Unit> =
    A11Async.startToCompletableFuture(
        start = { out -> NativeApi.nodeFinalizeStart(rawHandle, wait, closeWriter, out) },
        onReady = { Unit },
        decode = { Unit },
    )

fun AsyncNode.nextChunkAsync(timeoutNanos: Long = -1L): CompletableFuture<ReadResult<Chunk>> =
    A11Async.startToCompletableFuture(
        start = { out -> NativeApi.nodeNextChunkStart(rawHandle, timeoutNanos, out) },
        onReady = { out ->
            if (out[3] != 0L && out[2] != 0L) ReadResult.Item(Chunk(out[2])) else ReadResult.End
        },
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

fun Semaphore.acquireAsync(count: Long = 1L): CompletableFuture<SemaphorePermit> =
    A11Async.startToCompletableFuture(
        start = { out -> NativeApi.semaphoreAcquireStart(rawHandle, count, out) },
        onReady = { out -> SemaphorePermit(out[2]) },
        decode = { ev -> SemaphorePermit(ev.handle) },
        releaseDecoded = { permit -> permit.close() },
    )

fun Notification.waitAsync(
    deadlineNanos: Long = -1L,
    cancelSource: CancellationSource? = null,
): CompletableFuture<Unit> {
    if (hasBeenNotified) return CompletableFuture.completedFuture(Unit)
    return A11Async.startToCompletableFuture(
        start = { out ->
            NativeApi.notificationWaitStart(
                rawHandle,
                deadlineNanos,
                cancelSource?.rawHandle ?: 0L,
                out,
            )
        },
        onReady = { Unit },
        decode = { Unit },
    )
}

fun A11Flow.runAsync(
    sourceText: String,
    sourceName: String = "<memory>",
    registry: ActionRegistry? = null,
    rootDir: String = "",
    writable: Boolean = false,
    dispatchStream: WireStream? = null,
    session: Session? = null,
    timeoutNanos: Long = 0L,
): CompletableFuture<Long> {
    NativeApi.ensureLoaded()
    return A11Async.startToCompletableFuture(
        start = { out ->
            NativeApi.flowRunStart(
                sourceText,
                sourceName,
                registry?.rawHandle ?: 0L,
                rootDir,
                writable,
                dispatchStream?.rawHandle ?: 0L,
                session?.rawHandle ?: 0L,
                timeoutNanos,
                out,
            )
        },
        onReady = { out -> out[2] },
        decode = { ev -> ev.scalarI64 },
    )
}

fun Http2Client.Companion.connectAsync(
    url: String,
    protocolPreference: HttpProtocolPreference = HttpProtocolPreference.AUTO,
    caPemFile: String = "",
    verifyPeer: Boolean = true,
): CompletableFuture<Http2Client> {
    NativeApi.ensureLoaded()
    return A11Async.startToCompletableFuture(
        start = { out ->
            NativeApi.http2ClientConnectStart(
                url,
                protocolPreference.rawValue,
                caPemFile,
                verifyPeer,
                out,
            )
        },
        onReady = { out -> Http2Client(out[2]) },
        decode = { ev -> Http2Client(ev.handle) },
        releaseDecoded = { client -> client.close() },
    )
}

fun WireStream.startAsync(
    onMessage: (suspend (WireMessage?) -> Unit)? = null,
    onDone: (suspend () -> Unit)? = null,
    scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
): CompletableFuture<Unit> {
    val msgToken = NativeDispatcher.registerWireMessageCallback(scope, onMessage)
    val doneToken = NativeDispatcher.registerDoneCallback(scope, onDone)
    val att = if (msgToken != 0L || doneToken != 0L) NativeDispatcher.rawHandle else 0L
    return A11Async.startToCompletableFuture(
        start = { out ->
            try {
                NativeApi.wireStreamStartStart(rawHandle, att, msgToken, doneToken, out)
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(msgToken)
                NativeDispatcher.removeCallbackToken(doneToken)
                throw t
            }
        },
        onReady = { Unit },
        decode = { Unit },
    )
}

fun WireStream.acceptAsync(
    onMessage: (suspend (WireMessage?) -> Unit)? = null,
    onDone: (suspend () -> Unit)? = null,
    scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
): CompletableFuture<Unit> {
    val msgToken = NativeDispatcher.registerWireMessageCallback(scope, onMessage)
    val doneToken = NativeDispatcher.registerDoneCallback(scope, onDone)
    val att = if (msgToken != 0L || doneToken != 0L) NativeDispatcher.rawHandle else 0L
    return A11Async.startToCompletableFuture(
        start = { out ->
            try {
                NativeApi.wireStreamAcceptStart(rawHandle, att, msgToken, doneToken, out)
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(msgToken)
                NativeDispatcher.removeCallbackToken(doneToken)
                throw t
            }
        },
        onReady = { Unit },
        decode = { Unit },
    )
}

fun WireStream.drainOutgoingAsync(): CompletableFuture<Unit> =
    A11Async.startToCompletableFuture(
        start = { out -> NativeApi.wireStreamDrainOutgoingStart(rawHandle, out) },
        onReady = { Unit },
        decode = { Unit },
    )

fun Session.dispatchWireMessageAsync(
    stream: WireStream?,
    message: WireMessage,
): CompletableFuture<Unit> =
    A11Async.startToCompletableFuture(
        start = { out ->
            NativeApi.sessionDispatchWireMessageStart(
                rawHandle,
                message.rawHandle,
                stream?.rawHandle ?: 0L,
                out,
            )
        },
        onReady = { Unit },
        decode = { Unit },
    )

fun Session.dispatchWireMessageAsync(
    message: WireMessage,
    stream: WireStream? = null,
): CompletableFuture<Unit> = dispatchWireMessageAsync(stream, message)
