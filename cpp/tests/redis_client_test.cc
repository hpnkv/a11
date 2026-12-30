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

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "redis/redis.h"
#include "tests/redis_test_environment.h"

// Custom domain type in a separate namespace to verify ADL codec discovery.
namespace a11_redis_custom_codec_test {

struct GeoPoint {
  std::int32_t x = 0;
  std::int32_t y = 0;
  std::string label;

  friend bool operator==(const GeoPoint&, const GeoPoint&) = default;
};

absl::StatusOr<std::string> A11RedisEncode(const GeoPoint& p) {
  return absl::StrCat(p.x, ",", p.y, ":", p.label);
}

absl::StatusOr<GeoPoint> A11RedisDecode(a11::redis::TypeTag<GeoPoint>,
                                        const a11::redis::Reply& reply) {
  auto sv = reply.AsStringView();
  if (!sv.ok()) return sv.status();
  const size_t colon = sv->find(':');
  if (colon == std::string_view::npos) {
    return absl::DataLossError("GeoPoint missing ':'");
  }
  const std::string_view coords = sv->substr(0, colon);
  const size_t comma = coords.find(',');
  if (comma == std::string_view::npos) {
    return absl::DataLossError("GeoPoint missing ','");
  }
  std::int32_t x = 0;
  std::int32_t y = 0;
  if (!absl::SimpleAtoi(coords.substr(0, comma), &x) ||
      !absl::SimpleAtoi(coords.substr(comma + 1), &y)) {
    return absl::DataLossError("GeoPoint invalid coordinates");
  }
  return GeoPoint{
      .x = x,
      .y = y,
      .label = std::string(sv->substr(colon + 1)),
  };
}

}  // namespace a11_redis_custom_codec_test

namespace a11::redis {
namespace {

std::string UniquePrefix() {
  static std::atomic<std::uint64_t> counter{1};
  return absl::StrCat("a11:test:", static_cast<std::int64_t>(::getpid()), ":",
                      counter.fetch_add(1, std::memory_order_relaxed));
}

absl::StatusOr<ClientOptions> LiveRedisOptions(
    std::string client_name = "a11-redis-client-test",
    absl::Duration command_timeout = absl::Seconds(3)) {
  ClientOptions opts;
  const char* configured = std::getenv("A11_TEST_REDIS_URL");
  if (configured != nullptr && configured[0] != '\0') {
    auto parsed = ClientOptions::FromUrl(configured);
    if (!parsed.ok()) return parsed.status();
    opts = std::move(*parsed);
  }
  opts.client_name = std::move(client_name);
  opts.connect_timeout = absl::Seconds(2);
  opts.command_timeout = command_timeout;
  return opts;
}

absl::StatusOr<std::shared_ptr<Client>> ConnectForTest(
    absl::Duration command_timeout = absl::Seconds(3)) {
  return a11::testing::ConnectRedisForTest("a11-redis-client-test",
                                           command_timeout);
}

class KeyCleanup {
 public:
  explicit KeyCleanup(std::shared_ptr<Client> client)
      : client_(std::move(client)) {}

  void Track(std::string key) { keys_.push_back(std::move(key)); }
  void Track(const Key& key) { keys_.push_back(key.str()); }

  ~KeyCleanup() {
    if (client_ == nullptr || keys_.empty()) return;
    for (const std::string& k : keys_) {
      (void)client_->Del(Key(k), absl::Now() + absl::Seconds(2)).Await();
    }
  }

 private:
  std::shared_ptr<Client> client_;
  std::vector<std::string> keys_;
};

// ---- Socket Utilities ----

void ConfigureSocketNoSigpipe(int fd) {
#ifdef SO_NOSIGPIPE
  int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
  (void)fd;
#endif
}

bool SendAll(int fd, std::string_view data) {
  size_t sent = 0;
  while (sent < data.size()) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    const ssize_t n =
        ::send(fd, data.data() + sent, data.size() - sent, flags);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      struct pollfd pfd {};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      (void)::poll(&pfd, 1, 50);
      continue;
    }
    return false;
  }
  return true;
}

int BindLoopbackListener(int* out_port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) !=
      0) {
    ::close(fd);
    return -1;
  }
  if (::listen(fd, 64) != 0) {
    ::close(fd);
    return -1;
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) {
    ::close(fd);
    return -1;
  }
  *out_port = static_cast<int>(ntohs(addr.sin_port));
  return fd;
}

// Parse one binary-safe RESP2 multibulk command from `buf`.
std::optional<std::vector<std::string>> TryParseRespCommand(std::string* buf) {
  if (buf->empty()) return std::nullopt;
  if ((*buf)[0] != '*') {
    const size_t crlf = buf->find("\r\n");
    if (crlf == std::string::npos) return std::nullopt;
    std::string line = buf->substr(0, crlf);
    buf->erase(0, crlf + 2);
    std::vector<std::string> parts;
    for (std::string_view tok : absl::StrSplit(line, ' ', absl::SkipEmpty())) {
      parts.emplace_back(tok);
    }
    return parts;
  }
  const size_t first_crlf = buf->find("\r\n");
  if (first_crlf == std::string::npos) return std::nullopt;
  std::int64_t argc = 0;
  if (!absl::SimpleAtoi(std::string_view(*buf).substr(1, first_crlf - 1),
                        &argc) ||
      argc < 0) {
    return std::nullopt;
  }
  size_t pos = first_crlf + 2;
  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc));
  for (std::int64_t i = 0; i < argc; ++i) {
    if (pos >= buf->size() || (*buf)[pos] != '$') return std::nullopt;
    const size_t len_crlf = buf->find("\r\n", pos);
    if (len_crlf == std::string::npos) return std::nullopt;
    std::int64_t len = 0;
    if (!absl::SimpleAtoi(
            std::string_view(*buf).substr(pos + 1, len_crlf - (pos + 1)),
            &len) ||
        len < 0) {
      return std::nullopt;
    }
    pos = len_crlf + 2;
    const size_t ulen = static_cast<size_t>(len);
    if (pos + ulen + 2 > buf->size()) return std::nullopt;
    args.push_back(buf->substr(pos, ulen));
    pos += ulen + 2;
  }
  buf->erase(0, pos);
  return args;
}

// ---- In-Process Mock RESP TCP Server ----

class MockRespServer {
 public:
  // Handler returns raw RESP bytes to send immediately, or std::nullopt to
  // intentionally withhold the reply (for stalling / timeout tests).
  using Handler = std::function<std::optional<std::string>(
      int conn_id, const std::vector<std::string>& cmd)>;

  explicit MockRespServer(Handler handler) : handler_(std::move(handler)) {
    listen_fd_ = BindLoopbackListener(&port_);
    if (listen_fd_ >= 0) {
      worker_ = std::thread([this] { Run(); });
    }
  }

  ~MockRespServer() { Stop(); }

  MockRespServer(const MockRespServer&) = delete;
  MockRespServer& operator=(const MockRespServer&) = delete;

  [[nodiscard]] bool ok() const noexcept { return listen_fd_ >= 0 && port_ > 0; }
  [[nodiscard]] int port() const noexcept { return port_; }

  void Stop() {
    if (stop_.exchange(true, std::memory_order_acq_rel)) return;
    if (worker_.joinable()) worker_.join();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

 private:
  struct Conn {
    int fd = -1;
    int id = 0;
    std::string rx;
  };

  void Run() {
    std::vector<Conn> conns;
    int next_conn_id = 1;
    char tmp[4096];

    while (!stop_.load(std::memory_order_acquire)) {
      std::vector<struct pollfd> pfds;
      pfds.reserve(1 + conns.size());
      pfds.push_back(pollfd{.fd = listen_fd_, .events = POLLIN, .revents = 0});
      for (const Conn& c : conns) {
        pfds.push_back(pollfd{.fd = c.fd, .events = POLLIN, .revents = 0});
      }
      const int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 15);
      if (rc <= 0) continue;

      if ((pfds[0].revents & POLLIN) != 0) {
        const int cfd = ::accept(listen_fd_, nullptr, nullptr);
        if (cfd >= 0) {
          ConfigureSocketNoSigpipe(cfd);
          const int flags = ::fcntl(cfd, F_GETFL, 0);
          if (flags >= 0) (void)::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
          conns.push_back(Conn{.fd = cfd, .id = next_conn_id++, .rx = {}});
        }
      }

      for (size_t i = 0; i < conns.size();) {
        const short rev = pfds[i + 1].revents;
        if ((rev & (POLLIN | POLLHUP | POLLERR)) == 0) {
          ++i;
          continue;
        }
        bool closed = false;
        while (true) {
          const ssize_t n = ::recv(conns[i].fd, tmp, sizeof(tmp), 0);
          if (n > 0) {
            conns[i].rx.append(tmp, static_cast<size_t>(n));
            continue;
          }
          if (n == 0) {
            closed = true;
            break;
          }
          if (errno == EINTR) continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK) break;
          closed = true;
          break;
        }

        while (auto cmd = TryParseRespCommand(&conns[i].rx)) {
          if (cmd->empty()) continue;
          std::optional<std::string> reply;
          if (handler_) {
            reply = handler_(conns[i].id, *cmd);
          } else {
            reply = DefaultReply(*cmd);
          }
          if (reply.has_value()) {
            if (!SendAll(conns[i].fd, *reply)) {
              closed = true;
              break;
            }
          }
        }

        if (closed) {
          ::close(conns[i].fd);
          conns.erase(conns.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
          ++i;
        }
      }
    }

    for (const Conn& c : conns) {
      ::close(c.fd);
    }
  }

  static std::string DefaultReply(const std::vector<std::string>& cmd) {
    const std::string upper = absl::AsciiStrToUpper(cmd[0]);
    if (upper == "PING") return "+PONG\r\n";
    if (upper == "CLUSTER") return "*0\r\n";
    return "+OK\r\n";
  }

  Handler handler_;
  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread worker_;
};

// ---- Local TCP Proxy for Reconnect & Pub/Sub Gap Tests ----

class TcpProxyServer {
 public:
  TcpProxyServer(std::string target_host, int target_port)
      : target_host_(std::move(target_host)), target_port_(target_port) {
    listen_fd_ = BindLoopbackListener(&port_);
    if (listen_fd_ >= 0) {
      worker_ = std::thread([this] { Run(); });
    }
  }

  ~TcpProxyServer() { Stop(); }

  TcpProxyServer(const TcpProxyServer&) = delete;
  TcpProxyServer& operator=(const TcpProxyServer&) = delete;

  [[nodiscard]] bool ok() const noexcept { return listen_fd_ >= 0 && port_ > 0; }
  [[nodiscard]] int port() const noexcept { return port_; }

  // Forces all active client+upstream connections to close immediately while
  // keeping the listening socket alive so clients can reconnect.
  void DropAllActiveConnections() {
    const std::uint64_t target =
        drop_completed_.load(std::memory_order_acquire) + 1;
    drop_requested_.fetch_add(1, std::memory_order_acq_rel);
    const absl::Time limit = absl::Now() + absl::Seconds(2);
    while (drop_completed_.load(std::memory_order_acquire) < target &&
           absl::Now() < limit) {
      absl::SleepFor(absl::Milliseconds(5));
    }
  }

