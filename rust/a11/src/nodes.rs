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
use std::mem::MaybeUninit;
use std::ptr;
use std::time::Duration;

use crate::buffer::Buffer;
use crate::data::Chunk;
use crate::error::{check_status, Error};
use crate::future::{OptionalChunkFuture, UnitFuture};
use crate::stores::{RedisClient, SqliteChunkStoreFactory};
use crate::util::{bv, copy_string, sv, timeout_to_nanos};

/// Thread-safe map of named [`AsyncNode`] streams backed inline by `a11_node_map_t`.
pub struct NodeMap {
    raw: UnsafeCell<a11_sys::a11_node_map_t>,
}

unsafe impl Send for NodeMap {}
unsafe impl Sync for NodeMap {}

impl NodeMap {
    /// Creates an in-memory node map.
    pub fn new() -> Result<Self, Error> {
        let mut raw = a11_sys::a11_node_map_t::default();
        check_status(unsafe { a11_sys::a11_node_map_init(&mut raw) })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Creates a node map whose chunk stores persist into `factory`.
    pub fn with_sqlite_factory(factory: &SqliteChunkStoreFactory) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_node_map_t::default();
        check_status(unsafe {
            a11_sys::a11_node_map_init_with_sqlite_factory(factory.as_raw(), &mut raw)
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    /// Creates a node map backed by Redis with an optional key prefix.
    pub fn with_redis_client(client: &RedisClient, key_prefix: &str) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_node_map_t::default();
        check_status(unsafe {
            a11_sys::a11_node_map_init_with_redis_client(client.as_raw(), sv(key_prefix), &mut raw)
        })?;
        Ok(Self {
            raw: UnsafeCell::new(raw),
        })
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_node_map_t {
        self.raw.get()
    }

    /// Returns the node named `node_id`, creating it if absent.
    pub fn get(&self, node_id: &str) -> Result<AsyncNode, Error> {
        let mut node = a11_sys::a11_async_node_t::default();
        check_status(unsafe { a11_sys::a11_node_map_get(self.raw.get(), sv(node_id), &mut node) })?;
        Ok(unsafe { AsyncNode::from_raw(node) })
    }

    /// Returns the node named `node_id` if it already exists.
    pub fn get_if_exists(&self, node_id: &str) -> Result<Option<AsyncNode>, Error> {
        let mut found = false;
        let mut node = a11_sys::a11_async_node_t::default();
        check_status(unsafe {
            a11_sys::a11_node_map_get_if_exists(self.raw.get(), sv(node_id), &mut found, &mut node)
        })?;
        if found {
            Ok(Some(unsafe { AsyncNode::from_raw(node) }))
        } else {
            Ok(None)
        }
    }

    /// Returns `true` if `node_id` is present in the map.
    pub fn contains(&self, node_id: &str) -> bool {
        unsafe { a11_sys::a11_node_map_contains(self.raw.get(), sv(node_id)) }
    }

    /// Returns the number of nodes currently tracked in the map.
    pub fn len(&self) -> usize {
        unsafe { a11_sys::a11_node_map_size(self.raw.get()) }
    }

    /// Returns `true` when the map holds no nodes.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

impl Drop for NodeMap {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_node_map_destroy(self.raw.get_mut()) };
    }
}

/// Borrowed descriptor for one item in [`AsyncNode::put_bytes_batch`].
#[derive(Debug, Copy, Clone)]
pub struct PutBytesItem<'a> {
    pub data: &'a [u8],
    pub mimetype: &'a str,
    pub final_chunk: bool,
}

/// Result of a batched write via [`AsyncNode::put_bytes_batch`].
pub struct PutBatchResult {
    pub submitted: usize,
    pub pending: Option<UnitFuture>,
}

/// Result of a nonblocking batch read via [`AsyncNode::try_take_chunks`].
pub struct TakeChunksResult {
    pub chunks: Vec<Chunk>,
    pub eof: bool,
    pub pending: Option<OptionalChunkFuture>,
}

/// Thread-safe asynchronous chunk stream backed inline by `a11_async_node_t`.
pub struct AsyncNode {
    raw: UnsafeCell<a11_sys::a11_async_node_t>,
}

unsafe impl Send for AsyncNode {}
unsafe impl Sync for AsyncNode {}

impl AsyncNode {
    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_async_node_t) -> Self {
        Self {
            raw: UnsafeCell::new(raw),
        }
    }

