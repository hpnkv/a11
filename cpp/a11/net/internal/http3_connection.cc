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

#include "a11/net/internal/http3_connection.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

#include <absl/cleanup/cleanup.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status_macros.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/rand.h>
#include <uv.h>
#if !defined(_WIN32)
#include <netinet/in.h>
#include <netinet/ip.h>
#include <sys/socket.h>
#include <sys/uio.h>
#if defined(__APPLE__)
#include <dlfcn.h>
#endif
#endif

#include "a11/concurrency/executor.h"
#include "a11/io/arena.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/internal/http_connection.h"
#include "a11/net/internal/http_streams.h"
#include "a11/net/internal/http_transport.h"
#include "a11/status.h"
#include "a11/stores/internal/chunk_store_common.h"

namespace a11::net {
namespace {
using internal::RunOnUv;
using internal::RunStatusOnUv;
using internal::UvError;
using internal::UvExecutor;

constexpr size_t kCidLength = 18;
constexpr size_t kMaxDatagramPayload = 16336;
constexpr size_t kPacketBatch = 32;
constexpr std::array<uint16_t, 6> kMtuProbes{1452, 16336, 8192,
                                             4096, 2048,  1472};
constexpr size_t kMaxConnections = 256;
constexpr size_t kMaxStreams = 100;
constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxPooledStreams = 64;
constexpr size_t kMaxRetainedStreamBufferBytes = 64 * 1024;
constexpr size_t kMaxRetainedStreamHeaders = 64;

void ClearBounded(std::string* absl_nonnull value) {
  value->clear();
  if (value->capacity() > kMaxRetainedStreamBufferBytes) {
    std::string().swap(*value);
  }
}

void ClearBounded(HttpHeaders* absl_nonnull headers) {
  headers->clear();
  if (headers->capacity() > kMaxRetainedStreamHeaders) {
    HttpHeaders().swap(*headers);
  }
}

uint64_t Timestamp() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

absl::Status QuicError(int code) {
  return absl::UnavailableError(absl::StrCat("QUIC: ", ngtcp2_strerror(code)));
}

absl::Status H3Error(int code) {
  return absl::UnavailableError(
      absl::StrCat("HTTP/3: ", nghttp3_strerror(code)));
}

std::string CidKey(const uint8_t* data, size_t size) {
  return {reinterpret_cast<const char*>(data), size};
}

socklen_t AddressSize(const sockaddr* address) {
  return address->sa_family == AF_INET6 ? sizeof(sockaddr_in6)
                                        : sizeof(sockaddr_in);
}

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && TARGET_OS_OSX
#define A11_HTTP3_APPLE_BATCH 1
#else
#define A11_HTTP3_APPLE_BATCH 0
#endif

#if A11_HTTP3_APPLE_BATCH
// XNU's private msghdr_x ABI. The optional path resolves sendmsg_x at runtime.
struct AppleDatagram {
  void* name = nullptr;
  socklen_t name_length = 0;
  iovec* vectors = nullptr;
  int vector_count = 0;
  void* control = nullptr;
  socklen_t control_length = 0;
  int flags = 0;
  size_t data_length = 0;
};

static_assert(sizeof(AppleDatagram) == 56);
static_assert(offsetof(AppleDatagram, vectors) == 16);
static_assert(offsetof(AppleDatagram, data_length) == 48);
#endif

absl::StatusOr<internal::SslContext> CreateQuicTlsContext(
    const Http2TlsOptions& options, bool server) {
  ABSL_ASSIGN_OR_RETURN(auto context,
                        internal::CreateTlsContext(options, server));
  if (SSL_CTX_set_min_proto_version(context.get(), TLS1_3_VERSION) != 1 ||
      SSL_CTX_set_max_proto_version(context.get(), TLS1_3_VERSION) != 1) {
    return absl::InternalError("QUIC TLS version configuration failed");
  }
  if (server) {
    SSL_CTX_set_alpn_select_cb(
        context.get(),
        [](SSL*, const unsigned char** out, unsigned char* len,
           const unsigned char* in, unsigned int size, void*) {
          static const unsigned char alpn[] = {2, 'h', '3'};
          return SSL_select_next_proto(const_cast<unsigned char**>(out), len,
                                       alpn, sizeof(alpn), in,
                                       size) == OPENSSL_NPN_NEGOTIATED
                     ? SSL_TLSEXT_ERR_OK
                     : SSL_TLSEXT_ERR_ALERT_FATAL;
        },
        nullptr);
  }
  return context;
}

struct DatagramSocket : std::enable_shared_from_this<DatagramSocket> {
  uv_udp_t handle{};
  uv_check_t check{};
  bool check_initialized = false;
  absl::InlinedVector<std::function<void()>, 8> deferred;
  sockaddr_storage local{};
  std::function<void(const uint8_t*, size_t, const sockaddr*)> receive;
  std::array<char, 65536> input{};
  std::unique_ptr<uint8_t[]> receive_batch;
  size_t received_in_batch = 0;
  bool closing = false;
  bool building_packets = false;
  size_t max_payload = 1452;
  io::MonotonicArena packet_arena{
      io::MonotonicArenaOptions{.initial_slab_bytes = 16384,
                                .max_slab_bytes = 512 * 1024,
                                .max_total_bytes = 1024 * 1024}};
#if defined(__APPLE__)
  bool apple_batch =
      a11::internal::EnvironmentValue("A11_HTTP3_APPLE_BATCH_IO") ==
      std::optional<std::string>("1");
#endif

  static absl::StatusOr<std::shared_ptr<DatagramSocket>> Bind(
      const sockaddr* address) {
    auto socket = std::make_shared<DatagramSocket>();
    int rv = uv_udp_init_ex(UvExecutor::Instance().loop()->raw(),
                            &socket->handle, UV_UDP_RECVMMSG);
    if (rv != 0) {
      return UvError(rv, "UDP initialization");
    }
    socket->handle.data = new std::shared_ptr<DatagramSocket>(socket);
    rv = uv_check_init(UvExecutor::Instance().loop()->raw(), &socket->check);
    if (rv != 0) {
      socket->Close();
      return UvError(rv, "UDP batch initialization");
    }
    socket->check_initialized = true;
    socket->check.data = new std::shared_ptr<DatagramSocket>(socket);

    rv = uv_udp_bind(&socket->handle, address, 0);
    if (rv != 0) {
      socket->Close();
      return UvError(rv, "UDP bind");
    }
    int receive_bytes = 4 * 1024 * 1024;
    (void)uv_recv_buffer_size(reinterpret_cast<uv_handle_t*>(&socket->handle),
                              &receive_bytes);
#if !defined(_WIN32)
    uv_os_fd_t descriptor;
    if (uv_fileno(reinterpret_cast<uv_handle_t*>(&socket->handle),
                  &descriptor) == 0) {
      int enabled = 1;
      int configured = -1;
#if defined(IP_DONTFRAG)
      if (address->sa_family == AF_INET) {
        configured = setsockopt(descriptor, IPPROTO_IP, IP_DONTFRAG, &enabled,
                                sizeof(enabled));
      }
#endif
#if defined(IPV6_DONTFRAG)
      if (address->sa_family == AF_INET6) {
        configured = setsockopt(descriptor, IPPROTO_IPV6, IPV6_DONTFRAG,
                                &enabled, sizeof(enabled));
      }
#endif
#if defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
      if (address->sa_family == AF_INET) {
        int policy = IP_PMTUDISC_DO;
        configured = setsockopt(descriptor, IPPROTO_IP, IP_MTU_DISCOVER,
                                &policy, sizeof(policy));
      }
#endif
      if (configured == 0) {
        socket->max_payload = kMaxDatagramPayload;
      }
    }
#endif
    int len = sizeof(socket->local);
    rv = uv_udp_getsockname(&socket->handle,
                            reinterpret_cast<sockaddr*>(&socket->local), &len);
    if (rv != 0) {
      socket->Close();
      return UvError(rv, "UDP local address");
    }
    rv = uv_udp_recv_start(
        &socket->handle,
        [](uv_handle_t* handle, size_t, uv_buf_t* buffer) {
          auto& socket =
              **static_cast<std::shared_ptr<DatagramSocket>*>(handle->data);
          if (uv_udp_using_recvmmsg(reinterpret_cast<uv_udp_t*>(handle))) {
            if (socket.receive_batch == nullptr) {
              socket.receive_batch =
                  std::make_unique_for_overwrite<uint8_t[]>(16 * 65536);
            }
            *buffer =
                uv_buf_init(reinterpret_cast<char*>(socket.receive_batch.get()),
                            16 * 65536);
          } else {
            *buffer =
                uv_buf_init(socket.input.data(),
                            static_cast<unsigned int>(socket.input.size()));
          }
        },
        [](uv_udp_t* handle, ssize_t size, const uv_buf_t* buffer,
           const sockaddr* peer, unsigned flags) {
          auto socket =
              *static_cast<std::shared_ptr<DatagramSocket>*>(handle->data);
          if (size > 0 && peer != nullptr && !(flags & UV_UDP_PARTIAL) &&
              socket->receive) {
            socket->receive(reinterpret_cast<uint8_t*>(buffer->base),
                            static_cast<size_t>(size), peer);
            ++socket->received_in_batch;
            socket->DrainBatch();
          }
        });
    if (rv != 0) {
      socket->Close();
      return UvError(rv, "UDP receive");
    }
    return socket;
  }

