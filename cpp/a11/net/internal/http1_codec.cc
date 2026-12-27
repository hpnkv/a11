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

#include "a11/net/internal/http1_codec.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/inlined_vector.h>
#include <absl/status/status_macros.h>
#include <absl/strings/ascii.h>
#include <absl/strings/escaping.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

namespace a11::net::internal {
namespace {

constexpr std::string_view kCrlf = "\r\n";

using LineViews = absl::InlinedVector<std::string_view, 24>;

// Splits a header block (without the terminating blank line) into its start
// line and the individual, unfolded header lines.
absl::Status SplitLines(std::string_view head_block, LineViews* lines) {
  lines->clear();
  size_t start = 0;
  while (start <= head_block.size()) {
    const size_t newline = head_block.find('\n', start);
    std::string_view line;
    if (newline == std::string_view::npos) {
      line = head_block.substr(start);
      start = head_block.size() + 1;
    } else {
      line = head_block.substr(start, newline - start);
      start = newline + 1;
    }
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      continue;  // Skip the trailing blank line, if any.
    }
    lines->push_back(line);
  }
  if (lines->empty()) {
    return absl::InvalidArgumentError("Empty HTTP/1.1 message head");
  }
  return absl::OkStatus();
}

absl::Status ParseHeaderLines(const LineViews& lines, size_t first,
                              HttpHeaders* headers) {
  headers->reserve(lines.size() > first ? lines.size() - first : 0);
  for (size_t index = first; index < lines.size(); ++index) {
    const std::string_view line = lines[index];
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
      return absl::InvalidArgumentError(
          absl::StrCat("Malformed HTTP/1.1 header line: ", line));
    }
    const std::string_view raw_name = line.substr(0, colon);
    // Field names must not contain whitespace (obs-fold / smuggling guard).
    if (raw_name.find_first_of(" \t") != std::string_view::npos) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid whitespace in HTTP/1.1 header name: ",
                       raw_name));
    }
    std::string name(raw_name.size(), '\0');
    for (size_t i = 0; i < raw_name.size(); ++i) {
      const unsigned char c = static_cast<unsigned char>(raw_name[i]);
      name[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a')
                                       : static_cast<char>(c);
    }
    std::string_view value = line.substr(colon + 1);
    value = absl::StripAsciiWhitespace(value);
    headers->emplace_back(std::move(name), std::string(value));
  }
  return absl::OkStatus();
}

// Case-insensitively returns whether the comma-separated header @p name
// contains the token @p token (e.g. Connection: keep-alive, Upgrade).
bool HeaderContainsToken(const HttpHeaders& headers, std::string_view name,
                         std::string_view token) {
  const std::optional<std::string> value = GetHttpHeader(headers, name);
  if (!value.has_value()) {
    return false;
  }
  for (std::string_view piece : absl::StrSplit(*value, ',')) {
    if (absl::EqualsIgnoreCase(absl::StripAsciiWhitespace(piece), token)) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::optional<std::size_t> FindHeaderBlockEnd(std::string_view data) {
  const size_t crlf = data.find("\r\n\r\n");
  const size_t lf = data.find("\n\n");
  size_t best = std::string_view::npos;
  size_t width = 0;
  if (crlf != std::string_view::npos) {
    best = crlf;
    width = 4;
  }
  if (lf != std::string_view::npos && lf < best) {
    best = lf;
    width = 2;
  }
  if (best == std::string_view::npos) {
    return std::nullopt;
  }
  return best + width;
}

absl::StatusOr<Http1RequestHead> ParseRequestHead(std::string_view head_block) {
  LineViews lines;
  ABSL_RETURN_IF_ERROR(SplitLines(head_block, &lines));
  const std::string_view req_line = lines[0];
  const size_t sp1 = req_line.find(' ');
  const size_t sp2 =
      sp1 == std::string_view::npos ? std::string_view::npos
                                    : req_line.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos ||
      sp1 == 0 || sp2 == sp1 + 1) {
    return absl::InvalidArgumentError(
        absl::StrCat("Malformed HTTP/1.1 request line: ", req_line));
  }
  const std::string_view method = req_line.substr(0, sp1);
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string_view version = req_line.substr(sp2 + 1);
  if (version != "HTTP/1.1" && version != "HTTP/1.0") {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported HTTP version: ", version));
  }
  Http1RequestHead head;
  head.method = std::string(method);
  absl::AsciiStrToUpper(&head.method);
  head.target = std::string(target);
  head.version = std::string(version);
  ABSL_RETURN_IF_ERROR(ParseHeaderLines(lines, 1, &head.headers));
  return head;
}

absl::StatusOr<Http1ResponseHead> ParseResponseHead(
    std::string_view head_block) {
  LineViews lines;
  ABSL_RETURN_IF_ERROR(SplitLines(head_block, &lines));
  const std::string_view status_line = lines[0];
  const size_t sp1 = status_line.find(' ');
  if (sp1 == std::string_view::npos) {
    return absl::InvalidArgumentError(
        absl::StrCat("Malformed HTTP/1.1 status line: ", status_line));
  }
  const std::string_view version = status_line.substr(0, sp1);
  const size_t sp2 = status_line.find(' ', sp1 + 1);
  const std::string_view code_sv =
      sp2 == std::string_view::npos
          ? status_line.substr(sp1 + 1)
          : status_line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string_view reason =
      sp2 == std::string_view::npos ? std::string_view{}
                                    : status_line.substr(sp2 + 1);
  if (version != "HTTP/1.1" && version != "HTTP/1.0") {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported HTTP version: ", version));
  }
  int status = 0;
  if (!absl::SimpleAtoi(code_sv, &status) || status < 100 || status > 599) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid HTTP/1.1 status code: ", code_sv));
  }
  Http1ResponseHead head;
  head.version = std::string(version);
  head.status = status;
  head.reason = std::string(reason);
  ABSL_RETURN_IF_ERROR(ParseHeaderLines(lines, 1, &head.headers));
  return head;
}

