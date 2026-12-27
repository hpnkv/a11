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
 * @brief Buffering state for the public HTTP stream facades.
 *
 * The Http2RequestBodyStream / Http2ResponseStream / Http2ResponseWriter
 * classes are thin handles over these State objects: bounded, mutex-guarded
 * queues with a single-outstanding-read handoff between the libuv thread and
 * fibers. They are protocol-neutral -- both the HTTP/2 and HTTP/1.1 connections
 * push/pull through them -- so the definitions live here to be shared across
 * translation units. The facade method bodies (Read/Headers/Cancel/stream_id)
 * remain in http2.cc.
 */

#ifndef A11_NET_INTERNAL_HTTP_STREAMS_H_
#define A11_NET_INTERNAL_HTTP_STREAMS_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <absl/status/status.h>

#include "a11/concurrency/future.h"
#include "a11/net/http2.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "thread/boost_primitives.h"

namespace a11::net {

struct Http2RequestBodyStream::State final : public Http2RequestBodyStream {
  explicit State(size_t maximum_buffered_bytes)
      : max_buffered_bytes(maximum_buffered_bytes),
        done_future(done_promise.future()) {}

  mutable thread::Mutex mu;
  HttpStreamId stream_id ABSL_GUARDED_BY(mu) = -1;
  const size_t max_buffered_bytes;
  size_t buffered_bytes ABSL_GUARDED_BY(mu) = 0;
  stores::internal::SmallFifo<std::string, 1> chunks ABSL_GUARDED_BY(mu);
  bool done ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  a11::Promise<a11::Unit> done_promise;
  const a11::Task done_future;
  std::optional<a11::Promise<std::optional<std::string>>> pending_read
      ABSL_GUARDED_BY(mu);
  std::function<absl::Status(absl::Status)> cancel ABSL_GUARDED_BY(mu);

  std::atomic<size_t> pending_credit{0};
  std::function<void(size_t)> consume ABSL_GUARDED_BY(mu);

  absl::Status Push(std::string data) {
    std::optional<a11::Promise<std::optional<std::string>>> reader;
    std::function<void(size_t)> consumed;
    {
      thread::MutexLock lock(&mu);
      if (done) {
        return status.ok() ? absl::CancelledError("Request body is done")
                           : status;
      }
      if (pending_read.has_value()) {
        reader = std::exchange(pending_read, std::nullopt);
        consumed = consume;
      } else {
        if (!chunks.empty() &&
            (buffered_bytes > max_buffered_bytes ||
             data.size() > max_buffered_bytes - buffered_bytes)) {
          return absl::ResourceExhaustedError(
              "HTTP request exceeded max_buffered_request_bytes");
        }
        buffered_bytes += data.size();
        chunks.push_back(std::move(data));
        return absl::OkStatus();
      }
    }
    if (consumed) {
      consumed(data.size());
    }
    (void)reader->SetValue(std::optional<std::string>(std::move(data)));
    return absl::OkStatus();
  }

  void Finish(const absl::Status& completion) {
    std::optional<a11::Promise<std::optional<std::string>>> reader;
    {
      thread::MutexLock lock(&mu);
      if (done) {
        return;
      }
      done = true;
      status = completion;
      reader = std::exchange(pending_read, std::nullopt);
    }
    if (reader.has_value()) {
      if (completion.ok()) {
        (void)reader->SetValue(std::nullopt);
      } else {
        (void)reader->SetStatus(completion);
      }
    }
    if (completion.ok()) {
      (void)done_promise.SetValue(a11::Unit{});
    } else {
      (void)done_promise.SetStatus(completion);
    }
  }
};

struct Http2ResponseStream::State final : public Http2ResponseStream {
  explicit State(size_t maximum_buffered_bytes)
      : max_buffered_bytes(maximum_buffered_bytes),
        headers_future(headers_promise.future()),
        trailers_future(trailers_promise.future()),
        done_future(done_promise.future()) {}

