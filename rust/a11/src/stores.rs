// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

use std::cell::UnsafeCell;

use crate::error::{check_status, Error};
use crate::util::sv;

/// Persistent SQLite chunk store factory backed inline by
/// `a11_sqlite_chunk_store_factory_t`.
pub struct SqliteChunkStoreFactory {
    raw: a11_sys::a11_sqlite_chunk_store_factory_t,
}

unsafe impl Send for SqliteChunkStoreFactory {}
unsafe impl Sync for SqliteChunkStoreFactory {}

impl SqliteChunkStoreFactory {
    /// Opens or creates a SQLite store database at `db_path`.
    pub fn new(db_path: &str) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_sqlite_chunk_store_factory_t::default();
        check_status(unsafe {
            a11_sys::a11_sqlite_chunk_store_factory_init(sv(db_path), &mut raw)
        })?;
        Ok(Self { raw })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_sqlite_chunk_store_factory_t {
        &self.raw
    }
}

impl Drop for SqliteChunkStoreFactory {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_sqlite_chunk_store_factory_destroy(&mut self.raw) };
    }
}

/// Redis client handle backed inline by `a11_redis_client_t`.
pub struct RedisClient {
    raw: UnsafeCell<a11_sys::a11_redis_client_t>,
}

unsafe impl Send for RedisClient {}
unsafe impl Sync for RedisClient {}

impl RedisClient {
    /// Connects to a Redis server using a `redis://` or `rediss://` URL.
    pub fn connect_url(url: &str) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_redis_client_t::default();
        check_status(unsafe { a11_sys::a11_redis_client_connect_url(sv(url), &mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_redis_client_t {
        self.raw.get()
    }

    /// Closes the client connection.
    pub fn close(&self) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_redis_client_close(self.raw.get()) })
    }
}

impl Drop for RedisClient {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_redis_client_destroy(self.raw.get_mut()) };
    }
}
