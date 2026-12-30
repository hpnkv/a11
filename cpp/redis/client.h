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

/**
 * @file
 * @brief Hardened, fiber-aware asynchronous Redis client integrated with A11
 *        Futures, typed commands, trusted Lua scripts, isolated transaction and
 *        blocking leases, automatic recovery, and cluster routing.
 */

#ifndef A11_REDIS_CLIENT_H_
#define A11_REDIS_CLIENT_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>
#include <absl/types/span.h>

#include "a11/concurrency/future.h"
#include "a11/factory.h"
#include "redis/codec.h"
#include "redis/command.h"
#include "redis/key.h"
#include "redis/outcome.h"
#include "redis/reply.h"
#include "redis/script.h"

namespace a11::redis {

/** Connection, TLS, pooling, cluster, resource bound, and timeout policy. */
struct ClientOptions {
  std::string host = "127.0.0.1";
  int port = 6379;
  std::string username;
  std::string password;
  int database = 0;
  std::string client_name = "a11";

  // TLS settings (never silently downgraded to plaintext).
  bool tls = false;
  bool tls_verify_peer = true;
  std::string tls_ca_file;
  std::string tls_ca_path;
  std::string tls_client_cert_file;
  std::string tls_client_key_file;
  std::string tls_server_name;  // Optional SNI/SAN override.

  // Timeouts.
  absl::Duration connect_timeout = absl::Seconds(10);
  absl::Duration command_timeout = absl::Seconds(10);

  // Recovery & protocol.
  bool auto_reconnect = true;
  absl::Duration reconnect_initial_delay = absl::Milliseconds(50);
  absl::Duration reconnect_max_delay = absl::Seconds(5);
  bool resp3 = false;

  // Cluster routing.
  bool enable_cluster = false;
  int max_redirects = 5;

  // Pooling, sharded I/O scaling, & connection isolation bounds.
  size_t pool_size = 1;
  size_t io_threads = 1;
  size_t max_blocking_connections = 8;
  size_t max_transaction_connections = 16;

  // Resource & admission bounds.
  size_t max_pending_commands = 16384;
  size_t max_pending_bytes = 64 * 1024 * 1024;
  size_t max_reply_bytes = 64 * 1024 * 1024;
  size_t max_pipeline_size = 4096;
  size_t max_pending_subscription_callbacks = 4096;

  // Execution policy: disabled by default so arbitrary unrecognized commands
  // cannot be submitted on the shared client.
  bool allow_unsafe_raw_commands = false;

  absl::Status Validate() const;

  /** Parse a `redis://` or `rediss://` URL. Never includes password in errors. */
  static absl::StatusOr<ClientOptions> FromUrl(std::string_view url);

  /**
   * Read A11_REDIS_URL and/or A11_REDIS_* variables.
   * Individual timeout/client_name/CA overrides apply even when A11_REDIS_URL
   * is set.
   */
  static absl::StatusOr<ClientOptions> FromEnvironment();

  /** Secret-redacted diagnostic representation (never includes password). */
  [[nodiscard]] std::string DebugString() const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const ClientOptions& opts) {
    sink.Append(opts.DebugString());
  }

  friend bool operator==(const ClientOptions&, const ClientOptions&) = default;
};

class Client;

/**
 * A broadcast Redis Pub/Sub subscription supporting generation-based
 * invalidation waits, reconnect gap signals, and bounded payload delivery.
 */
class Subscription {
 public:
  struct State;

  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;
  ~Subscription();

  [[nodiscard]] std::string channel() const;
  [[nodiscard]] bool is_pattern() const;
  [[nodiscard]] std::uint64_t generation() const;
  /**
   * Monotonic counter incremented whenever the Pub/Sub connection reconnects
   * after a disconnect gap. Consumers should re-read authoritative state when
   * `reconnect_epoch()` advances.
   */
  [[nodiscard]] std::uint64_t reconnect_epoch() const;

  /** Wait until a message or reconnect gap advances generation beyond `after`. */
  a11::Future<std::uint64_t> Wait(std::uint64_t after, absl::Time deadline);

  /** Wait indefinitely until a message or gap advances generation. */
  a11::Future<std::uint64_t> Wait(std::uint64_t after) {
    return Wait(after, absl::InfiniteFuture());
  }