  mutable thread::Mutex mu;
  HttpStreamId stream_id ABSL_GUARDED_BY(mu) = -1;
  const size_t max_buffered_bytes;
  size_t buffered_bytes ABSL_GUARDED_BY(mu) = 0;
  stores::internal::SmallFifo<std::string, 1> chunks ABSL_GUARDED_BY(mu);
  bool headers_ready ABSL_GUARDED_BY(mu) = false;
  bool done ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  a11::Promise<HttpResponseHead> headers_promise;
  const a11::Future<HttpResponseHead> headers_future;
  /**
   * The trailer fields, collected before Finish() publishes them.
   *
   * A trailer section is optional and arrives after the last body byte, so a
   * reader cannot be told to expect one: Finish() resolves the promise either
   * way, with an empty list when the peer sent none. That keeps Trailers() a
   * single await rather than a conditional one.
   */
  HttpHeaders trailers ABSL_GUARDED_BY(mu);
  a11::Promise<HttpHeaders> trailers_promise;
  const a11::Future<HttpHeaders> trailers_future;
  a11::Promise<a11::Unit> done_promise;
  const a11::Task done_future;
  std::optional<a11::Promise<std::optional<std::string>>> pending_read
      ABSL_GUARDED_BY(mu);
  /**
   * Responses the peer pushed alongside this one, and a reader waiting for one.
   *
   * Queued rather than delivered through a callback because a push arrives on
   * the loop thread and its consumer is a fiber: the same bounded handoff the
   * body uses. Unbounded only in the sense that the peer's own
   * SETTINGS_MAX_CONCURRENT_STREAMS bounds how many can be outstanding.
   */
  stores::internal::CompactFifo<HttpPushedResponse> pushes ABSL_GUARDED_BY(mu);
  std::optional<a11::Promise<std::optional<HttpPushedResponse>>> pending_push
      ABSL_GUARDED_BY(mu);
  std::function<absl::Status(absl::Status)> cancel ABSL_GUARDED_BY(mu);
  /**
   * Asks the transport to stop or resume reading from the socket.
   *
   * The buffer bound is enforced by *not taking more data* rather than by
   * failing: a reader slower than the link is ordinary, and on a fast path it
   * is
   * the common case. Pausing closes the TCP window back to the peer; the
   * earlier
   * behaviour -- erroring once the buffer filled -- turned a slow consumer into
   * a failed transfer.
   */
  std::function<void(bool)> set_read_paused ABSL_GUARDED_BY(mu);

  void SetHeaders(HttpResponseHead head) {
    bool publish = false;
    {
      thread::MutexLock lock(&mu);
      if (!headers_ready && !done) {
        headers_ready = true;
        publish = true;
      }
    }
    if (publish) {
      (void)headers_promise.SetValue(std::move(head));
    }
  }

  /**
   * Records the trailer section. Held rather than published: the fields are
   * only meaningful once the body they follow has ended, which is Finish().
   */
  void SetTrailers(HttpHeaders fields) {
    thread::MutexLock lock(&mu);
    if (!done) {
      trailers = std::move(fields);
    }
  }

  /** Delivers a pushed response to a waiting reader, or queues it. */
  void PushPromised(HttpPushedResponse promised) {
    std::optional<a11::Promise<std::optional<HttpPushedResponse>>> reader;
    {
      thread::MutexLock lock(&mu);
      if (done) {
        return;  // Too late to be read; the caller resets the pushed stream.
      }
      if (pending_push.has_value()) {
        reader = std::exchange(pending_push, std::nullopt);
      } else {
        pushes.push_back(std::move(promised));
        return;
      }
    }
    (void)reader->SetValue(
        std::optional<HttpPushedResponse>(std::move(promised)));
  }

  std::atomic<size_t> pending_credit{0};
  std::function<void(size_t)> consume ABSL_GUARDED_BY(mu);

