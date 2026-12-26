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

#include "a11/net/compressing_wire_stream.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>
#include <absl/time/time.h>

#define ZLIB_CONST
#include <zlib.h>
#if defined(A11_HAS_ZSTD)
#include <zstd.h>
#endif

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/io/read_buffer.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/wire_stream.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

constexpr int kGzipWindowBits = 15 + 16;
constexpr int kGzipMemLevel = 8;
constexpr size_t kGzipScratchBytes = 16 * 1024;
constexpr size_t kMaxZlibChunk =
    static_cast<size_t>(std::numeric_limits<uInt>::max());
constexpr int kMinCompressionLevel = 1;
constexpr int kMaxCompressionLevel = 22;
constexpr std::string_view kAcceptEncodingHeader = "accept-encoding";
constexpr std::string_view kContentEncodingHeader = "content-encoding";
constexpr std::string_view kModeStreamValue = "stream";
constexpr std::string_view kModeFrameValue = "frame";
constexpr std::string_view kAlgorithmZstdValue = "zstd";
constexpr std::string_view kAlgorithmGzipValue = "gzip";

std::string_view AlgorithmName(CompressionAlgorithm algorithm) {
  switch (algorithm) {
    case CompressionAlgorithm::kZstd:
      return kAlgorithmZstdValue;
    case CompressionAlgorithm::kGzip:
      return kAlgorithmGzipValue;
    case CompressionAlgorithm::kNone:
    case CompressionAlgorithm::kAuto:
    default:
      return "none";
  }
}

std::string_view ModeName(CompressionMode mode) {
  return mode == CompressionMode::kStreaming ? kModeStreamValue
                                             : kModeFrameValue;
}

std::optional<CompressionAlgorithm> ParseAlgorithmToken(
    std::string_view token) {
  const std::string lower =
      absl::AsciiStrToLower(absl::StripAsciiWhitespace(token));
  if (lower == kAlgorithmZstdValue) {
    return CompressionAlgorithm::kZstd;
  }
  if (lower == kAlgorithmGzipValue) {
    return CompressionAlgorithm::kGzip;
  }
  if (lower == "none" || lower == "identity") {
    return CompressionAlgorithm::kNone;
  }
  return std::nullopt;
}

std::optional<CompressionMode> ParseModeToken(std::string_view token) {
  const std::string lower =
      absl::AsciiStrToLower(absl::StripAsciiWhitespace(token));
  if (lower == kModeStreamValue) {
    return CompressionMode::kStreaming;
  }
  if (lower == kModeFrameValue) {
    return CompressionMode::kPerMessage;
  }
  return std::nullopt;
}

std::optional<std::string_view> FindHeaderCaseInsensitive(
    const data::ByteMap& headers, std::string_view target_lower) {
  if (const auto exact = headers.find(target_lower); exact != headers.end()) {
    return exact->second;
  }
  for (const auto& [key, value] : headers) {
    if (absl::EqualsIgnoreCase(key, target_lower)) {
      return value;
    }
  }
  return std::nullopt;
}

bool HasZeroQualityParameter(std::string_view raw_item) {
  const size_t semi = raw_item.find(';');
  if (semi == std::string_view::npos) {
    return false;
  }
  for (const std::string_view param :
       absl::StrSplit(raw_item.substr(semi + 1), ';', absl::SkipEmpty())) {
    const size_t eq = param.find('=');
    if (eq == std::string_view::npos) {
      continue;
    }
    const std::string_view key =
        absl::StripAsciiWhitespace(param.substr(0, eq));
    if (!absl::EqualsIgnoreCase(key, "q")) {
      continue;
    }
    const std::string_view val =
        absl::StripAsciiWhitespace(param.substr(eq + 1));
    double weight = 1.0;
    if (absl::SimpleAtod(val, &weight) && weight <= 0.0) {
      return true;
    }
  }
  return false;
}

CompressionAlgorithm NegotiateTokenList(std::string_view header_value,
                                        CompressionAlgorithm preferred) {
  bool offered_zstd = false;
  bool offered_gzip = false;
  for (const std::string_view item :
       absl::StrSplit(header_value, ',', absl::SkipEmpty())) {
    if (HasZeroQualityParameter(item)) {
      continue;
    }
    const size_t semi = item.find(';');
    const std::string_view token =
        semi == std::string_view::npos ? item : item.substr(0, semi);
    const std::optional<CompressionAlgorithm> parsed =
        ParseAlgorithmToken(token);
    if (!parsed.has_value()) {
      continue;
    }
    if (*parsed == CompressionAlgorithm::kZstd) {
      offered_zstd = true;
    } else if (*parsed == CompressionAlgorithm::kGzip) {
      offered_gzip = true;
    }
  }

  switch (preferred) {
    case CompressionAlgorithm::kZstd:
      if (offered_zstd && CompressingWireStream::SupportsAlgorithm(
                              CompressionAlgorithm::kZstd)) {
        return CompressionAlgorithm::kZstd;
      }
      return CompressionAlgorithm::kNone;
    case CompressionAlgorithm::kGzip:
      if (offered_gzip) {
        return CompressionAlgorithm::kGzip;
      }
      return CompressionAlgorithm::kNone;
    case CompressionAlgorithm::kAuto:
      if (offered_zstd && CompressingWireStream::SupportsAlgorithm(
                              CompressionAlgorithm::kZstd)) {
        return CompressionAlgorithm::kZstd;
      }
      if (offered_gzip) {
        return CompressionAlgorithm::kGzip;
      }
      return CompressionAlgorithm::kNone;
    case CompressionAlgorithm::kNone:
    default:
      return CompressionAlgorithm::kNone;
  }
}

