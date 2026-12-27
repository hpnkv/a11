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

#include "a11/net/internal/tls_apple.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <uv.h>

#include "a11/uv/loop.h"

namespace a11::net::internal {
namespace {

template <typename T>
struct CfDeleter {
  void operator()(T ref) const {
    if (ref != nullptr) {
      CFRelease(ref);
    }
  }
};

template <typename T>
using CfPtr = std::unique_ptr<std::remove_pointer_t<T>, CfDeleter<T>>;

int Reject(X509_STORE_CTX* absl_nonnull ctx, int err) {
  X509_STORE_CTX_set_error(ctx, err);
  return 0;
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

int EvaluateAppleDerChain(const std::vector<std::string>& der_chain,
                          const std::string& hostname) {
  if (der_chain.empty()) {
    return X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT;
  }
  CfPtr<CFMutableArrayRef> cert_array(
      CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks));
  if (cert_array == nullptr) {
    return X509_V_ERR_OUT_OF_MEM;
  }
  for (size_t i = 0; i < der_chain.size(); ++i) {
    CfPtr<CFDataRef> data(CFDataCreate(
        kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(der_chain[i].data()),
        static_cast<CFIndex>(der_chain[i].size())));
    if (data == nullptr) {
      return i == 0 ? X509_V_ERR_OUT_OF_MEM : X509_V_ERR_CERT_REJECTED;
    }
    CfPtr<SecCertificateRef> cert(
        SecCertificateCreateWithData(kCFAllocatorDefault, data.get()));
    if (cert == nullptr) {
      if (i == 0) {
        return X509_V_ERR_CERT_REJECTED;
      }
      continue;
    }
    CFArrayAppendValue(cert_array.get(), cert.get());
  }

  CfPtr<CFStringRef> cf_host;
  if (!hostname.empty()) {
    cf_host.reset(CFStringCreateWithBytes(
        kCFAllocatorDefault, reinterpret_cast<const UInt8*>(hostname.data()),
        static_cast<CFIndex>(hostname.size()), kCFStringEncodingUTF8, false));
    if (cf_host == nullptr) {
      return X509_V_ERR_OUT_OF_MEM;
    }
  }
  CfPtr<SecPolicyRef> policy(SecPolicyCreateSSL(/*server=*/true, cf_host.get()));
  if (policy == nullptr) {
    return X509_V_ERR_APPLICATION_VERIFICATION;
  }
  SecTrustRef raw_trust = nullptr;
  if (SecTrustCreateWithCertificates(cert_array.get(), policy.get(),
                                     &raw_trust) != errSecSuccess ||
      raw_trust == nullptr) {
    return X509_V_ERR_APPLICATION_VERIFICATION;
  }
  CfPtr<SecTrustRef> trust(raw_trust);
  CFErrorRef raw_error = nullptr;
  const bool trusted = SecTrustEvaluateWithError(trust.get(), &raw_error);
  if (raw_error != nullptr) {
    CFRelease(raw_error);
  }
  return trusted ? X509_V_OK : X509_V_ERR_APPLICATION_VERIFICATION;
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

struct AppleVerification {
  explicit AppleVerification(std::function<void()> cb) : ready(std::move(cb)) {}
  std::function<void()> ready;
  std::vector<std::string> der_chain;
  std::string hostname;
  int error = X509_V_ERR_UNSPECIFIED;
  bool started = false;
  bool complete = false;
};

int AppleVerificationKey() {
  static const int key = SSL_get_ex_new_index(
      0, nullptr, nullptr, nullptr,
      [](void*, void* value, CRYPTO_EX_DATA*, int, long, void*) {
        delete static_cast<std::shared_ptr<AppleVerification>*>(value);
      });
  return key;
}

struct AppleVerificationWork {
  uv_work_t request{};
  std::shared_ptr<AppleVerification> state;
};

int VerifyAppleTrust(X509_STORE_CTX* absl_nonnull ctx, void*) {
  auto* ssl = static_cast<SSL*>(
      X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
  std::shared_ptr<AppleVerification>* held = nullptr;
  if (ssl != nullptr && AppleVerificationKey() >= 0) {
    held = static_cast<std::shared_ptr<AppleVerification>*>(
        SSL_get_ex_data(ssl, AppleVerificationKey()));
  }
  if (held == nullptr) {
    // Synchronous fallback for transports without retry support (e.g. QUIC).
    std::vector<std::string> chain;
    std::string host;
    if (!ExtractChainAndHost(ctx, &chain, &host)) {
      return Reject(ctx, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
    }
    const int err = EvaluateAppleDerChain(chain, host);
    return err == X509_V_OK ? 1 : Reject(ctx, err);
  }

  auto& state = **held;
  if (state.complete) {
    if (state.error == X509_V_OK) {
      X509_STORE_CTX_set_error(ctx, X509_V_OK);
      return 1;
    }
    return Reject(ctx, state.error);
  }
  if (!state.started) {
    if (!ExtractChainAndHost(ctx, &state.der_chain, &state.hostname)) {
      return Reject(ctx, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
    }
    auto work = std::make_unique<AppleVerificationWork>();
    work->state = *held;
    work->request.data = work.get();
    const int queued = uv_queue_work(
        uv::UvExecutor::Instance().loop()->raw(), &work->request,
        [](uv_work_t* req) {
          auto& st = *static_cast<AppleVerificationWork*>(req->data)->state;
          st.error = EvaluateAppleDerChain(st.der_chain, st.hostname);
        },
        [](uv_work_t* req, int status) {
          std::unique_ptr<AppleVerificationWork> owned(
              static_cast<AppleVerificationWork*>(req->data));
          auto& st = *owned->state;
          if (status < 0) {
            st.error = X509_V_ERR_UNSPECIFIED;
          }
          st.complete = true;
          st.ready();
        });
    if (queued < 0) {
      return Reject(ctx, X509_V_ERR_UNSPECIFIED);
    }
    state.started = true;
    work.release();
  }
  SSL_set_retry_verify(ssl);
  return 1;
}

}  // namespace

void ConfigureAppleSystemTrust(SSL_CTX* absl_nonnull context) {
  SSL_CTX_set_cert_verify_callback(context, &VerifyAppleTrust, nullptr);
}

absl::Status ConfigureAppleTrustRetry(SSL* absl_nonnull connection,
                                      std::function<void()> ready) {
  if (AppleVerificationKey() < 0) {
    return absl::ResourceExhaustedError("Allocate Apple TLS verification key");
  }
  auto owner = std::make_unique<std::shared_ptr<AppleVerification>>(
      std::make_shared<AppleVerification>(std::move(ready)));
  if (SSL_set_ex_data(connection, AppleVerificationKey(), owner.get()) != 1) {
    return absl::ResourceExhaustedError("Attach Apple TLS verification state");
  }
  owner.release();
  return absl::OkStatus();
}

}  // namespace a11::net::internal
