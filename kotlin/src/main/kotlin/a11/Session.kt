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
import kotlinx.coroutines.CoroutineScope

/** Wire compression algorithm selection for [WireStream.wrapCompressing]. */
enum class CompressionAlgorithm(val rawValue: Int) {
    NONE(0),
    AUTO(1),
    ZSTD(2),
    GZIP(3),
}

/** Bidirectional A11 transport backed by `a11_wire_stream_t`. */
class WireStream internal constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.wireStreamRelease(it) }

    internal val rawHandle: Long
        get() = owned.require()

    val id: String
        get() = NativeApi.wireStreamId(owned.require())

    fun wrapCompressing(
        algorithm: CompressionAlgorithm = CompressionAlgorithm.AUTO,
        streamingMode: Boolean = true,
    ): WireStream =
        WireStream(
            NativeApi.wireStreamWrapCompressing(owned.require(), algorithm.rawValue, streamingMode)
        )

    fun send(message: WireMessage) = NativeApi.wireStreamSend(owned.require(), message.rawHandle)

    suspend fun start(
        onMessage: (suspend (WireMessage?) -> Unit)? = null,
        onDone: (suspend () -> Unit)? = null,
        scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
    ) {
        val msgToken = NativeDispatcher.registerWireMessageCallback(scope, onMessage)
        val doneToken = NativeDispatcher.registerDoneCallback(scope, onDone)
        val att = if (msgToken != 0L || doneToken != 0L) NativeDispatcher.rawHandle else 0L
        val out = NativeDispatcher.scratchOut()
        try {
            NativeApi.wireStreamStartStart(owned.require(), att, msgToken, doneToken, out)
        } catch (t: Throwable) {
            NativeDispatcher.removeCallbackToken(msgToken)
            NativeDispatcher.removeCallbackToken(doneToken)
            throw t
        }
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    suspend fun accept(
        onMessage: (suspend (WireMessage?) -> Unit)? = null,
        onDone: (suspend () -> Unit)? = null,
        scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
    ) {
        val msgToken = NativeDispatcher.registerWireMessageCallback(scope, onMessage)
        val doneToken = NativeDispatcher.registerDoneCallback(scope, onDone)
        val att = if (msgToken != 0L || doneToken != 0L) NativeDispatcher.rawHandle else 0L
        val out = NativeDispatcher.scratchOut()
        try {
            NativeApi.wireStreamAcceptStart(owned.require(), att, msgToken, doneToken, out)
        } catch (t: Throwable) {
            NativeDispatcher.removeCallbackToken(msgToken)
            NativeDispatcher.removeCallbackToken(doneToken)
            throw t
        }
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    /** Awaits draining of all queued outgoing messages; requires [halfClose] first. */
    suspend fun drainOutgoing() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.wireStreamDrainOutgoingStart(owned.require(), out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    fun halfClose() = NativeApi.wireStreamHalfClose(owned.require())

    fun abort(status: Status) =
        NativeApi.wireStreamAbort(owned.require(), status.code.rawValue, status.message)

    override fun close() = owned.close()

    companion object {
        fun inProcessPair(): Pair<WireStream, WireStream> {
            NativeApi.ensureLoaded()
            val pair = NativeApi.wireStreamCreateInProcessPair()
            return WireStream(pair[0]) to WireStream(pair[1])
        }

        fun connectWebSocket(
            url: String,
            caPemFile: String = "",
            verifyPeer: Boolean = true,
        ): WireStream {
            NativeApi.ensureLoaded()
            return WireStream(NativeApi.wireStreamCreateWebsocket(url, caPemFile, verifyPeer))
        }

        fun connectTcp(host: String, port: Int, compactEnvelopes: Boolean = true): WireStream {
            NativeApi.ensureLoaded()
            return WireStream(NativeApi.wireStreamCreateTcp(host, port, compactEnvelopes))
        }

        fun connectUdp(
            host: String,
            port: Int,
            reliable: Boolean = true,
            compactEnvelopes: Boolean = true,
        ): WireStream {
            NativeApi.ensureLoaded()
            return WireStream(NativeApi.wireStreamCreateUdp(host, port, reliable, compactEnvelopes))
        }

        fun connectHttpSse(
            url: String,
            caPemFile: String = "",
            verifyPeer: Boolean = true,
            streamed: Boolean = true,
        ): WireStream {
            NativeApi.ensureLoaded()
            return WireStream(
                NativeApi.wireStreamCreateHttpSse(url, caPemFile, verifyPeer, streamed)
            )
        }

        fun connectWebRtc(
            identity: String,
            peerIdentity: String,
            signalling: SignallingService,
        ): WireStream {
            NativeApi.ensureLoaded()
            return WireStream(
                NativeApi.wireStreamCreateWebRtcLocal(identity, peerIdentity, signalling.rawHandle)
            )
        }

        fun compressing(
            inner: WireStream,
            algorithm: CompressionAlgorithm = CompressionAlgorithm.AUTO,
            streamingMode: Boolean = true,
        ): WireStream = inner.wrapCompressing(algorithm, streamingMode)
    }
}

/** Connection-scoped A11 session multiplexing streams, nodes, and dispatched actions. */
class Session internal constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.sessionRelease(it) }

    internal val rawHandle: Long
        get() = owned.require()

    val id: String
        get() = NativeApi.sessionId(owned.require())

    fun halfClose() = NativeApi.sessionHalfClose(owned.require())

    suspend fun dispatchWireMessage(stream: WireStream?, message: WireMessage) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.sessionDispatchWireMessageStart(
            owned.require(),
            message.rawHandle,
            stream?.rawHandle ?: 0L,
            out,
        )
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    suspend fun dispatchWireMessage(message: WireMessage, stream: WireStream? = null) =
        dispatchWireMessage(stream, message)

    suspend fun addStream(stream: WireStream, accept: Boolean = false) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.sessionAddStreamStart(owned.require(), stream.rawHandle, accept, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    suspend fun closeSession() {
        val out = NativeDispatcher.scratchOut()
        NativeApi.sessionCloseStart(owned.require(), out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    override fun close() = owned.close()

    companion object {
        fun create(
            nodeMap: NodeMap? = null,
            registry: ActionRegistry? = null,
            headers: Map<String, ByteArray> = emptyMap(),
        ): Session {
            NativeApi.ensureLoaded()
            val keys: Array<String>?
            val vals: Array<ByteArray>?
            if (headers.isEmpty()) {
                keys = null
                vals = null
            } else {
                val entries = headers.entries.toList()
                keys = Array(entries.size) { entries[it].key }
                vals = Array(entries.size) { entries[it].value }
            }
            return Session(
                NativeApi.sessionCreate(
                    nodeMap?.rawHandle ?: 0L,
                    registry?.rawHandle ?: 0L,
                    keys,
                    vals,
                )
            )
        }

        fun createWithCallbacks(
            nodeMap: NodeMap? = null,
            registry: ActionRegistry? = null,
            headers: Map<String, ByteArray> = emptyMap(),
            onStreamMessage: (suspend (Session, WireStream, WireMessage?) -> Unit)? = null,
            onStreamDone: (suspend (Session, WireStream) -> Unit)? = null,
            scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
        ): Session {
            NativeApi.ensureLoaded()
            val keys: Array<String>?
            val vals: Array<ByteArray>?
            if (headers.isEmpty()) {
                keys = null
                vals = null
            } else {
                val entries = headers.entries.toList()
                keys = Array(entries.size) { entries[it].key }
                vals = Array(entries.size) { entries[it].value }
            }
            val msgToken =
                NativeDispatcher.registerSessionStreamMessageCallback(scope, onStreamMessage)
            val doneToken = NativeDispatcher.registerSessionStreamDoneCallback(scope, onStreamDone)
            val att = if (msgToken != 0L || doneToken != 0L) NativeDispatcher.rawHandle else 0L
            return try {
                Session(
                    NativeApi.sessionCreateWithCallbacks(
                        nodeMap?.rawHandle ?: 0L,
                        registry?.rawHandle ?: 0L,
                        keys,
                        vals,
                        att,
                        msgToken,
                        doneToken,
                    )
                )
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(msgToken)
                NativeDispatcher.removeCallbackToken(doneToken)
                throw t
            }
        }
    }
}

/** Inbound WebSocket listener serving an [ActionRegistry]. */
class WebSocketServer internal constructor(raw: Long, val port: Int) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.wsServerRelease(it) }

    fun stop() = NativeApi.wsServerStop(owned.require())

    override fun close() {
        val h = owned.getOrZero()
        if (h != 0L) {
            try {
                NativeApi.wsServerStop(h)
            } catch (_: Throwable) {
                // Best effort stop during close.
            }
        }
        owned.close()
    }

    companion object {
        fun start(
            host: String = "127.0.0.1",
            port: Int = 0,
            registry: ActionRegistry,
            nodeMap: NodeMap? = null,
            certPemFile: String = "",
            keyPemFile: String = "",
        ): WebSocketServer {
            NativeApi.ensureLoaded()
            val res =
                NativeApi.wsServerStart(
                    host,
                    port,
                    registry.rawHandle,
                    nodeMap?.rawHandle ?: 0L,
                    certPemFile,
                    keyPemFile,
                )
            return WebSocketServer(res[0], res[1].toInt())
        }

        fun createWithHandler(
            host: String = "127.0.0.1",
            port: Int = 0,
            certPemFile: String = "",
            keyPemFile: String = "",
            scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
            onStream: suspend (WireStream) -> Unit,
        ): WebSocketServer {
            NativeApi.ensureLoaded()
            val token = NativeDispatcher.registerStreamCallback(scope, onStream)
            return try {
                val res =
                    NativeApi.wsServerStartWithHandler(
                        host,
                        port,
                        certPemFile,
                        keyPemFile,
                        NativeDispatcher.rawHandle,
                        token,
                    )
                WebSocketServer(res[0], res[1].toInt())
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(token)
                throw t
            }
        }
    }
}

typealias WebSocketWireServer = WebSocketServer

/** Action service handling incoming [WireStream] connections and schema discovery. */
class Service private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.serviceRelease(it) }

    internal val rawHandle: Long
        get() = owned.require()

    val sessionCount: Long
        get() = NativeApi.serviceSessionCount(owned.require())

    fun describe(actionName: String = "", query: String = ""): String =
        NativeApi.serviceDescribe(owned.require(), actionName, query)

    suspend fun serve(stream: WireStream, accept: Boolean = true) {
        val out = NativeDispatcher.scratchOut()
        NativeApi.serviceServeStart(owned.require(), stream.rawHandle, accept, out)
        val state = out[0]
        val opHandle = out[1]
        if (state == NativeApi.START_PENDING) {
            NativeDispatcher.awaitVoidOp(opHandle)
        }
    }

    fun stopAccepting() = NativeApi.serviceStopAccepting(owned.require())

    fun abort(status: Status) =
        NativeApi.serviceAbort(owned.require(), status.code.rawValue, status.message)

    override fun close() = owned.close()

    companion object {
        fun create(
            registry: ActionRegistry,
            sharedNodeMap: NodeMap? = null,
            autoHalfCloseOnPeerClose: Boolean = true,
        ): Service {
            NativeApi.ensureLoaded()
            return Service(
                NativeApi.serviceCreate(
                    registry.rawHandle,
                    sharedNodeMap?.rawHandle ?: 0L,
                    autoHalfCloseOnPeerClose,
                )
            )
        }

        fun createWithCallbacks(
            registry: ActionRegistry,
            sharedNodeMap: NodeMap? = null,
            autoHalfCloseOnPeerClose: Boolean = true,
            onConnection: (suspend (Session, WireStream) -> Unit)? = null,
            onStreamMessage: (suspend (Session, WireStream, WireMessage?) -> Unit)? = null,
            onStreamDone: (suspend (Session, WireStream) -> Unit)? = null,
            scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
        ): Service {
            NativeApi.ensureLoaded()
            val connToken = NativeDispatcher.registerServiceConnectionCallback(scope, onConnection)
            val msgToken =
                NativeDispatcher.registerSessionStreamMessageCallback(scope, onStreamMessage)
            val doneToken = NativeDispatcher.registerSessionStreamDoneCallback(scope, onStreamDone)
            val att =
                if (connToken != 0L || msgToken != 0L || doneToken != 0L) {
                    NativeDispatcher.rawHandle
                } else {
                    0L
                }
            return try {
                Service(
                    NativeApi.serviceCreateWithCallbacks(
                        registry.rawHandle,
                        sharedNodeMap?.rawHandle ?: 0L,
                        autoHalfCloseOnPeerClose,
                        att,
                        connToken,
                        msgToken,
                        doneToken,
                    )
                )
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(connToken)
                NativeDispatcher.removeCallbackToken(msgToken)
                NativeDispatcher.removeCallbackToken(doneToken)
                throw t
            }
        }
    }
}

