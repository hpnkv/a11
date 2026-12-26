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
 * @brief Header-activated compressing WireStream decorator.
 *
 * `CompressingWireStream` wraps any `WireStream` (`WebSocketWireStream`,
 * `WebRtcWireStream`, `TcpWireStream`, `HttpSseWireStream`,
 * `InProcessWireStream`, or custom transports) and transparently compresses
 * outbound `WireMessage` payloads before the underlying transport's framing and
 * byte chunking.
 *
 * Compression is header-activated: when no supported compression algorithm is
 * negotiated from connection/activation headers (or dynamically from a peer),
 * outbound `Send()` is a zero-overhead pass-through directly to `inner`.
 */

#ifndef A11_NET_COMPRESSING_WIRE_STREAM_H_
#define A11_NET_COMPRESSING_WIRE_STREAM_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/net/wire_stream.h"
#include "thread/boost_primitives.h"

namespace a11::net {

/// Negotiation header accepted in connection/request/message headers.
/// Recognises "zstd", "gzip", "zstd, gzip", "none" (case-insensitive).
/// Standard HTTP "accept-encoding" and "content-encoding" headers are also
/// recognised when this header is absent.
inline constexpr std::string_view kCompressionHeader = "x-a11-compression";

/// Wire carrier header naming the compressed payload algorithm ("zstd"/"gzip").
inline constexpr std::string_view kCompressedPayloadHeader =
    "x-a11-wire-encoding";

/// Wire carrier header carrying the monotonic outbound sequence number.
inline constexpr std::string_view kCompressedSequenceHeader = "x-a11-wire-seq";

/// Wire carrier header naming the framing mode ("stream" or "frame").
inline constexpr std::string_view kCompressedModeHeader = "x-a11-wire-mode";

/// Reserved NodeFragment identifier used by compressed carrier messages.
inline constexpr std::string_view kCompressedNodeId = "__a11_compressed__";

/// Supported wire compression algorithms.
enum class CompressionAlgorithm {
  kNone,
  kAuto,
  kZstd,
  kGzip,
};

/// Whether compression preserves dictionary state across messages or emits
/// independent self-contained frames per message.
enum class CompressionMode {
  /// Persistent streaming compressor/decompressor carrying dictionary history
  /// across consecutive messages (requires ordered delivery).
  kStreaming,
  /// Independent compressed frame per message (safe over unordered transports
  /// such as unreliable WebRTC data channels while reusing codec allocations).
  kPerMessage,
};

/// Configuration for a `CompressingWireStream` endpoint.
struct CompressingWireStreamOptions {
  /// Connection, HTTP upgrade, or session headers used to activate compression
  /// immediately at construction.
  data::ByteMap activation_headers{};
  /// Preferred algorithm when multiple algorithms are offered in headers.
  CompressionAlgorithm preferred = CompressionAlgorithm::kAuto;
  /// Outbound framing mode (`kStreaming` by default).
  CompressionMode mode = CompressionMode::kStreaming;
  /// Compression level (Zstd default 3; Gzip levels are clamped to [1, 9]).
  int level = 3;
  /// Serialised messages smaller than this threshold pass through uncompressed.
  size_t min_compress_bytes = 64;
  /// Hard ceiling on any single decompressed message (decompression-bomb cap).
  size_t max_decompressed_message_size = kMaxSingleMessageSize;
  /// Whether to compress even when `inner->PreservesObjects()` is true.
  /// Defaults to false so in-process object moves stay zero-copy.
  bool compress_in_process = false;
  /// Whether receiving a peer's compressed frame or compression negotiation
  /// header dynamically enables inbound decompression and matching outbound
  /// compression when initially inactive.
  bool allow_dynamic_peer_activation = true;

