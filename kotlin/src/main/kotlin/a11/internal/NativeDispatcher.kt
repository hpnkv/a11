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

package a11.internal

import a11.A11Exception
import a11.Action
import a11.Session
import a11.StatusCode
import a11.WireMessage
import a11.WireStream
import java.util.concurrent.CompletableFuture
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.locks.ReentrantLock
import kotlin.coroutines.resumeWithException
import kotlinx.coroutines.CancellableContinuation
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.DelicateCoroutinesApi
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.suspendCancellableCoroutine

internal data class CompletedEvent(
    val resultKind: Long,
    val errorHandle: Long,
    val scalarI64: Long,
    val handle: Long,
    val present: Boolean,
)

internal fun interface OpWaiter {
    fun onComplete(
        resultKind: Long,
        errorHandle: Long,
        scalarI64: Long,
        handle: Long,
        present: Boolean,
    )
}

internal fun interface HostInvocationDispatcher {
    fun dispatch(invocationHandle: Long)
}

internal fun interface HostCallbackDispatcher {
    fun dispatch(callHandle: Long, hasMessage: Boolean)
}

/**
 * Private process-wide native completion and inbound-invocation dispatcher.
 *
 * Lazily starts one daemon pump thread on the first pending async operation or host handler
 * registration, keeping JNI calls off A11 fiber stacks without exposing an attachment handle in the
 * public API.
 */
internal object NativeDispatcher {
    private val nextToken = AtomicLong(1L)
    private val waiters = ConcurrentHashMap<Long, OpWaiter>()
    private val handlers = ConcurrentHashMap<Long, HostInvocationDispatcher>()
    private val callbacks = ConcurrentHashMap<Long, HostCallbackDispatcher>()
    private val scratchOutTls = ThreadLocal.withInitial { LongArray(4) }
    private val scratchHandlesTls = ThreadLocal.withInitial { LongArray(64) }

    val defaultCallbackScope: CoroutineScope = CoroutineScope(SupervisorJob() + Dispatchers.Default)

    private val queueHandle: Long by lazy {
        NativeApi.ensureLoaded()
        val h = NativeApi.attachmentCreate(4096L, 1024L)
        Thread({ runPump(h) }, "a11-event-pump").apply {
            isDaemon = true
            start()
        }
        h
    }

    val rawHandle: Long
        get() = queueHandle

    /** Returns a per-thread 4-element scratch array for zero-allocation native `*Start` calls. */
    fun scratchOut(): LongArray = scratchOutTls.get()!!

    /** Returns a per-thread 64-element scratch handle array for batched chunk ops. */
    fun scratchHandles(): LongArray = scratchHandlesTls.get()!!

    fun allocateHandlerToken(dispatcher: HostInvocationDispatcher): Long {
        val token = nextToken.getAndIncrement()
        handlers[token] = dispatcher
        return token
    }

    fun removeHandlerToken(token: Long) {
        handlers.remove(token)
    }

    fun allocateCallbackToken(dispatcher: HostCallbackDispatcher): Long {
        val token = nextToken.getAndIncrement()
        callbacks[token] = dispatcher
        return token
    }

    fun removeCallbackToken(token: Long) {
        if (token != 0L) {
            callbacks.remove(token)
        }
    }

