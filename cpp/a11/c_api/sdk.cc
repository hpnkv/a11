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

#include "a11/c_api/sdk.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/actions/registry.h"
#include "a11/c_api/internal.h"
#include "a11/obs/provider.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"

#if defined(A11_C_API_HAS_AUDIO)
#include "sdk/audio/actions/audio_actions.h"
#include "sdk/audio/device.h"
#if defined(__ANDROID__)
#include "sdk/audio/internal/capture_backend.h"
#endif
#endif

#if defined(A11_C_API_HAS_SEARCH_ACTIONS)
#include "a11/concurrency/blocking_pool.h"
#include "a11/io/file.h"
#include "a11/search/tree.h"
#include "sdk/search/actions.h"
#endif

#if defined(A11_C_API_HAS_HTTP)
#include "sdk/http/actions/http_actions.h"
#include "sdk/http/render/web_render.h"
#endif

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroyIn;
using a11::c_api::internal::InitOwnedString;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::UnwrapStatusCopy;
using a11::c_api::internal::WrapStatus;

namespace {

void CopyBoundedCString(char* dst, size_t cap, std::string_view src) {
  if (dst == nullptr || cap == 0) {
    return;
  }
  const size_t n = std::min(cap - 1, src.size());
  if (n > 0) {
    std::memcpy(dst, src.data(), n);
  }
  dst[n] = '\0';
}

}  // namespace

