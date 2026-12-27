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

import a11.internal.NativeApi
import android.content.Context
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.os.Handler
import android.os.Looper
import java.util.concurrent.CopyOnWriteArrayList

/**
 * Exposes Android [AudioManager] capture devices and route-change notifications
 * to A11's native AAudio backend via JNI.
 */
class AndroidAudioBridge(context: Context) {
    private val audioManager =
        context.applicationContext.getSystemService(Context.AUDIO_SERVICE) as AudioManager
    private val routeListeners = CopyOnWriteArrayList<() -> Unit>()

    private val deviceCallback =
        object : AudioDeviceCallback() {
            override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>?) {
                routeListeners.forEach { it() }
            }

            override fun onAudioDevicesRemoved(removedDevices: Array<out AudioDeviceInfo>?) {
                routeListeners.forEach { it() }
            }
        }

    init {
        audioManager.registerAudioDeviceCallback(
            deviceCallback,
            Handler(Looper.getMainLooper()),
        )
    }

    /** Called from native code via JNI. Encodes "index|channels|sampleRate|default|name". */
    fun listInputDevices(): Array<String> {
        val inputs = audioManager.getDevices(AudioManager.GET_DEVICES_INPUTS)
        if (inputs.isEmpty()) {
            return arrayOf("0|1|48000.0|1|Android Default Microphone")
        }
        return Array(inputs.size) { i ->
            val dev = inputs[i]
            val channels = dev.channelCounts.maxOrNull()?.coerceAtLeast(1) ?: 1
            val rate = dev.sampleRates.maxOrNull()?.toDouble() ?: 48000.0
            val defaultFlag = if (i == 0) "1" else "0"
            val label =
                dev.productName?.toString()?.takeIf { it.isNotBlank() }
                    ?: "Android Input ${dev.id}"
            "${dev.id}|$channels|$rate|$defaultFlag|$label"
        }
    }

    fun onRouteChanged(listener: () -> Unit): AutoCloseable {
        routeListeners.add(listener)
        return AutoCloseable { routeListeners.remove(listener) }
    }

    fun close() {
        audioManager.unregisterAudioDeviceCallback(deviceCallback)
    }

    companion object {
        fun install(context: Context): AndroidAudioBridge {
            NativeApi.ensureLoaded()
            val bridge = AndroidAudioBridge(context)
            NativeApi.setAndroidAudioDevicesProvider(bridge)
            return bridge
        }

        fun uninstall() {
            NativeApi.ensureLoaded()
            NativeApi.setAndroidAudioDevicesProvider(null)
        }
    }
}