    private fun runPump(handle: Long) {
        val batchSize = 64
        val buf = LongArray(batchSize * 8)
        while (true) {
            val count =
                try {
                    NativeApi.attachmentTakeBatch(handle, buf, batchSize, 50_000_000L)
                } catch (_: Throwable) {
                    break
                }
            for (i in 0 until count) {
                val base = i * 8
                val kind = buf[base + 0]
                val resultKind = buf[base + 1]
                val token = buf[base + 2]
                val errorHandle = buf[base + 4]
                val scalarI64 = buf[base + 5]
                val evHandle = buf[base + 6]
                val present = buf[base + 7] != 0L
                when (kind) {
                    NativeApi.EVENT_OP_COMPLETE -> {
                        val cb = waiters.remove(token)
                        if (cb != null) {
                            cb.onComplete(resultKind, errorHandle, scalarI64, evHandle, present)
                        } else {
                            releaseUnclaimedRaw(resultKind, errorHandle, evHandle)
                        }
                    }
                    NativeApi.EVENT_HANDLER_INVOKE -> {
                        val dispatcher = handlers[token]
                        if (dispatcher != null && evHandle != 0L) {
                            dispatcher.dispatch(evHandle)
                        } else if (evHandle != 0L) {
                            NativeApi.invocationRelease(evHandle)
                        }
                        if (errorHandle != 0L) NativeApi.statusRelease(errorHandle)
                    }
                    NativeApi.EVENT_CALLBACK_INVOKE -> {
                        val dispatcher = callbacks[token]
                        if (dispatcher != null && evHandle != 0L) {
                            dispatcher.dispatch(evHandle, present)
                        } else if (evHandle != 0L) {
                            NativeApi.callbackRelease(evHandle)
                        }
                        if (errorHandle != 0L) NativeApi.statusRelease(errorHandle)
                    }
                    NativeApi.EVENT_HANDLER_DESTROY -> {
                        handlers.remove(token)
                        callbacks.remove(token)
                        if (errorHandle != 0L) NativeApi.statusRelease(errorHandle)
                    }
                    NativeApi.EVENT_ATTACHMENT_SHUTDOWN -> {
                        if (errorHandle != 0L) NativeApi.statusRelease(errorHandle)
                        return
                    }
                }
            }
        }
    }

    fun releaseUnclaimedRaw(resultKind: Long, errorHandle: Long, handle: Long) {
        if (errorHandle != 0L) NativeApi.statusRelease(errorHandle)
        if (handle != 0L) {
            when (resultKind) {
                NativeApi.RESULT_OPTIONAL_HANDLE -> NativeApi.chunkRelease(handle)
                NativeApi.RESULT_STATUS_VALUE -> NativeApi.statusRelease(handle)
                NativeApi.RESULT_SEMAPHORE_PERMIT -> NativeApi.semaphorePermitRelease(handle)
                NativeApi.RESULT_HTTP2_CLIENT -> NativeApi.http2ClientRelease(handle)
            }
        }
    }

    fun releaseUnclaimed(ev: CompletedEvent) =
        releaseUnclaimedRaw(ev.resultKind, ev.errorHandle, ev.handle)

