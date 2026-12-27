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

enum class ObsExporter(val code: Int) {
    IN_MEMORY(1),
    OSTREAM(2),
    OTLP_HTTP(3),
}

object A11Obs {
    fun configure(
        serviceName: String = "a11",
        exporter: ObsExporter = ObsExporter.IN_MEMORY,
        otlpEndpoint: String = "",
        simpleProcessor: Boolean = true,
    ) {
        NativeApi.ensureLoaded()
        NativeApi.obsConfigure(serviceName, exporter.code, otlpEndpoint, simpleProcessor)
    }

    fun isConfigured(): Boolean {
        NativeApi.ensureLoaded()
        return NativeApi.obsIsConfigured()
    }

    fun recordedSpanCount(): Long {
        NativeApi.ensureLoaded()
        return NativeApi.obsRecordedSpanCount()
    }

    fun clearRecordedSpans() {
        NativeApi.ensureLoaded()
        NativeApi.obsClearRecordedSpans()
    }

    fun shutdown() {
        NativeApi.ensureLoaded()
        NativeApi.obsShutdown()
    }
}

enum class ObsSpanKind(val rawValue: Int) {
    INTERNAL(0),
    SERVER(1),
    CLIENT(2),
    PRODUCER(3),
    CONSUMER(4),
}

/** OpenTelemetry-compatible observability span backed by `a11_obs_span_t`. */
class A11ObsSpan private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.obsSpanRelease(it) }

    val isRecording: Boolean
        get() = NativeApi.obsSpanIsRecording(owned.require())

    val traceId: String
        get() = NativeApi.obsSpanTraceId(owned.require())

    val spanId: String
        get() = NativeApi.obsSpanSpanId(owned.require())

    fun startChild(name: String, kind: ObsSpanKind = ObsSpanKind.INTERNAL): A11ObsSpan =
        A11ObsSpan(NativeApi.obsSpanStartChild(name, kind.rawValue, owned.require()))

    fun setAttribute(key: String, value: String) =
        NativeApi.obsSpanSetStringAttribute(owned.require(), key, value)

    fun setAttribute(key: String, value: Long) =
        NativeApi.obsSpanSetIntAttribute(owned.require(), key, value)

    fun addEvent(name: String) = NativeApi.obsSpanAddEvent(owned.require(), name)

    fun setStatus(status: Status) =
        NativeApi.obsSpanSetStatus(owned.require(), status.code.rawValue, status.message)

    fun end() = NativeApi.obsSpanEnd(owned.require())

    override fun close() = owned.close()

    companion object {
        fun startRoot(
            name: String,
            kind: ObsSpanKind = ObsSpanKind.INTERNAL,
            preassignedTraceId: String = "",
        ): A11ObsSpan {
            NativeApi.ensureLoaded()
            return A11ObsSpan(NativeApi.obsSpanStartRoot(name, kind.rawValue, preassignedTraceId))
        }
    }
}

object A11Audio {
    fun listInputDevices(): List<String> {
        NativeApi.ensureLoaded()
        return NativeApi.audioListInputDevices().toList()
    }

    fun registerActions(registry: ActionRegistry) {
        NativeApi.ensureLoaded()
        NativeApi.registryRegisterAudioActions(registry.rawHandle)
    }
}

object A11Search {
    fun registerActions(registry: ActionRegistry, rootDir: String) {
        NativeApi.ensureLoaded()
        NativeApi.registryRegisterSearchActions(registry.rawHandle, rootDir)
    }
}

data class WebRenderResult(
    val statusCode: Int,
    val finalUrl: String,
    val html: String,
    val text: String,
)

object A11WebRender {
    fun render(
        url: String,
        userAgent: String = "",
        maxRedirects: Int = 5,
        timeoutMs: Long = 15_000L,
        includeImage: Boolean = false,
    ): WebRenderResult {
        NativeApi.ensureLoaded()
        val parts = NativeApi.renderWebPage(url, userAgent, maxRedirects, timeoutMs, includeImage)
        return WebRenderResult(
            statusCode = parts[0].toIntOrNull() ?: 0,
            finalUrl = parts[1],
            html = parts[2],
            text = parts[3],
        )
    }
}

class SignallingService private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.signallingServiceRelease(it) }

    internal val rawHandle: Long
        get() = owned.require()

    override fun close() = owned.close()

    companion object {
        fun create(): SignallingService {
            NativeApi.ensureLoaded()
            return SignallingService(NativeApi.signallingServiceCreate())
        }
    }
}

class WebRtcServer private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.webrtcServerRelease(it) }

    fun stop() = NativeApi.webrtcServerStop(owned.require())

    override fun close() {
        runCatching { stop() }
        owned.close()
    }

    companion object {
        fun start(
            identity: String,
            signalling: SignallingService,
            registry: ActionRegistry,
            nodeMap: NodeMap? = null,
        ): WebRtcServer {
            NativeApi.ensureLoaded()
            val h =
                NativeApi.webrtcServerStart(
                    identity,
                    signalling.rawHandle,
                    registry.rawHandle,
                    nodeMap?.rawHandle ?: 0L,
                )
            return WebRtcServer(h)
        }

        fun createWithHandler(
            identity: String,
            signalling: SignallingService,
            scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
            onStream: suspend (WireStream) -> Unit,
        ): WebRtcServer {
            NativeApi.ensureLoaded()
            val token = NativeDispatcher.registerStreamCallback(scope, onStream)
            return try {
                val h =
                    NativeApi.webrtcServerStartWithHandler(
                        identity,
                        signalling.rawHandle,
                        NativeDispatcher.rawHandle,
                        token,
                    )
                WebRtcServer(h)
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(token)
                throw t
            }
        }
    }
}

typealias WebRtcWireServer = WebRtcServer

class HttpSseServer private constructor(raw: Long, val port: Int) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.httpSseServerRelease(it) }

    fun stop() = NativeApi.httpSseServerStop(owned.require())

    override fun close() {
        runCatching { stop() }
        owned.close()
    }

    companion object {
        fun start(
            host: String = "127.0.0.1",
            port: Int = 0,
            registry: ActionRegistry,
            nodeMap: NodeMap? = null,
        ): HttpSseServer {
            NativeApi.ensureLoaded()
            val res =
                NativeApi.httpSseServerStart(
                    host,
                    port,
                    registry.rawHandle,
                    nodeMap?.rawHandle ?: 0L,
                )
            return HttpSseServer(res[0], res[1].toInt())
        }

        fun createWithHandler(
            host: String = "127.0.0.1",
            port: Int = 0,
            certPemFile: String = "",
            keyPemFile: String = "",
            scope: CoroutineScope = NativeDispatcher.defaultCallbackScope,
            onStream: suspend (WireStream) -> Unit,
        ): HttpSseServer {
            NativeApi.ensureLoaded()
            val token = NativeDispatcher.registerStreamCallback(scope, onStream)
            return try {
                val res =
                    NativeApi.httpSseServerStartWithHandler(
                        host,
                        port,
                        certPemFile,
                        keyPemFile,
                        NativeDispatcher.rawHandle,
                        token,
                    )
                HttpSseServer(res[0], res[1].toInt())
            } catch (t: Throwable) {
                NativeDispatcher.removeCallbackToken(token)
                throw t
            }
        }
    }
}