/** Inbound TCP wire server serving an [ActionRegistry]. */
class TcpServer internal constructor(raw: Long, val port: Int) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.tcpServerRelease(it) }

    fun stop() = NativeApi.tcpServerStop(owned.require())

    override fun close() {
        val h = owned.getOrZero()
        if (h != 0L) {
            runCatching { NativeApi.tcpServerStop(h) }
        }
        owned.close()
    }

    companion object {
        fun start(
            host: String = "127.0.0.1",
            port: Int = 0,
            registry: ActionRegistry,
            nodeMap: NodeMap? = null,
            compactEnvelopes: Boolean = true,
        ): TcpServer {
            NativeApi.ensureLoaded()
            val res =
                NativeApi.tcpServerStart(
                    host,
                    port,
                    registry.rawHandle,
                    nodeMap?.rawHandle ?: 0L,
                    compactEnvelopes,
                )
            return TcpServer(res[0], res[1].toInt())
        }

        fun createWithHandler(
            host: String = "127.0.0.1",
            port: Int = 0,
            compactEnvelopes: Boolean = true,
            scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
            onStream: suspend (WireStream) -> Unit,
        ): TcpServer {
            NativeApi.ensureLoaded()
            val token = NativeDispatcher.registerStreamCallback(scope, onStream)
            return try {
                val res =
                    NativeApi.tcpServerStartWithHandler(
                        host,
                        port,
                        compactEnvelopes,
                        NativeDispatcher.rawHandle,
                        token,
                    )
                TcpServer(res[0], res[1].toInt())
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(token)
                throw t
            }
        }
    }
}