 private:
  friend class Client;

  static std::shared_ptr<Subscription> MakeForClient(
      std::shared_ptr<State> state) {
    return std::shared_ptr<Subscription>(new Subscription(std::move(state)));
  }

  explicit Subscription(std::shared_ptr<State> state)
      : state_(std::move(state)) {}

  std::shared_ptr<State> state_;
};

/**
 * Result of `Transaction::Exec()` preserving transaction abort vs per-command
 * outcomes (including nested Redis errors at their exact positions).
 */
struct ExecResult {
  /** True when EXEC returned nil (e.g. a WATCHed key was modified). */
  bool aborted = false;
  /** Per-queued-command outcomes (populated when `!aborted`). */
  std::vector<absl::StatusOr<Reply>> results;

  [[nodiscard]] bool ok() const noexcept {
    if (aborted) return false;
    for (const auto& r : results) {
      if (!r.ok()) return false;
    }
    return true;
  }
};

/**
 * Exclusive RAII lease over a dedicated Redis connection for `WATCH` / reads /
 * `MULTI` / queued commands / `EXEC` or `DISCARD`.
 *
 * Isolates transaction state completely from the shared multiplexed connection
 * so other fibers can never enter this transaction. Destructor never blocks:
 * any unfinished transaction is cleaned up or retired asynchronously.
 */
class Transaction {
 public:
  struct Impl;

  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;
  ~Transaction();

  /** Execute `WATCH key [key ...]` before `Multi()`. */
  a11::Future<a11::Unit> Watch(absl::Span<const Key> keys,
                               absl::Time deadline = absl::InfiniteFuture());

  /** Execute `UNWATCH` before `Multi()`. */
  a11::Future<a11::Unit> Unwatch(absl::Time deadline = absl::InfiniteFuture());

  /** Execute an ordinary read/command on this pinned connection before `Multi()`. */
  a11::Future<Reply> Command(std::vector<std::string> parts,
                             absl::Time deadline = absl::InfiniteFuture());

  template <typename ResultT>
  a11::Future<ResultT> Execute(TypedCommand<ResultT> cmd,
                               absl::Time deadline = absl::InfiniteFuture()) {
    if (!cmd.encoded.ok()) {
      return a11::FailedFuture<ResultT>(
          WithDispatchState(cmd.encoded.build_error, DispatchState::kNotSubmitted));
    }
    std::vector<std::string> parts(cmd.encoded.parts.begin(),
                                   cmd.encoded.parts.end());
    return a11::Then(
        Command(std::move(parts), deadline),
        [decode = std::move(cmd.decode)](
            const absl::StatusOr<Reply>& r) -> absl::StatusOr<ResultT> {
          if (!r.ok()) return r.status();
          return decode(*r);
        });
  }

  /** Begin `MULTI` block on this pinned connection. */
  a11::Future<a11::Unit> Multi(absl::Time deadline = absl::InfiniteFuture());

  /** Queue one command inside `MULTI` (validates `QUEUED` reply). */
  a11::Future<a11::Unit> Queue(EncodedCommand cmd,
                               absl::Time deadline = absl::InfiniteFuture());

  template <typename ResultT>
  a11::Future<a11::Unit> Queue(TypedCommand<ResultT> cmd,
                               absl::Time deadline = absl::InfiniteFuture()) {
    return Queue(std::move(cmd.encoded), deadline);
  }

  a11::Future<a11::Unit> QueueRaw(std::vector<std::string> parts,
                                  absl::Time deadline = absl::InfiniteFuture());

  /** Execute `EXEC` and return structured per-command outcomes. */
  a11::Future<ExecResult> Exec(absl::Time deadline = absl::InfiniteFuture());

  /** Execute `DISCARD` and release transaction state cleanly. */
  a11::Future<a11::Unit> Discard(absl::Time deadline = absl::InfiniteFuture());

  /** Release the underlying connection back to the pool asynchronously. */
  void Release();

 private:
  friend class Client;
  explicit Transaction(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
  std::shared_ptr<Impl> impl_;
};

/**
 * Exclusive RAII lease over a dedicated connection for blocking Redis commands
 * (`BLPOP`, `BRPOP`, `XREAD BLOCK`, `XREADGROUP BLOCK`).
 *
 * Isolates blocking waits from ordinary multiplexed commands. If a command
 * expires or is cancelled while blocked on Redis, the connection is retired
 * asynchronously so the pool slot recovers without poisoning future callers.
 */
class BlockingLease {
 public:
  struct Impl;

