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

/**
 * Factory opening durable SQLite-backed chunk stores under [dbPath].
 *
 * Pass an instance to [NodeMap] so nodes persist chunks in SQLite.
 */
class SQLiteChunkStoreFactory(dbPath: String) : AutoCloseable {
    private val owned: NativeCleaner.OwnedHandle

    init {
        NativeApi.ensureLoaded()
        owned =
            NativeCleaner.own(this, NativeApi.sqliteStoreFactoryCreate(dbPath)) {
                NativeApi.sqliteStoreFactoryRelease(it)
            }
    }

    internal val rawHandle: Long
        get() = owned.require()

    override fun close() = owned.close()
}

/** Shared Redis client handle backed by `a11_redis_client_t`. */
class RedisClient private constructor(raw: Long) : AutoCloseable {
    private val owned = NativeCleaner.own(this, raw) { NativeApi.redisClientRelease(it) }

    internal val rawHandle: Long
        get() = owned.require()

    override fun close() {
        val h = owned.getOrZero()
        if (h != 0L) {
            runCatching { NativeApi.redisClientClose(h) }
        }
        owned.close()
    }

    companion object {
        fun connectUrl(url: String): RedisClient {
            NativeApi.ensureLoaded()
            return RedisClient(NativeApi.redisClientConnectUrl(url))
        }
    }
}