bool IsAlgorithmCompatibleWithPreference(CompressionAlgorithm offered,
                                         CompressionAlgorithm preferred) {
  if (offered == CompressionAlgorithm::kNone ||
      !CompressingWireStream::SupportsAlgorithm(offered)) {
    return false;
  }
  if (preferred == CompressionAlgorithm::kNone) {
    return false;
  }
  if (preferred == CompressionAlgorithm::kAuto) {
    return true;
  }
  return offered == preferred;
}

}  // namespace

struct CompressingWireStream::DecodedFrame {
  data::WireMessage message;
  CompressionAlgorithm algorithm = CompressionAlgorithm::kNone;
  CompressionMode mode = CompressionMode::kStreaming;
};

struct CompressingWireStream::OutboundCodec {
  ~OutboundCodec() {
    if (deflate_initialized_) {
      deflateEnd(&deflate_stream_);
      deflate_initialized_ = false;
    }
#if defined(A11_HAS_ZSTD)
    if (cctx_ != nullptr) {
      ZSTD_freeCCtx(cctx_);
      cctx_ = nullptr;
    }
#endif
  }

  absl::Status EnsureInitialized(CompressionAlgorithm algorithm, int level) {
    if (algorithm == CompressionAlgorithm::kGzip) {
      if (deflate_initialized_) {
        return absl::OkStatus();
      }
      std::memset(&deflate_stream_, 0, sizeof(deflate_stream_));
      const int gzip_level =
          std::clamp(level, Z_BEST_SPEED, Z_BEST_COMPRESSION);
      const int ret =
          deflateInit2(&deflate_stream_, gzip_level, Z_DEFLATED,
                       kGzipWindowBits, kGzipMemLevel, Z_DEFAULT_STRATEGY);
      if (ret != Z_OK) {
        return absl::InternalError(
            absl::StrCat("zlib deflateInit2 failed with code ", ret));
      }
      deflate_initialized_ = true;
      return absl::OkStatus();
    }
#if defined(A11_HAS_ZSTD)
    if (algorithm == CompressionAlgorithm::kZstd) {
      if (cctx_ != nullptr) {
        return absl::OkStatus();
      }
      cctx_ = ZSTD_createCCtx();
      if (cctx_ == nullptr) {
        return absl::ResourceExhaustedError("ZSTD_createCCtx failed");
      }
      const size_t set_result =
          ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, level);
      if (ZSTD_isError(set_result) != 0) {
        ZSTD_freeCCtx(cctx_);
        cctx_ = nullptr;
        return absl::InvalidArgumentError(
            absl::StrCat("ZSTD_CCtx_setParameter(compressionLevel) failed: ",
                         ZSTD_getErrorName(set_result)));
      }
      return absl::OkStatus();
    }
#endif
    return absl::UnimplementedError(
        absl::StrCat("Unsupported outbound compression algorithm: ",
                     AlgorithmName(algorithm)));
  }

  absl::StatusOr<data::Bytes> Compress(CompressionAlgorithm algorithm,
                                       CompressionMode mode, int level,
                                       std::string_view input) {
    ABSL_RETURN_IF_ERROR(EnsureInitialized(algorithm, level));
    if (algorithm == CompressionAlgorithm::kGzip) {
      return CompressGzip(mode, input);
    }
#if defined(A11_HAS_ZSTD)
    if (algorithm == CompressionAlgorithm::kZstd) {
      return CompressZstd(mode, input);
    }
#endif
    return absl::UnimplementedError("Unsupported compression algorithm");
  }

 private:
  absl::StatusOr<data::Bytes> CompressGzip(CompressionMode mode,
                                           std::string_view input) {
    if (mode == CompressionMode::kPerMessage) {
      const int reset_ret = deflateReset(&deflate_stream_);
      if (reset_ret != Z_OK) {
        return absl::InternalError(
            absl::StrCat("zlib deflateReset failed with code ", reset_ret));
      }
    }
    const int final_flush =
        mode == CompressionMode::kStreaming ? Z_SYNC_FLUSH : Z_FINISH;
    const std::span<char> scratch = scratch_.Prepare(kGzipScratchBytes);
    data::Bytes output;
    output.reserve(std::min<size_t>(input.size() + 64, 64 * 1024));

    size_t offset = 0;
    bool first_iteration = true;
    while (offset < input.size() || first_iteration) {
      first_iteration = false;
      const size_t remaining = input.size() - offset;
      const size_t take = std::min(remaining, kMaxZlibChunk);
      const bool is_last = (offset + take == input.size());
      const int flush = is_last ? final_flush : Z_NO_FLUSH;

      deflate_stream_.next_in =
          take == 0 ? nullptr
                    : reinterpret_cast<const Bytef*>(input.data() + offset);
      deflate_stream_.avail_in = static_cast<uInt>(take);
      offset += take;

      for (;;) {
        deflate_stream_.next_out = reinterpret_cast<Bytef*>(scratch.data());
        deflate_stream_.avail_out = static_cast<uInt>(scratch.size());
        const int ret = deflate(&deflate_stream_, flush);
        const size_t produced =
            scratch.size() - static_cast<size_t>(deflate_stream_.avail_out);
        if (produced > 0) {
          output.append(scratch.data(), produced);
        }
        if (flush == Z_FINISH) {
          if (ret == Z_STREAM_END) {
            break;
          }
          if (ret != Z_OK) {
            return absl::InternalError(
                absl::StrCat("zlib deflate(Z_FINISH) failed with code ", ret));
          }
          continue;
        }
        if (ret == Z_BUF_ERROR && deflate_stream_.avail_in == 0) {
          break;
        }
        if (ret != Z_OK) {
          return absl::InternalError(
              absl::StrCat("zlib deflate failed with code ", ret));
        }
        if (deflate_stream_.avail_in == 0 && deflate_stream_.avail_out > 0) {
          break;
        }
      }
    }
    return output;
  }