typealias TcpWireServer = TcpServer

/** Inbound UDP wire server serving an [ActionRegistry]. */
class UdpServer internal constructor(raw: Long, val port: Int) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.udpServerRelease(it) }

    fun stop() = NativeApi.udpServerStop(owned.require())

    override fun close() {
        val h = owned.getOrZero()
        if (h != 0L) {
            runCatching { NativeApi.udpServerStop(h) }
        }
        owned.close()
    }

    companion object {
        fun start(
            host: String = "127.0.0.1",
            port: Int = 0,
            registry: ActionRegistry,
            nodeMap: NodeMap? = null,
            reliable: Boolean = true,
            compactEnvelopes: Boolean = true,
        ): UdpServer {
            NativeApi.ensureLoaded()
            val res =
                NativeApi.udpServerStart(
                    host,
                    port,
                    registry.rawHandle,
                    nodeMap?.rawHandle ?: 0L,
                    reliable,
                    compactEnvelopes,
                )
            return UdpServer(res[0], res[1].toInt())
        }

        fun createWithHandler(
            host: String = "127.0.0.1",
            port: Int = 0,
            reliable: Boolean = true,
            compactEnvelopes: Boolean = true,
            scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
            onStream: suspend (WireStream) -> Unit,
        ): UdpServer {
            NativeApi.ensureLoaded()
            val token = NativeDispatcher.registerStreamCallback(scope, onStream)
            return try {
                val res =
                    NativeApi.udpServerStartWithHandler(
                        host,
                        port,
                        reliable,
                        compactEnvelopes,
                        NativeDispatcher.rawHandle,
                        token,
                    )
                UdpServer(res[0], res[1].toInt())
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(token)
                throw t
            }
        }
    }
}

