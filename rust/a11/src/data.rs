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
use std::ptr;

use crate::buffer::Buffer;
use crate::error::{check_status, Error, Status};
use crate::util::{bv, bytes_from_view, str_from_view, string_from_view, sv};

/// Immutable data chunk backed directly by inline `a11_chunk_t`.
pub struct Chunk {
    raw: a11_sys::a11_chunk_t,
}

unsafe impl Send for Chunk {}
unsafe impl Sync for Chunk {}

impl Chunk {
    /// Creates a chunk from raw bytes and MIME type without metadata attributes.
    pub fn new(data: &[u8], mimetype: &str) -> Result<Self, Error> {
        Self::with_attributes(data, mimetype, &[])
    }

    /// Creates a chunk with explicit binary metadata attributes.
    pub fn with_attributes(
        data: &[u8],
        mimetype: &str,
        attributes: &[(&str, &[u8])],
    ) -> Result<Self, Error> {
        let mut raw_attrs = Vec::with_capacity(attributes.len());
        for &(k, v) in attributes {
            raw_attrs.push(a11_sys::a11_kv_bytes_t {
                key: sv(k),
                value: bv(v),
            });
        }
        let attrs_ptr = if raw_attrs.is_empty() {
            ptr::null()
        } else {
            raw_attrs.as_ptr()
        };
        let mut raw = a11_sys::a11_chunk_t::default();
        check_status(unsafe {
            a11_sys::a11_chunk_init(bv(data), sv(mimetype), attrs_ptr, raw_attrs.len(), &mut raw)
        })?;
        Ok(Self { raw })
    }

    /// Decodes a chunk from its canonical MessagePack representation.
    pub fn from_msgpack(bytes: &[u8]) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_chunk_t::default();
        check_status(unsafe { a11_sys::a11_chunk_from_msgpack(bv(bytes), &mut raw) })?;
        Ok(Self { raw })
    }

    /// Encodes a [`Status`] value into its canonical `application/x-a11-status` chunk.
    pub fn from_status(status: &Status) -> Result<Self, Error> {
        status_to_chunk(status)
    }

    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_chunk_t) -> Self {
        Self { raw }
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_chunk_t {
        &self.raw
    }

    pub(crate) fn as_raw_mut(&mut self) -> *mut a11_sys::a11_chunk_t {
        &mut self.raw
    }

    /// Returns a borrowed view of the chunk's payload bytes.
    #[inline]
    pub fn data(&self) -> &[u8] {
        let view = unsafe { a11_sys::a11_chunk_data(&self.raw) };
        unsafe { bytes_from_view(view) }
    }

    /// Returns the chunk's MIME type (empty string if unset).
    #[inline]
    pub fn mimetype(&self) -> &str {
        let view = unsafe { a11_sys::a11_chunk_mimetype(&self.raw) };
        unsafe { str_from_view(view) }
    }

    /// Returns the number of metadata attributes attached to this chunk.
    pub fn attribute_count(&self) -> usize {
        unsafe { a11_sys::a11_chunk_attribute_count(&self.raw) }
    }

    /// Copies metadata attributes into owned `(key, value)` pairs.
    pub fn attributes(&self) -> Vec<(String, Vec<u8>)> {
        let count = self.attribute_count();
        if count == 0 {
            return Vec::new();
        }
        let mut raw = vec![
            a11_sys::a11_kv_bytes_t {
                key: a11_sys::a11_string_view_t {
                    data: ptr::null(),
                    size: 0,
                },
                value: a11_sys::a11_bytes_view_t {
                    data: ptr::null(),
                    size: 0,
                },
            };
            count
        ];
        let mut total: usize = 0;
        let written = unsafe {
            a11_sys::a11_chunk_read_attributes(&self.raw, raw.as_mut_ptr(), raw.len(), &mut total)
        };
        raw.truncate(written);
        raw.into_iter()
            .map(|kv| {
                let k = unsafe { string_from_view(kv.key) };
                let v = unsafe { bytes_from_view(kv.value) }.to_vec();
                (k, v)
            })
            .collect()
    }

    /// Encodes the chunk to MessagePack in a native [`Buffer`].
    pub fn to_msgpack(&self) -> Result<Buffer, Error> {
        let mut buf = a11_sys::a11_buffer_t::default();
        check_status(unsafe { a11_sys::a11_chunk_to_msgpack(&self.raw, &mut buf) })?;
        Ok(unsafe { Buffer::from_raw(buf) })
    }

    /// Returns `true` if this chunk carries an encoded A11 status record.
    pub fn is_status(&self) -> bool {
        unsafe { a11_sys::a11_chunk_is_status(&self.raw) }
    }

    /// Decodes a status chunk into a [`Status`] value.
    pub fn to_status(&self) -> Result<Status, Error> {
        chunk_to_status(self)
    }
}