#if defined(A11_HAS_ZSTD)
  absl::StatusOr<data::Bytes> CompressZstd(CompressionMode mode,
                                           std::string_view input) {
    if (mode == CompressionMode::kPerMessage) {
      const size_t reset_ret = ZSTD_CCtx_reset(cctx_, ZSTD_reset_session_only);
      if (ZSTD_isError(reset_ret) != 0) {
        return absl::InternalError(absl::StrCat("ZSTD_CCtx_reset failed: ",
                                                ZSTD_getErrorName(reset_ret)));
      }
    }
    const ZSTD_EndDirective directive =
        mode == CompressionMode::kStreaming ? ZSTD_e_flush : ZSTD_e_end;
    const size_t scratch_size = std::max<size_t>(ZSTD_CStreamOutSize(), 4096);
    const std::span<char> scratch = scratch_.Prepare(scratch_size);
    data::Bytes output;
    output.reserve(std::min<size_t>(input.size() + 64, 64 * 1024));

    ZSTD_inBuffer in_buf{input.data(), input.size(), 0};
    for (;;) {
      ZSTD_outBuffer out_buf{scratch.data(), scratch.size(), 0};
      const size_t remaining =
          ZSTD_compressStream2(cctx_, &out_buf, &in_buf, directive);
      if (ZSTD_isError(remaining) != 0) {
        return absl::InternalError(absl::StrCat("ZSTD_compressStream2 failed: ",
                                                ZSTD_getErrorName(remaining)));
      }
      if (out_buf.pos > 0) {
        output.append(scratch.data(), out_buf.pos);
      }
      if (in_buf.pos == in_buf.size && remaining == 0) {
        break;
      }
    }
    return output;
  }
#endif

  z_stream deflate_stream_{};
  bool deflate_initialized_ = false;
#if defined(A11_HAS_ZSTD)
  ZSTD_CCtx* absl_nullable cctx_ = nullptr;
#endif
  io::ReadBuffer scratch_;
};

struct CompressingWireStream::InboundCodec {
  ~InboundCodec() {
    if (inflate_initialized_) {
      inflateEnd(&inflate_stream_);
      inflate_initialized_ = false;
    }
#if defined(A11_HAS_ZSTD)
    if (dctx_ != nullptr) {
      ZSTD_freeDCtx(dctx_);
      dctx_ = nullptr;
    }
#endif
  }

  absl::StatusOr<std::string> Decompress(CompressionAlgorithm algorithm,
                                         CompressionMode mode,
                                         std::string_view compressed,
                                         size_t max_decompressed_size) {
    if (algorithm == CompressionAlgorithm::kGzip) {
      return DecompressGzip(mode, compressed, max_decompressed_size);
    }
#if defined(A11_HAS_ZSTD)
    if (algorithm == CompressionAlgorithm::kZstd) {
      return DecompressZstd(mode, compressed, max_decompressed_size);
    }
#endif
    return absl::UnimplementedError(
        absl::StrCat("Unsupported inbound compression algorithm: ",
                     AlgorithmName(algorithm)));
  }