typealias UdpWireServer = UdpServer

/** HTTP protocol preference for [Http2Client.connect]. */
enum class HttpProtocolPreference(val rawValue: Int) {
    AUTO(0),
    HTTP11(1),
    HTTP2(2),
    HTTP3(3),
}

/** Response returned by [Http2Client.request]. */
data class HttpResponse(val statusCode: Int, val body: ByteArray, val protocol: String) {
    fun bodyUtf8(): String = body.decodeToString()

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is HttpResponse) return false
        return statusCode == other.statusCode &&
            body.contentEquals(other.body) &&
            protocol == other.protocol
    }

    override fun hashCode(): Int {
        var result = statusCode
        result = 31 * result + body.contentHashCode()
        result = 31 * result + protocol.hashCode()
        return result
    }
}

/** HTTP/1.1, HTTP/2, and HTTP/3 client backed by `a11_http2_client_t`. */
class Http2Client internal constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.http2ClientRelease(it) }

    val protocol: String
        get() = NativeApi.http2ClientProtocol(owned.require())

    fun request(
        method: String = "GET",
        path: String = "/",
        headers: Map<String, String> = emptyMap(),
        body: ByteArray = ByteArray(0),
        timeoutNanos: Long = 10_000_000_000L,
    ): HttpResponse {
        val entries = headers.entries.toList()
        val keys = Array(entries.size) { entries[it].key }
        val values = Array(entries.size) { entries[it].value }
        val outStatus = IntArray(1)
        val outProtocol = arrayOfNulls<String>(1)
        val respBody =
            NativeApi.http2ClientRequest(
                owned.require(),
                method,
                path,
                keys,
                values,
                body,
                timeoutNanos,
                outStatus,
                outProtocol,
            )
        return HttpResponse(
            statusCode = outStatus[0],
            body = respBody,
            protocol = outProtocol[0] ?: "",
        )
    }

    override fun close() {
        val h = owned.getOrZero()
        if (h != 0L) {
            runCatching { NativeApi.http2ClientClose(h) }
        }
        owned.close()
    }

    companion object {
        suspend fun connect(
            url: String,
            protocolPreference: HttpProtocolPreference = HttpProtocolPreference.AUTO,
            caPemFile: String = "",
            verifyPeer: Boolean = true,
        ): Http2Client {
            NativeApi.ensureLoaded()
            val out = NativeDispatcher.scratchOut()
            NativeApi.http2ClientConnectStart(
                url,
                protocolPreference.rawValue,
                caPemFile,
                verifyPeer,
                out,
            )
            val state = out[0]
            val opHandle = out[1]
            val clientHandle = out[2]
            return when (state) {
                NativeApi.START_READY_OK -> Http2Client(clientHandle)
                NativeApi.START_PENDING ->
                    NativeDispatcher.awaitOp(
                        opHandle = opHandle,
                        decode = { ev -> Http2Client(ev.handle) },
                        releaseDecoded = { client -> client.close() },
                    )
                else -> throw A11Exception(StatusCode.INTERNAL.rawValue, "unexpected start state")
            }
        }
    }
}
