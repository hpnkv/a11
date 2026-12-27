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

use std::fmt;
use std::mem::{self, MaybeUninit};
use std::ptr;
use std::slice;

use crate::error::{check_status, Error};
use crate::util::{bv, bytes_from_view};

/// Immutable segmented byte buffer backed directly by inline `a11_buffer_t`.
pub struct Buffer {
    raw: a11_sys::a11_buffer_t,
}

unsafe impl Send for Buffer {}
unsafe impl Sync for Buffer {}

impl Buffer {
    /// Creates an empty buffer.
    pub fn empty() -> Self {
        Self::from_bytes(&[]).expect("empty buffer init cannot fail")
    }

    /// Creates a buffer by copying `bytes` into native storage.
    pub fn from_bytes(bytes: &[u8]) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_buffer_t::default();
        check_status(unsafe { a11_sys::a11_buffer_init_copy(bv(bytes), &mut raw) })?;
        Ok(Self { raw })
    }

    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_buffer_t) -> Self {
        Self { raw }
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_buffer_t {
        &self.raw
    }

    /// Returns total length in bytes.
    #[inline]
    pub fn len(&self) -> usize {
        unsafe { a11_sys::a11_buffer_size(&self.raw) }
    }

    /// Returns `true` when the buffer has zero bytes.
    #[inline]
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Returns the number of non-empty contiguous Cord segments.
    pub fn segment_count(&self) -> usize {
        unsafe { a11_sys::a11_buffer_segment_count(&self.raw) }
    }

    /// Iterates over contiguous byte segments without coalescing or copying.
    pub fn segments(&self) -> BufferSegments<'_> {
        BufferSegments {
            buffer: self,
            next_index: 0,
            batch: [a11_sys::a11_bytes_view_t {
                data: ptr::null(),
                size: 0,
            }; 8],
            batch_pos: 0,
            batch_len: 0,
        }
    }

    /// Copies `[offset, offset + dst.len())` directly into `dst`.
    pub fn copy_to(&self, offset: usize, dst: &mut [u8]) -> Result<(), Error> {
        let dst_ptr = if dst.is_empty() {
            ptr::null_mut()
        } else {
            dst.as_mut_ptr()
        };
        check_status(unsafe { a11_sys::a11_buffer_copy_to(&self.raw, offset, dst_ptr, dst.len()) })
    }

    /// Copies the entire buffer into a contiguous `Vec<u8>`.
    pub fn to_vec(&self) -> Vec<u8> {
        let len = self.len();
        if len == 0 {
            return Vec::new();
        }
        let mut out = vec![0u8; len];
        self.copy_to(0, &mut out)
            .expect("buffer copy_to of exact length cannot fail");
        out
    }

    /// Creates a zero-copy retained slice `[offset, offset + length)`.
    pub fn slice(&self, offset: usize, length: usize) -> Result<Self, Error> {
        self.slice_impl(offset, length, false)
    }

    /// Creates a detached slice `[offset, offset + length)` that does not pin
    /// a larger backing slab.
    pub fn detached_slice(&self, offset: usize, length: usize) -> Result<Self, Error> {
        self.slice_impl(offset, length, true)
    }

    fn slice_impl(&self, offset: usize, length: usize, detach: bool) -> Result<Self, Error> {
        let mut out = a11_sys::a11_buffer_t::default();
        check_status(unsafe {
            a11_sys::a11_buffer_slice(&self.raw, offset, length, detach, &mut out)
        })?;
        Ok(Self { raw: out })
    }
}

impl Clone for Buffer {
    fn clone(&self) -> Self {
        let mut out = a11_sys::a11_buffer_t::default();
        check_status(unsafe { a11_sys::a11_buffer_clone(&self.raw, &mut out) })
            .expect("buffer clone cannot fail");
        Self { raw: out }
    }
}

impl Drop for Buffer {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_buffer_destroy(&mut self.raw) };
    }
}

impl PartialEq for Buffer {
    fn eq(&self, other: &Self) -> bool {
        if self.len() != other.len() {
            return false;
        }
        self.to_vec() == other.to_vec()
    }
}