    /**
     * Bridges a pending native op handle to a [CompletableFuture] without blocking in JNI.
     *
     * Calling [CompletableFuture.get] or [CompletableFuture.join] from a JDK 21 virtual thread
     * unmounts the virtual thread cleanly off its carrier OS thread without carrier pinning.
     */
    fun <T> opToCompletableFuture(
        opHandle: Long,
        onCancelOp: Boolean = true,
        decode: (CompletedEvent) -> T,
        releaseDecoded: (T) -> Unit = {},
    ): CompletableFuture<T> {
        val future = CompletableFuture<T>()
        val token = nextToken.getAndIncrement()
        val opLock = ReentrantLock()
        var opReleased = false

        fun releaseOpOnce() {
            opLock.lock()
            try {
                if (!opReleased) {
                    opReleased = true
                    NativeApi.opRelease(opHandle)
                }
            } finally {
                opLock.unlock()
            }
        }

        waiters[token] = OpWaiter { resultKind, errorHandle, scalarI64, handle, present ->
            try {
                if (errorHandle != 0L) {
                    val code = NativeApi.statusCode(errorHandle)
                    val msg = NativeApi.statusMessage(errorHandle)
                    NativeApi.statusRelease(errorHandle)
                    if (handle != 0L) {
                        releaseUnclaimedRaw(resultKind, 0L, handle)
                    }
                    future.completeExceptionally(A11Exception(code, msg))
                } else {
                    val ev = CompletedEvent(resultKind, 0L, scalarI64, handle, present)
                    val value = decode(ev)
                    if (!future.complete(value)) {
                        releaseDecoded(value)
                    }
                }
            } finally {
                releaseOpOnce()
            }
        }

        future.whenComplete { _, ex ->
            if (ex is java.util.concurrent.CancellationException) {
                waiters.remove(token)
                opLock.lock()
                try {
                    if (!opReleased) {
                        if (onCancelOp) {
                            runCatching { NativeApi.opCancel(opHandle) }
                        }
                        opReleased = true
                        NativeApi.opRelease(opHandle)
                    }
                } finally {
                    opLock.unlock()
                }
            }
        }

        try {
            NativeApi.opObserve(opHandle, rawHandle, token, 0L)
        } catch (t: Throwable) {
            waiters.remove(token)
            releaseOpOnce()
            future.completeExceptionally(t)
        }
        return future
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    suspend fun <T> awaitOp(
        opHandle: Long,
        onCancelOp: Boolean = true,
        decode: (CompletedEvent) -> T,
        releaseDecoded: (T) -> Unit = {},
    ): T {
        val token = nextToken.getAndIncrement()
        try {
            return suspendCancellableCoroutine { cont: CancellableContinuation<T> ->
                waiters[token] = OpWaiter { resultKind, errorHandle, scalarI64, handle, present ->
                    if (errorHandle != 0L) {
                        val code = NativeApi.statusCode(errorHandle)
                        val msg = NativeApi.statusMessage(errorHandle)
                        NativeApi.statusRelease(errorHandle)
                        if (handle != 0L) {
                            releaseUnclaimedRaw(resultKind, 0L, handle)
                        }
                        cont.resumeWithException(A11Exception(code, msg))
                    } else {
                        val ev = CompletedEvent(resultKind, 0L, scalarI64, handle, present)
                        val value = decode(ev)
                        cont.resume(value) { _, v, _ -> releaseDecoded(v) }
                    }
                }
                cont.invokeOnCancellation {
                    waiters.remove(token)
                    if (onCancelOp) {
                        NativeApi.opCancel(opHandle)
                    }
                }
                NativeApi.opObserve(opHandle, rawHandle, token, 0L)
            }
        } finally {
            NativeApi.opRelease(opHandle)
        }
    }

    private class VoidOpWaiter(
        private val cont: CancellableContinuation<Unit>,
        private val token: Long,
        private val opHandle: Long,
    ) : OpWaiter, (Throwable?) -> Unit {
        override fun onComplete(
            resultKind: Long,
            errorHandle: Long,
            scalarI64: Long,
            handle: Long,
            present: Boolean,
        ) {
            if (errorHandle != 0L) {
                val code = NativeApi.statusCode(errorHandle)
                val msg = NativeApi.statusMessage(errorHandle)
                NativeApi.statusRelease(errorHandle)
                if (handle != 0L) {
                    releaseUnclaimedRaw(resultKind, 0L, handle)
                }
                cont.resumeWithException(A11Exception(code, msg))
            } else {
                cont.resumeWith(Result.success(Unit))
            }
        }

        override fun invoke(cause: Throwable?) {
            waiters.remove(token)
            NativeApi.opCancel(opHandle)
        }
    }

    suspend fun awaitVoidOp(opHandle: Long) {
        val token = nextToken.getAndIncrement()
        try {
            suspendCancellableCoroutine<Unit> { cont ->
                val w = VoidOpWaiter(cont, token, opHandle)
                waiters[token] = w
                cont.invokeOnCancellation(w)
                NativeApi.opObserve(opHandle, rawHandle, token, 0L)
            }
        } finally {
            NativeApi.opRelease(opHandle)
        }
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    private class OptionalChunkWaiter(
        private val cont: CancellableContinuation<Long>,
        private val token: Long,
        private val opHandle: Long,
    ) : OpWaiter, (Throwable?) -> Unit {
        override fun onComplete(
            resultKind: Long,
            errorHandle: Long,
            scalarI64: Long,
            handle: Long,
            present: Boolean,
        ) {
            if (errorHandle != 0L) {
                val code = NativeApi.statusCode(errorHandle)
                val msg = NativeApi.statusMessage(errorHandle)
                NativeApi.statusRelease(errorHandle)
                if (handle != 0L) {
                    releaseUnclaimedRaw(resultKind, 0L, handle)
                }
                cont.resumeWithException(A11Exception(code, msg))
            } else {
                val h = if (present) handle else 0L
                cont.resume(h) { _, v, _ -> if (v != 0L) NativeApi.chunkRelease(v) }
            }
        }

        override fun invoke(cause: Throwable?) {
            waiters.remove(token)
            NativeApi.opCancel(opHandle)
        }
    }

    /** Awaits an optional chunk op and returns the raw chunk handle, or `0L` on EOF. */
    suspend fun awaitOptionalChunkHandle(opHandle: Long): Long {
        val token = nextToken.getAndIncrement()
        try {
            return suspendCancellableCoroutine { cont ->
                val w = OptionalChunkWaiter(cont, token, opHandle)
                waiters[token] = w
                cont.invokeOnCancellation(w)
                NativeApi.opObserve(opHandle, rawHandle, token, 0L)
            }
        } finally {
            NativeApi.opRelease(opHandle)
        }
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    private class StatusHandleWaiter(
        private val cont: CancellableContinuation<Long>,
        private val token: Long,
        private val opHandle: Long,
    ) : OpWaiter, (Throwable?) -> Unit {
        override fun onComplete(
            resultKind: Long,
            errorHandle: Long,
            scalarI64: Long,
            handle: Long,
            present: Boolean,
        ) {
            if (errorHandle != 0L) {
                val code = NativeApi.statusCode(errorHandle)
                val msg = NativeApi.statusMessage(errorHandle)
                NativeApi.statusRelease(errorHandle)
                if (handle != 0L) {
                    releaseUnclaimedRaw(resultKind, 0L, handle)
                }
                cont.resumeWithException(A11Exception(code, msg))
            } else {
                cont.resume(handle) { _, v, _ -> if (v != 0L) NativeApi.statusRelease(v) }
            }
        }

        override fun invoke(cause: Throwable?) {
            waiters.remove(token)
            NativeApi.opCancel(opHandle)
        }
    }

    /** Awaits a status-value op and returns the raw status handle (or `0L` for OK). */
    suspend fun awaitStatusHandle(opHandle: Long): Long {
        val token = nextToken.getAndIncrement()
        try {
            return suspendCancellableCoroutine { cont ->
                val w = StatusHandleWaiter(cont, token, opHandle)
                waiters[token] = w
                cont.invokeOnCancellation(w)
                NativeApi.opObserve(opHandle, rawHandle, token, 0L)
            }
        } finally {
            NativeApi.opRelease(opHandle)
        }
    }

    @OptIn(DelicateCoroutinesApi::class)
    fun launchInvocation(
        scope: CoroutineScope,
        invocationHandle: Long,
        handler: suspend (Action) -> Unit,
    ) {
        // Atomic start guarantees the finally block settles the native promise even if the scope
        // is already cancelled before the first coroutine instruction runs.
        scope.launch(start = CoroutineStart.ATOMIC) {
            val actionPtr = NativeApi.invocationActionHandle(invocationHandle)
            var code = StatusCode.OK.rawValue
            var msg = ""
            try {
                Action.owned(actionPtr).use { action -> handler(action) }
            } catch (c: CancellationException) {
                code = StatusCode.CANCELLED.rawValue
                msg = c.message ?: "handler cancelled"
                throw c
            } catch (e: A11Exception) {
                code = e.rawCode
                msg = e.message
            } catch (t: Throwable) {
                code = StatusCode.INTERNAL.rawValue
                msg = t.message ?: t.javaClass.simpleName
            } finally {
                NativeApi.invocationCompleteAndRelease(invocationHandle, code, msg)
            }
        }
    }

    @OptIn(DelicateCoroutinesApi::class)
    private fun launchCallback(scope: CoroutineScope, callHandle: Long, block: suspend () -> Unit) {
        // Atomic start guarantees the finally block settles the native promise even if the scope
        // is already cancelled before the first coroutine instruction runs.
        scope.launch(start = CoroutineStart.ATOMIC) {
            var code = StatusCode.OK.rawValue
            var msg = ""
            try {
                block()
            } catch (c: CancellationException) {
                code = StatusCode.CANCELLED.rawValue
                msg = c.message ?: "callback cancelled"
                throw c
            } catch (e: A11Exception) {
                code = e.rawCode
                msg = e.message
            } catch (t: Throwable) {
                code = StatusCode.INTERNAL.rawValue
                msg = t.message ?: t.javaClass.simpleName
            } finally {
                try {
                    NativeApi.callbackComplete(callHandle, code, msg)
                } finally {
                    NativeApi.callbackRelease(callHandle)
                }
            }
        }
    }

    fun registerWireMessageCallback(
        scope: CoroutineScope,
        onMessage: (suspend (WireMessage?) -> Unit)?,
    ): Long {
        if (onMessage == null) return 0L
        return allocateCallbackToken { callHandle, hasMessage ->
            launchCallback(scope, callHandle) {
                if (hasMessage) {
                    val msgPtr = NativeApi.callbackTakeMessage(callHandle)
                    if (msgPtr != 0L) {
                        WireMessage(msgPtr).use { msg -> onMessage(msg) }
                    } else {
                        onMessage(null)
                    }
                } else {
                    onMessage(null)
                }
            }
        }
    }

    fun registerDoneCallback(scope: CoroutineScope, onDone: (suspend () -> Unit)?): Long {
        if (onDone == null) return 0L
        return allocateCallbackToken { callHandle, _ ->
            launchCallback(scope, callHandle) { onDone() }
        }
    }

    fun registerStreamCallback(
        scope: CoroutineScope,
        onStream: suspend (WireStream) -> Unit,
    ): Long = allocateCallbackToken { callHandle, _ ->
        launchCallback(scope, callHandle) {
            val streamPtr = NativeApi.callbackTakeStream(callHandle)
            check(streamPtr != 0L) { "callback missing WireStream handle" }
            WireStream(streamPtr).use { stream -> onStream(stream) }
        }
    }

    fun registerSessionStreamMessageCallback(
        scope: CoroutineScope,
        onMessage: (suspend (Session, WireStream, WireMessage?) -> Unit)?,
    ): Long {
        if (onMessage == null) return 0L
        return allocateCallbackToken { callHandle, hasMessage ->
            launchCallback(scope, callHandle) {
                val sessPtr = NativeApi.callbackTakeSession(callHandle)
                val streamPtr = NativeApi.callbackTakeStream(callHandle)
                val msgPtr = if (hasMessage) NativeApi.callbackTakeMessage(callHandle) else 0L
                check(sessPtr != 0L && streamPtr != 0L) {
                    "callback missing Session or WireStream handle"
                }
                Session(sessPtr).use { session ->
                    WireStream(streamPtr).use { stream ->
                        if (msgPtr != 0L) {
                            WireMessage(msgPtr).use { msg -> onMessage(session, stream, msg) }
                        } else {
                            onMessage(session, stream, null)
                        }
                    }
                }
            }
        }
    }

    fun registerSessionStreamDoneCallback(
        scope: CoroutineScope,
        onDone: (suspend (Session, WireStream) -> Unit)?,
    ): Long {
        if (onDone == null) return 0L
        return allocateCallbackToken { callHandle, _ ->
            launchCallback(scope, callHandle) {
                val sessPtr = NativeApi.callbackTakeSession(callHandle)
                val streamPtr = NativeApi.callbackTakeStream(callHandle)
                check(sessPtr != 0L && streamPtr != 0L) {
                    "callback missing Session or WireStream handle"
                }
                Session(sessPtr).use { session ->
                    WireStream(streamPtr).use { stream -> onDone(session, stream) }
                }
            }
        }
    }

    fun registerServiceConnectionCallback(
        scope: CoroutineScope,
        onConnection: (suspend (Session, WireStream) -> Unit)?,
    ): Long {
        if (onConnection == null) return 0L
        return allocateCallbackToken { callHandle, _ ->
            launchCallback(scope, callHandle) {
                val sessPtr = NativeApi.callbackTakeSession(callHandle)
                val streamPtr = NativeApi.callbackTakeStream(callHandle)
                check(sessPtr != 0L && streamPtr != 0L) {
                    "callback missing Session or WireStream handle"
                }
                Session(sessPtr).use { session ->
                    WireStream(streamPtr).use { stream -> onConnection(session, stream) }
                }
            }
        }
    }
}