 private:
  absl::Status EnsureGzipInitialized() {
    if (inflate_initialized_) {
      return absl::OkStatus();
    }
    std::memset(&inflate_stream_, 0, sizeof(inflate_stream_));
    const int ret = inflateInit2(&inflate_stream_, kGzipWindowBits);
    if (ret != Z_OK) {
      return absl::InternalError(
          absl::StrCat("zlib inflateInit2 failed with code ", ret));
    }
    inflate_initialized_ = true;
    return absl::OkStatus();
  }

  absl::StatusOr<std::string> DecompressGzip(CompressionMode mode,
                                             std::string_view compressed,
                                             size_t max_decompressed_size) {
    ABSL_RETURN_IF_ERROR(EnsureGzipInitialized());
    if (mode == CompressionMode::kPerMessage) {
      const int reset_ret = inflateReset(&inflate_stream_);
      if (reset_ret != Z_OK) {
        return absl::InternalError(
            absl::StrCat("zlib inflateReset failed with code ", reset_ret));
      }
    }

    const int flush =
        mode == CompressionMode::kStreaming ? Z_SYNC_FLUSH : Z_NO_FLUSH;
    const std::span<char> scratch = scratch_.Prepare(kGzipScratchBytes);
    std::string output;
    size_t offset = 0;
    bool stream_ended = false;

    while (offset < compressed.size()) {
      const size_t remaining = compressed.size() - offset;
      const size_t take = std::min(remaining, kMaxZlibChunk);
      inflate_stream_.next_in =
          reinterpret_cast<const Bytef*>(compressed.data() + offset);
      inflate_stream_.avail_in = static_cast<uInt>(take);
      offset += take;

      for (;;) {
        inflate_stream_.next_out = reinterpret_cast<Bytef*>(scratch.data());
        inflate_stream_.avail_out = static_cast<uInt>(scratch.size());
        const int ret = inflate(&inflate_stream_, flush);
        const size_t produced =
            scratch.size() - static_cast<size_t>(inflate_stream_.avail_out);
        if (produced > max_decompressed_size - output.size()) {
          return absl::ResourceExhaustedError(
              "Decompressed WireMessage exceeds max_decompressed_message_size");
        }
        if (produced > 0) {
          output.append(scratch.data(), produced);
        }

        if (ret == Z_STREAM_END) {
          stream_ended = true;
          if (inflate_stream_.avail_in > 0 || offset < compressed.size()) {
            return absl::DataLossError(
                "Unexpected trailing bytes after Gzip frame");
          }
          break;
        }
        if (ret == Z_BUF_ERROR) {
          if (mode == CompressionMode::kStreaming &&
              inflate_stream_.avail_in == 0) {
            break;
          }
          return absl::DataLossError("Truncated or corrupt Gzip payload");
        }
        if (ret != Z_OK) {
          return absl::DataLossError(
              absl::StrCat("Gzip decompression failed with code ", ret));
        }
        if (inflate_stream_.avail_in == 0 && inflate_stream_.avail_out > 0) {
          break;
        }
      }
    }

    if (mode == CompressionMode::kPerMessage && !stream_ended) {
      return absl::DataLossError("Truncated Gzip frame before stream end");
    }
    if (output.empty()) {
      return absl::DataLossError("Gzip frame produced an empty payload");
    }
    return output;
  }

#if defined(A11_HAS_ZSTD)
  absl::Status EnsureZstdInitialized() {
    if (dctx_ != nullptr) {
      return absl::OkStatus();
    }
    dctx_ = ZSTD_createDCtx();
    if (dctx_ == nullptr) {
      return absl::ResourceExhaustedError("ZSTD_createDCtx failed");
    }
    return absl::OkStatus();
  }

  absl::StatusOr<std::string> DecompressZstd(CompressionMode mode,
                                             std::string_view compressed,
                                             size_t max_decompressed_size) {
    ABSL_RETURN_IF_ERROR(EnsureZstdInitialized());
    if (mode == CompressionMode::kPerMessage) {
      const size_t reset_ret = ZSTD_DCtx_reset(dctx_, ZSTD_reset_session_only);
      if (ZSTD_isError(reset_ret) != 0) {
        return absl::InternalError(absl::StrCat("ZSTD_DCtx_reset failed: ",
                                                ZSTD_getErrorName(reset_ret)));
      }
    }

    const size_t scratch_size =
        std::min<size_t>(std::max<size_t>(ZSTD_DStreamOutSize(), 4096),
                         std::max<size_t>(max_decompressed_size, 4096));
    const std::span<char> scratch = scratch_.Prepare(scratch_size);
    std::string output;
    ZSTD_inBuffer in_buf{compressed.data(), compressed.size(), 0};
    bool frame_ended = false;

    for (;;) {
      const size_t prev_in_pos = in_buf.pos;
      ZSTD_outBuffer out_buf{scratch.data(), scratch.size(), 0};
      const size_t ret = ZSTD_decompressStream(dctx_, &out_buf, &in_buf);
      if (ZSTD_isError(ret) != 0) {
        return absl::DataLossError(absl::StrCat("Zstd decompression failed: ",
                                                ZSTD_getErrorName(ret)));
      }
      if (out_buf.pos > max_decompressed_size - output.size()) {
        return absl::ResourceExhaustedError(
            "Decompressed WireMessage exceeds max_decompressed_message_size");
      }
      if (out_buf.pos > 0) {
        output.append(scratch.data(), out_buf.pos);
      }

      if (mode == CompressionMode::kPerMessage) {
        if (ret == 0) {
          frame_ended = true;
          if (in_buf.pos != in_buf.size) {
            return absl::DataLossError(
                "Unexpected trailing bytes after Zstd frame");
          }
          break;
        }
        if (in_buf.pos == in_buf.size && out_buf.pos < out_buf.size) {
          return absl::DataLossError("Truncated Zstd frame");
        }
      } else {
        if (in_buf.pos == in_buf.size && out_buf.pos < out_buf.size) {
          break;
        }
      }

      if (in_buf.pos == prev_in_pos && out_buf.pos == 0) {
        return absl::DataLossError(
            "Zstd decompression stalled on malformed input");
      }
    }

    if (mode == CompressionMode::kPerMessage && !frame_ended) {
      return absl::DataLossError("Truncated Zstd frame before end");
    }
    if (output.empty()) {
      return absl::DataLossError("Zstd frame produced an empty payload");
    }
    return output;
  }
#endif

