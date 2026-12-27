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

import java.nio.ByteBuffer

internal object NativeApi {
    const val START_READY_OK = 0L
    const val START_READY_ERROR = 1L
    const val START_PENDING = 2L

    const val EVENT_OP_COMPLETE = 1L
    const val EVENT_HANDLER_INVOKE = 2L
    const val EVENT_ATTACHMENT_SHUTDOWN = 3L
    const val EVENT_CALLBACK_INVOKE = 4L
    const val EVENT_HANDLER_DESTROY = 5L

    const val RESULT_VOID = 0L
    const val RESULT_INT64 = 1L
    const val RESULT_UINT64 = 2L
    const val RESULT_BOOL = 3L
    const val RESULT_HANDLE = 4L
    const val RESULT_OPTIONAL_HANDLE = 5L
    const val RESULT_STATUS_VALUE = 6L
    const val RESULT_SEMAPHORE_PERMIT = 7L
    const val RESULT_HTTP2_CLIENT = 8L

    init {
        NativeLoader.ensureLoaded()
    }

    fun ensureLoaded() {}

    // ABI & diagnostics
    @JvmStatic external fun abiMajor(): Int

    @JvmStatic external fun abiMinor(): Int

    @JvmStatic external fun features(): Long

    @JvmStatic external fun pageSize(): Long

    @JvmStatic external fun targetOs(): String

    @JvmStatic external fun targetArch(): String

    @JvmStatic external fun liveHandleCount(): Long

    // Status
    @JvmStatic external fun statusCreate(code: Int, message: String): Long

    @JvmStatic external fun statusCode(handle: Long): Int

    @JvmStatic external fun statusMessage(handle: Long): String

    @JvmStatic external fun statusRelease(handle: Long)

    // Buffer & BufferBuilder
    @JvmStatic external fun bufferCreateCopy(data: ByteArray): Long

    @JvmStatic external fun bufferSize(handle: Long): Long

    @JvmStatic external fun bufferCopyOut(handle: Long): ByteArray

    @JvmStatic
    external fun bufferSlice(handle: Long, offset: Long, length: Long, detach: Boolean): Long

    @JvmStatic
    external fun bufferCopyTo(
        handle: Long,
        offset: Long,
        dst: ByteArray,
        dstOffset: Int,
        length: Int,
    )

    @JvmStatic
    external fun bufferCopyToDirect(
        handle: Long,
        offset: Long,
        dst: ByteBuffer,
        dstOffset: Int,
        length: Int,
    )

    @JvmStatic external fun bufferRelease(handle: Long)

    @JvmStatic external fun builderCreate(hint: Long): Long

    @JvmStatic external fun builderAppend(handle: Long, data: ByteArray)

    @JvmStatic
    external fun builderAppendRange(handle: Long, data: ByteArray, offset: Int, length: Int)

    @JvmStatic
    external fun builderAppendDirect(handle: Long, buf: ByteBuffer, offset: Int, length: Int)

    @JvmStatic
    external fun builderAppendMany(
        handle: Long,
        flatBytes: ByteArray,
        offsets: IntArray,
        lengths: IntArray,
    )

    @JvmStatic external fun builderAppendSlabs(handle: Long, slab: ByteArray, count: Int)

    @JvmStatic
    external fun builderAppendDirectSlabs(
        handle: Long,
        buf: ByteBuffer,
        offset: Int,
        length: Int,
        count: Int,
    )

    @JvmStatic
    external fun builderAppendDirectMany(
        handle: Long,
        buf: ByteBuffer,
        offsets: IntArray,
        lengths: IntArray,
    )

    @JvmStatic
    external fun builderAppendDirectChunks(
        handle: Long,
        buf: ByteBuffer,
        offset: Int,
        chunkSize: Int,
        count: Int,
    )

    @JvmStatic
    external fun builderFinishSliceCopyTo(
        handle: Long,
        sliceOffset: Long,
        sliceLength: Long,
        dst: ByteArray,
        dstOffset: Int,
        detach: Boolean,
    ): Long

