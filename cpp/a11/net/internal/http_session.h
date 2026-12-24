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

#ifndef A11_NET_INTERNAL_HTTP_SESSION_H_
#define A11_NET_INTERNAL_HTTP_SESSION_H_

#include <string_view>

#include <absl/status/status.h>

#include "a11/concurrency/future.h"

namespace a11::net::internal {

/** Transport lifecycle shared by TCP and QUIC HTTP sessions. */
class HttpSession {
 public:
  virtual ~HttpSession() = default;
  [[nodiscard]] virtual a11::Task Ready() const = 0;
  [[nodiscard]] virtual bool connected() const = 0;
  [[nodiscard]] virtual bool secure() const = 0;
  [[nodiscard]] virtual bool multiplexed() const = 0;
  [[nodiscard]] virtual std::string_view protocol() const = 0;
  [[nodiscard]] virtual void* absl_nullable GetImpl() const = 0;
  virtual absl::Status Close(absl::Status status) = 0;

  absl::Status Close() {
    return Close(absl::CancelledError("HTTP connection closed"));
  }
};

}  // namespace a11::net::internal
#endif  // A11_NET_INTERNAL_HTTP_SESSION_H_
