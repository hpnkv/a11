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

#include "redis/client.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/cord.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <hiredis/async.h>
#include <hiredis/hiredis.h>
#include <hiredis/read.h>
#include <hiredis/sds.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <uv.h>
#include <uvw/loop.h>
#if __has_include(<hiredis/adapters/libuv.h>)
#include <hiredis/adapters/libuv.h>
#else
#include <adapters/libuv.h>
#endif

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/internal/environment.h"
#include "a11/percent.h"
#include "a11/uv/loop.h"
#include "redis/command.h"
#include "redis/key.h"
#include "redis/outcome.h"
#include "redis/reply.h"
#include "redis/script.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::redis {
namespace {

constexpr size_t kMaximumReplyDepth = 64;
constexpr size_t kMaximumReplyElements = 1000000;

struct ReplyParseBudget {
  size_t elements = 0;
  size_t bytes = 0;
  size_t max_bytes = 64 * 1024 * 1024;
};

absl::StatusOr<Reply> ParseReplyInternal(const redisReply* reply, size_t depth,
                                         ReplyParseBudget* budget) {
  if (reply == nullptr) {
    return absl::UnavailableError("Redis returned a null reply");
  }
  if (depth > kMaximumReplyDepth) {
    return absl::ResourceExhaustedError("Redis reply nesting is too deep");
  }
  if (++budget->elements > kMaximumReplyElements) {
    return absl::ResourceExhaustedError("Redis reply has too many elements");
  }

  const auto bytes = [reply, budget]() -> absl::StatusOr<std::string> {
    if (reply->str == nullptr && reply->len != 0) {
      return absl::DataLossError(
          "Redis returned a null string pointer with a nonzero length");
    }
    if (reply->len > budget->max_bytes ||
        budget->bytes > budget->max_bytes - reply->len) {
      return absl::ResourceExhaustedError(
          "Redis reply exceeded max_reply_bytes limit");
    }
    budget->bytes += reply->len;
    return std::string(reply->str == nullptr ? "" : reply->str, reply->len);
  };

  const auto aggregate = [reply, depth,
                          budget](ReplyType type) -> absl::StatusOr<Reply> {
    if (reply->elements > kMaximumReplyElements) {
      return absl::ResourceExhaustedError("Redis reply has too many elements");
    }
    std::vector<Reply> values;
    values.reserve(reply->elements);
    for (size_t index = 0; index < reply->elements; ++index) {
      ABSL_ASSIGN_OR_RETURN(
          Reply child, ParseReplyInternal(reply->element[index], depth + 1, budget));
      values.push_back(std::move(child));
    }
    if (type == ReplyType::kMap) {
      if (values.size() % 2 != 0) {
        return absl::DataLossError("Redis map reply has an odd element count");
      }
      return Reply::Map(std::move(values));
    }
    if (type == ReplyType::kSet) {
      return Reply::Set(std::move(values));
    }
    return Reply::Array(std::move(values));
  };

  switch (reply->type) {
    case REDIS_REPLY_NIL:
      return Reply::Null();
    case REDIS_REPLY_STRING:
    case REDIS_REPLY_STATUS: {
      ABSL_ASSIGN_OR_RETURN(std::string value, bytes());
      return Reply::String(std::move(value));
    }
    case REDIS_REPLY_ERROR: {
      ABSL_ASSIGN_OR_RETURN(std::string value, bytes());
      if (depth == 0) {
        return MapRedisErrorStatus(std::move(value));
      }
      return Reply::Error(std::move(value));
    }
    case REDIS_REPLY_INTEGER:
      return Reply::Integer(static_cast<std::int64_t>(reply->integer));
    case REDIS_REPLY_ARRAY:
      return aggregate(ReplyType::kArray);
#ifdef REDIS_REPLY_DOUBLE
    case REDIS_REPLY_DOUBLE:
      return Reply::Double(reply->dval);
#endif
#ifdef REDIS_REPLY_BOOL
    case REDIS_REPLY_BOOL:
      return Reply::Boolean(reply->integer != 0);
#endif
#ifdef REDIS_REPLY_MAP
    case REDIS_REPLY_MAP:
      return aggregate(ReplyType::kMap);
#endif
#ifdef REDIS_REPLY_SET
    case REDIS_REPLY_SET:
      return aggregate(ReplyType::kSet);
#endif
#ifdef REDIS_REPLY_ATTR
    case REDIS_REPLY_ATTR:
      return aggregate(ReplyType::kMap);
#endif
#ifdef REDIS_REPLY_PUSH
    case REDIS_REPLY_PUSH:
      return aggregate(ReplyType::kArray);
#endif
#ifdef REDIS_REPLY_BIGNUM
    case REDIS_REPLY_BIGNUM:
    case REDIS_REPLY_VERB: {
      ABSL_ASSIGN_OR_RETURN(std::string value, bytes());
      return Reply::String(std::move(value));
    }
#endif
    default:
      return absl::UnimplementedError(
          absl::StrCat("Unsupported hiredis reply type ", reply->type));
  }
}

absl::StatusOr<Reply> ParseReply(const redisReply* reply, size_t max_bytes) {
  if (reply == nullptr) {
    return absl::UnavailableError("Redis returned a null reply");
  }
  switch (reply->type) {
    case REDIS_REPLY_STRING:
    case REDIS_REPLY_STATUS:
      if (reply->str == nullptr && reply->len != 0) {
        return absl::DataLossError(
            "Redis returned a null string pointer with a nonzero length");
      }
      if (reply->len > max_bytes) {
        return absl::ResourceExhaustedError(
            "Redis reply exceeded max_reply_bytes limit");
      }
      return Reply::String(
          std::string(reply->str == nullptr ? "" : reply->str, reply->len));
    case REDIS_REPLY_INTEGER:
      return Reply::Integer(static_cast<std::int64_t>(reply->integer));
    case REDIS_REPLY_NIL:
      return Reply::Null();
    default:
      break;
  }
  ReplyParseBudget budget;
  budget.max_bytes = max_bytes;
  return ParseReplyInternal(reply, 0, &budget);
}

absl::StatusOr<int> ParseInteger(std::string_view value, std::string_view name,
                                 int minimum, int maximum) {
  if (value.empty()) {
    return absl::InvalidArgumentError(absl::StrCat(name, " is empty"));
  }
  int result = 0;
  const char* first = value.data();
  const char* last = first + value.size();
  const auto parsed = std::from_chars(first, last, result);
  if (parsed.ec != std::errc{} || parsed.ptr != last || result < minimum ||
      result > maximum) {
    return absl::InvalidArgumentError(
        absl::StrCat(name, " is not a valid integer"));
  }
  return result;
}

absl::StatusOr<bool> ParseEnvBool(std::string_view value,
                                  std::string_view name) {
  const std::string lower = absl::AsciiStrToLower(value);
  if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
    return true;
  }
  if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
    return false;
  }
  return absl::InvalidArgumentError(
      absl::StrCat(name, " must be a boolean (true/false/1/0/yes/no/on/off)"));
}

absl::StatusOr<std::string> PercentDecode(std::string_view value) {
  return percent::DecodeStrict(value, "Redis URL");
}

using ::a11::internal::EnvironmentValue;

class RedisIoLoop {
 public:
  static RedisIoLoop& Instance() {
    static absl::NoDestructor<RedisIoLoop> loop;
    return *loop;
  }

  [[nodiscard]] bool IsLoopThread() const {
    return a11::uv::UvExecutor::Instance().IsLoopThread();
  }

  absl::Status Post(std::function<void()> work,
                    const void* order_key = nullptr) {
    if (!work) {
      return absl::InvalidArgumentError("Redis I/O work must be callable");
    }
    return a11::uv::UvExecutor::Instance().Post(std::move(work), order_key);
  }

  [[nodiscard]] uv_loop_t* loop() const {
    return a11::uv::UvExecutor::Instance().loop()->raw();
  }
};

template <typename T>
struct PendingResult {
  std::atomic<bool> completed{false};
  a11::Promise<T> promise;

  [[nodiscard]] bool TryComplete() noexcept {
    return !completed.exchange(true, std::memory_order_acq_rel);
  }

  void Complete(absl::StatusOr<T> result) {
    if (TryComplete()) {
      promise.SetResult(std::move(result)).IgnoreError();
    }
  }

  void Fail(absl::Status status) {
    if (!status.ok() && TryComplete()) {
      promise.SetStatus(std::move(status)).IgnoreError();
    }
  }
};

bool IsNoScriptError(const absl::Status& status) {
  if (!absl::IsNotFound(status)) {
    return false;
  }
  const std::optional<std::string> text = GetRedisErrorText(status);
  return text.has_value() && absl::StartsWithIgnoreCase(*text, "NOSCRIPT");
}

bool IsPermanentFailure(const absl::Status& status) {
  return absl::IsUnauthenticated(status) || absl::IsPermissionDenied(status) ||
         absl::IsInvalidArgument(status);
}

struct RedirectInfo {
  bool is_ask = false;
  std::uint16_t slot = 0;
  std::string host;
  int port = 0;
};

std::optional<RedirectInfo> ParseRedirectError(const absl::Status& status) {
  const std::optional<std::string> text = GetRedisErrorText(status);
  if (!text.has_value()) {
    return std::nullopt;
  }
  const bool moved = absl::StartsWith(*text, "MOVED ");
  const bool ask = !moved && absl::StartsWith(*text, "ASK ");
  if (!moved && !ask) {
    return std::nullopt;
  }
  std::vector<std::string_view> tokens = absl::StrSplit(*text, ' ');
  if (tokens.size() < 3) {
    return std::nullopt;
  }
  int slot_i = 0;
  if (!ParseInteger(tokens[1], "slot", 0, kClusterSlotCount - 1).ok()) {
    return std::nullopt;
  }
  slot_i = *ParseInteger(tokens[1], "slot", 0, kClusterSlotCount - 1);
  std::string_view addr = tokens[2];
  std::string_view host;
  std::string_view port_sv;
  if (absl::StartsWith(addr, "[")) {
    const size_t close = addr.find(']');
    if (close == std::string_view::npos || close + 2 > addr.size() ||
        addr[close + 1] != ':') {
      return std::nullopt;
    }
    host = addr.substr(1, close - 1);
    port_sv = addr.substr(close + 2);
  } else {
    const size_t colon = addr.rfind(':');
    if (colon == std::string_view::npos) {
      return std::nullopt;
    }
    host = addr.substr(0, colon);
    port_sv = addr.substr(colon + 1);
  }
  auto port_or = ParseInteger(port_sv, "port", 1, 65535);
  if (!port_or.ok() || host.empty()) {
    return std::nullopt;
  }
  return RedirectInfo{
      .is_ask = ask,
      .slot = static_cast<std::uint16_t>(slot_i),
      .host = std::string(host),
      .port = *port_or,
  };
}

bool IsIpLiteral(const std::string& host) noexcept {
  struct in_addr v4{};
  struct in6_addr v6{};
  return inet_pton(AF_INET, host.c_str(), &v4) == 1 ||
         inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

std::string LastOpenSslError(const char* fallback) {
  const unsigned long err = ERR_get_error();
  if (err != 0) {
    char buf[256];
    ERR_error_string_n(err, buf, sizeof(buf));
    return std::string(buf);
  }
  return fallback;
}

// ---- Shared TLS Context (constructed OFF the libuv thread!) ----

struct SharedSslContext {
  SSL_CTX* ctx = nullptr;

  SharedSslContext() = default;
  ~SharedSslContext() {
    if (ctx != nullptr) {
      SSL_CTX_free(ctx);
      ctx = nullptr;
    }
  }
  SharedSslContext(const SharedSslContext&) = delete;
  SharedSslContext& operator=(const SharedSslContext&) = delete;
};

absl::StatusOr<std::shared_ptr<SharedSslContext>> CreateSharedSslContext(
    const ClientOptions& options) {
  if (!options.tls) {
    return std::shared_ptr<SharedSslContext>{};
  }
  ERR_clear_error();
  auto holder = std::make_shared<SharedSslContext>();
  holder->ctx = SSL_CTX_new(TLS_client_method());
  if (holder->ctx == nullptr) {
    return absl::InternalError(
        absl::StrCat("SSL_CTX_new failed for Redis TLS: ",
                     LastOpenSslError("unknown error")));
  }
  if (SSL_CTX_set_min_proto_version(holder->ctx, TLS1_2_VERSION) != 1) {
    return absl::InternalError("Failed to set Redis TLS minimum version 1.2");
  }
  SSL_CTX_set_options(holder->ctx,
                      SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
  (void)SSL_CTX_set_ciphersuites(
      holder->ctx,
      "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384:"
      "TLS_CHACHA20_POLY1305_SHA256");
  (void)SSL_CTX_set_cipher_list(
      holder->ctx,
      "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
      "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
      "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305");
  SSL_CTX_set_read_ahead(holder->ctx, 1);
  SSL_CTX_set_mode(holder->ctx, SSL_MODE_RELEASE_BUFFERS |
                                    SSL_MODE_ENABLE_PARTIAL_WRITE |
                                    SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  SSL_CTX_set_session_cache_mode(holder->ctx, SSL_SESS_CACHE_CLIENT);

  if (!options.tls_ca_file.empty() || !options.tls_ca_path.empty()) {
    const char* ca_file =
        options.tls_ca_file.empty() ? nullptr : options.tls_ca_file.c_str();
    const char* ca_path =
        options.tls_ca_path.empty() ? nullptr : options.tls_ca_path.c_str();
    ERR_clear_error();
    if (SSL_CTX_load_verify_locations(holder->ctx, ca_file, ca_path) != 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Failed to load Redis TLS CA trust store: ",
                       LastOpenSslError("invalid CA file/path")));
    }
  } else {
    (void)SSL_CTX_set_default_verify_paths(holder->ctx);
    for (const char* ca_file :
         {"/etc/ssl/certs/ca-certificates.crt",
          "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"}) {
      ERR_clear_error();
      if (SSL_CTX_load_verify_locations(holder->ctx, ca_file, nullptr) == 1) {
        break;
      }
    }
    ERR_clear_error();
  }

  if (!options.tls_client_cert_file.empty() ||
      !options.tls_client_key_file.empty()) {
    if (options.tls_client_cert_file.empty() ||
        options.tls_client_key_file.empty()) {
      return absl::InvalidArgumentError(
          "Both tls_client_cert_file and tls_client_key_file must be set for "
          "Redis mTLS");
    }
    ERR_clear_error();
    if (SSL_CTX_use_certificate_chain_file(
            holder->ctx, options.tls_client_cert_file.c_str()) != 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Failed to load Redis TLS client certificate: ",
                       LastOpenSslError("invalid cert")));
    }
    ERR_clear_error();
    if (SSL_CTX_use_PrivateKey_file(holder->ctx,
                                    options.tls_client_key_file.c_str(),
                                    SSL_FILETYPE_PEM) != 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Failed to load Redis TLS client private key: ",
                       LastOpenSslError("invalid key")));
    }
    ERR_clear_error();
    if (SSL_CTX_check_private_key(holder->ctx) != 1) {
      return absl::InvalidArgumentError(
          "Redis TLS client certificate and private key do not match");
    }
  }

  SSL_CTX_set_verify(
      holder->ctx, options.tls_verify_peer ? SSL_VERIFY_PEER : SSL_VERIFY_NONE,
      nullptr);
  return holder;
}

struct OpenSslPriv {
  std::shared_ptr<SharedSslContext> shared_ctx;
  SSL* ssl = nullptr;
  const redisContextFuncs* base_funcs = nullptr;
  bool handshake_done = false;
  bool want_read = false;
  bool want_write = false;
  bool verify_failed = false;
  bool* alive_flag = nullptr;
};

void OpenSslFreePriv(void* ptr) {
  auto* priv = static_cast<OpenSslPriv*>(ptr);
  if (priv == nullptr) {
    return;
  }
  if (priv->alive_flag != nullptr) {
    *priv->alive_flag = false;
  }
  if (priv->ssl != nullptr) {
    SSL_free(priv->ssl);
  }
  delete priv;
}

void OpenSslClose(redisContext* c) {
  auto* priv = static_cast<OpenSslPriv*>(c->privctx);
  if (priv != nullptr && priv->ssl != nullptr) {
    ERR_clear_error();
    SSL_shutdown(priv->ssl);
  }
  if (priv != nullptr && priv->base_funcs != nullptr &&
      priv->base_funcs->close != nullptr) {
    priv->base_funcs->close(c);
  }
}

void OpenSslSetError(redisContext* c, int type, const char* fallback) {
  c->err = type;
  const std::string err = LastOpenSslError(fallback);
  std::snprintf(c->errstr, sizeof(c->errstr), "%s", err.c_str());
}

bool OpenSslAdvanceHandshake(redisAsyncContext* ac) {
  redisContext* c = &ac->c;
  auto* priv = static_cast<OpenSslPriv*>(c->privctx);
  if (priv == nullptr || priv->ssl == nullptr) {
    return false;
  }
  if (priv->handshake_done) {
    return true;
  }
  ERR_clear_error();
  const int rc = SSL_connect(priv->ssl);
  if (rc == 1) {
    priv->handshake_done = true;
    priv->want_read = false;
    priv->want_write = false;
    if (sdslen(c->obuf) > 0 && ac->ev.addWrite != nullptr) {
      ac->ev.addWrite(ac->ev.data);
    }
    return true;
  }
  const int err = SSL_get_error(priv->ssl, rc);
  if (err == SSL_ERROR_WANT_READ) {
    priv->want_read = true;
    priv->want_write = false;
    if (ac->ev.addRead != nullptr) ac->ev.addRead(ac->ev.data);
    if (ac->ev.delWrite != nullptr) ac->ev.delWrite(ac->ev.data);
    return false;
  }
  if (err == SSL_ERROR_WANT_WRITE) {
    priv->want_read = false;
    priv->want_write = true;
    if (ac->ev.addWrite != nullptr) ac->ev.addWrite(ac->ev.data);
    return false;
  }
  const long vr = SSL_get_verify_result(priv->ssl);
  if (vr != X509_V_OK) {
    priv->verify_failed = true;
    c->err = REDIS_ERR_IO;
    std::snprintf(c->errstr, sizeof(c->errstr),
                  "Redis TLS certificate verification failed: %s",
                  X509_verify_cert_error_string(vr));
  } else {
    OpenSslSetError(c, REDIS_ERR_IO, "Redis TLS handshake failed");
  }
  ac->err = c->err;
  ac->errstr = c->errstr;
  redisAsyncFree(ac);
  return false;
}

ssize_t OpenSslRead(redisContext* c, char* buf, size_t bufcap) {
  auto* priv = static_cast<OpenSslPriv*>(c->privctx);
  if (priv == nullptr || priv->ssl == nullptr) {
    return -1;
  }
  const int clamped = static_cast<int>(
      std::min<size_t>(bufcap, static_cast<size_t>(std::numeric_limits<int>::max())));
  ERR_clear_error();
  const int rc = SSL_read(priv->ssl, buf, clamped);
  if (rc > 0) {
    priv->want_read = false;
    priv->want_write = false;
    return rc;
  }
  const int err = SSL_get_error(priv->ssl, rc);
  if (err == SSL_ERROR_WANT_READ) {
    priv->want_read = true;
    return 0;
  }
  if (err == SSL_ERROR_WANT_WRITE) {
    priv->want_write = true;
    return 0;
  }
  if (rc == 0 || err == SSL_ERROR_ZERO_RETURN) {
    c->err = REDIS_ERR_EOF;
    std::snprintf(c->errstr, sizeof(c->errstr), "Server closed the connection");
    return -1;
  }
  OpenSslSetError(c, REDIS_ERR_IO, "Redis SSL_read failed");
  return -1;
}

ssize_t OpenSslWrite(redisContext* c) {
  auto* priv = static_cast<OpenSslPriv*>(c->privctx);
  if (priv == nullptr || priv->ssl == nullptr) {
    return -1;
  }
  const size_t len = sdslen(c->obuf);
  if (len == 0) {
    return 0;
  }
  const int clamped = static_cast<int>(
      std::min<size_t>(len, static_cast<size_t>(std::numeric_limits<int>::max())));
  ERR_clear_error();
  const int rc = SSL_write(priv->ssl, c->obuf, clamped);
  if (rc > 0) {
    priv->want_read = false;
    priv->want_write = false;
    return rc;
  }
  const int err = SSL_get_error(priv->ssl, rc);
  if (err == SSL_ERROR_WANT_WRITE) {
    priv->want_write = true;
    return 0;
  }
  if (err == SSL_ERROR_WANT_READ) {
    priv->want_read = true;
    return 0;
  }
  OpenSslSetError(c, REDIS_ERR_IO, "Redis SSL_write failed");
  return -1;
}

void OpenSslAsyncRead(redisAsyncContext* ac) {
  if (!OpenSslAdvanceHandshake(ac)) {
    return;
  }
  auto* priv = static_cast<OpenSslPriv*>(ac->c.privctx);
  bool alive = true;
  bool* prev_alive = priv->alive_flag;
  priv->alive_flag = &alive;
  do {
    redisAsyncRead(ac);
    if (!alive) {
      if (prev_alive != nullptr) *prev_alive = false;
      return;
    }
    if (priv->want_write && ac->ev.addWrite != nullptr) {
      ac->ev.addWrite(ac->ev.data);
    }
  } while (priv->ssl != nullptr && (ac->c.flags & REDIS_CONNECTED) != 0 &&
           SSL_has_pending(priv->ssl));
  priv->alive_flag = prev_alive;
}

void OpenSslAsyncWrite(redisAsyncContext* ac) {
  if (!OpenSslAdvanceHandshake(ac)) {
    return;
  }
  auto* priv = static_cast<OpenSslPriv*>(ac->c.privctx);
  bool alive = true;
  bool* prev_alive = priv->alive_flag;
  priv->alive_flag = &alive;
  redisAsyncWrite(ac);
  if (!alive) {
    if (prev_alive != nullptr) *prev_alive = false;
    return;
  }
  if (priv->want_read && ac->ev.addRead != nullptr) {
    ac->ev.addRead(ac->ev.data);
  }
  priv->alive_flag = prev_alive;
}

constexpr redisContextFuncs kOpenSslFuncs = {
    .close = OpenSslClose,
    .free_privctx = OpenSslFreePriv,
    .async_read = OpenSslAsyncRead,
    .async_write = OpenSslAsyncWrite,
    .read = OpenSslRead,
    .write = OpenSslWrite,
};

absl::Status AttachOpenSsl(redisAsyncContext* ac,
                           const std::shared_ptr<SharedSslContext>& shared_ctx,
                           const std::string& verify_host, bool verify_peer) {
  if (shared_ctx == nullptr || shared_ctx->ctx == nullptr) {
    return absl::InternalError("Redis TLS context is not initialized");
  }
  ERR_clear_error();
  auto* priv = new OpenSslPriv();
  priv->shared_ctx = shared_ctx;
  priv->ssl = SSL_new(shared_ctx->ctx);
  if (priv->ssl == nullptr) {
    OpenSslFreePriv(priv);
    return absl::InternalError("SSL_new failed for Redis TLS");
  }
  const bool ip_literal = IsIpLiteral(verify_host);
  if (!ip_literal) {
    if (SSL_set_tlsext_host_name(priv->ssl, verify_host.c_str()) != 1) {
      OpenSslFreePriv(priv);
      return absl::InternalError("Failed to set Redis TLS SNI hostname");
    }
  }
  if (verify_peer) {
    X509_VERIFY_PARAM* param = SSL_get0_param(priv->ssl);
    if (param == nullptr) {
      OpenSslFreePriv(priv);
      return absl::InternalError("Failed to obtain OpenSSL verify parameters");
    }
    if (ip_literal) {
      if (X509_VERIFY_PARAM_set1_ip_asc(param, verify_host.c_str()) != 1) {
        OpenSslFreePriv(priv);
        return absl::InvalidArgumentError(
            "Failed to configure Redis TLS IP peer verification");
      }
    } else {
      if (SSL_set1_host(priv->ssl, verify_host.c_str()) != 1) {
        OpenSslFreePriv(priv);
        return absl::InvalidArgumentError(
            "Failed to configure Redis TLS DNS peer verification");
      }
    }
  }
  if (SSL_set_fd(priv->ssl, ac->c.fd) != 1) {
    OpenSslFreePriv(priv);
    return absl::InternalError("Failed to bind Redis socket fd to OpenSSL");
  }
  SSL_set_connect_state(priv->ssl);
  priv->base_funcs = ac->c.funcs;
  ac->c.privctx = priv;
  ac->c.funcs = &kOpenSslFuncs;
  return absl::OkStatus();
}

