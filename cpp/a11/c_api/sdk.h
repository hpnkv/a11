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

#ifndef A11_C_API_SDK_H_
#define A11_C_API_SDK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/actions.h"
#include "a11/c_api/core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- a11::obs ------------------------------------------------------------ */

typedef enum a11_obs_exporter {
  A11_OBS_EXPORTER_IN_MEMORY = 1,
  A11_OBS_EXPORTER_OSTREAM = 2,
  A11_OBS_EXPORTER_OTLP_HTTP = 3,
} a11_obs_exporter_t;

A11_C_API a11_status_t a11_obs_configure(
    a11_string_view_t service_name, int32_t exporter,
    a11_string_view_t otlp_endpoint,
    const a11_kv_string_t* A11_NULLABLE otlp_headers, size_t otlp_header_count,
    bool simple_processor);
A11_C_API bool a11_obs_is_configured(void);
A11_C_API size_t a11_obs_recorded_span_count(void);
A11_C_API void a11_obs_clear_recorded_spans(void);
A11_C_API void a11_obs_shutdown(void);

typedef enum a11_obs_span_kind {
  A11_OBS_SPAN_INTERNAL = 0,
  A11_OBS_SPAN_SERVER = 1,
  A11_OBS_SPAN_CLIENT = 2,
  A11_OBS_SPAN_PRODUCER = 3,
  A11_OBS_SPAN_CONSUMER = 4,
} a11_obs_span_kind_t;

/* Inline value holding a11::obs::Span directly (zero heap allocation). */
typedef struct a11_obs_span {
  A11_ALIGNAS(16) uint8_t _opaque[80];
} a11_obs_span_t;

A11_C_API a11_status_t a11_obs_start_root_span(
    a11_string_view_t name, int32_t kind,
    a11_string_view_t preassigned_trace_id,
    a11_obs_span_t* A11_NONNULL out_span);
A11_C_API a11_status_t a11_obs_start_child_span(
    a11_string_view_t name, int32_t kind,
    const a11_obs_span_t* A11_NONNULL parent,
    a11_obs_span_t* A11_NONNULL out_span);
A11_C_API bool a11_obs_span_is_recording(
    const a11_obs_span_t* A11_NULLABLE span);
A11_C_API a11_status_t a11_obs_span_trace_id_copy(
    const a11_obs_span_t* A11_NONNULL span, char* A11_NULLABLE dst, size_t cap,
    size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_obs_span_span_id_copy(
    const a11_obs_span_t* A11_NONNULL span, char* A11_NULLABLE dst, size_t cap,
    size_t* A11_NULLABLE out_len);
A11_C_API void a11_obs_span_set_string_attribute(
    a11_obs_span_t* A11_NULLABLE span, a11_string_view_t key,
    a11_string_view_t value);
A11_C_API void a11_obs_span_set_int_attribute(
    a11_obs_span_t* A11_NULLABLE span, a11_string_view_t key, int64_t value);
A11_C_API void a11_obs_span_add_event(a11_obs_span_t* A11_NULLABLE span,
                                      a11_string_view_t name);
A11_C_API void a11_obs_span_set_status(a11_obs_span_t* A11_NULLABLE span,
                                       a11_status_t status);
A11_C_API void a11_obs_span_end(a11_obs_span_t* A11_NULLABLE span);
A11_C_API void a11_obs_span_destroy(a11_obs_span_t* A11_NULLABLE span);

/* --- a11::sdk::audio ----------------------------------------------------- */

typedef struct a11_audio_device_info {
  int32_t index;
  int32_t max_input_channels;
  double default_sample_rate;
  bool is_default_input;
  uint8_t reserved[7];
  char name[128];
  char host_api[32];
} a11_audio_device_info_t;

A11_C_API a11_status_t
a11_register_audio_actions(a11_action_registry_t* A11_NONNULL registry);
A11_C_API a11_status_t a11_audio_list_input_devices(
    a11_audio_device_info_t* A11_NULLABLE out_devices, size_t cap,
    size_t* A11_NULLABLE out_count);

typedef int32_t (*a11_android_audio_devices_fn)(
    a11_audio_device_info_t* A11_NULLABLE out_devices, size_t cap,
    size_t* A11_NULLABLE out_count, void* A11_NULLABLE user_ctx);

A11_C_API void a11_set_android_audio_devices_provider(
    a11_android_audio_devices_fn A11_NULLABLE fn, void* A11_NULLABLE user_ctx);

/* --- a11::sdk::search ---------------------------------------------------- */

A11_C_API a11_status_t a11_register_search_actions(
    a11_action_registry_t* A11_NONNULL registry, a11_string_view_t root_dir);

/* --- a11::sdk::http ------------------------------------------------------ */

A11_C_API a11_status_t
a11_register_http_actions(a11_action_registry_t* A11_NONNULL registry);

/* --- a11::sdk::http::RenderWebPage --------------------------------------- */

typedef struct a11_web_render_result {
  int32_t status_code;
  int32_t image_width;
  int32_t image_height;
  int32_t image_tile_count;
  a11_owned_string_t final_url;
  a11_owned_string_t html;
  a11_owned_string_t text;
  a11_owned_string_t image_png;
} a11_web_render_result_t;

typedef int32_t (*a11_platform_web_render_fn)(
    a11_string_view_t url, a11_string_view_t user_agent, int32_t max_redirects,
    int64_t timeout_millis, bool include_image,
    a11_web_render_result_t* A11_NONNULL out_result,
    void* A11_NULLABLE user_ctx);

A11_C_API void a11_set_platform_web_renderer(
    a11_platform_web_render_fn A11_NULLABLE fn, void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t a11_render_web_page(
    a11_string_view_t url, a11_string_view_t user_agent, int32_t max_redirects,
    int64_t timeout_millis, bool include_image,
    a11_web_render_result_t* A11_NONNULL out_result);
A11_C_API void a11_web_render_result_destroy(
    a11_web_render_result_t* A11_NULLABLE result);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_SDK_H_