    @JvmStatic
    external fun builderFinishSliceCopyToDirect(
        handle: Long,
        sliceOffset: Long,
        sliceLength: Long,
        dst: ByteBuffer,
        dstOffset: Int,
        detach: Boolean,
    ): Long

    @JvmStatic
    external fun builderReserveDirect(handle: Long, minBytes: Int, maxBytes: Int): ByteBuffer

    @JvmStatic external fun builderAdvance(handle: Long, written: Int)

    @JvmStatic external fun builderFinish(handle: Long): Long

    @JvmStatic external fun builderRelease(handle: Long)

    // Attachment, Operations & Cancellation
    @JvmStatic external fun attachmentCreate(maxEvents: Long, maxInvocations: Long): Long

    @JvmStatic
    external fun attachmentTakeBatch(
        handle: Long,
        outBuf: LongArray,
        maxEvents: Int,
        timeoutNanos: Long,
    ): Int

    @JvmStatic external fun attachmentShutdown(handle: Long)

    @JvmStatic external fun attachmentRelease(handle: Long)

    @JvmStatic external fun opObserve(op: Long, attachment: Long, token: Long, generation: Long)

    @JvmStatic external fun opCancel(op: Long)

    @JvmStatic external fun opRelease(op: Long)

    @JvmStatic external fun cancelSourceCreate(parent: Long): Long

    @JvmStatic external fun cancelSourceCancel(handle: Long, code: Int, reason: String)

    @JvmStatic external fun cancelSourceIsCancelled(handle: Long): Boolean

    @JvmStatic external fun cancelSourceRelease(handle: Long)

    @JvmStatic external fun sleepOpStart(delayNanos: Long, cancelSource: Long, out: LongArray)

    // Invocation
    @JvmStatic external fun invocationId(handle: Long): String

    @JvmStatic external fun invocationActionHandle(handle: Long): Long

    @JvmStatic external fun invocationCancelSource(handle: Long): Long

    @JvmStatic external fun invocationComplete(handle: Long, statusCode: Int, message: String)

    @JvmStatic
    external fun invocationCompleteAndRelease(handle: Long, statusCode: Int, message: String)

    @JvmStatic external fun invocationRelease(handle: Long)

    // Chunk & Codecs
    @JvmStatic external fun chunkCreate(data: ByteArray, mimetype: String): Long

    @JvmStatic external fun chunkData(handle: Long): ByteArray

    @JvmStatic external fun chunkMimetype(handle: Long): String

    @JvmStatic external fun chunkToMsgpack(handle: Long): ByteArray

    @JvmStatic external fun chunkFromMsgpack(bytes: ByteArray): Long

    @JvmStatic external fun statusToChunk(code: Int, message: String): Long

    @JvmStatic external fun chunkIsStatus(handle: Long): Boolean

    @JvmStatic external fun chunkToStatus(handle: Long): Long

    @JvmStatic external fun chunkRelease(handle: Long)

    // Stores, NodeMap & AsyncNode
    @JvmStatic external fun sqliteStoreFactoryCreate(dbPath: String): Long

    @JvmStatic external fun sqliteStoreFactoryRelease(factory: Long)

    @JvmStatic external fun redisClientConnectUrl(url: String): Long

    @JvmStatic external fun redisClientClose(client: Long)

    @JvmStatic external fun redisClientRelease(client: Long)

    @JvmStatic external fun nodeMapCreateLocal(): Long

    @JvmStatic external fun nodeMapCreateWithSqliteFactory(factory: Long): Long

    @JvmStatic external fun nodeMapCreateWithRedisClient(client: Long, keyPrefix: String): Long

    @JvmStatic external fun nodeMapGet(map: Long, nodeId: String): Long

    @JvmStatic external fun nodeMapGetIfExists(map: Long, nodeId: String): Long

    @JvmStatic external fun nodeMapContains(map: Long, nodeId: String): Boolean