impl Clone for Chunk {
    fn clone(&self) -> Self {
        let mut out = a11_sys::a11_chunk_t::default();
        check_status(unsafe { a11_sys::a11_chunk_clone(&self.raw, &mut out) })
            .expect("chunk clone cannot fail");
        Self { raw: out }
    }
}

impl Drop for Chunk {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_chunk_destroy(&mut self.raw) };
    }
}

impl fmt::Debug for Chunk {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Chunk")
            .field("mimetype", &self.mimetype())
            .field("len", &self.data().len())
            .field("attributes", &self.attribute_count())
            .finish()
    }
}

/// Encodes a [`Status`] into an `application/x-a11-status` [`Chunk`].
pub fn status_to_chunk(status: &Status) -> Result<Chunk, Error> {
    let guard = status.to_raw_guard();
    let mut raw = a11_sys::a11_chunk_t::default();
    check_status(unsafe { a11_sys::a11_status_to_chunk(guard.raw(), &mut raw) })?;
    Ok(unsafe { Chunk::from_raw(raw) })
}

/// Decodes an `application/x-a11-status` [`Chunk`] back into a [`Status`].
pub fn chunk_to_status(chunk: &Chunk) -> Result<Status, Error> {
    let mut decoded = a11_sys::A11_STATUS_OK_VALUE;
    check_status(unsafe { a11_sys::a11_chunk_to_status(chunk.as_raw(), &mut decoded) })?;
    Ok(Status::from_raw(decoded))
}

/// Wire message backed directly by inline `a11_wire_message_t`.
pub struct WireMessage {
    raw: a11_sys::a11_wire_message_t,
}

unsafe impl Send for WireMessage {}
unsafe impl Sync for WireMessage {}

impl WireMessage {
    /// Creates an empty wire message.
    pub fn new() -> Result<Self, Error> {
        let mut raw = a11_sys::a11_wire_message_t::default();
        check_status(unsafe { a11_sys::a11_wire_message_init_empty(&mut raw) })?;
        Ok(Self { raw })
    }

    /// Decodes a wire message from MessagePack bytes.
    pub fn from_msgpack(bytes: &[u8]) -> Result<Self, Error> {
        let mut raw = a11_sys::a11_wire_message_t::default();
        check_status(unsafe { a11_sys::a11_wire_message_from_msgpack(bv(bytes), &mut raw) })?;
        Ok(Self { raw })
    }

    pub(crate) unsafe fn from_raw(raw: a11_sys::a11_wire_message_t) -> Self {
        Self { raw }
    }

    pub(crate) fn as_raw(&self) -> *const a11_sys::a11_wire_message_t {
        &self.raw
    }

    /// Inserts or replaces a binary header entry.
    pub fn set_header(&mut self, key: &str, value: &[u8]) -> Result<(), Error> {
        check_status(unsafe {
            a11_sys::a11_wire_message_set_header(&mut self.raw, sv(key), bv(value))
        })
    }

    /// Appends a node fragment carrying `chunk` at sequence `seq`.
    pub fn add_node_fragment(
        &mut self,
        node_id: &str,
        chunk: &Chunk,
        seq: i32,
        continued: bool,
    ) -> Result<(), Error> {
        check_status(unsafe {
            a11_sys::a11_wire_message_add_node_fragment(
                &mut self.raw,
                sv(node_id),
                chunk.as_raw(),
                seq,
                continued,
            )
        })
    }

    /// Encodes the wire message to MessagePack in a native [`Buffer`].
    pub fn to_msgpack(&self) -> Result<Buffer, Error> {
        let mut buf = a11_sys::a11_buffer_t::default();
        check_status(unsafe { a11_sys::a11_wire_message_to_msgpack(&self.raw, &mut buf) })?;
        Ok(unsafe { Buffer::from_raw(buf) })
    }

    /// Returns the number of headers in this message.
    pub fn header_count(&self) -> usize {
        unsafe { a11_sys::a11_wire_message_header_count(&self.raw) }
    }

    /// Returns the number of node fragments in this message.
    pub fn fragment_count(&self) -> usize {
        unsafe { a11_sys::a11_wire_message_fragment_count(&self.raw) }
    }

    /// Returns the number of action messages in this message.
    pub fn action_count(&self) -> usize {
        unsafe { a11_sys::a11_wire_message_action_count(&self.raw) }
    }
}

impl Drop for WireMessage {
    fn drop(&mut self) {
        unsafe { a11_sys::a11_wire_message_destroy(&mut self.raw) };
    }
}

impl fmt::Debug for WireMessage {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("WireMessage")
            .field("headers", &self.header_count())
            .field("fragments", &self.fragment_count())
            .field("actions", &self.action_count())
            .finish()
    }
}
