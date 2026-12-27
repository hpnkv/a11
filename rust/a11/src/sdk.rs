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

//! Native observability, audio, search, and web-rendering SDK bindings.

use std::cell::UnsafeCell;
use std::ptr;
use std::time::Duration;

use crate::actions::ActionRegistry;
use crate::error::{check_status, Error, Status};
use crate::util::{
    copy_string, fixed_c_str, owned_string_into_bytes, owned_string_into_string, sv,
};

/// OpenTelemetry tracing configuration and in-memory span inspection.
pub mod obs {
    use super::*;

    /// Telemetry exporter backend.
    #[repr(i32)]
    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub enum ObsExporter {
        InMemory = a11_sys::A11_OBS_EXPORTER_IN_MEMORY,
        Ostream = a11_sys::A11_OBS_EXPORTER_OSTREAM,
        OtlpHttp = a11_sys::A11_OBS_EXPORTER_OTLP_HTTP,
    }

    /// Configures A11's global OpenTelemetry tracer provider.
    pub fn configure(
        service_name: &str,
        exporter: ObsExporter,
        otlp_endpoint: &str,
        otlp_headers: &[(&str, &str)],
        simple_processor: bool,
    ) -> Result<(), Error> {
        let mut raw_headers = Vec::with_capacity(otlp_headers.len());
        for &(k, v) in otlp_headers {
            raw_headers.push(a11_sys::a11_kv_string_t {
                key: sv(k),
                value: sv(v),
            });
        }
        let hdr_ptr = if raw_headers.is_empty() {
            ptr::null()
        } else {
            raw_headers.as_ptr()
        };
        check_status(unsafe {
            a11_sys::a11_obs_configure(
                sv(service_name),
                exporter as i32,
                sv(otlp_endpoint),
                hdr_ptr,
                raw_headers.len(),
                simple_processor,
            )
        })
    }

    /// Returns `true` when telemetry is currently configured.
    pub fn is_configured() -> bool {
        unsafe { a11_sys::a11_obs_is_configured() }
    }

    /// Returns the count of spans captured by the in-memory exporter.
    pub fn recorded_span_count() -> usize {
        unsafe { a11_sys::a11_obs_recorded_span_count() }
    }

    /// Clears spans stored by the in-memory exporter.
    pub fn clear_recorded_spans() {
        unsafe { a11_sys::a11_obs_clear_recorded_spans() };
    }

    /// Flushes and shuts down the global tracer provider.
    pub fn shutdown() {
        unsafe { a11_sys::a11_obs_shutdown() };
    }

    /// OpenTelemetry span kind.
    #[repr(i32)]
    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub enum SpanKind {
        Internal = a11_sys::A11_OBS_SPAN_INTERNAL,
        Server = a11_sys::A11_OBS_SPAN_SERVER,
        Client = a11_sys::A11_OBS_SPAN_CLIENT,
        Producer = a11_sys::A11_OBS_SPAN_PRODUCER,
        Consumer = a11_sys::A11_OBS_SPAN_CONSUMER,
    }

    /// Active telemetry span backed directly by inline `a11_obs_span_t`.
    pub struct Span {
        raw: UnsafeCell<a11_sys::a11_obs_span_t>,
    }

    unsafe impl Send for Span {}
    unsafe impl Sync for Span {}

    impl Span {
        /// Starts a root span with an optional preassigned trace ID hex string.
        pub fn start_root(
            name: &str,
            kind: SpanKind,
            preassigned_trace_id: &str,
        ) -> Result<Self, Error> {
            let mut raw = a11_sys::a11_obs_span_t::default();
            check_status(unsafe {
                a11_sys::a11_obs_start_root_span(
                    sv(name),
                    kind as i32,
                    sv(preassigned_trace_id),
                    &mut raw,
                )
            })?;
            Ok(Self {
                raw: UnsafeCell::new(raw),
            })
        }

        /// Starts a child span linked to `parent`.
        pub fn start_child(name: &str, kind: SpanKind, parent: &Span) -> Result<Self, Error> {
            let mut raw = a11_sys::a11_obs_span_t::default();
            check_status(unsafe {
                a11_sys::a11_obs_start_child_span(sv(name), kind as i32, parent.raw.get(), &mut raw)
            })?;
            Ok(Self {
                raw: UnsafeCell::new(raw),
            })
        }

        /// Returns `true` if this span is recording events and attributes.
        pub fn is_recording(&self) -> bool {
            unsafe { a11_sys::a11_obs_span_is_recording(self.raw.get()) }
        }

        /// Returns the 32-character hexadecimal trace ID.
        pub fn trace_id(&self) -> Result<String, Error> {
            copy_string(|dst, cap, out_len| unsafe {
                a11_sys::a11_obs_span_trace_id_copy(self.raw.get(), dst, cap, out_len)
            })
        }

        /// Returns the 16-character hexadecimal span ID.
        pub fn span_id(&self) -> Result<String, Error> {
            copy_string(|dst, cap, out_len| unsafe {
                a11_sys::a11_obs_span_span_id_copy(self.raw.get(), dst, cap, out_len)
            })
        }