    /// Returns the node's identifier.
    pub fn id(&self) -> Result<String, Error> {
        copy_string(|dst, cap, out_len| unsafe {
            a11_sys::a11_async_node_get_id_copy(self.raw.get(), dst, cap, out_len)
        })
    }

    /// Moves `chunk` into the node and returns a future for write admission.
    pub fn put(&self, mut chunk: Chunk, final_chunk: bool) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_async_node_put_chunk_move(
                self.raw.get(),
                chunk.as_raw_mut(),
                final_chunk,
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Copies `chunk` into the node and returns a future for write admission.
    pub fn put_chunk(&self, chunk: &Chunk, final_chunk: bool) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_async_node_put_chunk(self.raw.get(), chunk.as_raw(), final_chunk, &mut fut)
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Writes a native [`Buffer`] with `mimetype` into the node.
    pub fn put_buffer(
        &self,
        buffer: &Buffer,
        mimetype: &str,
        final_chunk: bool,
    ) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_async_node_put_buffer(
                self.raw.get(),
                buffer.as_raw(),
                sv(mimetype),
                final_chunk,
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Writes borrowed bytes with `mimetype` into the node.
    pub fn put_bytes(
        &self,
        data: &[u8],
        mimetype: &str,
        final_chunk: bool,
    ) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_async_node_put_bytes(
                self.raw.get(),
                bv(data),
                sv(mimetype),
                final_chunk,
                &mut fut,
            )
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Submits a batch of byte chunks in a single C crossing.
    pub fn put_bytes_batch(&self, items: &[PutBytesItem<'_>]) -> Result<PutBatchResult, Error> {
        if items.is_empty() {
            return Ok(PutBatchResult {
                submitted: 0,
                pending: None,
            });
        }
        let to_raw = |item: &PutBytesItem<'_>| a11_sys::a11_put_bytes_item_t {
            data: bv(item.data),
            mimetype: sv(item.mimetype),
            final_chunk: item.final_chunk,
            reserved: [0; 7],
        };

        let mut submitted: usize = 0;
        let mut has_pending = false;
        let mut pending_raw = a11_sys::a11_future_unit_t::default();

        if items.len() <= 64 {
            let mut stack: [MaybeUninit<a11_sys::a11_put_bytes_item_t>; 64] =
                [MaybeUninit::uninit(); 64];
            for (dst, src) in stack.iter_mut().zip(items.iter()) {
                dst.write(to_raw(src));
            }
            check_status(unsafe {
                a11_sys::a11_async_node_put_bytes_batch(
                    self.raw.get(),
                    stack.as_ptr().cast::<a11_sys::a11_put_bytes_item_t>(),
                    items.len(),
                    &mut submitted,
                    &mut has_pending,
                    &mut pending_raw,
                )
            })?;
        } else {
            let heap: Vec<_> = items.iter().map(to_raw).collect();
            check_status(unsafe {
                a11_sys::a11_async_node_put_bytes_batch(
                    self.raw.get(),
                    heap.as_ptr(),
                    heap.len(),
                    &mut submitted,
                    &mut has_pending,
                    &mut pending_raw,
                )
            })?;
        }

        let pending = if has_pending {
            Some(unsafe { UnitFuture::from_raw(pending_raw) })
        } else {
            None
        };
        Ok(PutBatchResult { submitted, pending })
    }

    /// Marks the end of writes; optionally waits for store confirmation and
    /// closes the writer.
    pub fn finalize(&self, wait: bool, close_writer: bool) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_async_node_finalize(self.raw.get(), wait, close_writer, &mut fut)
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Returns a future for the next chunk (`Ok(None)` indicates EOF).
    pub fn next_chunk(&self, timeout: Option<Duration>) -> Result<OptionalChunkFuture, Error> {
        let mut fut = a11_sys::a11_future_optional_chunk_t::default();
        check_status(unsafe {
            a11_sys::a11_async_node_next_chunk(self.raw.get(), timeout_to_nanos(timeout), &mut fut)
        })?;
        Ok(unsafe { OptionalChunkFuture::from_raw(fut) })
    }

    /// Takes up to `max_chunks` already-ready chunks in one C crossing.
    /// When `arm_pending` is `true` and zero chunks are ready, returns a
    /// pending [`OptionalChunkFuture`] in [`TakeChunksResult::pending`].
    pub fn try_take_chunks(
        &self,
        max_chunks: usize,
        pending_timeout: Option<Duration>,
        arm_pending: bool,
    ) -> Result<TakeChunksResult, Error> {
        let mut chunks = Vec::new();
        let (eof, pending) =
            self.try_take_into_impl(&mut chunks, max_chunks, pending_timeout, arm_pending)?;
        Ok(TakeChunksResult {
            chunks,
            eof,
            pending,
        })
    }

    /// Takes up to `max` already-ready chunks directly into `out`, reusing its
    /// existing allocation across streaming iterations. Returns the number of
    /// chunks appended to `out`.
    pub fn try_take_into(&self, out: &mut Vec<Chunk>, max: usize) -> Result<usize, Error> {
        let before = out.len();
        let _ = self.try_take_into_impl(out, max, Some(Duration::ZERO), false)?;
        Ok(out.len() - before)
    }

    fn try_take_into_impl(
        &self,
        out: &mut Vec<Chunk>,
        max_chunks: usize,
        pending_timeout: Option<Duration>,
        arm_pending: bool,
    ) -> Result<(bool, Option<OptionalChunkFuture>), Error> {
        if max_chunks == 0 {
            return Ok((false, None));
        }
        let mut count: usize = 0;
        let mut eof = false;
        let mut has_pending = false;
        let mut pending_raw = a11_sys::a11_future_optional_chunk_t::default();
        let (has_pending_ptr, pending_ptr) = if arm_pending {
            (&mut has_pending as *mut bool, &mut pending_raw as *mut _)
        } else {
            (ptr::null_mut(), ptr::null_mut())
        };

        if max_chunks <= 64 {
            let mut stack: [MaybeUninit<a11_sys::a11_chunk_t>; 64] = [MaybeUninit::uninit(); 64];
            check_status(unsafe {
                a11_sys::a11_async_node_try_take_chunks(
                    self.raw.get(),
                    stack.as_mut_ptr().cast::<a11_sys::a11_chunk_t>(),
                    max_chunks,
                    timeout_to_nanos(pending_timeout),
                    &mut count,
                    &mut eof,
                    has_pending_ptr,
                    pending_ptr,
                )
            })?;
            out.reserve(count);
            for slot in stack.iter().take(count) {
                out.push(unsafe { Chunk::from_raw(slot.assume_init()) });
            }
        } else {
            let mut heap: Vec<MaybeUninit<a11_sys::a11_chunk_t>> =
                vec![MaybeUninit::uninit(); max_chunks];
            check_status(unsafe {
                a11_sys::a11_async_node_try_take_chunks(
                    self.raw.get(),
                    heap.as_mut_ptr().cast::<a11_sys::a11_chunk_t>(),
                    max_chunks,
                    timeout_to_nanos(pending_timeout),
                    &mut count,
                    &mut eof,
                    has_pending_ptr,
                    pending_ptr,
                )
            })?;
            out.reserve(count);
            for slot in heap.iter().take(count) {
                out.push(unsafe { Chunk::from_raw(slot.assume_init()) });
            }
        }

        let pending = if arm_pending && has_pending {
            Some(unsafe { OptionalChunkFuture::from_raw(pending_raw) })
        } else {
            None
        };
        Ok((eof, pending))
    }

    /// Waits for the node's outbound writer buffer to drain.
    pub fn drain(&self) -> Result<UnitFuture, Error> {
        let mut fut = a11_sys::a11_future_unit_t::default();
        check_status(unsafe {
            a11_sys::a11_async_node_wait_for_buffer_to_drain(self.raw.get(), &mut fut)
        })?;
        Ok(unsafe { UnitFuture::from_raw(fut) })
    }

    /// Cancels an active reader wait.
    pub fn cancel_reader(&self) {
        unsafe { a11_sys::a11_async_node_cancel_reader(self.raw.get()) };
    }

    /// Aborts the node with a terminal error status.
    pub fn abort(&self, err: &Error) {
        let guard = err.to_raw_guard();
        unsafe { a11_sys::a11_async_node_abort_with_status(self.raw.get(), guard.raw()) };
    }

    /// Closes the node's writer and reader state.
    pub fn close(&self) {
        unsafe { a11_sys::a11_async_node_close(self.raw.get()) };
    }
}

impl Drop for AsyncNode {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_async_node_destroy(self.raw.get_mut()) };
    }
}