  absl::Status Send(const uint8_t* data, size_t size, const sockaddr* peer) {
    uv_buf_t buffer =
        uv_buf_init(reinterpret_cast<char*>(const_cast<uint8_t*>(data)),
                    static_cast<unsigned int>(size));
    int rv = uv_udp_try_send(&handle, &buffer, 1, peer);
    // Oversized discovery probes time out in ngtcp2 and leave DATA unaffected.
    if (rv >= 0 || rv == UV_EMSGSIZE) {
      return absl::OkStatus();
    }
    // Bounded asynchronous fallback retains each datagram until libuv sends it.
    if (rv != UV_EAGAIN || handle.send_queue_count >= 64) {
      return UvError(rv, "UDP send");
    }

    struct Pending {
      uv_udp_send_t request{};
      std::string data;
    };

    auto pending = std::make_unique<Pending>();
    pending->data.assign(reinterpret_cast<const char*>(data), size);
    buffer = uv_buf_init(pending->data.data(),
                         static_cast<unsigned int>(pending->data.size()));
    pending->request.data = pending.get();
    rv = uv_udp_send(&pending->request, &handle, &buffer, 1, peer,
                     [](uv_udp_send_t* request, int) {
                       delete static_cast<Pending*>(request->data);
                     });
    if (rv != 0) {
      return UvError(rv, "UDP queued send");
    }
    Pending* adopted = pending.release();
    CHECK(adopted != nullptr);
    return absl::OkStatus();
  }

  void DrainBatch() {
#if A11_HTTP3_APPLE_BATCH
    if (!apple_batch || closing || received_in_batch >= 64) {
      return;
    }
    using ReceiveMessages = int (*)(int, AppleDatagram*, unsigned int, int);
    static const auto receive_messages =
        reinterpret_cast<ReceiveMessages>(dlsym(RTLD_DEFAULT, "recvmsg_x"));
    if (receive_messages == nullptr) {
      return;
    }
    uv_os_fd_t descriptor;
    if (uv_fileno(reinterpret_cast<uv_handle_t*>(&handle), &descriptor) != 0) {
      return;
    }
    if (receive_batch == nullptr) {
      receive_batch = std::make_unique_for_overwrite<uint8_t[]>(16 * 65536);
    }
    std::array<AppleDatagram, 16> messages{};
    std::array<iovec, 16> vectors{};
    std::array<sockaddr_storage, 16> peers{};
    for (size_t i = 0; i < messages.size(); ++i) {
      vectors[i] = {receive_batch.get() + i * 65536, 65536};
      messages[i].name = &peers[i];
      messages[i].name_length = sizeof(sockaddr_storage);
      messages[i].vectors = &vectors[i];
      messages[i].vector_count = 1;
    }
    const int count = receive_messages(descriptor, messages.data(),
                                       messages.size(), MSG_DONTWAIT);
    if (count <= 0) {
      return;
    }
    received_in_batch += static_cast<size_t>(count);
    for (int i = 0; i < count && !closing; ++i) {
      const auto index = static_cast<size_t>(i);
      if ((messages[index].flags & MSG_TRUNC) == 0 && receive) {
        receive(receive_batch.get() + index * 65536,
                messages[index].data_length,
                reinterpret_cast<const sockaddr*>(&peers[index]));
      }
    }
#endif
  }

  absl::Status SendBatch(size_t count,
                         const std::array<uint8_t*, kPacketBatch>& buffers,
                         const std::array<size_t, kPacketBatch>& sizes,
                         std::array<sockaddr_storage, kPacketBatch>& peers) {
    size_t sent = 0;
#if A11_HTTP3_APPLE_BATCH || defined(__linux__)
    uv_os_fd_t descriptor;
    if (count > 1 &&
        uv_fileno(reinterpret_cast<uv_handle_t*>(&handle), &descriptor) == 0) {
      std::array<iovec, kPacketBatch> vectors{};
      for (size_t i = 0; i < count; ++i) {
        vectors[i] = {buffers[i], sizes[i]};
      }
#if A11_HTTP3_APPLE_BATCH
      if (apple_batch) {
        using SendMessages =
            int (*)(int, const AppleDatagram*, unsigned int, int);
        static const auto send_messages =
            reinterpret_cast<SendMessages>(dlsym(RTLD_DEFAULT, "sendmsg_x"));
        if (send_messages != nullptr) {
          std::array<AppleDatagram, kPacketBatch> messages{};
          for (size_t i = 0; i < count; ++i) {
            messages[i].name = &peers[i];
            messages[i].name_length =
                AddressSize(reinterpret_cast<const sockaddr*>(&peers[i]));
            messages[i].vectors = &vectors[i];
            messages[i].vector_count = 1;
          }
          const int result =
              send_messages(descriptor, messages.data(),
                            static_cast<unsigned int>(count), MSG_DONTWAIT);
          if (result > 0) {
            sent = static_cast<size_t>(result);
          } else if (result < 0 &&
                     (errno == ENOSYS || errno == EINVAL || errno == ENOTSUP)) {
            apple_batch = false;
          }
        } else {
          apple_batch = false;
        }
      }
#else
      std::array<mmsghdr, kPacketBatch> messages{};
      for (size_t i = 0; i < count; ++i) {
        messages[i].msg_hdr.msg_name = &peers[i];
        messages[i].msg_hdr.msg_namelen =
            AddressSize(reinterpret_cast<const sockaddr*>(&peers[i]));
        messages[i].msg_hdr.msg_iov = &vectors[i];
        messages[i].msg_hdr.msg_iovlen = 1;
      }
      const int result =
          sendmmsg(descriptor, messages.data(),
                   static_cast<unsigned int>(count), MSG_DONTWAIT);
      if (result > 0) {
        sent = static_cast<size_t>(result);
      }
#endif
    }
#endif
    for (size_t i = sent; i < count; ++i) {
      ABSL_RETURN_IF_ERROR(Send(buffers[i], sizes[i],
                                reinterpret_cast<const sockaddr*>(&peers[i])));
    }
    return absl::OkStatus();
  }

  void Defer(std::function<void()> work) {
    if (closing) {
      return;
    }
    const bool first = deferred.empty();
    deferred.push_back(std::move(work));
    if (!first) {
      return;
    }
    CHECK_EQ(uv_check_start(
                 &check,
                 [](uv_check_t* handle) {
                   auto socket = *static_cast<std::shared_ptr<DatagramSocket>*>(
                       handle->data);
                   uv_check_stop(handle);
                   socket->received_in_batch = 0;
                   auto pending = std::move(socket->deferred);
                   socket->deferred.clear();
                   for (auto& work : pending) {
                     work();
                   }
                 }),
             0);
  }