// Compute serialized byte size estimate for backpressure accounting.
size_t EstimateRequestBytes(const EncodedCommand& cmd) noexcept {
  size_t total = 64 + cmd.parts.size() * 16;
  for (const std::string& p : cmd.parts) {
    total += p.size();
  }
  return total;
}

// Opportunistically flush hiredis's write buffer directly onto the socket while
// already on the libuv thread to avoid an extra kqueue write-readiness wake.
void TryImmediateFlush(redisAsyncContext* ac) {
  if (ac == nullptr) return;
  if ((ac->c.flags & REDIS_CONNECTED) == 0) return;
  if ((ac->c.flags & (REDIS_DISCONNECTING | REDIS_FREEING)) != 0) return;
  if (sdslen(ac->c.obuf) > 0) {
    redisAsyncHandleWrite(ac);
  }
}

struct PipelineBatchState {
  std::vector<absl::StatusOr<Reply>> results;
  std::atomic<size_t> remaining;
  a11::Promise<std::vector<absl::StatusOr<Reply>>> promise;
  size_t admitted_commands = 0;
  size_t admitted_bytes = 0;
  std::atomic<size_t> admitted_remaining{0};

  explicit PipelineBatchState(size_t count)
      : results(count), remaining(count) {}

  void SetOne(size_t idx, absl::StatusOr<Reply> val) {
    results[idx] = std::move(val);
    if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      promise.SetValue(std::move(results)).IgnoreError();
    }
  }
};

struct CommandRequest {
  std::atomic<bool> completed{false};
  std::optional<a11::Promise<Reply>> promise;
  std::shared_ptr<PipelineBatchState> pipeline_batch;
  size_t pipeline_index = 0;
  bool pipeline_accounted = false;

  EncodedCommand cmd;
  absl::Time deadline = absl::InfiniteFuture();
  std::optional<std::uint16_t> cluster_slot{};
  size_t bytes_accounted = 0;
  std::atomic<bool> dispatched{false};
  bool use_fallback_script = false;
  int redirects_used = 0;
  std::string ask_target_addr{};
  bool needs_asking = false;

  [[nodiscard]] bool TryComplete() noexcept {
    return !completed.exchange(true, std::memory_order_acq_rel);
  }

  void Complete(absl::StatusOr<Reply> result) {
    if (TryComplete()) {
      if (pipeline_batch != nullptr) {
        pipeline_batch->SetOne(pipeline_index, std::move(result));
      } else if (promise.has_value()) {
        promise->SetResult(std::move(result)).IgnoreError();
      }
    }
  }

  void Fail(absl::Status status) {
    if (!status.ok() && TryComplete()) {
      if (pipeline_batch != nullptr) {
        pipeline_batch->SetOne(pipeline_index, std::move(status));
      } else if (promise.has_value()) {
        promise->SetStatus(std::move(status)).IgnoreError();
      }
    }
  }
};

struct DeadlineEntry {
  absl::Time deadline;
  std::uint64_t seq;
  std::weak_ptr<CommandRequest> request;

  bool operator>(const DeadlineEntry& other) const noexcept {
    if (deadline != other.deadline) return deadline > other.deadline;
    return seq > other.seq;
  }
};

// Single-writer relaxed increment for shard-loop-confined metrics (avoids
// atomic RMW instructions on the hot path while remaining race-free with
// relaxed Metric snapshots).
inline void BumpShardLocal(std::atomic<std::uint64_t>& counter,
                           std::uint64_t delta = 1) noexcept {
  counter.store(counter.load(std::memory_order_relaxed) + delta,
                std::memory_order_relaxed);
}

struct alignas(64) ShardMetrics {
  // Producer-written / shared admission counters:
  std::atomic<std::uint64_t> pending_commands{0};
  std::atomic<std::uint64_t> pending_bytes{0};
  std::atomic<std::uint64_t> admitted_commands{0};
  std::atomic<std::uint64_t> rejected_policy{0};
  std::atomic<std::uint64_t> rejected_overload{0};

  // Shard-loop-confined counters (separate cache line from producer atomics):
  alignas(64) std::atomic<std::uint64_t> dispatched_commands{0};
  std::atomic<std::uint64_t> completed_commands{0};
  std::atomic<std::uint64_t> failed_commands{0};
  std::atomic<std::uint64_t> retries{0};
  std::atomic<std::uint64_t> unknown_outcomes{0};
  std::atomic<std::uint64_t> timeouts_connect{0};
  std::atomic<std::uint64_t> timeouts_queue{0};
  std::atomic<std::uint64_t> timeouts_inflight{0};
  std::atomic<std::uint64_t> script_misses{0};
  std::atomic<std::uint64_t> cluster_redirects{0};
  std::atomic<std::uint64_t> reconnects{0};
  std::atomic<std::uint64_t> active_command_connections{0};
};

struct AtomicMetrics {
  std::atomic<std::uint64_t> admitted_commands{0};
  std::atomic<std::uint64_t> rejected_policy{0};
  std::atomic<std::uint64_t> rejected_overload{0};
  std::atomic<std::uint64_t> dispatched_commands{0};
  std::atomic<std::uint64_t> completed_commands{0};
  std::atomic<std::uint64_t> failed_commands{0};
  std::atomic<std::uint64_t> retries{0};
  std::atomic<std::uint64_t> unknown_outcomes{0};
  std::atomic<std::uint64_t> timeouts_connect{0};
  std::atomic<std::uint64_t> timeouts_queue{0};
  std::atomic<std::uint64_t> timeouts_inflight{0};
  std::atomic<std::uint64_t> timeouts_subscribe{0};
  std::atomic<std::uint64_t> script_misses{0};
  std::atomic<std::uint64_t> cluster_redirects{0};
  std::atomic<std::uint64_t> reconnects{0};
  std::atomic<std::uint64_t> pubsub_gaps{0};
  std::atomic<std::uint64_t> pending_commands{0};
  std::atomic<std::uint64_t> pending_bytes{0};
  std::atomic<std::uint64_t> active_command_connections{0};
  std::atomic<std::uint64_t> active_blocking_connections{0};
  std::atomic<std::uint64_t> active_transaction_connections{0};

  ClientMetrics Snapshot() const noexcept {
    return ClientMetrics{
        .admitted_commands = admitted_commands.load(std::memory_order_relaxed),
        .rejected_policy = rejected_policy.load(std::memory_order_relaxed),
        .rejected_overload = rejected_overload.load(std::memory_order_relaxed),
        .dispatched_commands =
            dispatched_commands.load(std::memory_order_relaxed),
        .completed_commands =
            completed_commands.load(std::memory_order_relaxed),
        .failed_commands = failed_commands.load(std::memory_order_relaxed),
        .retries = retries.load(std::memory_order_relaxed),
        .unknown_outcomes = unknown_outcomes.load(std::memory_order_relaxed),
        .timeouts_connect = timeouts_connect.load(std::memory_order_relaxed),
        .timeouts_queue = timeouts_queue.load(std::memory_order_relaxed),
        .timeouts_inflight = timeouts_inflight.load(std::memory_order_relaxed),
        .timeouts_subscribe =
            timeouts_subscribe.load(std::memory_order_relaxed),
        .script_misses = script_misses.load(std::memory_order_relaxed),
        .cluster_redirects = cluster_redirects.load(std::memory_order_relaxed),
        .reconnects = reconnects.load(std::memory_order_relaxed),
        .pubsub_gaps = pubsub_gaps.load(std::memory_order_relaxed),
        .pending_commands = pending_commands.load(std::memory_order_relaxed),
        .pending_bytes = pending_bytes.load(std::memory_order_relaxed),
        .active_command_connections =
            active_command_connections.load(std::memory_order_relaxed),
        .active_blocking_connections =
            active_blocking_connections.load(std::memory_order_relaxed),
        .active_transaction_connections =
            active_transaction_connections.load(std::memory_order_relaxed),
    };
  }
};

thread::Mutex& DefaultClientMutex() {
  static absl::NoDestructor<thread::Mutex> mu;
  return *mu;
}

std::shared_ptr<Client>& DefaultClientStorage() {
  static absl::NoDestructor<std::shared_ptr<Client>> client;
  return *client;
}

std::vector<std::vector<std::string>> BuildInitCommands(
    const ClientOptions& options, std::string_view role_suffix) {
  std::vector<std::vector<std::string>> commands;
  if (options.resp3) {
    std::vector<std::string> hello = {"HELLO", "3"};
    if (!options.password.empty() || !options.username.empty()) {
      hello.emplace_back("AUTH");
      hello.push_back(options.username.empty() ? "default" : options.username);
      hello.push_back(options.password);
    }
    if (!options.client_name.empty()) {
      hello.emplace_back("SETNAME");
      hello.push_back(absl::StrCat(options.client_name, role_suffix));
    }
    commands.push_back(std::move(hello));
    if (options.database != 0) {
      commands.push_back({"SELECT", std::to_string(options.database)});
    }
    return commands;
  }
  if (!options.password.empty() || !options.username.empty()) {
    if (options.username.empty()) {
      commands.push_back({"AUTH", options.password});
    } else {
      commands.push_back({"AUTH", options.username, options.password});
    }
  }
  if (options.database != 0) {
    commands.push_back({"SELECT", std::to_string(options.database)});
  }
  if (!options.client_name.empty()) {
    commands.push_back(
        {"CLIENT", "SETNAME", absl::StrCat(options.client_name, role_suffix)});
  }
  return commands;
}

void EnableTcpNoDelay(int fd) noexcept {
#if defined(TCP_NODELAY)
  if (fd >= 0) {
    int yes = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
  }
#else
  (void)fd;
#endif
}

void CloseUvTimer(uv_timer_t** slot) {
  if (*slot != nullptr) {
    uv_timer_t* t = *slot;
    *slot = nullptr;
    t->data = nullptr;
    uv_timer_stop(t);
    uv_close(reinterpret_cast<uv_handle_t*>(t),
             [](uv_handle_t* h) { delete reinterpret_cast<uv_timer_t*>(h); });
  }
}

std::string EndpointKey(std::string_view host, int port) {
  if (absl::StrContains(host, ":")) {
    return absl::StrCat("[", host, "]:", port);
  }
  return absl::StrCat(host, ":", port);
}

uint64_t ComputeBackoffMs(const ClientOptions& options, int attempt,
                          std::mt19937_64& rng) {
  const int64_t base_ms = std::max<int64_t>(
      1, absl::ToInt64Milliseconds(options.reconnect_initial_delay));
  const int64_t max_ms = std::max<int64_t>(
      base_ms, absl::ToInt64Milliseconds(options.reconnect_max_delay));
  const int shift = std::min(attempt, 16);
  const int64_t exp_ms = std::min<int64_t>(max_ms, base_ms << shift);
  std::uniform_int_distribution<int64_t> dist(exp_ms / 2, exp_ms);
  return static_cast<uint64_t>(std::max<int64_t>(1, dist(rng)));
}

absl::StatusOr<redisAsyncContext*> CreateRedisAsyncContext(
    const ClientOptions& options,
    const std::shared_ptr<SharedSslContext>& ssl_ctx, uv_loop_t* loop,
    const std::string& host, int port, void* tag_data,
    redisConnectCallback* connect_cb, redisDisconnectCallback* disconnect_cb) {
  redisOptions h_opts{};
  timeval tv = absl::ToTimeval(options.connect_timeout);
  h_opts.connect_timeout = &tv;
  REDIS_OPTIONS_SET_TCP(&h_opts, host.c_str(), port);
  redisAsyncContext* context = redisAsyncConnectWithOptions(&h_opts);
  if (context == nullptr) {
    return absl::ResourceExhaustedError("Could not allocate Redis context");
  }
  if (context->err != REDIS_OK) {
    const std::string error = context->errstr == nullptr
                                  ? "unknown hiredis connection error"
                                  : context->errstr;
    redisAsyncFree(context);
    return absl::UnavailableError(error);
  }
  EnableTcpNoDelay(context->c.fd);
  (void)redisEnableKeepAliveWithInterval(&context->c, 30);
  context->data = tag_data;
  if (redisLibuvAttach(context, loop) != REDIS_OK) {
    context->data = nullptr;
    redisAsyncFree(context);
    return absl::InternalError("Could not attach hiredis to libuv");
  }
  if (redisAsyncSetConnectCallback(context, connect_cb) != REDIS_OK ||
      redisAsyncSetDisconnectCallback(context, disconnect_cb) != REDIS_OK) {
    context->data = nullptr;
    redisAsyncFree(context);
    return absl::InternalError("Could not install hiredis callbacks");
  }
  if (options.tls) {
    const std::string& verify_host =
        options.tls_server_name.empty() ? host : options.tls_server_name;
    absl::Status tls_status =
        AttachOpenSsl(context, ssl_ctx, verify_host, options.tls_verify_peer);
    if (!tls_status.ok()) {
      context->data = nullptr;
      redisAsyncFree(context);
      return tls_status;
    }
  }
  return context;
}

}  // namespace

// ---- ClientOptions ----

absl::Status ClientOptions::Validate() const {
  if (host.empty()) {
    return absl::InvalidArgumentError("Redis host must not be empty");
  }
  if (port <= 0 || port > 65535) {
    return absl::InvalidArgumentError("Redis port must be between 1 and 65535");
  }
  if (database < 0) {
    return absl::InvalidArgumentError("Redis database must be non-negative");
  }
  if (connect_timeout <= absl::ZeroDuration() ||
      connect_timeout == absl::InfiniteDuration()) {
    return absl::InvalidArgumentError(
        "Redis connect_timeout must be positive and finite");
  }
  if (command_timeout <= absl::ZeroDuration()) {
    return absl::InvalidArgumentError("Redis command_timeout must be positive");
  }
  if (reconnect_initial_delay <= absl::ZeroDuration() ||
      reconnect_max_delay < reconnect_initial_delay) {
    return absl::InvalidArgumentError(
        "Redis reconnect delays must be positive with max >= initial");
  }
  if (pool_size == 0 || pool_size > 256) {
    return absl::InvalidArgumentError(
        "Redis pool_size must be between 1 and 256");
  }
  if (io_threads == 0 || io_threads > 64) {
    return absl::InvalidArgumentError(
        "Redis io_threads must be between 1 and 64");
  }
  if (max_blocking_connections == 0 || max_transaction_connections == 0) {
    return absl::InvalidArgumentError(
        "Redis blocking and transaction connection limits must be >= 1");
  }
  if (max_redirects < 0 || max_redirects > 64) {
    return absl::InvalidArgumentError(
        "Redis max_redirects must be between 0 and 64");
  }
  if (max_pending_commands == 0 || max_pending_bytes == 0 ||
      max_reply_bytes == 0 || max_pipeline_size == 0) {
    return absl::InvalidArgumentError(
        "Redis resource limits must be positive");
  }
  if ((!tls_client_cert_file.empty()) != (!tls_client_key_file.empty())) {
    return absl::InvalidArgumentError(
        "Both tls_client_cert_file and tls_client_key_file must be set");
  }
  return absl::OkStatus();
}

std::string ClientOptions::DebugString() const {
  return absl::StrCat(
      "ClientOptions{host=", host, ", port=", port,
      ", username=", username.empty() ? "\"\"" : username,
      ", password=", password.empty() ? "\"\"" : "\"***\"",
      ", database=", database, ", client_name=", client_name,
      ", tls=", tls ? "true" : "false",
      ", tls_verify_peer=", tls_verify_peer ? "true" : "false",
      ", pool_size=", pool_size, ", io_threads=", io_threads,
      ", enable_cluster=", enable_cluster ? "true" : "false", "}");
}

absl::StatusOr<ClientOptions> ClientOptions::FromUrl(std::string_view url) {
  constexpr std::string_view kPlainScheme = "redis://";
  constexpr std::string_view kTlsScheme = "rediss://";
  ClientOptions options;
  std::string_view remainder;
  if (absl::StartsWith(url, kTlsScheme)) {
    options.tls = true;
    remainder = url.substr(kTlsScheme.size());
  } else if (absl::StartsWith(url, kPlainScheme)) {
    remainder = url.substr(kPlainScheme.size());
  } else {
    return absl::InvalidArgumentError(
        "Redis URL must start with redis:// or rediss://");
  }
  if (remainder.find('#') != std::string_view::npos) {
    return absl::InvalidArgumentError("Redis URL fragments are not supported");
  }
  std::string_view query_str;
  if (const size_t q = remainder.find('?'); q != std::string_view::npos) {
    query_str = remainder.substr(q + 1);
    remainder = remainder.substr(0, q);
  }
  std::string_view authority = remainder;
  std::string_view path;
  if (const size_t slash = remainder.find('/');
      slash != std::string_view::npos) {
    authority = remainder.substr(0, slash);
    path = remainder.substr(slash + 1);
  }

  std::string_view host_port = authority;
  if (const size_t at = authority.rfind('@'); at != std::string_view::npos) {
    const std::string_view user_info = authority.substr(0, at);
    host_port = authority.substr(at + 1);
    const size_t colon = user_info.find(':');
    ABSL_ASSIGN_OR_RETURN(options.username,
                          PercentDecode(user_info.substr(0, colon)));
    if (colon != std::string_view::npos) {
      auto pw = PercentDecode(user_info.substr(colon + 1));
      if (!pw.ok()) {
        // Never echo raw password bytes in validation errors.
        return absl::InvalidArgumentError(
            "Redis URL contains malformed percent-encoding in credentials");
      }
      options.password = std::move(*pw);
    }
  }

  std::string_view host;
  std::string_view port;
  if (absl::StartsWith(host_port, "[")) {
    const size_t close = host_port.find(']');
    if (close == std::string_view::npos) {
      return absl::InvalidArgumentError(
          "Redis URL has an unterminated IPv6 host");
    }
    host = host_port.substr(1, close - 1);
    if (close + 1 < host_port.size()) {
      if (host_port[close + 1] != ':') {
        return absl::InvalidArgumentError("Invalid text after Redis IPv6 host");
      }
      port = host_port.substr(close + 2);
    }
  } else if (const size_t colon = host_port.rfind(':');
             colon != std::string_view::npos) {
    host = host_port.substr(0, colon);
    port = host_port.substr(colon + 1);
  } else {
    host = host_port;
  }
  ABSL_ASSIGN_OR_RETURN(options.host, PercentDecode(host));
  if (!port.empty()) {
    ABSL_ASSIGN_OR_RETURN(options.port,
                          ParseInteger(port, "Redis URL port", 1, 65535));
  }
  if (!path.empty()) {
    ABSL_ASSIGN_OR_RETURN(options.database,
                          ParseInteger(path, "Redis URL database", 0,
                                       std::numeric_limits<int>::max()));
  }
  if (!query_str.empty()) {
    for (std::string_view kv : absl::StrSplit(query_str, '&')) {
      if (kv.empty()) continue;
      const size_t eq = kv.find('=');
      if (eq == std::string_view::npos) {
        return absl::InvalidArgumentError("Malformed Redis URL query option");
      }
      const std::string_view k = kv.substr(0, eq);
      ABSL_ASSIGN_OR_RETURN(std::string v, PercentDecode(kv.substr(eq + 1)));
      if (k == "ssl_ca_certs" || k == "tls_ca_file") {
        options.tls_ca_file = std::move(v);
      } else if (k == "ssl_cert_reqs") {
        const std::string lower = absl::AsciiStrToLower(v);
        if (lower == "required") {
          options.tls_verify_peer = true;
        } else if (lower == "none") {
          options.tls_verify_peer = false;
        } else {
          return absl::InvalidArgumentError(
              "Unsupported ssl_cert_reqs value (expected required or none)");
        }
      } else if (k == "cluster") {
        ABSL_ASSIGN_OR_RETURN(options.enable_cluster,
                              ParseEnvBool(v, "cluster"));
      } else {
        return absl::InvalidArgumentError(
            absl::StrCat("Unsupported Redis URL query parameter: ", k));
      }
    }
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  return options;
}

absl::StatusOr<ClientOptions> ClientOptions::FromEnvironment() {
  ClientOptions options;
  if (std::optional<std::string> url = EnvironmentValue("A11_REDIS_URL")) {
    ABSL_ASSIGN_OR_RETURN(options, FromUrl(*url));
  } else {
    if (std::optional<std::string> value = EnvironmentValue("A11_REDIS_HOST")) {
      options.host = std::move(*value);
    }
    if (std::optional<std::string> value = EnvironmentValue("A11_REDIS_PORT")) {
      ABSL_ASSIGN_OR_RETURN(options.port,
                            ParseInteger(*value, "A11_REDIS_PORT", 1, 65535));
    }
    if (std::optional<std::string> value =
            EnvironmentValue("A11_REDIS_USERNAME")) {
      options.username = std::move(*value);
    }
    if (std::optional<std::string> value =
            EnvironmentValue("A11_REDIS_PASSWORD")) {
      options.password = std::move(*value);
    }
    if (std::optional<std::string> value = EnvironmentValue("A11_REDIS_DB")) {
      ABSL_ASSIGN_OR_RETURN(options.database,
                            ParseInteger(*value, "A11_REDIS_DB", 0,
                                         std::numeric_limits<int>::max()));
    }
    if (std::optional<std::string> value = EnvironmentValue("A11_REDIS_SSL")) {
      ABSL_ASSIGN_OR_RETURN(options.tls, ParseEnvBool(*value, "A11_REDIS_SSL"));
    }
  }
  // Overrides that apply cleanly even when A11_REDIS_URL is configured.
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_CLIENT_NAME")) {
    options.client_name = std::move(*value);
  }
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_CA_FILE")) {
    options.tls_ca_file = std::move(*value);
  }
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_CONNECT_TIMEOUT_MS")) {
    ABSL_ASSIGN_OR_RETURN(const int parsed,
                          ParseInteger(*value, "A11_REDIS_CONNECT_TIMEOUT_MS",
                                       1, std::numeric_limits<int>::max()));
    options.connect_timeout = absl::Milliseconds(parsed);
  }
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_COMMAND_TIMEOUT_MS")) {
    ABSL_ASSIGN_OR_RETURN(const int parsed,
                          ParseInteger(*value, "A11_REDIS_COMMAND_TIMEOUT_MS",
                                       1, std::numeric_limits<int>::max()));
    options.command_timeout = absl::Milliseconds(parsed);
  }
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_CLUSTER")) {
    ABSL_ASSIGN_OR_RETURN(options.enable_cluster,
                          ParseEnvBool(*value, "A11_REDIS_CLUSTER"));
  }
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_POOL_SIZE")) {
    ABSL_ASSIGN_OR_RETURN(
        const int parsed,
        ParseInteger(*value, "A11_REDIS_POOL_SIZE", 1, 256));
    options.pool_size = static_cast<size_t>(parsed);
  }
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_IO_THREADS")) {
    ABSL_ASSIGN_OR_RETURN(
        const int parsed,
        ParseInteger(*value, "A11_REDIS_IO_THREADS", 1, 64));
    options.io_threads = static_cast<size_t>(parsed);
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  return options;
}

// ---- Subscription::State ----

