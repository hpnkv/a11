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

package a11.android

import android.content.ComponentCallbacks2
import android.content.Context
import android.content.res.Configuration
import java.io.File
import java.util.concurrent.CopyOnWriteArrayList

/** Android process-level host integration for TLS trust, audio devices, WebView, and lifecycle. */
object A11Android {
    private val listeners = CopyOnWriteArrayList<() -> Unit>()
    @Volatile private var installedTrustBridge: AndroidTrustBridge? = null
    @Volatile private var installedAudioBridge: AndroidAudioBridge? = null
    @Volatile private var installedWebRenderer: AndroidWebRenderer? = null

    /** Initializes JNI and installs Android TLS trust, AudioManager, and WebView bridges. */
    fun initialize(context: Context) {
        if (installedTrustBridge == null) {
            installedTrustBridge = AndroidTrustBridge.install()
        }
        if (installedAudioBridge == null) {
            installedAudioBridge = AndroidAudioBridge.install(context)
        }
        if (installedWebRenderer == null) {
            installedWebRenderer = AndroidWebRenderer.install(context)
        }
        context.applicationContext.registerComponentCallbacks(
            object : ComponentCallbacks2 {
                override fun onTrimMemory(level: Int) {
                    if (level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW) {
                        listeners.forEach { it() }
                    }
                }

                override fun onConfigurationChanged(newConfig: Configuration) = Unit

                override fun onLowMemory() {
                    listeners.forEach { it() }
                }
            }
        )
    }

    /** Returns an app-private directory suitable for durable SQLite ChunkStores. */
    fun defaultStoreDirectory(context: Context): File =
        File(context.applicationContext.filesDir, "a11_stores").apply { mkdirs() }

    /** Registers a memory-pressure callback for trimming host caches or closing idle sessions. */
    fun onMemoryPressure(callback: () -> Unit): AutoCloseable {
        listeners.add(callback)
        return AutoCloseable { listeners.remove(callback) }
    }
}