        /// Attaches a string attribute to this span.
        pub fn set_string_attribute(&self, key: &str, value: &str) {
            unsafe {
                a11_sys::a11_obs_span_set_string_attribute(self.raw.get(), sv(key), sv(value));
            }
        }

        /// Attaches an integer attribute to this span.
        pub fn set_int_attribute(&self, key: &str, value: i64) {
            unsafe {
                a11_sys::a11_obs_span_set_int_attribute(self.raw.get(), sv(key), value);
            }
        }

        /// Records a named span event.
        pub fn add_event(&self, name: &str) {
            unsafe {
                a11_sys::a11_obs_span_add_event(self.raw.get(), sv(name));
            }
        }

        /// Sets the span's canonical status.
        pub fn set_status(&self, status: &Status) {
            let guard = status.to_raw_guard();
            unsafe {
                a11_sys::a11_obs_span_set_status(self.raw.get(), guard.raw());
            }
        }

        /// Ends the span explicitly (also called automatically on drop).
        pub fn end(&self) {
            unsafe { a11_sys::a11_obs_span_end(self.raw.get()) };
        }
    }

    impl Drop for Span {
        fn drop(&mut self) {
            unsafe { a11_sys::a11_obs_span_destroy(self.raw.get_mut()) };
        }
    }
}

/// Native audio capture actions and input device discovery.
pub mod audio {
    use super::*;

    /// Audio input device descriptor.
    #[derive(Debug, Clone, PartialEq)]
    pub struct AudioDeviceInfo {
        pub index: i32,
        pub max_input_channels: i32,
        pub default_sample_rate: f64,
        pub is_default_input: bool,
        pub name: String,
        pub host_api: String,
    }

    /// Registers A11 audio actions on `registry`.
    pub fn register_audio_actions(registry: &ActionRegistry) -> Result<(), Error> {
        check_status(unsafe { a11_sys::a11_register_audio_actions(registry.as_raw_mut()) })
    }

    /// Lists available audio input devices reported by the native backend.
    pub fn list_input_devices() -> Result<Vec<AudioDeviceInfo>, Error> {
        let mut count: usize = 0;
        check_status(unsafe {
            a11_sys::a11_audio_list_input_devices(ptr::null_mut(), 0, &mut count)
        })?;
        if count == 0 {
            return Ok(Vec::new());
        }
        let mut raw = vec![a11_sys::a11_audio_device_info_t::default(); count];
        let mut actual: usize = 0;
        check_status(unsafe {
            a11_sys::a11_audio_list_input_devices(raw.as_mut_ptr(), raw.len(), &mut actual)
        })?;
        let n = actual.min(raw.len());
        let mut out = Vec::with_capacity(n);
        for item in &raw[..n] {
            out.push(AudioDeviceInfo {
                index: item.index,
                max_input_channels: item.max_input_channels,
                default_sample_rate: item.default_sample_rate,
                is_default_input: item.is_default_input,
                name: fixed_c_str(&item.name),
                host_api: fixed_c_str(&item.host_api),
            });
        }
        Ok(out)
    }
}

/// Native filesystem search actions.
pub mod search {
    use super::*;

    /// Registers A11 search actions scoped to `root_dir` on `registry`.
    pub fn register_search_actions(registry: &ActionRegistry, root_dir: &str) -> Result<(), Error> {
        check_status(unsafe {
            a11_sys::a11_register_search_actions(registry.as_raw_mut(), sv(root_dir))
        })
    }
}

/// Native web-page rendering helper.
pub mod web {
    use super::*;

    /// Result returned by [`render_web_page`].
    #[derive(Debug, Clone, PartialEq, Eq)]
    pub struct WebRenderResult {
        pub status_code: i32,
        pub image_width: i32,
        pub image_height: i32,
        pub image_tile_count: i32,
        pub final_url: String,
        pub html: String,
        pub text: String,
        pub image_png: Vec<u8>,
    }

    /// Renders `url` via the configured native or platform web renderer.
    pub fn render_web_page(
        url: &str,
        user_agent: &str,
        max_redirects: i32,
        timeout: Option<Duration>,
        include_image: bool,
    ) -> Result<WebRenderResult, Error> {
        let timeout_ms = timeout.map_or(0, |d| d.as_millis().min(i64::MAX as u128) as i64);
        let mut raw = a11_sys::a11_web_render_result_t::default();
        check_status(unsafe {
            a11_sys::a11_render_web_page(
                sv(url),
                sv(user_agent),
                max_redirects,
                timeout_ms,
                include_image,
                &mut raw,
            )
        })?;
        let final_url = unsafe { owned_string_into_string(&mut raw.final_url) };
        let html = unsafe { owned_string_into_string(&mut raw.html) };
        let text = unsafe { owned_string_into_string(&mut raw.text) };
        let image_png = unsafe { owned_string_into_bytes(&mut raw.image_png) };
        Ok(WebRenderResult {
            status_code: raw.status_code,
            image_width: raw.image_width,
            image_height: raw.image_height,
            image_tile_count: raw.image_tile_count,
            final_url,
            html,
            text,
            image_png,
        })
    }
}