struct Subscription::State
    : public std::enable_shared_from_this<Subscription::State> {
  struct Waiter : PendingResult<std::uint64_t> {
    explicit Waiter(std::uint64_t requested_generation)
        : after(requested_generation) {}
    std::uint64_t after;
    thread::Timer deadline_timer;
  };

  explicit State(std::string subscribed_channel, bool pattern,
                 Client::OnMessage callback, size_t max_pending_cbs)
      : channel(std::move(subscribed_channel)),
        is_pattern(pattern),
        max_pending_callbacks(max_pending_cbs),
        on_message(std::move(callback)),
        ready(ready_promise.future()) {}

  void MarkReady() {
    bool complete = false;
    thread::Timer old_timer;
    {
      thread::MutexLock lock(&mu);
      if (!ready_completed && !terminal_status.has_value()) {
        ready_completed = true;
        complete = true;
        old_timer = std::move(ack_timer);
      }
    }
    old_timer.Cancel();
    if (complete) {
      ready_promise.SetValue(a11::Unit{}).IgnoreError();
    }
  }

  // Atomic acknowledgement-timeout transition: harmless no-op if MarkReady()
  // already succeeded!
  void FailIfNotReady(absl::Status status) {
    if (status.ok()) {
      status = absl::DeadlineExceededError(
          "Redis did not acknowledge the subscription before the deadline");
    }
    std::vector<std::shared_ptr<Waiter>> pending;
    thread::Timer old_timer;
    bool did_fail = false;
    {
      thread::MutexLock lock(&mu);
      if (ready_completed || terminal_status.has_value()) {
        return;
      }
      terminal_status = status;
      ready_completed = true;
      did_fail = true;
      old_timer = std::move(ack_timer);
      pending.swap(waiters);
    }
    old_timer.Cancel();
    if (did_fail) {
      ready_promise.SetStatus(status).IgnoreError();
      for (const auto& waiter : pending) {
        waiter->deadline_timer.Cancel();
        waiter->Fail(status);
      }
    }
  }

  void Notify(std::string_view payload) {
    Client::OnMessage callback;
    bool schedule_cb = false;
    {
      thread::MutexLock lock(&mu);
      if (terminal_status.has_value()) {
        return;
      }
      if (on_message) {
        if (pending_callbacks.load(std::memory_order_acquire) <
            max_pending_callbacks) {
          pending_callbacks.fetch_add(1, std::memory_order_acq_rel);
          callback = on_message;
          schedule_cb = true;
        }
      }
    }
    if (schedule_cb) {
      std::string copy(payload);
      auto self = shared_from_this();
      a11::Schedule([self = std::move(self), cb = std::move(callback),
                     msg = std::move(copy)]() mutable {
        cb(std::move(msg));
        self->pending_callbacks.fetch_sub(1, std::memory_order_acq_rel);
      });
    }
    NotifyGeneration();
  }

  void NotifyGap() {
    reconnect_epoch.fetch_add(1, std::memory_order_acq_rel);
    NotifyGeneration();
  }

  void NotifyGeneration() {
    std::vector<std::shared_ptr<Waiter>> completions;
    std::uint64_t published = 0;
    absl::Status overflow;
    {
      thread::MutexLock lock(&mu);
      if (terminal_status.has_value()) {
        return;
      }
      if (generation == std::numeric_limits<std::uint64_t>::max()) {
        overflow = absl::ResourceExhaustedError(
            "Redis subscription generation overflowed");
      } else {
        published = ++generation;
        for (auto it = waiters.begin(); it != waiters.end();) {
          if ((*it)->after < published && (*it)->TryComplete()) {
            completions.push_back(*it);
            it = waiters.erase(it);
          } else {
            ++it;
          }
        }
      }
    }
    if (!overflow.ok()) {
      Fail(std::move(overflow));
      return;
    }
    for (const auto& waiter : completions) {
      waiter->deadline_timer.Cancel();
      waiter->promise.SetValue(published).IgnoreError();
    }
  }

  void Fail(absl::Status status) {
    if (status.ok()) {
      status = absl::UnknownError("Redis subscription failed without an error");
    }
    std::vector<std::shared_ptr<Waiter>> pending;
    thread::Timer old_timer;
    bool fail_ready = false;
    {
      thread::MutexLock lock(&mu);
      if (terminal_status.has_value()) {
        return;
      }
      terminal_status = status;
      fail_ready = !ready_completed;
      ready_completed = true;
      old_timer = std::move(ack_timer);
      pending.swap(waiters);
    }
    old_timer.Cancel();
    if (fail_ready) {
      ready_promise.SetStatus(status).IgnoreError();
    }
    for (const auto& waiter : pending) {
      waiter->deadline_timer.Cancel();
      waiter->Fail(status);
    }
  }

  void RemoveWaiter(const Waiter* waiter) {
    thread::MutexLock lock(&mu);
    std::erase_if(waiters, [waiter](const std::shared_ptr<Waiter>& candidate) {
      return candidate.get() == waiter;
    });
  }

  a11::Future<std::uint64_t> Wait(std::uint64_t after, absl::Time deadline) {
    auto waiter = std::make_shared<Waiter>(after);
    a11::Future<std::uint64_t> future = waiter->promise.future();
    const std::weak_ptr<State> weak_state = weak_from_this();
    const std::weak_ptr<Waiter> weak_waiter = waiter;
    waiter->promise
        .SetCancellationCallback([weak_state, weak_waiter] {
          const std::shared_ptr<Waiter> pending = weak_waiter.lock();
          if (pending == nullptr || !pending->TryComplete()) {
            return;
          }
          pending->deadline_timer.Cancel();
          pending->promise
              .SetStatus(
                  absl::CancelledError("Redis subscription wait was cancelled"))
              .IgnoreError();
          if (const std::shared_ptr<State> state = weak_state.lock()) {
            state->RemoveWaiter(pending.get());
          }
        })
        .IgnoreError();

    std::optional<std::uint64_t> immediate;
    std::optional<absl::Status> failure;
    {
      thread::MutexLock lock(&mu);
      if (generation > after) {
        immediate = generation;
      } else if (terminal_status.has_value()) {
        failure = *terminal_status;
      } else if (deadline <= absl::Now()) {
        failure = absl::DeadlineExceededError(
            "Redis subscription wait deadline already elapsed");
      } else {
        waiters.push_back(waiter);
      }
    }
    if (immediate.has_value()) {
      waiter->Complete(*immediate);
      return future;
    }
    if (failure.has_value()) {
      waiter->Fail(*failure);
      return future;
    }

    if (!waiter->completed.load(std::memory_order_acquire) &&
        deadline != absl::InfiniteFuture()) {
      waiter->deadline_timer =
          thread::ScheduleAt(deadline, [weak_state, weak_waiter] {
            const std::shared_ptr<Waiter> pending = weak_waiter.lock();
            if (pending == nullptr || !pending->TryComplete()) {
              return;
            }
            pending->promise
                .SetStatus(absl::DeadlineExceededError(
                    "Redis subscription did not change before the deadline"))
                .IgnoreError();
            if (const std::shared_ptr<State> state = weak_state.lock()) {
              state->RemoveWaiter(pending.get());
            }
          });
    }
    return future;
  }

  mutable thread::Mutex mu;
  const std::string channel;
  const bool is_pattern = false;
  const size_t max_pending_callbacks = 4096;
  std::atomic<size_t> pending_callbacks{0};
  std::atomic<std::uint64_t> reconnect_epoch{0};
  Client::OnMessage on_message ABSL_GUARDED_BY(mu);
  std::uint64_t generation ABSL_GUARDED_BY(mu) = 0;
  bool ready_completed ABSL_GUARDED_BY(mu) = false;
  std::optional<absl::Status> terminal_status ABSL_GUARDED_BY(mu);
  std::vector<std::shared_ptr<Waiter>> waiters ABSL_GUARDED_BY(mu);
  thread::Timer ack_timer ABSL_GUARDED_BY(mu);
  a11::Promise<a11::Unit> ready_promise;
  a11::Future<a11::Unit> ready;
  std::function<void(const State*)> on_release;
};

// ---- Isolated Dedicated Connection (used by Transaction & BlockingLease) ----

struct DedicatedConn : public std::enable_shared_from_this<DedicatedConn> {
  struct InitToken {
    std::shared_ptr<DedicatedConn> conn;
    size_t idx = 0;
  };
  struct CmdToken {
    std::shared_ptr<DedicatedConn> conn;
    std::shared_ptr<PendingResult<Reply>> pending;
    std::atomic<bool> finished{false};
  };

  DedicatedConn(ClientOptions opts, std::shared_ptr<SharedSslContext> ssl,
                std::string role, size_t max_reply_bytes_in,
                std::function<void()> on_slot_released)
      : options(std::move(opts)),
        ssl_ctx(std::move(ssl)),
        role_suffix(std::move(role)),
        max_reply_bytes(max_reply_bytes_in),
        on_release_slot(std::move(on_slot_released)) {}

  ~DedicatedConn() {
    ReleaseSlotOnce();
  }

  void ReleaseSlotOnce() {
    if (!slot_released.exchange(true, std::memory_order_acq_rel)) {
      if (on_release_slot) {
        on_release_slot();
      }
    }
  }

  a11::Future<a11::Unit> Connect(absl::Time deadline) {
    a11::Future<a11::Unit> fut = ready.promise.future();
    const absl::Time effective =
        std::min(deadline, absl::Now() + options.connect_timeout);
    if (effective <= absl::Now()) {
      ready.Fail(WithDispatchState(
          absl::DeadlineExceededError("Dedicated Redis connection timed out"),
          DispatchState::kNotSubmitted));
      ReleaseSlotOnce();
      return fut;
    }
    auto weak = weak_from_this();
    connect_timer = thread::ScheduleAt(effective, [weak] {
      if (auto self = weak.lock()) {
        if (self->ready.TryComplete()) {
          self->ready.promise
              .SetStatus(WithDispatchState(
                  absl::DeadlineExceededError(
                      "Dedicated Redis connection timed out"),
                  DispatchState::kNotSubmitted))
              .IgnoreError();
          self->CloseAsync();
        }
      }
    });
    auto st = RedisIoLoop::Instance().Post(
        [self = shared_from_this()] { self->StartOnLoop(); }, this);
    if (!st.ok()) {
      connect_timer.Cancel();
      ready.Fail(WithDispatchState(std::move(st), DispatchState::kNotSubmitted));
      ReleaseSlotOnce();
    }
    return fut;
  }

  void StartOnLoop() {
    if (closed) {
      ReleaseSlotOnce();
      return;
    }
    redisOptions h_opts{};
    timeval tv = absl::ToTimeval(options.connect_timeout);
    h_opts.connect_timeout = &tv;
    REDIS_OPTIONS_SET_TCP(&h_opts, options.host.c_str(), options.port);
    redisAsyncContext* c = redisAsyncConnectWithOptions(&h_opts);
    if (c == nullptr || c->err != REDIS_OK) {
      std::string err = (c != nullptr && c->errstr != nullptr)
                            ? c->errstr
                            : "Could not connect dedicated Redis socket";
      if (c != nullptr) redisAsyncFree(c);
      FailOnLoop(absl::UnavailableError(std::move(err)));
      return;
    }
    EnableTcpNoDelay(c->c.fd);
    (void)redisEnableKeepAliveWithInterval(&c->c, 30);
    c->data = this;
    self_keepalive = shared_from_this();
    if (redisLibuvAttach(c, RedisIoLoop::Instance().loop()) != REDIS_OK ||
        redisAsyncSetConnectCallback(c, &DedicatedConn::OnConnectCb) !=
            REDIS_OK ||
        redisAsyncSetDisconnectCallback(c, &DedicatedConn::OnDisconnectCb) !=
            REDIS_OK) {
      c->data = nullptr;
      redisAsyncFree(c);
      FailOnLoop(absl::InternalError(
          "Could not attach dedicated Redis connection to libuv"));
      self_keepalive.reset();
      return;
    }
    if (options.tls) {
      const std::string& verify_host = options.tls_server_name.empty()
                                           ? options.host
                                           : options.tls_server_name;
      absl::Status tls_st =
          AttachOpenSsl(c, ssl_ctx, verify_host, options.tls_verify_peer);
      if (!tls_st.ok()) {
        c->data = nullptr;
        redisAsyncFree(c);
        FailOnLoop(std::move(tls_st));
        self_keepalive.reset();
        return;
      }
    }
    ctx = c;
  }

  static void OnConnectCb(const redisAsyncContext* ac, int status) {
    auto* self = static_cast<DedicatedConn*>(ac->data);
    if (self == nullptr) return;
    if (status != REDIS_OK) {
      const std::string detail =
          ac->errstr == nullptr ? "connection failed" : ac->errstr;
      self->FailOnLoop(absl::UnavailableError(detail));
      return;
    }
    self->SendInit(0);
  }

  static void OnDisconnectCb(const redisAsyncContext* ac, int status) {
    auto* self = static_cast<DedicatedConn*>(ac->data);
    if (self == nullptr) return;
    self->ctx = nullptr;
    if (!self->closed) {
      const std::string detail =
          (status == REDIS_OK || ac->errstr == nullptr) ? "connection closed"
                                                        : ac->errstr;
      self->FailOnLoop(absl::UnavailableError(detail));
    }
    self->ReleaseSlotOnce();
    std::shared_ptr<DedicatedConn> ka = std::move(self->self_keepalive);
    (void)ka;
  }

  static void InitCb(redisAsyncContext* ac, void* r, void* priv) {
    std::unique_ptr<InitToken> tok(static_cast<InitToken*>(priv));
    if (tok == nullptr || tok->conn == nullptr) return;
    if (r == nullptr) {
      tok->conn->FailOnLoop(absl::UnavailableError(
          ac != nullptr && ac->errstr != nullptr ? ac->errstr
                                                 : "connection closed"));
      return;
    }
    auto parsed = ParseReply(static_cast<const redisReply*>(r),
                             tok->conn->max_reply_bytes);
    if (!parsed.ok()) {
      tok->conn->FailOnLoop(parsed.status());
      return;
    }
    tok->conn->SendInit(tok->idx + 1);
  }

  void SendInit(size_t idx) {
    if (closed || ctx == nullptr) return;
    const auto cmds = BuildInitCommands(options, role_suffix);
    if (idx == cmds.size()) {
      connect_timer.Cancel();
      ready.Complete(a11::Unit{});
      return;
    }
    const auto& parts = cmds[idx];
    absl::InlinedVector<const char*, 8> argv;
    absl::InlinedVector<size_t, 8> lens;
    argv.reserve(parts.size());
    lens.reserve(parts.size());
    for (const std::string& p : parts) {
      argv.push_back(p.data());
      lens.push_back(p.size());
    }
    auto* tok = new InitToken{.conn = shared_from_this(), .idx = idx};
    if (redisAsyncCommandArgv(ctx, &DedicatedConn::InitCb, tok,
                              static_cast<int>(argv.size()), argv.data(),
                              lens.data()) != REDIS_OK) {
      delete tok;
      FailOnLoop(absl::UnavailableError("Failed to queue dedicated init"));
      return;
    }
    TryImmediateFlush(ctx);
  }

  static void CommandCb(redisAsyncContext* ac, void* r, void* priv) {
    std::unique_ptr<CmdToken> tok(static_cast<CmdToken*>(priv));
    if (tok == nullptr || tok->pending == nullptr) return;
    tok->finished.store(true, std::memory_order_release);
    if (tok->pending->completed.load(std::memory_order_acquire)) {
      return;
    }
    if (r == nullptr) {
      const std::string detail = (ac != nullptr && ac->errstr != nullptr)
                                     ? ac->errstr
                                     : "connection closed";
      tok->pending->Fail(WithDispatchState(
          absl::UnavailableError(detail), DispatchState::kSubmittedOutcomeUnknown));
      return;
    }
    auto parsed = ParseReply(static_cast<const redisReply*>(r),
                             tok->conn->max_reply_bytes);
    if (!parsed.ok()) {
      tok->pending->Fail(
          WithDispatchState(parsed.status(), DispatchState::kCompleted));
    } else {
      tok->pending->Complete(std::move(*parsed));
    }
  }

  a11::Future<Reply> RunCommand(std::vector<std::string> parts,
                                absl::Time deadline,
                                bool disconnect_on_cancel_or_timeout) {
    if (parts.empty() || parts[0].empty()) {
      return a11::FailedFuture<Reply>(WithDispatchState(
          absl::InvalidArgumentError("Redis command must not be empty"),
          DispatchState::kNotSubmitted));
    }
    const absl::Time effective =
        (deadline == absl::InfiniteFuture() &&
         options.command_timeout != absl::InfiniteDuration())
            ? (absl::Now() + options.command_timeout)
            : deadline;
    if (effective <= absl::Now()) {
      return a11::FailedFuture<Reply>(WithDispatchState(
          absl::DeadlineExceededError(
              "Redis command deadline already elapsed"),
          DispatchState::kNotSubmitted));
    }
    auto pending = std::make_shared<PendingResult<Reply>>();
    auto fut = pending->promise.future();
    auto weak_self = weak_from_this();
    auto dispatched = std::make_shared<std::atomic<bool>>(false);
    auto timer = std::make_shared<thread::Timer>();

    pending->promise
        .SetCancellationCallback([weak_self, pending, dispatched, timer,
                                  disconnect_on_cancel_or_timeout] {
          timer->Cancel();
          const DispatchState ds = dispatched->load(std::memory_order_acquire)
                                       ? DispatchState::kSubmittedOutcomeUnknown
                                       : DispatchState::kNotSubmitted;
          pending->Fail(WithDispatchState(
              absl::CancelledError("Redis command was cancelled"), ds));
          if (disconnect_on_cancel_or_timeout) {
            if (auto self = weak_self.lock()) {
              self->CloseAsync();
            }
          }
        })
        .IgnoreError();

    if (effective != absl::InfiniteFuture()) {
      *timer = thread::ScheduleAt(
          effective, [weak_self, pending, dispatched,
                      disconnect_on_cancel_or_timeout] {
            const DispatchState ds =
                dispatched->load(std::memory_order_acquire)
                    ? DispatchState::kSubmittedOutcomeUnknown
                    : DispatchState::kNotSubmitted;
            pending->Fail(WithDispatchState(
                absl::DeadlineExceededError(
                    "Redis command did not complete before the deadline"),
                ds));
            if (disconnect_on_cancel_or_timeout) {
              if (auto self = weak_self.lock()) {
                self->CloseAsync();
              }
            }
          });
    }

    auto st = RedisIoLoop::Instance().Post(
        [self = shared_from_this(), parts = std::move(parts), pending,
         dispatched, effective, timer]() mutable {
          if (pending->completed.load(std::memory_order_acquire)) {
            timer->Cancel();
            return;
          }
          if (effective <= absl::Now()) {
            timer->Cancel();
            pending->Fail(WithDispatchState(
                absl::DeadlineExceededError(
                    "Redis command expired before dispatch"),
                DispatchState::kNotSubmitted));
            return;
          }
          if (self->closed || self->ctx == nullptr) {
            timer->Cancel();
            pending->Fail(WithDispatchState(
                absl::UnavailableError("Dedicated Redis connection is closed"),
                DispatchState::kNotSubmitted));
            return;
          }
          absl::InlinedVector<const char*, 8> argv;
          absl::InlinedVector<size_t, 8> lens;
          argv.reserve(parts.size());
          lens.reserve(parts.size());
          for (const std::string& p : parts) {
            argv.push_back(p.data());
            lens.push_back(p.size());
          }
          auto* tok = new CmdToken{.conn = self, .pending = pending};
          dispatched->store(true, std::memory_order_release);
          if (redisAsyncCommandArgv(self->ctx, &DedicatedConn::CommandCb, tok,
                                    static_cast<int>(argv.size()), argv.data(),
                                    lens.data()) != REDIS_OK) {
            dispatched->store(false, std::memory_order_release);
            delete tok;
            timer->Cancel();
            pending->Fail(WithDispatchState(
                absl::UnavailableError("Could not queue dedicated Redis command"),
                DispatchState::kNotSubmitted));
            return;
          }
          TryImmediateFlush(self->ctx);
        },
        this);
    if (!st.ok()) {
      timer->Cancel();
      pending->Fail(
          WithDispatchState(std::move(st), DispatchState::kNotSubmitted));
    }
    return fut;
  }

  void FailOnLoop(absl::Status status) {
    connect_timer.Cancel();
    ready.Fail(std::move(status));
    if (!closed) {
      closed = true;
      if (ctx != nullptr) {
        redisAsyncContext* c = ctx;
        ctx = nullptr;
        redisAsyncFree(c);
      } else {
        ReleaseSlotOnce();
      }
    }
  }

  void CloseAsync() {
    if (close_requested.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    connect_timer.Cancel();
    auto st = RedisIoLoop::Instance().Post(
        [self = shared_from_this()] {
          if (self->closed) {
            self->ReleaseSlotOnce();
            return;
          }
          self->closed = true;
          if (self->ctx != nullptr) {
            redisAsyncContext* c = self->ctx;
            self->ctx = nullptr;
            redisAsyncFree(c);
          } else {
            self->ReleaseSlotOnce();
          }
        },
        this);
    if (!st.ok()) {
      ReleaseSlotOnce();
    }
  }

  ClientOptions options;
  std::shared_ptr<SharedSslContext> ssl_ctx;
  std::string role_suffix;
  size_t max_reply_bytes = 64 * 1024 * 1024;
  std::function<void()> on_release_slot;
  std::atomic<bool> slot_released{false};
  std::atomic<bool> close_requested{false};
  PendingResult<a11::Unit> ready;
  thread::Timer connect_timer;
  std::shared_ptr<DedicatedConn> self_keepalive;

  // Confined to RedisIoLoop thread:
  redisAsyncContext* ctx = nullptr;
  bool closed = false;
};

// ---- Transaction::Impl ----

struct Transaction::Impl {
  std::shared_ptr<DedicatedConn> conn;
  std::atomic<bool> in_multi{false};
  std::atomic<bool> released{false};
  std::atomic<bool> queue_failed{false};

  void Release() {
    if (released.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    if (conn != nullptr) {
      conn->CloseAsync();
      conn.reset();
    }
  }

  ~Impl() { Release(); }
};

Transaction::~Transaction() {
  if (impl_ != nullptr) {
    impl_->Release();
  }
}

void Transaction::Release() {
  if (impl_ != nullptr) {
    impl_->Release();
  }
}

a11::Future<a11::Unit> Transaction::Watch(absl::Span<const Key> keys,
                                          absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("Redis transaction is already released"));
  }
  if (impl_->in_multi.load(std::memory_order_acquire)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("WATCH cannot be called inside MULTI"));
  }
  if (keys.empty()) {
    return a11::FailedFuture<a11::Unit>(
        absl::InvalidArgumentError("WATCH requires at least one key"));
  }
  std::vector<std::string> parts;
  parts.reserve(keys.size() + 1);
  parts.emplace_back("WATCH");
  for (const Key& k : keys) parts.emplace_back(k.bytes());
  return a11::Then(
      impl_->conn->RunCommand(std::move(parts), deadline,
                              /*disconnect_on_cancel_or_timeout=*/true),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<a11::Unit> {
        if (!r.ok()) return r.status();
        return a11::Unit{};
      });
}

a11::Future<a11::Unit> Transaction::Unwatch(absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("Redis transaction is already released"));
  }
  return a11::Then(
      impl_->conn->RunCommand({"UNWATCH"}, deadline, true),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<a11::Unit> {
        if (!r.ok()) return r.status();
        return a11::Unit{};
      });
}