  z_stream inflate_stream_{};
  bool inflate_initialized_ = false;
#if defined(A11_HAS_ZSTD)
  ZSTD_DCtx* absl_nullable dctx_ = nullptr;
#endif
  io::ReadBuffer scratch_;
};

absl::Status CompressingWireStreamOptions::Validate() const {
  const size_t minimum = data::EmptyWireMessageSize();
  if (max_decompressed_message_size < minimum ||
      max_decompressed_message_size > kMaxSingleMessageSize) {
    return absl::InvalidArgumentError(
        "max_decompressed_message_size is outside the supported range");
  }
  if (level < kMinCompressionLevel || level > kMaxCompressionLevel) {
    return absl::InvalidArgumentError("compression level must be in [1, 22]");
  }
  return absl::OkStatus();
}

bool CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm algorithm) {
  switch (algorithm) {
    case CompressionAlgorithm::kNone:
    case CompressionAlgorithm::kAuto:
    case CompressionAlgorithm::kGzip:
      return true;
    case CompressionAlgorithm::kZstd:
#if defined(A11_HAS_ZSTD)
      return true;
#else
      return false;
#endif
    default:
      return false;
  }
}

CompressionAlgorithm CompressingWireStream::NegotiateFromHeaders(
    const data::ByteMap& headers, const CompressingWireStreamOptions& options) {
  if (options.preferred == CompressionAlgorithm::kNone || headers.empty()) {
    return CompressionAlgorithm::kNone;
  }
  if (const std::optional<std::string_view> explicit_header =
          FindHeaderCaseInsensitive(headers, kCompressionHeader);
      explicit_header.has_value()) {
    return NegotiateTokenList(*explicit_header, options.preferred);
  }
  if (const std::optional<std::string_view> content_encoding =
          FindHeaderCaseInsensitive(headers, kContentEncodingHeader);
      content_encoding.has_value()) {
    const CompressionAlgorithm negotiated =
        NegotiateTokenList(*content_encoding, options.preferred);
    if (negotiated != CompressionAlgorithm::kNone) {
      return negotiated;
    }
  }
  if (const std::optional<std::string_view> accept_encoding =
          FindHeaderCaseInsensitive(headers, kAcceptEncodingHeader);
      accept_encoding.has_value()) {
    return NegotiateTokenList(*accept_encoding, options.preferred);
  }
  return CompressionAlgorithm::kNone;
}

CompressingWireStream::CompressingWireStream(
    std::shared_ptr<WireStream> inner, CompressingWireStreamOptions options)
    : inner_(std::move(inner)),
      options_(std::move(options)),
      outbound_mode_(options_.mode),
      done_future_(done_promise_.future()) {}

CompressingWireStream::~CompressingWireStream() {
  done_promise_.Abandon();
}

absl::Status CompressingWireStream::Initialize() {
  if (inner_ == nullptr) {
    return absl::InvalidArgumentError("inner stream must not be null");
  }
  ABSL_RETURN_IF_ERROR(options_.Validate());

  CompressionAlgorithm negotiated = CompressionAlgorithm::kNone;
  if (CanCompressOutbound()) {
    negotiated = NegotiateFromHeaders(options_.activation_headers, options_);
  }
  if (negotiated != CompressionAlgorithm::kNone) {
    auto codec = std::make_unique<OutboundCodec>();
    ABSL_RETURN_IF_ERROR(codec->EnsureInitialized(negotiated, options_.level));
    thread::MutexLock lock(&outbound_mu_);
    outbound_algorithm_ = negotiated;
    outbound_mode_ = options_.mode;
    outbound_codec_ = std::move(codec);
    initial_compression_active_ = true;
    active_algorithm_.store(negotiated, std::memory_order_release);
  }
  return absl::OkStatus();
}

