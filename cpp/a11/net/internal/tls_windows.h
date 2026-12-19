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

#ifndef A11_NET_INTERNAL_TLS_WINDOWS_H_
#define A11_NET_INTERNAL_TLS_WINDOWS_H_

#include <functional>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <openssl/ssl.h>

namespace a11::net::internal {
// Use installed Windows trust policy, retaining OpenSSL's certificate checks.
void ConfigureWindowsSystemTrust(SSL_CTX* absl_nonnull context);
// Resume the connection on the I/O loop after native trust retrieval finishes.
absl::Status ConfigureWindowsTrustRetry(SSL* absl_nonnull connection,
                                        std::function<void()> ready);
}  // namespace a11::net::internal
#endif  // A11_NET_INTERNAL_TLS_WINDOWS_H_