a11::Future<Reply> Transaction::Command(std::vector<std::string> parts,
                                        absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<Reply>(
        absl::FailedPreconditionError("Redis transaction is already released"));
  }
  if (impl_->in_multi.load(std::memory_order_acquire)) {
    return a11::FailedFuture<Reply>(absl::FailedPreconditionError(
        "Use Transaction::Queue() after Multi()"));
  }
  const CommandDescriptor desc = ClassifyCommand(parts);
  if (desc.blocking || desc.mutates_connection) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::FailedPreconditionError(
            "Blocking/connection-mutating command forbidden in Transaction"),
        DispatchState::kNotSubmitted));
  }
  return impl_->conn->RunCommand(std::move(parts), deadline, true);
}

a11::Future<a11::Unit> Transaction::Multi(absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("Redis transaction is already released"));
  }
  if (impl_->in_multi.exchange(true, std::memory_order_acq_rel)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("MULTI is already active"));
  }
  impl_->queue_failed.store(false, std::memory_order_release);
  return a11::Then(
      impl_->conn->RunCommand({"MULTI"}, deadline, true),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<a11::Unit> {
        if (!r.ok()) return r.status();
        return a11::Unit{};
      });
}

a11::Future<a11::Unit> Transaction::Queue(EncodedCommand cmd,
                                          absl::Time deadline) {
  if (!cmd.ok()) {
    return a11::FailedFuture<a11::Unit>(
        WithDispatchState(cmd.build_error, DispatchState::kNotSubmitted));
  }
  std::vector<std::string> parts(cmd.parts.begin(), cmd.parts.end());
  return QueueRaw(std::move(parts), deadline);
}

a11::Future<a11::Unit> Transaction::QueueRaw(std::vector<std::string> parts,
                                             absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("Redis transaction is already released"));
  }
  if (!impl_->in_multi.load(std::memory_order_acquire)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("Call Multi() before Queue()"));
  }
  const CommandDescriptor desc = ClassifyCommand(parts);
  if (desc.blocking || desc.mutates_connection) {
    return a11::FailedFuture<a11::Unit>(WithDispatchState(
        absl::FailedPreconditionError(
            "Blocking/connection-mutating command cannot be queued in MULTI"),
        DispatchState::kNotSubmitted));
  }
  auto impl_ptr = impl_;
  return a11::Then(
      impl_->conn->RunCommand(std::move(parts), deadline, true),
      [impl_ptr](const absl::StatusOr<Reply>& r) -> absl::StatusOr<a11::Unit> {
        if (!r.ok()) {
          impl_ptr->queue_failed.store(true, std::memory_order_release);
          return r.status();
        }
        auto sv = r->AsStringView();
        if (!sv.ok() || !absl::EqualsIgnoreCase(*sv, "QUEUED")) {
          impl_ptr->queue_failed.store(true, std::memory_order_release);
          return absl::FailedPreconditionError(
              "Redis did not acknowledge MULTI queued command");
        }
        return a11::Unit{};
      });
}

a11::Future<ExecResult> Transaction::Exec(absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<ExecResult>(
        absl::FailedPreconditionError("Redis transaction is already released"));
  }
  if (!impl_->in_multi.exchange(false, std::memory_order_acq_rel)) {
    return a11::FailedFuture<ExecResult>(
        absl::FailedPreconditionError("EXEC called without an active MULTI"));
  }
  return a11::Then(
      impl_->conn->RunCommand({"EXEC"}, deadline, true),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<ExecResult> {
        if (!r.ok()) return r.status();
        ExecResult res;
        if (r->is_null()) {
          res.aborted = true;
          return res;
        }
        auto elems = r->AsElements();
        if (!elems.ok()) {
          return absl::DataLossError(
              "Redis EXEC reply was neither null nor an array");
        }
        res.results.reserve((*elems)->size());
        for (const Reply& child : **elems) {
          if (child.is_error()) {
            res.results.push_back(WithDispatchState(child.ErrorAsStatus(),
                                                    DispatchState::kCompleted));
          } else {
            res.results.push_back(child);
          }
        }
        return res;
      });
}

a11::Future<a11::Unit> Transaction::Discard(absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<a11::Unit>(
        absl::FailedPreconditionError("Redis transaction is already released"));
  }
  if (!impl_->in_multi.exchange(false, std::memory_order_acq_rel)) {
    return a11::ReadyFuture(a11::Unit{});
  }
  return a11::Then(
      impl_->conn->RunCommand({"DISCARD"}, deadline, true),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<a11::Unit> {
        if (!r.ok()) return r.status();
        return a11::Unit{};
      });
}

// ---- BlockingLease::Impl ----

struct BlockingLease::Impl {
  std::shared_ptr<DedicatedConn> conn;
  std::atomic<bool> released{false};

  void Release() {
    if (released.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    if (conn != nullptr) {
      conn->CloseAsync();
      conn.reset();
    }
  }

  ~Impl() { Release(); }
};

BlockingLease::~BlockingLease() {
  if (impl_ != nullptr) {
    impl_->Release();
  }
}

void BlockingLease::Release() {
  if (impl_ != nullptr) {
    impl_->Release();
  }
}

a11::Future<Reply> BlockingLease::Command(std::vector<std::string> parts,
                                          absl::Time deadline) {
  if (impl_ == nullptr || impl_->released.load(std::memory_order_acquire)) {
    return a11::FailedFuture<Reply>(
        absl::FailedPreconditionError("Redis BlockingLease is released"));
  }
  const CommandDescriptor desc = ClassifyCommand(parts);
  if (desc.mutates_connection) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::FailedPreconditionError(
            "Connection-mutating command forbidden on BlockingLease"),
        DispatchState::kNotSubmitted));
  }
  // If cancelled or timed out while blocked, disconnect to free server slot.
  return impl_->conn->RunCommand(std::move(parts), deadline,
                                 /*disconnect_on_cancel_or_timeout=*/true);
}

// ---- Client::Impl ----

struct Client::Impl : public std::enable_shared_from_this<Client::Impl> {
  struct IoShard;

  struct SubConnTag {
    std::shared_ptr<Client::Impl> impl;
    std::uint64_t generation = 0;
  };

  struct SubInitToken {
    std::shared_ptr<Impl> impl;
    std::uint64_t generation = 0;
    size_t command_index = 0;
  };

  struct Channel {
    bool is_pattern = false;
    bool command_sent = false;
    bool subscribed = false;
    bool unsubscribing = false;
    bool unsubscribe_after_ack = false;
    std::vector<std::weak_ptr<Subscription::State>> listeners;
  };

  struct LeaseWaiter {
    a11::Promise<a11::Unit> promise;
    absl::Time deadline;
    std::atomic<bool> done{false};
    thread::Timer timer;
  };

  ClientOptions options;
  std::shared_ptr<SharedSslContext> ssl_ctx;
  a11::Promise<a11::Unit> ready_promise;
  a11::Future<a11::Unit> ready;
  std::shared_ptr<Impl> self_keepalive;
  std::atomic<bool> close_requested{false};
  std::atomic<bool> ready_completed{false};
  std::atomic<size_t> ready_components{0};
  std::atomic<bool> terminal_triggered{false};
  mutable thread::Mutex terminal_mu;
  std::optional<absl::Status> terminal_status ABSL_GUARDED_BY(terminal_mu);
  thread::Mutex join_mu;
  AtomicMetrics global_metrics;

  // Sharded command I/O engines (size == options.io_threads).
  // When io_threads == 1, shards[0] runs on RedisIoLoop::Instance().
  // When io_threads > 1, each shard runs its own dedicated uv_loop_t thread.
  std::vector<std::unique_ptr<IoShard>> shards;

  // Bounded pool accounting for BlockingLease & Transaction leases:
  thread::Mutex lease_mu;
  size_t active_blocking ABSL_GUARDED_BY(lease_mu) = 0;
  size_t active_transactions ABSL_GUARDED_BY(lease_mu) = 0;
  std::deque<std::shared_ptr<LeaseWaiter>> blocking_waiters
      ABSL_GUARDED_BY(lease_mu);
  std::deque<std::shared_ptr<LeaseWaiter>> tx_waiters ABSL_GUARDED_BY(lease_mu);

  // Subscriber connection state (confined to RedisIoLoop::Instance() thread):
  redisAsyncContext* subscriber_context = nullptr;
  std::uint64_t subscriber_generation = 0;
  bool subscriber_initialized = false;
  bool subscriber_ever_connected = false;
  bool subscriber_counted_ready = false;
  bool subscriber_closing = false;
  int subscriber_reconnect_attempts = 0;
  std::uint64_t next_subscriber_generation = 1;
  uv_timer_t* subscriber_connect_timer = nullptr;
  uv_timer_t* subscriber_keepalive_timer = nullptr;
  uv_timer_t* subscriber_reconnect_timer = nullptr;

  absl::flat_hash_map<std::string, Channel> channels;
  absl::flat_hash_map<std::string, Channel> patterns;
  std::mt19937_64 subscriber_rng{0xA11ED15ULL};

  explicit Impl(ClientOptions client_options,
                std::shared_ptr<SharedSslContext> ssl)
      : options(std::move(client_options)),
        ssl_ctx(std::move(ssl)),
        ready(ready_promise.future()) {}

  ~Impl();

  [[nodiscard]] bool IsReadyCompleted() const noexcept {
    return ready_completed.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool IsTerminallyFailed() const noexcept {
    return terminal_triggered.load(std::memory_order_acquire);
  }

  [[nodiscard]] absl::Status GetTerminalStatusOrCancelled() const {
    thread::MutexLock lock(&terminal_mu);
    if (terminal_status.has_value()) {
      return *terminal_status;
    }
    return absl::CancelledError("Redis client is closing");
  }

  void OnComponentReady() {
    if (IsTerminallyFailed() ||
        close_requested.load(std::memory_order_acquire)) {
      return;
    }
    const size_t target = shards.size() + 1;
    if (ready_components.fetch_add(1, std::memory_order_acq_rel) + 1 >=
        target) {
      if (!ready_completed.exchange(true, std::memory_order_acq_rel)) {
        ready_promise.SetValue(a11::Unit{}).IgnoreError();
      }
    }
  }

  // Implemented after IoShard definition:
  absl::Status Start();
  IoShard* PickShard(bool pin_to_shard_zero) const noexcept;
  ClientMetrics SnapshotMetrics() const;
  void TriggerTerminalFailure(absl::Status status);
  absl::Status RequestClose(bool join_dedicated);
  void JoinDedicatedShards();
  void MaybeReleaseOnSharedLoop();

  // ---- Subscriber Connection Lifecycle (on RedisIoLoop::Instance()) ----

  void StartSubscriberOnLoop() {
    if (subscriber_closing || IsTerminallyFailed()) {
      MaybeReleaseOnSharedLoop();
      return;
    }
    if (subscriber_keepalive_timer == nullptr) {
      subscriber_keepalive_timer = new uv_timer_t();
      subscriber_keepalive_timer->data = this;
      if (uv_timer_init(RedisIoLoop::Instance().loop(),
                        subscriber_keepalive_timer) != 0) {
        delete subscriber_keepalive_timer;
        subscriber_keepalive_timer = nullptr;
      } else {
        constexpr uint64_t kKeepaliveMs = 30000;
        uv_timer_start(subscriber_keepalive_timer,
                       &Impl::SubscriberKeepaliveTimerCb, kKeepaliveMs,
                       kKeepaliveMs);
      }
    }
    if (subscriber_connect_timer == nullptr) {
      subscriber_connect_timer = new uv_timer_t();
      subscriber_connect_timer->data = this;
      if (uv_timer_init(RedisIoLoop::Instance().loop(),
                        subscriber_connect_timer) != 0) {
        delete subscriber_connect_timer;
        subscriber_connect_timer = nullptr;
      }
    }
    ConnectSubscriber();
  }

  void ArmSubscriberConnectTimer() {
    if (subscriber_connect_timer == nullptr || subscriber_closing ||
        IsTerminallyFailed()) {
      return;
    }
    const uint64_t delay_ms = static_cast<uint64_t>(std::max<int64_t>(
        1, absl::ToInt64Milliseconds(options.connect_timeout)));
    uv_timer_start(subscriber_connect_timer, &Impl::SubscriberConnectTimeoutCb,
                   delay_ms, 0);
  }

  void DisarmSubscriberConnectTimer() {
    if (subscriber_connect_timer != nullptr) {
      uv_timer_stop(subscriber_connect_timer);
    }
  }

  static void SubscriberConnectTimeoutCb(uv_timer_t* handle) {
    auto* impl = static_cast<Impl*>(handle->data);
    if (impl == nullptr || impl->subscriber_closing ||
        impl->IsTerminallyFailed()) {
      return;
    }
    if (impl->subscriber_context != nullptr && !impl->subscriber_initialized) {
      impl->global_metrics.timeouts_connect.fetch_add(
          1, std::memory_order_relaxed);
      impl->HandleSubscriberDisconnect(absl::DeadlineExceededError(
          "Redis subscriber connection timed out during connect/TLS/init"));
    }
  }

  void ConnectSubscriber() {
    if (subscriber_closing || IsTerminallyFailed()) return;
    subscriber_generation = next_subscriber_generation++;
    subscriber_initialized = false;
    auto* tag = new SubConnTag{
        .impl = shared_from_this(),
        .generation = subscriber_generation,
    };
    auto ctx_or = CreateRedisAsyncContext(
        options, ssl_ctx, RedisIoLoop::Instance().loop(), options.host,
        options.port, tag, &Impl::SubConnectCb, &Impl::SubDisconnectCb);
    if (!ctx_or.ok()) {
      delete tag;
      HandleSubscriberDisconnect(ctx_or.status());
      return;
    }
    subscriber_context = *ctx_or;
    ArmSubscriberConnectTimer();
  }

  static void SubConnectCb(const redisAsyncContext* context, int status) {
    auto* tag = static_cast<SubConnTag*>(context->data);
    if (tag == nullptr || tag->impl == nullptr) return;
    tag->impl->OnSubConnect(const_cast<redisAsyncContext*>(context), tag,
                            status);
  }

  static void SubDisconnectCb(const redisAsyncContext* context, int status) {
    auto* tag = static_cast<SubConnTag*>(context->data);
    if (tag == nullptr || tag->impl == nullptr) {
      delete tag;
      return;
    }
    std::unique_ptr<SubConnTag> owned(tag);
    owned->impl->OnSubDisconnect(const_cast<redisAsyncContext*>(context),
                                 owned.get(), status);
  }

  void OnSubConnect(redisAsyncContext* context, SubConnTag* tag, int status) {
    if (subscriber_closing || IsTerminallyFailed()) return;
    if (tag->generation != subscriber_generation) return;
    if (status != REDIS_OK) {
      const std::string detail =
          context->errstr == nullptr ? "connection failed" : context->errstr;
      absl::Status err = absl::UnavailableError(absl::StrCat(
          "Could not connect to Redis at ", options.host, ":", options.port,
          ": ", detail));
      if (auto* priv = static_cast<OpenSslPriv*>(context->c.privctx);
          options.tls && priv != nullptr && priv->verify_failed) {
        err = absl::UnauthenticatedError(detail);
      }
      HandleSubscriberDisconnect(std::move(err));
      return;
    }
    SendSubInitialization(context, tag->generation, 0);
  }

  void OnSubDisconnect(redisAsyncContext* context, SubConnTag* tag,
                       int status) {
    const std::string detail =
        (status == REDIS_OK || context->errstr == nullptr) ? "connection closed"
                                                           : context->errstr;
    absl::Status err = absl::UnavailableError(
        absl::StrCat("Disconnected from Redis: ", detail));
    if (auto* priv = static_cast<OpenSslPriv*>(context->c.privctx);
        options.tls && priv != nullptr && priv->verify_failed) {
      err = absl::UnauthenticatedError(detail);
    }
    if (tag->generation == subscriber_generation &&
        subscriber_context == context) {
      subscriber_context = nullptr;
      subscriber_initialized = false;
      DisarmSubscriberConnectTimer();
      if (!subscriber_closing && !IsTerminallyFailed()) {
        HandleSubscriberDisconnect(std::move(err));
      }
    }
    MaybeReleaseOnSharedLoop();
  }

  static void SubInitCb(redisAsyncContext* context, void* hiredis_reply,
                        void* private_data) {
    std::unique_ptr<SubInitToken> token(
        static_cast<SubInitToken*>(private_data));
    if (token == nullptr || token->impl == nullptr) return;
    Impl* impl = token->impl.get();
    if (impl->subscriber_closing || impl->IsTerminallyFailed()) return;
    if (token->generation != impl->subscriber_generation ||
        context != impl->subscriber_context) {
      return;
    }
    if (hiredis_reply == nullptr) {
      const std::string detail =
          context == nullptr || context->errstr == nullptr ? "connection closed"
                                                           : context->errstr;
      absl::Status err = absl::UnavailableError(
          absl::StrCat("Redis initialization failed: ", detail));
      if (context != nullptr) {
        if (auto* priv = static_cast<OpenSslPriv*>(context->c.privctx);
            impl->options.tls && priv != nullptr && priv->verify_failed) {
          err = absl::UnauthenticatedError(detail);
        }
      }
      impl->HandleSubscriberDisconnect(std::move(err));
      return;
    }
    auto parsed = ParseReply(static_cast<const redisReply*>(hiredis_reply),
                             impl->options.max_reply_bytes);
    if (!parsed.ok()) {
      if (IsPermanentFailure(parsed.status())) {
        impl->TriggerTerminalFailure(parsed.status());
      } else {
        impl->HandleSubscriberDisconnect(parsed.status());
      }
      return;
    }
    impl->SendSubInitialization(context, token->generation,
                                token->command_index + 1);
  }

  void SendSubInitialization(redisAsyncContext* context,
                             std::uint64_t generation, size_t command_index) {
    if (subscriber_closing || IsTerminallyFailed()) return;
    const auto commands = BuildInitCommands(options, "-subscriber");
    if (command_index == commands.size()) {
      subscriber_initialized = true;
      DisarmSubscriberConnectTimer();
      subscriber_reconnect_attempts = 0;
      const bool was_reconnect = subscriber_ever_connected;
      subscriber_ever_connected = true;
      if (!subscriber_counted_ready) {
        subscriber_counted_ready = true;
        OnComponentReady();
      }
      ResubscribeAll(was_reconnect);
      return;
    }
    const auto& parts = commands[command_index];
    std::array<const char*, 16> stack_argv;
    std::array<size_t, 16> stack_lens;
    std::vector<const char*> heap_argv;
    std::vector<size_t> heap_lens;
    const char** argv_ptr = stack_argv.data();
    size_t* lens_ptr = stack_lens.data();
    if (parts.size() > stack_argv.size()) {
      heap_argv.resize(parts.size());
      heap_lens.resize(parts.size());
      argv_ptr = heap_argv.data();
      lens_ptr = heap_lens.data();
    }
    for (size_t i = 0; i < parts.size(); ++i) {
      argv_ptr[i] = parts[i].data();
      lens_ptr[i] = parts[i].size();
    }
    auto* token = new SubInitToken{
        .impl = shared_from_this(),
        .generation = generation,
        .command_index = command_index,
    };
    if (redisAsyncCommandArgv(context, &Impl::SubInitCb, token,
                              static_cast<int>(parts.size()), argv_ptr,
                              lens_ptr) != REDIS_OK) {
      delete token;
      TriggerTerminalFailure(
          absl::UnavailableError("Could not queue Redis initialization"));
      return;
    }
    TryImmediateFlush(context);
  }

  void HandleSubscriberDisconnect(absl::Status err) {
    auto pin = shared_from_this();
    DisarmSubscriberConnectTimer();
    if (subscriber_context != nullptr) {
      redisAsyncContext* c = subscriber_context;
      subscriber_context = nullptr;
      subscriber_initialized = false;
      if ((c->c.flags & REDIS_FREEING) == 0) {
        redisAsyncFree(c);
      }
    } else {
      subscriber_initialized = false;
    }
    if (subscriber_closing || IsTerminallyFailed()) return;
    if (IsPermanentFailure(err) || !options.auto_reconnect ||
        !IsReadyCompleted()) {
      TriggerTerminalFailure(std::move(err));
      return;
    }
    for (auto& [name, ch] : channels) {
      (void)name;
      ch.command_sent = false;
      ch.subscribed = false;
      ch.unsubscribing = false;
    }
    for (auto& [name, ch] : patterns) {
      (void)name;
      ch.command_sent = false;
      ch.subscribed = false;
      ch.unsubscribing = false;
    }
    global_metrics.reconnects.fetch_add(1, std::memory_order_relaxed);
    ScheduleSubscriberReconnect();
  }

  void ScheduleSubscriberReconnect() {
    if (subscriber_closing || IsTerminallyFailed() ||
        subscriber_reconnect_timer != nullptr) {
      return;
    }
    const uint64_t delay_ms = ComputeBackoffMs(
        options, subscriber_reconnect_attempts++, subscriber_rng);
    auto* t = new uv_timer_t();
    t->data = this;
    if (uv_timer_init(RedisIoLoop::Instance().loop(), t) != 0) {
      delete t;
      return;
    }
    subscriber_reconnect_timer = t;
    uv_timer_start(
        t,
        [](uv_timer_t* handle) {
          auto* impl = static_cast<Impl*>(handle->data);
          if (impl == nullptr) return;
          impl->subscriber_reconnect_timer = nullptr;
          handle->data = nullptr;
          uv_timer_stop(handle);
          uv_close(reinterpret_cast<uv_handle_t*>(handle), [](uv_handle_t* h) {
            delete reinterpret_cast<uv_timer_t*>(h);
          });
          if (!impl->subscriber_closing && !impl->IsTerminallyFailed()) {
            impl->ConnectSubscriber();
          }
        },
        delay_ms, 0);
  }

  static void KeepaliveSubCb(redisAsyncContext*, void*, void*) {}

  static void SubscriberKeepaliveTimerCb(uv_timer_t* handle) {
    auto* impl = static_cast<Impl*>(handle->data);
    if (impl == nullptr || impl->subscriber_closing ||
        impl->IsTerminallyFailed()) {
      return;
    }
    if (impl->subscriber_initialized && impl->subscriber_context != nullptr) {
      (void)redisAsyncCommand(impl->subscriber_context, &Impl::KeepaliveSubCb,
                              impl, "PING");
      TryImmediateFlush(impl->subscriber_context);
    }
  }

  // ---- Pub/Sub Management (Subscribe / PSubscribe / Reconnect Gap) ----

  static void PubSubCb(redisAsyncContext* context, void* hiredis_reply,
                       void* private_data) {
    auto* impl = static_cast<Impl*>(private_data);
    if (impl == nullptr) return;
    if (context != impl->subscriber_context) return;
    if (hiredis_reply == nullptr) {
      const std::string detail =
          (context == nullptr || context->errstr == nullptr)
              ? "connection closed"
              : context->errstr;
      impl->HandleSubscriberDisconnect(absl::UnavailableError(
          absl::StrCat("Redis subscription failed: ", detail)));
      return;
    }
    impl->OnPubSubReply(static_cast<const redisReply*>(hiredis_reply));
  }

  absl::flat_hash_map<std::string, Channel>& MapFor(bool is_pattern) {
    return is_pattern ? patterns : channels;
  }

  void RegisterSubscription(
      const std::shared_ptr<Subscription::State>& listener) {
    if (IsTerminallyFailed()) {
      listener->Fail(GetTerminalStatusOrCancelled());
      return;
    }
    if (subscriber_closing || close_requested.load(std::memory_order_acquire)) {
      listener->Fail(absl::CancelledError("Redis client is closing"));
      return;
    }
    auto& map = MapFor(listener->is_pattern);
    Channel& ch = map[listener->channel];
    ch.is_pattern = listener->is_pattern;
    ch.listeners.push_back(listener);
    if (ch.subscribed && !ch.unsubscribing) {
      listener->MarkReady();
      return;
    }
    if (subscriber_initialized && !ch.unsubscribing) {
      EnsureSubscribed(listener->channel, &ch);
    }
  }

  void EnsureSubscribed(std::string_view name, Channel* ch) {
    RemoveExpiredListeners(ch);
    if (ch->listeners.empty() || ch->command_sent || ch->subscribed ||
        ch->unsubscribing || subscriber_context == nullptr ||
        !subscriber_initialized) {
      return;
    }
    const std::string_view verb = ch->is_pattern ? "PSUBSCRIBE" : "SUBSCRIBE";
    std::array<const char*, 2> values = {verb.data(), name.data()};
    const std::array<size_t, 2> lengths = {verb.size(), name.size()};
    if (redisAsyncCommandArgv(subscriber_context, &Impl::PubSubCb, this, 2,
                              values.data(), lengths.data()) != REDIS_OK) {
      HandleSubscriberDisconnect(
          absl::UnavailableError("Could not queue Redis SUBSCRIBE"));
      return;
    }
    ch->command_sent = true;
    TryImmediateFlush(subscriber_context);
  }

  void ResubscribeAll(bool notify_gap) {
    for (auto& [name, ch] : channels) {
      RemoveExpiredListeners(&ch);
      if (ch.listeners.empty()) continue;
      if (notify_gap) {
        global_metrics.pubsub_gaps.fetch_add(1, std::memory_order_relaxed);
      }
      EnsureSubscribed(name, &ch);
    }
    for (auto& [name, ch] : patterns) {
      RemoveExpiredListeners(&ch);
      if (ch.listeners.empty()) continue;
      if (notify_gap) {
        global_metrics.pubsub_gaps.fetch_add(1, std::memory_order_relaxed);
      }
      EnsureSubscribed(name, &ch);
    }
  }

  void RemoveSubscription(std::string_view channel_name, bool is_pattern,
                          const Subscription::State* listener) {
    auto& map = MapFor(is_pattern);
    const auto found = map.find(channel_name);
    if (found == map.end()) return;
    Channel& ch = found->second;
    std::erase_if(ch.listeners,
                  [listener](const std::weak_ptr<Subscription::State>& weak) {
                    const auto candidate = weak.lock();
                    return candidate == nullptr || candidate.get() == listener;
                  });
    if (!ch.listeners.empty()) return;
    if (ch.subscribed && !ch.unsubscribing) {
      SendUnsubscribe(channel_name, &ch);
    } else if (ch.command_sent) {
      ch.unsubscribe_after_ack = true;
    } else if (!ch.unsubscribing) {
      map.erase(found);
    }
  }

  void SendUnsubscribe(std::string_view name, Channel* ch) {
    if (subscriber_context == nullptr || !subscriber_initialized) {
      ch->subscribed = false;
      ch->unsubscribing = false;
      return;
    }
    const std::string_view verb =
        ch->is_pattern ? "PUNSUBSCRIBE" : "UNSUBSCRIBE";
    std::array<const char*, 2> values = {verb.data(), name.data()};
    const std::array<size_t, 2> lengths = {verb.size(), name.size()};
    if (redisAsyncCommandArgv(subscriber_context, &Impl::PubSubCb, this, 2,
                              values.data(), lengths.data()) != REDIS_OK) {
      HandleSubscriberDisconnect(
          absl::UnavailableError("Could not queue Redis UNSUBSCRIBE"));
      return;
    }
    ch->subscribed = false;
    ch->unsubscribing = true;
    ch->unsubscribe_after_ack = false;
    TryImmediateFlush(subscriber_context);
  }

  static void RemoveExpiredListeners(Channel* ch) {
    std::erase_if(ch->listeners,
                  [](const std::weak_ptr<Subscription::State>& w) {
                    return w.expired();
                  });
  }

  void OnPubSubReply(const redisReply* hiredis_reply) {
    auto parsed = ParseReply(hiredis_reply, options.max_reply_bytes);
    if (!parsed.ok()) {
      HandleSubscriberDisconnect(parsed.status());
      return;
    }
    auto elements = parsed->AsElements();
    if (!elements.ok()) {
      if (parsed->AsStringView().ok()) return;  // RESP2 "PONG"
      HandleSubscriberDisconnect(
          absl::DataLossError("Malformed Redis Pub/Sub reply"));
      return;
    }
    if (!(*elements)->empty()) {
      auto first = (**elements)[0].AsStringView();
      if (first.ok() && absl::EqualsIgnoreCase(*first, "pong")) return;
    }
    if ((*elements)->size() < 3) {
      HandleSubscriberDisconnect(
          absl::DataLossError("Malformed Redis Pub/Sub reply"));
      return;
    }
    auto type = (**elements)[0].AsStringView();
    auto key_name = (**elements)[1].AsString();
    if (!type.ok() || !key_name.ok()) {
      HandleSubscriberDisconnect(
          absl::DataLossError("Redis Pub/Sub reply fields are not strings"));
      return;
    }

    const bool is_pat = (*type == "psubscribe" || *type == "punsubscribe" ||
                         *type == "pmessage");
    auto& map = MapFor(is_pat);
    const auto found = map.find(*key_name);
    if (found == map.end()) return;
    Channel& ch = found->second;
    RemoveExpiredListeners(&ch);

    if (*type == "subscribe" || *type == "psubscribe") {
      ch.command_sent = false;
      ch.subscribed = true;
      ch.unsubscribing = false;
      for (const auto& weak : ch.listeners) {
        if (auto listener = weak.lock()) {
          bool was_already_ready = false;
          {
            thread::MutexLock lock(&listener->mu);
            was_already_ready = listener->ready_completed;
          }
          listener->MarkReady();
          if (was_already_ready) {
            // Reconnected after a Pub/Sub gap: wake waiters to re-read state!
            listener->NotifyGap();
          }
        }
      }
      if (ch.listeners.empty() || ch.unsubscribe_after_ack) {
        SendUnsubscribe(*key_name, &ch);
      }
      return;
    }
    if (*type == "unsubscribe" || *type == "punsubscribe") {
      ch.command_sent = false;
      ch.subscribed = false;
      ch.unsubscribing = false;
      if (ch.listeners.empty()) {
        map.erase(found);
      } else {
        EnsureSubscribed(*key_name, &ch);
      }
      return;
    }
    if (*type == "message") {
      auto payload = (**elements)[2].AsStringView();
      const std::string_view msg = payload.ok() ? *payload : std::string_view{};
      for (const auto& weak : ch.listeners) {
        if (auto listener = weak.lock()) {
          listener->Notify(msg);
        }
      }
      return;
    }
    if (*type == "pmessage" && (*elements)->size() >= 4) {
      auto payload = (**elements)[3].AsStringView();
      const std::string_view msg = payload.ok() ? *payload : std::string_view{};
      for (const auto& weak : ch.listeners) {
        if (auto listener = weak.lock()) {
          listener->Notify(msg);
        }
      }
      return;
    }
  }

  // ---- Dedicated Lease Slot Management (Cooperative Wait on Exhaustion) ----

  a11::Future<a11::Unit> AcquireLeaseSlot(bool is_tx, absl::Time deadline) {
    const absl::Time effective =
        (deadline == absl::InfiniteFuture() &&
         options.command_timeout != absl::InfiniteDuration())
            ? (absl::Now() + options.command_timeout)
            : deadline;
    if (effective <= absl::Now()) {
      return a11::FailedFuture<a11::Unit>(WithDispatchState(
          absl::DeadlineExceededError("Redis lease acquisition timed out"),
          DispatchState::kNotSubmitted));
    }

    auto waiter = std::make_shared<LeaseWaiter>();
    waiter->deadline = effective;
    a11::Future<a11::Unit> fut = waiter->promise.future();

    bool acquired_now = false;
    {
      thread::MutexLock lock(&lease_mu);
      if (close_requested.load(std::memory_order_acquire)) {
        return a11::FailedFuture<a11::Unit>(
            absl::CancelledError("Redis client is closing"));
      }
      size_t& active = is_tx ? active_transactions : active_blocking;
      const size_t limit = is_tx ? options.max_transaction_connections
                                 : options.max_blocking_connections;
      if (active < limit) {
        ++active;
        acquired_now = true;
      } else {
        (is_tx ? tx_waiters : blocking_waiters).push_back(waiter);
      }
    }
    if (acquired_now) {
      if (is_tx) {
        global_metrics.active_transaction_connections.fetch_add(
            1, std::memory_order_relaxed);
      } else {
        global_metrics.active_blocking_connections.fetch_add(
            1, std::memory_order_relaxed);
      }
      waiter->promise.SetValue(a11::Unit{}).IgnoreError();
      return fut;
    }

    auto weak_self = weak_from_this();
    waiter->promise
        .SetCancellationCallback([weak_self, waiter, is_tx] {
          if (waiter->done.exchange(true, std::memory_order_acq_rel)) return;
          waiter->timer.Cancel();
          waiter->promise
              .SetStatus(WithDispatchState(
                  absl::CancelledError("Redis lease wait cancelled"),
                  DispatchState::kNotSubmitted))
              .IgnoreError();
          if (auto self = weak_self.lock()) {
            thread::MutexLock lock(&self->lease_mu);
            auto& q = is_tx ? self->tx_waiters : self->blocking_waiters;
            std::erase_if(q, [&](const auto& w) { return w == waiter; });
          }
        })
        .IgnoreError();

    if (effective != absl::InfiniteFuture()) {
      waiter->timer = thread::ScheduleAt(effective, [weak_self, waiter, is_tx] {
        if (waiter->done.exchange(true, std::memory_order_acq_rel)) return;
        waiter->promise
            .SetStatus(WithDispatchState(
                absl::ResourceExhaustedError(
                    "Redis dedicated connection pool exhausted before deadline"),
                DispatchState::kNotSubmitted))
            .IgnoreError();
        if (auto self = weak_self.lock()) {
          thread::MutexLock lock(&self->lease_mu);
          auto& q = is_tx ? self->tx_waiters : self->blocking_waiters;
          std::erase_if(q, [&](const auto& w) { return w == waiter; });
        }
      });
    }
    return fut;
  }

  void ReleaseLeaseSlot(bool is_tx) {
    std::shared_ptr<LeaseWaiter> next;
    {
      thread::MutexLock lock(&lease_mu);
      size_t& active = is_tx ? active_transactions : active_blocking;
      auto& q = is_tx ? tx_waiters : blocking_waiters;
      while (!q.empty()) {
        auto candidate = std::move(q.front());
        q.pop_front();
        if (!candidate->done.exchange(true, std::memory_order_acq_rel)) {
          next = std::move(candidate);
          break;
        }
      }
      if (next == nullptr) {
        if (active > 0) --active;
        if (is_tx) {
          global_metrics.active_transaction_connections.fetch_sub(
              1, std::memory_order_relaxed);
        } else {
          global_metrics.active_blocking_connections.fetch_sub(
              1, std::memory_order_relaxed);
        }
      }
    }
    if (next != nullptr) {
      next->timer.Cancel();
      next->promise.SetValue(a11::Unit{}).IgnoreError();
    }
  }

  // ---- Subscriber Terminal Close (on RedisIoLoop::Instance()) ----

  void CloseSubscriberOnLoop(const absl::Status& status) {
    auto pin = shared_from_this();
    if (subscriber_closing) {
      MaybeReleaseOnSharedLoop();
      return;
    }
    subscriber_closing = true;
    CloseUvTimer(&subscriber_keepalive_timer);
    CloseUvTimer(&subscriber_connect_timer);
    CloseUvTimer(&subscriber_reconnect_timer);
    auto fail_map = [&](absl::flat_hash_map<std::string, Channel>& m) {
      for (auto& [name, ch] : m) {
        (void)name;
        for (const auto& weak : ch.listeners) {
          if (auto listener = weak.lock()) {
            listener->Fail(status);
          }
        }
      }
      m.clear();
    };
    fail_map(channels);
    fail_map(patterns);
    if (subscriber_context != nullptr) {
      redisAsyncContext* ac = subscriber_context;
      subscriber_context = nullptr;
      subscriber_initialized = false;
      if ((ac->c.flags & REDIS_FREEING) == 0) {
        redisAsyncFree(ac);
      }
    }
    MaybeReleaseOnSharedLoop();
  }
};

// ---- Sharded Command I/O Engine (1 per io_thread) ----

struct alignas(64) Client::Impl::IoShard {
  struct CommandConn {
    std::string endpoint_key;  // "host:port"
    std::string host;
    int port = 6379;
    std::uint64_t generation = 0;
    redisAsyncContext* ctx = nullptr;
    bool initialized = false;
    bool connecting = false;
    absl::Time connect_deadline = absl::InfiniteFuture();
    int reconnect_attempts = 0;
    uv_timer_t* reconnect_timer = nullptr;
    std::vector<std::shared_ptr<CommandRequest>> pending_init_queue;
  };