    @JvmStatic external fun nodeMapSize(map: Long): Long

    @JvmStatic external fun nodeMapRelease(map: Long)

    @JvmStatic external fun nodeId(node: Long): String

    @JvmStatic
    external fun nodePutChunkStart(node: Long, chunk: Long, finalChunk: Boolean, out: LongArray)

    @JvmStatic
    external fun nodePutChunkMoveStart(node: Long, chunk: Long, finalChunk: Boolean, out: LongArray)

    @JvmStatic
    external fun nodePutChunksMoveStart(
        node: Long,
        chunkHandles: LongArray,
        startIndex: Int,
        count: Int,
        finalChunk: Boolean,
        out: LongArray,
    )

    @JvmStatic
    external fun nodePutBytesStart(
        node: Long,
        data: ByteArray,
        mimetype: String,
        finalChunk: Boolean,
        out: LongArray,
    )

    @JvmStatic
    external fun nodeFinalizeStart(node: Long, wait: Boolean, closeWriter: Boolean, out: LongArray)

    @JvmStatic external fun nodeNextChunkStart(node: Long, timeoutNanos: Long, out: LongArray)

    @JvmStatic external fun nodePollPendingChunk(pendingOp: Long, out: LongArray)

    @JvmStatic
    external fun nodeTakeChunksStart(
        node: Long,
        pendingOp: Long,
        maxChunks: Int,
        timeoutNanos: Long,
        outHandles: LongArray,
        outMeta: LongArray,
    )

    @JvmStatic
    external fun nodeFinishPendingChunks(
        node: Long,
        firstChunkHandle: Long,
        maxChunks: Int,
        timeoutNanos: Long,
        outHandles: LongArray,
        outMeta: LongArray,
    ): Int

    @JvmStatic
    external fun nodeTakeBytesIntoStart(
        node: Long,
        pendingOp: Long,
        maxChunks: Int,
        timeoutNanos: Long,
        dstBytes: ByteArray,
        dstLengths: IntArray,
        outMeta: LongArray,
    )

    @JvmStatic
    external fun nodeFinishPendingBytesInto(
        node: Long,
        chunkHandle: Long,
        maxChunks: Int,
        timeoutNanos: Long,
        dstBytes: ByteArray,
        dstLengths: IntArray,
        outMeta: LongArray,
    ): Int

    @JvmStatic
    external fun nodePutBytesBatchStart(
        node: Long,
        payloads: Array<ByteArray>,
        startIndex: Int,
        mimetype: String,
        finalChunk: Boolean,
        out: LongArray,
    )

    @JvmStatic
    external fun nodePutBytesBatchFlatStart(
        node: Long,
        flatBytes: ByteArray,
        lengths: IntArray,
        startIndex: Int,
        startByteOffset: Int,
        mimetype: String,
        finalChunk: Boolean,
        out: LongArray,
    )

    @JvmStatic external fun nodeTryTakeChunks(node: Long, maxChunks: Int): LongArray

    @JvmStatic
    external fun nodeTryTakeBytes(
        node: Long,
        maxChunks: Int,
        outLengths: Array<IntArray?>,
    ): ByteArray?

    @JvmStatic
    external fun nodeTryTakeBytesInto(
        node: Long,
        maxChunks: Int,
        dstBytes: ByteArray,
        dstLengths: IntArray,
    ): Int

    @JvmStatic external fun nodeDrainStart(node: Long, out: LongArray)

    @JvmStatic external fun nodeCancelReader(node: Long)

    @JvmStatic external fun nodeAbort(node: Long, code: Int, message: String)

    @JvmStatic external fun nodeClose(node: Long)

    @JvmStatic external fun nodeRelease(node: Long)

    // ActionSchema, Registry & Action
    @JvmStatic external fun schemaCreate(name: String, description: String): Long

    @JvmStatic
    external fun schemaAddInput(
        schema: Long,
        name: String,
        type: String,
        required: Boolean,
        unary: Boolean,
    )

