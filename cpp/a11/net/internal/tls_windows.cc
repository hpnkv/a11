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

#include "a11/net/internal/tls_windows.h"

#include <memory>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <uv.h>
#include <wincrypt.h>
#include <windows.h>

#include "a11/uv/loop.h"

namespace a11::net::internal {
namespace {
class CertificateStore {
 public:
  CertificateStore()
      : store_(CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0,
                             CERT_STORE_CREATE_NEW_FLAG, nullptr)) {}

  ~CertificateStore() {
    if (store_ != nullptr) {
      CertCloseStore(store_, 0);
    }
  }

  CertificateStore(const CertificateStore&) = delete;
  CertificateStore& operator=(const CertificateStore&) = delete;

  HCERTSTORE get() const { return store_; }

 private:
  HCERTSTORE store_;
};

using NativeCertificate =
    std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)>;
using NativeChain = std::unique_ptr<const CERT_CHAIN_CONTEXT,
                                    decltype(&CertFreeCertificateChain)>;
using Certificate = std::unique_ptr<X509, decltype(&X509_free)>;

class CertificateEngine {
 public:
  CertificateEngine() {
    CERT_CHAIN_ENGINE_CONFIG config{};
    config.cbSize = sizeof(config);
    config.dwUrlRetrievalTimeout = 5000;
    valid_ = CertCreateCertificateChainEngine(&config, &engine_) != FALSE;
  }

  CertificateEngine(const CertificateEngine&) = delete;
  CertificateEngine& operator=(const CertificateEngine&) = delete;

  ~CertificateEngine() {
    if (valid_) {
      CertFreeCertificateChainEngine(engine_);
    }
  }

  bool valid() const { return valid_; }

  HCERTCHAINENGINE get() const { return engine_; }

 private:
  HCERTCHAINENGINE engine_ = nullptr;
  bool valid_ = false;
};

NativeCertificate Encode(X509* absl_nonnull certificate) {
  const int length = i2d_X509(certificate, nullptr);
  if (length <= 0) {
    return {nullptr, &CertFreeCertificateContext};
  }
  std::vector<unsigned char> bytes(static_cast<size_t>(length));
  unsigned char* next = bytes.data();
  if (i2d_X509(certificate, &next) != length) {
    return {nullptr, &CertFreeCertificateContext};
  }
  return {CertCreateCertificateContext(X509_ASN_ENCODING, bytes.data(),
                                       static_cast<DWORD>(bytes.size())),
          &CertFreeCertificateContext};
}

Certificate Decode(PCCERT_CONTEXT certificate) {
  const unsigned char* bytes = certificate->pbCertEncoded;
  return {
      d2i_X509(nullptr, &bytes, static_cast<long>(certificate->cbCertEncoded)),
      &X509_free};
}

struct StackDeleter {
  void operator()(STACK_OF(X509) * absl_nullable stack) const {
    sk_X509_pop_free(stack, &X509_free);
  }
};

int Reject(X509_STORE_CTX* absl_nonnull context, int error) {
  X509_STORE_CTX_set_error(context, error);
  return 0;
}