  struct ConnTag {
    std::shared_ptr<Client::Impl> impl;
    IoShard* shard = nullptr;
    std::uint64_t generation = 0;
    std::string endpoint_key;
    size_t pool_index = 0;
  };

  struct InitToken {
    std::shared_ptr<Client::Impl> impl;
    IoShard* shard = nullptr;
    std::uint64_t generation = 0;
    std::string endpoint_key;
    size_t pool_index = 0;
    size_t command_index = 0;
  };

  struct CommandToken {
    IoShard* shard = nullptr;
    std::shared_ptr<CommandRequest> request;
    std::uint64_t generation = 0;
    bool is_asking_prefix = false;
  };

  struct ReconnectCtx {
    IoShard* shard = nullptr;
    CommandConn* conn = nullptr;
    size_t pool_index = 0;
  };

  Client::Impl* owner = nullptr;
  size_t shard_index = 0;
  bool owns_loop = false;
  size_t conn_count = 1;
  size_t max_pending_commands = 16384;
  size_t max_pending_bytes = 64 * 1024 * 1024;

  uv_loop_t owned_loop{};
  bool owned_loop_initialized = false;
  uv_loop_t* loop = nullptr;
  std::thread loop_thread;

  // Per-shard MPSC coalesced submission channel (own cache line):
  alignas(64) thread::Mutex incoming_mu;
  std::vector<std::shared_ptr<CommandRequest>> incoming
      ABSL_GUARDED_BY(incoming_mu);
  bool async_ready ABSL_GUARDED_BY(incoming_mu) = false;
  bool wakeup_pending ABSL_GUARDED_BY(incoming_mu) = false;
  bool close_signaled ABSL_GUARDED_BY(incoming_mu) = false;
  bool shard_stopped ABSL_GUARDED_BY(incoming_mu) = false;
  absl::Status close_status ABSL_GUARDED_BY(incoming_mu);
  uv_async_t* submit_async = nullptr;

  // Cache-line-padded per-shard metrics:
  alignas(64) ShardMetrics metrics;

  // Confined strictly to this shard's loop thread:
  std::vector<std::shared_ptr<CommandRequest>> drain_scratch;
  std::vector<std::unique_ptr<CommandConn>> primary_pool;
  size_t rr_cursor = 0;
  absl::flat_hash_map<std::string, std::unique_ptr<CommandConn>> cluster_nodes;
  std::array<std::string, kClusterSlotCount> slot_endpoints;
  uv_timer_t* keepalive_timer = nullptr;
  uv_timer_t* deadline_timer = nullptr;
  absl::Time next_timer_fire = absl::InfiniteFuture();
  std::uint64_t next_generation = 1;
  std::uint64_t next_deadline_seq = 1;
  bool shard_ready = false;
  bool closing = false;
  std::optional<absl::Status> terminal_status;
  std::vector<std::shared_ptr<CommandRequest>> pre_ready_queue;
  std::priority_queue<DeadlineEntry, std::vector<DeadlineEntry>,
                      std::greater<DeadlineEntry>>
      deadline_heap;
  std::vector<CommandToken*> token_pool;
  std::mt19937_64 rng;

  IoShard(Client::Impl* impl_owner, size_t idx, bool dedicated_loop,
          size_t conns, size_t max_cmds, size_t max_bytes)
      : owner(impl_owner),
        shard_index(idx),
        owns_loop(dedicated_loop),
        conn_count(conns),
        max_pending_commands(max_cmds),
        max_pending_bytes(max_bytes),
        rng(0xA11ED15ULL ^ (static_cast<std::uint64_t>(idx) * 0x9E3779B97F4A7C15ULL)) {
    drain_scratch.reserve(128);
    token_pool.reserve(256);
  }

  ~IoShard() {
    for (CommandToken* tok : token_pool) {
      delete tok;
    }
    token_pool.clear();
  }

  static IoShard*& CurrentDedicatedShard() {
    thread_local IoShard* current = nullptr;
    return current;
  }

  [[nodiscard]] bool IsShardLoopThread() const noexcept {
    if (owns_loop) {
      return CurrentDedicatedShard() == this;
    }
    return RedisIoLoop::Instance().IsLoopThread();
  }

  CommandToken* AllocToken() {
    if (!token_pool.empty()) {
      CommandToken* tok = token_pool.back();
      token_pool.pop_back();
      return tok;
    }
    return new CommandToken();
  }

  void FreeToken(CommandToken* tok) {
    if (tok == nullptr) return;
    tok->request.reset();
    tok->shard = nullptr;
    tok->is_asking_prefix = false;
    if (token_pool.size() < 4096) {
      token_pool.push_back(tok);
    } else {
      delete tok;
    }
  }

  absl::Status StartDedicated(std::shared_ptr<Client::Impl> keepalive) {
    const int rc = uv_loop_init(&owned_loop);
    if (rc != 0) {
      return absl::InternalError(
          absl::StrCat("uv_loop_init failed for Redis shard: ", uv_strerror(rc)));
    }
    owned_loop_initialized = true;
    loop = &owned_loop;
    submit_async = new uv_async_t();
    submit_async->data = this;
    const int arc = uv_async_init(loop, submit_async, &IoShard::SubmitAsyncCb);
    if (arc != 0) {
      delete submit_async;
      submit_async = nullptr;
      (void)uv_loop_close(&owned_loop);
      owned_loop_initialized = false;
      loop = nullptr;
      return absl::InternalError(absl::StrCat(
          "uv_async_init failed for Redis shard: ", uv_strerror(arc)));
    }
    {
      thread::MutexLock lock(&incoming_mu);
      async_ready = true;
    }
    loop_thread = std::thread(
        [this, ka = std::move(keepalive)]() mutable {
          RunDedicatedLoop(std::move(ka));
        });
    return absl::OkStatus();
  }

  void StartOnSharedLoop() {
    loop = RedisIoLoop::Instance().loop();
    bool already_closing = false;
    absl::Status err;
    {
      thread::MutexLock lock(&incoming_mu);
      if (close_signaled) {
        already_closing = true;
        err = close_status;
      }
    }
    if (already_closing) {
      CloseOnLoop(err.ok() ? absl::CancelledError("Redis client was closed")
                           : err);
      return;
    }
    submit_async = new uv_async_t();
    submit_async->data = this;
    if (uv_async_init(loop, submit_async, &IoShard::SubmitAsyncCb) != 0) {
      delete submit_async;
      submit_async = nullptr;
      owner->TriggerTerminalFailure(
          absl::InternalError("uv_async_init failed for Redis command shard"));
      return;
    }
    {
      thread::MutexLock lock(&incoming_mu);
      async_ready = true;
    }
    StartOnLoop();
    DrainIncoming();
  }

  void RunDedicatedLoop(std::shared_ptr<Client::Impl> keepalive) {
    CurrentDedicatedShard() = this;
    bool already_closing = false;
    absl::Status err;
    {
      thread::MutexLock lock(&incoming_mu);
      if (close_signaled) {
        already_closing = true;
        err = close_status;
      }
    }
    if (already_closing) {
      CloseOnLoop(err.ok() ? absl::CancelledError("Redis client was closed")
                           : err);
    } else {
      StartOnLoop();
      DrainIncoming();
    }
    uv_run(&owned_loop, UV_RUN_DEFAULT);
    // Defensive walk so uv_loop_close never sees a lingering open handle.
    uv_walk(
        &owned_loop,
        [](uv_handle_t* h, void*) {
          if (!uv_is_closing(h)) {
            uv_close(h, nullptr);
          }
        },
        nullptr);
    uv_run(&owned_loop, UV_RUN_DEFAULT);
    (void)uv_loop_close(&owned_loop);
    owned_loop_initialized = false;
    loop = nullptr;
    CurrentDedicatedShard() = nullptr;
    keepalive.reset();
  }

  void StartOnLoop() {
    if (closing || terminal_status.has_value()) {
      return;
    }
    InitTimers();
    primary_pool.reserve(conn_count);
    const std::string ep = EndpointKey(owner->options.host, owner->options.port);
    for (size_t i = 0; i < conn_count; ++i) {
      auto conn = std::make_unique<CommandConn>();
      conn->endpoint_key = ep;
      conn->host = owner->options.host;
      conn->port = owner->options.port;
      ConnectCommandConn(conn.get(), /*pool_index=*/i);
      primary_pool.push_back(std::move(conn));
    }
    ArmDeadlineTimer();
  }

  void InitTimers() {
    if (deadline_timer == nullptr) {
      deadline_timer = new uv_timer_t();
      deadline_timer->data = this;
      if (uv_timer_init(loop, deadline_timer) != 0) {
        delete deadline_timer;
        deadline_timer = nullptr;
      }
    }
    if (keepalive_timer == nullptr) {
      keepalive_timer = new uv_timer_t();
      keepalive_timer->data = this;
      if (uv_timer_init(loop, keepalive_timer) != 0) {
        delete keepalive_timer;
        keepalive_timer = nullptr;
      } else {
        constexpr uint64_t kKeepaliveMs = 30000;
        uv_timer_start(keepalive_timer, &IoShard::KeepaliveTimerCb,
                       kKeepaliveMs, kKeepaliveMs);
      }
    }
  }

  void StopAllTimers() {
    CloseUvTimer(&keepalive_timer);
    CloseUvTimer(&deadline_timer);
    for (auto& c : primary_pool) {
      CloseUvTimer(&c->reconnect_timer);
    }
    for (auto& [k, c] : cluster_nodes) {
      (void)k;
      CloseUvTimer(&c->reconnect_timer);
    }
    next_timer_fire = absl::InfiniteFuture();
  }

  // ---- Coalesced Submission API (Callable from ANY thread/fiber!) ----

  void ReleaseRequestAccounting(const std::shared_ptr<CommandRequest>& req) {
    if (req->pipeline_accounted && req->pipeline_batch != nullptr) {
      req->pipeline_accounted = false;
      if (req->pipeline_batch->admitted_remaining.fetch_sub(
              1, std::memory_order_acq_rel) == 1) {
        metrics.pending_bytes.fetch_sub(req->pipeline_batch->admitted_bytes,
                                        std::memory_order_relaxed);
        metrics.pending_commands.fetch_sub(
            req->pipeline_batch->admitted_commands, std::memory_order_relaxed);
      }
      return;
    }
    if (req->bytes_accounted > 0) {
      metrics.pending_bytes.fetch_sub(req->bytes_accounted,
                                      std::memory_order_relaxed);
      metrics.pending_commands.fetch_sub(1, std::memory_order_relaxed);
      req->bytes_accounted = 0;
    }
  }

  void SubmitSingle(std::shared_ptr<CommandRequest> req) {
    if (IsShardLoopThread()) {
      EnqueueOnLoop(std::move(req), absl::Now(), /*flush_now=*/true);
      return;
    }
    absl::Status rejected;
    bool ok = false;
    {
      thread::MutexLock lock(&incoming_mu);
      if (!close_signaled && !shard_stopped) {
        incoming.push_back(std::move(req));
        ok = true;
        if (async_ready && !wakeup_pending) {
          wakeup_pending = true;
          uv_async_send(submit_async);
        }
      } else {
        rejected = close_status.ok()
                       ? absl::CancelledError("Redis client is closing")
                       : close_status;
      }
    }
    if (!ok) {
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(std::move(rejected),
                                  DispatchState::kNotSubmitted));
    }
  }