extern "C" {

/* --- Observability ------------------------------------------------------- */

A11_C_API a11_status_t a11_obs_configure(
    a11_string_view_t service_name, int32_t exporter,
    a11_string_view_t otlp_endpoint, const a11_kv_string_t* otlp_headers,
    size_t otlp_header_count, bool simple_processor) {
  a11::obs::ProviderOptions opts;
  const std::string_view svc = ToStringView(service_name);
  if (!svc.empty()) {
    opts.service_name = std::string(svc);
  }
  switch (exporter) {
    case A11_OBS_EXPORTER_IN_MEMORY:
      opts.exporter = a11::obs::ExporterKind::kInMemory;
      break;
    case A11_OBS_EXPORTER_OSTREAM:
      opts.exporter = a11::obs::ExporterKind::kOstream;
      break;
    case A11_OBS_EXPORTER_OTLP_HTTP:
      opts.exporter = a11::obs::ExporterKind::kOtlpHttp;
      break;
    default:
      return WrapStatus(absl::InvalidArgumentError("unknown obs exporter"));
  }
  opts.use_simple_processor = simple_processor;
  opts.otlp_endpoint = std::string(ToStringView(otlp_endpoint));
  for (size_t i = 0; i < otlp_header_count; ++i) {
    opts.otlp_headers.emplace_back(
        std::string(ToStringView(otlp_headers[i].key)),
        std::string(ToStringView(otlp_headers[i].value)));
  }
  return WrapStatus(a11::obs::Configure(opts));
}

A11_C_API bool a11_obs_is_configured(void) {
  return a11::obs::IsConfigured();
}

A11_C_API size_t a11_obs_recorded_span_count(void) {
  return a11::obs::GetRecordedSpans().size();
}

A11_C_API void a11_obs_clear_recorded_spans(void) {
  a11::obs::ClearRecordedSpans();
}

namespace {

a11::obs::SpanKind ToObsSpanKind(int32_t kind) {
  switch (kind) {
    case A11_OBS_SPAN_SERVER:
      return a11::obs::SpanKind::kServer;
    case A11_OBS_SPAN_CLIENT:
      return a11::obs::SpanKind::kClient;
    case A11_OBS_SPAN_PRODUCER:
      return a11::obs::SpanKind::kProducer;
    case A11_OBS_SPAN_CONSUMER:
      return a11::obs::SpanKind::kConsumer;
    default:
      return a11::obs::SpanKind::kInternal;
  }
}

}  // namespace

A11_C_API a11_status_t a11_obs_start_root_span(
    a11_string_view_t name, int32_t kind,
    a11_string_view_t preassigned_trace_id, a11_obs_span_t* out_span) {
  if (out_span == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_span is null"));
  }
  ConstructIn<a11::obs::Span>(
      out_span, a11::obs::Tracer::StartRootSpan(
                    ToStringView(name), ToObsSpanKind(kind),
                    ToStringView(preassigned_trace_id)));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_obs_start_child_span(a11_string_view_t name,
                                                int32_t kind,
                                                const a11_obs_span_t* parent,
                                                a11_obs_span_t* out_span) {
  if (parent == nullptr || out_span == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  if (IsZeroed(parent)) {
    return a11_obs_start_root_span(name, kind, {nullptr, 0}, out_span);
  }
  ConstructIn<a11::obs::Span>(
      out_span, a11::obs::Tracer::StartChildSpan(
                    ToStringView(name), ToObsSpanKind(kind),
                    *Place<a11::obs::Span>(parent)));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API bool a11_obs_span_is_recording(const a11_obs_span_t* span) {
  if (span == nullptr || IsZeroed(span)) {
    return false;
  }
  return Place<a11::obs::Span>(span)->IsRecording();
}

A11_C_API a11_status_t a11_obs_span_trace_id_copy(const a11_obs_span_t* span,
                                                  char* dst, size_t cap,
                                                  size_t* out_len) {
  if (span == nullptr || IsZeroed(span)) {
    return CopyStringToCaller({}, dst, cap, out_len);
  }
  return CopyStringToCaller(Place<a11::obs::Span>(span)->TraceIdHex(), dst, cap,
                            out_len);
}

A11_C_API a11_status_t a11_obs_span_span_id_copy(const a11_obs_span_t* span,
                                                 char* dst, size_t cap,
                                                 size_t* out_len) {
  if (span == nullptr || IsZeroed(span)) {
    return CopyStringToCaller({}, dst, cap, out_len);
  }
  return CopyStringToCaller(Place<a11::obs::Span>(span)->SpanIdHex(), dst, cap,
                            out_len);
}

A11_C_API void a11_obs_span_set_string_attribute(a11_obs_span_t* span,
                                                 a11_string_view_t key,
                                                 a11_string_view_t value) {
  if (span == nullptr || IsZeroed(span)) {
    return;
  }
  Place<a11::obs::Span>(span)->SetAttribute(ToStringView(key),
                                            ToStringView(value));
}

A11_C_API void a11_obs_span_set_int_attribute(a11_obs_span_t* span,
                                              a11_string_view_t key,
                                              int64_t value) {
  if (span == nullptr || IsZeroed(span)) {
    return;
  }
  Place<a11::obs::Span>(span)->SetAttribute(ToStringView(key), value);
}

A11_C_API void a11_obs_span_add_event(a11_obs_span_t* span,
                                      a11_string_view_t name) {
  if (span == nullptr || IsZeroed(span)) {
    return;
  }
  Place<a11::obs::Span>(span)->AddEvent(ToStringView(name));
}

A11_C_API void a11_obs_span_set_status(a11_obs_span_t* span,
                                       a11_status_t status) {
  if (span == nullptr || IsZeroed(span)) {
    return;
  }
  Place<a11::obs::Span>(span)->SetStatus(UnwrapStatusCopy(&status));
}

A11_C_API void a11_obs_span_end(a11_obs_span_t* span) {
  if (span == nullptr || IsZeroed(span)) {
    return;
  }
  Place<a11::obs::Span>(span)->End();
}

A11_C_API void a11_obs_span_destroy(a11_obs_span_t* span) {
  if (span == nullptr || IsZeroed(span)) {
    return;
  }
  DestroyIn<a11::obs::Span>(span);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
}

A11_C_API a11_status_t
a11_register_http_actions(a11_action_registry_t* registry) {
  if (registry == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("registry is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  auto& reg = RefSharedHandle<a11::actions::ActionRegistry>(registry);
  if (reg == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("registry is empty"));
  }
  return WrapStatus(a11::sdk::http::RegisterHttpActions(*reg));
#else
  return WrapStatus(absl::UnimplementedError("HTTP actions are not enabled"));
#endif
}

A11_C_API void a11_obs_shutdown(void) {
  a11::obs::Shutdown();
}

/* --- Audio SDK ----------------------------------------------------------- */

A11_C_API a11_status_t
a11_register_audio_actions(a11_action_registry_t* registry) {
  if (registry == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("registry is null"));
  }
#if defined(A11_C_API_HAS_AUDIO)
  auto& reg = RefSharedHandle<a11::actions::ActionRegistry>(registry);
  if (reg == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("registry is empty"));
  }
  return WrapStatus(a11::sdk::audio::RegisterAudioActions(*reg));
#else
  return WrapStatus(absl::UnimplementedError("Audio SDK is not enabled"));
#endif
}

A11_C_API a11_status_t a11_audio_list_input_devices(
    a11_audio_device_info_t* out_devices, size_t cap, size_t* out_count) {
  if (out_count == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_count is null"));
  }
  *out_count = 0;
#if defined(A11_C_API_HAS_AUDIO)
  auto devices = a11::sdk::audio::ListDevices();
  if (!devices.ok()) {
    return WrapStatus(devices.status());
  }
  *out_count = devices->size();
  if (out_devices == nullptr || cap == 0) {
    return A11_STATUS_OK_VALUE;
  }
  const size_t n = std::min(cap, devices->size());
  for (size_t i = 0; i < n; ++i) {
    const auto& d = (*devices)[i];
    std::memset(&out_devices[i], 0, sizeof(out_devices[i]));
    out_devices[i].index = d.index;
    out_devices[i].max_input_channels = d.max_input_channels;
    out_devices[i].default_sample_rate = d.default_sample_rate;
    out_devices[i].is_default_input = d.is_default_input;
    CopyBoundedCString(out_devices[i].name, sizeof(out_devices[i].name),
                       d.name);
    CopyBoundedCString(out_devices[i].host_api, sizeof(out_devices[i].host_api),
                       d.host_api);
  }
  return A11_STATUS_OK_VALUE;
#else
  (void)out_devices;
  (void)cap;
  return WrapStatus(absl::UnimplementedError("Audio SDK is not enabled"));
#endif
}

A11_C_API void a11_set_android_audio_devices_provider(
    a11_android_audio_devices_fn fn, void* user_ctx) {
#if defined(A11_C_API_HAS_AUDIO) && defined(__ANDROID__)
  if (fn == nullptr) {
    a11::sdk::audio::internal::SetAndroidAudioDevicesProvider({});
    return;
  }
  a11::sdk::audio::internal::SetAndroidAudioDevicesProvider(
      [fn, user_ctx]() -> absl::StatusOr<std::vector<a11::sdk::audio::DeviceInfo>> {
        std::vector<a11_audio_device_info_t> raw(32);
        size_t count = 0;
        const int32_t rc = fn(raw.data(), raw.size(), &count, user_ctx);
        if (rc != 0) {
          return absl::UnavailableError(
              "Android AudioManager device query failed");
        }
        const size_t n = std::min(count, raw.size());
        std::vector<a11::sdk::audio::DeviceInfo> out;
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) {
          a11::sdk::audio::DeviceInfo d;
          d.index = raw[i].index;
          d.name = raw[i].name;
          d.host_api = raw[i].host_api[0] != '\0' ? raw[i].host_api : "AAudio";
          d.max_input_channels = raw[i].max_input_channels;
          d.default_sample_rate = raw[i].default_sample_rate;
          d.is_default_input = raw[i].is_default_input;
          out.push_back(std::move(d));
        }
        return out;
      });
#else
  (void)fn;
  (void)user_ctx;
#endif
}

/* --- Search SDK ---------------------------------------------------------- */

A11_C_API a11_status_t a11_register_search_actions(
    a11_action_registry_t* registry, a11_string_view_t root_dir) {
  if (registry == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("registry is null"));
  }
#if defined(A11_C_API_HAS_SEARCH_ACTIONS)
  auto& reg = RefSharedHandle<a11::actions::ActionRegistry>(registry);
  if (reg == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("registry is empty"));
  }
  const std::string root(ToStringView(root_dir));
  if (root.empty()) {
    return WrapStatus(absl::InvalidArgumentError("root_dir must not be empty"));
  }
  std::error_code ec;
  const std::filesystem::path canonical_root =
      std::filesystem::weakly_canonical(root, ec);
  if (ec) {
    return WrapStatus(absl::InvalidArgumentError("invalid search root_dir"));
  }
  auto pool_or = a11::BlockingPool::CreateShared(size_t{2});
  if (!pool_or.ok()) {
    return WrapStatus(pool_or.status());
  }
  a11::sdk::search::SearchResources resources;
  resources.pool = std::move(*pool_or);
  resources.tree = [canonical_root](
                       const std::shared_ptr<a11::actions::Action>&,
                       std::string_view token)
      -> absl::StatusOr<std::unique_ptr<a11::search::TreeProvider>> {
    std::error_code inner_ec;
    const std::filesystem::path target =
        token.empty() || token == "."
            ? canonical_root
            : std::filesystem::weakly_canonical(
                  canonical_root / std::filesystem::path(token), inner_ec);
    if (inner_ec) {
      return absl::InvalidArgumentError("invalid search tree token");
    }
    const auto rel = target.lexically_relative(canonical_root);
    if (rel.empty() || rel.native().starts_with("..")) {
      return absl::PermissionDeniedError("search token escapes granted root");
    }
    return a11::search::NativeTree(target.string());
  };
  resources.source = [canonical_root](
                         const std::shared_ptr<a11::actions::Action>&,
                         std::string_view token)
      -> absl::StatusOr<a11::sdk::search::SourceLease> {
    std::error_code inner_ec;
    const std::filesystem::path target = std::filesystem::weakly_canonical(
        canonical_root / std::filesystem::path(token), inner_ec);
    if (inner_ec) {
      return absl::InvalidArgumentError("invalid search source token");
    }
    const auto rel = target.lexically_relative(canonical_root);
    if (rel.empty() || rel.native().starts_with("..")) {
      return absl::PermissionDeniedError("source token escapes granted root");
    }
    auto file_or = a11::io::File::Open(target.string(), a11::io::OpenMode::kRead);
    if (!file_or.ok()) {
      return file_or.status();
    }
    a11::sdk::search::SourceLease lease;
    lease.source = std::make_unique<a11::io::File>(std::move(*file_or));
    return lease;
  };
  return WrapStatus(
      a11::sdk::search::RegisterSearchActions(*reg, std::move(resources)));
#else
  (void)root_dir;
  return WrapStatus(absl::UnimplementedError("Search actions not enabled"));
#endif
}