    @JvmStatic
    external fun schemaAddOutput(
        schema: Long,
        name: String,
        type: String,
        required: Boolean,
        unary: Boolean,
    )

    @JvmStatic external fun schemaRelease(schema: Long)

    @JvmStatic external fun registryCreate(): Long

    @JvmStatic
    external fun registryRegisterHost(registry: Long, schema: Long, attachment: Long, token: Long)

    @JvmStatic
    external fun registryRegisterFlowStdlib(registry: Long, rootDir: String, writable: Boolean)

    @JvmStatic external fun registryUnregister(registry: Long, name: String)

    @JvmStatic external fun registryIsRegistered(registry: Long, name: String): Boolean

    @JvmStatic
    external fun registryMakeAction(
        registry: Long,
        actionName: String,
        actionId: String,
        nodeMap: Long,
        stream: Long,
        session: Long,
    ): Long

    @JvmStatic external fun registryRelease(registry: Long)

    @JvmStatic external fun actionId(action: Long): String

    @JvmStatic external fun actionName(action: Long): String

    @JvmStatic external fun actionGetInput(action: Long, portName: String): Long

    @JvmStatic external fun actionGetOutput(action: Long, portName: String): Long

    @JvmStatic external fun actionRunStart(action: Long, out: LongArray)

    @JvmStatic external fun actionCallStart(action: Long, out: LongArray)

    @JvmStatic external fun actionWaitDispatchStart(action: Long, out: LongArray)

    @JvmStatic external fun actionWaitStart(action: Long, out: LongArray)

    @JvmStatic external fun actionWaitCleanupStart(action: Long, out: LongArray)

    @JvmStatic external fun actionCancel(action: Long)

    @JvmStatic external fun actionRelease(action: Long)

    // WireStream, Session & WebSocketServer
    @JvmStatic external fun wireStreamCreateInProcessPair(): LongArray

    @JvmStatic
    external fun wireStreamCreateWebsocket(
        url: String,
        caPemFile: String,
        verifyPeer: Boolean,
    ): Long

    @JvmStatic
    external fun wireStreamCreateTcp(host: String, port: Int, compactEnvelopes: Boolean): Long

    @JvmStatic
    external fun wireStreamCreateUdp(
        host: String,
        port: Int,
        reliable: Boolean,
        compactEnvelopes: Boolean,
    ): Long

    @JvmStatic
    external fun wireStreamWrapCompressing(
        inner: Long,
        algorithm: Int,
        streamingMode: Boolean,
    ): Long

    @JvmStatic external fun wireStreamId(stream: Long): String

    @JvmStatic external fun wireStreamHalfClose(stream: Long)

    @JvmStatic external fun wireStreamAbort(stream: Long, code: Int, message: String)

    @JvmStatic external fun wireStreamRelease(stream: Long)

    @JvmStatic
    external fun sessionCreate(
        nodeMap: Long,
        registry: Long,
        headerKeys: Array<String>?,
        headerValues: Array<ByteArray>?,
    ): Long

    @JvmStatic
    external fun sessionAddStreamStart(
        session: Long,
        stream: Long,
        acceptMode: Boolean,
        out: LongArray,
    )

    @JvmStatic external fun sessionCloseStart(session: Long, out: LongArray)

    @JvmStatic external fun sessionRelease(session: Long)

    @JvmStatic
    external fun wsServerStart(
        host: String,
        port: Int,
        registry: Long,
        nodeMap: Long,
        certPem: String,
        keyPem: String,
    ): LongArray

    @JvmStatic external fun wsServerStop(server: Long)

    @JvmStatic external fun wsServerRelease(server: Long)

    // Flow
    @JvmStatic external fun flowServiceRequest(requestJson: String): String

    @JvmStatic
    external fun flowRunStart(
        sourceText: String,
        sourceName: String,
        registry: Long,
        rootDir: String,
        writable: Boolean,
        dispatchStream: Long,
        session: Long,
        timeoutNanos: Long,
        out: LongArray,
    )

