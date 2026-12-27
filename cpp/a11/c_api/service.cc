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

#include "a11/c_api/service.h"

#include <memory>
#include <string>
#include <utility>

#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>

#include "a11/actions/registry.h"
#include "a11/c_api/internal.h"
#include "a11/c_api/net.h"
#include "a11/data/types.h"
#include "a11/net/wire_stream.h"
#include "a11/nodes/node_map.h"
#include "a11/service/service.h"
#include "a11/service/session.h"

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroySharedHandle;
using a11::c_api::internal::InitFuture;
using a11::c_api::internal::InitFutureExact;
using a11::c_api::internal::InitSharedHandle;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToAbslTime;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::UnwrapStatus;
using a11::c_api::internal::WrapStatus;

namespace {

struct CallbackContext {
  void* ctx = nullptr;
  a11_destroy_ctx_fn destroy = nullptr;
  CallbackContext(void* c, a11_destroy_ctx_fn d) : ctx(c), destroy(d) {}
  ~CallbackContext() {
    if (destroy != nullptr) {
      destroy(ctx);
    }
  }
};

a11::service::OnSessionStreamMessage WrapSessionOnMessage(
    a11_on_session_stream_message_fn fn, void* user_ctx,
    a11_destroy_ctx_fn destroy_ctx) {
  if (fn == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return {};
  }
  auto holder = std::make_shared<CallbackContext>(user_ctx, destroy_ctx);
  return [fn, holder = std::move(holder)](
             std::optional<a11::data::WireMessage> msg,
             std::shared_ptr<a11::net::WireStream> stream,
             std::shared_ptr<a11::service::Session> session) -> a11::Task {
    a11::SharedPromise<a11::Unit> promise;
    a11::Task future = promise.future();
    a11_session_t c_sess{};
    InitSharedHandle<a11::service::Session>(&c_sess, std::move(session),
                                            &Counters().runtime_handles);
    a11_wire_stream_t c_stream{};
    InitSharedHandle<a11::net::WireStream>(&c_stream, std::move(stream),
                                           &Counters().runtime_handles);
    a11_promise_unit_t c_promise{};
    ConstructIn<a11::SharedPromise<a11::Unit>>(&c_promise, std::move(promise));
    Counters().promises.fetch_add(1, std::memory_order_relaxed);
    if (msg.has_value()) {
      a11_wire_message_t c_msg{};
      ConstructIn<a11::data::WireMessage>(&c_msg, std::move(*msg));
      Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
      fn(holder->ctx, &c_sess, &c_stream, true, &c_msg, &c_promise);
    } else {
      fn(holder->ctx, &c_sess, &c_stream, false, nullptr, &c_promise);
    }
    return future;
  };
}

a11::service::OnSessionStreamDone WrapSessionOnDone(
    a11_on_session_stream_done_fn fn, void* user_ctx,
    a11_destroy_ctx_fn destroy_ctx) {
  if (fn == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return {};
  }
  auto holder = std::make_shared<CallbackContext>(user_ctx, destroy_ctx);
  return [fn, holder = std::move(holder)](
             std::shared_ptr<a11::net::WireStream> stream,
             std::shared_ptr<a11::service::Session> session) -> a11::Task {
    a11::SharedPromise<a11::Unit> promise;
    a11::Task future = promise.future();
    a11_session_t c_sess{};
    InitSharedHandle<a11::service::Session>(&c_sess, std::move(session),
                                            &Counters().runtime_handles);
    a11_wire_stream_t c_stream{};
    InitSharedHandle<a11::net::WireStream>(&c_stream, std::move(stream),
                                           &Counters().runtime_handles);
    a11_promise_unit_t c_promise{};
    ConstructIn<a11::SharedPromise<a11::Unit>>(&c_promise, std::move(promise));
    Counters().promises.fetch_add(1, std::memory_order_relaxed);
    fn(holder->ctx, &c_sess, &c_stream, &c_promise);
    return future;
  };
}

}  // namespace