  /// Validate option bounds, returning InvalidArgumentError if inconsistent.
  absl::Status Validate() const;
};

/// Point-in-time compression statistics for diagnostics and testing.
struct CompressionStats {
  uint64_t messages_compressed = 0;
  uint64_t messages_passthrough = 0;
  uint64_t messages_decompressed = 0;
  uint64_t bytes_before_compression = 0;
  uint64_t bytes_after_compression = 0;
  uint64_t bytes_before_decompression = 0;
  uint64_t bytes_after_decompression = 0;
  CompressionAlgorithm active_algorithm = CompressionAlgorithm::kNone;
};

/**
 * @brief Transparent, header-activated compressing decorator for any
 *        `WireStream`.
 *
 * Wraps an arbitrary `std::shared_ptr<WireStream>` and compresses serialised
 * `WireMessage` payloads before `inner` performs framing or byte chunking.
 * Half-close and abort messages always pass straight through untouched.
 *
 * Construct instances with `CompressingWireStream::CreateShared(inner, opts)`.
 */
class CompressingWireStream final
    : public WireStream,
      public std::enable_shared_from_this<CompressingWireStream>,
      public a11::Factory<CompressingWireStream> {
  friend class a11::Factory<CompressingWireStream>;

 private:
  struct OutboundCodec;
  struct InboundCodec;
  struct DecodedFrame;

 public:
  using WireStream::HalfClose;
  using WireStream::SetDeadline;

  ~CompressingWireStream() override;

  /// Returns true if this build supports @p algorithm.
  [[nodiscard]] static bool SupportsAlgorithm(CompressionAlgorithm algorithm);

  /// Negotiates a supported algorithm from @p headers and @p options.
  /// Checks `x-a11-compression` first, then `content-encoding` and
  /// `accept-encoding` (case-insensitively). Returns `kNone` when inactive.
  [[nodiscard]] static CompressionAlgorithm NegotiateFromHeaders(
      const data::ByteMap& headers,
      const CompressingWireStreamOptions& options = {});

  [[nodiscard]] bool PreservesObjects() const override;

  absl::Status Send(data::WireMessage message) override;
  a11::Task Start(OnMessage on_message, OnDone on_done) override;
  a11::Task Accept(OnMessage on_message, OnDone on_done) override;
  absl::Status HalfClose(data::ByteMap trailers) override;
  a11::Task DrainOutgoingMessages() override;
  absl::Status Abort(absl::Status status) override;
  absl::Status SetDeadline(absl::Time deadline) override;

  [[nodiscard]] absl::Time deadline() const override;
  [[nodiscard]] absl::Status GetStatus() const override;
  [[nodiscard]] std::optional<data::ByteMap> GetTrailers() const override;
  [[nodiscard]] std::string GetId() const override;
  [[nodiscard]] void* absl_nullable GetImpl() const override;

  /// Returns the underlying wrapped WireStream.
  [[nodiscard]] std::shared_ptr<WireStream> wrapped_stream() const {
    return inner_;
  }

  /// Returns a snapshot of compression counters and the active outbound codec.
  [[nodiscard]] CompressionStats GetStats() const;

  /// Returns the currently active outbound compression algorithm.
  [[nodiscard]] CompressionAlgorithm active_algorithm() const {
    return active_algorithm_.load(std::memory_order_acquire);
  }

  /// Returns true when outbound compression is currently active.
  [[nodiscard]] bool IsCompressionActive() const {
    return active_algorithm() != CompressionAlgorithm::kNone;
  }

  /// Returns true once the wrapped stream's terminal `OnDone` has completed.
  [[nodiscard]] bool IsDone() const {
    return done_.load(std::memory_order_acquire);
  }

  /// Returns an awaitable that resolves when this stream has finished.
  [[nodiscard]] a11::Task Done() const { return done_future_; }

 private:
  explicit CompressingWireStream(std::shared_ptr<WireStream> inner,
                                 CompressingWireStreamOptions options = {});
  absl::Status Initialize();

  [[nodiscard]] bool CanCompressOutbound() const;
  void MaybeActivateOutbound(CompressionAlgorithm algorithm,
                             std::optional<CompressionMode> mode_hint);

  a11::Task StartImpl(bool accept, OnMessage on_message, OnDone on_done);
  a11::Task HandleMessage(const OnMessage& observer,
                          std::optional<data::WireMessage> message);
  a11::Task HandleDone(const OnDone& observer);
  void MarkDone();

  absl::StatusOr<DecodedFrame> DecompressInbound(
      const data::WireMessage& carrier);

  std::shared_ptr<WireStream> inner_;
  CompressingWireStreamOptions options_;
  bool initial_compression_active_ = false;

  std::atomic<CompressionAlgorithm> active_algorithm_{
      CompressionAlgorithm::kNone};
  std::atomic<uint64_t> messages_compressed_{0};
  std::atomic<uint64_t> messages_passthrough_{0};
  std::atomic<uint64_t> messages_decompressed_{0};
  std::atomic<uint64_t> bytes_before_compression_{0};
  std::atomic<uint64_t> bytes_after_compression_{0};
  std::atomic<uint64_t> bytes_before_decompression_{0};
  std::atomic<uint64_t> bytes_after_decompression_{0};

  mutable thread::Mutex outbound_mu_;
  CompressionAlgorithm outbound_algorithm_ ABSL_GUARDED_BY(outbound_mu_) =
      CompressionAlgorithm::kNone;
  CompressionMode outbound_mode_ ABSL_GUARDED_BY(outbound_mu_) =
      CompressionMode::kStreaming;
  uint64_t outbound_seq_ ABSL_GUARDED_BY(outbound_mu_) = 0;
  absl::Status outbound_stream_error_ ABSL_GUARDED_BY(outbound_mu_);
  std::unique_ptr<OutboundCodec> outbound_codec_ ABSL_GUARDED_BY(outbound_mu_);

  mutable thread::Mutex inbound_mu_;
  bool inbound_streaming_started_ ABSL_GUARDED_BY(inbound_mu_) = false;
  CompressionAlgorithm inbound_streaming_algorithm_
      ABSL_GUARDED_BY(inbound_mu_) = CompressionAlgorithm::kNone;
  uint64_t expected_inbound_seq_ ABSL_GUARDED_BY(inbound_mu_) = 0;
  absl::Status inbound_stream_error_ ABSL_GUARDED_BY(inbound_mu_);
  std::unique_ptr<InboundCodec> inbound_codec_ ABSL_GUARDED_BY(inbound_mu_);

  a11::SharedPromise<a11::Unit> done_promise_;
  a11::Task done_future_;
  std::atomic<bool> done_{false};
};

}  // namespace a11::net

#endif  // A11_NET_COMPRESSING_WIRE_STREAM_H_