namespace {

absl::StatusOr<BodyPlan> PlanBody(const HttpHeaders& headers,
                                  bool allow_until_close) {
  const bool chunked =
      HeaderContainsToken(headers, "transfer-encoding", "chunked");
  const std::optional<std::string> length_header =
      GetHttpHeader(headers, "content-length");
  if (chunked) {
    return BodyPlan{.framing = BodyFraming::kChunked};
  }
  if (length_header.has_value()) {
    std::uint64_t length = 0;
    if (!absl::SimpleAtoi(*length_header, &length)) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid Content-Length: ", *length_header));
    }
    if (length > std::numeric_limits<size_t>::max()) {
      return absl::OutOfRangeError("Content-Length exceeds platform size");
    }
    return BodyPlan{.framing = BodyFraming::kContentLength,
                    .content_length = static_cast<size_t>(length)};
  }
  if (allow_until_close) {
    return BodyPlan{.framing = BodyFraming::kUntilClose};
  }
  return BodyPlan{.framing = BodyFraming::kNone};
}

}  // namespace

absl::StatusOr<BodyPlan> PlanRequestBody(const HttpHeaders& headers) {
  // A request without framing headers has no body (never reads until close).
  return PlanBody(headers, /*allow_until_close=*/false);
}

absl::StatusOr<BodyPlan> PlanResponseBody(std::string_view request_method,
                                          int status,
                                          const HttpHeaders& headers) {
  std::string method(request_method);
  absl::AsciiStrToUpper(&method);
  if (method == "HEAD" || (status >= 100 && status < 200) || status == 204 ||
      status == 304) {
    return BodyPlan{.framing = BodyFraming::kNone};
  }
  return PlanBody(headers, /*allow_until_close=*/true);
}

