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

//! Raw FFI declarations matching `cpp/a11/c_api/*.h`.

#![allow(non_camel_case_types)]

use std::ffi::{c_char, c_void};

/* --- Core constants and types (core.h) ---------------------------------- */

pub const A11_C_ABI_MAJOR: u32 = 2;
pub const A11_C_ABI_MINOR: u32 = 2;

pub const A11_FEATURE_NONE: u64 = 0;
pub const A11_FEATURE_FOUNDATIONS: u64 = 1u64 << 0;
pub const A11_FEATURE_SEARCH: u64 = 1u64 << 1;
pub const A11_FEATURE_SEARCH_GIT: u64 = 1u64 << 2;
pub const A11_FEATURE_RUNTIME: u64 = 1u64 << 3;
pub const A11_FEATURE_SQLITE: u64 = 1u64 << 4;
pub const A11_FEATURE_REDIS: u64 = 1u64 << 5;
pub const A11_FEATURE_HTTP: u64 = 1u64 << 6;
pub const A11_FEATURE_WEBRTC: u64 = 1u64 << 7;
pub const A11_FEATURE_AUDIO: u64 = 1u64 << 8;
pub const A11_FEATURE_FLOW_ACTIONS: u64 = 1u64 << 9;
pub const A11_FEATURE_OTLP_HTTP: u64 = 1u64 << 10;
pub const A11_FEATURE_PROCESS_LOCAL: u64 = 1u64 << 11;
pub const A11_FEATURE_IO_SHM: u64 = 1u64 << 12;
pub const A11_FEATURE_SHM_WIRE_STREAM: u64 = 1u64 << 13;
pub const A11_FEATURE_ZSTD: u64 = 1u64 << 14;
pub const A11_FEATURE_SEARCH_ACTIONS: u64 = 1u64 << 15;

pub const A11_STATUS_OK: i32 = 0;
pub const A11_STATUS_CANCELLED: i32 = 1;
pub const A11_STATUS_UNKNOWN: i32 = 2;
pub const A11_STATUS_INVALID_ARGUMENT: i32 = 3;
pub const A11_STATUS_DEADLINE_EXCEEDED: i32 = 4;
pub const A11_STATUS_NOT_FOUND: i32 = 5;
pub const A11_STATUS_ALREADY_EXISTS: i32 = 6;
pub const A11_STATUS_PERMISSION_DENIED: i32 = 7;
pub const A11_STATUS_RESOURCE_EXHAUSTED: i32 = 8;
pub const A11_STATUS_FAILED_PRECONDITION: i32 = 9;
pub const A11_STATUS_ABORTED: i32 = 10;
pub const A11_STATUS_OUT_OF_RANGE: i32 = 11;
pub const A11_STATUS_UNIMPLEMENTED: i32 = 12;
pub const A11_STATUS_INTERNAL: i32 = 13;
pub const A11_STATUS_UNAVAILABLE: i32 = 14;
pub const A11_STATUS_DATA_LOSS: i32 = 15;
pub const A11_STATUS_UNAUTHENTICATED: i32 = 16;

