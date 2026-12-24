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

#ifndef A11_NET_INTERNAL_HTTP_ALTERNATIVES_H_
#define A11_NET_INTERNAL_HTTP_ALTERNATIVES_H_

#include <optional>
#include <string_view>

#include "a11/net/http2.h"

namespace a11::net::internal {
/** Records same-host HTTP/3 Alt-Svc hints from a TLS response. */
void RememberHttpAlternative(std::string_view host, std::uint16_t port,
                             const Http2Options& options,
                             const HttpHeaders& headers);
/** Returns a live alternative compatible with the origin's TLS policy. */
std::optional<std::uint16_t> FindHttpAlternative(std::string_view host,
                                                 std::uint16_t port,
                                                 const Http2Options& options);
/** Temporarily suppresses a failed alternative before another connection. */
void ForgetHttpAlternative(std::string_view host, std::uint16_t port,
                           const Http2Options& options);
/** Observes response headers without retaining the connection. */
void ObserveHttpAlternative(
    const std::shared_ptr<Http2ResponseStream>& response, std::string host,
    std::uint16_t port, Http2Options options);
/** Sets Alt-Used when a connection uses a discovered alternative. */
void SetHttpAlternativeUsed(HttpHeaders* absl_nonnull headers,
                            std::string_view host,
                            std::optional<std::uint16_t> port);
/** Advertises the QUIC listener without overriding an application's header. */
void AdvertiseHttpAlternative(HttpHeaders* absl_nonnull headers,
                              const Http2Options& options, std::uint16_t port);
}  // namespace a11::net::internal
#endif  // A11_NET_INTERNAL_HTTP_ALTERNATIVES_H_
