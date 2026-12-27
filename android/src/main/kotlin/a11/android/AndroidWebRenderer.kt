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
import android.annotation.SuppressLint
import android.content.Context
import android.os.Handler
import android.os.Looper
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * App-hosted Android [WebView] renderer wired into `a11::sdk::http::RenderWebPage`.
 *
 * Marshals WebView creation, navigation, DOM extraction, and teardown onto the
 * Android main looper while isolating web content from app files and native bridges.
 */
class AndroidWebRenderer(context: Context) {
    private val appContext = context.applicationContext
    private val mainHandler = Handler(Looper.getMainLooper())

    /**
     * Called from native code via JNI.
     * Returns `[statusCode, finalUrl, html, text]`.
     */
    @SuppressLint("SetJavaScriptEnabled")
    fun render(
        url: String,
        userAgent: String,
        maxRedirects: Int,
        timeoutMs: Long,
        @Suppress("UNUSED_PARAMETER") includeImage: Boolean,
    ): Array<String> {
        val scheme = android.net.Uri.parse(url).scheme?.lowercase()
        if (scheme != "http" && scheme != "https") {
            throw IllegalArgumentException("Unsupported web render scheme: $scheme")
        }
        val latch = CountDownLatch(1)
        val statusCode = AtomicInteger(200)
        val finalUrl = AtomicReference(url)
        val html = AtomicReference("")
        val text = AtomicReference("")
        val webViewRef = AtomicReference<WebView?>(null)
        val redirects = AtomicInteger(0)

        mainHandler.post {
            val view = WebView(appContext)
            webViewRef.set(view)
            view.settings.apply {
                javaScriptEnabled = true
                allowFileAccess = false
                allowContentAccess = false
                cacheMode = WebSettings.LOAD_NO_CACHE
                if (userAgent.isNotBlank()) {
                    userAgentString = userAgent
                }
            }
            view.webViewClient =
                object : WebViewClient() {
                    override fun shouldOverrideUrlLoading(
                        view: WebView?,
                        request: WebResourceRequest?,
                    ): Boolean {
                        val reqScheme = request?.url?.scheme?.lowercase()
                        if (reqScheme != "http" && reqScheme != "https") {
                            statusCode.set(403)
                            latch.countDown()
                            return true
                        }
                        if (request.isForMainFrame && redirects.incrementAndGet() > maxRedirects) {
                            statusCode.set(310)
                            latch.countDown()
                            return true
                        }
                        return false
                    }

                    override fun onReceivedHttpError(
                        view: WebView?,
                        request: WebResourceRequest?,
                        errorResponse: WebResourceResponse?,
                    ) {
                        if (request?.isForMainFrame == true && errorResponse != null) {
                            statusCode.set(errorResponse.statusCode)
                        }
                    }

                    override fun onReceivedError(
                        view: WebView?,
                        request: WebResourceRequest?,
                        error: WebResourceError?,
                    ) {
                        if (request?.isForMainFrame == true) {
                            statusCode.set(500)
                            latch.countDown()
                        }
                    }

                    override fun onPageFinished(v: WebView?, loadedUrl: String?) {
                        if (!loadedUrl.isNullOrBlank()) {
                            finalUrl.set(loadedUrl)
                        }
                        v?.evaluateJavascript(
                            "(function(){return document.documentElement.outerHTML;})()",
                        ) { rawHtml ->
                            html.set(unescapeJsString(rawHtml))
                            v.evaluateJavascript(
                                "(function(){return document.body ? document.body.innerText : '';})()",
                            ) { rawText ->
                                text.set(unescapeJsString(rawText))
                                latch.countDown()
                            }
                        } ?: latch.countDown()
                    }
                }
            view.loadUrl(url)
        }

        val waitMs = if (timeoutMs > 0) timeoutMs else 15_000L
        latch.await(waitMs, TimeUnit.MILLISECONDS)

        mainHandler.post {
            webViewRef.getAndSet(null)?.let { v ->
                v.stopLoading()
                v.webViewClient = WebViewClient()
                v.destroy()
            }
        }
        return arrayOf(
            statusCode.get().toString(),
            finalUrl.get(),
            html.get(),
            text.get(),
        )
    }

    private fun unescapeJsString(raw: String?): String {
        if (raw == null || raw == "null") return ""
        val inner = if (raw.length >= 2 && raw.startsWith("\"") && raw.endsWith("\"")) {
            raw.substring(1, raw.length - 1)
        } else {
            raw
        }
        return inner
            .replace("\\u003C", "<")
            .replace("\\u003c", "<")
            .replace("\\u003E", ">")
            .replace("\\u003e", ">")
            .replace("\\n", "\n")
            .replace("\\r", "\r")
            .replace("\\t", "\t")
            .replace("\\\"", "\"")
            .replace("\\\\", "\\")
    }

    companion object {
        fun install(context: Context): AndroidWebRenderer {
            NativeApi.ensureLoaded()
            val renderer = AndroidWebRenderer(context)
            NativeApi.setAndroidWebRenderer(renderer)
            return renderer
        }

        fun uninstall() {
            NativeApi.ensureLoaded()
            NativeApi.setAndroidWebRenderer(null)
        }
    }
}