  void Stop() {
    if (stop_.exchange(true, std::memory_order_acq_rel)) return;
    if (worker_.joinable()) worker_.join();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

 private:
  struct Pair {
    int client_fd = -1;
    int upstream_fd = -1;
  };

  int ConnectUpstream() const {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    ConfigureSocketNoSigpipe(fd);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(target_port_));
    if (::inet_pton(AF_INET, target_host_.c_str(), &addr.sin_addr) != 1) {
      ::close(fd);
      return -1;
    }
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr),
                  sizeof(addr)) != 0) {
      ::close(fd);
      return -1;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
  }

  void Run() {
    std::vector<Pair> pairs;
    std::uint64_t handled_drops = 0;
    char buf[8192];

    while (!stop_.load(std::memory_order_acquire)) {
      const std::uint64_t req = drop_requested_.load(std::memory_order_acquire);
      if (req > handled_drops) {
        for (const Pair& p : pairs) {
          ::close(p.client_fd);
          ::close(p.upstream_fd);
        }
        pairs.clear();
        handled_drops = req;
        drop_completed_.store(handled_drops, std::memory_order_release);
      }

      std::vector<struct pollfd> pfds;
      pfds.reserve(1 + pairs.size() * 2);
      pfds.push_back(
          pollfd{.fd = listen_fd_, .events = POLLIN, .revents = 0});
      for (const Pair& p : pairs) {
        pfds.push_back(
            pollfd{.fd = p.client_fd, .events = POLLIN, .revents = 0});
        pfds.push_back(
            pollfd{.fd = p.upstream_fd, .events = POLLIN, .revents = 0});
      }
      const int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 10);
      if (rc <= 0) continue;

      if ((pfds[0].revents & POLLIN) != 0) {
        const int cfd = ::accept(listen_fd_, nullptr, nullptr);
        if (cfd >= 0) {
          ConfigureSocketNoSigpipe(cfd);
          const int flags = ::fcntl(cfd, F_GETFL, 0);
          if (flags >= 0) (void)::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
          const int ufd = ConnectUpstream();
          if (ufd < 0) {
            ::close(cfd);
          } else {
            pairs.push_back(Pair{.client_fd = cfd, .upstream_fd = ufd});
          }
        }
      }

      auto forward = [&](int src, int dst) -> bool {
        while (true) {
          const ssize_t n = ::recv(src, buf, sizeof(buf), 0);
          if (n > 0) {
            if (!SendAll(dst, std::string_view(buf, static_cast<size_t>(n)))) {
              return false;
            }
            continue;
          }
          if (n == 0) return false;
          if (errno == EINTR) continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
          return false;
        }
      };

      for (size_t i = 0; i < pairs.size();) {
        const short crev = pfds[1 + i * 2].revents;
        const short urev = pfds[1 + i * 2 + 1].revents;
        bool alive = true;
        if ((crev & (POLLIN | POLLHUP | POLLERR)) != 0) {
          alive = forward(pairs[i].client_fd, pairs[i].upstream_fd);
        }
        if (alive && (urev & (POLLIN | POLLHUP | POLLERR)) != 0) {
          alive = forward(pairs[i].upstream_fd, pairs[i].client_fd);
        }
        if (!alive) {
          ::close(pairs[i].client_fd);
          ::close(pairs[i].upstream_fd);
          pairs.erase(pairs.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
          ++i;
        }
      }
    }

    for (const Pair& p : pairs) {
      ::close(p.client_fd);
      ::close(p.upstream_fd);
    }
  }

  std::string target_host_;
  int target_port_ = 6379;
  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<std::uint64_t> drop_requested_{0};
  std::atomic<std::uint64_t> drop_completed_{0};
  std::thread worker_;
};

// ---- Disposable Local OpenSSL CA + TLS RESP Server ----

class LocalTlsRespServer {
 public:
  LocalTlsRespServer() = default;
  ~LocalTlsRespServer() { Stop(); }

  LocalTlsRespServer(const LocalTlsRespServer&) = delete;
  LocalTlsRespServer& operator=(const LocalTlsRespServer&) = delete;

  absl::Status Start() {
    static std::atomic<std::uint64_t> dir_seq{1};
    std::error_code ec;
    temp_dir_ = std::filesystem::temp_directory_path(ec) /
                absl::StrCat("a11_redis_tls_",
                             static_cast<std::int64_t>(::getpid()), "_",
                             dir_seq.fetch_add(1, std::memory_order_relaxed));
    std::filesystem::create_directories(temp_dir_, ec);
    if (ec) {
      return absl::InternalError(
          absl::StrCat("Failed to create TLS temp dir: ", ec.message()));
    }

    ca_cert_ = (temp_dir_ / "ca.pem").string();
    ca_key_ = (temp_dir_ / "ca.key").string();
    other_ca_cert_ = (temp_dir_ / "other_ca.pem").string();
    other_ca_key_ = (temp_dir_ / "other_ca.key").string();
    server_cert_ = (temp_dir_ / "server.pem").string();
    server_key_ = (temp_dir_ / "server.key").string();
    const std::string server_csr = (temp_dir_ / "server.csr").string();
    const std::string ext_cnf = (temp_dir_ / "ext.cnf").string();

    {
      std::ofstream out(ext_cnf);
      out << "basicConstraints=CA:FALSE\n"
          << "keyUsage=digitalSignature,keyEncipherment\n"
          << "extendedKeyUsage=serverAuth\n"
          << "subjectAltName=IP:127.0.0.1,DNS:localhost\n";
    }

    auto run_cmd = [](const std::string& cmd) -> absl::Status {
      const int rc = std::system(cmd.c_str());
      if (rc != 0) {
        return absl::UnavailableError(
            absl::StrCat("Command failed (rc=", rc, "): ", cmd));
      }
      return absl::OkStatus();
    };

    if (auto st = run_cmd(absl::StrCat(
            "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 "
            "-nodes -keyout '",
            ca_key_, "' -out '", ca_cert_,
            "' -days 1 -subj '/CN=A11RedisTestCA' >/dev/null 2>&1"));
        !st.ok()) {
      return st;
    }
    if (auto st = run_cmd(absl::StrCat(
            "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 "
            "-nodes -keyout '",
            other_ca_key_, "' -out '", other_ca_cert_,
            "' -days 1 -subj '/CN=A11RedisOtherCA' >/dev/null 2>&1"));
        !st.ok()) {
      return st;
    }
    if (auto st = run_cmd(absl::StrCat(
            "openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 "
            "-nodes -keyout '",
            server_key_, "' -out '", server_csr,
            "' -subj '/CN=localhost' >/dev/null 2>&1"));
        !st.ok()) {
      return st;
    }
    if (auto st = run_cmd(absl::StrCat(
            "openssl x509 -req -in '", server_csr, "' -CA '", ca_cert_,
            "' -CAkey '", ca_key_, "' -CAcreateserial -out '", server_cert_,
            "' -days 1 -extfile '", ext_cnf, "' >/dev/null 2>&1"));
        !st.ok()) {
      return st;
    }

    const std::string py_script = (temp_dir_ / "tls_resp_server.py").string();
    {
      std::ofstream out(py_script);
      out << R"py(
import socket, ssl, sys, threading

cert_file, key_file = sys.argv[1], sys.argv[2]
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(certfile=cert_file, keyfile=key_file)

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", 0))
srv.listen(32)
print(f"PORT {srv.getsockname()[1]}", flush=True)

def parse_cmd(buf):
    if not buf.startswith(b"*"):
        return None, buf
    nl = buf.find(b"\r\n")
    if nl < 0:
        return None, buf
    argc = int(buf[1:nl])
    pos = nl + 2
    args = []
    for _ in range(argc):
        if pos >= len(buf) or buf[pos:pos+1] != b"$":
            return None, buf
        nl2 = buf.find(b"\r\n", pos)
        if nl2 < 0:
            return None, buf
        n = int(buf[pos+1:nl2])
        pos = nl2 + 2
        if pos + n + 2 > len(buf):
            return None, buf
        args.append(buf[pos:pos+n])
        pos += n + 2
    return args, buf[pos:]

def handle(raw_conn):
    try:
        conn = ctx.wrap_socket(raw_conn, server_side=True)
    except Exception:
        try:
            raw_conn.close()
        except Exception:
            pass
        return
    buf = b""
    try:
        while True:
            data = conn.recv(4096)
            if not data:
                break
            buf += data
            while True:
                cmd, buf = parse_cmd(buf)
                if cmd is None:
                    break
                name = cmd[0].upper()
                if name == b"PING":
                    conn.sendall(b"+PONG\r\n")
                elif name == b"CLIENT":
                    conn.sendall(b"+OK\r\n")
                elif name == b"ECHO" and len(cmd) > 1:
                    arg = cmd[1]
                    conn.sendall(b"$" + str(len(arg)).encode() + b"\r\n" + arg + b"\r\n")
                else:
                    conn.sendall(b"+OK\r\n")
    except Exception:
        pass
    finally:
        try:
            conn.close()
        except Exception:
            pass

while True:
    try:
        c, _ = srv.accept()
        threading.Thread(target=handle, args=(c,), daemon=True).start()
    except Exception:
        break
)py";
    }

    int pipe_fds[2] = {-1, -1};
    if (::pipe(pipe_fds) != 0) {
      return absl::InternalError("pipe() failed for TLS test server");
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      return absl::InternalError("fork() failed for TLS test server");
    }
    if (pid == 0) {
      ::close(pipe_fds[0]);
      (void)::dup2(pipe_fds[1], STDOUT_FILENO);
      ::close(pipe_fds[1]);
      const int devnull = ::open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        (void)::dup2(devnull, STDERR_FILENO);
        ::close(devnull);
      }
      std::string prog = "python3";
      std::string flag = "-u";
      std::string arg_script = py_script;
      std::string arg_cert = server_cert_;
      std::string arg_key = server_key_;
      char* argv[] = {prog.data(), flag.data(), arg_script.data(),
                      arg_cert.data(), arg_key.data(), nullptr};
      ::execvp("python3", argv);
      ::_exit(127);
    }

    child_pid_ = pid;
    ::close(pipe_fds[1]);

    std::string line;
    const absl::Time deadline = absl::Now() + absl::Seconds(5);
    while (absl::Now() < deadline) {
      struct pollfd pfd {.fd = pipe_fds[0], .events = POLLIN, .revents = 0};
      const int prc = ::poll(&pfd, 1, 200);
      if (prc > 0 && (pfd.revents & POLLIN) != 0) {
        char ch = 0;
        const ssize_t n = ::read(pipe_fds[0], &ch, 1);
        if (n <= 0) break;
        if (ch == '\n') break;
        line.push_back(ch);
      } else if (prc > 0 && (pfd.revents & (POLLHUP | POLLERR)) != 0) {
        break;
      }
    }
    ::close(pipe_fds[0]);

    if (!absl::StartsWith(line, "PORT ") ||
        !absl::SimpleAtoi(std::string_view(line).substr(5), &port_) ||
        port_ <= 0) {
      Stop();
      return absl::UnavailableError(
          absl::StrCat("TLS test server failed to report port: '", line, "'"));
    }
    return absl::OkStatus();
  }

  void Stop() {
    if (child_pid_ > 0) {
      (void)::kill(child_pid_, SIGTERM);
      int status = 0;
      (void)::waitpid(child_pid_, &status, 0);
      child_pid_ = -1;
    }
    if (!temp_dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(temp_dir_, ec);
      temp_dir_.clear();
    }
  }

  [[nodiscard]] int port() const noexcept { return port_; }
  [[nodiscard]] const std::string& ca_cert() const noexcept { return ca_cert_; }
  [[nodiscard]] const std::string& other_ca_cert() const noexcept {
    return other_ca_cert_;
  }

 private:
  std::filesystem::path temp_dir_;
  std::string ca_cert_;
  std::string ca_key_;
  std::string other_ca_cert_;
  std::string other_ca_key_;
  std::string server_cert_;
  std::string server_key_;
  pid_t child_pid_ = -1;
  int port_ = 0;
};

// ============================================================================
// 1. Options, URL Parsing, TLS Validation, & Defect #6 (Secret Redaction)
// ============================================================================

TEST(RedisClientOptionsTest, ParsesUrlsAndEnvironmentIndependentValidation) {
  absl::StatusOr<ClientOptions> options =
      ClientOptions::FromUrl("redis://user:p%40ss@[::1]:6380/7");
  ASSERT_TRUE(options.ok()) << options.status();
  EXPECT_EQ(options->host, "::1");
  EXPECT_EQ(options->port, 6380);
  EXPECT_EQ(options->username, "user");
  EXPECT_EQ(options->password, "p@ss");
  EXPECT_EQ(options->database, 7);
  EXPECT_FALSE(options->tls);

  absl::StatusOr<ClientOptions> tls_options = ClientOptions::FromUrl(
      "rediss://localhost:6380/2?ssl_ca_certs=%2Ftmp%2Fca.pem"
      "&ssl_cert_reqs=required&cluster=true");
  ASSERT_TRUE(tls_options.ok()) << tls_options.status();
  EXPECT_TRUE(tls_options->tls);
  EXPECT_TRUE(tls_options->tls_verify_peer);
  EXPECT_EQ(tls_options->tls_ca_file, "/tmp/ca.pem");
  EXPECT_TRUE(tls_options->enable_cluster);
  EXPECT_EQ(tls_options->host, "localhost");
  EXPECT_EQ(tls_options->port, 6380);
  EXPECT_EQ(tls_options->database, 2);

  EXPECT_TRUE(absl::IsInvalidArgument(
      ClientOptions::FromUrl("http://localhost").status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      ClientOptions::FromUrl("rediss://localhost?ssl_cert_reqs=bogus")
          .status()));

  ClientOptions bad_mtls;
  bad_mtls.tls = true;
  bad_mtls.tls_client_cert_file = "/tmp/client.pem";
  EXPECT_TRUE(absl::IsInvalidArgument(bad_mtls.Validate()));

  ClientOptions missing_ca;
  missing_ca.tls = true;
  missing_ca.tls_ca_file = "/nonexistent/a11/redis/ca-does-not-exist.pem";
  EXPECT_TRUE(
      absl::IsInvalidArgument(Client::CreateShared(missing_ca).status()));
}