  void SubmitBatch(absl::Span<std::shared_ptr<CommandRequest>> batch) {
    if (batch.empty()) return;
    if (IsShardLoopThread()) {
      PruneDeadlineHeapTop();
      const absl::Time now = absl::Now();
      for (auto& req : batch) {
        EnqueueOnLoop(std::move(req), now, /*flush_now=*/false,
                      /*prune_heap=*/false);
      }
      if (shard_ready && !closing && !terminal_status.has_value()) {
        FlushAllReadyConns();
      }
      return;
    }
    absl::Status rejected;
    bool ok = false;
    {
      thread::MutexLock lock(&incoming_mu);
      if (!close_signaled && !shard_stopped) {
        incoming.reserve(incoming.size() + batch.size());
        for (auto& req : batch) {
          incoming.push_back(std::move(req));
        }
        ok = true;
        if (async_ready && !wakeup_pending) {
          wakeup_pending = true;
          uv_async_send(submit_async);
        }
      } else {
        rejected = close_status.ok()
                       ? absl::CancelledError("Redis client is closing")
                       : close_status;
      }
    }
    if (!ok) {
      for (auto& req : batch) {
        ReleaseRequestAccounting(req);
        req->Fail(
            WithDispatchState(rejected, DispatchState::kNotSubmitted));
      }
    }
  }

  void SignalClose(const absl::Status& status) {
    thread::MutexLock lock(&incoming_mu);
    if (!close_signaled) {
      close_signaled = true;
      close_status = status;
    }
    if (owns_loop && async_ready && submit_async != nullptr) {
      uv_async_send(submit_async);
    }
  }

  static void SubmitAsyncCb(uv_async_t* handle) {
    auto* shard = static_cast<IoShard*>(handle->data);
    if (shard == nullptr) return;
    shard->DrainIncoming();
  }

  void DrainIncoming() {
    bool should_close = false;
    absl::Status err;
    drain_scratch.clear();
    {
      thread::MutexLock lock(&incoming_mu);
      wakeup_pending = false;
      drain_scratch.swap(incoming);
      if (close_signaled) {
        should_close = true;
        err = close_status;
      }
    }
    if (should_close) {
      const absl::Status final_err =
          err.ok() ? absl::CancelledError("Redis client was closed") : err;
      for (auto& req : drain_scratch) {
        ReleaseRequestAccounting(req);
        req->Fail(WithDispatchState(final_err, DispatchState::kNotSubmitted));
      }
      drain_scratch.clear();
      CloseOnLoop(final_err);
      return;
    }
    if (drain_scratch.empty()) return;
    PruneDeadlineHeapTop();
    const absl::Time now = absl::Now();
    for (auto& req : drain_scratch) {
      EnqueueOnLoop(std::move(req), now, /*flush_now=*/false,
                    /*prune_heap=*/false);
    }
    drain_scratch.clear();
    if (shard_ready && !closing && !terminal_status.has_value()) {
      FlushAllReadyConns();
    }
  }

  // ---- Per-Shard Dynamic Exact Min-Heap Deadline Scheduler ----

  void PruneDeadlineHeapTop() {
    while (!deadline_heap.empty()) {
      auto top_req = deadline_heap.top().request.lock();
      if (top_req == nullptr ||
          top_req->completed.load(std::memory_order_relaxed)) {
        deadline_heap.pop();
      } else {
        break;
      }
    }
  }

  void TrackDeadline(const std::shared_ptr<CommandRequest>& req,
                     bool prune_heap = true) {
    if (req->deadline == absl::InfiniteFuture()) return;
    if (prune_heap) {
      PruneDeadlineHeapTop();
    }
    deadline_heap.push(DeadlineEntry{
        .deadline = req->deadline,
        .seq = next_deadline_seq++,
        .request = req,
    });
    if (req->deadline < next_timer_fire) {
      ArmDeadlineTimer();
    }
  }

  absl::Time EarliestActiveDeadline() {
    absl::Time earliest = absl::InfiniteFuture();
    while (!deadline_heap.empty()) {
      auto req = deadline_heap.top().request.lock();
      if (req == nullptr || req->completed.load(std::memory_order_acquire)) {
        deadline_heap.pop();
        continue;
      }
      earliest = std::min(earliest, deadline_heap.top().deadline);
      break;
    }
    for (const auto& c : primary_pool) {
      if (c->connecting && c->connect_deadline < earliest) {
        earliest = c->connect_deadline;
      }
    }
    for (const auto& [k, c] : cluster_nodes) {
      (void)k;
      if (c->connecting && c->connect_deadline < earliest) {
        earliest = c->connect_deadline;
      }
    }
    return earliest;
  }

  void ArmDeadlineTimer() {
    if (deadline_timer == nullptr || closing || terminal_status.has_value()) {
      return;
    }
    const absl::Time earliest = EarliestActiveDeadline();
    if (earliest == absl::InfiniteFuture()) {
      uv_timer_stop(deadline_timer);
      next_timer_fire = absl::InfiniteFuture();
      return;
    }
    const absl::Duration rem = earliest - absl::Now();
    const uint64_t delay_ms = static_cast<uint64_t>(
        std::max<int64_t>(1, absl::ToInt64Milliseconds(rem)));
    next_timer_fire = earliest;
    uv_timer_start(deadline_timer, &IoShard::DeadlineTimerCb, delay_ms, 0);
  }

  static void DeadlineTimerCb(uv_timer_t* handle) {
    auto* shard = static_cast<IoShard*>(handle->data);
    if (shard == nullptr || shard->closing ||
        shard->terminal_status.has_value()) {
      return;
    }
    shard->next_timer_fire = absl::InfiniteFuture();
    shard->SweepDeadlines();
  }

  void SweepDeadlines() {
    const absl::Time now = absl::Now();
    for (size_t i = 0; i < primary_pool.size(); ++i) {
      CommandConn* c = primary_pool[i].get();
      if (c->connecting && now >= c->connect_deadline) {
        BumpShardLocal(metrics.timeouts_connect);
        HandleCommandConnError(
            c, i,
            absl::DeadlineExceededError(
                "Redis command connection timed out during connect/TLS/init"));
      }
    }
    while (!deadline_heap.empty()) {
      const DeadlineEntry& top = deadline_heap.top();
      auto req = top.request.lock();
      if (req == nullptr || req->completed.load(std::memory_order_acquire)) {
        deadline_heap.pop();
        continue;
      }
      if (now < top.deadline) {
        break;
      }
      deadline_heap.pop();
      const bool was_dispatched =
          req->dispatched.load(std::memory_order_acquire);
      if (was_dispatched) {
        BumpShardLocal(metrics.timeouts_inflight);
        BumpShardLocal(metrics.unknown_outcomes);
      } else {
        BumpShardLocal(metrics.timeouts_queue);
      }
      BumpShardLocal(metrics.failed_commands);
      req->Fail(WithDispatchState(
          absl::DeadlineExceededError(
              "Redis command did not complete before the deadline"),
          was_dispatched ? DispatchState::kSubmittedOutcomeUnknown
                         : DispatchState::kNotSubmitted));
    }
    ArmDeadlineTimer();
  }

  // ---- Command Connection Establishment & Teardown ----

  void ConnectCommandConn(CommandConn* conn, size_t pool_index) {
    if (closing || terminal_status.has_value()) return;
    conn->generation = next_generation++;
    conn->initialized = false;
    conn->connecting = true;
    conn->connect_deadline = absl::Now() + owner->options.connect_timeout;
    auto* tag = new ConnTag{
        .impl = owner->shared_from_this(),
        .shard = this,
        .generation = conn->generation,
        .endpoint_key = conn->endpoint_key,
        .pool_index = pool_index,
    };
    auto ctx_or = CreateRedisAsyncContext(
        owner->options, owner->ssl_ctx, loop, conn->host, conn->port, tag,
        &IoShard::ConnectCb, &IoShard::DisconnectCb);
    if (!ctx_or.ok()) {
      delete tag;
      conn->connecting = false;
      conn->connect_deadline = absl::InfiniteFuture();
      HandleCommandConnError(conn, pool_index, ctx_or.status());
      return;
    }
    conn->ctx = *ctx_or;
    BumpShardLocal(metrics.active_command_connections);
    ArmDeadlineTimer();
  }

  CommandConn* FindCommandConn(const ConnTag* tag) {
    if (tag->pool_index < primary_pool.size() &&
        primary_pool[tag->pool_index]->generation == tag->generation) {
      return primary_pool[tag->pool_index].get();
    }
    auto it = cluster_nodes.find(tag->endpoint_key);
    if (it != cluster_nodes.end() && it->second->generation == tag->generation) {
      return it->second.get();
    }
    return nullptr;
  }

  static void ConnectCb(const redisAsyncContext* context, int status) {
    auto* tag = static_cast<ConnTag*>(context->data);
    if (tag == nullptr || tag->shard == nullptr) return;
    tag->shard->OnConnect(const_cast<redisAsyncContext*>(context), tag, status);
  }

  static void DisconnectCb(const redisAsyncContext* context, int status) {
    auto* tag = static_cast<ConnTag*>(context->data);
    if (tag == nullptr || tag->shard == nullptr) {
      delete tag;
      return;
    }
    std::unique_ptr<ConnTag> owned(tag);
    owned->shard->OnDisconnect(const_cast<redisAsyncContext*>(context),
                               owned.get(), status);
  }

  void OnConnect(redisAsyncContext* context, ConnTag* tag, int status) {
    if (closing || terminal_status.has_value()) return;
    if (status != REDIS_OK) {
      const std::string detail =
          context->errstr == nullptr ? "connection failed" : context->errstr;
      absl::Status err = absl::UnavailableError(absl::StrCat(
          "Could not connect to Redis at ", owner->options.host, ":",
          owner->options.port, ": ", detail));
      if (auto* priv = static_cast<OpenSslPriv*>(context->c.privctx);
          owner->options.tls && priv != nullptr && priv->verify_failed) {
        err = absl::UnauthenticatedError(detail);
      }
      if (CommandConn* conn = FindCommandConn(tag)) {
        HandleCommandConnError(conn, tag->pool_index, std::move(err));
      }
      return;
    }
    if (FindCommandConn(tag) != nullptr) {
      SendInitialization(context, tag, 0);
    }
  }

  void OnDisconnect(redisAsyncContext* context, ConnTag* tag, int status) {
    const std::string detail =
        (status == REDIS_OK || context->errstr == nullptr) ? "connection closed"
                                                           : context->errstr;
    absl::Status err = absl::UnavailableError(
        absl::StrCat("Disconnected from Redis: ", detail));
    if (auto* priv = static_cast<OpenSslPriv*>(context->c.privctx);
        owner->options.tls && priv != nullptr && priv->verify_failed) {
      err = absl::UnauthenticatedError(detail);
    }
    if (CommandConn* conn = FindCommandConn(tag)) {
      if (conn->ctx == context) {
        conn->ctx = nullptr;
        conn->initialized = false;
        conn->connecting = false;
        conn->connect_deadline = absl::InfiniteFuture();
        const auto prev =
            metrics.active_command_connections.load(std::memory_order_relaxed);
        if (prev > 0) {
          metrics.active_command_connections.store(prev - 1,
                                                   std::memory_order_relaxed);
        }
        if (!closing && !terminal_status.has_value()) {
          HandleCommandConnError(conn, tag->pool_index, std::move(err));
        }
      }
    }
    if (!owns_loop) {
      owner->MaybeReleaseOnSharedLoop();
    }
  }

  static void InitCb(redisAsyncContext* context, void* hiredis_reply,
                     void* private_data) {
    std::unique_ptr<InitToken> token(static_cast<InitToken*>(private_data));
    if (token == nullptr || token->shard == nullptr || token->impl == nullptr) {
      return;
    }
    IoShard* shard = token->shard;
    if (shard->closing || shard->terminal_status.has_value()) return;
    ConnTag probe{.impl = nullptr,
                  .shard = shard,
                  .generation = token->generation,
                  .endpoint_key = token->endpoint_key,
                  .pool_index = token->pool_index};
    CommandConn* conn = shard->FindCommandConn(&probe);
    if (conn == nullptr) return;
    if (hiredis_reply == nullptr) {
      const std::string detail =
          context == nullptr || context->errstr == nullptr ? "connection closed"
                                                           : context->errstr;
      absl::Status err = absl::UnavailableError(
          absl::StrCat("Redis initialization failed: ", detail));
      if (context != nullptr) {
        if (auto* priv = static_cast<OpenSslPriv*>(context->c.privctx);
            shard->owner->options.tls && priv != nullptr &&
            priv->verify_failed) {
          err = absl::UnauthenticatedError(detail);
        }
      }
      shard->HandleCommandConnError(conn, token->pool_index, std::move(err));
      return;
    }
    auto parsed = ParseReply(static_cast<const redisReply*>(hiredis_reply),
                             shard->owner->options.max_reply_bytes);
    if (!parsed.ok()) {
      if (IsPermanentFailure(parsed.status())) {
        shard->owner->TriggerTerminalFailure(parsed.status());
      } else {
        shard->HandleCommandConnError(conn, token->pool_index, parsed.status());
      }
      return;
    }
    shard->SendInitialization(context, &probe, token->command_index + 1);
  }

  void SendInitialization(redisAsyncContext* context, const ConnTag* tag,
                          size_t command_index) {
    if (closing || terminal_status.has_value()) return;
    const auto commands = BuildInitCommands(owner->options, "");
    if (command_index == commands.size()) {
      if (CommandConn* conn = FindCommandConn(tag)) {
        conn->initialized = true;
        conn->connecting = false;
        conn->connect_deadline = absl::InfiniteFuture();
        conn->reconnect_attempts = 0;
        if (!shard_ready) {
          shard_ready = true;
          owner->OnComponentReady();
          std::vector<std::shared_ptr<CommandRequest>> queued;
          queued.swap(pre_ready_queue);
          const absl::Time now = absl::Now();
          for (auto& req : queued) {
            DispatchRequest(req, now, /*flush_now=*/false);
          }
          FlushAllReadyConns();
        }
        DrainPendingOnConn(conn);
        if (owner->options.enable_cluster && shard_index == 0 &&
            tag->pool_index == 0 &&
            conn->endpoint_key ==
                EndpointKey(owner->options.host, owner->options.port)) {
          RefreshClusterSlots(conn);
        }
      }
      ArmDeadlineTimer();
      return;
    }
    const auto& parts = commands[command_index];
    std::array<const char*, 16> stack_argv;
    std::array<size_t, 16> stack_lens;
    std::vector<const char*> heap_argv;
    std::vector<size_t> heap_lens;
    const char** argv_ptr = stack_argv.data();
    size_t* lens_ptr = stack_lens.data();
    if (parts.size() > stack_argv.size()) {
      heap_argv.resize(parts.size());
      heap_lens.resize(parts.size());
      argv_ptr = heap_argv.data();
      lens_ptr = heap_lens.data();
    }
    for (size_t i = 0; i < parts.size(); ++i) {
      argv_ptr[i] = parts[i].data();
      lens_ptr[i] = parts[i].size();
    }
    auto* token = new InitToken{
        .impl = owner->shared_from_this(),
        .shard = this,
        .generation = tag->generation,
        .endpoint_key = tag->endpoint_key,
        .pool_index = tag->pool_index,
        .command_index = command_index,
    };
    if (redisAsyncCommandArgv(context, &IoShard::InitCb, token,
                              static_cast<int>(parts.size()), argv_ptr,
                              lens_ptr) != REDIS_OK) {
      delete token;
      owner->TriggerTerminalFailure(
          absl::UnavailableError("Could not queue Redis initialization"));
      return;
    }
    TryImmediateFlush(context);
  }

  void DrainPendingOnConn(CommandConn* conn) {
    if (conn->pending_init_queue.empty()) return;
    std::vector<std::shared_ptr<CommandRequest>> queued;
    queued.swap(conn->pending_init_queue);
    const absl::Time now = absl::Now();
    for (auto& req : queued) {
      SendOnConn(conn, req, now, /*flush_now=*/false);
    }
    TryImmediateFlush(conn->ctx);
  }

  void FlushAllReadyConns() {
    for (auto& c : primary_pool) {
      if (c->initialized) TryImmediateFlush(c->ctx);
    }
    if (!cluster_nodes.empty()) {
      for (auto& [k, c] : cluster_nodes) {
        (void)k;
        if (c->initialized) TryImmediateFlush(c->ctx);
      }
    }
  }

  // ---- Reconnect & Keepalive ----

  void HandleCommandConnError(CommandConn* conn, size_t pool_index,
                              absl::Status err) {
    auto pin = owner->shared_from_this();
    if (conn->ctx != nullptr) {
      redisAsyncContext* c = conn->ctx;
      conn->ctx = nullptr;
      conn->initialized = false;
      conn->connecting = false;
      conn->connect_deadline = absl::InfiniteFuture();
      const auto prev =
          metrics.active_command_connections.load(std::memory_order_relaxed);
      if (prev > 0) {
        metrics.active_command_connections.store(prev - 1,
                                                 std::memory_order_relaxed);
      }
      if ((c->c.flags & REDIS_FREEING) == 0) {
        redisAsyncFree(c);
      }
    } else {
      conn->initialized = false;
      conn->connecting = false;
      conn->connect_deadline = absl::InfiniteFuture();
    }
    if (closing || terminal_status.has_value() || owner->IsTerminallyFailed()) {
      return;
    }
    if (IsPermanentFailure(err) || !owner->options.auto_reconnect ||
        !owner->IsReadyCompleted()) {
      owner->TriggerTerminalFailure(std::move(err));
      return;
    }
    BumpShardLocal(metrics.reconnects);
    ScheduleCommandReconnect(conn, pool_index);
  }

  void ScheduleCommandReconnect(CommandConn* conn, size_t pool_index) {
    if (closing || terminal_status.has_value() ||
        conn->reconnect_timer != nullptr) {
      return;
    }
    const uint64_t delay_ms =
        ComputeBackoffMs(owner->options, conn->reconnect_attempts++, rng);
    auto* t = new uv_timer_t();
    auto* rctx = new ReconnectCtx{this, conn, pool_index};
    t->data = rctx;
    if (uv_timer_init(loop, t) != 0) {
      delete rctx;
      delete t;
      return;
    }
    conn->reconnect_timer = t;
    uv_timer_start(
        t,
        [](uv_timer_t* handle) {
          auto* ctx = static_cast<ReconnectCtx*>(handle->data);
          if (ctx == nullptr) return;
          IoShard* shard = ctx->shard;
          CommandConn* c = ctx->conn;
          const size_t pidx = ctx->pool_index;
          delete ctx;
          handle->data = nullptr;
          if (c->reconnect_timer == handle) {
            c->reconnect_timer = nullptr;
          }
          uv_timer_stop(handle);
          uv_close(reinterpret_cast<uv_handle_t*>(handle), [](uv_handle_t* h) {
            delete reinterpret_cast<uv_timer_t*>(h);
          });
          if (!shard->closing && !shard->terminal_status.has_value()) {
            shard->ConnectCommandConn(c, pidx);
          }
        },
        delay_ms, 0);
  }

  static void KeepaliveTimerCb(uv_timer_t* handle) {
    auto* shard = static_cast<IoShard*>(handle->data);
    if (shard == nullptr || shard->closing ||
        shard->terminal_status.has_value()) {
      return;
    }
    for (auto& c : shard->primary_pool) {
      if (c->initialized && c->ctx != nullptr) {
        (void)redisAsyncCommand(c->ctx, nullptr, nullptr, "PING");
        TryImmediateFlush(c->ctx);
      }
    }
  }

  // ---- Cluster Topology (confined to shard 0) ----

  void RefreshClusterSlots(CommandConn* conn) {
    if (conn == nullptr || !conn->initialized || conn->ctx == nullptr) return;
    struct SlotsTok {
      std::shared_ptr<Client::Impl> impl;
      IoShard* shard;
    };
    auto* tok = new SlotsTok{owner->shared_from_this(), this};
    std::array<const char*, 2> argv = {"CLUSTER", "SLOTS"};
    const std::array<size_t, 2> lens = {7, 5};
    if (redisAsyncCommandArgv(
            conn->ctx,
            [](redisAsyncContext*, void* r, void* priv) {
              std::unique_ptr<SlotsTok> t(static_cast<SlotsTok*>(priv));
              if (t == nullptr || r == nullptr) return;
              t->shard->OnClusterSlotsReply(static_cast<const redisReply*>(r));
            },
            tok, 2, argv.data(), lens.data()) != REDIS_OK) {
      delete tok;
    } else {
      TryImmediateFlush(conn->ctx);
    }
  }

  void OnClusterSlotsReply(const redisReply* r) {
    if (closing || terminal_status.has_value()) return;
    auto parsed = ParseReply(r, owner->options.max_reply_bytes);
    if (!parsed.ok()) return;
    auto ranges = parsed->AsElements();
    if (!ranges.ok()) return;
    for (const Reply& range : **ranges) {
      auto fields = range.AsElements();
      if (!fields.ok() || (*fields)->size() < 3) continue;
      auto start = (**fields)[0].AsInteger();
      auto end = (**fields)[1].AsInteger();
      auto master = (**fields)[2].AsElements();
      if (!start.ok() || !end.ok() || !master.ok() || (*master)->size() < 2) {
        continue;
      }
      auto host = (**master)[0].AsString();
      auto port = (**master)[1].AsInteger();
      if (!host.ok() || !port.ok() || host->empty() || *port <= 0 ||
          *port > 65535) {
        continue;
      }
      const std::string ep = EndpointKey(*host, static_cast<int>(*port));
      const std::int64_t lo = std::max<std::int64_t>(0, *start);
      const std::int64_t hi =
          std::min<std::int64_t>(kClusterSlotCount - 1, *end);
      for (std::int64_t s = lo; s <= hi; ++s) {
        slot_endpoints[static_cast<size_t>(s)] = ep;
      }
    }
  }

  CommandConn* GetOrCreateClusterNode(const std::string& host, int port) {
    const std::string ep = EndpointKey(host, port);
    if (!primary_pool.empty() && primary_pool[0]->endpoint_key == ep) {
      return PickPrimaryConn();
    }
    auto it = cluster_nodes.find(ep);
    if (it != cluster_nodes.end()) {
      return it->second.get();
    }
    auto node = std::make_unique<CommandConn>();
    node->endpoint_key = ep;
    node->host = host;
    node->port = port;
    CommandConn* ptr = node.get();
    cluster_nodes.emplace(ep, std::move(node));
    ConnectCommandConn(ptr, /*pool_index=*/std::numeric_limits<size_t>::max());
    return ptr;
  }

  CommandConn* PickPrimaryConn() {
    if (primary_pool.empty()) return nullptr;
    const size_t n = primary_pool.size();
    if (n == 1) {
      return primary_pool[0].get();
    }
    for (size_t i = 0; i < n; ++i) {
      const size_t idx = (rr_cursor + i) % n;
      if (primary_pool[idx]->initialized && primary_pool[idx]->ctx != nullptr) {
        rr_cursor = (idx + 1) % n;
        return primary_pool[idx].get();
      }
    }
    return primary_pool[0].get();
  }

  CommandConn* RouteConnFor(const CommandRequest& req) {
    if (!req.ask_target_addr.empty()) {
      auto it = cluster_nodes.find(req.ask_target_addr);
      if (it != cluster_nodes.end()) return it->second.get();
    }
    if (owner->options.enable_cluster && req.cluster_slot.has_value()) {
      const std::string& ep = slot_endpoints[*req.cluster_slot];
      if (!ep.empty() && !primary_pool.empty() &&
          ep != primary_pool[0]->endpoint_key) {
        auto it = cluster_nodes.find(ep);
        if (it != cluster_nodes.end()) {
          return it->second.get();
        }
        std::string_view sv = ep;
        std::string host;
        int port = 0;
        if (absl::StartsWith(sv, "[")) {
          const size_t close = sv.find(']');
          if (close != std::string_view::npos && close + 2 <= sv.size()) {
            host = std::string(sv.substr(1, close - 1));
            auto p = ParseInteger(sv.substr(close + 2), "port", 1, 65535);
            if (p.ok()) port = *p;
          }
        } else if (const size_t c = sv.rfind(':');
                   c != std::string_view::npos) {
          host = std::string(sv.substr(0, c));
          auto p = ParseInteger(sv.substr(c + 1), "port", 1, 65535);
          if (p.ok()) port = *p;
        }
        if (!host.empty() && port > 0) {
          return GetOrCreateClusterNode(host, port);
        }
      }
    }
    return PickPrimaryConn();
  }