/* --- Web Rendering ------------------------------------------------------- */

A11_C_API void a11_set_platform_web_renderer(a11_platform_web_render_fn fn,
                                             void* user_ctx) {
#if defined(A11_C_API_HAS_HTTP)
  if (fn == nullptr) {
    a11::sdk::http::SetPlatformWebRenderer({});
    return;
  }
  a11::sdk::http::SetPlatformWebRenderer(
      [fn, user_ctx](const a11::sdk::http::WebRenderRequest& req)
          -> absl::StatusOr<a11::sdk::http::WebRenderResult> {
        a11_web_render_result_t raw{};
        int64_t timeout_ms = 30000;
        if (req.deadline != absl::InfiniteFuture()) {
          timeout_ms =
              std::max<int64_t>(1, absl::ToInt64Milliseconds(req.deadline -
                                                             absl::Now()));
        }
        const int32_t rc = fn(
            {req.url.data(), req.url.size()},
            {req.user_agent.data(), req.user_agent.size()}, req.max_redirects,
            timeout_ms, req.include_image, &raw, user_ctx);
        if (rc != 0) {
          a11_web_render_result_destroy(&raw);
          return absl::UnavailableError("platform web renderer failed");
        }
        a11::sdk::http::WebRenderResult res;
        res.status_code = raw.status_code;
        res.image_width = raw.image_width;
        res.image_height = raw.image_height;
        res.image_tile_count = raw.image_tile_count;
        const auto final_url = a11_owned_string_view(&raw.final_url);
        const auto html = a11_owned_string_view(&raw.html);
        const auto text = a11_owned_string_view(&raw.text);
        const auto png = a11_owned_string_view(&raw.image_png);
        if (final_url.size > 0) {
          res.final_url.assign(final_url.data, final_url.size);
        }
        if (html.size > 0) {
          res.html.assign(html.data, html.size);
        }
        if (text.size > 0) {
          res.text.assign(text.data, text.size);
        }
        if (png.size > 0) {
          res.image_png.assign(png.data, png.size);
        }
        a11_web_render_result_destroy(&raw);
        if (req.response_observer != nullptr) {
          a11::sdk::http::WebRenderResponse meta;
          meta.final_url = res.final_url;
          meta.status_code = res.status_code;
          (void)req.response_observer->OnResponse(meta);
        }
        return res;
      });
#else
  (void)fn;
  (void)user_ctx;
#endif
}

