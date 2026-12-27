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

/** Runtime introspection and cooperative timer helpers over the native A11 scheduler. */
object A11Runtime {
    /** Returns true when the calling OS thread is currently executing inside an A11 fiber. */
    fun onFiber(): Boolean {
        NativeApi.ensureLoaded()
        return NativeApi.runtimeOnFiber()
    }

    /** Returns total live native C ABI handle count for leak verification. */
    fun liveHandleCount(): Long {
        NativeApi.ensureLoaded()
        return NativeApi.liveHandleCount()
    }

    /** Suspends cooperatively on the native scheduler for [delayNanos] nanoseconds. */
    suspend fun sleepNanos(delayNanos: Long, cancelSource: CancellationSource? = null) {
        NativeApi.ensureLoaded()
        val out = NativeDispatcher.scratchOut()
        NativeApi.sleepOpStart(delayNanos, cancelSource?.rawHandle ?: 0L, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }
}

/** Cooperative cancellation source backed by `a11_cancellation_source_t`. */
class CancellationSource private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.cancelSourceRelease(it) }

    constructor() : this(createRaw(0L))

    internal val rawHandle: Long
        get() = owned.require()

    val isCancelled: Boolean
        get() = NativeApi.cancelSourceIsCancelled(owned.require())

    fun cancel(code: StatusCode = StatusCode.CANCELLED, reason: String = "") {
        NativeApi.cancelSourceCancel(owned.require(), code.rawValue, reason)
    }

    override fun close() = owned.close()

    companion object {
        private fun createRaw(parent: Long): Long {
            NativeApi.ensureLoaded()
            return NativeApi.cancelSourceCreate(parent)
        }

        fun create(): CancellationSource = CancellationSource(createRaw(0L))

        fun linkedTo(parent: CancellationSource): CancellationSource =
            CancellationSource(createRaw(parent.rawHandle))
    }
}

/** Fixed OS worker pool backed by `a11_blocking_pool_t`. */
class BlockingPool private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.blockingPoolRelease(it) }

    constructor(workers: Int = 2, queueCapacity: Int = 64) : this(createRaw(workers, queueCapacity))

    val concurrency: Long
        get() = NativeApi.blockingPoolConcurrency(owned.require())

    fun waitIdle() = NativeApi.blockingPoolWaitIdle(owned.require())

    override fun close() = owned.close()

    companion object {
        private fun createRaw(workers: Int, queueCapacity: Int): Long {
            NativeApi.ensureLoaded()
            return NativeApi.blockingPoolCreate(workers.toLong(), queueCapacity.toLong())
        }

        fun create(workers: Int = 2, queueCapacity: Int = 64): BlockingPool =
            BlockingPool(workers, queueCapacity)
    }
}

/** Stackless FIFO serializer backed by `a11_strand_t`. */
class Strand private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.strandRelease(it) }

    constructor(maxBatchPerTurn: Int = 64) : this(createRaw(maxBatchPerTurn))

    val isClosed: Boolean
        get() = NativeApi.strandIsClosed(owned.require())

    suspend fun drain() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.strandDrainStart(owned.require(), out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    fun close(reason: Status) {
        NativeApi.strandClose(owned.require(), reason.code.rawValue, reason.message)
    }

    override fun close() = owned.close()

    companion object {
        private fun createRaw(maxBatchPerTurn: Int): Long {
            NativeApi.ensureLoaded()
            return NativeApi.strandCreate(maxBatchPerTurn.toLong())
        }

        fun create(maxBatchPerTurn: Int = 64): Strand = Strand(maxBatchPerTurn)
    }
}

/** Failure policy for [TaskGroup]. */
enum class TaskGroupPolicy(val rawValue: Int) {
    RUN_TO_COMPLETION(0),
    FAIL_FAST(1),
}