bool CompressingWireStream::CanCompressOutbound() const {
  return options_.compress_in_process || !inner_->PreservesObjects();
}

bool CompressingWireStream::PreservesObjects() const {
  return !options_.compress_in_process && inner_->PreservesObjects();
}

void CompressingWireStream::MaybeActivateOutbound(
    CompressionAlgorithm algorithm, std::optional<CompressionMode> mode_hint) {
  if (!options_.allow_dynamic_peer_activation || !CanCompressOutbound() ||
      !IsAlgorithmCompatibleWithPreference(algorithm, options_.preferred)) {
    return;
  }
  thread::MutexLock lock(&outbound_mu_);
  if (outbound_algorithm_ != CompressionAlgorithm::kNone) {
    return;
  }
  outbound_algorithm_ = algorithm;
  if (mode_hint.has_value()) {
    outbound_mode_ = *mode_hint;
  }
  active_algorithm_.store(algorithm, std::memory_order_release);
}

absl::Status CompressingWireStream::Send(data::WireMessage message) {
  if (data::IsHalfCloseMessage(message)) {
    return inner_->Send(std::move(message));
  }

  if (!CanCompressOutbound() ||
      active_algorithm_.load(std::memory_order_acquire) ==
          CompressionAlgorithm::kNone) {
    messages_passthrough_.fetch_add(1, std::memory_order_relaxed);
    return inner_->Send(std::move(message));
  }

  for (data::NodeFragment& fragment : message.node_fragments) {
    if (data::Chunk* chunk = std::get_if<data::Chunk>(&fragment.data);
        chunk != nullptr && chunk->HasObject()) {
      ABSL_RETURN_IF_ERROR(chunk->Materialize());
    }
  }

  ABSL_ASSIGN_OR_RETURN(data::Bytes encoded, message.ToMsgpack());
  if (encoded.size() < options_.min_compress_bytes) {
    messages_passthrough_.fetch_add(1, std::memory_order_relaxed);
    return inner_->Send(std::move(message));
  }

  {
    thread::MutexLock lock(&outbound_mu_);
    if (outbound_algorithm_ == CompressionAlgorithm::kNone) {
      messages_passthrough_.fetch_add(1, std::memory_order_relaxed);
      return inner_->Send(std::move(message));
    }
    if (!outbound_stream_error_.ok()) {
      return outbound_stream_error_;
    }
    if (absl::Status inner_status = inner_->GetStatus(); !inner_status.ok()) {
      return inner_status;
    }
    if (outbound_codec_ == nullptr) {
      outbound_codec_ = std::make_unique<OutboundCodec>();
    }

    ABSL_ASSIGN_OR_RETURN(
        data::Bytes compressed,
        outbound_codec_->Compress(outbound_algorithm_, outbound_mode_,
                                  options_.level, encoded));
    const uint64_t seq = outbound_seq_;
    const size_t compressed_size = compressed.size();

    data::Chunk payload_chunk{
        .metadata = data::ChunkMetadata{.mimetype = "application/octet-stream"},
        .data = std::move(compressed),
    };
    data::NodeFragment carrier_fragment{
        .id = std::string(kCompressedNodeId),
        .data = std::move(payload_chunk),
        .seq = static_cast<std::uint32_t>(seq & 0xffffffffULL),
        .continued = false,
    };
    data::WireMessage carrier;
    carrier.node_fragments.push_back(std::move(carrier_fragment));
    carrier.headers.emplace(std::string(kCompressedPayloadHeader),
                            std::string(AlgorithmName(outbound_algorithm_)));
    carrier.headers.emplace(std::string(kCompressedSequenceHeader),
                            absl::StrCat(seq));
    carrier.headers.emplace(std::string(kCompressedModeHeader),
                            std::string(ModeName(outbound_mode_)));

    const absl::Status send_status = inner_->Send(std::move(carrier));
    if (!send_status.ok()) {
      if (outbound_mode_ == CompressionMode::kStreaming) {
        outbound_stream_error_ = send_status;
      }
      return send_status;
    }

    ++outbound_seq_;
    messages_compressed_.fetch_add(1, std::memory_order_relaxed);
    bytes_before_compression_.fetch_add(static_cast<uint64_t>(encoded.size()),
                                        std::memory_order_relaxed);
    bytes_after_compression_.fetch_add(static_cast<uint64_t>(compressed_size),
                                       std::memory_order_relaxed);
  }
  return absl::OkStatus();
}

a11::Task CompressingWireStream::Start(OnMessage on_message, OnDone on_done) {
  return StartImpl(/*accept=*/false, std::move(on_message), std::move(on_done));
}

a11::Task CompressingWireStream::Accept(OnMessage on_message, OnDone on_done) {
  return StartImpl(/*accept=*/true, std::move(on_message), std::move(on_done));
}