  // ---- Hot-Path Request Dispatch & Reply Handling ----

  void EnqueueOnLoop(std::shared_ptr<CommandRequest> req, absl::Time now,
                     bool flush_now, bool prune_heap = true) {
    if (req->completed.load(std::memory_order_acquire)) {
      ReleaseRequestAccounting(req);
      return;
    }
    if (req->deadline <= now) {
      BumpShardLocal(metrics.timeouts_queue);
      BumpShardLocal(metrics.failed_commands);
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(
          absl::DeadlineExceededError("Redis command expired before dispatch"),
          DispatchState::kNotSubmitted));
      return;
    }
    if (terminal_status.has_value()) {
      BumpShardLocal(metrics.failed_commands);
      ReleaseRequestAccounting(req);
      req->Fail(
          WithDispatchState(*terminal_status, DispatchState::kNotSubmitted));
      return;
    }
    if (closing) {
      BumpShardLocal(metrics.failed_commands);
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(
          absl::CancelledError("Redis client is closing"),
          DispatchState::kNotSubmitted));
      return;
    }
    TrackDeadline(req, prune_heap);
    if (!shard_ready) {
      pre_ready_queue.push_back(std::move(req));
      return;
    }
    DispatchRequest(req, now, flush_now);
  }

  void DispatchRequest(const std::shared_ptr<CommandRequest>& req,
                       absl::Time now, bool flush_now) {
    CommandConn* conn = RouteConnFor(*req);
    if (conn == nullptr) {
      BumpShardLocal(metrics.failed_commands);
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(
          absl::UnavailableError("No Redis command connection available"),
          DispatchState::kNotSubmitted));
      return;
    }
    SendOnConn(conn, req, now, flush_now);
  }

  void SendOnConn(CommandConn* conn, const std::shared_ptr<CommandRequest>& req,
                  absl::Time now, bool flush_now) {
    if (req->completed.load(std::memory_order_acquire)) {
      ReleaseRequestAccounting(req);
      return;
    }
    if (req->deadline <= now) {
      BumpShardLocal(metrics.timeouts_queue);
      BumpShardLocal(metrics.failed_commands);
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(
          absl::DeadlineExceededError("Redis command expired before dispatch"),
          DispatchState::kNotSubmitted));
      return;
    }
    if (terminal_status.has_value() || closing) {
      BumpShardLocal(metrics.failed_commands);
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(
          terminal_status.value_or(
              absl::CancelledError("Redis client is closing")),
          DispatchState::kNotSubmitted));
      return;
    }
    if (!conn->initialized || conn->ctx == nullptr) {
      conn->pending_init_queue.push_back(req);
      return;
    }

    if (req->needs_asking) {
      req->needs_asking = false;
      CommandToken* ask_tok = AllocToken();
      ask_tok->shard = this;
      ask_tok->request.reset();
      ask_tok->generation = conn->generation;
      ask_tok->is_asking_prefix = true;
      const char* ask_arg = "ASKING";
      const size_t ask_len = 6;
      if (redisAsyncCommandArgv(conn->ctx, &IoShard::CommandCb, ask_tok, 1,
                                &ask_arg, &ask_len) != REDIS_OK) {
        FreeToken(ask_tok);
        BumpShardLocal(metrics.failed_commands);
        ReleaseRequestAccounting(req);
        req->Fail(WithDispatchState(
            absl::UnavailableError("Could not queue Redis ASKING prefix"),
            DispatchState::kNotSubmitted));
        return;
      }
    }

    const size_t argc = req->cmd.parts.size();
    std::array<const char*, 16> stack_argv;
    std::array<size_t, 16> stack_lens;
    std::vector<const char*> heap_argv;
    std::vector<size_t> heap_lens;
    const char** argv_ptr = stack_argv.data();
    size_t* lens_ptr = stack_lens.data();
    if (argc > stack_argv.size()) {
      heap_argv.resize(argc);
      heap_lens.resize(argc);
      argv_ptr = heap_argv.data();
      lens_ptr = heap_lens.data();
    }
    const bool use_fallback =
        req->use_fallback_script && req->cmd.fallback_script != nullptr;
    for (size_t i = 0; i < argc; ++i) {
      if (i == 1 && use_fallback) {
        argv_ptr[i] = req->cmd.fallback_script->data();
        lens_ptr[i] = req->cmd.fallback_script->size();
      } else {
        argv_ptr[i] = req->cmd.parts[i].data();
        lens_ptr[i] = req->cmd.parts[i].size();
      }
    }

    CommandToken* token = AllocToken();
    token->shard = this;
    token->request = req;
    token->generation = conn->generation;
    token->is_asking_prefix = false;

    req->dispatched.store(true, std::memory_order_release);
    BumpShardLocal(metrics.dispatched_commands);
    const int rc = redisAsyncCommandArgv(conn->ctx, &IoShard::CommandCb, token,
                                         static_cast<int>(argc), argv_ptr,
                                         lens_ptr);
    if (rc != REDIS_OK) {
      req->dispatched.store(false, std::memory_order_release);
      FreeToken(token);
      BumpShardLocal(metrics.failed_commands);
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(
          absl::UnavailableError("Could not queue Redis command"),
          DispatchState::kNotSubmitted));
      return;
    }
    if (flush_now) {
      TryImmediateFlush(conn->ctx);
    }
  }

  static void CommandCb(redisAsyncContext* context, void* hiredis_reply,
                        void* private_data) {
    auto* token = static_cast<CommandToken*>(private_data);
    if (token == nullptr) return;
    IoShard* shard = token->shard;
    const bool is_asking = token->is_asking_prefix;
    std::shared_ptr<CommandRequest> req = std::move(token->request);
    if (shard != nullptr) {
      shard->FreeToken(token);
    } else {
      delete token;
      return;
    }
    if (is_asking || req == nullptr) {
      return;
    }

    if (req->completed.load(std::memory_order_acquire)) {
      shard->ReleaseRequestAccounting(req);
      return;
    }

    if (hiredis_reply == nullptr) {
      const std::string detail =
          (context == nullptr || context->errstr == nullptr)
              ? "connection closed"
              : context->errstr;
      if (shard->owner->options.auto_reconnect && !shard->closing &&
          !shard->terminal_status.has_value() &&
          req->cmd.descriptor.replay_policy == ReplayPolicy::kIdempotent) {
        const absl::Time now = absl::Now();
        if (req->deadline > now) {
          req->dispatched.store(false, std::memory_order_release);
          BumpShardLocal(shard->metrics.retries);
          shard->DispatchRequest(req, now, /*flush_now=*/true);
          return;
        }
      }
      BumpShardLocal(shard->metrics.unknown_outcomes);
      BumpShardLocal(shard->metrics.failed_commands);
      shard->ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(
          absl::UnavailableError(absl::StrCat("Redis command failed: ", detail)),
          DispatchState::kSubmittedOutcomeUnknown));
      return;
    }

    absl::StatusOr<Reply> parsed =
        ParseReply(static_cast<const redisReply*>(hiredis_reply),
                   shard->owner->options.max_reply_bytes);
    if (!parsed.ok()) {
      // 1. Genuine top-level NOSCRIPT -> fallback to EVAL if within deadline!
      if (IsNoScriptError(parsed.status()) &&
          req->cmd.fallback_script != nullptr && !req->use_fallback_script) {
        BumpShardLocal(shard->metrics.script_misses);
        const absl::Time now = absl::Now();
        if (req->deadline <= now) {
          BumpShardLocal(shard->metrics.timeouts_queue);
          BumpShardLocal(shard->metrics.failed_commands);
          shard->ReleaseRequestAccounting(req);
          req->Fail(WithDispatchState(
              absl::DeadlineExceededError(
                  "Redis script expired before NOSCRIPT fallback"),
              DispatchState::kRejectedBeforeExecution));
          return;
        }
        req->cmd.parts[0] = "EVAL";
        req->use_fallback_script = true;
        req->dispatched.store(false, std::memory_order_release);
        shard->DispatchRequest(req, now, /*flush_now=*/true);
        return;
      }

      // 2. Cluster MOVED / ASK redirect (definite rejection before execution)!
      if (shard->owner->options.enable_cluster &&
          req->redirects_used < shard->owner->options.max_redirects) {
        if (auto redir = ParseRedirectError(parsed.status());
            redir.has_value()) {
          const absl::Time now = absl::Now();
          if (req->deadline <= now) {
            BumpShardLocal(shard->metrics.timeouts_queue);
            BumpShardLocal(shard->metrics.failed_commands);
            shard->ReleaseRequestAccounting(req);
            req->Fail(WithDispatchState(
                absl::DeadlineExceededError(
                    "Redis command expired before cluster redirect"),
                DispatchState::kRejectedBeforeExecution));
            return;
          }
          ++req->redirects_used;
          BumpShardLocal(shard->metrics.cluster_redirects);
          const std::string ep = EndpointKey(redir->host, redir->port);
          if (!redir->is_ask) {
            shard->slot_endpoints[redir->slot] = ep;
            req->ask_target_addr.clear();
            req->needs_asking = false;
          } else {
            req->ask_target_addr = ep;
            req->needs_asking = true;
          }
          CommandConn* target =
              shard->GetOrCreateClusterNode(redir->host, redir->port);
          req->dispatched.store(false, std::memory_order_release);
          shard->SendOnConn(target, req, now, /*flush_now=*/true);
          return;
        }
      }

      BumpShardLocal(shard->metrics.failed_commands);
      const DispatchState ds =
          (IsNoScriptError(parsed.status()) ||
           ParseRedirectError(parsed.status()).has_value() ||
           absl::IsUnauthenticated(parsed.status()) ||
           absl::IsPermissionDenied(parsed.status()))
              ? DispatchState::kRejectedBeforeExecution
              : DispatchState::kCompleted;
      shard->ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(parsed.status(), ds));
      return;
    }

    BumpShardLocal(shard->metrics.completed_commands);
    shard->ReleaseRequestAccounting(req);
    req->Complete(std::move(*parsed));
  }

  // ---- Shard Terminal Shutdown (on Shard Loop Thread) ----

  void CloseOnLoop(absl::Status status) {
    auto pin = owner->shared_from_this();
    if (status.ok()) {
      status = absl::CancelledError("Redis client was closed");
    }
    if (closing) {
      if (!owns_loop) owner->MaybeReleaseOnSharedLoop();
      return;
    }
    closing = true;
    terminal_status = status;

    std::vector<std::shared_ptr<CommandRequest>> leftovers;
    {
      thread::MutexLock lock(&incoming_mu);
      shard_stopped = true;
      async_ready = false;
      wakeup_pending = false;
      leftovers.swap(incoming);
    }
    for (auto& req : leftovers) {
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(status, DispatchState::kNotSubmitted));
    }

    if (submit_async != nullptr) {
      uv_async_t* a = submit_async;
      submit_async = nullptr;
      a->data = nullptr;
      uv_close(reinterpret_cast<uv_handle_t*>(a),
               [](uv_handle_t* h) { delete reinterpret_cast<uv_async_t*>(h); });
    }

    StopAllTimers();

    std::vector<std::shared_ptr<CommandRequest>> queued;
    queued.swap(pre_ready_queue);
    for (auto& req : queued) {
      ReleaseRequestAccounting(req);
      req->Fail(WithDispatchState(status, DispatchState::kNotSubmitted));
    }

    for (auto& c : primary_pool) {
      for (auto& req : c->pending_init_queue) {
        ReleaseRequestAccounting(req);
        req->Fail(WithDispatchState(status, DispatchState::kNotSubmitted));
      }
      c->pending_init_queue.clear();
      if (c->ctx != nullptr) {
        redisAsyncContext* ac = c->ctx;
        c->ctx = nullptr;
        c->initialized = false;
        c->connecting = false;
        const auto prev =
            metrics.active_command_connections.load(std::memory_order_relaxed);
        if (prev > 0) {
          metrics.active_command_connections.store(prev - 1,
                                                   std::memory_order_relaxed);
        }
        if ((ac->c.flags & REDIS_FREEING) == 0) {
          redisAsyncFree(ac);
        }
      }
    }
    for (auto& [ep, c] : cluster_nodes) {
      (void)ep;
      for (auto& req : c->pending_init_queue) {
        ReleaseRequestAccounting(req);
        req->Fail(WithDispatchState(status, DispatchState::kNotSubmitted));
      }
      c->pending_init_queue.clear();
      if (c->ctx != nullptr) {
        redisAsyncContext* ac = c->ctx;
        c->ctx = nullptr;
        c->initialized = false;
        c->connecting = false;
        const auto prev =
            metrics.active_command_connections.load(std::memory_order_relaxed);
        if (prev > 0) {
          metrics.active_command_connections.store(prev - 1,
                                                   std::memory_order_relaxed);
        }
        if ((ac->c.flags & REDIS_FREEING) == 0) {
          redisAsyncFree(ac);
        }
      }
    }
    if (!owns_loop) {
      owner->MaybeReleaseOnSharedLoop();
    }
  }

  [[nodiscard]] bool HasOpenContext() const noexcept {
    for (const auto& c : primary_pool) {
      if (c->ctx != nullptr) return true;
    }
    for (const auto& [k, c] : cluster_nodes) {
      (void)k;
      if (c->ctx != nullptr) return true;
    }
    return false;
  }
};

// ---- Client::Impl Out-of-Line Shard Orchestration Methods ----

Client::Impl::~Impl() { JoinDedicatedShards(); }

absl::Status Client::Impl::Start() {
  self_keepalive = shared_from_this();

  const size_t num_shards = options.io_threads;
  const size_t effective_pool_size = std::max(options.pool_size, num_shards);
  const size_t base_conns = effective_pool_size / num_shards;
  const size_t extra_conns = effective_pool_size % num_shards;
  const size_t shard_max_cmds =
      std::max<size_t>(1, options.max_pending_commands / num_shards);
  const size_t shard_max_bytes =
      std::max<size_t>(1, options.max_pending_bytes / num_shards);

  const bool use_dedicated_loops = (num_shards > 1);
  shards.reserve(num_shards);
  for (size_t i = 0; i < num_shards; ++i) {
    const size_t conns_for_shard = base_conns + (i < extra_conns ? 1 : 0);
    shards.push_back(std::make_unique<IoShard>(
        this, i, use_dedicated_loops, conns_for_shard, shard_max_cmds,
        shard_max_bytes));
  }

  if (use_dedicated_loops) {
    for (auto& shard : shards) {
      absl::Status st = shard->StartDedicated(shared_from_this());
      if (!st.ok()) {
        TriggerTerminalFailure(st);
        JoinDedicatedShards();
        self_keepalive.reset();
        return st;
      }
    }
  }

  absl::Status queued = RedisIoLoop::Instance().Post(
      [self = shared_from_this(), use_dedicated_loops] {
        if (!use_dedicated_loops && !self->shards.empty()) {
          self->shards[0]->StartOnSharedLoop();
        }
        self->StartSubscriberOnLoop();
      },
      this);
  if (!queued.ok()) {
    TriggerTerminalFailure(queued);
    JoinDedicatedShards();
    self_keepalive.reset();
    return queued;
  }
  return absl::OkStatus();
}

Client::Impl::IoShard* Client::Impl::PickShard(
    bool pin_to_shard_zero) const noexcept {
  if (pin_to_shard_zero || shards.size() <= 1) {
    return shards[0].get();
  }
  static std::atomic<std::uint32_t> next_thread_shard{0};
  thread_local const std::uint32_t tl_shard =
      next_thread_shard.fetch_add(1, std::memory_order_relaxed);
  return shards[static_cast<size_t>(tl_shard) % shards.size()].get();
}

ClientMetrics Client::Impl::SnapshotMetrics() const {
  ClientMetrics out = global_metrics.Snapshot();
  for (const auto& shard : shards) {
    out.admitted_commands +=
        shard->metrics.admitted_commands.load(std::memory_order_relaxed);
    out.rejected_policy +=
        shard->metrics.rejected_policy.load(std::memory_order_relaxed);
    out.rejected_overload +=
        shard->metrics.rejected_overload.load(std::memory_order_relaxed);
    out.dispatched_commands +=
        shard->metrics.dispatched_commands.load(std::memory_order_relaxed);
    out.completed_commands +=
        shard->metrics.completed_commands.load(std::memory_order_relaxed);
    out.failed_commands +=
        shard->metrics.failed_commands.load(std::memory_order_relaxed);
    out.retries += shard->metrics.retries.load(std::memory_order_relaxed);
    out.unknown_outcomes +=
        shard->metrics.unknown_outcomes.load(std::memory_order_relaxed);
    out.timeouts_connect +=
        shard->metrics.timeouts_connect.load(std::memory_order_relaxed);
    out.timeouts_queue +=
        shard->metrics.timeouts_queue.load(std::memory_order_relaxed);
    out.timeouts_inflight +=
        shard->metrics.timeouts_inflight.load(std::memory_order_relaxed);
    out.script_misses +=
        shard->metrics.script_misses.load(std::memory_order_relaxed);
    out.cluster_redirects +=
        shard->metrics.cluster_redirects.load(std::memory_order_relaxed);
    out.reconnects +=
        shard->metrics.reconnects.load(std::memory_order_relaxed);
    out.pending_commands +=
        shard->metrics.pending_commands.load(std::memory_order_relaxed);
    out.pending_bytes +=
        shard->metrics.pending_bytes.load(std::memory_order_relaxed);
    out.active_command_connections +=
        shard->metrics.active_command_connections.load(
            std::memory_order_relaxed);
  }
  return out;
}

void Client::Impl::TriggerTerminalFailure(absl::Status status) {
  auto pin = shared_from_this();
  if (status.ok()) {
    status = absl::UnknownError("Redis client failed without an error");
  }
  {
    thread::MutexLock lock(&terminal_mu);
    if (terminal_status.has_value()) {
      return;
    }
    terminal_status = status;
  }
  terminal_triggered.store(true, std::memory_order_release);

  if (!ready_completed.exchange(true, std::memory_order_acq_rel)) {
    ready_promise.SetStatus(status).IgnoreError();
  }

  // Fail any waiting lease waiters immediately.
  {
    std::deque<std::shared_ptr<LeaseWaiter>> bw;
    std::deque<std::shared_ptr<LeaseWaiter>> tw;
    {
      thread::MutexLock lock(&lease_mu);
      bw.swap(blocking_waiters);
      tw.swap(tx_waiters);
    }
    for (auto& w : bw) {
      if (!w->done.exchange(true, std::memory_order_acq_rel)) {
        w->timer.Cancel();
        w->promise.SetStatus(status).IgnoreError();
      }
    }
    for (auto& w : tw) {
      if (!w->done.exchange(true, std::memory_order_acq_rel)) {
        w->timer.Cancel();
        w->promise.SetStatus(status).IgnoreError();
      }
    }
  }

  // Mark every shard closed and wake dedicated shard loops.
  for (auto& shard : shards) {
    shard->SignalClose(status);
  }

  // Close shared-loop shard (when io_threads == 1) and subscriber together on
  // RedisIoLoop::Instance() so self_keepalive is only released once both finish.
  auto close_shared = [self = pin, status] {
    for (auto& shard : self->shards) {
      if (!shard->owns_loop) {
        shard->CloseOnLoop(status);
      }
    }
    self->CloseSubscriberOnLoop(status);
  };
  if (RedisIoLoop::Instance().IsLoopThread()) {
    close_shared();
  } else {
    RedisIoLoop::Instance().Post(std::move(close_shared), this).IgnoreError();
  }
}

absl::Status Client::Impl::RequestClose(bool join_dedicated) {
  if (!close_requested.exchange(true, std::memory_order_acq_rel)) {
    TriggerTerminalFailure(absl::CancelledError("Redis client was closed"));
  }
  if (join_dedicated) {
    JoinDedicatedShards();
  }
  return absl::OkStatus();
}

void Client::Impl::JoinDedicatedShards() {
  thread::MutexLock lock(&join_mu);
  for (auto& shard : shards) {
    if (shard != nullptr && shard->owns_loop && shard->loop_thread.joinable()) {
      if (shard->loop_thread.get_id() != std::this_thread::get_id()) {
        shard->loop_thread.join();
      } else {
        shard->loop_thread.detach();
      }
    }
  }
}

void Client::Impl::MaybeReleaseOnSharedLoop() {
  if (!IsTerminallyFailed() && !subscriber_closing) return;
  if (!subscriber_closing || subscriber_context != nullptr) return;
  for (const auto& shard : shards) {
    if (!shard->owns_loop && (!shard->closing || shard->HasOpenContext())) {
      return;
    }
  }
  std::shared_ptr<Impl> ka = std::move(self_keepalive);
  (void)ka;
}

// ---- Subscription Public Methods ----

Subscription::~Subscription() {
  if (state_ == nullptr) return;
  State* identity = state_.get();
  std::function<void(const State*)> release = state_->on_release;
  state_->Fail(absl::CancelledError("Redis subscription was released"));
  if (release) {
    release(identity);
  }
}

std::string Subscription::channel() const { return state_->channel; }
bool Subscription::is_pattern() const { return state_->is_pattern; }

std::uint64_t Subscription::generation() const {
  thread::MutexLock lock(&state_->mu);
  return state_->generation;
}

std::uint64_t Subscription::reconnect_epoch() const {
  return state_->reconnect_epoch.load(std::memory_order_acquire);
}

a11::Future<std::uint64_t> Subscription::Wait(std::uint64_t after,
                                              absl::Time deadline) {
  return state_->Wait(after, deadline);
}

// ---- Client Public Methods ----

Client::Client(ClientOptions options) : init_options_(std::move(options)) {}

absl::Status Client::Initialize() {
  ABSL_RETURN_IF_ERROR(init_options_.Validate());
  // Build SSL_CTX (and load CA files) OFF the shared libuv loop!
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<SharedSslContext> ssl,
                        CreateSharedSslContext(init_options_));
  impl_ = std::make_shared<Impl>(std::move(init_options_), std::move(ssl));
  return impl_->Start();
}

absl::StatusOr<std::shared_ptr<Client>> Client::CreateShared(
    ClientOptions options) {
  return a11::Factory<Client>::CreateShared(std::move(options));
}

Client::~Client() {
  if (impl_ != nullptr) {
    impl_->RequestClose(/*join_dedicated=*/true).IgnoreError();
  }
}

const ClientOptions& Client::options() const { return impl_->options; }

ClientMetrics Client::Metrics() const { return impl_->SnapshotMetrics(); }

a11::Future<a11::Unit> Client::Ready() const { return impl_->ready; }