int VerifyChain(X509_STORE_CTX* absl_nonnull context) {
  X509* certificate = X509_STORE_CTX_get0_cert(context);
  if (certificate == nullptr) {
    return Reject(context, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
  }
  auto leaf = Encode(certificate);
  CertificateStore additional;
  if (!leaf || additional.get() == nullptr) {
    return Reject(context, X509_V_ERR_OUT_OF_MEM);
  }
  STACK_OF(X509)* supplied = X509_STORE_CTX_get0_untrusted(context);
  const int supplied_count = sk_X509_num(supplied);
  const int depth =
      X509_VERIFY_PARAM_get_depth(X509_STORE_CTX_get0_param(context));
  if (supplied_count > 0 && depth >= 0 && supplied_count - 1 > depth) {
    return Reject(context, X509_V_ERR_CERT_CHAIN_TOO_LONG);
  }
  for (int i = 0; i < supplied_count; ++i) {
    auto item = Encode(sk_X509_value(supplied, i));
    if (!item ||
        !CertAddCertificateContextToStore(additional.get(), item.get(),
                                          CERT_STORE_ADD_ALWAYS, nullptr)) {
      return Reject(context, X509_V_ERR_UNSPECIFIED);
    }
  }
  char server_auth[] = szOID_PKIX_KP_SERVER_AUTH;
  char* usages[] = {server_auth};
  CERT_CHAIN_PARA parameters{};
  parameters.cbSize = sizeof(parameters);
  parameters.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
  parameters.RequestedUsage.Usage.cUsageIdentifier = 1;
  parameters.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
  PCCERT_CHAIN_CONTEXT raw_chain = nullptr;
  CertificateEngine engine;
  if (!engine.valid() ||
      !CertGetCertificateChain(engine.get(), leaf.get(), nullptr,
                               additional.get(), &parameters, 0, nullptr,
                               &raw_chain)) {
    return Reject(context, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
  }
  const NativeChain chain(raw_chain, &CertFreeCertificateChain);
  CERT_CHAIN_POLICY_PARA policy{};
  policy.cbSize = sizeof(policy);
  CERT_CHAIN_POLICY_STATUS status{};
  status.cbSize = sizeof(status);
  if (!CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_BASE, chain.get(),
                                        &policy, &status)) {
    return Reject(context, X509_V_ERR_CERT_UNTRUSTED);
  }
  if (status.dwError != 0) {
    const auto native_error = static_cast<HRESULT>(status.dwError);
    const int error =
        native_error == CERT_E_EXPIRED       ? X509_V_ERR_CERT_HAS_EXPIRED
        : native_error == CERT_E_WRONG_USAGE ? X509_V_ERR_INVALID_PURPOSE
        : native_error == TRUST_E_EXPLICIT_DISTRUST ? X509_V_ERR_CERT_REJECTED
                                                    : X509_V_ERR_CERT_UNTRUSTED;
    return Reject(context, error);
  }
  if (chain->cChain == 0 || chain->rgpChain[0]->cElement == 0) {
    return Reject(context, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
  }
  const auto* path = chain->rgpChain[0];
  std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> roots(
      X509_STORE_new(), &X509_STORE_free);
  std::unique_ptr<STACK_OF(X509), StackDeleter> intermediates(
      sk_X509_new_null());
  std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> verifier(
      X509_STORE_CTX_new(), &X509_STORE_CTX_free);
  if (!roots || !intermediates || !verifier) {
    return Reject(context, X509_V_ERR_OUT_OF_MEM);
  }
  for (DWORD i = 1; i < path->cElement; ++i) {
    auto item = Decode(path->rgpElement[i]->pCertContext);
    if (!item) {
      return Reject(context, X509_V_ERR_UNSPECIFIED);
    }
    if (i + 1 == path->cElement) {
      if (X509_STORE_add_cert(roots.get(), item.get()) != 1) {
        return Reject(context, X509_V_ERR_UNSPECIFIED);
      }
    } else {
      if (sk_X509_push(intermediates.get(), item.get()) == 0) {
        return Reject(context, X509_V_ERR_OUT_OF_MEM);
      }
      item.release();
    }
  }
  if (path->cElement == 1 &&
      X509_STORE_add_cert(roots.get(), certificate) != 1) {
    return Reject(context, X509_V_ERR_UNSPECIFIED);
  }
  // Windows enforces store properties; OpenSSL enforces the same hostname,
  // key strength and certificate-extension rules as on Linux and macOS.
  if (X509_STORE_CTX_init(verifier.get(), roots.get(), certificate,
                          intermediates.get()) != 1 ||
      X509_VERIFY_PARAM_set1(X509_STORE_CTX_get0_param(verifier.get()),
                             X509_STORE_CTX_get0_param(context)) != 1) {
    return Reject(context, X509_V_ERR_UNSPECIFIED);
  }
  const int verified = X509_verify_cert(verifier.get());
  X509_STORE_CTX_set_error(context, X509_STORE_CTX_get_error(verifier.get()));
  X509_STORE_CTX_set_error_depth(
      context, X509_STORE_CTX_get_error_depth(verifier.get()));
  if (verified == 1) {
    X509_STORE_CTX_set0_verified_chain(
        context, X509_STORE_CTX_get1_chain(verifier.get()));
  }
  return verified == 1 ? 1 : 0;
}

struct Verification {
  explicit Verification(std::function<void()> callback)
      : ready(std::move(callback)) {}

  std::function<void()> ready;
  Certificate leaf{nullptr, &X509_free};
  std::unique_ptr<STACK_OF(X509), StackDeleter> supplied;
  std::unique_ptr<X509_VERIFY_PARAM, decltype(&X509_VERIFY_PARAM_free)>
      parameters{nullptr, &X509_VERIFY_PARAM_free};
  std::unique_ptr<STACK_OF(X509), StackDeleter> chain;
  int error = X509_V_ERR_UNSPECIFIED;
  int depth = 0;
  bool started = false;   // I/O loop only.
  bool complete = false;  // I/O loop only.
};

int VerificationKey() {
  static const int key = SSL_get_ex_new_index(
      0, nullptr, nullptr, nullptr,
      [](void*, void* value, CRYPTO_EX_DATA*, int, long, void*) {
        delete static_cast<std::shared_ptr<Verification>*>(value);
      });
  return key;
}

struct VerificationWork {
  uv_work_t request{};
  std::shared_ptr<Verification> state;
};

int Verify(X509_STORE_CTX* absl_nonnull context, void* absl_nullable) {
  auto* connection = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(
      context, SSL_get_ex_data_X509_STORE_CTX_idx()));
  if (connection == nullptr || VerificationKey() < 0) {
    return Reject(context, X509_V_ERR_UNSPECIFIED);
  }
  auto* held = static_cast<std::shared_ptr<Verification>*>(
      SSL_get_ex_data(connection, VerificationKey()));
  if (held == nullptr) {
    return Reject(context, X509_V_ERR_UNSPECIFIED);
  }
  auto& state = **held;
  if (state.complete) {
    X509_STORE_CTX_set_error(context, state.error);
    X509_STORE_CTX_set_error_depth(context, state.depth);
    if (state.error == X509_V_OK) {
      auto* chain = X509_chain_up_ref(state.chain.get());
      if (chain == nullptr) {
        return Reject(context, X509_V_ERR_OUT_OF_MEM);
      }
      X509_STORE_CTX_set0_verified_chain(context, chain);
      return 1;
    }
    return 0;
  }
  if (!state.started) {
    X509* leaf = X509_STORE_CTX_get0_cert(context);
    if (leaf == nullptr) {
      return Reject(context, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT);
    }
    state.leaf.reset(X509_dup(leaf));
    STACK_OF(X509)* supplied = X509_STORE_CTX_get0_untrusted(context);
    state.supplied.reset(X509_chain_up_ref(supplied));
    state.parameters.reset(X509_VERIFY_PARAM_new());
    if (!state.leaf || (supplied != nullptr && !state.supplied) ||
        !state.parameters ||
        X509_VERIFY_PARAM_set1(state.parameters.get(),
                               X509_STORE_CTX_get0_param(context)) != 1) {
      return Reject(context, X509_V_ERR_OUT_OF_MEM);
    }
    auto work = std::make_unique<VerificationWork>();
    work->state = *held;
    work->request.data = work.get();
    const int queued = uv_queue_work(
        uv::UvExecutor::Instance().loop()->raw(), &work->request,
        [](uv_work_t* request) {
          auto& value = *static_cast<VerificationWork*>(request->data)->state;
          std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)>
              copied(X509_STORE_CTX_new(), &X509_STORE_CTX_free);
          if (copied &&
              X509_STORE_CTX_init(copied.get(), nullptr, value.leaf.get(),
                                  value.supplied.get()) == 1 &&
              X509_VERIFY_PARAM_set1(X509_STORE_CTX_get0_param(copied.get()),
                                     value.parameters.get()) == 1) {
            const int result = VerifyChain(copied.get());
            value.error = X509_STORE_CTX_get_error(copied.get());
            value.depth = X509_STORE_CTX_get_error_depth(copied.get());
            if (result == 1) {
              value.chain.reset(X509_STORE_CTX_get1_chain(copied.get()));
            }
          }
        },
        [](uv_work_t* request, int status) {
          std::unique_ptr<VerificationWork> work(
              static_cast<VerificationWork*>(request->data));
          auto& value = *work->state;
          if (status < 0) {
            value.error = X509_V_ERR_UNSPECIFIED;
          }
          value.complete = true;
          value.ready();
        });
    if (queued < 0) {
      return Reject(context, X509_V_ERR_UNSPECIFIED);
    }
    state.started = true;
    work.release();
  }
  SSL_set_retry_verify(connection);
  return 1;
}
}  // namespace

void ConfigureWindowsSystemTrust(SSL_CTX* absl_nonnull context) {
  SSL_CTX_set_cert_verify_callback(context, &Verify, nullptr);
}

absl::Status ConfigureWindowsTrustRetry(SSL* absl_nonnull connection,
                                        std::function<void()> ready) {
  if (VerificationKey() < 0) {
    return absl::ResourceExhaustedError(
        "Allocate Windows TLS verification key");
  }
  auto owner = std::make_unique<std::shared_ptr<Verification>>(
      std::make_shared<Verification>(std::move(ready)));
  if (SSL_set_ex_data(connection, VerificationKey(), owner.get()) != 1) {
    return absl::ResourceExhaustedError(
        "Attach Windows TLS verification state");
  }
  owner.release();
  return absl::OkStatus();
}
}  // namespace a11::net::internal