TEST(RedisClientOptionsTest, SecretRedactionNeverLeaksPassword) {
  const std::string secret = "SUPER_SECRET_REDIS_PW_987654";

  ClientOptions opts;
  opts.host = "127.0.0.1";
  opts.port = 6379;
  opts.username = "alice";
  opts.password = secret;

  const std::string debug_str = opts.DebugString();
  EXPECT_FALSE(absl::StrContains(debug_str, secret)) << debug_str;
  EXPECT_TRUE(absl::StrContains(debug_str, "***")) << debug_str;

  const std::string stringified = absl::StrCat(opts);
  EXPECT_FALSE(absl::StrContains(stringified, secret)) << stringified;

  // Malformed port with secret in URL must never echo the password.
  auto bad_port = ClientOptions::FromUrl(
      absl::StrCat("redis://alice:", secret, "@127.0.0.1:99999/0"));
  ASSERT_FALSE(bad_port.ok());
  EXPECT_FALSE(absl::StrContains(bad_port.status().message(), secret))
      << bad_port.status();

  // Malformed percent-encoding in credentials must never echo the password.
  auto bad_pct = ClientOptions::FromUrl(
      absl::StrCat("redis://alice:", secret, "%ZZ@127.0.0.1:6379/0"));
  ASSERT_FALSE(bad_pct.ok());
  EXPECT_FALSE(absl::StrContains(bad_pct.status().message(), secret))
      << bad_pct.status();

  // Malformed database number with password in URL.
  auto bad_db = ClientOptions::FromUrl(
      absl::StrCat("redis://alice:", secret, "@127.0.0.1:6379/not_a_db"));
  ASSERT_FALSE(bad_db.ok());
  EXPECT_FALSE(absl::StrContains(bad_db.status().message(), secret))
      << bad_db.status();

  // Also verify live client with secret password configured reports clean
  // bounded-cardinality ClientMetrics (all numeric) and redacted options.
  MockRespServer mock([](int, const std::vector<std::string>& cmd)
                          -> std::optional<std::string> {
    const std::string upper = absl::AsciiStrToUpper(cmd[0]);
    if (upper == "PING") return "+PONG\r\n";
    return "+OK\r\n";
  });
  ASSERT_TRUE(mock.ok());
  opts.port = mock.port();
  opts.connect_timeout = absl::Seconds(2);
  opts.command_timeout = absl::Seconds(2);
  auto client_or = Client::CreateShared(opts);
  ASSERT_TRUE(client_or.ok()) << client_or.status();
  ASSERT_TRUE((*client_or)->Ready().Await(absl::Now() + absl::Seconds(2)).ok());
  auto ping = (*client_or)->Ping().Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(ping.ok()) << ping.status();
  EXPECT_FALSE(
      absl::StrContains((*client_or)->options().DebugString(), secret));
  const ClientMetrics m = (*client_or)->Metrics();
  EXPECT_GE(m.completed_commands, 1U);
  (void)(*client_or)->Close();
}

// ============================================================================
// 2. Defect #1 (Expired Write Never Sent — Ready & Pre-Ready)
// ============================================================================

TEST(RedisClientTest, Defect1ExpiredWriteNeverSentOnReadyAndPreReadyClient) {
  auto base_opts = LiveRedisOptions("a11-defect1-test", absl::Seconds(3));
  ASSERT_TRUE(base_opts.ok()) << base_opts.status();
  auto ready_client_or = ConnectForTest();
  if (!ready_client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << ready_client_or.status();
  }
  const std::shared_ptr<Client>& ready_client = *ready_client_or;
  KeyCleanup cleanup(ready_client);

  const std::string prefix = UniquePrefix();
  const StringKey<std::string> k_ready(prefix + ":expired-ready");
  const StringKey<std::string> k_preready(prefix + ":expired-preready");
  cleanup.Track(k_ready.key());
  cleanup.Track(k_preready.key());

  // 1a. On an already-ready connection: SET with InfinitePast() must NOT be
  // submitted to Redis.
  auto set_ready =
      ready_client->Set(k_ready, "must-not-write", {}, absl::InfinitePast())
          .Await(absl::Now() + absl::Seconds(2));
  ASSERT_FALSE(set_ready.ok());
  EXPECT_TRUE(absl::IsDeadlineExceeded(set_ready.status()))
      << set_ready.status();
  EXPECT_EQ(GetDispatchState(set_ready.status()), DispatchState::kNotSubmitted);

  auto get_ready =
      ready_client->Get(k_ready).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(get_ready.ok()) << get_ready.status();
  EXPECT_FALSE(get_ready->has_value())
      << "Expired SET unexpectedly mutated Redis!";

  // 1b. Immediately after CreateShared (before connection is ready):
  auto fresh_client_or = Client::CreateShared(*base_opts);
  ASSERT_TRUE(fresh_client_or.ok()) << fresh_client_or.status();
  const std::shared_ptr<Client>& fresh = *fresh_client_or;

  auto set_pre =
      fresh->Set(k_preready, "must-not-write-pre", {}, absl::InfinitePast())
          .Await(absl::Now() + absl::Seconds(2));
  ASSERT_FALSE(set_pre.ok());
  EXPECT_TRUE(absl::IsDeadlineExceeded(set_pre.status())) << set_pre.status();
  EXPECT_EQ(GetDispatchState(set_pre.status()), DispatchState::kNotSubmitted);

  ASSERT_TRUE(fresh->Ready().Await(absl::Now() + absl::Seconds(3)).ok());
  auto get_pre = fresh->Get(k_preready).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(get_pre.ok()) << get_pre.status();
  EXPECT_FALSE(get_pre->has_value())
      << "Pre-ready expired SET unexpectedly mutated Redis!";

  // Verify the connection remains completely healthy after expired deadlines.
  auto ping = fresh->Ping().Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(ping.ok()) << ping.status();
  EXPECT_EQ(*ping, "PONG");
  (void)fresh->Close();
}

// ============================================================================
// 3. Defect #2 (Mixed Deadlines & Dynamic Min-Heap Timer, >64 Queued)
// ============================================================================

TEST(RedisClientTest, Defect2MixedDeadlinesAndDeepQueueMinHeapTimer) {
  MockRespServer mock([](int, const std::vector<std::string>& cmd)
                          -> std::optional<std::string> {
    const std::string upper = absl::AsciiStrToUpper(cmd[0]);
    if (upper == "CLIENT") return "+OK\r\n";
    if (upper == "PING") return "+PONG\r\n";
    if (upper == "STALL") return std::nullopt;  // Intentionally withhold reply.
    if (upper == "GET" && cmd.size() >= 2 &&
        absl::StartsWith(cmd[1], "stall:")) {
      return std::nullopt;
    }
    return "+OK\r\n";
  });
  ASSERT_TRUE(mock.ok());

  ClientOptions opts;
  opts.host = "127.0.0.1";
  opts.port = mock.port();
  opts.connect_timeout = absl::Seconds(2);
  opts.command_timeout = absl::Seconds(10);
  opts.auto_reconnect = false;
  opts.allow_unsafe_raw_commands = true;

  auto client_or = Client::CreateShared(opts);
  ASSERT_TRUE(client_or.ok()) << client_or.status();
  const std::shared_ptr<Client>& client = *client_or;
  ASSERT_TRUE(client->Ready().Await(absl::Now() + absl::Seconds(2)).ok());

  // 2a. Long deadline (+3s) followed by short deadline (+40ms).
  {
    const absl::Time t0 = absl::Now();
    auto long_fut = client->Command({"STALL", "long1"}, t0 + absl::Seconds(3));
    auto short_fut =
        client->Command({"STALL", "short1"}, t0 + absl::Milliseconds(40));

    auto short_res = short_fut.Await(t0 + absl::Seconds(2));
    const absl::Duration elapsed = absl::Now() - t0;
    ASSERT_FALSE(short_res.ok());
    EXPECT_TRUE(absl::IsDeadlineExceeded(short_res.status()))
        << short_res.status();
    EXPECT_LT(elapsed, absl::Milliseconds(600))
        << "Short deadline waited behind long deadline! elapsed=" << elapsed;
    (void)long_fut.Cancel();
  }

  // 2b. Reverse order: short deadline (+40ms) then long deadline (+3s).
  {
    const absl::Time t0 = absl::Now();
    auto short_fut =
        client->Command({"STALL", "short2"}, t0 + absl::Milliseconds(40));
    auto long_fut = client->Command({"STALL", "long2"}, t0 + absl::Seconds(3));

    auto short_res = short_fut.Await(t0 + absl::Seconds(2));
    const absl::Duration elapsed = absl::Now() - t0;
    ASSERT_FALSE(short_res.ok());
    EXPECT_TRUE(absl::IsDeadlineExceeded(short_res.status()))
        << short_res.status();
    EXPECT_LT(elapsed, absl::Milliseconds(600)) << "elapsed=" << elapsed;
    EXPECT_FALSE(long_fut.IsReady());
    (void)long_fut.Cancel();
  }

  // 2c. >64 queued commands: 80 stalled commands where #75 has a +40ms deadline.
  {
    const absl::Time t0 = absl::Now();
    std::vector<a11::Future<Reply>> futs;
    futs.reserve(80);
    for (int i = 0; i < 80; ++i) {
      const absl::Time dl =
          (i == 75) ? (t0 + absl::Milliseconds(40)) : (t0 + absl::Seconds(3));
      futs.push_back(
          client->Command({"GET", absl::StrCat("stall:", i)}, dl));
    }

    auto res75 = futs[75].Await(t0 + absl::Seconds(2));
    const absl::Duration elapsed = absl::Now() - t0;
    ASSERT_FALSE(res75.ok());
    EXPECT_TRUE(absl::IsDeadlineExceeded(res75.status())) << res75.status();
    EXPECT_LT(elapsed, absl::Milliseconds(600))
        << "Command #75 did not time out promptly! elapsed=" << elapsed;

    for (size_t i = 0; i < futs.size(); ++i) {
      if (i != 75) (void)futs[i].Cancel();
    }
  }

  (void)client->Close();
}

// ============================================================================
// 4. Defect #3 (Subscription Ack vs Lifetime, Resubscribe, PSubscribe)
// ============================================================================

