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

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <uvw.hpp>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/container/flat_hash_map.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/cord.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <hiredis/async.h>
#include <hiredis/hiredis.h>
#include <hiredis/read.h>
#include <uv.h>
#include <uvw/async.h>
#include <uvw/loop.h>
#if __has_include(<hiredis/adapters/libuv.h>)
#include <hiredis/adapters/libuv.h>
#else
#include <adapters/libuv.h>
#endif

#include "a11/concurrency/future.h"
#include "a11/internal/environment.h"
#include "a11/percent.h"
#include "redis/reply.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::redis {
namespace {

constexpr size_t kMaximumReplyDepth = 64;
constexpr size_t kMaximumReplyElements = 1000000;
constexpr std::string_view kRedisErrorPayload = "type.a11.dev/redis-error+text";

absl::Status RedisErrorStatus(std::string message) {
  const std::string upper = absl::AsciiStrToUpper(message);
  absl::Status status;
  if (absl::StartsWith(upper, "NOAUTH") ||
      absl::StartsWith(upper, "WRONGPASS")) {
    status = absl::UnauthenticatedError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "NOPERM")) {
    status = absl::PermissionDeniedError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "NOSCRIPT")) {
    status = absl::NotFoundError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "LOADING") ||
             absl::StartsWith(upper, "BUSY")) {
    status = absl::UnavailableError(absl::StrCat("Redis: ", message));
  } else {
    status = absl::FailedPreconditionError(absl::StrCat("Redis: ", message));
  }
  status.SetPayload(kRedisErrorPayload, absl::Cord(std::move(message)));
  return status;
}