    // Extended SDK & transport entry points
    @JvmStatic
    external fun obsConfigure(
        serviceName: String,
        exporter: Int,
        endpoint: String,
        simpleProcessor: Boolean,
    )

    @JvmStatic external fun obsIsConfigured(): Boolean

    @JvmStatic external fun obsRecordedSpanCount(): Long

    @JvmStatic external fun obsShutdown()

    @JvmStatic external fun registryRegisterAudioActions(registry: Long)

    @JvmStatic external fun registryRegisterSearchActions(registry: Long, rootDir: String)

    @JvmStatic external fun audioListInputDevices(): Array<String>

    @JvmStatic external fun signallingServiceCreate(): Long

    @JvmStatic external fun signallingServiceRelease(handle: Long)

    @JvmStatic
    external fun webrtcServerStart(
        identity: String,
        signalling: Long,
        registry: Long,
        nodeMap: Long,
    ): Long

    @JvmStatic external fun webrtcServerStop(server: Long)

    @JvmStatic external fun webrtcServerRelease(server: Long)

    @JvmStatic
    external fun wireStreamCreateWebRtcLocal(
        identity: String,
        peerIdentity: String,
        signalling: Long,
    ): Long

    @JvmStatic
    external fun httpSseServerStart(
        host: String,
        port: Int,
        registry: Long,
        nodeMap: Long,
    ): LongArray

    @JvmStatic external fun httpSseServerStop(server: Long)

    @JvmStatic external fun httpSseServerRelease(server: Long)

    @JvmStatic
    external fun wireStreamCreateHttpSse(
        url: String,
        caPemFile: String,
        verifyPeer: Boolean,
        streamed: Boolean,
    ): Long

    @JvmStatic
    external fun renderWebPage(
        url: String,
        userAgent: String,
        maxRedirects: Int,
        timeoutMs: Long,
        includeImage: Boolean,
    ): Array<String>

    // Android platform hooks
    @JvmStatic external fun setAndroidTlsVerifier(verifier: Any?)

    @JvmStatic external fun setAndroidAudioDevicesProvider(provider: Any?)

    @JvmStatic external fun setAndroidWebRenderer(renderer: Any?)

    // ABI 2.1 Concurrency
    @JvmStatic external fun runtimeOnFiber(): Boolean

    @JvmStatic external fun blockingPoolCreate(workers: Long, queueCapacity: Long): Long

    @JvmStatic external fun blockingPoolConcurrency(pool: Long): Long

    @JvmStatic external fun blockingPoolWaitIdle(pool: Long)

    @JvmStatic external fun blockingPoolRelease(pool: Long)

    @JvmStatic external fun strandCreate(maxBatchPerTurn: Long): Long

    @JvmStatic external fun strandDrainStart(strand: Long, out: LongArray)

    @JvmStatic external fun strandClose(strand: Long, code: Int, message: String)

    @JvmStatic external fun strandIsClosed(strand: Long): Boolean

    @JvmStatic external fun strandRelease(strand: Long)

    @JvmStatic external fun taskGroupCreate(policy: Int): Long

    @JvmStatic external fun taskGroupSeal(group: Long)

    @JvmStatic external fun taskGroupCancelAll(group: Long)

    @JvmStatic external fun taskGroupDrainStart(group: Long, out: LongArray)

    @JvmStatic external fun taskGroupActiveCount(group: Long): Long

    @JvmStatic external fun taskGroupRelease(group: Long)

    @JvmStatic external fun semaphoreCreate(capacity: Long): Long

    @JvmStatic external fun semaphoreCapacity(semaphore: Long): Long

    @JvmStatic external fun semaphoreAvailable(semaphore: Long): Long

    @JvmStatic external fun semaphoreTryAcquire(semaphore: Long, count: Long): Long

    @JvmStatic external fun semaphoreAcquireStart(semaphore: Long, count: Long, out: LongArray)

