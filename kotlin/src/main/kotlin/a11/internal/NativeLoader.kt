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

import java.io.File
import java.io.FileOutputStream
import java.util.concurrent.atomic.AtomicBoolean

internal object NativeLoader {
    private val loaded = AtomicBoolean(false)

    fun ensureLoaded() {
        if (loaded.get()) return
        synchronized(this) {
            if (loaded.get()) return
            val explicit = System.getProperty("a11.native.path")
            if (!explicit.isNullOrBlank()) {
                System.load(explicit)
                loaded.set(true)
                return
            }
            try {
                System.loadLibrary("a11_jvm")
                loaded.set(true)
                return
            } catch (_: UnsatisfiedLinkError) {
                // Fall back to classpath extraction on desktop JVMs.
            }
            val osName = (System.getProperty("os.name") ?: "").lowercase()
            val osTag =
                when {
                    osName.contains("mac") -> "macos"
                    osName.contains("win") -> "windows"
                    else -> "linux"
                }
            val archName = (System.getProperty("os.arch") ?: "").lowercase()
            val archTag =
                when (archName) {
                    "aarch64",
                    "arm64" -> "aarch64"
                    else -> "x86_64"
                }
            val libName = System.mapLibraryName("a11_jvm")
            val resourcePath = "/a11/native/$osTag-$archTag/$libName"
            val stream =
                NativeLoader::class.java.getResourceAsStream(resourcePath)
                    ?: throw UnsatisfiedLinkError(
                        "Cannot find $libName via System.loadLibrary or resource $resourcePath"
                    )
            val tempFile = File.createTempFile("liba11_jvm_", "_$libName")
            tempFile.deleteOnExit()
            stream.use { input ->
                FileOutputStream(tempFile).use { output -> input.copyTo(output) }
            }
            System.load(tempFile.absolutePath)
            loaded.set(true)
        }
    }
}