absl::Status ChunkedDecoder::Feed(std::string_view data, std::string* out,
                                  bool* complete, size_t max_output_size) {
  constexpr size_t kMaxLineSize = 8192;
  constexpr size_t kMaxTrailerBytes = 65536;
  constexpr size_t kMaxTrailerFields = 256;
  size_t offset = 0;
  while (offset < data.size() && state_ != State::kComplete) {
    switch (state_) {
      case State::kSize:
      case State::kTrailer: {
        const size_t newline = data.find('\n', offset);
        const bool have_line = newline != std::string_view::npos;
        const std::string_view slice = data.substr(
            offset, (have_line ? newline + 1 : data.size()) - offset);
        if (slice.size() > kMaxLineSize - pending_.size()) {
          return absl::ResourceExhaustedError("HTTP chunk line is too long");
        }
        pending_.append(slice);
        offset += slice.size();
        if (!have_line) {
          return absl::OkStatus();  // Wait for the rest of the line.
        }
        std::string_view line = pending_;
        if (!line.empty() && line.back() == '\n') {
          line.remove_suffix(1);
        }
        if (!line.empty() && line.back() == '\r') {
          line.remove_suffix(1);
        }
        if (state_ == State::kSize) {
          // Strip any chunk extensions after ';'.
          const size_t semicolon = line.find(';');
          if (semicolon != std::string_view::npos) {
            line = line.substr(0, semicolon);
          }
          line = absl::StripAsciiWhitespace(line);
          std::uint64_t size = 0;
          if (line.empty() || !absl::SimpleHexAtoi(std::string(line), &size)) {
            return absl::InvalidArgumentError(
                absl::StrCat("Invalid chunk size: ", line));
          }
          pending_.clear();
          if (size == 0) {
            state_ = State::kTrailer;  // Zero chunk: read optional trailers.
          } else {
            remaining_ = size;
            state_ = State::kData;
          }
        } else {  // kTrailer
          if (pending_.size() > kMaxTrailerBytes - trailer_bytes_) {
            return absl::ResourceExhaustedError("HTTP trailers are too large");
          }
          trailer_bytes_ += pending_.size();
          const bool blank = line.empty();
          if (blank) {
            state_ = State::kComplete;
          } else if (const size_t colon = line.find(':');
                     colon != std::string_view::npos) {
            if (trailers_.size() >= kMaxTrailerFields) {
              return absl::ResourceExhaustedError("Too many HTTP trailers");
            }
            // A malformed trailer line is dropped rather than failing the body:
            // everything the response was actually for has already been
            // delivered by this point.
            std::string name(line.substr(0, colon));
            absl::AsciiStrToLower(&name);
            trailers_.emplace_back(std::move(name),
                                   std::string(absl::StripAsciiWhitespace(
                                       line.substr(colon + 1))));
          }
          pending_.clear();
        }
        break;
      }
      case State::kData: {
        const size_t take = static_cast<size_t>(
            std::min<std::uint64_t>(remaining_, data.size() - offset));
        if (out->size() > max_output_size ||
            take > max_output_size - out->size() ||
            take > out->max_size() - out->size()) {
          return absl::OutOfRangeError("HTTP chunked body is too large");
        }
        out->append(data.substr(offset, take));
        offset += take;
        remaining_ -= take;
        if (remaining_ == 0) {
          state_ = State::kDataCrlf;
        }
        break;
      }
      case State::kDataCrlf: {
        // Consume the CRLF that terminates a chunk's data.
        const char character = data[offset];
        pending_.push_back(character);
        ++offset;
        if (character == '\n') {
          pending_.clear();
          state_ = State::kSize;
        } else if (pending_.size() > 2) {
          return absl::InvalidArgumentError("Missing CRLF after chunk data");
        }
        break;
      }
      case State::kComplete:
        break;
    }
  }
  if (complete != nullptr) {
    *complete = state_ == State::kComplete;
  }
  return absl::OkStatus();
}

std::string EncodeChunk(std::string_view data) {
  if (data.empty()) {
    return {};
  }
  return absl::StrCat(absl::Hex(data.size()), kCrlf, data, kCrlf);
}

std::string EncodeLastChunk(const HttpHeaders& trailers) {
  if (trailers.empty()) {
    return "0\r\n\r\n";
  }
  std::string out = "0\r\n";
  AppendHeaderBlock(trailers, &out);
  absl::StrAppend(&out, kCrlf);
  return out;
}

void AppendHeaderBlock(const HttpHeaders& headers, std::string* out) {
  for (const auto& [name, value] : headers) {
    absl::StrAppend(out, name, ": ", value, kCrlf);
  }
}

std::string SerializeRequest(std::string_view method, std::string_view target,
                             const HttpHeaders& headers) {
  std::string out = absl::StrCat(method, " ", target, " HTTP/1.1", kCrlf);
  AppendHeaderBlock(headers, &out);
  absl::StrAppend(&out, kCrlf);
  return out;
}

std::string SerializeResponse(int status, const HttpHeaders& headers,
                              std::string_view reason) {
  const std::string_view phrase =
      reason.empty() ? DefaultReasonPhrase(status) : reason;
  std::string out = absl::StrCat("HTTP/1.1 ", status, " ", phrase, kCrlf);
  AppendHeaderBlock(headers, &out);
  absl::StrAppend(&out, kCrlf);
  return out;
}

std::string ComputeWebSocketAccept(std::string_view key) {
  std::string input = absl::StrCat(key, kWebSocketGuid);
  std::array<unsigned char, SHA_DIGEST_LENGTH> digest{};
  SHA1(reinterpret_cast<const unsigned char*>(input.data()), input.size(),
       digest.data());
  return absl::Base64Escape(std::string_view(
      reinterpret_cast<const char*>(digest.data()), digest.size()));
}

std::string GenerateWebSocketKey() {
  std::array<unsigned char, 16> nonce{};
  RAND_bytes(nonce.data(), static_cast<int>(nonce.size()));
  return absl::Base64Escape(std::string_view(
      reinterpret_cast<const char*>(nonce.data()), nonce.size()));
}

std::string_view DefaultReasonPhrase(int status) {
  switch (status) {
    case 101:
      return "Switching Protocols";
    case 200:
      return "OK";
    case 204:
      return "No Content";
    case 400:
      return "Bad Request";
    case 404:
      return "Not Found";
    case 426:
      return "Upgrade Required";
    case 500:
      return "Internal Server Error";
    default:
      return "";
  }
}

}  // namespace a11::net::internal