/** Structured concurrency group backed by `a11_task_group_t`. */
class TaskGroup private constructor(val policy: TaskGroupPolicy, raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.taskGroupRelease(it) }

    constructor(
        policy: TaskGroupPolicy = TaskGroupPolicy.RUN_TO_COMPLETION
    ) : this(policy, createRaw(policy))

    val activeCount: Long
        get() = NativeApi.taskGroupActiveCount(owned.require())

    fun seal() = NativeApi.taskGroupSeal(owned.require())

    fun cancelAll() = NativeApi.taskGroupCancelAll(owned.require())

    suspend fun drain() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.taskGroupDrainStart(owned.require(), out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    override fun close() = owned.close()

    companion object {
        private fun createRaw(policy: TaskGroupPolicy): Long {
            NativeApi.ensureLoaded()
            return NativeApi.taskGroupCreate(policy.rawValue)
        }

        fun create(policy: TaskGroupPolicy = TaskGroupPolicy.RUN_TO_COMPLETION): TaskGroup =
            TaskGroup(policy)
    }
}

/** Owned permit acquired from a [Semaphore], backed by `a11_semaphore_permit_t`. */
class SemaphorePermit internal constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.semaphorePermitRelease(it) }

    val held: Boolean
        get() = NativeApi.semaphorePermitHeld(owned.require())

    val count: Long
        get() = NativeApi.semaphorePermitCount(owned.require())

    fun release() = NativeApi.semaphorePermitReleasePermit(owned.require())

    override fun close() = owned.close()
}

/** Counting async semaphore backed by `a11_semaphore_t`. */
class Semaphore(capacity: Long) : AutoCloseable {
    private val owned: NativeCleaner.OwnedHandle

    init {
        NativeApi.ensureLoaded()
        owned =
            NativeCleaner.own(this, NativeApi.semaphoreCreate(capacity)) {
                NativeApi.semaphoreRelease(it)
            }
    }

    internal val rawHandle: Long
        get() = owned.require()

    val capacity: Long
        get() = NativeApi.semaphoreCapacity(owned.require())

    val available: Long
        get() = NativeApi.semaphoreAvailable(owned.require())

    fun tryAcquire(count: Long = 1L): SemaphorePermit? {
        val h = NativeApi.semaphoreTryAcquire(owned.require(), count)
        return if (h == 0L) null else SemaphorePermit(h)
    }

    suspend fun acquire(count: Long = 1L): SemaphorePermit {
        val out = NativeDispatcher.scratchOut()
        NativeApi.semaphoreAcquireStart(owned.require(), count, out)
        val state = out[0]
        val opHandle = out[1]
        val permitHandle = out[2]
        return when (state) {
            NativeApi.START_READY_OK -> SemaphorePermit(permitHandle)
            NativeApi.START_PENDING ->
                NativeDispatcher.awaitOp(
                    opHandle = opHandle,
                    decode = { ev -> SemaphorePermit(ev.handle) },
                    releaseDecoded = { permit -> permit.close() },
                )
            else -> throw A11Exception(StatusCode.INTERNAL.rawValue, "unexpected start state")
        }
    }

    override fun close() = owned.close()

    companion object {
        fun create(capacity: Long): Semaphore = Semaphore(capacity)
    }
}

/** One-shot async notification backed by `a11_notification_t`. */
class Notification private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.notificationRelease(it) }
    @Volatile private var notifiedLocal = false

    constructor() : this(createRaw())

    internal val rawHandle: Long
        get() = owned.require()

    val hasBeenNotified: Boolean
        get() {
            if (notifiedLocal) return true
            val v = NativeApi.notificationHasBeenNotified(owned.require())
            if (v) notifiedLocal = true
            return v
        }

    /** Non-suspending fast check returning true once this notification has been signalled. */
    fun tryWait(): Boolean = hasBeenNotified

    @JvmName("notifySignal")
    fun notify(): Boolean {
        val first = NativeApi.notificationNotify(owned.require())
        notifiedLocal = true
        return first
    }

    /**
     * Suspends until notified, cancelled, or [deadlineNanos] (Unix epoch nanos, or `-1L` for no
     * deadline) expires.
     */
    suspend fun wait(deadlineNanos: Long = -1L, cancelSource: CancellationSource? = null) {
        if (notifiedLocal || hasBeenNotified) return
        val out = NativeDispatcher.scratchOut()
        NativeApi.notificationWaitStart(
            owned.require(),
            deadlineNanos,
            cancelSource?.rawHandle ?: 0L,
            out,
        )
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
        notifiedLocal = true
    }

    override fun close() = owned.close()

    companion object {
        private fun createRaw(): Long {
            NativeApi.ensureLoaded()
            return NativeApi.notificationCreate()
        }

        fun create(): Notification = Notification()
    }
}