A11_C_API a11_status_t a11_render_web_page(a11_string_view_t url,
                                           a11_string_view_t user_agent,
                                           int32_t max_redirects,
                                           int64_t timeout_millis,
                                           bool include_image,
                                           a11_web_render_result_t* out_result) {
  if (out_result == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_result is null"));
  }
  std::memset(out_result, 0, sizeof(*out_result));
#if defined(A11_C_API_HAS_HTTP)
  a11::sdk::http::WebRenderRequest req;
  req.url = std::string(ToStringView(url));
  req.user_agent = std::string(ToStringView(user_agent));
  if (max_redirects >= 0) {
    req.max_redirects = max_redirects;
  }
  if (timeout_millis > 0) {
    req.deadline = absl::Now() + absl::Milliseconds(timeout_millis);
  }
  req.include_image = include_image;
  auto res = a11::sdk::http::RenderWebPage(req);
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  out_result->status_code = res->status_code;
  out_result->image_width = res->image_width;
  out_result->image_height = res->image_height;
  out_result->image_tile_count = res->image_tile_count;
  InitOwnedString(&out_result->final_url, std::move(res->final_url));
  InitOwnedString(&out_result->html, std::move(res->html));
  InitOwnedString(&out_result->text, std::move(res->text));
  InitOwnedString(&out_result->image_png, std::move(res->image_png));
  return A11_STATUS_OK_VALUE;
#else
  (void)url;
  (void)user_agent;
  (void)max_redirects;
  (void)timeout_millis;
  (void)include_image;
  return WrapStatus(absl::UnimplementedError("Web rendering is not enabled"));
#endif
}

A11_C_API void a11_web_render_result_destroy(a11_web_render_result_t* result) {
  if (result == nullptr) {
    return;
  }
  a11_owned_string_destroy(&result->final_url);
  a11_owned_string_destroy(&result->html);
  a11_owned_string_destroy(&result->text);
  a11_owned_string_destroy(&result->image_png);
  result->status_code = 0;
  result->image_width = 0;
  result->image_height = 0;
  result->image_tile_count = 0;
}

}  // extern "C"
