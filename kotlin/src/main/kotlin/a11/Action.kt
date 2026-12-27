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
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLongFieldUpdater
import kotlinx.coroutines.CoroutineScope

/** Schema describing an A11 action's typed input and output ports. */
class ActionSchema internal constructor(val name: String, raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.schemaRelease(it) }

    internal val rawHandle: Long
        get() = owned.require()

    override fun close() = owned.close()

    class Builder(private val name: String, private val description: String = "") {
        private val inputs = mutableListOf<PortDef>()
        private val outputs = mutableListOf<PortDef>()

        private data class PortDef(
            val name: String,
            val type: String,
            val required: Boolean,
            val unary: Boolean,
        )

        fun input(
            name: String,
            type: String = "bytes",
            required: Boolean = true,
            unary: Boolean = false,
        ): Builder {
            inputs.add(PortDef(name, type, required, unary))
            return this
        }

        fun output(
            name: String,
            type: String = "bytes",
            required: Boolean = true,
            unary: Boolean = false,
        ): Builder {
            outputs.add(PortDef(name, type, required, unary))
            return this
        }

        fun build(): ActionSchema {
            NativeApi.ensureLoaded()
            val raw = NativeApi.schemaCreate(name, description)
            try {
                for (p in inputs) {
                    NativeApi.schemaAddInput(raw, p.name, p.type, p.required, p.unary)
                }
                for (p in outputs) {
                    NativeApi.schemaAddOutput(raw, p.name, p.type, p.required, p.unary)
                }
                return ActionSchema(name, raw)
            } catch (t: Throwable) {
                NativeApi.schemaRelease(raw)
                throw t
            }
        }
    }
}

/** Catalogue mapping action names to schemas and suspending Kotlin handlers. */
class ActionRegistry : AutoCloseable {
    private val owned: NativeCleaner.OwnedHandle
    private val tokensByName = ConcurrentHashMap<String, Long>()

    init {
        NativeApi.ensureLoaded()
        owned =
            NativeCleaner.own(this, NativeApi.registryCreate()) { NativeApi.registryRelease(it) }
    }

    internal val rawHandle: Long
        get() = owned.require()

    fun register(schema: ActionSchema, scope: CoroutineScope, handler: suspend (Action) -> Unit) {
        val token =
            NativeDispatcher.allocateHandlerToken { invocationHandle ->
                NativeDispatcher.launchInvocation(scope, invocationHandle, handler)
            }
        try {
            NativeApi.registryRegisterHost(
                owned.require(),
                schema.rawHandle,
                NativeDispatcher.rawHandle,
                token,
            )
            tokensByName.put(schema.name, token)?.let { old ->
                NativeDispatcher.removeHandlerToken(old)
            }
        } catch (t: Throwable) {
            NativeDispatcher.removeHandlerToken(token)
            throw t
        }
    }

    fun registerFlowStdlib(rootDir: String = "", writable: Boolean = false) {
        NativeApi.registryRegisterFlowStdlib(owned.require(), rootDir, writable)
    }

    fun registerHttpActions() {
        NativeApi.registryRegisterHttpActions(owned.require())
    }

    fun unregister(name: String) {
        NativeApi.registryUnregister(owned.require(), name)
        tokensByName.remove(name)?.let { NativeDispatcher.removeHandlerToken(it) }
    }

    fun isRegistered(name: String): Boolean = NativeApi.registryIsRegistered(owned.require(), name)

    fun makeAction(
        name: String,
        actionId: String = "",
        nodeMap: NodeMap? = null,
        stream: WireStream? = null,
        session: Session? = null,
    ): Action {
        val raw =
            NativeApi.registryMakeAction(
                owned.require(),
                name,
                actionId,
                nodeMap?.rawHandle ?: 0L,
                stream?.rawHandle ?: 0L,
                session?.rawHandle ?: 0L,
            )
        return Action.owned(raw)
    }

    override fun close() {
        for ((_, token) in tokensByName) {
            NativeDispatcher.removeHandlerToken(token)
        }
        tokensByName.clear()
        owned.close()
    }
}

/** Runnable or callable A11 action instance backed by `a11_action_t`. */
class Action private constructor(raw: Long, private val ownsHandle: Boolean) : AutoCloseable {
    @Volatile private var rawHandle: Long = raw

    private val handle: Long
        get() {
            val h = rawHandle
            check(h != 0L) { "Action is already closed" }
            return h
        }

    val id: String
        get() = NativeApi.actionId(handle)

    val name: String
        get() = NativeApi.actionName(handle)

    fun input(portName: String): AsyncNode = AsyncNode(NativeApi.actionGetInput(handle, portName))

    fun output(portName: String): AsyncNode = AsyncNode(NativeApi.actionGetOutput(handle, portName))

    /** Starts the action's local handler. */
    suspend fun run() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.actionRunStart(handle, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /** Dispatches the action to a peer over its bound [WireStream]. */
    suspend fun call() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.actionCallStart(handle, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /** Awaits remote admission and returns the peer's dispatch [Status]. */
    suspend fun waitForDispatch(): Status {
        val out = NativeDispatcher.scratchOut()
        NativeApi.actionWaitDispatchStart(handle, out)
        val state = out[0]
        val opHandle = out[1]
        val statusHandle = out[2]
        return when (state) {
            NativeApi.START_READY_OK -> decodeStatusHandle(statusHandle)
            NativeApi.START_PENDING ->
                decodeStatusHandle(NativeDispatcher.awaitStatusHandle(opHandle))
            else -> Status.OK
        }
    }

    private fun decodeStatusHandle(statusHandle: Long): Status {
        if (statusHandle == 0L) return Status.OK
        return try {
            Status(
                code = StatusCode.fromRaw(NativeApi.statusCode(statusHandle)),
                message = NativeApi.statusMessage(statusHandle),
            )
        } finally {
            NativeApi.statusRelease(statusHandle)
        }
    }

    /** Awaits action completion (throws [A11Exception] if the action fails). */
    suspend fun waitForCompletion() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.actionWaitStart(handle, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /** Awaits peer and local cleanup before releasing port nodes. */
    suspend fun waitForCleanup() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.actionWaitCleanupStart(handle, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    fun cancel() = NativeApi.actionCancel(handle)

    override fun close() {
        if (!ownsHandle) return
        val h = HANDLE_UPDATER.getAndSet(this, 0L)
        if (h != 0L) {
            NativeApi.actionRelease(h)
        }
    }

    companion object {
        private val HANDLE_UPDATER: AtomicLongFieldUpdater<Action> =
            AtomicLongFieldUpdater.newUpdater(Action::class.java, "rawHandle")

        internal fun owned(raw: Long): Action = Action(raw, ownsHandle = true)

        internal fun borrowedFromInvocation(raw: Long): Action = Action(raw, ownsHandle = false)
    }
}
