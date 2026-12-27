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

#ifndef A11_NET_INTERNAL_TLS_ANDROID_H_
#define A11_NET_INTERNAL_TLS_ANDROID_H_

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <openssl/ssl.h>

namespace a11::net::internal {

// Host-supplied verifier backed by Android X509TrustManagerExtensions.
using AndroidTrustVerifier = std::function<absl::Status(
    const std::vector<std::string>& der_chain, std::string_view hostname)>;

// Installs or clears the process-wide Android trust verifier.
void SetAndroidTrustVerifier(AndroidTrustVerifier verifier);

// Configures OpenSSL to verify peer chains through the Android trust verifier
// or the platform CA directory when running outside a JVM.
absl::Status ConfigureAndroidSystemTrust(SSL_CTX* absl_nonnull context);

// Offloads Android trust evaluation from the libuv loop via retry.
absl::Status ConfigureAndroidTrustRetry(SSL* absl_nonnull connection,
                                        std::function<void()> ready);

}  // namespace a11::net::internal

#endif  // A11_NET_INTERNAL_TLS_ANDROID_H_
