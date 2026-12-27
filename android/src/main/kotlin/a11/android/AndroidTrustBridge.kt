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
import android.net.http.X509TrustManagerExtensions
import java.io.ByteArrayInputStream
import java.security.KeyStore
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import javax.net.ssl.TrustManagerFactory
import javax.net.ssl.X509TrustManager

/**
 * Host-aware Android TLS verifier backed by [X509TrustManagerExtensions].
 *
 * Installed into A11's native OpenSSL trust path via [install] so system and user-configured
 * Network Security Config trust anchors apply to HTTP/1.1, HTTP/2, HTTP/3, and WebSockets.
 */
class AndroidTrustBridge(trustManager: X509TrustManager? = null) {
    private val extensions: X509TrustManagerExtensions

    init {
        val tm = trustManager ?: defaultTrustManager()
        extensions = X509TrustManagerExtensions(tm)
    }

    /** Called from native code via JNI; returns true only when the full chain validates. */
    fun verify(derChain: Array<ByteArray>, hostname: String): Boolean {
        if (derChain.isEmpty() || hostname.isBlank()) return false
        return try {
            val cf = CertificateFactory.getInstance("X.509")
            val chain =
                Array(derChain.size) { i ->
                    cf.generateCertificate(ByteArrayInputStream(derChain[i])) as X509Certificate
                }
            val authType = chain[0].publicKey.algorithm.ifBlank { "RSA" }
            extensions.checkServerTrusted(chain, authType, hostname)
            true
        } catch (_: Throwable) {
            false
        }
    }

    companion object {
        private fun defaultTrustManager(): X509TrustManager {
            val tmf = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm())
            tmf.init(null as KeyStore?)
            return tmf.trustManagers.filterIsInstance<X509TrustManager>().first()
        }

        fun install(trustManager: X509TrustManager? = null): AndroidTrustBridge {
            NativeApi.ensureLoaded()
            val bridge = AndroidTrustBridge(trustManager)
            NativeApi.setAndroidTlsVerifier(bridge)
            return bridge
        }

        fun uninstall() {
            NativeApi.ensureLoaded()
            NativeApi.setAndroidTlsVerifier(null)
        }
    }
}