a11::Task CompressingWireStream::StartImpl(bool accept, OnMessage on_message,
                                           OnDone on_done) {
  std::shared_ptr<CompressingWireStream> self = shared_from_this();
  OnMessage wrapped_message =
      [self, observer = internal::GuardOnMessage(std::move(on_message))](
          std::optional<data::WireMessage> message) mutable -> a11::Task {
    return self->HandleMessage(observer, std::move(message));
  };
  OnDone wrapped_done = [self, observer = internal::GuardOnDone(
                                   std::move(on_done))]() mutable -> a11::Task {
    return self->HandleDone(observer);
  };
  return accept ? inner_->Accept(std::move(wrapped_message),
                                 std::move(wrapped_done))
                : inner_->Start(std::move(wrapped_message),
                                std::move(wrapped_done));
}

a11::Task CompressingWireStream::HandleMessage(
    const OnMessage& observer, std::optional<data::WireMessage> message) {
  if (!message.has_value()) {
    return observer ? observer(std::nullopt) : a11::ReadyTask();
  }

  const bool is_compressed_carrier =
      message->headers.contains(kCompressedPayloadHeader);
  if (!is_compressed_carrier) {
    if (options_.allow_dynamic_peer_activation && !message->headers.empty() &&
        active_algorithm_.load(std::memory_order_acquire) ==
            CompressionAlgorithm::kNone &&
        CanCompressOutbound()) {
      const CompressionAlgorithm negotiated =
          NegotiateFromHeaders(message->headers, options_);
      if (negotiated != CompressionAlgorithm::kNone) {
        MaybeActivateOutbound(negotiated, std::nullopt);
      }
    }
    return observer ? observer(std::move(message)) : a11::ReadyTask();
  }

  absl::StatusOr<DecodedFrame> decoded = DecompressInbound(*message);
  if (!decoded.ok()) {
    return a11::FailedTask(decoded.status());
  }

  if (options_.allow_dynamic_peer_activation &&
      active_algorithm_.load(std::memory_order_acquire) ==
          CompressionAlgorithm::kNone) {
    MaybeActivateOutbound(decoded->algorithm, decoded->mode);
  }

  return observer ? observer(std::move(decoded->message)) : a11::ReadyTask();
}

a11::Task CompressingWireStream::HandleDone(const OnDone& observer) {
  if (!observer) {
    MarkDone();
    return a11::ReadyTask();
  }
  a11::Task task = observer();
  std::shared_ptr<CompressingWireStream> self = shared_from_this();
  task.OnReady([self = std::move(self)](const absl::StatusOr<a11::Unit>&) {
    self->MarkDone();
  });
  return task;
}

void CompressingWireStream::MarkDone() {
  done_.store(true, std::memory_order_release);
  done_promise_.SetValue(a11::Unit{}).IgnoreError();
}