impl Eq for Buffer {}

impl fmt::Debug for Buffer {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Buffer")
            .field("len", &self.len())
            .field("segments", &self.segment_count())
            .finish()
    }
}

/// Iterator over non-empty contiguous byte slices in a [`Buffer`].
pub struct BufferSegments<'a> {
    buffer: &'a Buffer,
    next_index: usize,
    batch: [a11_sys::a11_bytes_view_t; 8],
    batch_pos: usize,
    batch_len: usize,
}

impl<'a> Iterator for BufferSegments<'a> {
    type Item = &'a [u8];

    fn next(&mut self) -> Option<Self::Item> {
        if self.batch_pos >= self.batch_len {
            let n = unsafe {
                a11_sys::a11_buffer_segments(
                    &self.buffer.raw,
                    self.next_index,
                    self.batch.as_mut_ptr(),
                    self.batch.len(),
                )
            };
            if n == 0 {
                return None;
            }
            self.next_index += n;
            self.batch_pos = 0;
            self.batch_len = n;
        }
        let view = self.batch[self.batch_pos];
        self.batch_pos += 1;
        Some(unsafe { bytes_from_view(view) })
    }
}

/// Single-owner streaming slab builder backed inline by `a11_buffer_builder_t`.
pub struct BufferBuilder {
    raw: a11_sys::a11_buffer_builder_t,
}

unsafe impl Send for BufferBuilder {}

impl BufferBuilder {
    /// Initializes a builder with `slab_bytes` (0 selects the native default).
    pub fn new(slab_bytes: usize) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_buffer_builder_t::default();
        check_status(unsafe { a11_sys::a11_buffer_builder_init(slab_bytes, &mut raw) })?;
        Ok(Self { raw })
    }

    /// Appends borrowed bytes into the builder.
    pub fn append(&mut self, bytes: &[u8]) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_buffer_builder_append(&mut self.raw, bv(bytes)) })
    }

    /// Moves an existing [`Buffer`] into the builder without copying.
    pub fn append_buffer(&mut self, mut buffer: Buffer) -> Result<(), Error> {
        let st =
            unsafe { a11_sys::a11_buffer_builder_append_buffer(&mut self.raw, &mut buffer.raw) };
        if a11_sys::a11_status_is_ok(st) {
            // C already destroyed move_buffer and decremented the counter.
            mem::forget(buffer);
            Ok(())
        } else {
            Err(Error::from_raw(st))
        }
    }

    /// Reserves an uninitialized writable span of `[min_bytes, max_bytes]`
    /// directly inside the active native slab. Call [`Self::advance`] with the
    /// number of bytes written after filling the slice.
    pub fn reserve(
        &mut self,
        min_bytes: usize,
        max_bytes: usize,
    ) -> Result<&mut [MaybeUninit<u8>], Error> {
        let mut ptr_out: *mut u8 = ptr::null_mut();
        let mut cap_out: usize = 0;
        check_status(unsafe {
            a11_sys::a11_buffer_builder_reserve(
                &mut self.raw,
                min_bytes,
                max_bytes,
                &mut ptr_out,
                &mut cap_out,
            )
        })?;
        if cap_out == 0 || ptr_out.is_null() {
            Ok(&mut [])
        } else {
            Ok(unsafe { slice::from_raw_parts_mut(ptr_out.cast::<MaybeUninit<u8>>(), cap_out) })
        }
    }

    /// Commits `written_bytes` written into the most recent [`Self::reserve`]
    /// span.
    pub fn advance(&mut self, written_bytes: usize) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_buffer_builder_advance(&mut self.raw, written_bytes) })
    }

    /// Finalizes the builder into an immutable [`Buffer`].
    pub fn commit(mut self) -> Result<Buffer, Error> {
        let mut out = a11_sys::a11_buffer_t::default();
        check_status(unsafe { a11_sys::a11_buffer_builder_commit(&mut self.raw, &mut out) })?;
        Ok(Buffer { raw: out })
    }
}

impl Drop for BufferBuilder {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_buffer_builder_destroy(&mut self.raw) };
    }
}