  void Close() {
    if (closing) {
      return;
    }
    closing = true;
    receive = {};
    deferred.clear();
    if (check_initialized) {
      uv_check_stop(&check);
      uv_close(reinterpret_cast<uv_handle_t*>(&check), [](uv_handle_t* handle) {
        delete static_cast<std::shared_ptr<DatagramSocket>*>(handle->data);
      });
    }
    uv_udp_recv_stop(&handle);
    uv_close(reinterpret_cast<uv_handle_t*>(&handle), [](uv_handle_t* handle) {
      delete static_cast<std::shared_ptr<DatagramSocket>*>(handle->data);
    });
  }
};
}  // namespace

class Http3Connection final
    : public internal::HttpSession,
      public HttpConnection,
      public std::enable_shared_from_this<Http3Connection> {
 public:
  Http3Connection(std::shared_ptr<DatagramSocket> socket, bool server,
                  Http2Options options, Http2RequestHandler handler,
                  internal::SslContext context = {})
      : socket_(std::move(socket)),
        server_(server),
        options_(std::move(options)),
        handler_(internal::GuardRequestHandler(std::move(handler))),
        context_(std::move(context)) {}

  ~Http3Connection() override {
    if (http_ != nullptr) {
      nghttp3_conn_del(http_);
    }
    if (ssl_ != nullptr) {
      SSL_set_app_data(ssl_, nullptr);
      SSL_free(ssl_);
    }
    if (crypto_ != nullptr) {
      ngtcp2_crypto_ossl_ctx_del(crypto_);
    }
    if (quic_ != nullptr) {
      ngtcp2_conn_del(quic_);
    }
  }

  Task Ready() const override { return ready_.future(); }

  bool connected() const override { return connected_.load(); }

  bool secure() const override { return true; }

  std::string_view protocol() const override { return "h3"; }

  bool multiplexed() const override { return true; }

  void* GetImpl() const override { return quic_; }

  absl::Status Close(absl::Status status) override {
    auto self = shared_from_this();
    return RunStatusOnUv(
        [self, status] {
          if (self->processing_packets_) {
            self->socket_->Defer([self, status] { self->CloseOnLoop(status); });
          } else {
            self->CloseOnLoop(status);
          }
          return absl::OkStatus();
        },
        this);
  }

  absl::Status Initialize(const sockaddr* peer, const ngtcp2_pkt_hd* initial,
                          std::string_view host) {
    static const int initialized = ngtcp2_crypto_ossl_init();
    if (initialized != 0) {
      return absl::InternalError("QUIC crypto initialization failed");
    }
    std::memcpy(&peer_, peer, AddressSize(peer));
    ngtcp2_cid dcid{}, scid{};
    scid.datalen = kCidLength;
    if (RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1) {
      return absl::InternalError("QUIC connection ID generation failed");
    }
    if (server_) {
      dcid = initial->scid;
    } else {
      dcid.datalen = NGTCP2_MIN_INITIAL_DCIDLEN;
      if (RAND_bytes(dcid.data, static_cast<int>(dcid.datalen)) != 1) {
        return absl::InternalError("QUIC destination ID generation failed");
      }
    }
    auto path = Path(peer);
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = Timestamp();
    settings.max_tx_udp_payload_size = socket_->max_payload;
    settings.pmtud_probes = kMtuProbes.data();
    settings.pmtud_probeslen =
        socket_->max_payload == kMaxDatagramPayload ? kMtuProbes.size() : 1;
    settings.handshake_timeout = static_cast<uint64_t>(
        absl::ToInt64Nanoseconds(options_.http3_connect_timeout));
    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    params.initial_max_streams_bidi = kMaxStreams;
    params.initial_max_streams_uni = 3;
    const size_t window = server_ ? options_.max_buffered_request_bytes
                                  : options_.max_buffered_response_bytes;
    params.initial_max_stream_data_bidi_local = window;
    params.initial_max_stream_data_bidi_remote = window;
    params.initial_max_stream_data_uni = 1024 * 1024;
    params.initial_max_data = window * 4 + 3 * 1024 * 1024;
    params.max_idle_timeout = 0;
    params.max_ack_delay = NGTCP2_MILLISECONDS;
    params.active_connection_id_limit = 2;
    params.disable_active_migration = 1;
    if (server_) {
      params.original_dcid = initial->dcid;
      params.original_dcid_present = 1;
    }
    ngtcp2_callbacks callbacks{};
    callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
    callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
    callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
    callbacks.update_key = ngtcp2_crypto_update_key_cb;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx =
        ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    callbacks.get_path_challenge_data2 =
        ngtcp2_crypto_get_path_challenge_data2_cb;
    callbacks.rand = [](uint8_t* out, size_t len, const ngtcp2_rand_ctx*) {
      CHECK_EQ(RAND_bytes(out, static_cast<int>(len)), 1);
    };
    callbacks.get_new_connection_id2 = [](ngtcp2_conn*, ngtcp2_cid* cid,
                                          ngtcp2_stateless_reset_token* token,
                                          size_t len, void* user) {
      if (RAND_bytes(cid->data, static_cast<int>(len)) != 1 ||
          RAND_bytes(token->data, sizeof(token->data)) != 1) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
      }
      cid->datalen = len;
      auto* self = static_cast<Http3Connection*>(user);
      if (self->register_cid) {
        self->register_cid(*cid, self->shared_from_this());
      }
      return 0;
    };
    callbacks.remove_connection_id = [](ngtcp2_conn*, const ngtcp2_cid* cid,
                                        void* user) {
      auto* self = static_cast<Http3Connection*>(user);
      if (self->retire_cid) {
        self->retire_cid(*cid);
      }
      return 0;
    };
    callbacks.handshake_completed = [](ngtcp2_conn*, void* user) {
      auto* self = static_cast<Http3Connection*>(user);
      return self->InitializeHttp().ok() ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    callbacks.recv_stream_data = [](ngtcp2_conn*, uint32_t flags, int64_t id,
                                    uint64_t, const uint8_t* data, size_t size,
                                    void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      if (self->http_ == nullptr) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
      }
      nghttp3_ssize consumed =
          nghttp3_conn_read_stream(self->http_, id, data, size,
                                   (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0);
      if (consumed < 0) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
      }
      self->Credit(id, static_cast<size_t>(consumed));
      return 0;
    };
    callbacks.acked_stream_data_offset = [](ngtcp2_conn*, int64_t id, uint64_t,
                                            uint64_t size, void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      if (self->http_ != nullptr &&
          nghttp3_conn_add_ack_offset(self->http_, id, size) != 0) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
      }
      return 0;
    };
    callbacks.extend_max_stream_data = [](ngtcp2_conn*, int64_t id, uint64_t,
                                          void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      if (self->http_ != nullptr) {
        nghttp3_conn_unblock_stream(self->http_, id);
      }
      return 0;
    };
    callbacks.stream_close = [](ngtcp2_conn*, uint32_t, int64_t id,
                                uint64_t code, void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      if (self->http_ != nullptr) {
        nghttp3_conn_close_stream(self->http_, id, code);
      }
      auto it = self->streams_.find(id);
      if (it != self->streams_.end()) {
        std::unique_ptr<Stream> owned = std::move(it->second);
        self->streams_.erase(it);
        FinishReaders(*owned, code == NGHTTP3_H3_NO_ERROR
                                  ? absl::OkStatus()
                                  : absl::CancelledError("QUIC stream closed"));
        self->RecycleStream(std::move(owned));
      }
      if (self->server_ && ngtcp2_is_bidi_stream(id)) {
        ngtcp2_conn_extend_max_streams_bidi(self->quic_, 1);
      }
      return 0;
    };
    callbacks.stream_reset = [](ngtcp2_conn*, int64_t id, uint64_t, uint64_t,
                                void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      if (self->http_ != nullptr) {
        nghttp3_conn_shutdown_stream_read(self->http_, id);
      }
      auto it = self->streams_.find(id);
      if (it != self->streams_.end()) {
        FinishReaders(*it->second,
                      absl::CancelledError("Peer reset QUIC stream"));
      }
      return 0;
    };
    int rv = server_ ? ngtcp2_conn_server_new(&quic_, &dcid, &scid, &path,
                                              initial->version, &callbacks,
                                              &settings, &params, nullptr, this)
                     : ngtcp2_conn_client_new(
                           &quic_, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1,
                           &callbacks, &settings, &params, nullptr, this);
    if (rv != 0) {
      return QuicError(rv);
    }
    if (register_cid) {
      register_cid(scid, shared_from_this());
    }
    if (server_ && register_cid) {
      register_cid(initial->dcid, shared_from_this());
    }
    if (context_ == nullptr) {
      ABSL_ASSIGN_OR_RETURN(context_,
                            CreateQuicTlsContext(options_.tls, server_));
    }
    ssl_ = SSL_new(context_.get());
    if (ssl_ == nullptr) {
      return absl::InternalError("QUIC SSL allocation failed");
    }
    crypto_ref_.get_conn = [](ngtcp2_crypto_conn_ref* ref) {
      return static_cast<Http3Connection*>(ref->user_data)->quic_;
    };
    crypto_ref_.user_data = this;
    SSL_set_app_data(ssl_, &crypto_ref_);
    if (ngtcp2_crypto_ossl_ctx_new(&crypto_, ssl_) != 0) {
      return absl::InternalError("QUIC TLS context allocation failed");
    }
    ngtcp2_conn_set_tls_native_handle(quic_, crypto_);
    if (server_) {
      if (ngtcp2_crypto_ossl_configure_server_session(ssl_) != 0) {
        return absl::InternalError("QUIC server TLS setup failed");
      }
      SSL_set_accept_state(ssl_);
    } else {
      if (ngtcp2_crypto_ossl_configure_client_session(ssl_) != 0) {
        return absl::InternalError("QUIC client TLS setup failed");
      }
      SSL_set_connect_state(ssl_);
      static const unsigned char alpn[] = {2, 'h', '3'};
      if (SSL_set_alpn_protos(ssl_, alpn, sizeof(alpn)) != 0) {
        return absl::InternalError("QUIC ALPN setup failed");
      }
      std::string hostname(host);
      SSL_set_tlsext_host_name(ssl_, hostname.c_str());
      if (options_.tls.verify_peer) {
        std::array<unsigned char, 16> ip{};
        auto* verify = SSL_get0_param(ssl_);
        if (uv_inet_pton(AF_INET, hostname.c_str(), ip.data()) == 0 ||
            uv_inet_pton(AF_INET6, hostname.c_str(), ip.data()) == 0) {
          if (X509_VERIFY_PARAM_set1_ip_asc(verify, hostname.c_str()) != 1) {
            return absl::InternalError("QUIC IP verification setup failed");
          }
        } else if (SSL_set1_host(ssl_, hostname.c_str()) != 1) {
          return absl::InternalError("QUIC hostname verification setup failed");
        }
      }
    }
    timer_ = UvExecutor::Instance().loop()->resource<uvw::timer_handle>();
    std::weak_ptr<Http3Connection> weak = shared_from_this();
    timer_->on<uvw::timer_event>([weak](const auto&, auto&) {
      if (auto self = weak.lock()) {
        self->OnTimer();
      }
    });
    return absl::OkStatus();
  }

  void Receive(const uint8_t* data, size_t size, const sockaddr* peer) {
    if (closed_) {
      return;
    }
    auto path = Path(peer);
    ngtcp2_pkt_info info{};
    int rv;
    {
      processing_packets_ = true;
      const absl::Cleanup parsing_done = [this] {
        processing_packets_ = false;
      };
      rv = ngtcp2_conn_read_pkt(quic_, &path, &info, data, size, Timestamp());
    }
    if (rv != 0) {
      CloseOnLoop(QuicError(rv));
      return;
    }
    if (connected_.load(std::memory_order_relaxed)) {
      ScheduleFlush();
    } else {
      auto status = Flush();
      if (!status.ok()) {
        CloseOnLoop(status);
      }
    }
  }

  std::function<void(const ngtcp2_cid&, std::shared_ptr<Http3Connection>)>
      register_cid;
  std::function<void(Http3Connection*)> on_closed;
  std::function<void(const ngtcp2_cid&)> retire_cid;

  absl::StatusOr<std::shared_ptr<Http2ResponseStream>> SubmitRequest(
      std::string method, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers, std::string body) override {
    if (body.size() > options_.max_request_body_size ||
        body.size() > options_.http3_max_pending_write_bytes) {
      return absl::OutOfRangeError("HTTP/3 request body exceeds limit");
    }
    auto self = shared_from_this();
    return RunOnUv<std::shared_ptr<Http2ResponseStream>>(
        [self, method = std::move(method), scheme = std::move(scheme),
         authority = std::move(authority), path = std::move(path),
         headers = std::move(headers), body = std::move(body)]() mutable
            -> absl::StatusOr<std::shared_ptr<Http2ResponseStream>> {
          return self->Open(std::move(method), {}, std::move(scheme),
                            std::move(authority), std::move(path),
                            std::move(headers), std::move(body), true);
        });
  }

  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> SubmitDuplex(
      std::string protocol, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers) override {
    return OpenDuplex("CONNECT", std::move(protocol), std::move(scheme),
                      std::move(authority), std::move(path),
                      std::move(headers));
  }

  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> SubmitStreamingRequest(
      std::string method, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers) override {
    return OpenDuplex(std::move(method), {}, std::move(scheme),
                      std::move(authority), std::move(path),
                      std::move(headers));
  }

  absl::Status WriteRequest(HttpStreamId id, std::string data) override {
    return Write(id, std::move(data));
  }

  absl::Status FinishRequest(HttpStreamId id) override { return Finish(id); }

  absl::Status SendHeaders(HttpStreamId id, int status,
                           HttpHeaders headers) override {
    return WithStream(id, [this, id, status, headers = std::move(headers)](
                              Stream& stream) mutable {
      return SubmitResponse(stream, id, status, std::move(headers),
                            std::nullopt);
    });
  }

  absl::Status Write(HttpStreamId id, std::string data) override {
    const size_t bytes = data.size();
    const size_t bound = options_.http3_max_pending_write_bytes;
    if (UvExecutor::Instance().IsLoopThread() || !connected() ||
        bytes > bound) {
      return WriteNow(id, std::move(data), false);
    }
    if (data.empty()) {
      return absl::OkStatus();
    }
    if (queued_write_count_.fetch_add(1, std::memory_order_relaxed) >= 256) {
      queued_write_count_.fetch_sub(1, std::memory_order_relaxed);
      return WriteNow(id, std::move(data), false);
    }
    size_t queued = queued_write_bytes_.load(std::memory_order_relaxed);
    while (queued <= bound - bytes &&
           !queued_write_bytes_.compare_exchange_weak(
               queued, queued + bytes, std::memory_order_relaxed)) {}
    if (queued > bound - bytes) {
      queued_write_count_.fetch_sub(1, std::memory_order_relaxed);
      return WriteNow(id, std::move(data), false);
    }
    auto self = shared_from_this();
    auto status = UvExecutor::Instance().Post(
        [self, id, bytes, data = std::move(data)]() mutable {
          auto status = self->WriteNow(
              id, std::move(data),
              self->queued_write_count_.load(std::memory_order_relaxed) > 1);
          self->queued_write_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
          self->queued_write_count_.fetch_sub(1, std::memory_order_relaxed);
          if (!status.ok()) {
            self->CloseOnLoop(status);
          }
        },
        this);
    if (!status.ok()) {
      queued_write_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
      queued_write_count_.fetch_sub(1, std::memory_order_relaxed);
    }
    return status;
  }

  absl::Status Finish(HttpStreamId id) override {
    return FinishWithTrailers(id, {});
  }

  absl::Status FinishWithTrailers(HttpStreamId id,
                                  HttpHeaders trailers) override {
    return WithStream(id,
                      [this, id, trailers = std::move(trailers)](
                          Stream& stream) mutable -> absl::Status {
                        if (stream.finished) {
                          return absl::OkStatus();
                        }
                        if (server_ && !stream.headers_sent) {
                          return absl::FailedPreconditionError(
                              "Send response headers before finishing");
                        }
                        NormalizeHttpHeaders(&trailers);
                        ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(trailers));
                        if (!trailers.empty()) {
                          auto fields = Fields(trailers);
                          int rv = nghttp3_conn_submit_trailers(
                              http_, id, fields.data(), fields.size());
                          if (rv != 0) {
                            return H3Error(rv);
                          }
                        }
                        stream.finished = true;
                        nghttp3_conn_resume_stream(http_, id);
                        if (stream.writer != nullptr) {
                          stream.writer->Finish(absl::OkStatus());
                        }
                        return absl::OkStatus();
                      });
  }

  absl::Status SendResponse(HttpStreamId id, int status, HttpHeaders headers,
                            std::string body) override {
    return WithStream(id, [this, id, status, headers = std::move(headers),
                           body = std::move(body)](Stream& stream) mutable {
      return SubmitResponse(stream, id, status, std::move(headers),
                            std::move(body));
    });
  }

  absl::Status AbortResponse(HttpStreamId id, absl::Status status) override {
    return WithStream(id, [this, id, status](Stream& stream) -> absl::Status {
      if (status.ok()) {
        return absl::InvalidArgumentError("Abort status must be non-OK");
      }
      if (server_ && !stream.headers_sent) {
        return SendResponse(id, StatusCodeToHttp(status.code()),
                            {{"content-type", "text/plain; charset=utf-8"}},
                            std::string(status.message()));
      }
      return ResetStream(stream, id, status);
    });
  }

  absl::Status CancelStream(HttpStreamId id, const absl::Status& status) {
    return WithStream(id, [this, id, status](Stream& stream) {
      return ResetStream(stream, id, status);
    });
  }

  absl::StatusOr<std::shared_ptr<Http2ResponseWriter>> SubmitPushPromise(
      HttpStreamId, std::string, std::string, HttpHeaders) override {
    return absl::UnimplementedError("HTTP/3 server push is unavailable");
  }

  absl::StatusOr<bool> ResponseHeadersSent(HttpStreamId id) override {
    return Inspect(id, false);
  }

  absl::StatusOr<bool> ResponseFinished(HttpStreamId id) override {
    return Inspect(id, true);
  }

 private:
  struct Stream {
    HttpRequest request{};
    HttpResponseHead head{};
    HttpHeaders trailers;
    size_t header_bytes = 0;
    std::string pending_input;
    bool headers_received = false;
    bool headers_sent = false;
    bool dispatched = false;
    bool finished = false;
    std::shared_ptr<Http2ResponseStream::State> response;
    std::shared_ptr<Http2RequestBodyStream::State> body;
    std::shared_ptr<Http2ResponseWriter::State> writer;
    stores::internal::SmallFifo<std::string, 1> outgoing;
    size_t submitted = 0;
    size_t acked = 0;
    size_t retained_bytes = 0;

    void Reset() {
      ClearBounded(&request.method);
      ClearBounded(&request.protocol);
      ClearBounded(&request.scheme);
      ClearBounded(&request.authority);
      ClearBounded(&request.path);
      ClearBounded(&request.headers);
      ClearBounded(&request.body);
      request.body_stream.reset();
      head.status = 0;
      ClearBounded(&head.headers);
      ClearBounded(&trailers);
      header_bytes = 0;
      ClearBounded(&pending_input);
      headers_received = false;
      headers_sent = false;
      dispatched = false;
      finished = false;
      response.reset();
      body.reset();
      writer.reset();
      if (outgoing.capacity() > kMaxRetainedStreamHeaders) {
        outgoing.reset();
      } else {
        outgoing.clear();
      }
      submitted = 0;
      acked = 0;
      retained_bytes = 0;
    }
  };

  std::unique_ptr<Stream> AcquireStream() {
    if (!free_streams_.empty()) {
      std::unique_ptr<Stream> stream = std::move(free_streams_.back());
      free_streams_.pop_back();
      return stream;
    }
    return std::make_unique<Stream>();
  }

  void RecycleStream(std::unique_ptr<Stream> stream) {
    if (stream == nullptr || closed_ ||
        free_streams_.size() >= kMaxPooledStreams) {
      return;
    }
    stream->Reset();
    free_streams_.push_back(std::move(stream));
  }

  absl::Status ResetStream(Stream& stream, HttpStreamId id,
                           const absl::Status& status) {
    if (status.ok()) {
      return absl::InvalidArgumentError("Cancellation status must be non-OK");
    }
    FinishReaders(stream, status);
    nghttp3_conn_shutdown_stream_read(http_, id);
    nghttp3_conn_shutdown_stream_write(http_, id);
    int rv =
        ngtcp2_conn_shutdown_stream(quic_, 0, id, NGHTTP3_H3_REQUEST_CANCELLED);
    return rv == 0 ? absl::OkStatus() : QuicError(rv);
  }

  absl::Status WriteNow(HttpStreamId id, std::string data, bool defer_flush) {
    return WithStream(
        id,
        [this, id,
         data = std::move(data)](Stream& stream) mutable -> absl::Status {
          if (stream.finished) {
            return absl::FailedPreconditionError("HTTP/3 write side finished");
          }
          if (server_ && !stream.headers_sent) {
            return absl::FailedPreconditionError(
                "Send response headers before writing");
          }
          const size_t bound = options_.http3_max_pending_write_bytes;
          if (data.size() > bound ||
              stream.retained_bytes > bound - data.size()) {
            return absl::ResourceExhaustedError(
                "HTTP/3 pending write bound exceeded");
          }
          stream.retained_bytes += data.size();
          if (!data.empty()) {
            stream.outgoing.push_back(std::move(data));
          }
          nghttp3_conn_resume_stream(http_, id);
          return absl::OkStatus();
        },
        defer_flush);
  }

  absl::Status SubmitResponse(Stream& stream, HttpStreamId id, int status,
                              HttpHeaders headers,
                              std::optional<std::string> body) {
    if (stream.headers_sent) {
      return absl::FailedPreconditionError("Response headers already sent");
    }
    if (status < 200 || status > 599) {
      return absl::InvalidArgumentError("Invalid final HTTP status");
    }
    if (body && body->size() > options_.http3_max_pending_write_bytes) {
      return absl::ResourceExhaustedError(
          "HTTP/3 pending write bound exceeded");
    }
    NormalizeHttpHeaders(&headers);
    ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
    headers.insert(headers.begin(), {":status", absl::StrCat(status)});
    auto fields = Fields(headers);
    if (body) {
      stream.finished = true;
      stream.retained_bytes = body->size();
      if (!body->empty()) {
        stream.outgoing.push_back(std::move(*body));
      }
    }
    nghttp3_data_reader reader{ReadData};
    int rv = nghttp3_conn_submit_response(
        http_, id, fields.data(), fields.size(),
        stream.finished && stream.outgoing.empty() ? nullptr : &reader);
    if (rv != 0) {
      return H3Error(rv);
    }
    stream.headers_sent = true;
    if (stream.finished && stream.writer != nullptr) {
      stream.writer->Finish(absl::OkStatus());
    }
    return absl::OkStatus();
  }

  ngtcp2_path Path(const sockaddr* remote) {
    ngtcp2_path path{};
    path.local.addr = reinterpret_cast<sockaddr*>(&socket_->local);
    path.local.addrlen = AddressSize(path.local.addr);
    path.remote.addr = const_cast<sockaddr*>(remote);
    path.remote.addrlen = AddressSize(remote);
    return path;
  }

  void Credit(int64_t id, size_t size) {
    ngtcp2_conn_extend_max_stream_offset(quic_, id, size);
    ngtcp2_conn_extend_max_offset(quic_, size);
  }

  void Consume(int64_t id, size_t size) {
    if (UvExecutor::Instance().IsLoopThread()) {
      ngtcp2_conn_extend_max_stream_offset(quic_, id, size);
      ScheduleFlush();
      return;
    }
    auto self = shared_from_this();
    UvExecutor::Instance()
        .Post(
            [self, id, size] {
              if (!self->closed_) {
                ngtcp2_conn_extend_max_stream_offset(self->quic_, id, size);
                auto status = self->Flush();
                if (!status.ok()) {
                  self->CloseOnLoop(status);
                }
              }
            },
            this)
        .IgnoreError();
  }

  template <class State>
  void Attach(const std::shared_ptr<State>& state, int64_t id) {
    std::weak_ptr<Http3Connection> weak = shared_from_this();
    thread::MutexLock lock(&state->mu);
    state->stream_id = id;
    state->cancel = [weak, id](const absl::Status& status) {
      if (auto self = weak.lock()) {
        return self->CancelStream(id, status);
      }
      return absl::OkStatus();
    };
    const size_t window = server_ ? options_.max_buffered_request_bytes
                                  : options_.max_buffered_response_bytes;
    const size_t threshold = std::clamp<size_t>(window / 4, 1, 65536);
    state->consume = [weak, weak_state = std::weak_ptr<State>(state), id,
                      threshold](size_t size) {
      auto state = weak_state.lock();
      if (state == nullptr) {
        return;
      }
      const size_t queued =
          state->pending_credit.fetch_add(size, std::memory_order_relaxed);
      if (queued + size < threshold) {
        return;
      }
      const size_t consumed =
          state->pending_credit.exchange(0, std::memory_order_relaxed);
      if (consumed != 0) {
        if (auto self = weak.lock()) {
          self->Consume(id, consumed);
        }
      }
    };
  }

  static absl::InlinedVector<nghttp3_nv, 16> Fields(
      const HttpHeaders& headers) {
    absl::InlinedVector<nghttp3_nv, 16> fields;
    fields.reserve(headers.size());
    for (const auto& [name, value] : headers) {
      fields.push_back(
          {reinterpret_cast<uint8_t*>(const_cast<char*>(name.data())),
           reinterpret_cast<uint8_t*>(const_cast<char*>(value.data())),
           name.size(), value.size(), NGHTTP3_NV_FLAG_NONE});
    }
    return fields;
  }

  static nghttp3_ssize ReadData(nghttp3_conn*, int64_t id, nghttp3_vec* vec,
                                size_t, uint32_t* flags, void* user, void*) {
    auto* self = static_cast<Http3Connection*>(user);
    auto it = self->streams_.find(id);
    if (it == self->streams_.end()) {
      return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    auto& stream = *it->second;
    if (stream.submitted < stream.outgoing.size()) {
      auto& data = stream.outgoing[stream.submitted++];
      if (!stream.finished) {
        // Streaming writes may later grow `outgoing` and move `std::string`
        // entries; detach SSO buffers so the raw pointer held by nghttp3 stays
        // valid until `acked_stream_data`.
        const char* ptr = data.data();
        if (ptr >= reinterpret_cast<const char*>(&data) &&
            ptr < reinterpret_cast<const char*>(&data + 1)) {
          data.reserve(sizeof(std::string) * 2);
        }
      }
      vec[0] = {reinterpret_cast<uint8_t*>(data.data()), data.size()};
      if (stream.finished && stream.submitted == stream.outgoing.size()) {
        *flags |= NGHTTP3_DATA_FLAG_EOF;
      }
      return 1;
    }
    if (stream.finished) {
      *flags |= NGHTTP3_DATA_FLAG_EOF;
      return 0;
    }
    return NGHTTP3_ERR_WOULDBLOCK;
  }

  absl::Status InitializeHttp() {
    const unsigned char* negotiated = nullptr;
    unsigned int negotiated_size = 0;
    SSL_get0_alpn_selected(ssl_, &negotiated, &negotiated_size);
    if (negotiated_size != 2 || std::memcmp(negotiated, "h3", 2) != 0) {
      return absl::FailedPreconditionError("QUIC peer did not negotiate h3");
    }
    nghttp3_callbacks callbacks{};
    callbacks.rand = [](uint8_t* out, size_t size) {
      CHECK_EQ(RAND_bytes(out, static_cast<int>(size)), 1);
    };
    callbacks.begin_headers = [](nghttp3_conn*, int64_t id, void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      if (self->streams_.find(id) == self->streams_.end()) {
        if (!self->server_ || self->streams_.size() >= kMaxStreams) {
          return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        self->streams_[id] = self->AcquireStream();
      }
      return 0;
    };
    callbacks.recv_header = Header;
    callbacks.recv_trailer = Header;
    callbacks.end_headers = [](nghttp3_conn*, int64_t id, int, void* user,
                               void*) {
      auto* self = static_cast<Http3Connection*>(user);
      auto& stream = *self->streams_.at(id);
      stream.headers_received = true;
      if (self->server_) {
        const auto& request = stream.request;
        if (request.method == "CONNECT" ||
            (self->options_.stream_request_body &&
             self->options_.stream_request_body(request.method, request.path,
                                                request.headers))) {
          stream.body = std::make_shared<Http2RequestBodyStream::State>(
              self->options_.max_buffered_request_bytes);
          self->Attach(stream.body, id);
          stream.request.body_stream = stream.body;
          self->Dispatch(id);
        }
      } else if (stream.head.status >= 200) {
        stream.response->SetHeaders(std::move(stream.head));
      } else {
        stream.headers_received = false;
        stream.head = {};
      }
      return 0;
    };
    callbacks.recv_data = [](nghttp3_conn*, int64_t id, const uint8_t* data,
                             size_t size, void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      auto& stream = *self->streams_.at(id);
      absl::Status status;
      if (stream.response != nullptr || stream.body != nullptr) {
        ngtcp2_conn_extend_max_offset(self->quic_, size);
      }
      if (stream.response != nullptr || stream.body != nullptr) {
        if (size <= 256 && stream.pending_input.empty()) {
          status = stream.response != nullptr
                       ? stream.response->Push(std::string(
                             reinterpret_cast<const char*>(data), size))
                       : stream.body->Push(std::string(
                             reinterpret_cast<const char*>(data), size));
          return status.ok() ? 0 : NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        if (stream.pending_input.empty()) {
          const size_t bound = self->server_
                                   ? self->options_.max_buffered_request_bytes
                                   : self->options_.max_buffered_response_bytes;
          stream.pending_input.reserve(std::min<size_t>(65536, bound));
        }
        stream.pending_input.append(reinterpret_cast<const char*>(data), size);
        if (stream.pending_input.size() >= 65536) {
          status = FlushInput(stream);
        }
      } else {
        if (stream.request.body.size() > self->options_.max_request_body_size ||
            size > self->options_.max_request_body_size -
                       stream.request.body.size()) {
          return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        stream.request.body.append(reinterpret_cast<const char*>(data), size);
        self->Credit(id, size);
      }
      return status.ok() ? 0 : NGHTTP3_ERR_CALLBACK_FAILURE;
    };
    callbacks.end_stream = [](nghttp3_conn*, int64_t id, void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      auto& stream = *self->streams_.at(id);
      FlushInput(stream).IgnoreError();
      if (stream.body != nullptr) {
        stream.body->Finish(absl::OkStatus());
      }
      if (stream.response != nullptr) {
        stream.response->SetTrailers(std::move(stream.trailers));
        stream.response->Finish(absl::OkStatus());
      }
      if (self->server_ && !stream.dispatched) {
        self->Dispatch(id);
      }
      return 0;
    };
    callbacks.deferred_consume = [](nghttp3_conn*, int64_t id, size_t size,
                                    void* user, void*) {
      static_cast<Http3Connection*>(user)->Credit(id, size);
      return 0;
    };
    callbacks.acked_stream_data = [](nghttp3_conn*, int64_t id, uint64_t size,
                                     void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      auto it = self->streams_.find(id);
      if (it == self->streams_.end()) {
        return 0;
      }
      auto& stream = *it->second;
      stream.acked += size;
      while (!stream.outgoing.empty() && stream.submitted > 0 &&
             stream.acked >= stream.outgoing.front().size()) {
        stream.acked -= stream.outgoing.front().size();
        stream.retained_bytes -= stream.outgoing.front().size();
        stream.outgoing.pop_front();
        --stream.submitted;
      }
      return 0;
    };
    callbacks.stop_sending = [](nghttp3_conn*, int64_t id, uint64_t code,
                                void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      return ngtcp2_conn_shutdown_stream_read(self->quic_, 0, id, code) == 0
                 ? 0
                 : NGHTTP3_ERR_CALLBACK_FAILURE;
    };
    callbacks.reset_stream = [](nghttp3_conn*, int64_t id, uint64_t code,
                                void* user, void*) {
      auto* self = static_cast<Http3Connection*>(user);
      return ngtcp2_conn_shutdown_stream_write(self->quic_, 0, id, code) == 0
                 ? 0
                 : NGHTTP3_ERR_CALLBACK_FAILURE;
    };
    callbacks.recv_settings = [](nghttp3_conn*,
                                 const nghttp3_settings* settings, void* user) {
      auto* self = static_cast<Http3Connection*>(user);
      self->extended_connect_ = settings->enable_connect_protocol;
      if (self->options_.require_extended_connect && !self->extended_connect_) {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
      }
      self->connected_.store(true);
      ResolveTask(&self->ready_, absl::OkStatus()).IgnoreError();
      return 0;
    };
    nghttp3_settings settings;
    nghttp3_settings_default(&settings);
    settings.max_field_section_size = kMaxHeaderBytes;
    settings.enable_connect_protocol = server_;
    int rv = server_ ? nghttp3_conn_server_new(&http_, &callbacks, &settings,
                                               nullptr, this)
                     : nghttp3_conn_client_new(&http_, &callbacks, &settings,
                                               nullptr, this);
    if (rv != 0) {
      return H3Error(rv);
    }
    int64_t control, encoder, decoder;
    if ((rv = ngtcp2_conn_open_uni_stream(quic_, &control, nullptr)) != 0 ||
        (rv = ngtcp2_conn_open_uni_stream(quic_, &encoder, nullptr)) != 0 ||
        (rv = ngtcp2_conn_open_uni_stream(quic_, &decoder, nullptr)) != 0) {
      return QuicError(rv);
    }
    if ((rv = nghttp3_conn_bind_control_stream(http_, control)) != 0 ||
        (rv = nghttp3_conn_bind_qpack_streams(http_, encoder, decoder)) != 0) {
      return H3Error(rv);
    }
    return absl::OkStatus();
  }

  static int Header(nghttp3_conn*, int64_t id, int32_t, nghttp3_rcbuf* name,
                    nghttp3_rcbuf* value, uint8_t, void* user, void*) {
    auto* self = static_cast<Http3Connection*>(user);
    auto& stream = *self->streams_.at(id);
    auto n = nghttp3_rcbuf_get_buf(name), v = nghttp3_rcbuf_get_buf(value);
    stream.header_bytes += n.len + v.len;
    if (stream.header_bytes > kMaxHeaderBytes) {
      return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    std::string key(reinterpret_cast<char*>(n.base), n.len);
    std::string val(reinterpret_cast<char*>(v.base), v.len);
    if (key == ":method") {
      stream.request.method = std::move(val);
    } else if (key == ":protocol") {
      stream.request.protocol = std::move(val);
    } else if (key == ":scheme") {
      stream.request.scheme = std::move(val);
    } else if (key == ":authority") {
      stream.request.authority = std::move(val);
    } else if (key == ":path") {
      stream.request.path = std::move(val);
    } else if (key == ":status") {
      if (!absl::SimpleAtoi(val, &stream.head.status)) {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
      }
    } else if (stream.headers_received) {
      stream.trailers.emplace_back(std::move(key), std::move(val));
    } else if (self->server_) {
      stream.request.headers.emplace_back(std::move(key), std::move(val));
    } else {
      stream.head.headers.emplace_back(std::move(key), std::move(val));
    }
    return 0;
  }

  void Dispatch(int64_t id) {
    auto& stream = *streams_.at(id);
    stream.dispatched = true;
    stream.writer =
        std::make_shared<Http2ResponseWriter::State>(shared_from_this(), id);
    std::shared_ptr<Http2ResponseWriter> writer = stream.writer;
    auto self = shared_from_this();
    a11::Schedule(
        [self, writer, request = std::move(stream.request)]() mutable {
          auto status = self->handler_(std::move(request), writer)
                            .Await(self->options_.deadline)
                            .status();
          if (!status.ok()) {
            writer->Abort(status).IgnoreError();
          } else if (!writer->headers_sent() && !writer->response_deferred()) {
            writer->SendResponse(204).IgnoreError();
          }
        });
  }

  absl::StatusOr<std::shared_ptr<Http2ResponseStream>> Open(
      std::string method, const std::string& protocol, std::string scheme,
      std::string authority, std::string path, HttpHeaders headers,
      std::string body, bool finished) {
    if (closed_ || !connected_) {
      return absl::UnavailableError("HTTP/3 connection is closed");
    }
    if (server_) {
      return absl::FailedPreconditionError("Server cannot issue requests");
    }
    if (!protocol.empty() && !extended_connect_) {
      return absl::FailedPreconditionError(
          "HTTP/3 peer does not support extended CONNECT");
    }
    NormalizeHttpHeaders(&headers);
    ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
    if (method.empty() || path.empty() || path.front() != '/') {
      return absl::InvalidArgumentError("Invalid HTTP request method or path");
    }
    headers.insert(headers.begin(), {{":method", method},
                                     {":scheme", scheme},
                                     {":authority", authority},
                                     {":path", path}});
    if (!protocol.empty()) {
      headers.emplace_back(":protocol", protocol);
    }
    int64_t id;
    int rv = ngtcp2_conn_open_bidi_stream(quic_, &id, nullptr);
    if (rv != 0) {
      return QuicError(rv);
    }
    auto stream = AcquireStream();
    stream->finished = finished;
    stream->retained_bytes = body.size();
    if (!body.empty()) {
      stream->outgoing.push_back(std::move(body));
    }
    stream->response = std::make_shared<Http2ResponseStream::State>(
        options_.max_buffered_response_bytes);
    Attach(stream->response, id);
    std::shared_ptr<Http2ResponseStream> response = stream->response;
    streams_[id] = std::move(stream);
    nghttp3_data_reader reader{ReadData};
    auto fields = Fields(headers);
    rv = nghttp3_conn_submit_request(
        http_, id, fields.data(), fields.size(),
        finished && streams_.at(id)->outgoing.empty() ? nullptr : &reader,
        nullptr);
    if (rv != 0) {
      return H3Error(rv);
    }
    ABSL_RETURN_IF_ERROR(Flush());
    return response;
  }

  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> OpenDuplex(
      std::string method, std::string protocol, std::string scheme,
      std::string authority, std::string path, HttpHeaders headers) {
    auto self = shared_from_this();
    return RunOnUv<std::shared_ptr<Http2DuplexStream>>(
        [self, method = std::move(method), protocol = std::move(protocol),
         scheme = std::move(scheme), authority = std::move(authority),
         path = std::move(path), headers = std::move(headers)]() mutable
            -> absl::StatusOr<std::shared_ptr<Http2DuplexStream>> {
          ABSL_ASSIGN_OR_RETURN(
              auto response,
              self->Open(std::move(method), protocol, std::move(scheme),
                         std::move(authority), std::move(path),
                         std::move(headers), {}, false));
          return std::shared_ptr<Http2DuplexStream>(
              new Http2DuplexStream(self, std::move(response)));
        });
  }

  template <class F>
  absl::Status WithStream(int64_t id, F work, bool defer_flush = false) {
    auto self = shared_from_this();
    return RunStatusOnUv(
        [self, id, defer_flush,
         work = std::move(work)]() mutable -> absl::Status {
          if (self->closed_) {
            return absl::UnavailableError("HTTP/3 connection is closed");
          }
          auto it = self->streams_.find(id);
          if (it == self->streams_.end()) {
            return absl::NotFoundError("HTTP/3 stream closed");
          }
          ABSL_RETURN_IF_ERROR(work(*it->second));
          if (defer_flush) {
            self->ScheduleFlush();
            return absl::OkStatus();
          }
          return self->Flush();
        },
        this);
  }

  absl::StatusOr<bool> Inspect(int64_t id, bool finished) {
    auto self = shared_from_this();
    return RunOnUv<bool>(
        [self, id, finished]() -> absl::StatusOr<bool> {
          auto it = self->streams_.find(id);
          if (it == self->streams_.end()) {
            return true;
          }
          return finished ? it->second->finished : it->second->headers_sent;
        },
        this);
  }

 public:
  absl::Status Flush() {
    if (closed_) {
      return absl::OkStatus();
    }
    if (processing_packets_ || socket_->building_packets) {
      ScheduleFlush();
      return absl::OkStatus();
    }
    processing_packets_ = true;
    socket_->building_packets = true;
    const absl::Cleanup batch_done = [this] {
      processing_packets_ = false;
      socket_->building_packets = false;
    };
    socket_->packet_arena.Reset();
    size_t packet_count = 0;
    uint8_t* packet = nullptr;
    std::array<uint8_t*, kPacketBatch> buffers{};
    std::array<size_t, kPacketBatch> sizes{};
    std::array<sockaddr_storage, kPacketBatch> peers{};
    for (size_t count = 0; count < kPacketBatch; ++count) {
      if (packet == nullptr) {
        ABSL_ASSIGN_OR_RETURN(
            auto storage,
            socket_->packet_arena.AllocateArray<uint8_t>(socket_->max_payload));
        packet = storage.data();
      }
      int64_t id = -1;
      int fin = 0;
      std::array<nghttp3_vec, 16> vectors{};
      nghttp3_ssize nvec =
          http_ == nullptr
              ? 0
              : nghttp3_conn_writev_stream(http_, &id, &fin, vectors.data(),
                                           vectors.size());
      if (nvec < 0) {
        return H3Error(static_cast<int>(nvec));
      }
      std::array<ngtcp2_vec, 16> quic_vectors{};
      for (nghttp3_ssize i = 0; i < nvec; ++i) {
        quic_vectors[static_cast<size_t>(i)] = {
            vectors[static_cast<size_t>(i)].base,
            vectors[static_cast<size_t>(i)].len};
      }
      ngtcp2_ssize written = -1;
      ngtcp2_path_storage path;
      ngtcp2_path_storage_zero(&path);
      ngtcp2_pkt_info info{};
      auto n = ngtcp2_conn_writev_stream(
          quic_, &path.path, &info, packet, socket_->max_payload, &written,
          fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : NGTCP2_WRITE_STREAM_FLAG_NONE,
          id, quic_vectors.data(), static_cast<size_t>(nvec), Timestamp());
      if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
        nghttp3_conn_block_stream(http_, id);
        continue;
      }
      if (n == NGTCP2_ERR_STREAM_SHUT_WR) {
        nghttp3_conn_shutdown_stream_write(http_, id);
        continue;
      }
      if (n < 0) {
        return QuicError(static_cast<int>(n));
      }
      if (written >= 0 && http_ != nullptr) {
        int rv = nghttp3_conn_add_write_offset(http_, id,
                                               static_cast<uint64_t>(written));
        if (rv != 0) {
          return H3Error(rv);
        }
      }
      if (n == 0) {
        break;
      }
      buffers[packet_count] = packet;
      packet = nullptr;
      sizes[packet_count] = static_cast<size_t>(n);
      std::memcpy(&peers[packet_count], path.path.remote.addr,
                  path.path.remote.addrlen);
      ++packet_count;
    }
    if (packet_count != 0) {
      ABSL_RETURN_IF_ERROR(
          socket_->SendBatch(packet_count, buffers, sizes, peers));
      ngtcp2_conn_update_pkt_tx_time(quic_, Timestamp());
    }
    ArmTimer();
    return absl::OkStatus();
  }

 private:
  void ArmTimer() {
    if (closed_ || timer_ == nullptr) {
      return;
    }
    uint64_t now = Timestamp(), expiry = ngtcp2_conn_get_expiry(quic_);
    uint64_t delay = expiry > now ? (expiry - now + 999999) / 1000000 : 1;
    if (options_.deadline != absl::InfiniteFuture()) {
      delay = std::min(
          delay,
          static_cast<uint64_t>(std::max<int64_t>(
              1, absl::ToInt64Milliseconds(options_.deadline - absl::Now()))));
    }
    timer_->start(uvw::timer_handle::time{delay}, uvw::timer_handle::time{0});
  }

  void OnTimer() {
    if (closed_) {
      return;
    }
    if (absl::Now() >= options_.deadline) {
      CloseOnLoop(
          absl::DeadlineExceededError("HTTP/3 connection deadline exceeded"));
      return;
    }
    int rv = ngtcp2_conn_handle_expiry(quic_, Timestamp());
    if (rv != 0) {
      CloseOnLoop(QuicError(rv));
      return;
    }
    auto status = Flush();
    if (!status.ok()) {
      CloseOnLoop(status);
    }
  }

  static absl::Status FlushInput(Stream& stream) {
    if (stream.pending_input.empty()) {
      return absl::OkStatus();
    }
    std::string body = std::move(stream.pending_input);
    stream.pending_input.clear();
    return stream.response != nullptr ? stream.response->Push(std::move(body))
                                      : stream.body->Push(std::move(body));
  }

  void ScheduleFlush() {
    if (closed_ || flush_scheduled_) {
      return;
    }
    flush_scheduled_ = true;
    std::weak_ptr<Http3Connection> weak = shared_from_this();
    socket_->Defer([weak] {
      auto self = weak.lock();
      if (self == nullptr || self->closed_) {
        return;
      }
      self->flush_scheduled_ = false;
      for (auto& [id, stream] : self->streams_) {
        FlushInput(*stream).IgnoreError();
      }
      auto status = self->Flush();
      if (!status.ok()) {
        self->CloseOnLoop(status);
      }
    });
  }

  static void FinishReaders(Stream& stream, const absl::Status& status) {
    FlushInput(stream).IgnoreError();
    if (stream.response != nullptr) {
      stream.response->Finish(status);
    }
    if (stream.body != nullptr) {
      stream.body->Finish(status);
    }
    if (stream.writer != nullptr) {
      stream.writer->Finish(status);
    }
  }

  void CloseOnLoop(const absl::Status& status) {
    if (closed_) {
      return;
    }
    closed_ = true;
    connected_.store(false);
    if (quic_ != nullptr) {
      ngtcp2_ccerr error;
      ngtcp2_ccerr_default(&error);
      ngtcp2_ccerr_set_application_error(&error, NGHTTP3_H3_NO_ERROR, nullptr,
                                         0);
      std::array<uint8_t, 1350> packet{};
      ngtcp2_path_storage path;
      ngtcp2_path_storage_zero(&path);
      ngtcp2_pkt_info info{};
      auto n = ngtcp2_conn_write_connection_close(quic_, &path.path, &info,
                                                  packet.data(), packet.size(),
                                                  &error, Timestamp());
      if (n > 0) {
        socket_
            ->Send(packet.data(), static_cast<size_t>(n), path.path.remote.addr)
            .IgnoreError();
      }
    }
    if (timer_ != nullptr && !timer_->closing()) {
      timer_->stop();
      timer_->close();
    }
    ready_
        .SetStatus(status.ok()
                       ? absl::CancelledError("HTTP/3 connection closed")
                       : status)
        .IgnoreError();
    for (auto& [id, stream] : streams_) {
      FinishReaders(*stream, status);
    }
    streams_.clear();
    free_streams_.clear();
    if (!server_) {
      socket_->Close();
    }
    if (on_closed) {
      on_closed(this);
    }
  }

  std::shared_ptr<DatagramSocket> socket_;
  bool server_;
  Http2Options options_;
  Http2RequestHandler handler_;
  Promise<Unit> ready_;
  std::atomic<bool> connected_{false};
  std::atomic<size_t> queued_write_bytes_{0};
  std::atomic<size_t> queued_write_count_{0};
  bool closed_ = false;
  bool flush_scheduled_ = false;
  bool processing_packets_ = false;
  bool extended_connect_ = false;
  sockaddr_storage peer_{};
  ngtcp2_conn* quic_ = nullptr;
  nghttp3_conn* http_ = nullptr;
  internal::SslContext context_;
  SSL* ssl_ = nullptr;
  ngtcp2_crypto_ossl_ctx* crypto_ = nullptr;
  ngtcp2_crypto_conn_ref crypto_ref_{};
  std::shared_ptr<uvw::timer_handle> timer_;
  absl::flat_hash_map<int64_t, std::unique_ptr<Stream>> streams_;
  std::vector<std::unique_ptr<Stream>> free_streams_;
};

namespace internal {
namespace {
class QuicServer final : public Http3Server,
                         public std::enable_shared_from_this<QuicServer> {
 public:
  std::shared_ptr<DatagramSocket> socket;
  Http2Options options;
  Http2RequestHandler handler;
  SslContext context;
  absl::flat_hash_map<std::string, std::shared_ptr<Http3Connection>>
      connections;

  std::uint16_t port() const override {
    auto* address = reinterpret_cast<const sockaddr*>(&socket->local);
    return ntohs(address->sa_family == AF_INET6
                     ? reinterpret_cast<const sockaddr_in6*>(address)->sin6_port
                     : reinterpret_cast<const sockaddr_in*>(address)->sin_port);
  }

  void Stop() override {
    auto retained = std::move(connections);
    for (auto& [key, connection] : retained) {
      connection->Close(absl::CancelledError("HTTP/3 server stopped"))
          .IgnoreError();
    }
    socket->Close();
  }

  absl::Status ReloadTls(std::string cert_file, std::string key_file) override {
    if (cert_file.empty() || key_file.empty()) {
      return absl::InvalidArgumentError(
          "QUIC TLS reload requires both certificate and private key files");
    }
    Http2TlsOptions updated_tls = options.tls;
    updated_tls.enabled = true;
    updated_tls.certificate_pem_file = std::move(cert_file);
    updated_tls.key_pem_file = std::move(key_file);
    ABSL_ASSIGN_OR_RETURN(SslContext new_context,
                          CreateQuicTlsContext(updated_tls, /*server=*/true));
    SslContext previous_context;
    std::shared_ptr<QuicServer> self = shared_from_this();
    absl::Status swap_status = RunStatusOnUv(
        [self = std::move(self), new_context = std::move(new_context),
         &previous_context]() mutable -> absl::Status {
          if (self->socket == nullptr || self->socket->closing) {
            return absl::FailedPreconditionError("HTTP/3 server is stopped");
          }
          previous_context = std::move(self->context);
          self->context = std::move(new_context);
          return absl::OkStatus();
        },
        this);
    return swap_status;
  }

  void Receive(const uint8_t* data, size_t size, const sockaddr* peer) {
    ngtcp2_version_cid packet{};
    if (ngtcp2_pkt_decode_version_cid(&packet, data, size, kCidLength) != 0) {
      return;
    }
    auto it = connections.find(CidKey(packet.dcid, packet.dcidlen));
    std::shared_ptr<Http3Connection> connection;
    if (it != connections.end()) {
      connection = it->second;
    } else {
      if (connections.size() >= kMaxConnections * 4) {
        return;
      }
      ngtcp2_pkt_hd initial{};
      if (ngtcp2_accept(&initial, data, size) != 0) {
        return;
      }
      connection = std::make_shared<Http3Connection>(socket, true, options,
                                                     handler, context);
      std::weak_ptr<QuicServer> weak = shared_from_this();
      connection->register_cid = [weak](const ngtcp2_cid& cid,
                                        auto connection) {
        if (auto self = weak.lock()) {
          self->connections[CidKey(cid.data, cid.datalen)] =
              std::move(connection);
        }
      };
      connection->retire_cid = [weak](const ngtcp2_cid& cid) {
        if (auto self = weak.lock()) {
          self->connections.erase(CidKey(cid.data, cid.datalen));
        }
      };
      connection->on_closed = [weak](Http3Connection* connection) {
        if (auto self = weak.lock()) {
          absl::erase_if(self->connections, [connection](const auto& entry) {
            return entry.second.get() == connection;
          });
        }
      };
      auto status = connection->Initialize(peer, &initial, {});
      if (!status.ok()) {
        connection->Close(status).IgnoreError();
        return;
      }
    }
    connection->Receive(data, size, peer);
  }
};
}  // namespace

absl::StatusOr<std::shared_ptr<Http3Server>> ListenHttp3(
    const std::string& address, std::uint16_t port, Http2RequestHandler handler,
    Http2Options options) {
  sockaddr_storage bind{};
  int rv =
      uv_ip4_addr(address.c_str(), port, reinterpret_cast<sockaddr_in*>(&bind));
  if (rv != 0) {
    rv = uv_ip6_addr(address.c_str(), port,
                     reinterpret_cast<sockaddr_in6*>(&bind));
  }
  if (rv != 0) {
    return UvError(rv, "QUIC bind address");
  }
  auto server = std::make_shared<QuicServer>();
  server->options = std::move(options);
  server->handler = std::move(handler);
  ABSL_ASSIGN_OR_RETURN(server->context,
                        CreateQuicTlsContext(server->options.tls, true));
  ABSL_ASSIGN_OR_RETURN(
      server->socket, DatagramSocket::Bind(reinterpret_cast<sockaddr*>(&bind)));
  std::weak_ptr<QuicServer> weak = server;
  server->socket->receive = [weak](const uint8_t* data, size_t size,
                                   const sockaddr* peer) {
    if (auto self = weak.lock()) {
      self->Receive(data, size, peer);
    }
  };
  return server;
}

Future<std::shared_ptr<HttpSession>> ConnectHttp3(std::string host,
                                                  std::uint16_t port,
                                                  Http2Options options) {
  return a11::Submit<std::shared_ptr<HttpSession>>(
      [host = std::move(host), port, options = std::move(options)]()
          -> absl::StatusOr<std::shared_ptr<HttpSession>> {
        // DNS runs on A11's blocking executor through the existing libuv resolver.
        SharedPromise<sockaddr_storage> resolved;
        auto resolving = RunStatusOnUv([resolved, host, port] {
          auto resolver =
              UvExecutor::Instance().loop()->resource<uvw::get_addr_info_req>();
          resolver->on<uvw::addr_info_event>([resolved](const auto& event,
                                                        auto&) {
            sockaddr_storage address{};
            if (event.data == nullptr) {
              resolved.SetStatus(absl::UnavailableError("No QUIC address"))
                  .IgnoreError();
              return;
            }
            std::memcpy(&address, event.data->ai_addr, event.data->ai_addrlen);
            resolved.SetValue(address).IgnoreError();
          });
          resolver->on<uvw::error_event>([resolved](const auto& event, auto&) {
            resolved.SetStatus(UvError(event.code(), "QUIC DNS")).IgnoreError();
          });
          addrinfo hints{};
          hints.ai_family = AF_UNSPEC;
          hints.ai_socktype = SOCK_DGRAM;
          int rv = resolver->addr_info(host, absl::StrCat(port), &hints);
          return rv == 0 ? absl::OkStatus() : UvError(rv, "QUIC DNS start");
        });
        ABSL_RETURN_IF_ERROR(resolving);
        ABSL_ASSIGN_OR_RETURN(
            auto peer, resolved.future().Await(std::min(
                           options.deadline,
                           absl::Now() + options.http3_connect_timeout)));
        ABSL_ASSIGN_OR_RETURN(
            auto connection,
            RunOnUv<std::shared_ptr<Http3Connection>>(
                [peer, host, options]()
                    -> absl::StatusOr<std::shared_ptr<Http3Connection>> {
                  sockaddr_storage bind{};
                  auto* remote = reinterpret_cast<const sockaddr*>(&peer);
                  if (remote->sa_family == AF_INET6) {
                    uv_ip6_addr("::", 0,
                                reinterpret_cast<sockaddr_in6*>(&bind));
                  } else {
                    uv_ip4_addr("0.0.0.0", 0,
                                reinterpret_cast<sockaddr_in*>(&bind));
                  }
                  ABSL_ASSIGN_OR_RETURN(
                      auto socket,
                      DatagramSocket::Bind(reinterpret_cast<sockaddr*>(&bind)));
                  auto connection = std::make_shared<Http3Connection>(
                      socket, false, options, Http2RequestHandler{});
                  auto status = connection->Initialize(remote, nullptr, host);
                  if (!status.ok()) {
                    connection->Close(status).IgnoreError();
                    return status;
                  }
                  socket->receive = [connection](const uint8_t* data,
                                                 size_t size,
                                                 const sockaddr* peer) {
                    connection->Receive(data, size, peer);
                  };
                  status = connection->Flush();
                  if (!status.ok()) {
                    connection->Close(status).IgnoreError();
                    return status;
                  }
                  return connection;
                }));
        auto status =
            connection->Ready()
                .Await(std::min(options.deadline,
                                absl::Now() + options.http3_connect_timeout))
                .status();
        if (!status.ok()) {
          connection->Close(status).IgnoreError();
          return status;
        }
        return connection;
      });
}
}  // namespace internal
}  // namespace a11::net