extern "C" {

/* --- a11::service::Session ----------------------------------------------- */

A11_C_API a11_status_t a11_session_init(const a11_node_map_t* node_map,
                                        const a11_action_registry_t* registry,
                                        const a11_kv_bytes_t* headers,
                                        size_t header_count,
                                        a11_session_t* out_session) {
  return a11_session_init_with_callbacks(
      node_map, registry, headers, header_count, nullptr, nullptr, nullptr,
      nullptr, nullptr, nullptr, out_session);
}

A11_C_API a11_status_t a11_session_init_with_callbacks(
    const a11_node_map_t* node_map, const a11_action_registry_t* registry,
    const a11_kv_bytes_t* headers, size_t header_count,
    a11_on_session_stream_message_fn on_message, void* on_message_ctx,
    a11_destroy_ctx_fn on_message_destroy,
    a11_on_session_stream_done_fn on_done, void* on_done_ctx,
    a11_destroy_ctx_fn on_done_destroy, a11_session_t* out_session) {
  if (out_session == nullptr) {
    if (on_message_destroy != nullptr) {
      on_message_destroy(on_message_ctx);
    }
    if (on_done_destroy != nullptr) {
      on_done_destroy(on_done_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("out_session is null"));
  }
  std::shared_ptr<a11::nodes::NodeMap> nm =
      (node_map != nullptr && !IsZeroed(node_map))
          ? RefSharedHandle<a11::nodes::NodeMap>(node_map)
          : nullptr;
  std::shared_ptr<a11::actions::ActionRegistry> reg =
      (registry != nullptr && !IsZeroed(registry))
          ? RefSharedHandle<a11::actions::ActionRegistry>(registry)
          : nullptr;
  a11::data::ByteMap hdr_map;
  for (size_t i = 0; i < header_count; ++i) {
    std::string val;
    if (headers[i].value.size > 0 && headers[i].value.data != nullptr) {
      val.assign(reinterpret_cast<const char*>(headers[i].value.data),
                 headers[i].value.size);
    }
    hdr_map.emplace(std::string(ToStringView(headers[i].key)), std::move(val));
  }
  auto session = a11::service::Session::CreateShared(
      "", WrapSessionOnMessage(on_message, on_message_ctx, on_message_destroy),
      WrapSessionOnDone(on_done, on_done_ctx, on_done_destroy),
      std::move(hdr_map), a11::service::SessionOptions{}, std::move(nm),
      std::move(reg));
  if (!session.ok()) {
    return WrapStatus(session.status());
  }
  InitSharedHandle<a11::service::Session>(out_session, std::move(*session),
                                          &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_session_dispatch_wire_message(
    a11_session_t* session, const a11_wire_message_t* message,
    const a11_wire_stream_t* stream, a11_future_unit_t* out_future) {
  if (session == nullptr || message == nullptr || out_future == nullptr ||
      IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sess = RefSharedHandle<a11::service::Session>(session);
  std::shared_ptr<a11::net::WireStream> ws =
      (stream != nullptr && !IsZeroed(stream))
          ? RefSharedHandle<a11::net::WireStream>(stream)
          : nullptr;
  InitFuture(out_future, sess->DispatchWireMessage(
                             *Place<a11::data::WireMessage>(message),
                             std::move(ws)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_session_get_id_copy(const a11_session_t* session,
                                               char* dst, size_t cap,
                                               size_t* out_len) {
  if (session == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("session is empty"));
  }
  return CopyStringToCaller(
      RefSharedHandle<a11::service::Session>(session)->GetId(), dst, cap,
      out_len);
}

A11_C_API a11_status_t a11_session_set_deadline(a11_session_t* session,
                                                a11_time_t deadline) {
  if (session == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("session is empty"));
  }
  return WrapStatus(
      RefSharedHandle<a11::service::Session>(session)->SetDeadline(
          ToAbslTime(deadline)));
}

A11_C_API a11_status_t a11_session_add_stream(a11_session_t* session,
                                              const a11_wire_stream_t* stream,
                                              bool accept_mode,
                                              a11_future_unit_t* out_future) {
  if (session == nullptr || stream == nullptr || out_future == nullptr ||
      IsZeroed(session) || IsZeroed(stream)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sess = RefSharedHandle<a11::service::Session>(session);
  const auto& ws = RefSharedHandle<a11::net::WireStream>(stream);
  const auto mode = accept_mode ? a11::service::StreamMode::kAccept
                                : a11::service::StreamMode::kStart;
  auto fut_or = sess->AddStream(ws, mode);
  if (!fut_or.ok()) {
    return WrapStatus(fut_or.status());
  }
  InitFuture(out_future, std::move(*fut_or));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_session_half_close(a11_session_t* session) {
  if (session == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("session is empty"));
  }
  return WrapStatus(
      RefSharedHandle<a11::service::Session>(session)->HalfClose());
}

A11_C_API a11_status_t a11_session_done(a11_session_t* session,
                                        a11_future_unit_t* out_future) {
  if (session == nullptr || out_future == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFuture(out_future,
             RefSharedHandle<a11::service::Session>(session)->Done());
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_session_abort(a11_session_t* session,
                                         a11_status_t status) {
  if (session == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("session is empty"));
  }
  return WrapStatus(RefSharedHandle<a11::service::Session>(session)->Abort(
      UnwrapStatus(status)));
}

A11_C_API void a11_session_destroy(a11_session_t* session) {
  DestroySharedHandle<a11::service::Session>(session,
                                             &Counters().runtime_handles);
}

/* --- a11::service::SessionWithRecv --------------------------------------- */

A11_C_API a11_status_t a11_session_with_recv_init(
    const a11_node_map_t* node_map, const a11_action_registry_t* registry,
    a11_session_with_recv_t* out_session) {
  if (out_session == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_session is null"));
  }
  std::shared_ptr<a11::nodes::NodeMap> nm =
      (node_map != nullptr && !IsZeroed(node_map))
          ? RefSharedHandle<a11::nodes::NodeMap>(node_map)
          : nullptr;
  std::shared_ptr<a11::actions::ActionRegistry> reg =
      (registry != nullptr && !IsZeroed(registry))
          ? RefSharedHandle<a11::actions::ActionRegistry>(registry)
          : nullptr;
  auto session = a11::service::SessionWithRecv::CreateShared(
      "", {}, a11::service::SessionOptions{}, std::move(nm), std::move(reg));
  if (!session.ok()) {
    return WrapStatus(session.status());
  }
  InitSharedHandle<a11::service::SessionWithRecv>(
      out_session, std::move(*session), &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_session_with_recv_add_stream(
    a11_session_with_recv_t* session, const a11_wire_stream_t* stream,
    bool accept_mode, a11_future_unit_t* out_future) {
  if (session == nullptr || stream == nullptr || out_future == nullptr ||
      IsZeroed(session) || IsZeroed(stream)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sess = RefSharedHandle<a11::service::SessionWithRecv>(session);
  const auto& ws = RefSharedHandle<a11::net::WireStream>(stream);
  const auto mode = accept_mode ? a11::service::StreamMode::kAccept
                                : a11::service::StreamMode::kStart;
  auto fut_or = sess->AddStream(ws, mode);
  if (!fut_or.ok()) {
    return WrapStatus(fut_or.status());
  }
  InitFuture(out_future, std::move(*fut_or));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_session_with_recv_send(
    a11_session_with_recv_t* session, const a11_wire_message_t* message) {
  if (session == nullptr || message == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  return WrapStatus(RefSharedHandle<a11::service::SessionWithRecv>(session)
                        ->Send(*Place<a11::data::WireMessage>(message)));
}

A11_C_API a11_status_t a11_session_with_recv_recv(
    a11_session_with_recv_t* session,
    a11_future_optional_wire_message_t* out_future) {
  if (session == nullptr || out_future == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFutureExact<std::optional<a11::data::WireMessage>>(
      out_future,
      RefSharedHandle<a11::service::SessionWithRecv>(session)->Receive());
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t
a11_session_with_recv_half_close(a11_session_with_recv_t* session) {
  if (session == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("session is empty"));
  }
  return WrapStatus(
      RefSharedHandle<a11::service::SessionWithRecv>(session)->HalfClose());
}

A11_C_API a11_status_t a11_session_with_recv_done(
    a11_session_with_recv_t* session, a11_future_unit_t* out_future) {
  if (session == nullptr || out_future == nullptr || IsZeroed(session)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFuture(out_future,
             RefSharedHandle<a11::service::SessionWithRecv>(session)->Done());
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_session_with_recv_destroy(a11_session_with_recv_t* session) {
  DestroySharedHandle<a11::service::SessionWithRecv>(
      session, &Counters().runtime_handles);
}

/* --- a11::service::Service ----------------------------------------------- */

A11_C_API a11_status_t a11_service_init(const a11_action_registry_t* registry,
                                        const a11_node_map_t* shared_node_map,
                                        bool auto_half_close_on_peer_close,
                                        a11_service_t* out_service) {
  return a11_service_init_with_callbacks(
      registry, shared_node_map, auto_half_close_on_peer_close, nullptr,
      nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
      out_service);
}

A11_C_API a11_status_t a11_service_init_with_callbacks(
    const a11_action_registry_t* registry,
    const a11_node_map_t* shared_node_map, bool auto_half_close_on_peer_close,
    a11_on_service_connection_fn on_connection, void* on_connection_ctx,
    a11_destroy_ctx_fn on_connection_destroy,
    a11_on_session_stream_message_fn on_message, void* on_message_ctx,
    a11_destroy_ctx_fn on_message_destroy,
    a11_on_session_stream_done_fn on_done, void* on_done_ctx,
    a11_destroy_ctx_fn on_done_destroy, a11_service_t* out_service) {
  if (registry == nullptr || out_service == nullptr || IsZeroed(registry)) {
    if (on_connection_destroy != nullptr) {
      on_connection_destroy(on_connection_ctx);
    }
    if (on_message_destroy != nullptr) {
      on_message_destroy(on_message_ctx);
    }
    if (on_done_destroy != nullptr) {
      on_done_destroy(on_done_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto reg = RefSharedHandle<a11::actions::ActionRegistry>(registry);
  std::shared_ptr<a11::nodes::NodeMap> nm =
      (shared_node_map != nullptr && !IsZeroed(shared_node_map))
          ? RefSharedHandle<a11::nodes::NodeMap>(shared_node_map)
          : nullptr;
  a11::service::ServiceOptions opts;
  if (on_message != nullptr) {
    opts.on_stream_message =
        WrapSessionOnMessage(on_message, on_message_ctx, on_message_destroy);
  } else {
    if (on_message_destroy != nullptr) {
      on_message_destroy(on_message_ctx);
    }
    if (auto_half_close_on_peer_close) {
      opts.on_stream_message =
          [](std::optional<a11::data::WireMessage> msg,
             std::shared_ptr<a11::net::WireStream> stream,
             std::shared_ptr<a11::service::Session> session) -> a11::Task {
        if (!msg.has_value()) {
          if (session != nullptr) {
            (void)session->HalfClose();
          }
          return a11::CompletedFuture<a11::Unit>(a11::Unit{});
        }
        return session->DispatchWireMessage(std::move(*msg), std::move(stream));
      };
    }
  }
  if (on_done != nullptr) {
    opts.on_stream_done =
        WrapSessionOnDone(on_done, on_done_ctx, on_done_destroy);
  } else if (on_done_destroy != nullptr) {
    on_done_destroy(on_done_ctx);
  }
  a11::service::OnServiceConnection on_conn;
  if (on_connection != nullptr) {
    auto conn_holder = std::make_shared<CallbackContext>(
        on_connection_ctx, on_connection_destroy);
    on_conn = [nm, on_connection, conn_holder = std::move(conn_holder)](
                  std::shared_ptr<a11::service::Session> session,
                  std::shared_ptr<a11::net::WireStream> stream) -> a11::Task {
      if (nm != nullptr) {
        absl::Status st = session->SetNodeMap(nm);
        if (!st.ok()) {
          return a11::CompletedFuture<a11::Unit>(std::move(st));
        }
      }
      a11::SharedPromise<a11::Unit> promise;
      a11::Task future = promise.future();
      a11_session_t c_sess{};
      InitSharedHandle<a11::service::Session>(&c_sess, std::move(session),
                                              &Counters().runtime_handles);
      a11_wire_stream_t c_stream{};
      InitSharedHandle<a11::net::WireStream>(&c_stream, std::move(stream),
                                             &Counters().runtime_handles);
      a11_promise_unit_t c_promise{};
      ConstructIn<a11::SharedPromise<a11::Unit>>(&c_promise,
                                                 std::move(promise));
      Counters().promises.fetch_add(1, std::memory_order_relaxed);
      on_connection(conn_holder->ctx, &c_sess, &c_stream, &c_promise);
      return future;
    };
  } else {
    if (on_connection_destroy != nullptr) {
      on_connection_destroy(on_connection_ctx);
    }
    if (nm != nullptr) {
      on_conn = [nm](std::shared_ptr<a11::service::Session> session,
                     std::shared_ptr<a11::net::WireStream>) -> a11::Task {
        absl::Status st = session->SetNodeMap(nm);
        if (!st.ok()) {
          return a11::CompletedFuture<a11::Unit>(std::move(st));
        }
        return a11::CompletedFuture<a11::Unit>(a11::Unit{});
      };
    }
  }
  auto svc = a11::service::Service::CreateShared(
      std::move(reg), std::move(on_conn), std::move(opts));
  if (!svc.ok()) {
    return WrapStatus(svc.status());
  }
  InitSharedHandle<a11::service::Service>(out_service, std::move(*svc),
                                          &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_service_serve(a11_service_t* service,
                                         const a11_wire_stream_t* stream,
                                         bool accept_mode,
                                         a11_future_unit_t* out_future) {
  if (service == nullptr || stream == nullptr || out_future == nullptr ||
      IsZeroed(service) || IsZeroed(stream)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& svc = RefSharedHandle<a11::service::Service>(service);
  const auto& ws = RefSharedHandle<a11::net::WireStream>(stream);
  const auto mode = accept_mode ? a11::service::StreamMode::kAccept
                                : a11::service::StreamMode::kStart;
  InitFuture(out_future, svc->Serve(ws, mode));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_service_describe_copy(const a11_service_t* service,
                                                 a11_string_view_t action_name,
                                                 a11_string_view_t query,
                                                 char* dst, size_t cap,
                                                 size_t* out_len) {
  if (service == nullptr || IsZeroed(service)) {
    return WrapStatus(absl::InvalidArgumentError("service is empty"));
  }
  auto desc = RefSharedHandle<a11::service::Service>(service)->Describe(
      ToStringView(action_name), ToStringView(query));
  if (!desc.ok()) {
    return WrapStatus(desc.status());
  }
  return CopyStringToCaller(*desc, dst, cap, out_len);
}

A11_C_API size_t a11_service_session_count(const a11_service_t* service) {
  if (service == nullptr || IsZeroed(service)) {
    return 0;
  }
  return RefSharedHandle<a11::service::Service>(service)->SessionCount();
}

A11_C_API a11_status_t a11_service_stop_accepting(a11_service_t* service) {
  if (service == nullptr || IsZeroed(service)) {
    return WrapStatus(absl::InvalidArgumentError("service is empty"));
  }
  return WrapStatus(
      RefSharedHandle<a11::service::Service>(service)->StopAccepting());
}

A11_C_API a11_status_t a11_service_abort(a11_service_t* service,
                                         a11_status_t status) {
  if (service == nullptr || IsZeroed(service)) {
    return WrapStatus(absl::InvalidArgumentError("service is empty"));
  }
  return WrapStatus(RefSharedHandle<a11::service::Service>(service)->Abort(
      UnwrapStatus(status)));
}

A11_C_API void a11_service_destroy(a11_service_t* service) {
  DestroySharedHandle<a11::service::Service>(service,
                                             &Counters().runtime_handles);
}

}  // extern "C"