    @JvmStatic external fun semaphoreRelease(semaphore: Long)

    @JvmStatic external fun semaphorePermitHeld(permit: Long): Boolean

    @JvmStatic external fun semaphorePermitCount(permit: Long): Long

    @JvmStatic external fun semaphorePermitReleasePermit(permit: Long)

    @JvmStatic external fun semaphorePermitRelease(permit: Long)

    @JvmStatic external fun notificationCreate(): Long

    @JvmStatic external fun notificationNotify(notification: Long): Boolean

    @JvmStatic external fun notificationHasBeenNotified(notification: Long): Boolean

    @JvmStatic
    external fun notificationWaitStart(
        notification: Long,
        deadlineNanos: Long,
        cancelSource: Long,
        out: LongArray,
    )

    @JvmStatic external fun notificationRelease(notification: Long)

    // ABI 2.1 WireMessage
    @JvmStatic external fun wireMessageCreateEmpty(): Long

    @JvmStatic external fun wireMessageFromMsgpack(bytes: ByteArray): Long

    @JvmStatic external fun wireMessageToMsgpack(message: Long): ByteArray

    @JvmStatic external fun wireMessageSetHeader(message: Long, key: String, value: ByteArray)

    @JvmStatic external fun wireMessageHeaderCount(message: Long): Long

    @JvmStatic external fun wireMessageFragmentCount(message: Long): Long

    @JvmStatic external fun wireMessageActionCount(message: Long): Long

    @JvmStatic external fun wireMessageRelease(message: Long)

    // ABI 2.1 Service, TCP/UDP Servers, Http2Client, HTTP Actions
    @JvmStatic
    external fun serviceCreate(registry: Long, nodeMap: Long, autoHalfClose: Boolean): Long

    @JvmStatic
    external fun serviceServeStart(service: Long, stream: Long, acceptMode: Boolean, out: LongArray)

    @JvmStatic
    external fun serviceDescribe(service: Long, actionName: String, query: String): String

    @JvmStatic external fun serviceSessionCount(service: Long): Long

    @JvmStatic external fun serviceStopAccepting(service: Long)

    @JvmStatic external fun serviceAbort(service: Long, code: Int, message: String)

    @JvmStatic external fun serviceRelease(service: Long)

    @JvmStatic
    external fun tcpServerStart(
        host: String,
        port: Int,
        registry: Long,
        nodeMap: Long,
        compactEnvelopes: Boolean,
    ): LongArray

    @JvmStatic external fun tcpServerStop(server: Long)

    @JvmStatic external fun tcpServerRelease(server: Long)

    @JvmStatic
    external fun udpServerStart(
        host: String,
        port: Int,
        registry: Long,
        nodeMap: Long,
        reliable: Boolean,
        compactEnvelopes: Boolean,
    ): LongArray

    @JvmStatic external fun udpServerStop(server: Long)

    @JvmStatic external fun udpServerRelease(server: Long)

    @JvmStatic
    external fun http2ClientConnectStart(
        url: String,
        protocolPreference: Int,
        caPemFile: String,
        verifyPeer: Boolean,
        out: LongArray,
    )

    @JvmStatic external fun http2ClientProtocol(client: Long): String

    @JvmStatic
    external fun http2ClientRequest(
        client: Long,
        method: String,
        path: String,
        headerKeys: Array<String>,
        headerValues: Array<String>,
        body: ByteArray,
        timeoutNanos: Long,
        outStatus: IntArray,
        outProtocol: Array<String?>,
    ): ByteArray

    @JvmStatic external fun http2ClientClose(client: Long)

    @JvmStatic external fun http2ClientRelease(client: Long)

    @JvmStatic external fun registryRegisterHttpActions(registry: Long)

    // ABI 2.1 Observability Spans
    @JvmStatic external fun obsClearRecordedSpans()

    @JvmStatic
    external fun obsSpanStartRoot(name: String, kind: Int, preassignedTraceId: String): Long

