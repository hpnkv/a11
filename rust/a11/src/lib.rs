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

//! Safe Rust bindings for the A11 concurrent action and streaming runtime.
//!
//! Native `a11::Future<T>` values implement [`std::future::Future`] directly
//! without a background driver thread, working with any Rust async executor.

mod actions;
mod buffer;
mod concurrency;
mod data;
mod error;
pub mod flow;
mod future;
mod net;
mod nodes;
pub mod sdk;
pub mod serial_tags;
mod service;
mod stores;
mod util;

use std::mem::size_of;
use std::ptr;

use crate::error::check_status;
use crate::util::{c_str_lossy, owned_string_into_string};

pub use crate::actions::{Action, ActionRegistry, ActionSchema, ActionSpawner, BoxFuture};
pub use crate::buffer::{Buffer, BufferBuilder, BufferSegments};
pub use crate::concurrency::{
    on_fiber, schedule, sleep_for, submit_task, BlockingPool, CancellationSource, Notification,
    Semaphore, SemaphorePermit, Strand, TaskGroup, TaskGroupPolicy,
};
pub use crate::data::{chunk_to_status, status_to_chunk, Chunk, WireMessage};
pub use crate::error::{Error, Status, StatusCode, StatusPayload};
pub use crate::future::UnitPromise as PromiseUnit;
pub use crate::future::{
    Http2ClientFuture, Int64Future, OptionalChunkFuture, OptionalWireMessageFuture,
    SemaphorePermitFuture, StatusFuture, UnitFuture, UnitPromise,
};
pub use crate::net::{
    CompressionAlgorithm, Http2Client, HttpProtocolPreference, HttpResponse, HttpSseServer,
    SignallingService, TcpServer, UdpServer, WebRtcServer, WebSocketServer,
    WebSocketSignallingServer, WireStream,
};
pub use crate::nodes::{AsyncNode, NodeMap, PutBatchResult, PutBytesItem, TakeChunksResult};
pub use crate::sdk::{audio, obs, search, web};
pub use crate::service::{Service, ServiceCallbacks, Session, SessionCallbacks, SessionWithRecv};
pub use crate::stores::{RedisClient, SqliteChunkStoreFactory};

/// Build capability bitmask flags reported by [`abi_info`].
pub mod features {
    pub const NONE: u64 = a11_sys::A11_FEATURE_NONE;
    pub const FOUNDATIONS: u64 = a11_sys::A11_FEATURE_FOUNDATIONS;
    pub const SEARCH: u64 = a11_sys::A11_FEATURE_SEARCH;
    pub const SEARCH_GIT: u64 = a11_sys::A11_FEATURE_SEARCH_GIT;
    pub const RUNTIME: u64 = a11_sys::A11_FEATURE_RUNTIME;
    pub const SQLITE: u64 = a11_sys::A11_FEATURE_SQLITE;
    pub const REDIS: u64 = a11_sys::A11_FEATURE_REDIS;
    pub const HTTP: u64 = a11_sys::A11_FEATURE_HTTP;
    pub const WEBRTC: u64 = a11_sys::A11_FEATURE_WEBRTC;
    pub const AUDIO: u64 = a11_sys::A11_FEATURE_AUDIO;
    pub const FLOW_ACTIONS: u64 = a11_sys::A11_FEATURE_FLOW_ACTIONS;
    pub const OTLP_HTTP: u64 = a11_sys::A11_FEATURE_OTLP_HTTP;
    pub const PROCESS_LOCAL: u64 = a11_sys::A11_FEATURE_PROCESS_LOCAL;
    pub const IO_SHM: u64 = a11_sys::A11_FEATURE_IO_SHM;
    pub const SHM_WIRE_STREAM: u64 = a11_sys::A11_FEATURE_SHM_WIRE_STREAM;
    pub const ZSTD: u64 = a11_sys::A11_FEATURE_ZSTD;
    pub const SEARCH_ACTIONS: u64 = a11_sys::A11_FEATURE_SEARCH_ACTIONS;
}

/// Native C ABI version, platform metadata, and enabled feature flags.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AbiInfo {
    pub abi_major: u32,
    pub abi_minor: u32,
    pub pointer_size: u32,
    pub features: u64,
    pub page_size: u64,
    pub version: String,
    pub target_os: String,
    pub target_arch: String,
}

impl AbiInfo {
    /// Returns `true` when every bit in `flag` is enabled in this build.
    pub fn has_feature(&self, flag: u64) -> bool {
        (self.features & flag) == flag
    }
}

/// Queries ABI version, capabilities, page size, and target metadata.
pub fn abi_info() -> Result<AbiInfo, Error> {
    let mut raw = a11_sys::a11_abi_info_t {
        struct_size: size_of::<a11_sys::a11_abi_info_t>() as u32,
        abi_major: 0,
        abi_minor: 0,
        pointer_size: 0,
        features: 0,
        page_size: 0,
        version: ptr::null(),
        target_os: ptr::null(),
        target_arch: ptr::null(),
    };
    check_status(unsafe { a11_sys::a11_query_abi_info(&mut raw) })?;
    Ok(AbiInfo {
        abi_major: raw.abi_major,
        abi_minor: raw.abi_minor,
        pointer_size: raw.pointer_size,
        features: raw.features,
        page_size: raw.page_size,
        version: unsafe { c_str_lossy(raw.version) },
        target_os: unsafe { c_str_lossy(raw.target_os) },
        target_arch: unsafe { c_str_lossy(raw.target_arch) },
    })
}

/// Live C ABI resource handle counts used for leak verification.
#[derive(Debug, Copy, Clone, Default, PartialEq, Eq)]
pub struct HandleCounters {
    pub live_statuses: u64,
    pub live_buffers: u64,
    pub live_futures: u64,
    pub live_promises: u64,
    pub live_runtime_handles: u64,
}

impl HandleCounters {
    /// Returns the sum of all live native handles across every category.
    pub fn total(&self) -> u64 {
        self.live_statuses
            + self.live_buffers
            + self.live_futures
            + self.live_promises
            + self.live_runtime_handles
    }
}

/// Returns current live handle counts from the native C ABI.
pub fn handle_counters() -> Result<HandleCounters, Error> {
    let mut raw = a11_sys::a11_handle_counters_t {
        struct_size: size_of::<a11_sys::a11_handle_counters_t>() as u32,
        ..Default::default()
    };
    check_status(unsafe { a11_sys::a11_get_handle_counters(&mut raw) })?;
    Ok(HandleCounters {
        live_statuses: raw.live_statuses,
        live_buffers: raw.live_buffers,
        live_futures: raw.live_futures,
        live_promises: raw.live_promises,
        live_runtime_handles: raw.live_runtime_handles,
    })
}

/// Captures the live parked-fiber introspection report.
pub fn fiber_report() -> Result<String, Error> {
    let mut raw = a11_sys::a11_owned_string_t::default();
    check_status(unsafe { a11_sys::a11_format_fiber_report(&mut raw) })?;
    Ok(unsafe { owned_string_into_string(&mut raw) })
}

/// Enables or disables the fiber stall watchdog (`0` disables).
pub fn set_fiber_watchdog_seconds(seconds: u32) {
    unsafe { a11_sys::a11_set_fiber_watchdog_seconds(seconds) };
}
