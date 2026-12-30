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

/** Abseil canonical status codes carried across the C ABI. */
enum class StatusCode(val rawValue: Int) {
    OK(0),
    CANCELLED(1),
    UNKNOWN(2),
    INVALID_ARGUMENT(3),
    DEADLINE_EXCEEDED(4),
    NOT_FOUND(5),
    ALREADY_EXISTS(6),
    PERMISSION_DENIED(7),
    RESOURCE_EXHAUSTED(8),
    FAILED_PRECONDITION(9),
    ABORTED(10),
    OUT_OF_RANGE(11),
    UNIMPLEMENTED(12),
    INTERNAL(13),
    UNAVAILABLE(14),
    DATA_LOSS(15),
    UNAUTHENTICATED(16);

    companion object {
        fun fromRaw(raw: Int): StatusCode = entries.firstOrNull { it.rawValue == raw } ?: UNKNOWN
    }
}

/** Immutable status value (can represent a non-OK status carried as data). */
data class Status(val code: StatusCode, val message: String = "") {
    val isOk: Boolean
        get() = code == StatusCode.OK

    companion object {
        val OK = Status(StatusCode.OK, "")
    }
}

/** Exception thrown when an A11 operation fails with a non-OK native status. */
class A11Exception(val rawCode: Int, override val message: String) :
    RuntimeException("A11[${StatusCode.fromRaw(rawCode)}]: $message") {
    val statusCode: StatusCode
        get() = StatusCode.fromRaw(rawCode)

    val status: Status
        get() = Status(statusCode, message)
}

/** Runtime ABI, target platform, page size, and feature capability report. */
data class A11AbiInfo(
    val abiMajor: Int,
    val abiMinor: Int,
    val targetOs: String,
    val targetArch: String,
    val pageSize: Long,
    val features: Long,
) {
    fun hasFeature(flag: Long): Boolean = (features and flag) != 0L

    companion object {
        const val FEATURE_NONE: Long = 0L
        const val FEATURE_FOUNDATIONS: Long = 1L shl 0
        const val FEATURE_SEARCH: Long = 1L shl 1
        const val FEATURE_SEARCH_GIT: Long = 1L shl 2
        const val FEATURE_RUNTIME: Long = 1L shl 3
        const val FEATURE_SQLITE: Long = 1L shl 4
        const val FEATURE_REDIS: Long = 1L shl 5
        const val FEATURE_HTTP: Long = 1L shl 6
        const val FEATURE_WEBRTC: Long = 1L shl 7
        const val FEATURE_AUDIO: Long = 1L shl 8
        const val FEATURE_FLOW_ACTIONS: Long = 1L shl 9
        const val FEATURE_OTLP_HTTP: Long = 1L shl 10
        const val FEATURE_PROCESS_LOCAL: Long = 1L shl 11
        const val FEATURE_IO_SHM: Long = 1L shl 12
        const val FEATURE_SHM_WIRE_STREAM: Long = 1L shl 13
        const val FEATURE_ZSTD: Long = 1L shl 14
        const val FEATURE_SEARCH_ACTIONS: Long = 1L shl 15

        /** Compatibility alias for [FEATURE_IO_SHM]. */
        const val FEATURE_SHM: Long = FEATURE_IO_SHM

        fun current(): A11AbiInfo {
            NativeApi.ensureLoaded()
            return A11AbiInfo(
                abiMajor = NativeApi.abiMajor(),
                abiMinor = NativeApi.abiMinor(),
                targetOs = NativeApi.targetOs(),
                targetArch = NativeApi.targetArch(),
                pageSize = NativeApi.pageSize(),
                features = NativeApi.features(),
            )
        }

        fun liveHandleCount(): Long {
            NativeApi.ensureLoaded()
            return NativeApi.liveHandleCount()
        }
    }
}