pub const A11_TIME_FINITE: i32 = 0;
pub const A11_TIME_INFINITE_FUTURE: i32 = 1;
pub const A11_TIME_INFINITE_PAST: i32 = 2;

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct a11_abi_info_t {
    pub struct_size: u32,
    pub abi_major: u32,
    pub abi_minor: u32,
    pub pointer_size: u32,
    pub features: u64,
    pub page_size: u64,
    pub version: *const c_char,
    pub target_os: *const c_char,
    pub target_arch: *const c_char,
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct a11_bytes_view_t {
    pub data: *const u8,
    pub size: usize,
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct a11_string_view_t {
    pub data: *const c_char,
    pub size: usize,
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct a11_kv_bytes_t {
    pub key: a11_string_view_t,
    pub value: a11_bytes_view_t,
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct a11_kv_string_t {
    pub key: a11_string_view_t,
    pub value: a11_string_view_t,
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_time_t {
    pub unix_nanos: i64,
    pub kind: i32,
    pub reserved: i32,
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_duration_t {
    pub nanos: i64,
    pub kind: i32,
    pub reserved: i32,
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_status_t {
    pub _opaque: usize,
}

pub const A11_STATUS_OK_VALUE: a11_status_t = a11_status_t { _opaque: 0 };

#[inline]
pub const fn a11_status_is_ok(status: a11_status_t) -> bool {
    status._opaque == 0
}

#[inline]
pub const fn a11_time_infinite_future() -> a11_time_t {
    a11_time_t {
        unix_nanos: 0,
        kind: A11_TIME_INFINITE_FUTURE,
        reserved: 0,
    }
}

#[inline]
pub const fn a11_time_from_unix_nanos(unix_nanos: i64) -> a11_time_t {
    a11_time_t {
        unix_nanos,
        kind: A11_TIME_FINITE,
        reserved: 0,
    }
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_owned_string_t {
    pub _opaque: [u8; 32],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_handle_counters_t {
    pub struct_size: u32,
    pub reserved: u32,
    pub live_statuses: u64,
    pub live_buffers: u64,
    pub live_futures: u64,
    pub live_promises: u64,
    pub live_runtime_handles: u64,
}

/* --- I/O value types (io.h) --------------------------------------------- */

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_buffer_t {
    pub _opaque: [u8; 32],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_buffer_builder_t {
    pub _opaque: [u8; 96],
}

impl Default for a11_buffer_builder_t {
    fn default() -> Self {
        Self { _opaque: [0; 96] }
    }
}

/* --- Concurrency value types (concurrency.h) ---------------------------- */

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_cancellation_source_t {
    pub _opaque: [u8; 16],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_future_unit_t {
    pub _opaque: [u8; 32],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_future_status_t {
    pub _opaque: [u8; 32],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_future_int64_t {
    pub _opaque: [u8; 32],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_promise_unit_t {
    pub _opaque: [u8; 16],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_blocking_pool_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_strand_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_task_group_t {
    pub _opaque: [usize; 2],
}

pub const A11_TASK_GROUP_RUN_TO_COMPLETION: i32 = 0;
pub const A11_TASK_GROUP_FAIL_FAST: i32 = 1;

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_semaphore_t {
    pub _opaque: [usize; 2],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_semaphore_permit_t {
    pub _opaque: [u8; 32],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_future_semaphore_permit_t {
    pub _opaque: [u8; 64],
}

impl Default for a11_future_semaphore_permit_t {
    fn default() -> Self {
        Self { _opaque: [0; 64] }
    }
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_notification_t {
    pub _opaque: [usize; 2],
}

pub type a11_future_unit_cb = unsafe extern "C" fn(user_ctx: *mut c_void, status: a11_status_t);
pub type a11_future_status_cb = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    outer_status: a11_status_t,
    inner_status: a11_status_t,
);
pub type a11_future_int64_cb =
    unsafe extern "C" fn(user_ctx: *mut c_void, status: a11_status_t, value: i64);
pub type a11_future_semaphore_permit_cb = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    status: a11_status_t,
    permit: *mut a11_semaphore_permit_t,
);

pub type a11_work_fn = unsafe extern "C" fn(user_ctx: *mut c_void);
pub type a11_task_fn = unsafe extern "C" fn(user_ctx: *mut c_void) -> a11_status_t;
pub type a11_destroy_ctx_fn = unsafe extern "C" fn(user_ctx: *mut c_void);

/* --- Data value types (data.h) ------------------------------------------ */

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_chunk_t {
    pub _opaque: [u8; 96],
}

impl Default for a11_chunk_t {
    fn default() -> Self {
        Self { _opaque: [0; 96] }
    }
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_wire_message_t {
    pub _opaque: [u8; 96],
}

impl Default for a11_wire_message_t {
    fn default() -> Self {
        Self { _opaque: [0; 96] }
    }
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_future_optional_chunk_t {
    pub _opaque: [u8; 128],
}

impl Default for a11_future_optional_chunk_t {
    fn default() -> Self {
        Self { _opaque: [0; 128] }
    }
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_future_optional_wire_message_t {
    pub _opaque: [u8; 128],
}

impl Default for a11_future_optional_wire_message_t {
    fn default() -> Self {
        Self { _opaque: [0; 128] }
    }
}

pub type a11_future_optional_chunk_cb = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    status: a11_status_t,
    has_value: bool,
    value: *mut a11_chunk_t,
);

pub type a11_future_optional_wire_message_cb = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    status: a11_status_t,
    has_value: bool,
    value: *mut a11_wire_message_t,
);

/* --- Store handle types (stores.h) -------------------------------------- */

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_sqlite_chunk_store_factory_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_redis_client_t {
    pub _opaque: [usize; 2],
}

/* --- Node handle types (nodes.h) ---------------------------------------- */

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_node_map_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_async_node_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct a11_put_bytes_item_t {
    pub data: a11_bytes_view_t,
    pub mimetype: a11_string_view_t,
    pub final_chunk: bool,
    pub reserved: [u8; 7],
}

/* --- Action handle types (actions.h) ------------------------------------ */

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_action_schema_t {
    pub _opaque: [u8; 192],
}

impl Default for a11_action_schema_t {
    fn default() -> Self {
        Self { _opaque: [0; 192] }
    }
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_action_registry_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_action_t {
    pub _opaque: [usize; 2],
}

pub type a11_action_handler_fn = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    action: *mut a11_action_t,
    promise: *mut a11_promise_unit_t,
);

/* --- Service handle types (service.h) ----------------------------------- */

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_session_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_session_with_recv_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_service_t {
    pub _opaque: [usize; 2],
}

/* --- Networking types (net.h) ------------------------------------------- */

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_wire_stream_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_websocket_wire_server_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_http2_client_t {
    pub _opaque: [usize; 2],
}

#[repr(C, align(8))]
#[derive(Debug, Copy, Clone)]
pub struct a11_future_http2_client_t {
    pub _opaque: [u8; 40],
}

impl Default for a11_future_http2_client_t {
    fn default() -> Self {
        Self { _opaque: [0; 40] }
    }
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_http_sse_server_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_tcp_wire_server_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_udp_wire_server_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_signalling_service_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_websocket_signalling_server_t {
    pub _opaque: [usize; 2],
}

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_webrtc_wire_server_t {
    pub _opaque: [usize; 2],
}

pub const A11_COMPRESS_NONE: i32 = 0;
pub const A11_COMPRESS_AUTO: i32 = 1;
pub const A11_COMPRESS_ZSTD: i32 = 2;
pub const A11_COMPRESS_GZIP: i32 = 3;

pub const A11_HTTP_PROTO_AUTO: i32 = 0;
pub const A11_HTTP_PROTO_H11: i32 = 1;
pub const A11_HTTP_PROTO_H2: i32 = 2;
pub const A11_HTTP_PROTO_H3: i32 = 3;

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_http_response_t {
    pub status_code: i32,
    pub reserved: i32,
    pub body: a11_buffer_t,
    pub protocol: a11_owned_string_t,
}

pub type a11_future_http2_client_cb = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    status: a11_status_t,
    client: *mut a11_http2_client_t,
);

pub type a11_on_wire_message_fn = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    has_message: bool,
    message: *mut a11_wire_message_t,
    promise: *mut a11_promise_unit_t,
);
pub type a11_on_done_fn =
    unsafe extern "C" fn(user_ctx: *mut c_void, promise: *mut a11_promise_unit_t);
pub type a11_on_stream_fn = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    stream: *mut a11_wire_stream_t,
    promise: *mut a11_promise_unit_t,
);

pub type a11_on_session_stream_message_fn = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    session: *mut a11_session_t,
    stream: *mut a11_wire_stream_t,
    has_message: bool,
    message: *mut a11_wire_message_t,
    promise: *mut a11_promise_unit_t,
);
pub type a11_on_session_stream_done_fn = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    session: *mut a11_session_t,
    stream: *mut a11_wire_stream_t,
    promise: *mut a11_promise_unit_t,
);
pub type a11_on_service_connection_fn = unsafe extern "C" fn(
    user_ctx: *mut c_void,
    session: *mut a11_session_t,
    stream: *mut a11_wire_stream_t,
    promise: *mut a11_promise_unit_t,
);

pub type a11_android_tls_verify_fn = unsafe extern "C" fn(
    der_certs: *const *const u8,
    der_lens: *const usize,
    cert_count: usize,
    hostname: *const c_char,
    hostname_len: usize,
    user_ctx: *mut c_void,
) -> i32;

/* --- SDK types (sdk.h) -------------------------------------------------- */

pub const A11_OBS_EXPORTER_IN_MEMORY: i32 = 1;
pub const A11_OBS_EXPORTER_OSTREAM: i32 = 2;
pub const A11_OBS_EXPORTER_OTLP_HTTP: i32 = 3;

pub const A11_OBS_SPAN_INTERNAL: i32 = 0;
pub const A11_OBS_SPAN_SERVER: i32 = 1;
pub const A11_OBS_SPAN_CLIENT: i32 = 2;
pub const A11_OBS_SPAN_PRODUCER: i32 = 3;
pub const A11_OBS_SPAN_CONSUMER: i32 = 4;

#[repr(C, align(16))]
#[derive(Debug, Copy, Clone)]
pub struct a11_obs_span_t {
    pub _opaque: [u8; 80],
}

impl Default for a11_obs_span_t {
    fn default() -> Self {
        Self { _opaque: [0; 80] }
    }
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct a11_audio_device_info_t {
    pub index: i32,
    pub max_input_channels: i32,
    pub default_sample_rate: f64,
    pub is_default_input: bool,
    pub reserved: [u8; 7],
    pub name: [c_char; 128],
    pub host_api: [c_char; 32],
}

impl Default for a11_audio_device_info_t {
    fn default() -> Self {
        Self {
            index: 0,
            max_input_channels: 0,
            default_sample_rate: 0.0,
            is_default_input: false,
            reserved: [0; 7],
            name: [0; 128],
            host_api: [0; 32],
        }
    }
}

pub type a11_android_audio_devices_fn = unsafe extern "C" fn(
    out_devices: *mut a11_audio_device_info_t,
    cap: usize,
    out_count: *mut usize,
    user_ctx: *mut c_void,
) -> i32;

#[repr(C)]
#[derive(Debug, Copy, Clone, Default)]
pub struct a11_web_render_result_t {
    pub status_code: i32,
    pub image_width: i32,
    pub image_height: i32,
    pub image_tile_count: i32,
    pub final_url: a11_owned_string_t,
    pub html: a11_owned_string_t,
    pub text: a11_owned_string_t,
    pub image_png: a11_owned_string_t,
}

pub type a11_platform_web_render_fn = unsafe extern "C" fn(
    url: a11_string_view_t,
    user_agent: a11_string_view_t,
    max_redirects: i32,
    timeout_millis: i64,
    include_image: bool,
    out_result: *mut a11_web_render_result_t,
    user_ctx: *mut c_void,
) -> i32;

/* --- External C ABI functions ------------------------------------------- */

extern "C" {
    /* core.h */
    pub fn a11_query_abi_info(out_info: *mut a11_abi_info_t) -> a11_status_t;
    pub fn a11_status_make(code: i32, message: a11_string_view_t) -> a11_status_t;
    pub fn a11_status_make_with_payload(
        code: i32,
        message: a11_string_view_t,
        type_url: a11_string_view_t,
        payload: a11_bytes_view_t,
    ) -> a11_status_t;
    pub fn a11_status_code(status: a11_status_t) -> i32;
    pub fn a11_status_message(status: *const a11_status_t) -> a11_string_view_t;
    pub fn a11_status_payload_count(status: *const a11_status_t) -> usize;
    pub fn a11_status_copy_payload_at(
        status: *const a11_status_t,
        index: usize,
        url_dst: *mut c_char,
        url_cap: usize,
        out_url_len: *mut usize,
        payload_dst: *mut u8,
        payload_cap: usize,
        out_payload_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_status_clone(status: *const a11_status_t) -> a11_status_t;
    pub fn a11_status_destroy(status: *mut a11_status_t);

    pub fn a11_owned_string_init(
        src: a11_string_view_t,
        out_str: *mut a11_owned_string_t,
    ) -> a11_status_t;
    pub fn a11_owned_string_view(str: *const a11_owned_string_t) -> a11_string_view_t;
    pub fn a11_owned_string_destroy(str: *mut a11_owned_string_t);

    pub fn a11_format_fiber_report(out_report: *mut a11_owned_string_t) -> a11_status_t;
    pub fn a11_format_fiber_report_copy(
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_set_fiber_watchdog_seconds(seconds: u32);
    pub fn a11_get_handle_counters(out_counters: *mut a11_handle_counters_t) -> a11_status_t;

    /* io.h */
    pub fn a11_buffer_init_copy(
        bytes: a11_bytes_view_t,
        out_buffer: *mut a11_buffer_t,
    ) -> a11_status_t;
    pub fn a11_buffer_clone(
        buffer: *const a11_buffer_t,
        out_buffer: *mut a11_buffer_t,
    ) -> a11_status_t;
    pub fn a11_buffer_size(buffer: *const a11_buffer_t) -> usize;
    pub fn a11_buffer_segment_count(buffer: *const a11_buffer_t) -> usize;
    pub fn a11_buffer_segments(
        buffer: *const a11_buffer_t,
        start_index: usize,
        out_segments: *mut a11_bytes_view_t,
        max_segments: usize,
    ) -> usize;
    pub fn a11_buffer_copy_to(
        buffer: *const a11_buffer_t,
        offset: usize,
        dst: *mut u8,
        dst_size: usize,
    ) -> a11_status_t;
    pub fn a11_buffer_slice(
        buffer: *const a11_buffer_t,
        offset: usize,
        length: usize,
        detach: bool,
        out_slice: *mut a11_buffer_t,
    ) -> a11_status_t;
    pub fn a11_buffer_destroy(buffer: *mut a11_buffer_t);
    pub fn a11_buffer_destroy_batch(buffers: *mut a11_buffer_t, count: usize);

    pub fn a11_buffer_builder_init(
        slab_bytes: usize,
        out_builder: *mut a11_buffer_builder_t,
    ) -> a11_status_t;
    pub fn a11_buffer_builder_append(
        builder: *mut a11_buffer_builder_t,
        bytes: a11_bytes_view_t,
    ) -> a11_status_t;
    pub fn a11_buffer_builder_append_buffer(
        builder: *mut a11_buffer_builder_t,
        move_buffer: *mut a11_buffer_t,
    ) -> a11_status_t;
    pub fn a11_buffer_builder_reserve(
        builder: *mut a11_buffer_builder_t,
        min_bytes: usize,
        max_bytes: usize,
        out_writable: *mut *mut u8,
        out_capacity: *mut usize,
    ) -> a11_status_t;
    pub fn a11_buffer_builder_advance(
        builder: *mut a11_buffer_builder_t,
        written_bytes: usize,
    ) -> a11_status_t;
    pub fn a11_buffer_builder_commit(
        builder: *mut a11_buffer_builder_t,
        out_buffer: *mut a11_buffer_t,
    ) -> a11_status_t;
    pub fn a11_buffer_builder_destroy(builder: *mut a11_buffer_builder_t);

    /* concurrency.h */
    pub fn a11_cancellation_source_init(out_source: *mut a11_cancellation_source_t)
        -> a11_status_t;
    pub fn a11_cancellation_source_init_linked(
        parent: *const a11_cancellation_source_t,
        out_source: *mut a11_cancellation_source_t,
    ) -> a11_status_t;
    pub fn a11_cancellation_source_request_cancel(
        source: *mut a11_cancellation_source_t,
        status_code: i32,
        reason: a11_string_view_t,
    );
    pub fn a11_cancellation_source_is_cancelled(source: *const a11_cancellation_source_t) -> bool;
    pub fn a11_cancellation_source_destroy(source: *mut a11_cancellation_source_t);

    pub fn a11_future_unit_valid(future: *const a11_future_unit_t) -> bool;
    pub fn a11_future_unit_is_ready(future: *const a11_future_unit_t) -> bool;
    pub fn a11_future_unit_try_get(
        future: *const a11_future_unit_t,
        out_status: *mut a11_status_t,
    ) -> bool;
    pub fn a11_future_unit_await(
        future: *const a11_future_unit_t,
        deadline: a11_time_t,
    ) -> a11_status_t;
    pub fn a11_future_unit_on_ready(
        future: *const a11_future_unit_t,
        cb: a11_future_unit_cb,
        user_ctx: *mut c_void,
    );
    pub fn a11_future_unit_cancel(future: *const a11_future_unit_t) -> a11_status_t;
    pub fn a11_future_unit_destroy(future: *mut a11_future_unit_t);

    pub fn a11_future_status_valid(future: *const a11_future_status_t) -> bool;
    pub fn a11_future_status_is_ready(future: *const a11_future_status_t) -> bool;
    pub fn a11_future_status_try_get(
        future: *const a11_future_status_t,
        out_outer_status: *mut a11_status_t,
        out_inner_status: *mut a11_status_t,
    ) -> bool;
    pub fn a11_future_status_await(
        future: *const a11_future_status_t,
        deadline: a11_time_t,
        out_inner_status: *mut a11_status_t,
    ) -> a11_status_t;
    pub fn a11_future_status_on_ready(
        future: *const a11_future_status_t,
        cb: a11_future_status_cb,
        user_ctx: *mut c_void,
    );
    pub fn a11_future_status_cancel(future: *const a11_future_status_t) -> a11_status_t;
    pub fn a11_future_status_destroy(future: *mut a11_future_status_t);

    pub fn a11_future_int64_valid(future: *const a11_future_int64_t) -> bool;
    pub fn a11_future_int64_is_ready(future: *const a11_future_int64_t) -> bool;
    pub fn a11_future_int64_try_get(
        future: *const a11_future_int64_t,
        out_status: *mut a11_status_t,
        out_value: *mut i64,
    ) -> bool;
    pub fn a11_future_int64_await(
        future: *const a11_future_int64_t,
        deadline: a11_time_t,
        out_value: *mut i64,
    ) -> a11_status_t;
    pub fn a11_future_int64_on_ready(
        future: *const a11_future_int64_t,
        cb: a11_future_int64_cb,
        user_ctx: *mut c_void,
    );
    pub fn a11_future_int64_cancel(future: *const a11_future_int64_t) -> a11_status_t;
    pub fn a11_future_int64_destroy(future: *mut a11_future_int64_t);

    pub fn a11_promise_unit_init(out_promise: *mut a11_promise_unit_t) -> a11_status_t;
    pub fn a11_promise_unit_get_future(
        promise: *const a11_promise_unit_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_promise_unit_set_ok(promise: *mut a11_promise_unit_t) -> a11_status_t;
    pub fn a11_promise_unit_set_status(
        promise: *mut a11_promise_unit_t,
        status: a11_status_t,
    ) -> a11_status_t;
    pub fn a11_promise_unit_destroy(promise: *mut a11_promise_unit_t);

    pub fn a11_on_fiber() -> bool;
    pub fn a11_schedule(
        work: a11_work_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
    ) -> a11_status_t;
    pub fn a11_submit_task(
        task: a11_task_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;

    pub fn a11_blocking_pool_init(
        workers: usize,
        queue_capacity: usize,
        out_pool: *mut a11_blocking_pool_t,
    ) -> a11_status_t;
    pub fn a11_blocking_pool_try_post(
        pool: *mut a11_blocking_pool_t,
        work: a11_work_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
    ) -> a11_status_t;
    pub fn a11_blocking_pool_execute(
        pool: *mut a11_blocking_pool_t,
        task: a11_task_fn,
        user_ctx: *mut c_void,
    ) -> a11_status_t;
    pub fn a11_blocking_pool_wait_idle(pool: *mut a11_blocking_pool_t);
    pub fn a11_blocking_pool_concurrency(pool: *const a11_blocking_pool_t) -> usize;
    pub fn a11_blocking_pool_is_worker(pool: *const a11_blocking_pool_t) -> bool;
    pub fn a11_blocking_pool_destroy(pool: *mut a11_blocking_pool_t);

    pub fn a11_strand_init(
        max_batch_per_turn: usize,
        out_strand: *mut a11_strand_t,
    ) -> a11_status_t;
    pub fn a11_strand_post_task(
        strand: *mut a11_strand_t,
        task: a11_task_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_strand_drain_async(
        strand: *mut a11_strand_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_strand_close(strand: *mut a11_strand_t, reason: a11_status_t);
    pub fn a11_strand_is_closed(strand: *const a11_strand_t) -> bool;
    pub fn a11_strand_destroy(strand: *mut a11_strand_t);

    pub fn a11_sleep_for(
        delay_nanos: i64,
        cancel_source: *const a11_cancellation_source_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;

    pub fn a11_task_group_init(policy: i32, out_group: *mut a11_task_group_t) -> a11_status_t;
    pub fn a11_task_group_spawn(
        group: *mut a11_task_group_t,
        task: a11_task_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_task_group_track(
        group: *mut a11_task_group_t,
        future: *const a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_task_group_seal(group: *mut a11_task_group_t);
    pub fn a11_task_group_cancel_all(group: *mut a11_task_group_t);
    pub fn a11_task_group_drain_async(
        group: *mut a11_task_group_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_task_group_active_count(group: *const a11_task_group_t) -> usize;
    pub fn a11_task_group_destroy(group: *mut a11_task_group_t);

    pub fn a11_semaphore_init(capacity: usize, out_semaphore: *mut a11_semaphore_t)
        -> a11_status_t;
    pub fn a11_semaphore_capacity(semaphore: *const a11_semaphore_t) -> usize;
    pub fn a11_semaphore_available(semaphore: *const a11_semaphore_t) -> usize;
    pub fn a11_semaphore_try_acquire(
        semaphore: *mut a11_semaphore_t,
        count: usize,
        out_permit: *mut a11_semaphore_permit_t,
    ) -> bool;
    pub fn a11_semaphore_acquire_async(
        semaphore: *mut a11_semaphore_t,
        count: usize,
        out_future: *mut a11_future_semaphore_permit_t,
    ) -> a11_status_t;
    pub fn a11_semaphore_destroy(semaphore: *mut a11_semaphore_t);

    pub fn a11_semaphore_permit_held(permit: *const a11_semaphore_permit_t) -> bool;
    pub fn a11_semaphore_permit_count(permit: *const a11_semaphore_permit_t) -> usize;
    pub fn a11_semaphore_permit_release(permit: *mut a11_semaphore_permit_t);
    pub fn a11_semaphore_permit_destroy(permit: *mut a11_semaphore_permit_t);

    pub fn a11_future_semaphore_permit_valid(future: *const a11_future_semaphore_permit_t) -> bool;
    pub fn a11_future_semaphore_permit_is_ready(
        future: *const a11_future_semaphore_permit_t,
    ) -> bool;
    pub fn a11_future_semaphore_permit_try_take(
        future: *mut a11_future_semaphore_permit_t,
        out_status: *mut a11_status_t,
        out_permit: *mut a11_semaphore_permit_t,
    ) -> bool;
    pub fn a11_future_semaphore_permit_await(
        future: *mut a11_future_semaphore_permit_t,
        deadline: a11_time_t,
        out_permit: *mut a11_semaphore_permit_t,
    ) -> a11_status_t;
    pub fn a11_future_semaphore_permit_on_ready(
        future: *const a11_future_semaphore_permit_t,
        cb: a11_future_semaphore_permit_cb,
        user_ctx: *mut c_void,
    );
    pub fn a11_future_semaphore_permit_cancel(
        future: *const a11_future_semaphore_permit_t,
    ) -> a11_status_t;
    pub fn a11_future_semaphore_permit_destroy(future: *mut a11_future_semaphore_permit_t);

    pub fn a11_notification_init(out_notification: *mut a11_notification_t) -> a11_status_t;
    pub fn a11_notification_notify(notification: *mut a11_notification_t) -> bool;
    pub fn a11_notification_has_been_notified(notification: *const a11_notification_t) -> bool;
    pub fn a11_notification_wait(
        notification: *mut a11_notification_t,
        deadline: a11_time_t,
        cancel_source: *const a11_cancellation_source_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_notification_destroy(notification: *mut a11_notification_t);

    /* data.h */
    pub fn a11_chunk_init(
        data: a11_bytes_view_t,
        mimetype: a11_string_view_t,
        attributes: *const a11_kv_bytes_t,
        attribute_count: usize,
        out_chunk: *mut a11_chunk_t,
    ) -> a11_status_t;
    pub fn a11_chunk_clone(chunk: *const a11_chunk_t, out_chunk: *mut a11_chunk_t) -> a11_status_t;
    pub fn a11_chunk_data(chunk: *const a11_chunk_t) -> a11_bytes_view_t;
    pub fn a11_chunk_mimetype(chunk: *const a11_chunk_t) -> a11_string_view_t;
    pub fn a11_chunk_attribute_count(chunk: *const a11_chunk_t) -> usize;
    pub fn a11_chunk_read_attributes(
        chunk: *const a11_chunk_t,
        out_attrs: *mut a11_kv_bytes_t,
        cap: usize,
        out_total: *mut usize,
    ) -> usize;
    pub fn a11_chunk_to_msgpack(
        chunk: *const a11_chunk_t,
        out_bytes: *mut a11_buffer_t,
    ) -> a11_status_t;
    pub fn a11_chunk_to_msgpack_copy(
        chunk: *const a11_chunk_t,
        dst: *mut u8,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_chunk_from_msgpack(
        bytes: a11_bytes_view_t,
        out_chunk: *mut a11_chunk_t,
    ) -> a11_status_t;
    pub fn a11_status_to_chunk(status: a11_status_t, out_chunk: *mut a11_chunk_t) -> a11_status_t;
    pub fn a11_chunk_is_status(chunk: *const a11_chunk_t) -> bool;
    pub fn a11_chunk_to_status(
        chunk: *const a11_chunk_t,
        out_decoded_status: *mut a11_status_t,
    ) -> a11_status_t;
    pub fn a11_chunk_destroy(chunk: *mut a11_chunk_t);
    pub fn a11_chunk_destroy_batch(chunks: *mut a11_chunk_t, count: usize);

    pub fn a11_wire_message_init_empty(out_message: *mut a11_wire_message_t) -> a11_status_t;
    pub fn a11_wire_message_from_msgpack(
        bytes: a11_bytes_view_t,
        out_message: *mut a11_wire_message_t,
    ) -> a11_status_t;
    pub fn a11_wire_message_to_msgpack(
        message: *const a11_wire_message_t,
        out_bytes: *mut a11_buffer_t,
    ) -> a11_status_t;
    pub fn a11_wire_message_set_header(
        message: *mut a11_wire_message_t,
        key: a11_string_view_t,
        value: a11_bytes_view_t,
    ) -> a11_status_t;
    pub fn a11_wire_message_add_node_fragment(
        message: *mut a11_wire_message_t,
        node_id: a11_string_view_t,
        chunk: *const a11_chunk_t,
        seq: i32,
        continued: bool,
    ) -> a11_status_t;
    pub fn a11_wire_message_header_count(message: *const a11_wire_message_t) -> usize;
    pub fn a11_wire_message_fragment_count(message: *const a11_wire_message_t) -> usize;
    pub fn a11_wire_message_action_count(message: *const a11_wire_message_t) -> usize;
    pub fn a11_wire_message_destroy(message: *mut a11_wire_message_t);

    pub fn a11_future_optional_chunk_valid(future: *const a11_future_optional_chunk_t) -> bool;
    pub fn a11_future_optional_chunk_is_ready(future: *const a11_future_optional_chunk_t) -> bool;
    pub fn a11_future_optional_chunk_try_take(
        future: *mut a11_future_optional_chunk_t,
        out_status: *mut a11_status_t,
        out_has_value: *mut bool,
        out_chunk: *mut a11_chunk_t,
    ) -> bool;
    pub fn a11_future_optional_chunk_await(
        future: *mut a11_future_optional_chunk_t,
        deadline: a11_time_t,
        out_has_value: *mut bool,
        out_chunk: *mut a11_chunk_t,
    ) -> a11_status_t;
    pub fn a11_future_optional_chunk_on_ready(
        future: *const a11_future_optional_chunk_t,
        cb: a11_future_optional_chunk_cb,
        user_ctx: *mut c_void,
    );
    pub fn a11_future_optional_chunk_cancel(
        future: *const a11_future_optional_chunk_t,
    ) -> a11_status_t;
    pub fn a11_future_optional_chunk_destroy(future: *mut a11_future_optional_chunk_t);

    pub fn a11_future_optional_wire_message_valid(
        future: *const a11_future_optional_wire_message_t,
    ) -> bool;
    pub fn a11_future_optional_wire_message_is_ready(
        future: *const a11_future_optional_wire_message_t,
    ) -> bool;
    pub fn a11_future_optional_wire_message_try_take(
        future: *mut a11_future_optional_wire_message_t,
        out_status: *mut a11_status_t,
        out_has_value: *mut bool,
        out_message: *mut a11_wire_message_t,
    ) -> bool;
    pub fn a11_future_optional_wire_message_await(
        future: *mut a11_future_optional_wire_message_t,
        deadline: a11_time_t,
        out_has_value: *mut bool,
        out_message: *mut a11_wire_message_t,
    ) -> a11_status_t;
    pub fn a11_future_optional_wire_message_on_ready(
        future: *const a11_future_optional_wire_message_t,
        cb: a11_future_optional_wire_message_cb,
        user_ctx: *mut c_void,
    );
    pub fn a11_future_optional_wire_message_cancel(
        future: *const a11_future_optional_wire_message_t,
    ) -> a11_status_t;
    pub fn a11_future_optional_wire_message_destroy(
        future: *mut a11_future_optional_wire_message_t,
    );

    /* stores.h */
    pub fn a11_sqlite_chunk_store_factory_init(
        db_path: a11_string_view_t,
        out_factory: *mut a11_sqlite_chunk_store_factory_t,
    ) -> a11_status_t;
    pub fn a11_sqlite_chunk_store_factory_destroy(factory: *mut a11_sqlite_chunk_store_factory_t);
    pub fn a11_redis_client_connect_url(
        url: a11_string_view_t,
        out_client: *mut a11_redis_client_t,
    ) -> a11_status_t;
    pub fn a11_redis_client_close(client: *mut a11_redis_client_t) -> a11_status_t;
    pub fn a11_redis_client_destroy(client: *mut a11_redis_client_t);

    /* nodes.h */
    pub fn a11_node_map_init(out_map: *mut a11_node_map_t) -> a11_status_t;
    pub fn a11_node_map_init_with_sqlite_factory(
        factory: *const a11_sqlite_chunk_store_factory_t,
        out_map: *mut a11_node_map_t,
    ) -> a11_status_t;
    pub fn a11_node_map_init_with_redis_client(
        client: *const a11_redis_client_t,
        key_prefix: a11_string_view_t,
        out_map: *mut a11_node_map_t,
    ) -> a11_status_t;
    pub fn a11_node_map_get(
        map: *mut a11_node_map_t,
        node_id: a11_string_view_t,
        out_node: *mut a11_async_node_t,
    ) -> a11_status_t;
    pub fn a11_node_map_get_if_exists(
        map: *mut a11_node_map_t,
        node_id: a11_string_view_t,
        out_found: *mut bool,
        out_node: *mut a11_async_node_t,
    ) -> a11_status_t;
    pub fn a11_node_map_contains(map: *const a11_node_map_t, node_id: a11_string_view_t) -> bool;
    pub fn a11_node_map_size(map: *const a11_node_map_t) -> usize;
    pub fn a11_node_map_destroy(map: *mut a11_node_map_t);

    pub fn a11_async_node_get_id_copy(
        node: *const a11_async_node_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_async_node_put_chunk(
        node: *mut a11_async_node_t,
        chunk: *const a11_chunk_t,
        final_chunk: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_async_node_put_chunk_move(
        node: *mut a11_async_node_t,
        chunk: *mut a11_chunk_t,
        final_chunk: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_async_node_put_buffer(
        node: *mut a11_async_node_t,
        buffer: *const a11_buffer_t,
        mimetype: a11_string_view_t,
        final_chunk: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_async_node_put_bytes(
        node: *mut a11_async_node_t,
        data: a11_bytes_view_t,
        mimetype: a11_string_view_t,
        final_chunk: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_async_node_put_bytes_batch(
        node: *mut a11_async_node_t,
        items: *const a11_put_bytes_item_t,
        count: usize,
        out_submitted: *mut usize,
        out_has_pending: *mut bool,
        out_pending_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_async_node_finalize(
        node: *mut a11_async_node_t,
        wait: bool,
        close_writer: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_async_node_next_chunk(
        node: *mut a11_async_node_t,
        timeout_nanos: i64,
        out_future: *mut a11_future_optional_chunk_t,
    ) -> a11_status_t;
    pub fn a11_async_node_try_take_chunks(
        node: *mut a11_async_node_t,
        out_chunks: *mut a11_chunk_t,
        max_chunks: usize,
        pending_timeout_nanos: i64,
        out_count: *mut usize,
        out_eof: *mut bool,
        out_has_pending: *mut bool,
        out_pending_future: *mut a11_future_optional_chunk_t,
    ) -> a11_status_t;
    pub fn a11_async_node_wait_for_buffer_to_drain(
        node: *mut a11_async_node_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_async_node_cancel_reader(node: *mut a11_async_node_t);
    pub fn a11_async_node_abort_with_status(node: *mut a11_async_node_t, status: a11_status_t);
    pub fn a11_async_node_close(node: *mut a11_async_node_t);
    pub fn a11_async_node_destroy(node: *mut a11_async_node_t);

    /* actions.h */
    pub fn a11_action_schema_init(
        name: a11_string_view_t,
        description: a11_string_view_t,
        out_schema: *mut a11_action_schema_t,
    ) -> a11_status_t;
    pub fn a11_action_schema_add_input(
        schema: *mut a11_action_schema_t,
        name: a11_string_view_t,
        ty: a11_string_view_t,
        required: bool,
        unary: bool,
    ) -> a11_status_t;
    pub fn a11_action_schema_add_output(
        schema: *mut a11_action_schema_t,
        name: a11_string_view_t,
        ty: a11_string_view_t,
        required: bool,
        unary: bool,
    ) -> a11_status_t;
    pub fn a11_action_schema_destroy(schema: *mut a11_action_schema_t);

    pub fn a11_action_registry_init(out_registry: *mut a11_action_registry_t) -> a11_status_t;
    pub fn a11_action_registry_register_handler(
        registry: *mut a11_action_registry_t,
        schema: *const a11_action_schema_t,
        handler: a11_action_handler_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
    ) -> a11_status_t;
    pub fn a11_action_registry_unregister(
        registry: *mut a11_action_registry_t,
        action_name: a11_string_view_t,
    ) -> a11_status_t;
    pub fn a11_action_registry_is_registered(
        registry: *const a11_action_registry_t,
        action_name: a11_string_view_t,
    ) -> bool;
    pub fn a11_action_registry_make_action(
        registry: *mut a11_action_registry_t,
        action_name: a11_string_view_t,
        action_id: a11_string_view_t,
        node_map: *const a11_node_map_t,
        stream: *const a11_wire_stream_t,
        session: *const a11_session_t,
        out_action: *mut a11_action_t,
    ) -> a11_status_t;
    pub fn a11_action_registry_destroy(registry: *mut a11_action_registry_t);

    pub fn a11_action_get_id_copy(
        action: *const a11_action_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_action_get_name_copy(
        action: *const a11_action_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_action_get_input(
        action: *mut a11_action_t,
        port_name: a11_string_view_t,
        out_node: *mut a11_async_node_t,
    ) -> a11_status_t;
    pub fn a11_action_get_output(
        action: *mut a11_action_t,
        port_name: a11_string_view_t,
        out_node: *mut a11_async_node_t,
    ) -> a11_status_t;
    pub fn a11_action_run(action: *mut a11_action_t) -> a11_status_t;
    pub fn a11_action_call(
        action: *mut a11_action_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_action_wait_for_dispatch(
        action: *mut a11_action_t,
        out_future: *mut a11_future_status_t,
    ) -> a11_status_t;
    pub fn a11_action_wait(
        action: *mut a11_action_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_action_wait_for_cleanup(
        action: *mut a11_action_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_action_cancel(action: *mut a11_action_t) -> a11_status_t;
    pub fn a11_action_destroy(action: *mut a11_action_t);

    /* service.h */
    pub fn a11_session_init(
        node_map: *const a11_node_map_t,
        registry: *const a11_action_registry_t,
        headers: *const a11_kv_bytes_t,
        header_count: usize,
        out_session: *mut a11_session_t,
    ) -> a11_status_t;
    pub fn a11_session_init_with_callbacks(
        node_map: *const a11_node_map_t,
        registry: *const a11_action_registry_t,
        headers: *const a11_kv_bytes_t,
        header_count: usize,
        on_message: Option<a11_on_session_stream_message_fn>,
        on_message_ctx: *mut c_void,
        on_message_destroy: Option<a11_destroy_ctx_fn>,
        on_done: Option<a11_on_session_stream_done_fn>,
        on_done_ctx: *mut c_void,
        on_done_destroy: Option<a11_destroy_ctx_fn>,
        out_session: *mut a11_session_t,
    ) -> a11_status_t;
    pub fn a11_session_dispatch_wire_message(
        session: *mut a11_session_t,
        message: *const a11_wire_message_t,
        stream: *const a11_wire_stream_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_session_get_id_copy(
        session: *const a11_session_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_session_set_deadline(
        session: *mut a11_session_t,
        deadline: a11_time_t,
    ) -> a11_status_t;
    pub fn a11_session_add_stream(
        session: *mut a11_session_t,
        stream: *const a11_wire_stream_t,
        accept_mode: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_session_half_close(session: *mut a11_session_t) -> a11_status_t;
    pub fn a11_session_done(
        session: *mut a11_session_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_session_abort(session: *mut a11_session_t, status: a11_status_t) -> a11_status_t;
    pub fn a11_session_destroy(session: *mut a11_session_t);

    pub fn a11_session_with_recv_init(
        node_map: *const a11_node_map_t,
        registry: *const a11_action_registry_t,
        out_session: *mut a11_session_with_recv_t,
    ) -> a11_status_t;
    pub fn a11_session_with_recv_add_stream(
        session: *mut a11_session_with_recv_t,
        stream: *const a11_wire_stream_t,
        accept_mode: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_session_with_recv_send(
        session: *mut a11_session_with_recv_t,
        message: *const a11_wire_message_t,
    ) -> a11_status_t;
    pub fn a11_session_with_recv_recv(
        session: *mut a11_session_with_recv_t,
        out_future: *mut a11_future_optional_wire_message_t,
    ) -> a11_status_t;
    pub fn a11_session_with_recv_half_close(session: *mut a11_session_with_recv_t) -> a11_status_t;
    pub fn a11_session_with_recv_done(
        session: *mut a11_session_with_recv_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_session_with_recv_destroy(session: *mut a11_session_with_recv_t);

    pub fn a11_service_init(
        registry: *const a11_action_registry_t,
        shared_node_map: *const a11_node_map_t,
        auto_half_close_on_peer_close: bool,
        out_service: *mut a11_service_t,
    ) -> a11_status_t;
    pub fn a11_service_init_with_callbacks(
        registry: *const a11_action_registry_t,
        shared_node_map: *const a11_node_map_t,
        auto_half_close_on_peer_close: bool,
        on_connection: Option<a11_on_service_connection_fn>,
        on_connection_ctx: *mut c_void,
        on_connection_destroy: Option<a11_destroy_ctx_fn>,
        on_message: Option<a11_on_session_stream_message_fn>,
        on_message_ctx: *mut c_void,
        on_message_destroy: Option<a11_destroy_ctx_fn>,
        on_done: Option<a11_on_session_stream_done_fn>,
        on_done_ctx: *mut c_void,
        on_done_destroy: Option<a11_destroy_ctx_fn>,
        out_service: *mut a11_service_t,
    ) -> a11_status_t;
    pub fn a11_service_serve(
        service: *mut a11_service_t,
        stream: *const a11_wire_stream_t,
        accept_mode: bool,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_service_describe_copy(
        service: *const a11_service_t,
        action_name: a11_string_view_t,
        query: a11_string_view_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_service_session_count(service: *const a11_service_t) -> usize;
    pub fn a11_service_stop_accepting(service: *mut a11_service_t) -> a11_status_t;
    pub fn a11_service_abort(service: *mut a11_service_t, status: a11_status_t) -> a11_status_t;
    pub fn a11_service_destroy(service: *mut a11_service_t);

    /* net.h */
    pub fn a11_in_process_wire_stream_create_pair(
        out_first: *mut a11_wire_stream_t,
        out_second: *mut a11_wire_stream_t,
    ) -> a11_status_t;
    pub fn a11_websocket_wire_stream_create_client(
        url: a11_string_view_t,
        ca_pem_file: a11_string_view_t,
        verify_peer: bool,
        out_stream: *mut a11_wire_stream_t,
    ) -> a11_status_t;
    pub fn a11_tcp_wire_stream_create_client(
        host: a11_string_view_t,
        port: u16,
        compact_envelopes: bool,
        out_stream: *mut a11_wire_stream_t,
    ) -> a11_status_t;
    pub fn a11_udp_wire_stream_create_client(
        host: a11_string_view_t,
        port: u16,
        reliable: bool,
        compact_envelopes: bool,
        out_stream: *mut a11_wire_stream_t,
    ) -> a11_status_t;
    pub fn a11_http_sse_client_wire_stream_create(
        url: a11_string_view_t,
        ca_pem_file: a11_string_view_t,
        verify_peer: bool,
        streamed_outbound: bool,
        out_stream: *mut a11_wire_stream_t,
    ) -> a11_status_t;
    pub fn a11_compressing_wire_stream_create(
        inner: *const a11_wire_stream_t,
        algorithm: i32,
        streaming_mode: bool,
        out_stream: *mut a11_wire_stream_t,
    ) -> a11_status_t;
    pub fn a11_wire_stream_get_id_copy(
        stream: *const a11_wire_stream_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_wire_stream_send(
        stream: *mut a11_wire_stream_t,
        message: *const a11_wire_message_t,
    ) -> a11_status_t;
    pub fn a11_wire_stream_start(
        stream: *mut a11_wire_stream_t,
        on_message: Option<a11_on_wire_message_fn>,
        on_message_ctx: *mut c_void,
        on_message_destroy: Option<a11_destroy_ctx_fn>,
        on_done: Option<a11_on_done_fn>,
        on_done_ctx: *mut c_void,
        on_done_destroy: Option<a11_destroy_ctx_fn>,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_wire_stream_accept(
        stream: *mut a11_wire_stream_t,
        on_message: Option<a11_on_wire_message_fn>,
        on_message_ctx: *mut c_void,
        on_message_destroy: Option<a11_destroy_ctx_fn>,
        on_done: Option<a11_on_done_fn>,
        on_done_ctx: *mut c_void,
        on_done_destroy: Option<a11_destroy_ctx_fn>,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_wire_stream_half_close(stream: *mut a11_wire_stream_t) -> a11_status_t;
    pub fn a11_wire_stream_drain_outgoing(
        stream: *mut a11_wire_stream_t,
        out_future: *mut a11_future_unit_t,
    ) -> a11_status_t;
    pub fn a11_wire_stream_abort(
        stream: *mut a11_wire_stream_t,
        status: a11_status_t,
    ) -> a11_status_t;
    pub fn a11_wire_stream_destroy(stream: *mut a11_wire_stream_t);

    pub fn a11_websocket_wire_server_create(
        service: *const a11_service_t,
        bind_address: a11_string_view_t,
        port: u16,
        cert_pem_file: a11_string_view_t,
        key_pem_file: a11_string_view_t,
        out_server: *mut a11_websocket_wire_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_websocket_wire_server_create_with_handler(
        bind_address: a11_string_view_t,
        port: u16,
        cert_pem_file: a11_string_view_t,
        key_pem_file: a11_string_view_t,
        on_stream: a11_on_stream_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_server: *mut a11_websocket_wire_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_websocket_wire_server_stop(server: *mut a11_websocket_wire_server_t)
        -> a11_status_t;
    pub fn a11_websocket_wire_server_destroy(server: *mut a11_websocket_wire_server_t);

    pub fn a11_http_sse_server_create(
        service: *const a11_service_t,
        bind_address: a11_string_view_t,
        port: u16,
        cert_pem_file: a11_string_view_t,
        key_pem_file: a11_string_view_t,
        out_server: *mut a11_http_sse_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_http_sse_server_create_with_handler(
        bind_address: a11_string_view_t,
        port: u16,
        cert_pem_file: a11_string_view_t,
        key_pem_file: a11_string_view_t,
        on_stream: a11_on_stream_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_server: *mut a11_http_sse_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_http_sse_server_stop(server: *mut a11_http_sse_server_t) -> a11_status_t;
    pub fn a11_http_sse_server_destroy(server: *mut a11_http_sse_server_t);

    pub fn a11_tcp_wire_server_create(
        service: *const a11_service_t,
        bind_address: a11_string_view_t,
        port: u16,
        compact_envelopes: bool,
        out_server: *mut a11_tcp_wire_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_tcp_wire_server_create_with_handler(
        bind_address: a11_string_view_t,
        port: u16,
        compact_envelopes: bool,
        on_stream: a11_on_stream_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_server: *mut a11_tcp_wire_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_tcp_wire_server_stop(server: *mut a11_tcp_wire_server_t) -> a11_status_t;
    pub fn a11_tcp_wire_server_destroy(server: *mut a11_tcp_wire_server_t);

    pub fn a11_udp_wire_server_create(
        service: *const a11_service_t,
        bind_address: a11_string_view_t,
        port: u16,
        reliable: bool,
        compact_envelopes: bool,
        out_server: *mut a11_udp_wire_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_udp_wire_server_create_with_handler(
        bind_address: a11_string_view_t,
        port: u16,
        reliable: bool,
        compact_envelopes: bool,
        on_stream: a11_on_stream_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_server: *mut a11_udp_wire_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_udp_wire_server_stop(server: *mut a11_udp_wire_server_t) -> a11_status_t;
    pub fn a11_udp_wire_server_destroy(server: *mut a11_udp_wire_server_t);

    pub fn a11_http2_client_connect_url(
        url: a11_string_view_t,
        protocol_preference: i32,
        ca_pem_file: a11_string_view_t,
        verify_peer: bool,
        out_future: *mut a11_future_http2_client_t,
    ) -> a11_status_t;
    pub fn a11_future_http2_client_valid(future: *const a11_future_http2_client_t) -> bool;
    pub fn a11_future_http2_client_is_ready(future: *const a11_future_http2_client_t) -> bool;
    pub fn a11_future_http2_client_await(
        future: *mut a11_future_http2_client_t,
        deadline: a11_time_t,
        out_client: *mut a11_http2_client_t,
    ) -> a11_status_t;
    pub fn a11_future_http2_client_on_ready(
        future: *const a11_future_http2_client_t,
        cb: a11_future_http2_client_cb,
        user_ctx: *mut c_void,
    );
    pub fn a11_future_http2_client_cancel(future: *const a11_future_http2_client_t)
        -> a11_status_t;
    pub fn a11_future_http2_client_destroy(future: *mut a11_future_http2_client_t);

    pub fn a11_http2_client_protocol_copy(
        client: *const a11_http2_client_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_http2_client_request(
        client: *mut a11_http2_client_t,
        method: a11_string_view_t,
        path: a11_string_view_t,
        headers: *const a11_kv_string_t,
        header_count: usize,
        body: a11_bytes_view_t,
        timeout_nanos: i64,
        out_response: *mut a11_http_response_t,
    ) -> a11_status_t;
    pub fn a11_http_response_destroy(response: *mut a11_http_response_t);
    pub fn a11_http2_client_close(client: *mut a11_http2_client_t) -> a11_status_t;
    pub fn a11_http2_client_destroy(client: *mut a11_http2_client_t);

    pub fn a11_signalling_service_init(out_service: *mut a11_signalling_service_t) -> a11_status_t;
    pub fn a11_signalling_service_destroy(service: *mut a11_signalling_service_t);

    pub fn a11_websocket_signalling_server_create(
        service: *const a11_signalling_service_t,
        bind_address: a11_string_view_t,
        port: u16,
        out_server: *mut a11_websocket_signalling_server_t,
        out_bound_port: *mut u16,
    ) -> a11_status_t;
    pub fn a11_websocket_signalling_server_stop(
        server: *mut a11_websocket_signalling_server_t,
    ) -> a11_status_t;
    pub fn a11_websocket_signalling_server_destroy(server: *mut a11_websocket_signalling_server_t);

    pub fn a11_webrtc_wire_server_create(
        identity: a11_string_view_t,
        signalling: *const a11_signalling_service_t,
        service: *const a11_service_t,
        out_server: *mut a11_webrtc_wire_server_t,
    ) -> a11_status_t;
    pub fn a11_webrtc_wire_server_create_with_handler(
        identity: a11_string_view_t,
        signalling: *const a11_signalling_service_t,
        on_stream: a11_on_stream_fn,
        user_ctx: *mut c_void,
        destroy_ctx: Option<a11_destroy_ctx_fn>,
        out_server: *mut a11_webrtc_wire_server_t,
    ) -> a11_status_t;
    pub fn a11_webrtc_wire_server_stop(server: *mut a11_webrtc_wire_server_t) -> a11_status_t;
    pub fn a11_webrtc_wire_server_destroy(server: *mut a11_webrtc_wire_server_t);

    pub fn a11_webrtc_wire_stream_create_client(
        identity: a11_string_view_t,
        peer_identity: a11_string_view_t,
        signalling: *const a11_signalling_service_t,
        out_stream: *mut a11_wire_stream_t,
    ) -> a11_status_t;

    pub fn a11_set_android_tls_verifier(
        fn_: Option<a11_android_tls_verify_fn>,
        user_ctx: *mut c_void,
    );

    /* flow.h */
    pub fn a11_register_flow_actions(
        registry: *mut a11_action_registry_t,
        root_dir: a11_string_view_t,
        writable: bool,
    ) -> a11_status_t;
    pub fn a11_flow_service_handle(
        request_json: a11_string_view_t,
        out_response_json: *mut a11_owned_string_t,
    ) -> a11_status_t;
    pub fn a11_flow_service_handle_copy(
        request_json: a11_string_view_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_flow_interpreter_run(
        source_text: a11_string_view_t,
        source_name: a11_string_view_t,
        registry: *const a11_action_registry_t,
        root_dir: a11_string_view_t,
        writable: bool,
        dispatch_stream: *const a11_wire_stream_t,
        session: *const a11_session_t,
        timeout_nanos: i64,
        out_future: *mut a11_future_int64_t,
    ) -> a11_status_t;

    /* sdk.h */
    pub fn a11_obs_configure(
        service_name: a11_string_view_t,
        exporter: i32,
        otlp_endpoint: a11_string_view_t,
        otlp_headers: *const a11_kv_string_t,
        otlp_header_count: usize,
        simple_processor: bool,
    ) -> a11_status_t;
    pub fn a11_obs_is_configured() -> bool;
    pub fn a11_obs_recorded_span_count() -> usize;
    pub fn a11_obs_clear_recorded_spans();
    pub fn a11_obs_shutdown();

    pub fn a11_obs_start_root_span(
        name: a11_string_view_t,
        kind: i32,
        preassigned_trace_id: a11_string_view_t,
        out_span: *mut a11_obs_span_t,
    ) -> a11_status_t;
    pub fn a11_obs_start_child_span(
        name: a11_string_view_t,
        kind: i32,
        parent: *const a11_obs_span_t,
        out_span: *mut a11_obs_span_t,
    ) -> a11_status_t;
    pub fn a11_obs_span_is_recording(span: *const a11_obs_span_t) -> bool;
    pub fn a11_obs_span_trace_id_copy(
        span: *const a11_obs_span_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_obs_span_span_id_copy(
        span: *const a11_obs_span_t,
        dst: *mut c_char,
        cap: usize,
        out_len: *mut usize,
    ) -> a11_status_t;
    pub fn a11_obs_span_set_string_attribute(
        span: *mut a11_obs_span_t,
        key: a11_string_view_t,
        value: a11_string_view_t,
    );
    pub fn a11_obs_span_set_int_attribute(
        span: *mut a11_obs_span_t,
        key: a11_string_view_t,
        value: i64,
    );
    pub fn a11_obs_span_add_event(span: *mut a11_obs_span_t, name: a11_string_view_t);
    pub fn a11_obs_span_set_status(span: *mut a11_obs_span_t, status: a11_status_t);
    pub fn a11_obs_span_end(span: *mut a11_obs_span_t);
    pub fn a11_obs_span_destroy(span: *mut a11_obs_span_t);

    pub fn a11_register_audio_actions(registry: *mut a11_action_registry_t) -> a11_status_t;
    pub fn a11_audio_list_input_devices(
        out_devices: *mut a11_audio_device_info_t,
        cap: usize,
        out_count: *mut usize,
    ) -> a11_status_t;
    pub fn a11_set_android_audio_devices_provider(
        fn_: Option<a11_android_audio_devices_fn>,
        user_ctx: *mut c_void,
    );

    pub fn a11_register_search_actions(
        registry: *mut a11_action_registry_t,
        root_dir: a11_string_view_t,
    ) -> a11_status_t;

    pub fn a11_register_http_actions(registry: *mut a11_action_registry_t) -> a11_status_t;

    pub fn a11_set_platform_web_renderer(
        fn_: Option<a11_platform_web_render_fn>,
        user_ctx: *mut c_void,
    );
    pub fn a11_render_web_page(
        url: a11_string_view_t,
        user_agent: a11_string_view_t,
        max_redirects: i32,
        timeout_millis: i64,
        include_image: bool,
        out_result: *mut a11_web_render_result_t,
    ) -> a11_status_t;
    pub fn a11_web_render_result_destroy(result: *mut a11_web_render_result_t);
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::mem::{align_of, offset_of, size_of};

    #[test]
    fn inline_storage_layouts_match_headers() {
        let ptr_sz = size_of::<usize>();
        let ptr_align = align_of::<usize>();

        assert_eq!(size_of::<a11_status_t>(), ptr_sz);
        assert_eq!(align_of::<a11_status_t>(), ptr_align);

        assert_eq!(size_of::<a11_bytes_view_t>(), 2 * ptr_sz);
        assert_eq!(size_of::<a11_string_view_t>(), 2 * ptr_sz);
        assert_eq!(size_of::<a11_kv_bytes_t>(), 4 * ptr_sz);
        assert_eq!(size_of::<a11_kv_string_t>(), 4 * ptr_sz);

        assert_eq!(size_of::<a11_time_t>(), 16);
        assert_eq!(align_of::<a11_time_t>(), 8);
        assert_eq!(size_of::<a11_duration_t>(), 16);
        assert_eq!(align_of::<a11_duration_t>(), 8);

        assert_eq!(size_of::<a11_owned_string_t>(), 32);
        assert_eq!(align_of::<a11_owned_string_t>(), 8);

        assert_eq!(size_of::<a11_handle_counters_t>(), 48);
        assert_eq!(align_of::<a11_handle_counters_t>(), 8);
        assert_eq!(offset_of!(a11_handle_counters_t, live_statuses), 8);
        assert_eq!(offset_of!(a11_handle_counters_t, live_runtime_handles), 40);

        assert_eq!(size_of::<a11_abi_info_t>(), 32 + 3 * ptr_sz);
        assert_eq!(align_of::<a11_abi_info_t>(), 8);
        assert_eq!(offset_of!(a11_abi_info_t, features), 16);
        assert_eq!(offset_of!(a11_abi_info_t, version), 32);

        assert_eq!(size_of::<a11_buffer_t>(), 32);
        assert_eq!(align_of::<a11_buffer_t>(), 8);
        assert_eq!(size_of::<a11_buffer_builder_t>(), 96);
        assert_eq!(align_of::<a11_buffer_builder_t>(), 8);

        assert_eq!(size_of::<a11_cancellation_source_t>(), 16);
        assert_eq!(align_of::<a11_cancellation_source_t>(), 8);
        assert_eq!(size_of::<a11_future_unit_t>(), 32);
        assert_eq!(align_of::<a11_future_unit_t>(), 8);
        assert_eq!(size_of::<a11_future_status_t>(), 32);
        assert_eq!(align_of::<a11_future_status_t>(), 8);
        assert_eq!(size_of::<a11_future_int64_t>(), 32);
        assert_eq!(align_of::<a11_future_int64_t>(), 8);
        assert_eq!(size_of::<a11_promise_unit_t>(), 16);
        assert_eq!(align_of::<a11_promise_unit_t>(), 8);
        assert_eq!(size_of::<a11_semaphore_permit_t>(), 32);
        assert_eq!(align_of::<a11_semaphore_permit_t>(), 8);
        assert_eq!(size_of::<a11_future_semaphore_permit_t>(), 64);
        assert_eq!(align_of::<a11_future_semaphore_permit_t>(), 8);
        assert_eq!(size_of::<a11_obs_span_t>(), 80);
        assert_eq!(align_of::<a11_obs_span_t>(), 16);

        assert_eq!(size_of::<a11_chunk_t>(), 96);
        assert_eq!(align_of::<a11_chunk_t>(), 8);
        assert_eq!(size_of::<a11_wire_message_t>(), 96);
        assert_eq!(align_of::<a11_wire_message_t>(), 8);
        assert_eq!(size_of::<a11_future_optional_chunk_t>(), 128);
        assert_eq!(align_of::<a11_future_optional_chunk_t>(), 8);
        assert_eq!(size_of::<a11_future_optional_wire_message_t>(), 128);
        assert_eq!(align_of::<a11_future_optional_wire_message_t>(), 8);

        assert_eq!(size_of::<a11_action_schema_t>(), 192);
        assert_eq!(align_of::<a11_action_schema_t>(), 8);

        assert_eq!(size_of::<a11_future_http2_client_t>(), 40);
        assert_eq!(align_of::<a11_future_http2_client_t>(), 8);

        assert_eq!(size_of::<a11_http_response_t>(), 72);
        assert_eq!(align_of::<a11_http_response_t>(), 8);
        assert_eq!(offset_of!(a11_http_response_t, body), 8);
        assert_eq!(offset_of!(a11_http_response_t, protocol), 40);

        assert_eq!(size_of::<a11_put_bytes_item_t>(), 4 * ptr_sz + 8);
        assert_eq!(align_of::<a11_put_bytes_item_t>(), ptr_align);

        assert_eq!(size_of::<a11_audio_device_info_t>(), 184);
        assert_eq!(align_of::<a11_audio_device_info_t>(), 8);
        assert_eq!(offset_of!(a11_audio_device_info_t, default_sample_rate), 8);
        assert_eq!(offset_of!(a11_audio_device_info_t, is_default_input), 16);
        assert_eq!(offset_of!(a11_audio_device_info_t, name), 24);
        assert_eq!(offset_of!(a11_audio_device_info_t, host_api), 152);

        assert_eq!(size_of::<a11_web_render_result_t>(), 144);
        assert_eq!(align_of::<a11_web_render_result_t>(), 8);
        assert_eq!(offset_of!(a11_web_render_result_t, final_url), 16);
        assert_eq!(offset_of!(a11_web_render_result_t, image_png), 112);

        for sz in [
            size_of::<a11_blocking_pool_t>(),
            size_of::<a11_strand_t>(),
            size_of::<a11_task_group_t>(),
            size_of::<a11_semaphore_t>(),
            size_of::<a11_notification_t>(),
            size_of::<a11_sqlite_chunk_store_factory_t>(),
            size_of::<a11_redis_client_t>(),
            size_of::<a11_node_map_t>(),
            size_of::<a11_async_node_t>(),
            size_of::<a11_action_registry_t>(),
            size_of::<a11_action_t>(),
            size_of::<a11_session_t>(),
            size_of::<a11_session_with_recv_t>(),
            size_of::<a11_service_t>(),
            size_of::<a11_wire_stream_t>(),
            size_of::<a11_websocket_wire_server_t>(),
            size_of::<a11_http2_client_t>(),
            size_of::<a11_http_sse_server_t>(),
            size_of::<a11_tcp_wire_server_t>(),
            size_of::<a11_udp_wire_server_t>(),
            size_of::<a11_signalling_service_t>(),
            size_of::<a11_websocket_signalling_server_t>(),
            size_of::<a11_webrtc_wire_server_t>(),
        ] {
            assert_eq!(sz, 2 * ptr_sz);
        }
    }

    #[test]
    fn abi_info_and_counters_round_trip() {
        let mut info = a11_abi_info_t {
            struct_size: size_of::<a11_abi_info_t>() as u32,
            abi_major: 0,
            abi_minor: 0,
            pointer_size: 0,
            features: 0,
            page_size: 0,
            version: std::ptr::null(),
            target_os: std::ptr::null(),
            target_arch: std::ptr::null(),
        };
        let st = unsafe { a11_query_abi_info(&mut info) };
        assert!(a11_status_is_ok(st));
        assert_eq!(info.abi_major, A11_C_ABI_MAJOR);
        assert_eq!(info.abi_minor, A11_C_ABI_MINOR);
        assert_eq!(info.pointer_size as usize, size_of::<*const c_void>());
        assert!(info.page_size >= 4096);
        assert_ne!(info.features & A11_FEATURE_FOUNDATIONS, 0);

        let mut counters = a11_handle_counters_t {
            struct_size: size_of::<a11_handle_counters_t>() as u32,
            ..Default::default()
        };
        let st = unsafe { a11_get_handle_counters(&mut counters) };
        assert!(a11_status_is_ok(st));
    }
}
