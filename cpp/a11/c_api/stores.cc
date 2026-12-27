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

#include "a11/c_api/stores.h"

#include <memory>
#include <string>
#include <utility>

#include <absl/status/status.h>

#include "a11/c_api/internal.h"

#if defined(A11_C_API_HAS_SQLITE)
#include "a11/stores/sqlite_chunk_store.h"
#endif

#if defined(A11_C_API_HAS_REDIS)
#include "redis/client.h"
#endif

using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroySharedHandle;
using a11::c_api::internal::InitSharedHandle;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::WrapStatus;

extern "C" {

A11_C_API a11_status_t a11_sqlite_chunk_store_factory_init(
    a11_string_view_t db_path, a11_sqlite_chunk_store_factory_t* out_factory) {
  if (out_factory == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_factory is null"));
  }
#if defined(A11_C_API_HAS_SQLITE)
  auto factory_or = a11::stores::SQLiteChunkStoreFactory::CreateShared(
      std::string(ToStringView(db_path)));
  if (!factory_or.ok()) {
    return WrapStatus(factory_or.status());
  }
  InitSharedHandle<a11::stores::SQLiteChunkStoreFactory>(
      out_factory, std::move(*factory_or), &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)db_path;
  return WrapStatus(absl::UnimplementedError("SQLite is not enabled"));
#endif
}

A11_C_API void a11_sqlite_chunk_store_factory_destroy(
    a11_sqlite_chunk_store_factory_t* factory) {
#if defined(A11_C_API_HAS_SQLITE)
  DestroySharedHandle<a11::stores::SQLiteChunkStoreFactory>(
      factory, &Counters().runtime_handles);
#else
  (void)factory;
#endif
}

A11_C_API a11_status_t a11_redis_client_connect_url(
    a11_string_view_t url, a11_redis_client_t* out_client) {
  if (out_client == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_client is null"));
  }
#if defined(A11_C_API_HAS_REDIS)
  auto opts = a11::redis::ClientOptions::FromUrl(ToStringView(url));
  if (!opts.ok()) {
    return WrapStatus(opts.status());
  }
  auto client = a11::redis::Client::CreateShared(*opts);
  if (!client.ok()) {
    return WrapStatus(client.status());
  }
  InitSharedHandle<a11::redis::Client>(out_client, std::move(*client),
                                       &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)url;
  return WrapStatus(absl::UnimplementedError("Redis is not enabled"));
#endif
}

A11_C_API a11_status_t a11_redis_client_close(a11_redis_client_t* client) {
#if defined(A11_C_API_HAS_REDIS)
  if (client == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("client is null"));
  }
  auto& sp = RefSharedHandle<a11::redis::Client>(client);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("client is empty"));
  }
  return WrapStatus(sp->Close());
#else
  (void)client;
  return WrapStatus(absl::UnimplementedError("Redis is not enabled"));
#endif
}

A11_C_API void a11_redis_client_destroy(a11_redis_client_t* client) {
#if defined(A11_C_API_HAS_REDIS)
  DestroySharedHandle<a11::redis::Client>(client, &Counters().runtime_handles);
#else
  (void)client;
#endif
}

}  // extern "C"
