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

package a11.flow

import a11.ActionRegistry
import a11.Session
import a11.WireStream
import a11.internal.NativeApi
import a11.internal.NativeDispatcher

/** Entry points for A11 Flow language tooling and execution. */
object A11Flow {
    /** Evaluates one JSON request against the native Flow language service. */
    fun serviceRequest(requestJson: String): String {
        NativeApi.ensureLoaded()
        return NativeApi.flowServiceRequest(requestJson)
    }

    /** Executes a Flow source program against [registry] and returns its integer exit code. */
    suspend fun run(
        sourceText: String,
        sourceName: String = "<memory>",
        registry: ActionRegistry? = null,
        rootDir: String = "",
        writable: Boolean = false,
        dispatchStream: WireStream? = null,
        session: Session? = null,
        timeoutNanos: Long = 0L,
    ): Long {
        NativeApi.ensureLoaded()
        val out = NativeDispatcher.scratchOut()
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
        val state = out[0]
        val opHandle = out[1]
        val exitCode = out[2]
        return when (state) {
            NativeApi.START_READY_OK -> exitCode
            NativeApi.START_PENDING ->
                NativeDispatcher.awaitOp(opHandle = opHandle, decode = { ev -> ev.scalarI64 })
            else -> 0L
        }
    }
}