absl::StatusOr<CompressingWireStream::DecodedFrame>
CompressingWireStream::DecompressInbound(const data::WireMessage& carrier) {
  const auto encoding_it = carrier.headers.find(kCompressedPayloadHeader);
  if (encoding_it == carrier.headers.end()) {
    return absl::InvalidArgumentError(
        "Compressed carrier missing x-a11-wire-encoding header");
  }
  const std::optional<CompressionAlgorithm> parsed_algorithm =
      ParseAlgorithmToken(encoding_it->second);
  if (!parsed_algorithm.has_value() ||
      *parsed_algorithm == CompressionAlgorithm::kNone) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Unsupported compressed carrier encoding: ", encoding_it->second));
  }
  const CompressionAlgorithm algorithm = *parsed_algorithm;
  if (!SupportsAlgorithm(algorithm)) {
    return absl::UnimplementedError(
        absl::StrCat("Build does not support wire compression algorithm: ",
                     AlgorithmName(algorithm)));
  }

  CompressionMode mode = options_.mode;
  if (const auto mode_it = carrier.headers.find(kCompressedModeHeader);
      mode_it != carrier.headers.end()) {
    const std::optional<CompressionMode> parsed_mode =
        ParseModeToken(mode_it->second);
    if (!parsed_mode.has_value()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid compressed carrier mode: ", mode_it->second));
    }
    mode = *parsed_mode;
  }

  if (!carrier.actions.empty() || carrier.node_fragments.size() != 1) {
    return absl::InvalidArgumentError(
        "Compressed carrier must contain exactly one NodeFragment and no "
        "actions");
  }
  const data::NodeFragment& fragment = carrier.node_fragments[0];
  if (fragment.id != kCompressedNodeId) {
    return absl::InvalidArgumentError(
        "Compressed carrier fragment id must be __a11_compressed__");
  }
  const data::Chunk* chunk = std::get_if<data::Chunk>(&fragment.data);
  if (chunk == nullptr || !chunk->ref.empty() || chunk->data.empty()) {
    return absl::InvalidArgumentError(
        "Compressed carrier fragment must carry a non-empty inline Chunk");
  }

  std::optional<uint64_t> seq;
  if (const auto seq_it = carrier.headers.find(kCompressedSequenceHeader);
      seq_it != carrier.headers.end()) {
    uint64_t parsed_seq = 0;
    if (!absl::SimpleAtoi(seq_it->second, &parsed_seq)) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Invalid compressed carrier sequence header: ", seq_it->second));
    }
    seq = parsed_seq;
  } else if (mode == CompressionMode::kStreaming) {
    return absl::InvalidArgumentError(
        "Streaming compressed carrier missing x-a11-wire-seq header");
  }

  std::string decompressed;
  {
    thread::MutexLock lock(&inbound_mu_);
    if (!initial_compression_active_ &&
        !options_.allow_dynamic_peer_activation) {
      return absl::FailedPreconditionError(
          "Received compressed frame while dynamic peer activation is "
          "disabled");
    }
    if (mode == CompressionMode::kStreaming) {
      if (!inbound_stream_error_.ok()) {
        return inbound_stream_error_;
      }
      if (inbound_streaming_started_) {
        if (algorithm != inbound_streaming_algorithm_) {
          inbound_stream_error_ = absl::DataLossError(
              "Peer changed compression algorithm mid-stream");
          return inbound_stream_error_;
        }
        if (*seq != expected_inbound_seq_) {
          inbound_stream_error_ = absl::DataLossError(
              absl::StrCat("Out-of-order compressed stream frame: expected ",
                           expected_inbound_seq_, ", got ", *seq));
          return inbound_stream_error_;
        }
      } else {
        if (*seq != 0) {
          inbound_stream_error_ = absl::DataLossError(absl::StrCat(
              "Initial streaming compressed frame must have seq 0, got ",
              *seq));
          return inbound_stream_error_;
        }
      }
    }

    if (inbound_codec_ == nullptr) {
      inbound_codec_ = std::make_unique<InboundCodec>();
    }
    absl::StatusOr<std::string> inflated = inbound_codec_->Decompress(
        algorithm, mode, chunk->data, options_.max_decompressed_message_size);
    if (!inflated.ok()) {
      if (mode == CompressionMode::kStreaming) {
        inbound_stream_error_ = inflated.status();
      }
      return inflated.status();
    }

    if (mode == CompressionMode::kStreaming) {
      inbound_streaming_started_ = true;
      inbound_streaming_algorithm_ = algorithm;
      ++expected_inbound_seq_;
    }
    decompressed = std::move(*inflated);
    messages_decompressed_.fetch_add(1, std::memory_order_relaxed);
    bytes_before_decompression_.fetch_add(
        static_cast<uint64_t>(chunk->data.size()), std::memory_order_relaxed);
    bytes_after_decompression_.fetch_add(
        static_cast<uint64_t>(decompressed.size()), std::memory_order_relaxed);
  }

  absl::StatusOr<data::WireMessage> decoded_message =
      data::WireMessage::FromMsgpack(decompressed);
  if (!decoded_message.ok()) {
    return absl::DataLossError(
        absl::StrCat("Failed to decode decompressed WireMessage: ",
                     decoded_message.status().message()));
  }

  return DecodedFrame{
      .message = std::move(*decoded_message),
      .algorithm = algorithm,
      .mode = mode,
  };
}

absl::Status CompressingWireStream::HalfClose(data::ByteMap trailers) {
  return inner_->HalfClose(std::move(trailers));
}

a11::Task CompressingWireStream::DrainOutgoingMessages() {
  return inner_->DrainOutgoingMessages();
}

absl::Status CompressingWireStream::Abort(absl::Status status) {
  return inner_->Abort(std::move(status));
}

absl::Status CompressingWireStream::SetDeadline(absl::Time deadline) {
  return inner_->SetDeadline(deadline);
}

absl::Time CompressingWireStream::deadline() const {
  return inner_->deadline();
}

absl::Status CompressingWireStream::GetStatus() const {
  return inner_->GetStatus();
}

std::optional<data::ByteMap> CompressingWireStream::GetTrailers() const {
  return inner_->GetTrailers();
}

std::string CompressingWireStream::GetId() const {
  return inner_->GetId();
}

void* absl_nullable CompressingWireStream::GetImpl() const {
  return inner_->GetImpl();
}

CompressionStats CompressingWireStream::GetStats() const {
  return CompressionStats{
      .messages_compressed =
          messages_compressed_.load(std::memory_order_relaxed),
      .messages_passthrough =
          messages_passthrough_.load(std::memory_order_relaxed),
      .messages_decompressed =
          messages_decompressed_.load(std::memory_order_relaxed),
      .bytes_before_compression =
          bytes_before_compression_.load(std::memory_order_relaxed),
      .bytes_after_compression =
          bytes_after_compression_.load(std::memory_order_relaxed),
      .bytes_before_decompression =
          bytes_before_decompression_.load(std::memory_order_relaxed),
      .bytes_after_decompression =
          bytes_after_decompression_.load(std::memory_order_relaxed),
      .active_algorithm = active_algorithm_.load(std::memory_order_acquire),
  };
}

}  // namespace a11::net