  BlockingLease(const BlockingLease&) = delete;
  BlockingLease& operator=(const BlockingLease&) = delete;
  ~BlockingLease();

  a11::Future<Reply> Command(std::vector<std::string> parts,
                             absl::Time deadline = absl::InfiniteFuture());

  template <typename ResultT>
  a11::Future<ResultT> Execute(BlockingCommand<ResultT> cmd,
                               absl::Time deadline = absl::InfiniteFuture()) {
    if (!cmd.encoded.ok()) {
      return a11::FailedFuture<ResultT>(
          WithDispatchState(cmd.encoded.build_error, DispatchState::kNotSubmitted));
    }
    std::vector<std::string> parts(cmd.encoded.parts.begin(),
                                   cmd.encoded.parts.end());
    return a11::Then(
        Command(std::move(parts), deadline),
        [decode = std::move(cmd.decode)](
            const absl::StatusOr<Reply>& r) -> absl::StatusOr<ResultT> {
          if (!r.ok()) return r.status();
          return decode(*r);
        });
  }

  void Release();

 private:
  friend class Client;
  explicit BlockingLease(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
  std::shared_ptr<Impl> impl_;
};

/**
 * An asynchronous, fiber-aware, hardened Redis client.
 *
 * Hiredis and libuv state is confined to A11's shared I/O loop. Ordinary
 * non-blocking commands multiplex safely over pooled command connection(s);
 * Pub/Sub runs on an independent connection with automatic gap-signalling
 * recovery; transactions and blocking commands use isolated leased connections.
 */
class Client : public std::enable_shared_from_this<Client>,
               public a11::Factory<Client> {
  friend class a11::Factory<Client>;

 public:
  using a11::Factory<Client>::Create;
  using a11::Factory<Client>::CreateUnique;
  using a11::Factory<Client>::CreateShared;

  struct Impl;

  /** Validate options, initialize TLS context off-loop, and begin connecting. */
  static absl::StatusOr<std::shared_ptr<Client>> CreateShared(
      ClientOptions options);

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  [[nodiscard]] const ClientOptions& options() const;

  /** Bounded-cardinality diagnostic metrics snapshot. */
  [[nodiscard]] ClientMetrics Metrics() const;

  /** Resolve when command and Pub/Sub connections are initialized. */
  a11::Future<a11::Unit> Ready() const;

  // ---- Typed Operations ----

  /** Execute one validated EncodedCommand on the shared command connection. */
  a11::Future<Reply> ExecuteEncoded(EncodedCommand cmd,
                                    absl::Time deadline = absl::InfiniteFuture());

  /** Execute a typed non-blocking command and decode its result. */
  template <typename ResultT>
  a11::Future<ResultT> Execute(TypedCommand<ResultT> cmd,
                               absl::Time deadline = absl::InfiniteFuture()) {
    if (!cmd.encoded.ok()) {
      return a11::FailedFuture<ResultT>(
          WithDispatchState(cmd.encoded.build_error, DispatchState::kNotSubmitted));
    }
    return a11::Then(
        ExecuteEncoded(std::move(cmd.encoded), deadline),
        [decode = std::move(cmd.decode)](
            const absl::StatusOr<Reply>& r) -> absl::StatusOr<ResultT> {
          if (!r.ok()) return r.status();
          return decode(*r);
        });
  }

  // Ergonomic typed shortcuts:
  template <typename T = std::string>
  a11::Future<std::optional<T>> Get(
      const StringKey<T>& key, absl::Time deadline = absl::InfiniteFuture()) {
    return Execute(redis::Get(key), deadline);
  }

  template <typename KeyT, typename ValT>
  requires Encodable<ValT>
  a11::Future<SetResult> Set(const StringKey<KeyT>& key, const ValT& value,
                             SetOptions opts = {},
                             absl::Time deadline = absl::InfiniteFuture()) {
    return Execute(redis::Set(key, value, opts), deadline);
  }

  a11::Future<std::int64_t> Del(const Key& key,
                                absl::Time deadline = absl::InfiniteFuture()) {
    return Execute(redis::Del(key), deadline);
  }

  a11::Future<std::int64_t> Increment(
      const CounterKey& key, std::int64_t delta = 1,
      absl::Time deadline = absl::InfiniteFuture()) {
    return Execute(redis::Increment(key, delta), deadline);
  }

  template <typename M = std::string>
  a11::Future<std::vector<M>> Members(
      const SetKey<M>& key, absl::Time deadline = absl::InfiniteFuture()) {
    return Execute(redis::Members(key), deadline);
  }

  a11::Future<std::int64_t> Publish(
      const Channel& channel, std::string payload,
      absl::Time deadline = absl::InfiniteFuture()) {
    return Execute(redis::Publish(channel, std::move(payload)), deadline);
  }

  a11::Future<std::string> Ping(absl::Time deadline = absl::InfiniteFuture()) {
    return Execute(redis::Ping(), deadline);
  }

  // ---- Trusted Lua Scripts ----

  /**
   * Execute an immutable TrustedScript via EVALSHA with automatic top-level
   * NOSCRIPT -> EVAL fallback, preserving original deadline, cancellation,
   * cluster slot affinity, and replay safety.
   */
  a11::Future<Reply> ExecuteScript(
      const TrustedScript& script, absl::Span<const std::string> keys,
      std::vector<std::string> arguments = {},
      absl::Time deadline = absl::InfiniteFuture());

  // ---- Explicit Pipelining ----

  /**
   * Execute a Pipeline of non-blocking commands in one loop submission and
   * write flush. Returns one independent StatusOr<Reply> per queued command.
   */
  a11::Future<std::vector<absl::StatusOr<Reply>>> ExecutePipeline(
      Pipeline pipeline, absl::Time deadline = absl::InfiniteFuture());

  // ---- Isolated Connection Leases ----

  /** Lease a dedicated connection for WATCH/MULTI/EXEC transactions. */
  a11::Future<std::shared_ptr<Transaction>> BeginTransaction(
      absl::Time deadline = absl::InfiniteFuture());

  /** Lease a dedicated connection for blocking commands (BLPOP/XREAD BLOCK). */
  a11::Future<std::shared_ptr<BlockingLease>> AcquireBlocking(
      absl::Time deadline = absl::InfiniteFuture());

  /** Convenience one-shot blocking execution on an isolated leased connection. */
  template <typename ResultT>
  a11::Future<ResultT> ExecuteBlocking(
      BlockingCommand<ResultT> cmd,
      absl::Time deadline = absl::InfiniteFuture()) {
    if (!cmd.encoded.ok()) {
      return a11::FailedFuture<ResultT>(
          WithDispatchState(cmd.encoded.build_error, DispatchState::kNotSubmitted));
    }
    return a11::ThenAsync(
        AcquireBlocking(deadline),
        [cmd = std::move(cmd),
         deadline](const absl::StatusOr<std::shared_ptr<BlockingLease>>& lease)
            mutable -> a11::Future<ResultT> {
          if (!lease.ok()) {
            return a11::FailedFuture<ResultT>(lease.status());
          }
          std::shared_ptr<BlockingLease> shared_lease = *lease;
          return a11::Then(
              shared_lease->Execute(std::move(cmd), deadline),
              [shared_lease](const absl::StatusOr<ResultT>& value) mutable
                  -> absl::StatusOr<ResultT> {
                shared_lease->Release();
                return value;
              });
        });
  }

  // ---- Policy-Gated Compatibility & Low-Level Escape Hatch ----

  /**
   * Execute a binary-safe command vector on the shared connection, subject to
   * the command catalogue policy (rejects blocking and connection-mutating
   * commands). Prefer typed operations (`Get`, `Set`, `Execute`, `Pipeline`).
   */
  a11::Future<Reply> Command(std::vector<std::string> parts,
                             absl::Time deadline);

  a11::Future<Reply> Command(std::vector<std::string> parts) {
    return Command(std::move(parts), absl::InfiniteFuture());
  }

  /**
   * Explicitly authorized low-level escape hatch for unrecognized/module
   * commands. Requires `options.allow_unsafe_raw_commands == true` and still
   * forbids mutating the shared connection state.
   */
  a11::Future<Reply> UnsafeCommand(
      ExplicitUnsafeCommand command,
      absl::Time deadline = absl::InfiniteFuture());

  /** Compatibility script entry points (prefer `ExecuteScript(TrustedScript)`). */
  a11::Future<Reply> Eval(std::string script, std::vector<std::string> keys,
                          std::vector<std::string> arguments,
                          absl::Time deadline);

  a11::Future<Reply> Eval(std::string script, std::vector<std::string> keys,
                          std::vector<std::string> arguments) {
    return Eval(std::move(script), std::move(keys), std::move(arguments),
                absl::InfiniteFuture());
  }

  a11::Future<Reply> EvalSha(std::string_view sha1,
                             absl::Span<const std::string> keys,
                             std::vector<std::string> arguments,
                             absl::Time deadline);

  a11::Future<Reply> EvalSha(std::string_view sha1,
                             absl::Span<const std::string> keys,
                             std::vector<std::string> arguments) {
    return EvalSha(sha1, keys, std::move(arguments), absl::InfiniteFuture());
  }

  a11::Future<Reply> EvalShaWithFallback(
      std::string_view sha1, std::shared_ptr<const std::string> script,
      absl::Span<const std::string> keys, std::vector<std::string> arguments,
      absl::Time deadline);

  a11::Future<Reply> EvalShaWithFallback(
      std::string_view sha1, std::shared_ptr<const std::string> script,
      absl::Span<const std::string> keys, std::vector<std::string> arguments) {
    return EvalShaWithFallback(sha1, std::move(script), keys,
                               std::move(arguments), absl::InfiniteFuture());
  }

  // ---- Pub/Sub ----

  /** Callback invoked on A11's fiber pool with each Pub/Sub message payload. */
  using OnMessage = std::function<void(std::string payload)>;

  /** Subscribe to a literal channel and resolve after Redis's acknowledgement. */
  a11::Future<std::shared_ptr<Subscription>> Subscribe(std::string channel,
                                                       absl::Time deadline);

  a11::Future<std::shared_ptr<Subscription>> Subscribe(std::string channel) {
    return Subscribe(std::move(channel), absl::InfiniteFuture());
  }

  a11::Future<std::shared_ptr<Subscription>> Subscribe(const Channel& channel,
                                                       absl::Time deadline =
                                                           absl::InfiniteFuture()) {
    return Subscribe(channel.str(), deadline);
  }

  /** Subscribe with bounded payload delivery on A11 fibers. */
  a11::Future<std::shared_ptr<Subscription>> Subscribe(std::string channel,
                                                       OnMessage on_message,
                                                       absl::Time deadline);

  a11::Future<std::shared_ptr<Subscription>> Subscribe(std::string channel,
                                                       OnMessage on_message) {
    return Subscribe(std::move(channel), std::move(on_message),
                     absl::InfiniteFuture());
  }

  a11::Future<std::shared_ptr<Subscription>> Subscribe(const Channel& channel,
                                                       OnMessage on_message,
                                                       absl::Time deadline =
                                                           absl::InfiniteFuture()) {
    return Subscribe(channel.str(), std::move(on_message), deadline);
  }

  /** Subscribe to a glob pattern via PSUBSCRIBE. */
  a11::Future<std::shared_ptr<Subscription>> PSubscribe(
      const Pattern& pattern, OnMessage on_message = {},
      absl::Time deadline = absl::InfiniteFuture());

  /** Begin an idempotent asynchronous terminal disconnect. */
  absl::Status Close();

 private:
  explicit Client(ClientOptions options);
  absl::Status Initialize();
  static a11::Future<std::shared_ptr<Subscription>> SubscribeInternal(
      const std::shared_ptr<Impl>& impl, std::string channel, bool is_pattern,
      OnMessage on_message, absl::Time deadline);

  ClientOptions init_options_;
  std::shared_ptr<Impl> impl_;
};

/** Return the process-global client configured from A11_REDIS_* variables. */
absl::StatusOr<std::shared_ptr<Client>> DefaultClient();

/** Replace the process-global default; useful for dependency injection/tests. */
absl::Status SetDefaultClient(std::shared_ptr<Client> client);

/** Clear an injected/default client so the environment is read again. */
void ResetDefaultClient();

}  // namespace a11::redis

#endif  // A11_REDIS_CLIENT_H_
