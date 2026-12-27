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

import java.lang.ref.PhantomReference
import java.lang.ref.ReferenceQueue
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong

/**
 * ReferenceQueue-backed handle reclamation that works on both JDK 21 and Android API 28+ (below
 * java.lang.ref.Cleaner's API 33 floor).
 */
internal object NativeCleaner {
    private val queue = ReferenceQueue<Any>()
    private val live = ConcurrentHashMap.newKeySet<HandleRef>()

    private class HandleRef(
        referent: Any,
        private val rawHandle: AtomicLong,
        private val releaser: (Long) -> Unit,
    ) : PhantomReference<Any>(referent, queue) {
        fun clean() {
            live.remove(this)
            val h = rawHandle.getAndSet(0L)
            if (h != 0L) {
                releaser(h)
            }
        }
    }

    init {
        val thread =
            Thread(
                {
                    while (true) {
                        try {
                            val ref = queue.remove() as? HandleRef
                            ref?.clean()
                        } catch (_: InterruptedException) {
                            // Keep draining leaked handles for process lifetime.
                        }
                    }
                },
                "a11-handle-cleaner",
            )
        thread.isDaemon = true
        thread.start()
    }

    class OwnedHandle(initial: Long, private val releaser: (Long) -> Unit) : AutoCloseable {
        private val handle = AtomicLong(initial)
        private var ref: HandleRef? = null

        fun register(owner: Any) {
            val r = HandleRef(owner, handle, releaser)
            live.add(r)
            ref = r
        }

        fun require(): Long {
            val h = handle.get()
            check(h != 0L) { "A11 native handle is already closed" }
            return h
        }

        fun getOrZero(): Long = handle.get()

        fun take(): Long {
            ref?.let {
                live.remove(it)
                it.clear()
            }
            return handle.getAndSet(0L)
        }

        override fun close() {
            ref?.let {
                live.remove(it)
                it.clear()
            }
            val h = handle.getAndSet(0L)
            if (h != 0L) {
                releaser(h)
            }
        }
    }

    fun own(owner: Any, handle: Long, releaser: (Long) -> Unit): OwnedHandle {
        val owned = OwnedHandle(handle, releaser)
        owned.register(owner)
        return owned
    }
}
