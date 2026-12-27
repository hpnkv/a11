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

#include "a11/net/internal/tls_android.h"

#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/status/status.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <uv.h>

#include "a11/uv/loop.h"
#include "thread/boost_primitives.h"

namespace a11::net::internal {
namespace {

struct VerifierSlot {
  thread::Mutex mu;
  AndroidTrustVerifier verifier ABSL_GUARDED_BY(mu);
};

VerifierSlot& GlobalVerifier() {
  static absl::NoDestructor<VerifierSlot> slot;
  return *slot;
}

AndroidTrustVerifier CurrentVerifier() {
  auto& slot = GlobalVerifier();
  thread::MutexLock lock(&slot.mu);
  return slot.verifier;
}

bool EncodeX509Der(X509* absl_nonnull cert, std::string* absl_nonnull out) {
  const int len = i2d_X509(cert, nullptr);
  if (len <= 0) {
    return false;
  }
  out->resize(static_cast<size_t>(len));
  auto* ptr = reinterpret_cast<unsigned char*>(out->data());
  return i2d_X509(cert, &ptr) == len;
}

bool ExtractChainAndHost(X509_STORE_CTX* absl_nonnull ctx,
                         std::vector<std::string>* out_chain,
                         std::string* out_host) {
  X509* leaf = X509_STORE_CTX_get0_cert(ctx);
  if (leaf == nullptr) {
    return false;
  }
  std::string leaf_der;
  if (!EncodeX509Der(leaf, &leaf_der)) {
    return false;
  }
  out_chain->push_back(std::move(leaf_der));
  STACK_OF(X509)* untrusted = X509_STORE_CTX_get0_untrusted(ctx);
  if (untrusted != nullptr) {
    const int count = sk_X509_num(untrusted);
    for (int i = 0; i < count; ++i) {
      X509* candidate = sk_X509_value(untrusted, i);
      if (candidate == nullptr || candidate == leaf) {
        continue;
      }
      std::string der;
      if (EncodeX509Der(candidate, &der)) {
        out_chain->push_back(std::move(der));
      }
    }
  }
  X509_VERIFY_PARAM* param = X509_STORE_CTX_get0_param(ctx);
  if (param != nullptr) {
    const char* peer = X509_VERIFY_PARAM_get0_host(param, 0);
    if (peer != nullptr) {
      *out_host = peer;
    }
  }
  if (out_host->empty()) {
    auto* ssl = static_cast<SSL*>(
        X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
    if (ssl != nullptr) {
      const char* sni = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
      if (sni != nullptr) {
        *out_host = sni;
      }
    }
  }
  return true;
}

struct AndroidVerification {
  explicit AndroidVerification(std::function<void()> cb)
      : ready(std::move(cb)) {}
  std::function<void()> ready;
  AndroidTrustVerifier verifier;
  std::vector<std::string> der_chain;
  std::string hostname;
  int error = X509_V_ERR_UNSPECIFIED;
  bool started = false;
  bool complete = false;
};

int AndroidVerificationKey() {
  static const int key = SSL_get_ex_new_index(
      0, nullptr, nullptr, nullptr,
      [](void*, void* value, CRYPTO_EX_DATA*, int, long, void*) {
        delete static_cast<std::shared_ptr<AndroidVerification>*>(value);
      });
  return key;
}

struct AndroidVerificationWork {
  uv_work_t request{};
  std::shared_ptr<AndroidVerification> state;
};

int VerifyAndroidTrust(X509_STORE_CTX* absl_nonnull ctx, void*) {
  AndroidTrustVerifier verifier = CurrentVerifier();
  if (!verifier) {
    return X509_verify_cert(ctx);
  }
  auto* ssl = static_cast<SSL*>(
      X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
  std::shared_ptr<AndroidVerification>* held = nullptr;
  if (ssl != nullptr && AndroidVerificationKey() >= 0) {
    held = static_cast<std::shared_ptr<AndroidVerification>*>(
        SSL_get_ex_data(ssl, AndroidVerificationKey()));
  }
  if (held == nullptr) {
    std::vector<std::string> chain;
    std::string host;
    if (!ExtractChainAndHost(ctx, &chain, &host)) {
      X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
      return 0;
    }
    const absl::Status status = verifier(chain, host);
    if (!status.ok()) {
      X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
      return 0;
    }
    return 1;
  }

  auto& state = **held;
  if (state.complete) {
    if (state.error == X509_V_OK) {
      X509_STORE_CTX_set_error(ctx, X509_V_OK);
      return 1;
    }
    X509_STORE_CTX_set_error(ctx, state.error);
    return 0;
  }
  if (!state.started) {
    if (!ExtractChainAndHost(ctx, &state.der_chain, &state.hostname)) {
      X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
      return 0;
    }
    state.verifier = std::move(verifier);
    auto work = std::make_unique<AndroidVerificationWork>();
    work->state = *held;
    work->request.data = work.get();
    const int queued = uv_queue_work(
        uv::UvExecutor::Instance().loop()->raw(), &work->request,
        [](uv_work_t* req) {
          auto& st = *static_cast<AndroidVerificationWork*>(req->data)->state;
          const absl::Status s = st.verifier(st.der_chain, st.hostname);
          st.error = s.ok() ? X509_V_OK : X509_V_ERR_APPLICATION_VERIFICATION;
        },
        [](uv_work_t* req, int status) {
          std::unique_ptr<AndroidVerificationWork> owned(
              static_cast<AndroidVerificationWork*>(req->data));
          auto& st = *owned->state;
          if (status < 0) {
            st.error = X509_V_ERR_UNSPECIFIED;
          }
          st.complete = true;
          st.ready();
        });
    if (queued < 0) {
      X509_STORE_CTX_set_error(ctx, X509_V_ERR_UNSPECIFIED);
      return 0;
    }
    state.started = true;
    work.release();
  }
  SSL_set_retry_verify(ssl);
  return 1;
}

}  // namespace

void SetAndroidTrustVerifier(AndroidTrustVerifier verifier) {
  auto& slot = GlobalVerifier();
  thread::MutexLock lock(&slot.mu);
  slot.verifier = std::move(verifier);
}

absl::Status ConfigureAndroidSystemTrust(SSL_CTX* absl_nonnull context) {
  bool loaded_roots = false;
  for (const char* dir : {"/apex/com.android.conscrypt/cacerts",
                          "/system/etc/security/cacerts"}) {
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec) && !ec) {
      if (SSL_CTX_load_verify_locations(context, nullptr, dir) == 1) {
        loaded_roots = true;
      }
    }
  }
  SSL_CTX_set_cert_verify_callback(context, &VerifyAndroidTrust, nullptr);
  if (!loaded_roots && !CurrentVerifier()) {
    return absl::FailedPreconditionError(
        "No Android system CA directory or trust verifier is available");
  }
  return absl::OkStatus();
}

absl::Status ConfigureAndroidTrustRetry(SSL* absl_nonnull connection,
                                        std::function<void()> ready) {
  if (AndroidVerificationKey() < 0) {
    return absl::ResourceExhaustedError(
        "Allocate Android TLS verification key");
  }
  auto owner = std::make_unique<std::shared_ptr<AndroidVerification>>(
      std::make_shared<AndroidVerification>(std::move(ready)));
  if (SSL_set_ex_data(connection, AndroidVerificationKey(), owner.get()) != 1) {
    return absl::ResourceExhaustedError(
        "Attach Android TLS verification state");
  }
  owner.release();
  return absl::OkStatus();
}

}  // namespace a11::net::internal