absl::StatusOr<Reply> ParseReply(const redisReply* reply, size_t depth) {
  if (reply == nullptr) {
    return absl::UnavailableError("Redis returned a null reply");
  }
  if (depth > kMaximumReplyDepth) {
    return absl::ResourceExhaustedError("Redis reply nesting is too deep");
  }
  if (reply->elements > kMaximumReplyElements) {
    return absl::ResourceExhaustedError("Redis reply has too many elements");
  }

  const auto bytes = [reply]() -> absl::StatusOr<std::string> {
    if (reply->str == nullptr && reply->len != 0) {
      return absl::DataLossError(
          "Redis returned a null string pointer with a nonzero length");
    }
    return std::string(reply->str == nullptr ? "" : reply->str, reply->len);
  };
  const auto aggregate = [reply,
                          depth](ReplyType type) -> absl::StatusOr<Reply> {
    std::vector<Reply> values;
    values.reserve(reply->elements);
    for (size_t index = 0; index < reply->elements; ++index) {
      ABSL_ASSIGN_OR_RETURN(Reply child,
                            ParseReply(reply->element[index], depth + 1));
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
      return RedisErrorStatus(std::move(value));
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
    case REDIS_REPLY_BIGNUM: {
      ABSL_ASSIGN_OR_RETURN(std::string value, bytes());
      return Reply::String(std::move(value));
    }
#endif
#ifdef REDIS_REPLY_VERB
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

absl::StatusOr<Reply> ParseReply(const redisReply* reply) {
  return ParseReply(reply, 0);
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

  absl::Status Post(std::function<void()> work) {
    if (!work) {
      return absl::InvalidArgumentError("Redis I/O work must be callable");
    }
    {
      thread::MutexLock lock(&mu_);
      if (!running_) {
        return absl::FailedPreconditionError("The Redis I/O loop is stopped");
      }
      work_.push_back(std::move(work));
    }
    const int result = async_->send();
    if (result != 0) {
      return absl::InternalError(
          absl::StrCat("uv_async_send failed: ", uv_strerror(result)));
    }
    return absl::OkStatus();
  }

  [[nodiscard]] uv_loop_t* loop() const { return loop_->raw(); }

 private:
  friend class absl::NoDestructor<RedisIoLoop>;

  RedisIoLoop() {
    loop_ = uvw::loop::create();
    async_ = loop_->resource<uvw::async_handle>();
    const int initialized = async_->init();
    if (initialized != 0) {
      LOG(FATAL) << "Could not initialize the Redis libuv executor: "
                 << uv_strerror(initialized);
    }
    async_->on<uvw::async_event>(
        [this](const uvw::async_event&, uvw::async_handle&) { Drain(); });
    thread_ = std::thread([this] {
      {
        thread::MutexLock lock(&mu_);
        started_ = true;
        cv_.SignalAll();
      }
      loop_->run();
      thread::MutexLock lock(&mu_);
      running_ = false;
    });
    thread::MutexLock lock(&mu_);
    while (!started_) {
      cv_.Wait(&mu_);
    }
  }

  void Drain() {
    std::deque<std::function<void()>> work;
    {
      thread::MutexLock lock(&mu_);
      work.swap(work_);
    }
    for (auto& item : work) {
      item();
    }
  }

  thread::Mutex mu_;
  thread::CondVar cv_;
  bool running_ ABSL_GUARDED_BY(mu_) = true;
  bool started_ ABSL_GUARDED_BY(mu_) = false;
  std::deque<std::function<void()>> work_ ABSL_GUARDED_BY(mu_);
  std::shared_ptr<uvw::loop> loop_;
  std::shared_ptr<uvw::async_handle> async_;
  std::thread thread_;
};

template <typename T>
struct PendingResult {
  std::atomic<bool> completed = false;
  a11::Promise<T> promise;

  [[nodiscard]] bool TryComplete() {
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
  const std::optional<absl::Cord> payload =
      status.GetPayload(kRedisErrorPayload);
  if (!payload.has_value()) {
    return false;
  }
  return absl::StartsWithIgnoreCase(std::string(*payload), "NOSCRIPT");
}

struct CommandRequest : PendingResult<Reply> {
  std::vector<std::string> parts;
  std::shared_ptr<const std::string> fallback_script;
  std::weak_ptr<Client::Impl> fallback_impl;
  bool use_fallback_script = false;
};

struct CommandToken {
  std::shared_ptr<CommandRequest> request;
};

void CommandCallback(redisAsyncContext* context, void* hiredis_reply,
                     void* private_data);

thread::Mutex& DefaultClientMutex() {
  static absl::NoDestructor<thread::Mutex> mu;
  return *mu;
}

std::shared_ptr<Client>& DefaultClientStorage() {
  static absl::NoDestructor<std::shared_ptr<Client>> client;
  return *client;
}

}  // namespace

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
  return absl::OkStatus();
}

absl::StatusOr<ClientOptions> ClientOptions::FromUrl(std::string_view url) {
  constexpr std::string_view kScheme = "redis://";
  if (absl::StartsWith(url, "rediss://")) {
    return absl::UnimplementedError(
        "rediss:// is not enabled; use a TLS-terminating Redis proxy");
  }
  if (!absl::StartsWith(url, kScheme)) {
    return absl::InvalidArgumentError("Redis URL must start with redis://");
  }
  std::string_view remainder = url.substr(kScheme.size());
  const size_t query = remainder.find_first_of("?#");
  if (query != std::string_view::npos) {
    return absl::InvalidArgumentError(
        "Redis URL query strings and fragments are not supported");
  }

  ClientOptions options;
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
      ABSL_ASSIGN_OR_RETURN(options.password,
                            PercentDecode(user_info.substr(colon + 1)));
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
  ABSL_RETURN_IF_ERROR(options.Validate());
  return options;
}

absl::StatusOr<ClientOptions> ClientOptions::FromEnvironment() {
  if (std::optional<std::string> url = EnvironmentValue("A11_REDIS_URL")) {
    return FromUrl(*url);
  }

  ClientOptions options;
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
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_CLIENT_NAME")) {
    options.client_name = std::move(*value);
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
  ABSL_RETURN_IF_ERROR(options.Validate());
  return options;
}

struct Subscription::State
    : public std::enable_shared_from_this<Subscription::State> {
  struct Waiter : PendingResult<std::uint64_t> {
    explicit Waiter(std::uint64_t requested_generation)
        : after(requested_generation) {}

    std::uint64_t after;
  };

  explicit State(std::string subscribed_channel)
      : channel(std::move(subscribed_channel)), ready(ready_promise.future()) {}

  void MarkReady() {
    bool complete = false;
    {
      thread::MutexLock lock(&mu);
      if (!ready_completed && !terminal_status.has_value()) {
        ready_completed = true;
        complete = true;
      }
    }
    if (complete) {
      ready_promise.SetValue(a11::Unit{}).IgnoreError();
    }
  }

  void Notify() {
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
        for (auto iterator = waiters.begin(); iterator != waiters.end();) {
          if ((*iterator)->after < published && (*iterator)->TryComplete()) {
            completions.push_back(*iterator);
            iterator = waiters.erase(iterator);
          } else {
            ++iterator;
          }
        }
      }
    }
    if (!overflow.ok()) {
      Fail(std::move(overflow));
      return;
    }
    for (const auto& waiter : completions) {
      waiter->promise.SetValue(published).IgnoreError();
    }
  }

  void Fail(absl::Status status) {
    if (status.ok()) {
      status = absl::UnknownError("Redis subscription failed without an error");
    }
    std::vector<std::shared_ptr<Waiter>> pending;
    bool fail_ready = false;
    {
      thread::MutexLock lock(&mu);
      if (terminal_status.has_value()) {
        return;
      }
      terminal_status = status;
      fail_ready = !ready_completed;
      ready_completed = true;
      pending.swap(waiters);
    }
    if (fail_ready) {
      ready_promise.SetStatus(status).IgnoreError();
    }
    for (const auto& waiter : pending) {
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
      } else {
        waiters.push_back(waiter);
      }
    }
    if (immediate.has_value()) {
      waiter->Complete(*immediate);
    } else if (failure.has_value()) {
      waiter->Fail(*failure);
    }

    if (!waiter->completed.load(std::memory_order_acquire) &&
        deadline != absl::InfiniteFuture()) {
      thread::PostAt(deadline, [weak_state, weak_waiter] {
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
  std::uint64_t generation ABSL_GUARDED_BY(mu) = 0;
  bool ready_completed ABSL_GUARDED_BY(mu) = false;
  std::optional<absl::Status> terminal_status ABSL_GUARDED_BY(mu);
  std::vector<std::shared_ptr<Waiter>> waiters ABSL_GUARDED_BY(mu);
  a11::Promise<a11::Unit> ready_promise;
  a11::Future<a11::Unit> ready;
  std::function<void(const State*)> on_release;
};

struct Client::Impl : public std::enable_shared_from_this<Client::Impl> {
  struct QueuedCommand {
    std::shared_ptr<CommandRequest> request;
  };

  struct Channel {
    bool command_sent = false;
    bool subscribed = false;
    bool unsubscribe_after_ack = false;
    std::vector<std::weak_ptr<Subscription::State>> listeners;
  };

  struct InitializationToken {
    std::shared_ptr<Impl> impl;
    bool subscriber = false;
    size_t command_index = 0;
  };

  explicit Impl(ClientOptions client_options)
      : options(std::move(client_options)), ready(ready_promise.future()) {}

  void Start() {
    self_keepalive = shared_from_this();
    absl::Status queued = RedisIoLoop::Instance().Post(
        [self = shared_from_this()] { self->StartOnLoop(); });
    if (!queued.ok()) {
      Fail(std::move(queued));
      self_keepalive.reset();
    }
  }

  static void ConnectCallback(const redisAsyncContext* context, int status) {
    auto* impl = static_cast<Impl*>(context->data);
    if (impl != nullptr) {
      impl->OnConnect(const_cast<redisAsyncContext*>(context), status);
    }
  }

  static void DisconnectCallback(const redisAsyncContext* context, int status) {
    auto* impl = static_cast<Impl*>(context->data);
    if (impl != nullptr) {
      impl->OnDisconnect(const_cast<redisAsyncContext*>(context), status);
    }
  }

  static void InitializationCallback(redisAsyncContext* context,
                                     void* hiredis_reply, void* private_data) {
    std::unique_ptr<InitializationToken> token(
        static_cast<InitializationToken*>(private_data));
    if (token == nullptr || token->impl == nullptr) {
      return;
    }
    if (hiredis_reply == nullptr) {
      const std::string detail =
          context == nullptr || context->errstr == nullptr ? "connection closed"
                                                           : context->errstr;
      token->impl->Fail(absl::UnavailableError(
          absl::StrCat("Redis initialization failed: ", detail)));
      return;
    }
    absl::StatusOr<Reply> parsed =
        ParseReply(static_cast<const redisReply*>(hiredis_reply));
    if (!parsed.ok()) {
      token->impl->Fail(parsed.status());
      return;
    }
    token->impl->SendInitialization(context, token->subscriber,
                                    token->command_index + 1);
  }

  static void PubSubCallback(redisAsyncContext* context, void* hiredis_reply,
                             void* private_data) {
    auto* impl = static_cast<Impl*>(private_data);
    if (impl == nullptr) {
      return;
    }
    if (hiredis_reply == nullptr) {
      const std::string detail =
          context == nullptr || context->errstr == nullptr ? "connection closed"
                                                           : context->errstr;
      impl->Fail(absl::UnavailableError(
          absl::StrCat("Redis subscription failed: ", detail)));
      return;
    }
    impl->OnPubSubReply(static_cast<const redisReply*>(hiredis_reply));
  }

  void StartOnLoop() {
    if (closing || terminal_status.has_value()) {
      return;
    }
    absl::StatusOr<redisAsyncContext*> command = CreateContext();
    if (!command.ok()) {
      Fail(command.status());
      return;
    }
    command_context = *command;
    absl::StatusOr<redisAsyncContext*> subscriber = CreateContext();
    if (!subscriber.ok()) {
      Fail(subscriber.status());
      return;
    }
    subscriber_context = *subscriber;
  }

  absl::StatusOr<redisAsyncContext*> CreateContext() {
    redisOptions hiredis_options{};
    timeval timeout = absl::ToTimeval(options.connect_timeout);
    hiredis_options.connect_timeout = &timeout;
    REDIS_OPTIONS_SET_TCP(&hiredis_options, options.host.c_str(), options.port);
    redisAsyncContext* context = redisAsyncConnectWithOptions(&hiredis_options);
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
    context->data = this;
    if (redisLibuvAttach(context, RedisIoLoop::Instance().loop()) != REDIS_OK) {
      context->data = nullptr;
      redisAsyncFree(context);
      return absl::InternalError("Could not attach hiredis to libuv");
    }
    if (redisAsyncSetConnectCallback(context, ConnectCallback) != REDIS_OK ||
        redisAsyncSetDisconnectCallback(context, DisconnectCallback) !=
            REDIS_OK) {
      context->data = nullptr;
      redisAsyncFree(context);
      return absl::InternalError("Could not install hiredis callbacks");
    }
    return context;
  }

  std::vector<std::vector<std::string>> InitializationCommands(
      bool subscriber) const {
    std::vector<std::vector<std::string>> commands;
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
          {"CLIENT", "SETNAME",
           absl::StrCat(options.client_name, subscriber ? "-subscriber" : "")});
    }
    return commands;
  }

  void SendInitialization(redisAsyncContext* context, bool subscriber,
                          size_t command_index) {
    if (terminal_status.has_value() || closing) {
      return;
    }
    const std::vector<std::vector<std::string>> commands =
        InitializationCommands(subscriber);
    if (command_index == commands.size()) {
      if (subscriber) {
        subscriber_initialized = true;
      } else {
        command_initialized = true;
      }
      MaybeReady();
      return;
    }
    const std::vector<std::string>& parts = commands[command_index];
    std::vector<const char*> values;
    std::vector<size_t> lengths;
    values.reserve(parts.size());
    lengths.reserve(parts.size());
    for (const std::string& part : parts) {
      values.push_back(part.data());
      lengths.push_back(part.size());
    }
    auto* token = new InitializationToken{
        .impl = shared_from_this(),
        .subscriber = subscriber,
        .command_index = command_index,
    };
    const int result = redisAsyncCommandArgv(
        context, InitializationCallback, token, static_cast<int>(values.size()),
        values.data(), lengths.data());
    if (result != REDIS_OK) {
      delete token;
      Fail(absl::UnavailableError("Could not queue Redis initialization"));
    }
  }

  void OnConnect(redisAsyncContext* context, int status) {
    if (status != REDIS_OK) {
      const std::string detail =
          context->errstr == nullptr ? "connection failed" : context->errstr;
      Fail(absl::UnavailableError(absl::StrCat("Could not connect to Redis at ",
                                               options.host, ":", options.port,
                                               ": ", detail)));
      return;
    }
    if (context == command_context) {
      SendInitialization(context, false, 0);
    } else if (context == subscriber_context) {
      SendInitialization(context, true, 0);
    } else {
      Fail(absl::InternalError("Unknown hiredis context connected"));
    }
  }

  void OnDisconnect(redisAsyncContext* context, int status) {
    if (context == command_context) {
      command_context = nullptr;
    }
    if (context == subscriber_context) {
      subscriber_context = nullptr;
    }
    if (!closing && !terminal_status.has_value()) {
      const std::string detail =
          status == REDIS_OK || context->errstr == nullptr ? "connection closed"
                                                           : context->errstr;
      Fail(absl::UnavailableError(
          absl::StrCat("Disconnected from Redis: ", detail)));
    }
    MaybeRelease();
  }

  void MaybeReady() {
    if (!command_initialized || !subscriber_initialized || ready_completed ||
        terminal_status.has_value() || closing) {
      return;
    }
    ready_completed = true;
    ready_promise.SetValue(a11::Unit{}).IgnoreError();

    std::vector<QueuedCommand> commands;
    commands.swap(queued_commands);
    for (QueuedCommand& command : commands) {
      SendCommand(command.request);
    }
    for (auto& [channel, state] : channels) {
      EnsureSubscribed(channel, &state);
    }
  }

  void QueueOrSend(std::shared_ptr<CommandRequest> request) {
    if (request->completed.load(std::memory_order_acquire)) {
      return;
    }
    if (terminal_status.has_value()) {
      request->Fail(*terminal_status);
      return;
    }
    if (closing) {
      request->Fail(absl::CancelledError("Redis client is closing"));
      return;
    }
    if (!ready_completed) {
      queued_commands.push_back(QueuedCommand{.request = std::move(request)});
      return;
    }
    SendCommand(request);
  }

  void SendCommand(const std::shared_ptr<CommandRequest>& request) {
    if (request->completed.load(std::memory_order_acquire)) {
      return;
    }
    if (command_context == nullptr || terminal_status.has_value()) {
      request->Fail(terminal_status.value_or(
          absl::UnavailableError("Redis command connection is unavailable")));
      return;
    }
    std::vector<const char*> values;
    std::vector<size_t> lengths;
    values.reserve(request->parts.size());
    lengths.reserve(request->parts.size());
    for (size_t index = 0; index < request->parts.size(); ++index) {
      if (index == 1 && request->use_fallback_script &&
          request->fallback_script != nullptr) {
        values.push_back(request->fallback_script->data());
        lengths.push_back(request->fallback_script->size());
      } else {
        values.push_back(request->parts[index].data());
        lengths.push_back(request->parts[index].size());
      }
    }
    auto* token = new CommandToken{.request = request};
    const int result = redisAsyncCommandArgv(
        command_context, CommandCallback, token,
        static_cast<int>(values.size()), values.data(), lengths.data());
    if (result != REDIS_OK) {
      delete token;
      request->Fail(absl::UnavailableError("Could not queue Redis command"));
    }
  }

  void RegisterSubscription(
      const std::shared_ptr<Subscription::State>& listener) {
    if (terminal_status.has_value()) {
      listener->Fail(*terminal_status);
      return;
    }
    if (closing) {
      listener->Fail(absl::CancelledError("Redis client is closing"));
      return;
    }
    Channel& channel = channels[listener->channel];
    channel.listeners.push_back(listener);
    if (channel.subscribed) {
      listener->MarkReady();
      return;
    }
    if (ready_completed) {
      EnsureSubscribed(listener->channel, &channel);
    }
  }

  void EnsureSubscribed(std::string_view name, Channel* channel) {
    RemoveExpiredListeners(channel);
    if (channel->listeners.empty() || channel->command_sent ||
        channel->subscribed || subscriber_context == nullptr) {
      return;
    }
    const std::array<std::string_view, 2> parts{"SUBSCRIBE", name};
    std::array<const char*, 2> values{parts[0].data(), parts[1].data()};
    const std::array<size_t, 2> lengths{parts[0].size(), parts[1].size()};
    const int result = redisAsyncCommandArgv(
        subscriber_context, PubSubCallback, this,
        static_cast<int>(values.size()), values.data(), lengths.data());
    if (result != REDIS_OK) {
      Fail(absl::UnavailableError("Could not queue Redis SUBSCRIBE"));
      return;
    }
    channel->command_sent = true;
  }

  void RemoveSubscription(std::string_view channel_name,
                          const Subscription::State* listener) {
    const auto found = channels.find(channel_name);
    if (found == channels.end()) {
      return;
    }
    Channel& channel = found->second;
    std::erase_if(channel.listeners,
                  [listener](const std::weak_ptr<Subscription::State>& weak) {
                    const std::shared_ptr<Subscription::State> candidate =
                        weak.lock();
                    return candidate == nullptr || candidate.get() == listener;
                  });
    if (!channel.listeners.empty()) {
      return;
    }
    if (channel.subscribed) {
      SendUnsubscribe(channel_name, &channel);
    } else if (channel.command_sent) {
      channel.unsubscribe_after_ack = true;
    } else {
      channels.erase(found);
    }
  }

  void SendUnsubscribe(std::string_view name, Channel* channel) {
    if (subscriber_context == nullptr) {
      return;
    }
    const std::array<std::string_view, 2> parts{"UNSUBSCRIBE", name};
    std::array<const char*, 2> values{parts[0].data(), parts[1].data()};
    const std::array<size_t, 2> lengths{parts[0].size(), parts[1].size()};
    if (redisAsyncCommandArgv(subscriber_context, PubSubCallback, this,
                              static_cast<int>(values.size()), values.data(),
                              lengths.data()) != REDIS_OK) {
      Fail(absl::UnavailableError("Could not queue Redis UNSUBSCRIBE"));
      return;
    }
    channel->subscribed = false;
    channel->unsubscribe_after_ack = false;
  }

  static void RemoveExpiredListeners(Channel* channel) {
    std::erase_if(channel->listeners,
                  [](const std::weak_ptr<Subscription::State>& listener) {
                    return listener.expired();
                  });
  }

  void OnPubSubReply(const redisReply* hiredis_reply) {
    absl::StatusOr<Reply> parsed = ParseReply(hiredis_reply);
    if (!parsed.ok()) {
      Fail(parsed.status());
      return;
    }
    absl::StatusOr<const std::vector<Reply>*> elements = parsed->AsElements();
    if (!elements.ok() || (*elements)->size() < 3) {
      Fail(absl::DataLossError("Malformed Redis Pub/Sub reply"));
      return;
    }
    absl::StatusOr<std::string> type = (**elements)[0].AsString();
    absl::StatusOr<std::string> channel_name = (**elements)[1].AsString();
    if (!type.ok() || !channel_name.ok()) {
      Fail(absl::DataLossError("Redis Pub/Sub reply fields are not strings"));
      return;
    }
    const auto found = channels.find(*channel_name);
    if (found == channels.end()) {
      return;
    }
    Channel& channel = found->second;
    RemoveExpiredListeners(&channel);
    if (*type == "subscribe") {
      channel.command_sent = false;
      channel.subscribed = true;
      for (const auto& weak : channel.listeners) {
        if (const std::shared_ptr<Subscription::State> listener = weak.lock()) {
          listener->MarkReady();
        }
      }
      if (channel.listeners.empty() || channel.unsubscribe_after_ack) {
        SendUnsubscribe(*channel_name, &channel);
      }
      return;
    }
    if (*type == "unsubscribe") {
      channel.command_sent = false;
      channel.subscribed = false;
      if (channel.listeners.empty()) {
        channels.erase(found);
      } else {
        EnsureSubscribed(*channel_name, &channel);
      }
      return;
    }
    if (*type != "message") {
      Fail(absl::DataLossError(
          absl::StrCat("Unexpected Redis Pub/Sub frame: ", *type)));
      return;
    }
    for (const auto& weak : channel.listeners) {
      if (const std::shared_ptr<Subscription::State> listener = weak.lock()) {
        listener->Notify();
      }
    }
  }

  void Fail(absl::Status status) {
    if (status.ok()) {
      status = absl::UnknownError("Redis client failed without an error");
    }
    if (terminal_status.has_value()) {
      return;
    }
    terminal_status = status;
    if (!ready_completed) {
      ready_completed = true;
      ready_promise.SetStatus(status).IgnoreError();
    }
    std::vector<QueuedCommand> commands;
    commands.swap(queued_commands);
    for (QueuedCommand& command : commands) {
      command.request->Fail(status);
    }
    for (auto& [name, channel] : channels) {
      (void)name;
      for (const auto& weak : channel.listeners) {
        if (const std::shared_ptr<Subscription::State> listener = weak.lock()) {
          listener->Fail(status);
        }
      }
    }
    channels.clear();
    if (command_context != nullptr) {
      redisAsyncDisconnect(command_context);
    }
    if (subscriber_context != nullptr) {
      redisAsyncDisconnect(subscriber_context);
    }
    MaybeRelease();
  }

  absl::Status RequestClose() {
    if (close_requested.exchange(true, std::memory_order_acq_rel)) {
      return absl::OkStatus();
    }
    ABSL_RETURN_IF_ERROR(RedisIoLoop::Instance().Post(
        [self = shared_from_this()] { self->CloseOnLoop(); }));
    return absl::OkStatus();
  }

  void CloseOnLoop() {
    if (closing) {
      return;
    }
    closing = true;
    Fail(absl::CancelledError("Redis client was closed"));
  }

  void MaybeRelease() {
    if ((terminal_status.has_value() || closing) &&
        command_context == nullptr && subscriber_context == nullptr) {
      std::shared_ptr<Impl> keepalive = std::move(self_keepalive);
      (void)keepalive;
    }
  }

  const ClientOptions options;
  a11::Promise<a11::Unit> ready_promise;
  a11::Future<a11::Unit> ready;
  std::shared_ptr<Impl> self_keepalive;
  std::atomic<bool> close_requested = false;

  // All fields below are confined to RedisIoLoop's thread.
  redisAsyncContext* command_context = nullptr;
  redisAsyncContext* subscriber_context = nullptr;
  bool command_initialized = false;
  bool subscriber_initialized = false;
  bool ready_completed = false;
  bool closing = false;
  std::optional<absl::Status> terminal_status;
  std::vector<QueuedCommand> queued_commands;
  absl::flat_hash_map<std::string, Channel> channels;
};

namespace {

void CommandCallback(redisAsyncContext* context, void* hiredis_reply,
                     void* private_data) {
  std::unique_ptr<CommandToken> token(static_cast<CommandToken*>(private_data));
  if (token == nullptr || token->request == nullptr ||
      token->request->completed.load(std::memory_order_acquire)) {
    return;
  }
  if (hiredis_reply == nullptr) {
    const std::string detail = context == nullptr || context->errstr == nullptr
                                   ? "connection closed"
                                   : context->errstr;
    token->request->Fail(
        absl::UnavailableError(absl::StrCat("Redis command failed: ", detail)));
    return;
  }
  absl::StatusOr<Reply> parsed =
      ParseReply(static_cast<const redisReply*>(hiredis_reply));
  if (!parsed.ok() && IsNoScriptError(parsed.status()) &&
      token->request->fallback_script != nullptr &&
      !token->request->use_fallback_script) {
    if (const std::shared_ptr<Client::Impl> impl =
            token->request->fallback_impl.lock()) {
      token->request->parts[0] = "EVAL";
      token->request->use_fallback_script = true;
      impl->SendCommand(token->request);
      return;
    }
  }
  token->request->Complete(std::move(parsed));
}

}  // namespace

Subscription::~Subscription() {
  if (state_ == nullptr) {
    return;
  }
  State* identity = state_.get();
  std::function<void(const State*)> release = state_->on_release;
  state_->Fail(absl::CancelledError("Redis subscription was released"));
  if (release) {
    release(identity);
  }
}

std::string Subscription::channel() const {
  return state_->channel;
}

std::uint64_t Subscription::generation() const {
  thread::MutexLock lock(&state_->mu);
  return state_->generation;
}

a11::Future<std::uint64_t> Subscription::Wait(std::uint64_t after,
                                              absl::Time deadline) {
  return state_->Wait(after, deadline);
}

Client::Client(ClientOptions options) : init_options_(std::move(options)) {}

absl::Status Client::Initialize() {
  ABSL_RETURN_IF_ERROR(init_options_.Validate());
  impl_ = std::make_shared<Impl>(std::move(init_options_));
  impl_->Start();
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<Client>> Client::CreateShared(
    ClientOptions options) {
  return a11::Factory<Client>::CreateShared(std::move(options));
}

Client::~Client() {
  if (impl_ != nullptr) {
    impl_->RequestClose().IgnoreError();
  }
}

const ClientOptions& Client::options() const {
  return impl_->options;
}

a11::Future<a11::Unit> Client::Ready() const {
  return impl_->ready;
}

a11::Future<Reply> Client::Command(std::vector<std::string> parts,
                                   absl::Time deadline) {
  if (parts.empty() || parts.front().empty()) {
    return a11::FailedFuture<Reply>(
        absl::InvalidArgumentError("Redis command must not be empty"));
  }
  if (parts.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return a11::FailedFuture<Reply>(
        absl::ResourceExhaustedError("Redis command has too many arguments"));
  }
  auto request = std::make_shared<CommandRequest>();
  request->parts = std::move(parts);
  a11::Future<Reply> future = request->promise.future();
  const std::weak_ptr<CommandRequest> weak_request = request;
  request->promise
      .SetCancellationCallback([weak_request] {
        if (const std::shared_ptr<CommandRequest> pending =
                weak_request.lock()) {
          pending->Fail(absl::CancelledError("Redis command was cancelled"));
        }
      })
      .IgnoreError();

  const absl::Time timeout_deadline =
      impl_->options.command_timeout == absl::InfiniteDuration()
          ? absl::InfiniteFuture()
          : absl::Now() + impl_->options.command_timeout;
  if (deadline == absl::InfiniteFuture() || timeout_deadline < deadline) {
    deadline = timeout_deadline;
  }
  if (deadline != absl::InfiniteFuture()) {
    thread::PostAt(deadline, [weak_request] {
      if (const std::shared_ptr<CommandRequest> pending = weak_request.lock()) {
        pending->Fail(absl::DeadlineExceededError(
            "Redis command did not complete before the deadline"));
      }
    });
  }

  absl::Status queued = RedisIoLoop::Instance().Post(
      [impl = impl_, request] { impl->QueueOrSend(request); });
  if (!queued.ok()) {
    request->Fail(std::move(queued));
  }
  return future;
}

a11::Future<Reply> Client::Eval(std::string script,
                                std::vector<std::string> keys,
                                std::vector<std::string> arguments,
                                absl::Time deadline) {
  if (script.empty()) {
    return a11::FailedFuture<Reply>(
        absl::InvalidArgumentError("Redis script must not be empty"));
  }
  std::vector<std::string> command;
  command.reserve(keys.size() + arguments.size() + 3);
  command.emplace_back("EVAL");
  command.push_back(std::move(script));
  command.push_back(std::to_string(keys.size()));
  for (std::string& key : keys) {
    command.push_back(std::move(key));
  }
  for (std::string& argument : arguments) {
    command.push_back(std::move(argument));
  }
  return Command(std::move(command), deadline);
}

a11::Future<Reply> Client::EvalSha(std::string_view sha1,
                                   absl::Span<const std::string> keys,
                                   std::vector<std::string> arguments,
                                   absl::Time deadline) {
  if (sha1.empty()) {
    return a11::FailedFuture<Reply>(
        absl::InvalidArgumentError("Redis script SHA1 must not be empty"));
  }
  std::vector<std::string> command;
  command.reserve(keys.size() + arguments.size() + 3);
  command.emplace_back("EVALSHA");
  command.emplace_back(sha1);
  command.push_back(std::to_string(keys.size()));
  for (const std::string& key : keys) {
    command.push_back(key);
  }
  for (std::string& argument : arguments) {
    command.push_back(std::move(argument));
  }
  return Command(std::move(command), deadline);
}

a11::Future<Reply> Client::EvalShaWithFallback(
    std::string_view sha1, std::shared_ptr<const std::string> script,
    absl::Span<const std::string> keys, std::vector<std::string> arguments,
    absl::Time deadline) {
  if (sha1.empty()) {
    return a11::FailedFuture<Reply>(
        absl::InvalidArgumentError("Redis script SHA1 must not be empty"));
  }
  if (script == nullptr || script->empty()) {
    return a11::FailedFuture<Reply>(
        absl::InvalidArgumentError("Redis script must not be empty"));
  }
  const size_t total_parts = keys.size() + arguments.size() + 3;
  if (total_parts > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return a11::FailedFuture<Reply>(
        absl::ResourceExhaustedError("Redis command has too many arguments"));
  }
  auto request = std::make_shared<CommandRequest>();
  request->parts.reserve(total_parts);
  request->parts.emplace_back("EVALSHA");
  request->parts.emplace_back(sha1);
  request->parts.push_back(std::to_string(keys.size()));
  for (const std::string& key : keys) {
    request->parts.push_back(key);
  }
  for (std::string& argument : arguments) {
    request->parts.push_back(std::move(argument));
  }
  request->fallback_script = std::move(script);
  request->fallback_impl = impl_;

  a11::Future<Reply> future = request->promise.future();
  const std::weak_ptr<CommandRequest> weak_request = request;
  request->promise
      .SetCancellationCallback([weak_request] {
        if (const std::shared_ptr<CommandRequest> pending =
                weak_request.lock()) {
          pending->Fail(absl::CancelledError("Redis command was cancelled"));
        }
      })
      .IgnoreError();

  const absl::Time timeout_deadline =
      impl_->options.command_timeout == absl::InfiniteDuration()
          ? absl::InfiniteFuture()
          : absl::Now() + impl_->options.command_timeout;
  if (deadline == absl::InfiniteFuture() || timeout_deadline < deadline) {
    deadline = timeout_deadline;
  }
  if (deadline != absl::InfiniteFuture()) {
    thread::PostAt(deadline, [weak_request] {
      if (const std::shared_ptr<CommandRequest> pending = weak_request.lock()) {
        pending->Fail(absl::DeadlineExceededError(
            "Redis command did not complete before the deadline"));
      }
    });
  }

  absl::Status queued = RedisIoLoop::Instance().Post(
      [impl = impl_, request] { impl->QueueOrSend(request); });
  if (!queued.ok()) {
    request->Fail(std::move(queued));
  }
  return future;
}

a11::Future<std::shared_ptr<Subscription>> Client::Subscribe(
    std::string channel, absl::Time deadline) {
  if (channel.empty()) {
    return a11::FailedFuture<std::shared_ptr<Subscription>>(
        absl::InvalidArgumentError("Redis channel must not be empty"));
  }
  auto state = std::make_shared<Subscription::State>(std::move(channel));
  auto subscription = std::shared_ptr<Subscription>(new Subscription(state));
  const std::weak_ptr<Impl> weak_impl = impl_;
  const std::string channel_name = state->channel;
  state->on_release = [weak_impl,
                       channel_name](const Subscription::State* value) {
    if (const std::shared_ptr<Impl> impl = weak_impl.lock()) {
      RedisIoLoop::Instance()
          .Post([impl, channel_name, value] {
            impl->RemoveSubscription(channel_name, value);
          })
          .IgnoreError();
    }
  };

  auto result =
      std::make_shared<PendingResult<std::shared_ptr<Subscription>>>();
  a11::Future<std::shared_ptr<Subscription>> future = result->promise.future();
  const std::weak_ptr<Subscription::State> weak_state = state;
  result->promise
      .SetCancellationCallback([weak_state, result] {
        if (const std::shared_ptr<Subscription::State> active =
                weak_state.lock()) {
          active->Fail(
              absl::CancelledError("Redis subscribe operation was cancelled"));
        }
        result->Fail(
            absl::CancelledError("Redis subscribe operation was cancelled"));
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

  const absl::Time timeout_deadline =
      impl_->options.command_timeout == absl::InfiniteDuration()
          ? absl::InfiniteFuture()
          : absl::Now() + impl_->options.command_timeout;
  if (deadline == absl::InfiniteFuture() || timeout_deadline < deadline) {
    deadline = timeout_deadline;
  }
  if (deadline != absl::InfiniteFuture()) {
    thread::PostAt(deadline, [weak_state] {
      if (const std::shared_ptr<Subscription::State> active =
              weak_state.lock()) {
        active->Fail(absl::DeadlineExceededError(
            "Redis did not acknowledge the subscription before the deadline"));
      }
    });
  }

  absl::Status queued = RedisIoLoop::Instance().Post(
      [impl = impl_, state] { impl->RegisterSubscription(state); });
  if (!queued.ok()) {
    state->Fail(std::move(queued));
  }
  return future;
}

absl::Status Client::Close() {
  return impl_->RequestClose();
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
