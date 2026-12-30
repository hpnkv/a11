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

#ifndef A11_NET_INTERNAL_HTTP3_CONNECTION_H_
#define A11_NET_INTERNAL_HTTP3_CONNECTION_H_

#include <memory>
#include <string>

#include "a11/net/http2.h"
#include "a11/net/internal/http_session.h"

namespace a11::net::internal {

/** UDP listener owning its HTTP/3 sessions on the libuv loop. */
class Http3Server {
 public:
  virtual ~Http3Server() = default;
  virtual void Stop() = 0;
  virtual absl::Status ReloadTls(std::string cert_file,
                                 std::string key_file) = 0;
  [[nodiscard]] virtual std::uint16_t port() const = 0;
};

/** Connects QUIC, verifies TLS, and waits for HTTP/3 peer settings. */
a11::Future<std::shared_ptr<HttpSession>> ConnectHttp3(std::string host,
                                                       std::uint16_t port,
                                                       Http2Options options);

/** Binds a QUIC listener on the HTTP server's numerical port. */
absl::StatusOr<std::shared_ptr<Http3Server>> ListenHttp3(
    const std::string& address, std::uint16_t port, Http2RequestHandler handler,
    Http2Options options);

}  // namespace a11::net::internal
#endif  // A11_NET_INTERNAL_HTTP3_CONNECTION_H_