  absl::Status Push(std::string data) {
    std::optional<a11::Promise<std::optional<std::string>>> reader;
    std::function<void(bool)> pause;
    std::function<void(size_t)> consumed;
    {
      thread::MutexLock lock(&mu);
      if (done) {
        return status.ok() ? absl::CancelledError("Response is done") : status;
      }
      if (pending_read.has_value()) {
        reader = std::exchange(pending_read, std::nullopt);
        consumed = consume;
      } else {
        buffered_bytes += data.size();
        chunks.push_back(std::move(data));
        // At the high-water mark, stop taking data rather than failing. Bytes
        // already in flight still arrive and are still buffered, which is why
        // this is a mark and not a hard ceiling.
        if (buffered_bytes >= max_buffered_bytes) {
          pause = set_read_paused;
        }
      }
    }
    // Outside the lock: the transport hops to the loop thread from here.
    if (pause) {
      pause(true);
      return absl::OkStatus();
    }
    if (!reader.has_value()) {
      return absl::OkStatus();
    }
    // Only the branch leaving `reader` empty moves `data` into `chunks`.
    if (consumed) {
      // NOLINTNEXTLINE(bugprone-use-after-move)
      consumed(data.size());
    }
    // NOLINTNEXTLINE(bugprone-use-after-move)
    (void)reader->SetValue(std::optional<std::string>(std::move(data)));
    return absl::OkStatus();
  }

  void Finish(const absl::Status& completion) {
    std::optional<a11::Promise<std::optional<std::string>>> reader;
    std::optional<a11::Promise<std::optional<HttpPushedResponse>>> push_reader;
    bool publish_headers_error = false;
    HttpHeaders published_trailers;
    {
      thread::MutexLock lock(&mu);
      if (done) {
        return;
      }
      done = true;
      status = completion;
      reader = std::exchange(pending_read, std::nullopt);
      push_reader = std::exchange(pending_push, std::nullopt);
      published_trailers = std::move(trailers);
      if (!headers_ready) {
        headers_ready = true;
        publish_headers_error = true;
      }
    }
    // No PUSH_PROMISE may follow the stream it is associated with, so the end
    // of this response is the end of its pushes.
    if (push_reader.has_value()) {
      if (completion.ok()) {
        (void)push_reader->SetValue(std::nullopt);
      } else {
        (void)push_reader->SetStatus(completion);
      }
    }
    if (publish_headers_error) {
      absl::Status error =
          completion.ok()
              ? absl::DataLossError("HTTP stream ended before response headers")
              : completion;
      (void)headers_promise.SetStatus(error);
    }
    // A failed stream fails its trailers too: a reader awaiting them would
    // otherwise see an empty section and read it as "the peer sent none".
    if (completion.ok()) {
      (void)trailers_promise.SetValue(std::move(published_trailers));
    } else {
      (void)trailers_promise.SetStatus(completion);
    }
    if (reader.has_value()) {
      if (completion.ok()) {
        (void)reader->SetValue(std::nullopt);
      } else {
        (void)reader->SetStatus(completion);
      }
    }
    if (completion.ok()) {
      (void)done_promise.SetValue(a11::Unit{});
    } else {
      (void)done_promise.SetStatus(completion);
    }
  }
};

struct Http2ResponseWriter::State final : public Http2ResponseWriter {
  State(std::weak_ptr<HttpConnection> connection, HttpStreamId stream_id)
      : Http2ResponseWriter(std::move(connection), stream_id),
        done_future(done_promise.future()) {}

  mutable thread::Mutex mu;
  bool done ABSL_GUARDED_BY(mu) = false;
  // Set by a handler that hands this writer to something which will answer
  // later; read by the dispatch loop's fallback. See
  // Http2ResponseWriter::DeferResponse().
  std::atomic<bool> deferred{false};
  std::atomic<bool> headers_sent_flag{false};
  std::atomic<bool> finished_flag{false};
  a11::Promise<a11::Unit> done_promise;
  const a11::Task done_future;

  void Finish(const absl::Status& status) {
    finished_flag.store(true, std::memory_order_release);
    {
      thread::MutexLock lock(&mu);
      if (done) {
        return;
      }
      done = true;
    }
    if (status.ok()) {
      (void)done_promise.SetValue(a11::Unit{});
    } else {
      (void)done_promise.SetStatus(status);
    }
  }
};

}  // namespace a11::net

#endif  // A11_NET_INTERNAL_HTTP_STREAMS_H_