TEST(RedisClientTest, Defect3SubscriptionSurvivesBeyondCommandTimeout) {
  auto client_or = ConnectForTest(/*command_timeout=*/absl::Milliseconds(300));
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  const std::string channel = UniquePrefix() + ":long-lived-sub";

  auto sub_or = client->Subscribe(channel).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(sub_or.ok()) << sub_or.status();
  const std::shared_ptr<Subscription>& sub = *sub_or;

  const std::uint64_t g0 = sub->generation();
  ASSERT_TRUE(client->Command({"PUBLISH", channel, "msg1"})
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto g1 = sub->Wait(g0, absl::Now() + absl::Seconds(2)).Await();
  ASSERT_TRUE(g1.ok()) << g1.status();
  EXPECT_GT(*g1, g0);

  // Sleep > 2x command_timeout (650ms > 2 * 300ms): stale ack timer must NOT
  // poison the live subscription!
  absl::SleepFor(absl::Milliseconds(700));

  ASSERT_TRUE(client->Command({"PUBLISH", channel, "msg2"})
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto g2 = sub->Wait(*g1, absl::Now() + absl::Seconds(2)).Await();
  ASSERT_TRUE(g2.ok()) << g2.status();
  EXPECT_GT(*g2, *g1);
}

TEST(RedisClientTest, Defect3SubscribeAckTimeoutAgainstStalledServer) {
  MockRespServer mock([](int, const std::vector<std::string>& cmd)
                          -> std::optional<std::string> {
    const std::string upper = absl::AsciiStrToUpper(cmd[0]);
    if (upper == "SUBSCRIBE" || upper == "PSUBSCRIBE") {
      return std::nullopt;  // Withhold subscription acknowledgement!
    }
    if (upper == "PING") return "+PONG\r\n";
    return "+OK\r\n";
  });
  ASSERT_TRUE(mock.ok());

  ClientOptions opts;
  opts.host = "127.0.0.1";
  opts.port = mock.port();
  opts.connect_timeout = absl::Seconds(2);
  opts.command_timeout = absl::Milliseconds(150);
  opts.auto_reconnect = false;

  auto client_or = Client::CreateShared(opts);
  ASSERT_TRUE(client_or.ok()) << client_or.status();
  const std::shared_ptr<Client>& client = *client_or;
  ASSERT_TRUE(client->Ready().Await(absl::Now() + absl::Seconds(2)).ok());

  const absl::Time t0 = absl::Now();
  auto sub_or = client->Subscribe("never-acked").Await(t0 + absl::Seconds(2));
  const absl::Duration elapsed = absl::Now() - t0;
  ASSERT_FALSE(sub_or.ok());
  EXPECT_TRUE(absl::IsDeadlineExceeded(sub_or.status())) << sub_or.status();
  EXPECT_LT(elapsed, absl::Milliseconds(1000)) << "elapsed=" << elapsed;
  EXPECT_GE(client->Metrics().timeouts_subscribe, 1U);
  (void)client->Close();
}

TEST(RedisClientTest, Defect3UnsubscribeResubscribeAndPSubscribePayload) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  const std::string prefix = UniquePrefix();
  const std::string channel = prefix + ":resub";

  // Subscribe -> receive -> release (UNSUBSCRIBE) -> immediate re-Subscribe!
  {
    auto sub1_or =
        client->Subscribe(channel).Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(sub1_or.ok()) << sub1_or.status();
    const std::uint64_t g0 = (*sub1_or)->generation();
    ASSERT_TRUE(client->Command({"PUBLISH", channel, "first"})
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    ASSERT_TRUE(
        (*sub1_or)->Wait(g0, absl::Now() + absl::Seconds(2)).Await().ok());
  }  // Destructor schedules UNSUBSCRIBE.

  // Immediately re-subscribe on the exact same channel.
  auto sub2_or =
      client->Subscribe(channel).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(sub2_or.ok()) << sub2_or.status();
  const std::uint64_t g2_0 = (*sub2_or)->generation();
  ASSERT_TRUE(client->Command({"PUBLISH", channel, "second"})
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto g2_1 = (*sub2_or)->Wait(g2_0, absl::Now() + absl::Seconds(2)).Await();
  ASSERT_TRUE(g2_1.ok()) << g2_1.status();
  EXPECT_GT(*g2_1, g2_0);

  // PSubscribe with OnMessage payload delivery.
  auto pat_or = Pattern::Create(prefix + ":pat:*");
  ASSERT_TRUE(pat_or.ok()) << pat_or.status();

  std::mutex mu;
  std::vector<std::string> received;
  a11::Promise<a11::Unit> got_two;
  a11::Future<a11::Unit> got_two_fut = got_two.future();

  auto psub_or =
      client
          ->PSubscribe(
              *pat_or,
              [&](std::string payload) {
                bool done = false;
                {
                  std::lock_guard<std::mutex> lock(mu);
                  received.push_back(std::move(payload));
                  done = (received.size() >= 2);
                }
                if (done) {
                  got_two.SetValue(a11::Unit{}).IgnoreError();
                }
              })
          .Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(psub_or.ok()) << psub_or.status();
  EXPECT_TRUE((*psub_or)->is_pattern());

  auto ch_a = Channel::Create(prefix + ":pat:alpha");
  auto ch_b = Channel::Create(prefix + ":pat:beta");
  ASSERT_TRUE(ch_a.ok() && ch_b.ok());
  ASSERT_TRUE(client->Publish(*ch_a, "payload-alpha")
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  ASSERT_TRUE(client->Publish(*ch_b, "payload-beta")
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());

  ASSERT_TRUE(got_two_fut.Await(absl::Now() + absl::Seconds(3)).ok());
  {
    std::lock_guard<std::mutex> lock(mu);
    std::set<std::string> got_set(received.begin(), received.end());
    EXPECT_TRUE(got_set.contains("payload-alpha"));
    EXPECT_TRUE(got_set.contains("payload-beta"));
  }
}

TEST(RedisClientTest, SubscriptionWaitSupportsCancellationAndReuse) {
  auto connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<Client>& client = *connected;
  const std::string channel = UniquePrefix() + ":cancel";
  auto subscribed =
      client->Subscribe(channel).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(subscribed.ok()) << subscribed.status();
  const std::uint64_t generation = (*subscribed)->generation();

  a11::Future<std::uint64_t> waiting = (*subscribed)->Wait(generation);
  ASSERT_TRUE(waiting.Cancel().ok());
  auto cancelled = waiting.Await(absl::Now() + absl::Seconds(2));
  EXPECT_TRUE(absl::IsCancelled(cancelled.status())) << cancelled.status();

  a11::Future<std::uint64_t> next = (*subscribed)->Wait(generation);
  ASSERT_TRUE(client->Command({"PUBLISH", channel, "wake"})
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto changed = next.Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(changed.ok()) << changed.status();
  EXPECT_GT(*changed, generation);
}

// ============================================================================
// 5. Defect #5 (Real Local TLS, IP/DNS SAN Verification, No Downgrade)
// ============================================================================

TEST(RedisClientTest, Defect5LocalTlsVerificationAndNegativeRejections) {
  LocalTlsRespServer tls_server;
  absl::Status started = tls_server.Start();
  if (!started.ok()) {
    GTEST_SKIP() << "Local TLS test fixture unavailable: " << started;
  }

  // 5a. Positive: rediss://127.0.0.1:<port> with custom CA verifies IP SAN.
  {
    auto opts_or = ClientOptions::FromUrl(
        absl::StrCat("rediss://127.0.0.1:", tls_server.port()));
    ASSERT_TRUE(opts_or.ok()) << opts_or.status();
    opts_or->tls_ca_file = tls_server.ca_cert();
    opts_or->connect_timeout = absl::Seconds(3);
    opts_or->command_timeout = absl::Seconds(3);
    opts_or->auto_reconnect = false;

    auto client_or = Client::CreateShared(*opts_or);
    ASSERT_TRUE(client_or.ok()) << client_or.status();
    ASSERT_TRUE(
        (*client_or)->Ready().Await(absl::Now() + absl::Seconds(3)).ok());
    auto ping = (*client_or)->Ping().Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(ping.ok()) << ping.status();
    EXPECT_EQ(*ping, "PONG");
    (void)(*client_or)->Close();
  }

  // 5b. Positive: DNS SAN verification via tls_server_name="localhost".
  {
    auto opts_or = ClientOptions::FromUrl(
        absl::StrCat("rediss://127.0.0.1:", tls_server.port()));
    ASSERT_TRUE(opts_or.ok()) << opts_or.status();
    opts_or->tls_ca_file = tls_server.ca_cert();
    opts_or->tls_server_name = "localhost";
    opts_or->connect_timeout = absl::Seconds(3);
    opts_or->command_timeout = absl::Seconds(3);
    opts_or->auto_reconnect = false;

    auto client_or = Client::CreateShared(*opts_or);
    ASSERT_TRUE(client_or.ok()) << client_or.status();
    auto ping = (*client_or)->Ping().Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(ping.ok()) << ping.status();
    EXPECT_EQ(*ping, "PONG");
    (void)(*client_or)->Close();
  }

  // 5c. Negative: rediss:// WITHOUT custom CA must fail with Unauthenticated!
  {
    auto opts_or = ClientOptions::FromUrl(
        absl::StrCat("rediss://127.0.0.1:", tls_server.port()));
    ASSERT_TRUE(opts_or.ok()) << opts_or.status();
    opts_or->connect_timeout = absl::Seconds(3);
    opts_or->command_timeout = absl::Seconds(3);
    opts_or->auto_reconnect = false;

    auto client_or = Client::CreateShared(*opts_or);
    ASSERT_TRUE(client_or.ok()) << client_or.status();
    auto ready = (*client_or)->Ready().Await(absl::Now() + absl::Seconds(3));
    ASSERT_FALSE(ready.ok());
    EXPECT_TRUE(absl::IsUnauthenticated(ready.status())) << ready.status();
    (void)(*client_or)->Close();
  }

  // 5d. Negative: mismatched CA must fail with Unauthenticated!
  {
    auto opts_or = ClientOptions::FromUrl(
        absl::StrCat("rediss://127.0.0.1:", tls_server.port()));
    ASSERT_TRUE(opts_or.ok()) << opts_or.status();
    opts_or->tls_ca_file = tls_server.other_ca_cert();
    opts_or->connect_timeout = absl::Seconds(3);
    opts_or->command_timeout = absl::Seconds(3);
    opts_or->auto_reconnect = false;

    auto client_or = Client::CreateShared(*opts_or);
    ASSERT_TRUE(client_or.ok()) << client_or.status();
    auto ready = (*client_or)->Ready().Await(absl::Now() + absl::Seconds(3));
    ASSERT_FALSE(ready.ok());
    EXPECT_TRUE(absl::IsUnauthenticated(ready.status())) << ready.status();
    (void)(*client_or)->Close();
  }

  // 5e. Negative: rediss:// against a plaintext server must NEVER downgrade!
  {
    MockRespServer plain_mock([](int, const std::vector<std::string>&)
                                  -> std::optional<std::string> {
      return "+PONG\r\n";
    });
    ASSERT_TRUE(plain_mock.ok());
    auto opts_or = ClientOptions::FromUrl(
        absl::StrCat("rediss://127.0.0.1:", plain_mock.port()));
    ASSERT_TRUE(opts_or.ok()) << opts_or.status();
    opts_or->tls_ca_file = tls_server.ca_cert();
    opts_or->connect_timeout = absl::Milliseconds(500);
    opts_or->command_timeout = absl::Milliseconds(500);
    opts_or->auto_reconnect = false;

    auto client_or = Client::CreateShared(*opts_or);
    ASSERT_TRUE(client_or.ok()) << client_or.status();
    auto ready = (*client_or)->Ready().Await(absl::Now() + absl::Seconds(2));
    ASSERT_FALSE(ready.ok()) << "rediss:// silently downgraded to plaintext!";
    (void)(*client_or)->Close();
  }
}

// ============================================================================
// 6. Defect #7 (Shared Connection Isolation — Policy, Transactions, Blocking)
// ============================================================================

TEST(RedisClientTest, Defect7PolicyRejectsUnsafeCommandsOnSharedConnection) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;

  const std::vector<std::vector<std::string>> forbidden = {
      {"MULTI"},
      {"EXEC"},
      {"DISCARD"},
      {"WATCH", "k"},
      {"UNWATCH"},
      {"BLPOP", "k", "1"},
      {"bLpOp", "k", "1"},
      {"BRPOP", "k", "1"},
      {"XREAD", "BLOCK", "100", "STREAMS", "s", "0-0"},
      {"xReAd", "bLoCk", "100", "STREAMS", "s", "0-0"},
      {"XREADGROUP", "GROUP", "g", "c", "BLOCK", "100", "STREAMS", "s", ">"},
      {"SELECT", "1"},
      {"AUTH", "pw"},
      {"SUBSCRIBE", "ch"},
      {"PSUBSCRIBE", "ch*"},
      {"MONITOR"},
      {"CLIENT", "PAUSE", "100"},
  };

  for (const auto& cmd : forbidden) {
    auto res = client->Command(cmd).Await(absl::Now() + absl::Seconds(2));
    ASSERT_FALSE(res.ok()) << "Command should be rejected: " << cmd[0];
    EXPECT_TRUE(absl::IsFailedPrecondition(res.status()))
        << "Command " << cmd[0] << " returned: " << res.status();
    EXPECT_EQ(GetDispatchState(res.status()), DispatchState::kNotSubmitted)
        << "Command " << cmd[0];
  }

  // Unrecognized command rejected by default execution policy.
  auto unknown = client->Command({"A11_UNKNOWN_CMD_XYZ"})
                     .Await(absl::Now() + absl::Seconds(2));
  ASSERT_FALSE(unknown.ok());
  EXPECT_TRUE(absl::IsPermissionDenied(unknown.status())) << unknown.status();
  EXPECT_EQ(GetDispatchState(unknown.status()), DispatchState::kNotSubmitted);
}

TEST(RedisClientTest, Defect7TransactionIsolationWatchConflictAndNestedError) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  KeyCleanup cleanup(client);

  const std::string prefix = UniquePrefix();
  const StringKey<std::string> tx_key(prefix + ":tx");
  const StringKey<std::string> shared_key(prefix + ":shared");
  const StringKey<std::string> watch_key(prefix + ":watch");
  const StringKey<std::string> str_key(prefix + ":str-not-int");
  const StringKey<std::string> ok_key(prefix + ":sibling-ok");
  cleanup.Track(tx_key.key());
  cleanup.Track(shared_key.key());
  cleanup.Track(watch_key.key());
  cleanup.Track(str_key.key());
  cleanup.Track(ok_key.key());

  ASSERT_TRUE(client->Set(shared_key, "expected-shared")
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());

  // 7a. Concurrent Transaction on Fiber A while Fiber B executes ordinary
  // Get/Set on the same Client -> Fiber B never sees QUEUED and is not delayed!
  a11::Promise<a11::Unit> in_multi_signal;
  a11::Future<a11::Unit> in_multi_fut = in_multi_signal.future();

  auto fiber_a = a11::SubmitTask(
      [&]() -> absl::Status {
        auto tx_or = client->BeginTransaction().Await(absl::Now() + absl::Seconds(3));
        if (!tx_or.ok()) return tx_or.status();
        const std::shared_ptr<Transaction>& tx = *tx_or;
        const std::vector<Key> watch_keys = {tx_key.key()};
        if (auto st = tx->Watch(watch_keys).Await(absl::Now() + absl::Seconds(2));
            !st.ok()) {
          return st.status();
        }
        if (auto st = tx->Multi().Await(absl::Now() + absl::Seconds(2));
            !st.ok()) {
          return st.status();
        }
        if (auto st = tx->Queue(Set(tx_key, "committed-by-tx"))
                          .Await(absl::Now() + absl::Seconds(2));
            !st.ok()) {
          return st.status();
        }
        in_multi_signal.SetValue(a11::Unit{}).IgnoreError();
        absl::SleepFor(absl::Milliseconds(60));
        auto exec_or = tx->Exec().Await(absl::Now() + absl::Seconds(3));
        if (!exec_or.ok()) return exec_or.status();
        if (exec_or->aborted || exec_or->results.size() != 1 ||
            !exec_or->results[0].ok()) {
          return absl::InternalError("Transaction EXEC failed unexpectedly");
        }
        return absl::OkStatus();
      },
      {});

  auto fiber_b = a11::SubmitTask(
      [&]() -> absl::Status {
        auto waited = in_multi_fut.Await(absl::Now() + absl::Seconds(3));
        if (!waited.ok()) return waited.status();
        for (int i = 0; i < 15; ++i) {
          auto got = client->Get(shared_key).Await(absl::Now() + absl::Seconds(2));
          if (!got.ok()) return got.status();
          if (!got->has_value() || **got != "expected-shared") {
            return absl::DataLossError(
                absl::StrCat("Fiber B saw unexpected reply during MULTI: ",
                             got->value_or("<null>")));
          }
        }
        return absl::OkStatus();
      },
      {});

  ASSERT_TRUE(fiber_b.Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(fiber_a.Await(absl::Now() + absl::Seconds(5)).ok());
  auto tx_val = client->Get(tx_key).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(tx_val.ok()) << tx_val.status();
  EXPECT_EQ(*tx_val, "committed-by-tx");

  // 7b. WATCH conflict -> ExecResult::aborted == true.
  {
    ASSERT_TRUE(client->Set(watch_key, "v1")
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    auto tx_or = client->BeginTransaction().Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(tx_or.ok()) << tx_or.status();
    const std::vector<Key> wkeys = {watch_key.key()};
    ASSERT_TRUE((*tx_or)->Watch(wkeys).Await(absl::Now() + absl::Seconds(2)).ok());
    // Mutate watched key outside the transaction.
    ASSERT_TRUE(client->Set(watch_key, "v2-conflict")
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    ASSERT_TRUE((*tx_or)->Multi().Await(absl::Now() + absl::Seconds(2)).ok());
    ASSERT_TRUE((*tx_or)
                    ->Queue(Set(watch_key, "v3-should-abort"))
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    auto exec_or = (*tx_or)->Exec().Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(exec_or.ok()) << exec_or.status();
    EXPECT_TRUE(exec_or->aborted);
    EXPECT_FALSE(exec_or->ok());
    auto after = client->Get(watch_key).Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(after.ok());
    EXPECT_EQ(*after, "v2-conflict");
  }

  // 7c. Nested EXEC error preserved at exact index while sibling succeeds.
  {
    ASSERT_TRUE(client->Set(str_key, "not-an-integer")
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    auto tx_or = client->BeginTransaction().Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(tx_or.ok()) << tx_or.status();
    ASSERT_TRUE((*tx_or)->Multi().Await(absl::Now() + absl::Seconds(2)).ok());
    ASSERT_TRUE((*tx_or)
                    ->Queue(Increment(CounterKey(str_key.key()), 1))
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    ASSERT_TRUE((*tx_or)
                    ->Queue(Set(ok_key, "sibling-survived"))
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    auto exec_or = (*tx_or)->Exec().Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(exec_or.ok()) << exec_or.status();
    EXPECT_FALSE(exec_or->aborted);
    EXPECT_FALSE(exec_or->ok());
    ASSERT_EQ(exec_or->results.size(), 2U);
    EXPECT_FALSE(exec_or->results[0].ok());
    EXPECT_TRUE(exec_or->results[1].ok()) << exec_or->results[1].status();
    auto sibling = client->Get(ok_key).Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(sibling.ok());
    EXPECT_EQ(*sibling, "sibling-survived");
  }
}

TEST(RedisClientTest, Defect7BlockingLeaseIsolationAndTimeoutRetirement) {
  auto base_opts = LiveRedisOptions("a11-blocking-test", absl::Seconds(5));
  ASSERT_TRUE(base_opts.ok()) << base_opts.status();
  base_opts->max_blocking_connections = 1;

  auto client_or = Client::CreateShared(*base_opts);
  ASSERT_TRUE(client_or.ok()) << client_or.status();
  const std::shared_ptr<Client>& client = *client_or;
  if (!client->Ready().Await(absl::Now() + absl::Seconds(2)).ok()) {
    GTEST_SKIP() << "Redis is unavailable";
  }
  KeyCleanup cleanup(client);

  const std::string prefix = UniquePrefix();
  const ListKey<std::string> list_key(prefix + ":blist");
  const StringKey<std::string> probe_key(prefix + ":probe");
  cleanup.Track(list_key.key());
  cleanup.Track(probe_key.key());
  ASSERT_TRUE(client->Set(probe_key, "fast-path")
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());

  // 7d. ExecuteBlocking(BLPOP) runs on isolated connection while 20 ordinary
  // GETs finish immediately on the shared connection, then RPUSH unblocks it.
  auto blocking_fut = client->ExecuteBlocking(BLPop(list_key, absl::Seconds(3)),
                                              absl::Now() + absl::Seconds(4));
  absl::SleepFor(absl::Milliseconds(25));

  const absl::Time t0 = absl::Now();
  for (int i = 0; i < 20; ++i) {
    auto got = client->Get(probe_key).Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(got.ok()) << got.status();
    ASSERT_EQ(*got, "fast-path");
  }
  EXPECT_LT(absl::Now() - t0, absl::Milliseconds(1000))
      << "Ordinary GETs were blocked behind BLPOP!";

  auto pushed = client->Execute(RPush(list_key, std::string("unblocked-item")))
                    .Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(pushed.ok()) << pushed.status();

  auto popped = blocking_fut.Await(absl::Now() + absl::Seconds(3));
  ASSERT_TRUE(popped.ok()) << popped.status();
  ASSERT_TRUE(popped->has_value());
  EXPECT_EQ((*popped)->key, list_key.bytes());
  EXPECT_EQ((*popped)->value, "unblocked-item");

  // 7e. Timeout on BlockingLease retires the connection cleanly and returns the
  // single pool slot (max_blocking_connections == 1) to the next caller.
  {
    auto lease_or =
        client->AcquireBlocking(absl::Now() + absl::Seconds(2)).Await();
    ASSERT_TRUE(lease_or.ok()) << lease_or.status();
    auto timed_out =
        (*lease_or)
            ->Execute(BLPop(list_key, absl::Seconds(5)),
                      absl::Now() + absl::Milliseconds(60))
            .Await(absl::Now() + absl::Seconds(2));
    ASSERT_FALSE(timed_out.ok());
    EXPECT_TRUE(absl::IsDeadlineExceeded(timed_out.status()))
        << timed_out.status();
    (*lease_or)->Release();
  }

  // Cancellation on BlockingLease also retires cleanly.
  {
    auto lease_or =
        client->AcquireBlocking(absl::Now() + absl::Seconds(2)).Await();
    ASSERT_TRUE(lease_or.ok()) << lease_or.status();
    auto fut = (*lease_or)->Execute(BLPop(list_key, absl::Seconds(5)),
                                    absl::Now() + absl::Seconds(6));
    absl::SleepFor(absl::Milliseconds(25));
    ASSERT_TRUE(fut.Cancel().ok());
    auto cancelled = fut.Await(absl::Now() + absl::Seconds(2));
    EXPECT_TRUE(absl::IsCancelled(cancelled.status())) << cancelled.status();
    (*lease_or)->Release();
  }

  // Next AcquireBlocking succeeds on the single slot and pops cleanly.
  {
    auto lease_or =
        client->AcquireBlocking(absl::Now() + absl::Seconds(2)).Await();
    ASSERT_TRUE(lease_or.ok()) << lease_or.status();
    ASSERT_TRUE(client->Execute(RPush(list_key, std::string("after-retire")))
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
    auto popped2 = (*lease_or)
                       ->Execute(BLPop(list_key, absl::Seconds(2)),
                                 absl::Now() + absl::Seconds(3))
                       .Await();
    ASSERT_TRUE(popped2.ok()) << popped2.status();
    ASSERT_TRUE(popped2->has_value());
    EXPECT_EQ((*popped2)->value, "after-retire");
    (*lease_or)->Release();
  }

  (void)client->Close();
}

// ============================================================================
// 7. Defect #8 (Binary Safety — NUL, CRLF, Non-UTF-8, Empty vs Missing)
// ============================================================================

TEST(RedisClientTest, Defect8BinarySafetyThroughTypedGetSetAndPubSub) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  KeyCleanup cleanup(client);

  const std::string prefix = UniquePrefix();
  const StringKey<std::string> missing_key(prefix + ":missing");
  const StringKey<std::string> empty_key(prefix + ":empty");
  const StringKey<Bytes> bin_key(prefix + ":bin");
  cleanup.Track(missing_key.key());
  cleanup.Track(empty_key.key());
  cleanup.Track(bin_key.key());

  // Missing key -> std::nullopt; empty string "" -> optional("")!
  auto missing_res =
      client->Get(missing_key).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(missing_res.ok()) << missing_res.status();
  EXPECT_FALSE(missing_res->has_value());

  ASSERT_TRUE(client->Set(empty_key, std::string(""))
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto empty_res = client->Get(empty_key).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(empty_res.ok()) << empty_res.status();
  ASSERT_TRUE(empty_res->has_value());
  EXPECT_EQ(**empty_res, "");

  // NUL bytes + CRLF + non-UTF-8 high bytes.
  const std::string nasty_bytes("\x00\x80\xFF\xFE\r\n+OK\r\n$3\r\nfoo\x00\x7F",
                                18);
  ASSERT_TRUE(client->Set(bin_key, Bytes{nasty_bytes})
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto got_bin = client->Get(bin_key).Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(got_bin.ok()) << got_bin.status();
  ASSERT_TRUE(got_bin->has_value());
  EXPECT_EQ((*got_bin)->data, nasty_bytes);

  // Pub/Sub binary safety (including OnMessage payload delivery).
  auto ch_or = Channel::Create(prefix + ":bin-ch");
  ASSERT_TRUE(ch_or.ok());
  a11::Promise<std::string> received_p;
  a11::Future<std::string> received_f = received_p.future();

  auto sub_or =
      client
          ->Subscribe(*ch_or,
                      [&](std::string payload) {
                        received_p.SetValue(std::move(payload)).IgnoreError();
                      })
          .Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(sub_or.ok()) << sub_or.status();
  ASSERT_TRUE(client->Publish(*ch_or, nasty_bytes)
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto pubsub_got = received_f.Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(pubsub_got.ok()) << pubsub_got.status();
  EXPECT_EQ(*pubsub_got, nasty_bytes);
}

// ============================================================================
// 8. KeySlot, Namespace, Typed Commands, Custom ADL Codec, TrustedScript,
//    and Pipeline
// ============================================================================

TEST(RedisKeyAndCodecTest, KeySlotVectorsNamespaceAndHashTags) {
  // Known Redis Cluster CRC16-CCITT (XMODEM) test vector:
  // CRC16("123456789") = 0x31C3, 0x31C3 & 0x3FFF = 12739.
  EXPECT_EQ(KeySlot("123456789"), 12739U);
  EXPECT_EQ(KeySlot("{user1000}.following"), KeySlot("{user1000}.followers"));
  EXPECT_EQ(KeySlot("{user1000}.following"), KeySlot("user1000"));
  // Empty braces `{}` do NOT form a hash tag; the full key is hashed instead.
  EXPECT_NE(KeySlot("{}foo"), KeySlot("foo"));
  EXPECT_NE(KeySlot("foo{}{bar}"), KeySlot("bar"));
  // First non-empty brace pair wins.
  EXPECT_EQ(KeySlot("foo{bar}{baz}"), KeySlot("bar"));

  // Namespace & HashTag validation and co-location.
  EXPECT_TRUE(absl::IsInvalidArgument(Namespace::Create("bad{ns}").status()));
  EXPECT_TRUE(absl::IsInvalidArgument(HashTag::Create("").status()));
  EXPECT_TRUE(absl::IsInvalidArgument(HashTag::Create("bad}tag").status()));

  auto ns_or = Namespace::Create("app:");
  ASSERT_TRUE(ns_or.ok());
  auto child_or = ns_or->Child("v1");
  ASSERT_TRUE(child_or.ok());
  auto tag_or = HashTag::Create("tenant-42");
  ASSERT_TRUE(tag_or.ok());

  auto k1 = child_or->MakeTaggedKey(*tag_or, "profile");
  auto k2 = child_or->MakeTaggedKey(*tag_or, "settings");
  ASSERT_TRUE(k1.ok() && k2.ok());
  EXPECT_EQ(k1->str(), "app:v1:{tenant-42}:profile");
  EXPECT_EQ(k1->slot(), k2->slot());
  EXPECT_EQ(k1->slot(), KeySlot("tenant-42"));
}

TEST(RedisClientTest, TypedCommandsCustomAdlCodecTrustedScriptAndPipeline) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  KeyCleanup cleanup(client);

  auto ns_or = Namespace::Create(UniquePrefix() + ":");
  ASSERT_TRUE(ns_or.ok());

  // Typed keys across all families.
  auto str_i64 = *ns_or->String<std::int64_t>("num");
  auto counter = *ns_or->Counter("cnt");
  auto hash = *ns_or->Hash<std::string, std::int64_t>("hash");
  auto set_k = *ns_or->Set<std::string>("set");
  auto zset_k = *ns_or->SortedSet<std::string>("zset");
  auto list_k = *ns_or->List<std::string>("list");
  auto stream_k = *ns_or->Stream("stream");
  auto point_k = *ns_or->String<a11_redis_custom_codec_test::GeoPoint>("point");

  cleanup.Track(str_i64.key());
  cleanup.Track(counter.key());
  cleanup.Track(hash.key());
  cleanup.Track(set_k.key());
  cleanup.Track(zset_k.key());
  cleanup.Track(list_k.key());
  cleanup.Track(stream_k.key());
  cleanup.Track(point_k.key());

  const absl::Time dl = absl::Now() + absl::Seconds(5);

  // StringKey<int64_t> + SetOptions (NX / XX).
  auto set1 = client->Set(str_i64, std::int64_t{12345}, IfNotExists(), dl).Await();
  ASSERT_TRUE(set1.ok()) << set1.status();
  EXPECT_TRUE(set1->applied);
  auto set_nx_fail =
      client->Set(str_i64, std::int64_t{999}, IfNotExists(), dl).Await();
  ASSERT_TRUE(set_nx_fail.ok());
  EXPECT_FALSE(set_nx_fail->applied);
  auto got_i64 = client->Get(str_i64, dl).Await();
  ASSERT_TRUE(got_i64.ok());
  EXPECT_EQ(*got_i64, std::int64_t{12345});

  // CounterKey.
  EXPECT_EQ(*client->Increment(counter, 10, dl).Await(), 10);
  EXPECT_EQ(*client->Execute(Decrement(counter, 3), dl).Await(), 7);

  // HashKey<string, int64_t>.
  EXPECT_EQ(*client->Execute(HSet(hash, std::string("a"), std::int64_t{5}), dl)
                 .Await(),
            1);
  EXPECT_EQ(*client->Execute(HIncrBy(hash, std::string("a"), 2), dl).Await(), 7);
  EXPECT_EQ(*client->Execute(HGet(hash, std::string("a")), dl).Await(),
            std::int64_t{7});
  auto all_h = client->Execute(HGetAll(hash), dl).Await();
  ASSERT_TRUE(all_h.ok());
  ASSERT_EQ(all_h->size(), 1U);
  EXPECT_EQ((*all_h)[0].first, "a");
  EXPECT_EQ((*all_h)[0].second, 7);

  // SetKey.
  EXPECT_EQ(*client->Execute(SAdd(set_k, std::string("m1")), dl).Await(), 1);
  EXPECT_EQ(*client->Execute(SAdd(set_k, std::string("m2")), dl).Await(), 1);
  auto members = client->Members(set_k, dl).Await();
  ASSERT_TRUE(members.ok());
  EXPECT_EQ(members->size(), 2U);

  // SortedSetKey.
  EXPECT_EQ(*client->Execute(ZAdd(zset_k, 1.5, std::string("lo")), dl).Await(),
            1);
  EXPECT_EQ(*client->Execute(ZAdd(zset_k, 9.5, std::string("hi")), dl).Await(),
            1);
  auto zr = client->Execute(ZRange(zset_k, 0, -1), dl).Await();
  ASSERT_TRUE(zr.ok());
  EXPECT_EQ(*zr, (std::vector<std::string>{"lo", "hi"}));
  EXPECT_EQ(*client->Execute(ZCard(zset_k), dl).Await(), 2);

  // ListKey.
  EXPECT_EQ(*client->Execute(RPush(list_k, std::string("first")), dl).Await(),
            1);
  EXPECT_EQ(*client->Execute(RPush(list_k, std::string("second")), dl).Await(),
            2);
  EXPECT_EQ(*client->Execute(LLen(list_k), dl).Await(), 2);
  EXPECT_EQ(*client->Execute(LPop(list_k), dl).Await(), "first");

  // StreamKey.
  const std::pair<std::string, std::string> field{"k", "v"};
  auto sid =
      client->Execute(XAdd(stream_k, absl::MakeConstSpan(&field, 1)), dl).Await();
  ASSERT_TRUE(sid.ok()) << sid.status();
  EXPECT_EQ(*client->Execute(XLen(stream_k), dl).Await(), 1);

  // Custom ADL Codec round-trip.
  const a11_redis_custom_codec_test::GeoPoint orig{
      .x = -42, .y = 9001, .label = "station:north"};
  ASSERT_TRUE(client->Set(point_k, orig, {}, dl).Await().ok());
  auto decoded_pt = client->Get(point_k, dl).Await();
  ASSERT_TRUE(decoded_pt.ok()) << decoded_pt.status();
  ASSERT_TRUE(decoded_pt->has_value());
  EXPECT_EQ(**decoded_pt, orig);

  // TrustedScript::FromLiteral + SCRIPT FLUSH -> transparent NOSCRIPT -> EVAL
  // fallback, then EVALSHA cache hit on second call!
  const TrustedScript script = TrustedScript::FromLiteral<R"lua(
local prev = redis.call('GET', KEYS[1]) or 'none'
redis.call('SET', KEYS[1], ARGV[1])
return prev
)lua">(TrustedScript::Spec{
      .name = "test.swap_value",
      .replay_policy = ReplayPolicy::kSafeBeforeExecution,
      .read_only = false,
      .expected_key_count = 1,
  });

  auto script_k = *ns_or->MakeKey({"script-key"});
  cleanup.Track(script_k);
  ASSERT_TRUE(client->Command({"SCRIPT", "FLUSH"}, dl).Await().ok());
  const std::uint64_t misses_before = client->Metrics().script_misses;

  const std::string sk_str = script_k.str();
  auto r1 = client
                ->ExecuteScript(script, absl::MakeConstSpan(&sk_str, 1),
                                {"val-1"}, dl)
                .Await();
  ASSERT_TRUE(r1.ok()) << r1.status();
  EXPECT_EQ(*r1->AsString(), "none");
  const std::uint64_t misses_after_first = client->Metrics().script_misses;
  EXPECT_EQ(misses_after_first, misses_before + 1);

  auto r2 = client
                ->ExecuteScript(script, absl::MakeConstSpan(&sk_str, 1),
                                {"val-2"}, dl)
                .Await();
  ASSERT_TRUE(r2.ok()) << r2.status();
  EXPECT_EQ(*r2->AsString(), "val-1");
  // Second call hit EVALSHA directly with no additional script miss!
  EXPECT_EQ(client->Metrics().script_misses, misses_after_first);

  // ApprovedScriptRegistry seal enforcement.
  ApprovedScriptRegistry registry;
  ASSERT_TRUE(registry.Register("echo_arg", "return ARGV[1]").ok());
  registry.Seal();
  EXPECT_TRUE(absl::IsPermissionDenied(
      registry.Register("late", "return 1")));
  auto looked_up = registry.Lookup("echo_arg");
  ASSERT_TRUE(looked_up.ok());
  EXPECT_EQ(looked_up->provenance(), ScriptProvenance::kApprovedRegistry);

  // Pipeline batching with an embedded Redis error not poisoning siblings!
  auto pipe_num = *ns_or->String<std::string>("pipe-num");
  auto pipe_str = *ns_or->String<std::string>("pipe-str");
  cleanup.Track(pipe_num.key());
  cleanup.Track(pipe_str.key());

  Pipeline pipe;
  pipe.Add(Set(pipe_num, "10"));
  pipe.Add(Set(pipe_str, "not-an-integer"));
  pipe.Add(Increment(CounterKey(pipe_num.key()), 5));
  pipe.Add(Increment(CounterKey(pipe_str.key()), 1));  // Embedded Redis error!
  pipe.Add(Get(pipe_num));
  pipe.Add(Get(pipe_str));

  auto pipe_res = client->ExecutePipeline(std::move(pipe), dl).Await();
  ASSERT_TRUE(pipe_res.ok()) << pipe_res.status();
  ASSERT_EQ(pipe_res->size(), 6U);
  EXPECT_TRUE((*pipe_res)[0].ok());
  EXPECT_TRUE((*pipe_res)[1].ok());
  ASSERT_TRUE((*pipe_res)[2].ok());
  EXPECT_EQ(*(*pipe_res)[2]->AsInteger(), 15);
  EXPECT_FALSE((*pipe_res)[3].ok()) << "INCR on non-integer should fail";
  ASSERT_TRUE((*pipe_res)[4].ok());
  EXPECT_EQ(*(*pipe_res)[4]->AsString(), "15");
  ASSERT_TRUE((*pipe_res)[5].ok());
  EXPECT_EQ(*(*pipe_res)[5]->AsString(), "not-an-integer");
}

// ============================================================================
// 9. Cluster Routing (MOVED, ASK + ASKING, & Cross-Slot Validation)
// ============================================================================

TEST(RedisClientTest, ClusterMovedAskRedirectsAndCrossSlotValidation) {
  auto live_opts = LiveRedisOptions("a11-cluster-verify", absl::Seconds(3));
  ASSERT_TRUE(live_opts.ok()) << live_opts.status();
  auto verify_client_or = ConnectForTest();
  if (!verify_client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << verify_client_or.status();
  }
  const std::shared_ptr<Client>& verify_client = *verify_client_or;
  KeyCleanup cleanup(verify_client);

  const std::string prefix = UniquePrefix();
  const StringKey<std::string> moved_key(prefix + ":moved-key");
  const StringKey<std::string> ask_key(prefix + ":ask-key");
  cleanup.Track(moved_key.key());

  // 9a. MOVED redirect -> redirects to live Redis on 127.0.0.1:<live_port>,
  // caches the slot, and serves subsequent GET directly from live Redis!
  std::atomic<int> moved_hits{0};
  MockRespServer moved_router(
      [&](int, const std::vector<std::string>& cmd) -> std::optional<std::string> {
        const std::string upper = absl::AsciiStrToUpper(cmd[0]);
        if (upper == "CLIENT") return "+OK\r\n";
        if (upper == "CLUSTER") return "*0\r\n";
        if (upper == "PING") return "+PONG\r\n";
        if ((upper == "SET" || upper == "GET") && cmd.size() >= 2) {
          moved_hits.fetch_add(1, std::memory_order_relaxed);
          const std::uint16_t slot = KeySlot(cmd[1]);
          return absl::StrCat("-MOVED ", slot, " ", live_opts->host, ":",
                              live_opts->port, "\r\n");
        }
        return "+OK\r\n";
      });
  ASSERT_TRUE(moved_router.ok());

  {
    ClientOptions opts;
    opts.host = "127.0.0.1";
    opts.port = moved_router.port();
    opts.enable_cluster = true;
    opts.connect_timeout = absl::Seconds(2);
    opts.command_timeout = absl::Seconds(3);
    opts.auto_reconnect = false;

    auto client_or = Client::CreateShared(opts);
    ASSERT_TRUE(client_or.ok()) << client_or.status();
    const std::shared_ptr<Client>& c = *client_or;
    ASSERT_TRUE(c->Ready().Await(absl::Now() + absl::Seconds(2)).ok());

    auto set_res =
        c->Set(moved_key, "redirected-value").Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(set_res.ok()) << set_res.status();
    EXPECT_TRUE(set_res->applied);
    EXPECT_GE(c->Metrics().cluster_redirects, 1U);

    const int hits_after_set = moved_hits.load(std::memory_order_relaxed);
    auto get_res = c->Get(moved_key).Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(get_res.ok()) << get_res.status();
    EXPECT_EQ(*get_res, "redirected-value");
    // Because MOVED cached the slot owner, GET routed directly to live Redis!
    EXPECT_EQ(moved_hits.load(std::memory_order_relaxed), hits_after_set);

    // 9b. Cross-slot validation rejects multi-key command across different
    // slots client-side (kNotSubmitted), while same-hash-tag keys succeed!
    const std::string slot_a = prefix + ":{tagA}:k1";
    const std::string slot_b = prefix + ":{tagB}:k2";
    ASSERT_NE(KeySlot(slot_a), KeySlot(slot_b));
    auto cross_slot = c->Command({"MGET", slot_a, slot_b})
                          .Await(absl::Now() + absl::Seconds(2));
    ASSERT_FALSE(cross_slot.ok());
    EXPECT_TRUE(absl::IsInvalidArgument(cross_slot.status()))
        << cross_slot.status();
    EXPECT_EQ(GetDispatchState(cross_slot.status()),
              DispatchState::kNotSubmitted);

    const std::string same_a = prefix + ":{sameTag}:k1";
    const std::string same_b = prefix + ":{sameTag}:k2";
    ASSERT_EQ(KeySlot(same_a), KeySlot(same_b));
    auto same_slot = c->Command({"MGET", same_a, same_b})
                         .Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(same_slot.ok()) << same_slot.status();

    (void)c->Close();
  }

  // 9c. ASK redirect -> verifies ASKING is sent immediately before replayed
  // command on target node!
  std::mutex ask_mu;
  std::map<int, bool> conn_saw_asking;
  std::atomic<int> asking_verified_count{0};

  MockRespServer ask_target(
      [&](int conn_id,
          const std::vector<std::string>& cmd) -> std::optional<std::string> {
        const std::string upper = absl::AsciiStrToUpper(cmd[0]);
        if (upper == "CLIENT") return "+OK\r\n";
        if (upper == "PING") return "+PONG\r\n";
        if (upper == "ASKING") {
          std::lock_guard<std::mutex> lock(ask_mu);
          conn_saw_asking[conn_id] = true;
          return "+OK\r\n";
        }
        if (upper == "GET") {
          bool saw_asking = false;
          {
            std::lock_guard<std::mutex> lock(ask_mu);
            saw_asking = conn_saw_asking[conn_id];
            conn_saw_asking[conn_id] = false;
          }
          if (!saw_asking) {
            return "-ERR missing ASKING before ASK-redirected command\r\n";
          }
          asking_verified_count.fetch_add(1, std::memory_order_relaxed);
          return "$12\r\nask-verified\r\n";
        }
        return "+OK\r\n";
      });
  ASSERT_TRUE(ask_target.ok());

  MockRespServer ask_router(
      [&](int, const std::vector<std::string>& cmd) -> std::optional<std::string> {
        const std::string upper = absl::AsciiStrToUpper(cmd[0]);
        if (upper == "CLIENT") return "+OK\r\n";
        if (upper == "CLUSTER") return "*0\r\n";
        if (upper == "PING") return "+PONG\r\n";
        if (upper == "GET" && cmd.size() >= 2) {
          const std::uint16_t slot = KeySlot(cmd[1]);
          return absl::StrCat("-ASK ", slot, " 127.0.0.1:", ask_target.port(),
                              "\r\n");
        }
        return "+OK\r\n";
      });
  ASSERT_TRUE(ask_router.ok());

  {
    ClientOptions opts;
    opts.host = "127.0.0.1";
    opts.port = ask_router.port();
    opts.enable_cluster = true;
    opts.connect_timeout = absl::Seconds(2);
    opts.command_timeout = absl::Seconds(3);
    opts.auto_reconnect = false;

    auto client_or = Client::CreateShared(opts);
    ASSERT_TRUE(client_or.ok()) << client_or.status();
    const std::shared_ptr<Client>& c = *client_or;
    ASSERT_TRUE(c->Ready().Await(absl::Now() + absl::Seconds(2)).ok());

    auto got = c->Get(ask_key).Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(got.ok()) << got.status();
    EXPECT_EQ(*got, "ask-verified");
    EXPECT_EQ(asking_verified_count.load(std::memory_order_relaxed), 1);
    EXPECT_GE(c->Metrics().cluster_redirects, 1U);
    (void)c->Close();
  }
}

// ============================================================================
// 10. Reconnect & Pub/Sub Gap Recovery
// ============================================================================

TEST(RedisClientTest, ReconnectAndPubSubGapRecovery) {
  auto live_opts = LiveRedisOptions("a11-reconnect-check", absl::Seconds(3));
  ASSERT_TRUE(live_opts.ok()) << live_opts.status();
  auto check = ConnectForTest();
  if (!check.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << check.status();
  }

  TcpProxyServer proxy(live_opts->host, live_opts->port);
  ASSERT_TRUE(proxy.ok());

  ClientOptions opts = *live_opts;
  opts.host = "127.0.0.1";
  opts.port = proxy.port();
  opts.auto_reconnect = true;
  opts.reconnect_initial_delay = absl::Milliseconds(20);
  opts.reconnect_max_delay = absl::Milliseconds(100);
  opts.connect_timeout = absl::Seconds(2);
  opts.command_timeout = absl::Seconds(5);

  auto client_or = Client::CreateShared(opts);
  ASSERT_TRUE(client_or.ok()) << client_or.status();
  const std::shared_ptr<Client>& client = *client_or;
  ASSERT_TRUE(client->Ready().Await(absl::Now() + absl::Seconds(3)).ok());

  const std::string channel = UniquePrefix() + ":gap-ch";
  auto sub_or = client->Subscribe(channel).Await(absl::Now() + absl::Seconds(3));
  ASSERT_TRUE(sub_or.ok()) << sub_or.status();
  const std::shared_ptr<Subscription>& sub = *sub_or;
  EXPECT_EQ(sub->reconnect_epoch(), 0U);

  const std::uint64_t g0 = sub->generation();
  ASSERT_TRUE(client->Command({"PUBLISH", channel, "before-drop"})
                  .Await(absl::Now() + absl::Seconds(2))
                  .ok());
  auto g1 = sub->Wait(g0, absl::Now() + absl::Seconds(2)).Await();
  ASSERT_TRUE(g1.ok()) << g1.status();

  // Start waiting on subscription, then drop all TCP connections mid-flight.
  auto gap_wait = sub->Wait(*g1, absl::Now() + absl::Seconds(5));
  proxy.DropAllActiveConnections();

  // Auto-reconnect must restore Pub/Sub, increment reconnect_epoch(), and wake
  // Wait() so consumers know to refresh authoritative state!
  auto g_after_gap = gap_wait.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(g_after_gap.ok()) << g_after_gap.status();
  EXPECT_GT(*g_after_gap, *g1);
  EXPECT_GE(sub->reconnect_epoch(), 1U);
  EXPECT_GE(client->Metrics().reconnects, 1U);
  EXPECT_GE(client->Metrics().pubsub_gaps, 1U);

  // Ordinary commands resume cleanly after reconnect.
  auto ping = client->Ping().Await(absl::Now() + absl::Seconds(3));
  ASSERT_TRUE(ping.ok()) << ping.status();
  EXPECT_EQ(*ping, "PONG");

  // Publishing a new message on the restored subscription delivers cleanly.
  ASSERT_TRUE(client->Command({"PUBLISH", channel, "after-reconnect"})
                  .Await(absl::Now() + absl::Seconds(3))
                  .ok());
  auto g_after_msg =
      sub->Wait(*g_after_gap, absl::Now() + absl::Seconds(3)).Await();
  ASSERT_TRUE(g_after_msg.ok()) << g_after_msg.status();
  EXPECT_GT(*g_after_msg, *g_after_gap);

  (void)client->Close();
}

// ============================================================================
// 11. Distributed Primitives
// ============================================================================

TEST(RedisPrimitivesTest, ReliableStreamAndSimpleListQueue) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  KeyCleanup cleanup(client);

  auto ns_or = Namespace::Create(UniquePrefix() + ":");
  ASSERT_TRUE(ns_or.ok());
  const absl::Time dl = absl::Now() + absl::Seconds(5);

  // ReliableStream: EnsureGroup, Enqueue, Receive, ReclaimIdle, Ack.
  auto sk = *ns_or->Stream("jobs");
  cleanup.Track(sk.key());
  ReliableStream<std::string> consumer1(client, sk, "workers", "c1");
  ReliableStream<std::string> consumer2(client, sk, "workers", "c2");

  ASSERT_TRUE(consumer1.EnsureGroup(dl).Await().ok());
  auto id1 = consumer1.Enqueue("job-1", std::nullopt, dl).Await();
  auto id2 = consumer1.Enqueue("job-2", std::nullopt, dl).Await();
  ASSERT_TRUE(id1.ok() && id2.ok());

  auto batch = consumer1.Receive(absl::Milliseconds(500), 2, dl).Await();
  ASSERT_TRUE(batch.ok()) << batch.status();
  ASSERT_EQ(batch->size(), 2U);
  EXPECT_EQ((*batch)[0].payload, "job-1");
  EXPECT_EQ((*batch)[1].payload, "job-2");

  // Ack job-1, leave job-2 unacked so consumer2 can reclaim it via XAUTOCLAIM.
  auto acked = consumer1.Ack((*batch)[0].id, dl).Await();
  ASSERT_TRUE(acked.ok());
  EXPECT_EQ(*acked, 1);

  absl::SleepFor(absl::Milliseconds(40));
  auto reclaimed =
      consumer2.ReclaimIdle(absl::Milliseconds(10), 10, dl).Await();
  ASSERT_TRUE(reclaimed.ok()) << reclaimed.status();
  ASSERT_EQ(reclaimed->size(), 1U);
  EXPECT_EQ((*reclaimed)[0].id, (*batch)[1].id);
  EXPECT_EQ((*reclaimed)[0].payload, "job-2");
  ASSERT_TRUE(consumer2.Ack((*reclaimed)[0].id, dl).Await().ok());

  // SimpleListQueue: Push, TryPop, empty TryPop, BlockingPop.
  auto lk = *ns_or->List<std::string>("fifo");
  cleanup.Track(lk.key());
  SimpleListQueue<std::string> queue(client, lk);
  EXPECT_FALSE((*queue.TryPop(dl).Await()).has_value());
  ASSERT_TRUE(queue.Push("item-a", dl).Await().ok());
  EXPECT_EQ(*queue.TryPop(dl).Await(), "item-a");

  auto bpop = queue.BlockingPop(absl::Seconds(2), dl);
  absl::SleepFor(absl::Milliseconds(20));
  ASSERT_TRUE(queue.Push("item-b", dl).Await().ok());
  auto bpop_res = bpop.Await();
  ASSERT_TRUE(bpop_res.ok()) << bpop_res.status();
  ASSERT_TRUE(bpop_res->has_value());
  EXPECT_EQ((*bpop_res)->value, "item-b");
}

TEST(RedisPrimitivesTest, DistributedLeaseAndSemaphore) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  KeyCleanup cleanup(client);

  auto ns_or = Namespace::Create(UniquePrefix() + ":");
  ASSERT_TRUE(ns_or.ok());
  auto tag = *HashTag::Create("res-1");
  auto lock_k = *ns_or->MakeTaggedKey(tag, "lock");
  auto fence_k = *ns_or->MakeTaggedKey(tag, "fence");
  auto sem_k = *ns_or->MakeKey({"sem"});
  cleanup.Track(lock_k);
  cleanup.Track(fence_k);
  cleanup.Track(sem_k);

  const absl::Time dl = absl::Now() + absl::Seconds(5);

  // DistributedLease: acquire, contention -> nullopt, renew, monotonic fencing
  // token, owner-checked release.
  DistributedLease lease(client, lock_k, fence_k);
  auto tok1_or = lease.TryAcquire("owner-1", absl::Seconds(5), dl).Await();
  ASSERT_TRUE(tok1_or.ok()) << tok1_or.status();
  ASSERT_TRUE(tok1_or->has_value());
  const LeaseToken tok1 = **tok1_or;
  EXPECT_EQ(tok1.owner_id, "owner-1");
  EXPECT_GE(tok1.fencing_token, 1);

  // Contention returns std::nullopt.
  auto contended = lease.TryAcquire("owner-2", absl::Seconds(5), dl).Await();
  ASSERT_TRUE(contended.ok());
  EXPECT_FALSE(contended->has_value());

  // Renew: valid owner succeeds, wrong owner fails.
  EXPECT_TRUE(*lease.Renew(tok1, absl::Seconds(5), dl).Await());
  const LeaseToken wrong_owner{.owner_id = "impostor",
                               .fencing_token = tok1.fencing_token};
  EXPECT_FALSE(*lease.Renew(wrong_owner, absl::Seconds(5), dl).Await());
  EXPECT_FALSE(*lease.Release(wrong_owner, dl).Await());
  EXPECT_TRUE(*lease.Release(tok1, dl).Await());

  // Re-acquire produces strictly larger fencing token.
  auto tok2_or = lease.TryAcquire("owner-2", absl::Seconds(5), dl).Await();
  ASSERT_TRUE(tok2_or.ok());
  ASSERT_TRUE(tok2_or->has_value());
  EXPECT_GT((*tok2_or)->fencing_token, tok1.fencing_token);
  EXPECT_TRUE(*lease.Release(**tok2_or, dl).Await());

  // DistributedSemaphore: capacity limit, renew, release.
  DistributedSemaphore sem(client, sem_k, /*capacity=*/2);
  EXPECT_TRUE(*sem.TryAcquire("p1", absl::Seconds(5), dl).Await());
  EXPECT_TRUE(*sem.TryAcquire("p2", absl::Seconds(5), dl).Await());
  EXPECT_FALSE(*sem.TryAcquire("p3", absl::Seconds(5), dl).Await());
  EXPECT_TRUE(*sem.Renew("p1", absl::Seconds(5), dl).Await());
  EXPECT_FALSE(*sem.Renew("p3", absl::Seconds(5), dl).Await());
  EXPECT_TRUE(*sem.Release("p1", dl).Await());
  EXPECT_TRUE(*sem.TryAcquire("p3", absl::Seconds(5), dl).Await());
  EXPECT_TRUE(*sem.Release("p2", dl).Await());
  EXPECT_TRUE(*sem.Release("p3", dl).Await());
}

TEST(RedisPrimitivesTest, TypedCacheSingleFlightCounterMapGcraAndIdempotency) {
  auto client_or = ConnectForTest();
  if (!client_or.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << client_or.status();
  }
  const std::shared_ptr<Client>& client = *client_or;
  KeyCleanup cleanup(client);

  auto ns_or = Namespace::Create(UniquePrefix() + ":");
  ASSERT_TRUE(ns_or.ok());
  const absl::Time dl = absl::Now() + absl::Seconds(5);

  // TypedCache single-flight GetOrLoad: 8 concurrent callers invoke loader
  // strictly ONCE!
  {
    auto cache_ns = *ns_or->Child("cache");
    auto item_key = *cache_ns.MakeKey({"hot-item"});
    cleanup.Track(item_key);

    TypedCache<std::string> cache(client, cache_ns, absl::Seconds(30));
    std::atomic<int> load_calls{0};

    std::vector<a11::Future<std::string>> callers;
    callers.reserve(8);
    for (int i = 0; i < 8; ++i) {
      callers.push_back(cache.GetOrLoad(
          "hot-item",
          [&]() -> a11::Future<std::string> {
            return a11::Submit<std::string>(
                [&]() -> absl::StatusOr<std::string> {
                  load_calls.fetch_add(1, std::memory_order_acq_rel);
                  absl::SleepFor(absl::Milliseconds(60));
                  return std::string("computed-once");
                },
                {});
          },
          dl));
    }

    for (auto& fut : callers) {
      auto v = fut.Await(dl);
      ASSERT_TRUE(v.ok()) << v.status();
      EXPECT_EQ(*v, "computed-once");
    }
    EXPECT_EQ(load_calls.load(std::memory_order_acquire), 1);

    // FIFO barrier so the async cache Put completes before verifying Get.
    ASSERT_TRUE(client->Ping(dl).Await().ok());
    auto cached = cache.Get("hot-item", dl).Await();
    ASSERT_TRUE(cached.ok());
    EXPECT_EQ(*cached, "computed-once");

    // Invalidate + Pub/Sub notification.
    auto inv_ch = *cache_ns.MakeChannel("inv");
    auto sub = *client->Subscribe(inv_ch, dl).Await();
    const std::uint64_t g0 = sub->generation();
    auto del_n = cache.Invalidate("hot-item", inv_ch, dl).Await();
    ASSERT_TRUE(del_n.ok());
    EXPECT_EQ(*del_n, 1);
    ASSERT_TRUE(sub->Wait(g0, dl).Await().ok());
    EXPECT_FALSE((*cache.Get("hot-item", dl).Await()).has_value());
  }

  // AtomicCounter.
  {
    auto ck = *ns_or->Counter("atomic-cnt");
    cleanup.Track(ck.key());
    AtomicCounter counter(client, ck);
    EXPECT_EQ(*counter.Get(dl).Await(), 0);
    EXPECT_EQ(*counter.Add(5, dl).Await(), 5);
    EXPECT_EQ(*counter.Add(-2, dl).Await(), 3);
    EXPECT_EQ(*counter.Get(dl).Await(), 3);
    EXPECT_TRUE(*counter.Expire(absl::Seconds(10), dl).Await());
  }

  // TypedMap<int64_t>.
  {
    auto mk = *ns_or->Hash<std::string, std::int64_t>("typed-map");
    cleanup.Track(mk.key());
    TypedMap<std::int64_t> map(client, mk);
    EXPECT_FALSE((*map.Get("missing", dl).Await()).has_value());
    EXPECT_EQ(*map.Set("k1", 100, dl).Await(), 1);
    EXPECT_EQ(*map.Set("k2", 200, dl).Await(), 1);
    EXPECT_EQ(*map.Get("k1", dl).Await(), 100);
    auto entries = map.Entries(dl).Await();
    ASSERT_TRUE(entries.ok());
    EXPECT_EQ(entries->size(), 2U);
    EXPECT_EQ(*map.Delete("k1", dl).Await(), 1);
    EXPECT_FALSE((*map.Get("k1", dl).Await()).has_value());
  }

  // GcraRateLimiter: burst allowed, then denied with retry_after > 0.
  {
    auto rk = *ns_or->MakeKey({"gcra"});
    cleanup.Track(rk);
    GcraRateLimiter limiter(client);

    auto d1 = limiter.Check(rk, /*rate_per_sec=*/2.0, /*burst=*/2, 1, dl).Await();
    ASSERT_TRUE(d1.ok()) << d1.status();
    EXPECT_TRUE(d1->allowed);
    EXPECT_EQ(d1->remaining, 1);

    auto d2 = limiter.Check(rk, /*rate_per_sec=*/2.0, /*burst=*/2, 1, dl).Await();
    ASSERT_TRUE(d2.ok()) << d2.status();
    EXPECT_TRUE(d2->allowed);
    EXPECT_EQ(d2->remaining, 0);

    auto d3 = limiter.Check(rk, /*rate_per_sec=*/2.0, /*burst=*/2, 1, dl).Await();
    ASSERT_TRUE(d3.ok()) << d3.status();
    EXPECT_FALSE(d3->allowed);
    EXPECT_GT(d3->retry_after, absl::ZeroDuration());
  }

  // IdempotencyStore: claim -> in_progress -> conflict -> complete -> replay.
  {
    auto idem_ns = *ns_or->Child("idem");
    cleanup.Track(*idem_ns.MakeKey({"op-1"}));
    cleanup.Track(*idem_ns.MakeKey({"op-2"}));
    IdempotencyStore store(client, idem_ns);

    auto c1 = store.TryClaim("op-1", "fp-A", absl::Seconds(10), dl).Await();
    ASSERT_TRUE(c1.ok()) << c1.status();
    EXPECT_EQ(c1->status, IdempotencyStatus::kClaimed);

    auto c2 = store.TryClaim("op-1", "fp-A", absl::Seconds(10), dl).Await();
    ASSERT_TRUE(c2.ok());
    EXPECT_EQ(c2->status, IdempotencyStatus::kInProgress);

    auto c3 = store.TryClaim("op-1", "fp-B", absl::Seconds(10), dl).Await();
    ASSERT_TRUE(c3.ok());
    EXPECT_EQ(c3->status, IdempotencyStatus::kConflict);

    // Wrong fingerprint cannot complete the claim.
    EXPECT_FALSE(*store.Complete("op-1", "fp-B", "bad", absl::Seconds(10), dl)
                      .Await());
    EXPECT_TRUE(
        *store.Complete("op-1", "fp-A", "result-payload-42", absl::Seconds(10), dl)
             .Await());

    // Replay returns cached result payload.
    auto replay = store.TryClaim("op-1", "fp-A", absl::Seconds(10), dl).Await();
    ASSERT_TRUE(replay.ok());
    EXPECT_EQ(replay->status, IdempotencyStatus::kCompleted);
    EXPECT_EQ(replay->result_payload, "result-payload-42");

    // ReleaseClaim allows a fresh claim on op-2.
    auto op2_c1 = store.TryClaim("op-2", "fp-X", absl::Seconds(10), dl).Await();
    ASSERT_TRUE(op2_c1.ok());
    EXPECT_EQ(op2_c1->status, IdempotencyStatus::kClaimed);
    EXPECT_TRUE(*store.ReleaseClaim("op-2", "fp-X", dl).Await());
    auto op2_c2 = store.TryClaim("op-2", "fp-Y", absl::Seconds(10), dl).Await();
    ASSERT_TRUE(op2_c2.ok());
    EXPECT_EQ(op2_c2->status, IdempotencyStatus::kClaimed);
  }
}

}  // namespace
}  // namespace a11::redis
