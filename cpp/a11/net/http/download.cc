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

#include "a11/net/http/download.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <openssl/evp.h>

#include "a11/concurrency/blocking_pool.h"
#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/io/atomic_file.h"
#include "a11/io/internal/native_path.h"
#include "a11/io/read_buffer.h"
#include "a11/net/http/fetch.h"
#include "thread/selectables.h"

namespace a11::net {
namespace {

using EvpContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

std::string PathUtf8(const std::filesystem::path& path) {
  return io::internal::NativePathBytes(path);
}

EvpContext NewSha1Context() {
  EvpContext context(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (context != nullptr &&
      EVP_DigestInit_ex(context.get(), EVP_sha1(), nullptr) != 1) {
    context.reset();
  }
  return context;
}

absl::StatusOr<std::string> FinishSha1(EVP_MD_CTX* absl_nonnull context) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(context, digest.data(), &length) != 1) {
    return absl::InternalError("SHA-1 finalisation failed");
  }
  std::string hex;
  hex.reserve(static_cast<size_t>(length) * 2);
  for (unsigned int index = 0; index < length; ++index) {
    absl::StrAppendFormat(&hex, "%02x", digest[index]);
  }
  return hex;
}

absl::Status EnsureParentDirectory(const std::filesystem::path& destination) {
  const std::filesystem::path parent = destination.parent_path();
  if (parent.empty()) {
    return absl::OkStatus();
  }
  std::error_code error;
  std::filesystem::create_directories(parent, error);
  if (error) {
    std::error_code inspected;
    if (!std::filesystem::is_directory(parent, inspected)) {
      return absl::UnavailableError(absl::StrCat(
          "could not create ", parent.string(), ": ", error.message()));
    }
  }
  return absl::OkStatus();
}

bool DigestsMatch(std::string_view expected, std::string_view actual) {
  return absl::AsciiStrToLower(expected) == absl::AsciiStrToLower(actual);
}

absl::StatusOr<std::filesystem::path> RunDownload(std::string_view url,
                                                  DownloadOptions options) {
  if (options.destination.empty()) {
    return absl::InvalidArgumentError(
        "DownloadOptions.destination is required");
  }
  std::filesystem::path destination = options.destination;

  ABSL_RETURN_IF_ERROR(options.fetch.control.Check());
  std::error_code inspected;
  const bool exists = std::filesystem::exists(destination, inspected);
  if (inspected) {
    return absl::UnavailableError(absl::StrCat(
        "could not inspect ", destination.string(), ": ", inspected.message()));
  }
  if (exists) {
    if (options.expected_sha1.empty()) {
      return destination;
    }
    // A digest we cannot read is not a reason to fail: treat it as a miss and
    // re-fetch over the top.
    const absl::StatusOr<std::string> cached = FileSha1(destination);
    if (cached.ok() && DigestsMatch(options.expected_sha1, *cached)) {
      return destination;
    }
  }

  ABSL_RETURN_IF_ERROR(EnsureParentDirectory(destination));
  auto temporary = io::AtomicFile::Create(PathUtf8(destination), 0666u);
  if (!temporary.ok()) {
    return absl::UnavailableError(
        absl::StrCat("could not open temporary download for writing: ",
                     temporary.status().message()));
  }
  io::AtomicFile& out = *temporary;

  EvpContext digest = NewSha1Context();
  if (digest == nullptr) {
    return absl::InternalError("could not initialise a SHA-1 context");
  }

  FetchSink sink = [&out, &digest](std::string_view chunk) -> absl::Status {
    if (EVP_DigestUpdate(digest.get(), chunk.data(), chunk.size()) != 1) {
      return absl::InternalError("SHA-1 update failed");
    }
    auto status = io::WriteAll(out, chunk);
    return status.ok()
               ? status
               : absl::UnavailableError("writing the downloaded body failed");
  };

  // The blocking core, not FetchToSink: this already runs on the fiber Download
  // submitted, and nesting a Submit would only spend a second one to block this
  // one against.
  const absl::StatusOr<HttpResponseHead> head = internal::FetchBlocking(
      url, std::move(options.fetch), sink, options.on_progress);
  if (!head.ok()) {
    return head.status();
  }

  if (!options.expected_sha1.empty()) {
    const absl::StatusOr<std::string> actual = FinishSha1(digest.get());
    if (!actual.ok()) {
      return actual.status();
    }
    if (!DigestsMatch(options.expected_sha1, *actual)) {
      return absl::DataLossError(absl::StrCat(
          "downloaded ", destination.filename().string(), " has SHA-1 ",
          *actual, ", expected ", options.expected_sha1));
    }
  }

  ABSL_RETURN_IF_ERROR(options.fetch.control.Check());
  const auto published = out.Commit(false);
  if (!published.ok()) {
    return absl::UnavailableError(absl::StrCat(
        "could not move the download into place: ", published.message()));
  }
  return destination;
}

}  // namespace

absl::StatusOr<std::string> FileSha1(const std::filesystem::path& path) {
  ABSL_ASSIGN_OR_RETURN(auto input, io::File::Open(PathUtf8(path)));
  EvpContext digest = NewSha1Context();
  if (digest == nullptr) {
    return absl::InternalError("could not initialise a SHA-1 context");
  }
  // On the heap: this runs on a fiber whose whole stack is 64 KiB, so a buffer
  // of that size as a local would overflow it into the neighbouring stack.
  io::ReadBuffer buffer;
  while (true) {
    const std::span<char> writable = buffer.Prepare(64 * 1024);
    ABSL_ASSIGN_OR_RETURN(const size_t count, input.Read(writable));
    if (count == 0) {
      break;
    }
    ABSL_RETURN_IF_ERROR(buffer.Commit(count));
    const std::string_view bytes = buffer.bytes();
    if (EVP_DigestUpdate(digest.get(), bytes.data(), bytes.size()) != 1) {
      return absl::InternalError("SHA-1 update failed");
    }
  }
  return FinishSha1(digest.get());
}

a11::Future<std::filesystem::path> Download(std::string url,
                                            DownloadOptions options) {
  auto cancel_source = std::make_shared<a11::CancellationSource>();
  const a11::CancellationToken cancel_token = cancel_source->Token();
  return a11::SubmitWithCancellationHook<std::filesystem::path>(
      [url = std::move(url), options = std::move(options),
       cancel_token]() mutable -> absl::StatusOr<std::filesystem::path> {
        thread::PermanentEvent cancel_event;
        const a11::CancellationCallback cancel_bridge(
            cancel_token, [&cancel_event]() { cancel_event.Notify(); });
        const auto caller_control = options.fetch.control;
        options.fetch.control.cancel = &cancel_event;
        options.fetch.control.parent = &caller_control;
        auto pool = options.io_pool;
        if (pool) {
          absl::StatusOr<std::filesystem::path> result;
          auto status = pool->Execute([&] {
            result = RunDownload(url, std::move(options));
            return result.status();
          });
          if (!status.ok()) {
            return status;
          }
          return result;
        }
        return RunDownload(std::move(url), std::move(options));
      },
      [cancel_source = std::move(cancel_source)] {
        (void)cancel_source->RequestCancel();
      },
      {});
}

}  // namespace a11::net