    @JvmStatic external fun obsSpanStartChild(name: String, kind: Int, parent: Long): Long

    @JvmStatic external fun obsSpanIsRecording(span: Long): Boolean

    @JvmStatic external fun obsSpanTraceId(span: Long): String

    @JvmStatic external fun obsSpanSpanId(span: Long): String

    @JvmStatic external fun obsSpanSetStringAttribute(span: Long, key: String, value: String)

    @JvmStatic external fun obsSpanSetIntAttribute(span: Long, key: String, value: Long)

    @JvmStatic external fun obsSpanAddEvent(span: Long, name: String)

    @JvmStatic external fun obsSpanSetStatus(span: Long, code: Int, message: String)

    @JvmStatic external fun obsSpanEnd(span: Long)

    @JvmStatic external fun obsSpanRelease(span: Long)

    // ABI 2.2 Programmable Callbacks & WireStream/Session/Service
    @JvmStatic external fun callbackTakeSession(handle: Long): Long

    @JvmStatic external fun callbackTakeStream(handle: Long): Long

    @JvmStatic external fun callbackTakeMessage(handle: Long): Long

    @JvmStatic external fun callbackComplete(handle: Long, statusCode: Int, message: String)

    @JvmStatic external fun callbackRelease(handle: Long)

    @JvmStatic
    external fun wireMessageAddNodeFragment(
        message: Long,
        nodeId: String,
        chunk: Long,
        seq: Int,
        continued: Boolean,
    )

    @JvmStatic external fun wireStreamSend(stream: Long, message: Long)

    @JvmStatic
    external fun wireStreamStartStart(
        stream: Long,
        attachment: Long,
        onMessageToken: Long,
        onDoneToken: Long,
        out: LongArray,
    )

    @JvmStatic
    external fun wireStreamAcceptStart(
        stream: Long,
        attachment: Long,
        onMessageToken: Long,
        onDoneToken: Long,
        out: LongArray,
    )

    @JvmStatic external fun wireStreamDrainOutgoingStart(stream: Long, out: LongArray)

    @JvmStatic
    external fun wsServerStartWithHandler(
        host: String,
        port: Int,
        certPem: String,
        keyPem: String,
        attachment: Long,
        onStreamToken: Long,
    ): LongArray

    @JvmStatic
    external fun httpSseServerStartWithHandler(
        host: String,
        port: Int,
        certPem: String,
        keyPem: String,
        attachment: Long,
        onStreamToken: Long,
    ): LongArray

    @JvmStatic
    external fun tcpServerStartWithHandler(
        host: String,
        port: Int,
        compactEnvelopes: Boolean,
        attachment: Long,
        onStreamToken: Long,
    ): LongArray

    @JvmStatic
    external fun udpServerStartWithHandler(
        host: String,
        port: Int,
        reliable: Boolean,
        compactEnvelopes: Boolean,
        attachment: Long,
        onStreamToken: Long,
    ): LongArray

    @JvmStatic
    external fun webrtcServerStartWithHandler(
        identity: String,
        signalling: Long,
        attachment: Long,
        onStreamToken: Long,
    ): Long

    @JvmStatic
    external fun sessionCreateWithCallbacks(
        nodeMap: Long,
        registry: Long,
        headerKeys: Array<String>?,
        headerValues: Array<ByteArray>?,
        attachment: Long,
        onMessageToken: Long,
        onDoneToken: Long,
    ): Long

    @JvmStatic
    external fun sessionDispatchWireMessageStart(
        session: Long,
        message: Long,
        stream: Long,
        out: LongArray,
    )

    @JvmStatic external fun sessionId(session: Long): String

    @JvmStatic external fun sessionHalfClose(session: Long)

    @JvmStatic
    external fun serviceCreateWithCallbacks(
        registry: Long,
        nodeMap: Long,
        autoHalfClose: Boolean,
        attachment: Long,
        onConnectionToken: Long,
        onMessageToken: Long,
        onDoneToken: Long,
    ): Long
}
