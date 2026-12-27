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

#include "a11/c_api/flow.h"

#include <string>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>
#include <nlohmann/json.hpp>

#include "a11/actions/registry.h"
#include "a11/c_api/internal.h"
#include "a11/concurrency/executor.h"
#include "a11/flow/service.h"
#include "a11/json_codec.h"
#include "a11/net/wire_stream.h"
#include "a11/service/session.h"

#if defined(A11_C_API_HAS_FLOW_ACTIONS)
#include "a11/flow/interpreter/interpreter.h"
#include "sdk/flow/actions/flow_actions.h"
#endif

using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::InitFuture;
using a11::c_api::internal::InitOwnedString;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::WrapStatus;

extern "C" {

A11_C_API a11_status_t a11_register_flow_actions(
    a11_action_registry_t* registry, a11_string_view_t root_dir,
    bool writable) {
  if (registry == nullptr || IsZeroed(registry)) {
    return WrapStatus(absl::InvalidArgumentError("registry is empty"));
  }
#if defined(A11_C_API_HAS_FLOW_ACTIONS)
  auto& reg = RefSharedHandle<a11::actions::ActionRegistry>(registry);
  const std::string root(ToStringView(root_dir));
  std::vector<std::string> roots;
  if (!root.empty()) {
    roots.push_back(root);
  }
  auto caps = writable ? a11::sdk::flow::WorkspaceCapabilities(std::move(roots))
                       : a11::sdk::flow::ReadOnlyCapabilities(std::move(roots));
  return WrapStatus(a11::sdk::flow::RegisterFlowActions(*reg, caps));
#else
  (void)root_dir;
  (void)writable;
  return WrapStatus(
      absl::UnimplementedError("Flow standard actions are not enabled"));
#endif
}

A11_C_API a11_status_t a11_flow_service_handle(
    a11_string_view_t request_json, a11_owned_string_t* out_response_json) {
  if (out_response_json == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_response_json is null"));
  }
  auto parsed =
      a11::ParseJson(ToStringView(request_json), "flow service request");
  if (!parsed.ok()) {
    return WrapStatus(parsed.status());
  }
  const nlohmann::json response = a11::flow::Handle(*parsed);
  auto dumped = a11::DumpJson(response, "flow service response");
  if (!dumped.ok()) {
    return WrapStatus(dumped.status());
  }
  InitOwnedString(out_response_json, std::move(*dumped));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_flow_service_handle_copy(
    a11_string_view_t request_json, char* dst, size_t cap, size_t* out_len) {
  auto parsed =
      a11::ParseJson(ToStringView(request_json), "flow service request");
  if (!parsed.ok()) {
    return WrapStatus(parsed.status());
  }
  const nlohmann::json response = a11::flow::Handle(*parsed);
  auto dumped = a11::DumpJson(response, "flow service response");
  if (!dumped.ok()) {
    return WrapStatus(dumped.status());
  }
  return CopyStringToCaller(*dumped, dst, cap, out_len);
}

A11_C_API a11_status_t a11_flow_interpreter_run(
    a11_string_view_t source_text, a11_string_view_t source_name,
    const a11_action_registry_t* registry, a11_string_view_t root_dir,
    bool writable, const a11_wire_stream_t* dispatch_stream,
    const a11_session_t* session, int64_t timeout_nanos,
    a11_future_int64_t* out_future) {
  if (out_future == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_future is null"));
  }
#if defined(A11_C_API_HAS_FLOW_ACTIONS)
  a11::flow::interpreter::Source src;
  src.text = std::string(ToStringView(source_text));
  src.name = std::string(ToStringView(source_name));
  if (src.name.empty()) {
    src.name = "<memory>";
  }
  a11::flow::interpreter::RunOptions opts;
  opts.standard_streams = false;
  std::vector<std::string> roots;
  const std::string root(ToStringView(root_dir));
  if (!root.empty()) {
    roots.push_back(root);
  }
  opts.capabilities =
      writable ? a11::sdk::flow::WorkspaceCapabilities(std::move(roots))
               : a11::sdk::flow::ReadOnlyCapabilities(std::move(roots));
  if (registry != nullptr && !IsZeroed(registry)) {
    opts.registry = RefSharedHandle<a11::actions::ActionRegistry>(registry);
  }
  if (dispatch_stream != nullptr && !IsZeroed(dispatch_stream)) {
    opts.dispatch_stream = RefSharedHandle<a11::net::WireStream>(dispatch_stream);
  }
  if (session != nullptr && !IsZeroed(session)) {
    opts.session = RefSharedHandle<a11::service::Session>(session);
  }
  if (timeout_nanos > 0) {
    opts.timeout = absl::Nanoseconds(timeout_nanos);
  }

  auto fut = a11::Submit<int64_t>(
      [src = std::move(src),
       opts = std::move(opts)]() mutable -> absl::StatusOr<int64_t> {
        auto outcome = a11::flow::interpreter::Run(src, opts);
        if (!outcome.ok()) {
          return outcome.status();
        }
        return static_cast<int64_t>(outcome->exit_code);
      });
  InitFuture(out_future, std::move(fut));
  return A11_STATUS_OK_VALUE;
#else
  (void)source_text;
  (void)source_name;
  (void)registry;
  (void)root_dir;
  (void)writable;
  (void)dispatch_stream;
  (void)session;
  (void)timeout_nanos;
  return WrapStatus(
      absl::UnimplementedError("Flow interpreter is not enabled"));
#endif
}

}  // extern "C"