a11::Future<Reply> Client::ExecuteEncoded(EncodedCommand cmd,
                                          absl::Time deadline) {
  if (!cmd.ok()) {
    return a11::FailedFuture<Reply>(
        WithDispatchState(cmd.build_error, DispatchState::kNotSubmitted));
  }
  if (cmd.parts.empty() || cmd.parts[0].empty()) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::InvalidArgumentError("Redis command must not be empty"),
        DispatchState::kNotSubmitted));
  }
  if (cmd.parts.size() >
      static_cast<size_t>(std::numeric_limits<int>::max())) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::ResourceExhaustedError("Redis command has too many arguments"),
        DispatchState::kNotSubmitted));
  }
  if (cmd.descriptor.canonical_name.empty() && !cmd.descriptor.is_known) {
    cmd.descriptor = ClassifyCommand(cmd.parts);
  }
  if (absl::Status policy = ValidateSharedConnectionCommand(
          cmd.descriptor, impl_->options.allow_unsafe_raw_commands);
      !policy.ok()) {
    impl_->global_metrics.rejected_policy.fetch_add(1,
                                                    std::memory_order_relaxed);
    return a11::FailedFuture<Reply>(std::move(policy));
  }

  std::optional<std::uint16_t> slot;
  if (impl_->options.enable_cluster) {
    auto slot_or = ResolveSingleClusterSlot(cmd.parts, cmd.descriptor);
    if (!slot_or.ok()) {
      impl_->global_metrics.rejected_policy.fetch_add(
          1, std::memory_order_relaxed);
      return a11::FailedFuture<Reply>(slot_or.status());
    }
    slot = *slot_or;
  }

  if (impl_->close_requested.load(std::memory_order_acquire) ||
      impl_->IsTerminallyFailed()) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        impl_->GetTerminalStatusOrCancelled(), DispatchState::kNotSubmitted));
  }

  Impl::IoShard* shard =
      impl_->PickShard(impl_->options.enable_cluster || slot.has_value());

  // Compute absolute effective deadline ONCE and reject already-expired work
  // immediately before touching the I/O loop or sending any bytes!
  const absl::Time now = absl::Now();
  const absl::Time timeout_deadline =
      impl_->options.command_timeout == absl::InfiniteDuration()
          ? absl::InfiniteFuture()
          : now + impl_->options.command_timeout;
  if (deadline == absl::InfiniteFuture() || timeout_deadline < deadline) {
    deadline = timeout_deadline;
  }
  if (deadline <= now) {
    shard->metrics.timeouts_queue.fetch_add(1, std::memory_order_relaxed);
    shard->metrics.failed_commands.fetch_add(1, std::memory_order_relaxed);
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::DeadlineExceededError("Redis command deadline already elapsed"),
        DispatchState::kNotSubmitted));
  }

  // Per-shard admission & backpressure check (zero cross-shard contention!).
  const size_t req_bytes = EstimateRequestBytes(cmd);
  const std::uint64_t cur_cmds =
      shard->metrics.pending_commands.fetch_add(1, std::memory_order_acq_rel) +
      1;
  const std::uint64_t cur_bytes =
      shard->metrics.pending_bytes.fetch_add(req_bytes,
                                             std::memory_order_acq_rel) +
      req_bytes;
  if (cur_cmds > shard->max_pending_commands ||
      cur_bytes > shard->max_pending_bytes) {
    shard->metrics.pending_commands.fetch_sub(1, std::memory_order_relaxed);
    shard->metrics.pending_bytes.fetch_sub(req_bytes,
                                           std::memory_order_relaxed);
    shard->metrics.rejected_overload.fetch_add(1, std::memory_order_relaxed);
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::ResourceExhaustedError(
            "Redis client pending command/byte budget exceeded"),
        DispatchState::kNotSubmitted));
  }
  shard->metrics.admitted_commands.fetch_add(1, std::memory_order_relaxed);

  auto request = std::make_shared<CommandRequest>();
  request->promise.emplace();
  request->cmd = std::move(cmd);
  request->deadline = deadline;
  request->cluster_slot = slot;
  request->bytes_accounted = req_bytes;

  a11::Future<Reply> future = request->promise->future();
  const std::weak_ptr<CommandRequest> weak_req = request;
  request->promise
      ->SetCancellationCallback([weak_req] {
        if (auto pending = weak_req.lock()) {
          const DispatchState ds =
              pending->dispatched.load(std::memory_order_acquire)
                  ? DispatchState::kSubmittedOutcomeUnknown
                  : DispatchState::kNotSubmitted;
          pending->Fail(WithDispatchState(
              absl::CancelledError("Redis command was cancelled"), ds));
        }
      })
      .IgnoreError();

  shard->SubmitSingle(std::move(request));
  return future;
}

a11::Future<Reply> Client::Command(std::vector<std::string> parts,
                                   absl::Time deadline) {
  EncodedCommand cmd;
  if (parts.empty() || parts[0].empty()) {
    cmd.build_error =
        absl::InvalidArgumentError("Redis command must not be empty");
  } else {
    cmd.parts.reserve(parts.size());
    for (std::string& p : parts) {
      cmd.parts.push_back(std::move(p));
    }
    cmd.descriptor = ClassifyCommand(cmd.parts);
  }
  return ExecuteEncoded(std::move(cmd), deadline);
}

a11::Future<Reply> Client::UnsafeCommand(ExplicitUnsafeCommand command,
                                         absl::Time deadline) {
  if (!impl_->options.allow_unsafe_raw_commands) {
    impl_->global_metrics.rejected_policy.fetch_add(1,
                                                    std::memory_order_relaxed);
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::PermissionDeniedError(
            "UnsafeCommand requires ClientOptions::allow_unsafe_raw_commands"),
        DispatchState::kNotSubmitted));
  }
  EncodedCommand cmd;
  if (command.parts.empty() || command.parts[0].empty()) {
    cmd.build_error =
        absl::InvalidArgumentError("Redis command must not be empty");
  } else {
    cmd.parts.reserve(command.parts.size());
    for (std::string& p : command.parts) {
      cmd.parts.push_back(std::move(p));
    }
    cmd.descriptor = ClassifyCommand(cmd.parts);
  }
  return ExecuteEncoded(std::move(cmd), deadline);
}

a11::Future<Reply> Client::ExecuteScript(const TrustedScript& script,
                                         absl::Span<const std::string> keys,
                                         std::vector<std::string> arguments,
                                         absl::Time deadline) {
  return ExecuteEncoded(
      EncodeScriptCommand(script, keys, std::move(arguments)), deadline);
}

a11::Future<Reply> Client::Eval(std::string script,
                                std::vector<std::string> keys,
                                std::vector<std::string> arguments,
                                absl::Time deadline) {
  if (script.empty()) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::InvalidArgumentError("Redis script must not be empty"),
        DispatchState::kNotSubmitted));
  }
  EncodedCommand cmd;
  cmd.parts.reserve(keys.size() + arguments.size() + 3);
  cmd.parts.emplace_back("EVAL");
  cmd.parts.push_back(std::move(script));
  cmd.parts.push_back(std::to_string(keys.size()));
  for (std::string& key : keys) cmd.parts.push_back(std::move(key));
  for (std::string& arg : arguments) cmd.parts.push_back(std::move(arg));
  cmd.descriptor = ClassifyCommand(cmd.parts);
  return ExecuteEncoded(std::move(cmd), deadline);
}

a11::Future<Reply> Client::EvalSha(std::string_view sha1,
                                   absl::Span<const std::string> keys,
                                   std::vector<std::string> arguments,
                                   absl::Time deadline) {
  if (sha1.empty()) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::InvalidArgumentError("Redis script SHA1 must not be empty"),
        DispatchState::kNotSubmitted));
  }
  EncodedCommand cmd;
  cmd.parts.reserve(keys.size() + arguments.size() + 3);
  cmd.parts.emplace_back("EVALSHA");
  cmd.parts.emplace_back(sha1);
  cmd.parts.push_back(std::to_string(keys.size()));
  for (const std::string& key : keys) cmd.parts.push_back(key);
  for (std::string& arg : arguments) cmd.parts.push_back(std::move(arg));
  cmd.descriptor = ClassifyCommand(cmd.parts);
  return ExecuteEncoded(std::move(cmd), deadline);
}

a11::Future<Reply> Client::EvalShaWithFallback(
    std::string_view sha1, std::shared_ptr<const std::string> script,
    absl::Span<const std::string> keys, std::vector<std::string> arguments,
    absl::Time deadline) {
  if (sha1.empty()) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::InvalidArgumentError("Redis script SHA1 must not be empty"),
        DispatchState::kNotSubmitted));
  }
  if (script == nullptr || script->empty()) {
    return a11::FailedFuture<Reply>(WithDispatchState(
        absl::InvalidArgumentError("Redis script must not be empty"),
        DispatchState::kNotSubmitted));
  }
  EncodedCommand cmd;
  cmd.parts.reserve(keys.size() + arguments.size() + 3);
  cmd.parts.emplace_back("EVALSHA");
  cmd.parts.emplace_back(sha1);
  cmd.parts.push_back(std::to_string(keys.size()));
  for (const std::string& key : keys) cmd.parts.push_back(key);
  for (std::string& arg : arguments) cmd.parts.push_back(std::move(arg));
  cmd.descriptor = ClassifyCommand(cmd.parts);
  cmd.fallback_script = std::move(script);
  return ExecuteEncoded(std::move(cmd), deadline);
}

a11::Future<std::vector<absl::StatusOr<Reply>>> Client::ExecutePipeline(
    Pipeline pipeline, absl::Time deadline) {
  if (pipeline.empty()) {
    return a11::ReadyFuture(std::vector<absl::StatusOr<Reply>>{});
  }
  if (pipeline.size() > impl_->options.max_pipeline_size) {
    return a11::FailedFuture<std::vector<absl::StatusOr<Reply>>>(
        WithDispatchState(
            absl::ResourceExhaustedError(
                "Redis pipeline exceeds max_pipeline_size"),
            DispatchState::kNotSubmitted));
  }

  const absl::Time now = absl::Now();
  const absl::Time timeout_deadline =
      impl_->options.command_timeout == absl::InfiniteDuration()
          ? absl::InfiniteFuture()
          : now + impl_->options.command_timeout;
  if (deadline == absl::InfiniteFuture() || timeout_deadline < deadline) {
    deadline = timeout_deadline;
  }

  const size_t n = pipeline.size();
  auto state = std::make_shared<PipelineBatchState>(n);
  auto out_fut = state->promise.future();

  if (impl_->close_requested.load(std::memory_order_acquire) ||
      impl_->IsTerminallyFailed()) {
    const absl::Status err = WithDispatchState(
        impl_->GetTerminalStatusOrCancelled(), DispatchState::kNotSubmitted);
    for (size_t i = 0; i < n; ++i) {
      state->SetOne(i, err);
    }
    return out_fut;
  }

  Impl::IoShard* shard = impl_->PickShard(impl_->options.enable_cluster);

  struct ValidCandidate {
    size_t idx = 0;
    size_t req_bytes = 0;
    std::optional<std::uint16_t> slot{};
  };
  absl::InlinedVector<ValidCandidate, 64> candidates;
  candidates.reserve(n);
  size_t total_bytes = 0;

  auto& cmds = pipeline.mutable_commands();
  for (size_t i = 0; i < n; ++i) {
    EncodedCommand& cmd = cmds[i];
    if (!cmd.ok()) {
      state->SetOne(
          i, WithDispatchState(cmd.build_error, DispatchState::kNotSubmitted));
      continue;
    }
    if (cmd.parts.empty() || cmd.parts[0].empty()) {
      state->SetOne(
          i, WithDispatchState(
                 absl::InvalidArgumentError("Redis command must not be empty"),
                 DispatchState::kNotSubmitted));
      continue;
    }
    if (cmd.descriptor.canonical_name.empty() && !cmd.descriptor.is_known) {
      cmd.descriptor = ClassifyCommand(cmd.parts);
    }
    if (absl::Status pol = ValidateSharedConnectionCommand(
            cmd.descriptor, impl_->options.allow_unsafe_raw_commands);
        !pol.ok()) {
      shard->metrics.rejected_policy.fetch_add(1, std::memory_order_relaxed);
      state->SetOne(i, std::move(pol));
      continue;
    }
    std::optional<std::uint16_t> slot;
    if (impl_->options.enable_cluster) {
      auto slot_or = ResolveSingleClusterSlot(cmd.parts, cmd.descriptor);
      if (!slot_or.ok()) {
        state->SetOne(i, slot_or.status());
        continue;
      }
      slot = *slot_or;
    }
    if (deadline <= now) {
      state->SetOne(
          i, WithDispatchState(absl::DeadlineExceededError(
                                   "Redis pipeline deadline already elapsed"),
                               DispatchState::kNotSubmitted));
      continue;
    }
    const size_t req_bytes = EstimateRequestBytes(cmd);
    total_bytes += req_bytes;
    candidates.push_back(
        ValidCandidate{.idx = i, .req_bytes = req_bytes, .slot = slot});
  }

  if (candidates.empty()) {
    return out_fut;
  }

  absl::InlinedVector<std::shared_ptr<CommandRequest>, 64> valid_reqs;
  valid_reqs.reserve(candidates.size());

  // Bulk admission fast path: ONE atomic update per shard for the whole batch
  // on both submit and completion!
  const std::uint64_t bulk_cmds =
      shard->metrics.pending_commands.fetch_add(candidates.size(),
                                                std::memory_order_acq_rel) +
      candidates.size();
  const std::uint64_t bulk_bytes =
      shard->metrics.pending_bytes.fetch_add(total_bytes,
                                             std::memory_order_acq_rel) +
      total_bytes;
  if (bulk_cmds <= shard->max_pending_commands &&
      bulk_bytes <= shard->max_pending_bytes) {
    shard->metrics.admitted_commands.fetch_add(candidates.size(),
                                               std::memory_order_relaxed);
    state->admitted_commands = candidates.size();
    state->admitted_bytes = total_bytes;
    state->admitted_remaining.store(candidates.size(),
                                    std::memory_order_relaxed);
    for (const ValidCandidate& c : candidates) {
      auto req = std::make_shared<CommandRequest>();
      req->pipeline_batch = state;
      req->pipeline_index = c.idx;
      req->pipeline_accounted = true;
      req->cmd = std::move(cmds[c.idx]);
      req->deadline = deadline;
      req->cluster_slot = c.slot;
      valid_reqs.push_back(std::move(req));
    }
  } else {
    // Overload slow path: roll back bulk reservation and admit per-command.
    shard->metrics.pending_commands.fetch_sub(candidates.size(),
                                              std::memory_order_relaxed);
    shard->metrics.pending_bytes.fetch_sub(total_bytes,
                                           std::memory_order_relaxed);
    for (const ValidCandidate& c : candidates) {
      const std::uint64_t cur_cmds =
          shard->metrics.pending_commands.fetch_add(1,
                                                    std::memory_order_acq_rel) +
          1;
      const std::uint64_t cur_bytes =
          shard->metrics.pending_bytes.fetch_add(c.req_bytes,
                                                 std::memory_order_acq_rel) +
          c.req_bytes;
      if (cur_cmds > shard->max_pending_commands ||
          cur_bytes > shard->max_pending_bytes) {
        shard->metrics.pending_commands.fetch_sub(1, std::memory_order_relaxed);
        shard->metrics.pending_bytes.fetch_sub(c.req_bytes,
                                               std::memory_order_relaxed);
        shard->metrics.rejected_overload.fetch_add(1,
                                                   std::memory_order_relaxed);
        state->SetOne(
            c.idx,
            WithDispatchState(
                absl::ResourceExhaustedError(
                    "Redis client pending command/byte budget exceeded"),
                DispatchState::kNotSubmitted));
        continue;
      }
      shard->metrics.admitted_commands.fetch_add(1, std::memory_order_relaxed);
      auto req = std::make_shared<CommandRequest>();
      req->pipeline_batch = state;
      req->pipeline_index = c.idx;
      req->cmd = std::move(cmds[c.idx]);
      req->deadline = deadline;
      req->cluster_slot = c.slot;
      req->bytes_accounted = c.req_bytes;
      valid_reqs.push_back(std::move(req));
    }
  }

  if (!valid_reqs.empty()) {
    shard->SubmitBatch(absl::MakeSpan(valid_reqs));
  }
  return out_fut;
}

a11::Future<std::shared_ptr<Transaction>> Client::BeginTransaction(
    absl::Time deadline) {
  auto impl_ptr = impl_;
  return a11::ThenAsync(
      impl_ptr->AcquireLeaseSlot(/*is_tx=*/true, deadline),
      [impl_ptr, deadline](const absl::StatusOr<a11::Unit>& slot)
          -> a11::Future<std::shared_ptr<Transaction>> {
        if (!slot.ok()) {
          return a11::FailedFuture<std::shared_ptr<Transaction>>(slot.status());
        }
        auto conn = std::make_shared<DedicatedConn>(
            impl_ptr->options, impl_ptr->ssl_ctx, "-tx",
            impl_ptr->options.max_reply_bytes,
            [impl_ptr] { impl_ptr->ReleaseLeaseSlot(/*is_tx=*/true); });
        return a11::Then(
            conn->Connect(deadline),
            [conn](const absl::StatusOr<a11::Unit>& c)
                -> absl::StatusOr<std::shared_ptr<Transaction>> {
              if (!c.ok()) return c.status();
              auto tx_impl = std::make_shared<Transaction::Impl>();
              tx_impl->conn = conn;
              return std::shared_ptr<Transaction>(
                  new Transaction(std::move(tx_impl)));
            });
      });
}

a11::Future<std::shared_ptr<BlockingLease>> Client::AcquireBlocking(
    absl::Time deadline) {
  auto impl_ptr = impl_;
  return a11::ThenAsync(
      impl_ptr->AcquireLeaseSlot(/*is_tx=*/false, deadline),
      [impl_ptr, deadline](const absl::StatusOr<a11::Unit>& slot)
          -> a11::Future<std::shared_ptr<BlockingLease>> {
        if (!slot.ok()) {
          return a11::FailedFuture<std::shared_ptr<BlockingLease>>(
              slot.status());
        }
        auto conn = std::make_shared<DedicatedConn>(
            impl_ptr->options, impl_ptr->ssl_ctx, "-blocking",
            impl_ptr->options.max_reply_bytes,
            [impl_ptr] { impl_ptr->ReleaseLeaseSlot(/*is_tx=*/false); });
        return a11::Then(
            conn->Connect(deadline),
            [conn](const absl::StatusOr<a11::Unit>& c)
                -> absl::StatusOr<std::shared_ptr<BlockingLease>> {
              if (!c.ok()) return c.status();
              auto blk_impl = std::make_shared<BlockingLease::Impl>();
              blk_impl->conn = conn;
              return std::shared_ptr<BlockingLease>(
                  new BlockingLease(std::move(blk_impl)));
            });
      });
}

a11::Future<std::shared_ptr<Subscription>> Client::SubscribeInternal(
    const std::shared_ptr<Impl>& impl, std::string channel, bool is_pattern,
    OnMessage on_message, absl::Time deadline) {
  if (channel.empty()) {
    return a11::FailedFuture<std::shared_ptr<Subscription>>(
        absl::InvalidArgumentError("Redis channel/pattern must not be empty"));
  }
  const absl::Time now = absl::Now();
  const absl::Time timeout_deadline =
      impl->options.command_timeout == absl::InfiniteDuration()
          ? absl::InfiniteFuture()
          : now + impl->options.command_timeout;
  if (deadline == absl::InfiniteFuture() || timeout_deadline < deadline) {
    deadline = timeout_deadline;
  }
  if (deadline <= now) {
    impl->global_metrics.timeouts_subscribe.fetch_add(
        1, std::memory_order_relaxed);
    return a11::FailedFuture<std::shared_ptr<Subscription>>(WithDispatchState(
        absl::DeadlineExceededError(
            "Redis subscribe deadline already elapsed"),
        DispatchState::kNotSubmitted));
  }

  auto state = std::make_shared<Subscription::State>(
      std::move(channel), is_pattern, std::move(on_message),
      impl->options.max_pending_subscription_callbacks);
  auto subscription = Subscription::MakeForClient(state);
  const std::weak_ptr<Client::Impl> weak_impl = impl;
  const std::string channel_name = state->channel;
  state->on_release = [weak_impl, channel_name,
                       is_pattern](const Subscription::State* value) {
    if (auto active_impl = weak_impl.lock()) {
      RedisIoLoop::Instance()
          .Post(
              [active_impl, channel_name, is_pattern, value] {
                active_impl->RemoveSubscription(channel_name, is_pattern, value);
              },
              active_impl.get())
          .IgnoreError();
    }
  };

  auto result =
      std::make_shared<PendingResult<std::shared_ptr<Subscription>>>();
  a11::Future<std::shared_ptr<Subscription>> future = result->promise.future();
  const std::weak_ptr<Subscription::State> weak_state = state;
  result->promise
      .SetCancellationCallback([weak_state, result] {
        if (auto active = weak_state.lock()) {
          active->FailIfNotReady(absl::CancelledError(
              "Redis subscribe operation was cancelled"));
        }
        result->Fail(absl::CancelledError(
            "Redis subscribe operation was cancelled"));
      })
      .IgnoreError();

  state->ready.OnReady(
      [result, subscription](const absl::StatusOr<a11::Unit>& ready) {
        if (!ready.ok()) {
          result->Fail(ready.status());
        } else {
          result->Complete(subscription);
        }
      });

  // Cancellable ack timer that ONLY fires if subscription is NOT yet ready!
  if (deadline != absl::InfiniteFuture()) {
    thread::Timer timer = thread::ScheduleAt(deadline, [weak_state, weak_impl] {
      if (auto active = weak_state.lock()) {
        bool was_ready = false;
        {
          thread::MutexLock lock(&active->mu);
          was_ready = active->ready_completed;
        }
        if (!was_ready) {
          if (auto imp = weak_impl.lock()) {
            imp->global_metrics.timeouts_subscribe.fetch_add(
                1, std::memory_order_relaxed);
          }
          active->FailIfNotReady(WithDispatchState(
              absl::DeadlineExceededError(
                  "Redis did not acknowledge the subscription before the "
                  "deadline"),
              DispatchState::kSubmittedOutcomeUnknown));
        }
      }
    });
    thread::MutexLock lock(&state->mu);
    if (!state->ready_completed && !state->terminal_status.has_value()) {
      state->ack_timer = std::move(timer);
    } else {
      timer.Cancel();
    }
  }

  absl::Status queued = RedisIoLoop::Instance().Post(
      [impl, state] { impl->RegisterSubscription(state); }, impl.get());
  if (!queued.ok()) {
    state->Fail(std::move(queued));
  }
  return future;
}

a11::Future<std::shared_ptr<Subscription>> Client::Subscribe(
    std::string channel, absl::Time deadline) {
  return Subscribe(std::move(channel), OnMessage{}, deadline);
}

a11::Future<std::shared_ptr<Subscription>> Client::Subscribe(
    std::string channel, OnMessage on_message, absl::Time deadline) {
  return SubscribeInternal(impl_, std::move(channel), /*is_pattern=*/false,
                           std::move(on_message), deadline);
}

a11::Future<std::shared_ptr<Subscription>> Client::PSubscribe(
    const Pattern& pattern, OnMessage on_message, absl::Time deadline) {
  return SubscribeInternal(impl_, pattern.str(), /*is_pattern=*/true,
                           std::move(on_message), deadline);
}

absl::Status Client::Close() {
  return impl_->RequestClose(/*join_dedicated=*/true);
}

absl::StatusOr<std::shared_ptr<Client>> DefaultClient() {
  thread::MutexLock lock(&DefaultClientMutex());
  std::shared_ptr<Client>& stored = DefaultClientStorage();
  if (stored != nullptr) {
    return stored;
  }
  ABSL_ASSIGN_OR_RETURN(ClientOptions options,
                        ClientOptions::FromEnvironment());
  ABSL_ASSIGN_OR_RETURN(stored, Client::CreateShared(std::move(options)));
  return stored;
}

absl::Status SetDefaultClient(std::shared_ptr<Client> client) {
  if (client == nullptr) {
    return absl::InvalidArgumentError("Default Redis client must not be null");
  }
  thread::MutexLock lock(&DefaultClientMutex());
  DefaultClientStorage() = std::move(client);
  return absl::OkStatus();
}

void ResetDefaultClient() {
  thread::MutexLock lock(&DefaultClientMutex());
  DefaultClientStorage().reset();
}

}  // namespace a11::redis
