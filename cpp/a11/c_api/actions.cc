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

#include "a11/c_api/actions.h"

#include <memory>
#include <string>
#include <utility>

#include <absl/status/status.h>

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/c_api/internal.h"
#include "a11/c_api/net.h"
#include "a11/c_api/service.h"
#include "a11/concurrency/future.h"
#include "a11/net/wire_stream.h"
#include "a11/nodes/node_map.h"
#include "a11/service/session.h"

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroyIn;
using a11::c_api::internal::DestroySharedHandle;
using a11::c_api::internal::InitFuture;
using a11::c_api::internal::InitSharedHandle;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::ToUnitFuture;
using a11::c_api::internal::WrapStatus;

namespace {

struct HandlerContext {
  void* ctx = nullptr;
  a11_destroy_ctx_fn destroy = nullptr;
  HandlerContext(void* c, a11_destroy_ctx_fn d) : ctx(c), destroy(d) {}
  ~HandlerContext() {
    if (destroy != nullptr) {
      destroy(ctx);
    }
  }
  HandlerContext(const HandlerContext&) = delete;
  HandlerContext& operator=(const HandlerContext&) = delete;
};

}  // namespace

extern "C" {

A11_C_API a11_status_t a11_action_schema_init(
    a11_string_view_t name, a11_string_view_t description,
    a11_action_schema_t* out_schema) {
  if (out_schema == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_schema is null"));
  }
  a11::actions::ActionSchema schema;
  schema.name = std::string(ToStringView(name));
  schema.description = std::string(ToStringView(description));
  ConstructIn<a11::actions::ActionSchema>(out_schema, std::move(schema));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_schema_add_input(a11_action_schema_t* schema,
                                                   a11_string_view_t name,
                                                   a11_string_view_t type,
                                                   bool required, bool unary) {
  if (schema == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("schema is null"));
  }
  a11::actions::ActionPortSchema spec;
  spec.name = std::string(ToStringView(name));
  spec.type = std::string(ToStringView(type));
  spec.required = required;
  spec.unary = unary;
  Place<a11::actions::ActionSchema>(schema)->inputs.insert_or_assign(
      spec.name, std::move(spec));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_schema_add_output(a11_action_schema_t* schema,
                                                    a11_string_view_t name,
                                                    a11_string_view_t type,
                                                    bool required, bool unary) {
  if (schema == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("schema is null"));
  }
  a11::actions::ActionPortSchema spec;
  spec.name = std::string(ToStringView(name));
  spec.type = std::string(ToStringView(type));
  spec.required = required;
  spec.unary = unary;
  Place<a11::actions::ActionSchema>(schema)->outputs.insert_or_assign(
      spec.name, std::move(spec));
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_action_schema_destroy(a11_action_schema_t* schema) {
  if (schema == nullptr) {
    return;
  }
  DestroyIn<a11::actions::ActionSchema>(schema);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
}

A11_C_API a11_status_t
a11_action_registry_init(a11_action_registry_t* out_registry) {
  if (out_registry == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_registry is null"));
  }
  auto reg = std::make_shared<a11::actions::ActionRegistry>();
  InitSharedHandle<a11::actions::ActionRegistry>(out_registry, std::move(reg),
                                                 &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_registry_register_handler(
    a11_action_registry_t* registry, const a11_action_schema_t* schema,
    a11_action_handler_fn handler, void* user_ctx,
    a11_destroy_ctx_fn destroy_ctx) {
  if (registry == nullptr || schema == nullptr || handler == nullptr ||
      IsZeroed(registry)) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto holder = std::make_shared<HandlerContext>(user_ctx, destroy_ctx);
  const auto& sc = *Place<a11::actions::ActionSchema>(schema);
  auto& reg = RefSharedHandle<a11::actions::ActionRegistry>(registry);

  a11::actions::ActionHandler fn =
      [handler, holder](std::shared_ptr<a11::actions::Action> action)
      -> a11::Future<a11::Unit> {
    a11::SharedPromise<a11::Unit> promise;
    a11::Future<a11::Unit> future = promise.future();
    a11_action_t c_action{};
    InitSharedHandle<a11::actions::Action>(&c_action, std::move(action),
                                           &Counters().runtime_handles);
    a11_promise_unit_t c_promise{};
    ConstructIn<a11::SharedPromise<a11::Unit>>(&c_promise, std::move(promise));
    Counters().promises.fetch_add(1, std::memory_order_relaxed);
    handler(holder->ctx, &c_action, &c_promise);
    return future;
  };
  return WrapStatus(reg->Register(sc.name, sc, std::move(fn)));
}

A11_C_API a11_status_t a11_action_registry_unregister(
    a11_action_registry_t* registry, a11_string_view_t action_name) {
  if (registry == nullptr || IsZeroed(registry)) {
    return WrapStatus(absl::InvalidArgumentError("registry is empty"));
  }
  return WrapStatus(RefSharedHandle<a11::actions::ActionRegistry>(registry)
                        ->Unregister(ToStringView(action_name)));
}

A11_C_API bool a11_action_registry_is_registered(
    const a11_action_registry_t* registry, a11_string_view_t action_name) {
  if (registry == nullptr || IsZeroed(registry)) {
    return false;
  }
  return RefSharedHandle<a11::actions::ActionRegistry>(registry)->IsRegistered(
      ToStringView(action_name));
}

A11_C_API a11_status_t a11_action_registry_make_action(
    a11_action_registry_t* registry, a11_string_view_t action_name,
    a11_string_view_t action_id, const a11_node_map_t* node_map,
    const a11_wire_stream_t* stream, const a11_session_t* session,
    a11_action_t* out_action) {
  if (registry == nullptr || out_action == nullptr || IsZeroed(registry)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& reg = RefSharedHandle<a11::actions::ActionRegistry>(registry);
  std::shared_ptr<a11::nodes::NodeMap> nm =
      (node_map != nullptr && !IsZeroed(node_map))
          ? RefSharedHandle<a11::nodes::NodeMap>(node_map)
          : nullptr;
  std::shared_ptr<a11::net::WireStream> ws =
      (stream != nullptr && !IsZeroed(stream))
          ? RefSharedHandle<a11::net::WireStream>(stream)
          : nullptr;
  std::shared_ptr<a11::service::Session> sess =
      (session != nullptr && !IsZeroed(session))
          ? RefSharedHandle<a11::service::Session>(session)
          : nullptr;

  auto action = reg->MakeAction(std::string(ToStringView(action_name)),
                                std::string(ToStringView(action_id)),
                                std::move(nm), std::move(ws), std::move(sess));
  if (!action.ok()) {
    return WrapStatus(action.status());
  }
  InitSharedHandle<a11::actions::Action>(out_action, std::move(*action),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_action_registry_destroy(a11_action_registry_t* registry) {
  DestroySharedHandle<a11::actions::ActionRegistry>(
      registry, &Counters().runtime_handles);
}

A11_C_API a11_status_t a11_action_get_id_copy(const a11_action_t* action,
                                              char* dst, size_t cap,
                                              size_t* out_len) {
  if (action == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("action is empty"));
  }
  return CopyStringToCaller(
      RefSharedHandle<a11::actions::Action>(action)->GetId(), dst, cap,
      out_len);
}

A11_C_API a11_status_t a11_action_get_name_copy(const a11_action_t* action,
                                                char* dst, size_t cap,
                                                size_t* out_len) {
  if (action == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("action is empty"));
  }
  return CopyStringToCaller(
      RefSharedHandle<a11::actions::Action>(action)->GetSchema().name, dst, cap,
      out_len);
}

A11_C_API a11_status_t a11_action_get_input(a11_action_t* action,
                                            a11_string_view_t port_name,
                                            a11_async_node_t* out_node) {
  if (action == nullptr || out_node == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto node = RefSharedHandle<a11::actions::Action>(action)->GetInput(
      ToStringView(port_name));
  if (!node.ok()) {
    return WrapStatus(node.status());
  }
  InitSharedHandle<a11::nodes::AsyncNode>(out_node, std::move(*node),
                                          &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_get_output(a11_action_t* action,
                                             a11_string_view_t port_name,
                                             a11_async_node_t* out_node) {
  if (action == nullptr || out_node == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto node = RefSharedHandle<a11::actions::Action>(action)->GetOutput(
      ToStringView(port_name));
  if (!node.ok()) {
    return WrapStatus(node.status());
  }
  InitSharedHandle<a11::nodes::AsyncNode>(out_node, std::move(*node),
                                          &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_run(a11_action_t* action) {
  if (action == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("action is empty"));
  }
  auto res = RefSharedHandle<a11::actions::Action>(action)->Run();
  return WrapStatus(res.status());
}

A11_C_API a11_status_t a11_action_call(a11_action_t* action,
                                       a11_future_unit_t* out_future) {
  if (action == nullptr || out_future == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFuture(out_future,
             ToUnitFuture(
                 RefSharedHandle<a11::actions::Action>(action)->Call()));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_wait_for_dispatch(
    a11_action_t* action, a11_future_status_t* out_future) {
  if (action == nullptr || out_future == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFuture(out_future,
             RefSharedHandle<a11::actions::Action>(action)->WaitForDispatch());
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_wait(a11_action_t* action,
                                       a11_future_unit_t* out_future) {
  if (action == nullptr || out_future == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFuture(out_future,
             ToUnitFuture(
                 RefSharedHandle<a11::actions::Action>(action)->Wait()));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_wait_for_cleanup(
    a11_action_t* action, a11_future_unit_t* out_future) {
  if (action == nullptr || out_future == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFuture(out_future,
             RefSharedHandle<a11::actions::Action>(action)->WaitForCleanup());
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_action_cancel(a11_action_t* action) {
  if (action == nullptr || IsZeroed(action)) {
    return WrapStatus(absl::InvalidArgumentError("action is empty"));
  }
  return WrapStatus(RefSharedHandle<a11::actions::Action>(action)->Cancel());
}

A11_C_API void a11_action_destroy(a11_action_t* action) {
  DestroySharedHandle<a11::actions::Action>(action,
                                            &Counters().runtime_handles);
}

}  // extern "C"
