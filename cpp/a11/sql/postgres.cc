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

#include "a11/sql/postgres.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/ascii.h>
#include <absl/strings/cord.h>
#include <absl/strings/escaping.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/strings/str_split.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <uv.h>

#include "a11/uv/loop.h"

namespace a11::sql {
namespace {

// PostgreSQL built-in type OIDs used for Extended Query Protocol Parse/Bind.
constexpr uint32_t kPgOidUnspecified = 0;
constexpr uint32_t kPgOidBool = 16;
constexpr uint32_t kPgOidBytea = 17;
constexpr uint32_t kPgOidInt8 = 20;
constexpr uint32_t kPgOidFloat8 = 701;
constexpr uint32_t kPgOidTextArray = 1009;
constexpr uint32_t kPgOidUuid = 2950;
constexpr uint32_t kPgOidJsonb = 3802;

constexpr uint32_t kPgSslRequestCode = 80877103;
constexpr uint32_t kPgCancelRequestCode = 80877102;
constexpr size_t kCopyChunkSize = 64 * 1024;
constexpr uint64_t kCancelGraceMs = 2000;

void AppendBe16(std::string* absl_nonnull out, uint16_t v) {
  out->push_back(static_cast<char>((v >> 8) & 0xFFu));
  out->push_back(static_cast<char>(v & 0xFFu));
}

void AppendBe32(std::string* absl_nonnull out, uint32_t v) {
  out->push_back(static_cast<char>((v >> 24) & 0xFFu));
  out->push_back(static_cast<char>((v >> 16) & 0xFFu));
  out->push_back(static_cast<char>((v >> 8) & 0xFFu));
  out->push_back(static_cast<char>(v & 0xFFu));
}

void WriteBe32At(std::string* absl_nonnull out, size_t offset, uint32_t v) {
  (*out)[offset + 0] = static_cast<char>((v >> 24) & 0xFFu);
  (*out)[offset + 1] = static_cast<char>((v >> 16) & 0xFFu);
  (*out)[offset + 2] = static_cast<char>((v >> 8) & 0xFFu);
  (*out)[offset + 3] = static_cast<char>(v & 0xFFu);
}

uint16_t ReadBe16(const char* absl_nonnull p) {
  const uint16_t hi = static_cast<uint16_t>(static_cast<uint8_t>(p[0]));
  const uint16_t lo = static_cast<uint16_t>(static_cast<uint8_t>(p[1]));
  return static_cast<uint16_t>((hi << 8) | lo);
}

uint32_t ReadBe32(const char* absl_nonnull p) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(p[0])) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(p[3]));
}

size_t BeginFramedMessage(std::string* absl_nonnull buf, char type) {
  buf->push_back(type);
  const size_t len_offset = buf->size();
  AppendBe32(buf, 4);
  return len_offset;
}

void EndFramedMessage(std::string* absl_nonnull buf, size_t len_offset) {
  const uint32_t len = static_cast<uint32_t>(buf->size() - len_offset);
  WriteBe32At(buf, len_offset, len);
}

void AppendFramedEmpty(std::string* absl_nonnull buf, char type) {
  buf->push_back(type);
  AppendBe32(buf, 4);
}

std::string FrameMessage(char type, std::string_view payload) {
  std::string out;
  out.reserve(5 + payload.size());
  out.push_back(type);
  AppendBe32(&out, static_cast<uint32_t>(4 + payload.size()));
  out.append(payload.data(), payload.size());
  return out;
}

void AppendFramedMessage(std::string* absl_nonnull out, char type,
                         std::string_view payload) {
  out->push_back(type);
  AppendBe32(out, static_cast<uint32_t>(4 + payload.size()));
  out->append(payload.data(), payload.size());
}

std::string HexEncode(std::string_view data) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(data.size() * 2);
  for (char c : data) {
    const auto b = static_cast<uint8_t>(c);
    out.push_back(kHex[(b >> 4) & 0x0Fu]);
    out.push_back(kHex[b & 0x0Fu]);
  }
  return out;
}

absl::StatusOr<std::string> RandomBytes(size_t count) {
  std::string out(count, '\0');
  if (count > 0 &&
      RAND_bytes(reinterpret_cast<unsigned char*>(out.data()),
                 static_cast<int>(count)) != 1) {
    return absl::InternalError("OpenSSL RAND_bytes failed");
  }
  return out;
}

std::string Sha256Raw(std::string_view data) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int len = 0;
  EVP_Digest(data.data(), data.size(), digest.data(), &len, EVP_sha256(),
             nullptr);
  return std::string(reinterpret_cast<const char*>(digest.data()), len);
}

std::string Md5Hex(std::string_view data) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int len = 0;
  EVP_Digest(data.data(), data.size(), digest.data(), &len, EVP_md5(), nullptr);
  return HexEncode(
      std::string_view(reinterpret_cast<const char*>(digest.data()), len));
}

std::string HmacSha256Raw(std::string_view key, std::string_view data) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> mac{};
  unsigned int len = 0;
  HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
       reinterpret_cast<const unsigned char*>(data.data()), data.size(),
       mac.data(), &len);
  return std::string(reinterpret_cast<const char*>(mac.data()), len);
}

bool ConstantTimeEquals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  if (a.empty()) {
    return true;
  }
  return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string OpenSslError() {
  const unsigned long err = ERR_get_error();
  if (err == 0) {
    return "unknown OpenSSL error";
  }
  char buf[256];
  ERR_error_string_n(err, buf, sizeof(buf));
  return std::string(buf);
}

bool ValidSchemaName(std::string_view schema) {
  for (char c : schema) {
    if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_') {
      return false;
    }
  }
  return true;
}

std::string BuildCancelPacket(int32_t pid, int32_t secret) {
  std::string pkt;
  pkt.reserve(16);
  AppendBe32(&pkt, 16);
  AppendBe32(&pkt, kPgCancelRequestCode);
  AppendBe32(&pkt, static_cast<uint32_t>(pid));
  AppendBe32(&pkt, static_cast<uint32_t>(secret));
  return pkt;
}

void ConfigureSocketOptions(int sock) {
  const int flags = ::fcntl(sock, F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(sock, F_SETFL, flags | O_NONBLOCK);
  }
  const int fd_flags = ::fcntl(sock, F_GETFD, 0);
  if (fd_flags >= 0) {
    (void)::fcntl(sock, F_SETFD, fd_flags | FD_CLOEXEC);
  }
  const int one = 1;
  (void)::setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  (void)::setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
}

absl::Status CancelledStatus(std::string_view message) {
  absl::Status st = absl::CancelledError(message);
  AttachSqlErrorCategory(&st, SqlErrorCategory::kCancelled);
  return st;
}

absl::Status WaitFdSimple(int fd, short events, int timeout_ms) {
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = events;
  while (true) {
    const int rc = ::poll(&pfd, 1, timeout_ms);
    if (rc > 0) {
      if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
          (pfd.revents & (POLLIN | POLLOUT)) == 0) {
        return absl::UnavailableError("PostgreSQL socket closed or errored");
      }
      return absl::OkStatus();
    }
    if (rc == 0) {
      return absl::DeadlineExceededError("PostgreSQL I/O timed out");
    }
    if (errno == EINTR) {
      continue;
    }
    return absl::UnavailableError(
        absl::StrCat("PostgreSQL poll() failed: ", std::strerror(errno)));
  }
}

absl::Status SendCancelRequestBlocking(const PostgresOptions& options,
                                       int32_t backend_pid,
                                       int32_t backend_secret) {
  if (backend_pid == 0) {
    return absl::FailedPreconditionError(
        "PostgreSQL backend key data unavailable for CancelRequest");
  }
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* absl_nullable res = nullptr;
  const std::string port_str = std::to_string(options.port);
  const int gai =
      ::getaddrinfo(options.host.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    return absl::UnavailableError(absl::StrCat(
        "Failed to resolve PostgreSQL host for CancelRequest: ",
        gai_strerror(gai)));
  }

  const int timeout_ms = std::min(2000, std::max(500, options.connect_timeout_ms));
  int sock = -1;
  for (struct addrinfo* absl_nullable rp = res; rp != nullptr;
       rp = rp->ai_next) {
    sock = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (sock < 0) {
      continue;
    }
    ConfigureSocketOptions(sock);
    const int rc = ::connect(sock, rp->ai_addr, rp->ai_addrlen);
    if (rc == 0) {
      break;
    }
    if (errno == EINPROGRESS) {
      if (WaitFdSimple(sock, POLLOUT, timeout_ms).ok()) {
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 &&
            so_err == 0) {
          break;
        }
      }
    }
    ::close(sock);
    sock = -1;
  }
  ::freeaddrinfo(res);
  if (sock < 0) {
    return absl::UnavailableError(
        "Failed to connect to PostgreSQL for CancelRequest");
  }

  const std::string pkt = BuildCancelPacket(backend_pid, backend_secret);
  size_t off = 0;
  absl::Status status = absl::OkStatus();
  while (off < pkt.size()) {
    const ssize_t n = ::send(sock, pkt.data() + off, pkt.size() - off,
#ifdef MSG_NOSIGNAL
                             MSG_NOSIGNAL
#else
                             0
#endif
    );
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      status = WaitFdSimple(sock, POLLOUT, timeout_ms);
      if (!status.ok()) {
        break;
      }
      continue;
    }
    status = absl::UnavailableError(
        absl::StrCat("PostgreSQL CancelRequest send failed: ",
                     std::strerror(errno)));
    break;
  }
  ::close(sock);
  return status;
}

struct ParsedPgError {
  std::string sqlstate{};
  std::string message{};
  std::string detail{};
};

ParsedPgError ParsePgErrorFields(std::string_view payload) {
  ParsedPgError err;
  size_t pos = 0;
  while (pos < payload.size()) {
    const char field = payload[pos++];
    if (field == '\0') {
      break;
    }
    const size_t end = payload.find('\0', pos);
    if (end == std::string_view::npos) {
      break;
    }
    const std::string_view val = payload.substr(pos, end - pos);
    if (field == 'C') {
      err.sqlstate = std::string(val);
    } else if (field == 'M') {
      err.message = std::string(val);
    } else if (field == 'D') {
      err.detail = std::string(val);
    }
    pos = end + 1;
  }
  return err;
}

std::string FormatPgErrorText(const ParsedPgError& err) {
  if (!err.detail.empty()) {
    return absl::StrCat(err.message, " (", err.detail, ")");
  }
  return err.message.empty() ? "PostgreSQL error" : err.message;
}

bool IsTransportError(const absl::Status& st) {
  return absl::IsUnavailable(st) || absl::IsDeadlineExceeded(st) ||
         absl::IsDataLoss(st);
}

std::shared_ptr<const std::vector<std::string>> ParseRowDescription(
    std::string_view payload,
    std::vector<uint16_t>* absl_nullable result_formats_out = nullptr,
    bool* absl_nullable has_binary_out = nullptr) {
  auto cols = std::make_shared<std::vector<std::string>>();
  if (result_formats_out != nullptr) {
    result_formats_out->clear();
  }
  if (has_binary_out != nullptr) {
    *has_binary_out = false;
  }
  if (payload.size() < 2) {
    return cols;
  }
  const uint16_t ncols = ReadBe16(payload.data());
  cols->reserve(ncols);
  if (result_formats_out != nullptr) {
    result_formats_out->reserve(ncols);
  }
  size_t pos = 2;
  for (uint16_t i = 0; i < ncols && pos < payload.size(); ++i) {
    const size_t nul = payload.find('\0', pos);
    if (nul == std::string_view::npos) {
      break;
    }
    cols->emplace_back(payload.substr(pos, nul - pos));
    uint16_t fmt = 0;
    if (result_formats_out != nullptr && nul + 1 + 18 <= payload.size()) {
      // Field metadata after '\0': table_oid(4) + attr_num(2) + type_oid(4) +
      // type_size(2) + type_mod(4) + format_code(2).
      const uint32_t type_oid = ReadBe32(payload.data() + nul + 1 + 6);
      if (type_oid == kPgOidBytea) {
        fmt = 1;
        if (has_binary_out != nullptr) {
          *has_binary_out = true;
        }
      }
    }
    if (result_formats_out != nullptr) {
      result_formats_out->push_back(fmt);
    }
    // Skip '\0' + 18 bytes of table/attr/type/size/mod/format metadata.
    pos = nul + 1 + 18;
  }
  return cols;
}

absl::Status ParseDataRowCells(
    std::string_view payload,
    absl::InlinedVector<ReadContext::Cell, 32>* absl_nonnull out,
    size_t* absl_nonnull row_bytes_out,
    std::span<const uint16_t> result_formats = {}) {
  out->clear();
  *row_bytes_out = 0;
  if (payload.size() < 2) {
    return absl::DataLossError("Short PostgreSQL DataRow");
  }
  const uint16_t ncols = ReadBe16(payload.data());
  out->reserve(ncols);
  size_t pos = 2;
  for (uint16_t c = 0; c < ncols; ++c) {
    if (pos + 4 > payload.size()) {
      return absl::DataLossError("Truncated PostgreSQL DataRow");
    }
    const int32_t len = static_cast<int32_t>(ReadBe32(payload.data() + pos));
    pos += 4;
    if (len < 0) {
      ReadContext::Cell cell;
      cell.kind = ReadContext::CellKind::kNull;
      out->push_back(cell);
    } else {
      const auto ulen = static_cast<size_t>(len);
      if (pos + ulen > payload.size()) {
        return absl::DataLossError("Truncated PostgreSQL DataRow column");
      }
      *row_bytes_out += ulen;
      const bool is_binary_bytea =
          (c < result_formats.size() && result_formats[c] == 1);
      ReadContext::Cell cell;
      cell.kind = is_binary_bytea ? ReadContext::CellKind::kBlob
                                  : ReadContext::CellKind::kPgTextWire;
      cell.bytes = payload.substr(pos, ulen);
      out->push_back(cell);
      pos += ulen;
    }
  }
  return absl::OkStatus();
}

int64_t ParseCommandTagAffected(std::string_view payload) {
  std::string_view tag = payload;
  if (!tag.empty() && tag.back() == '\0') {
    tag.remove_suffix(1);
  }
  const size_t sp = tag.rfind(' ');
  if (sp == std::string_view::npos) {
    return 0;
  }
  int64_t affected = 0;
  if (!absl::SimpleAtoi(tag.substr(sp + 1), &affected)) {
    return 0;
  }
  return affected;
}

void UpdateCapabilitiesFromParameterStatus(
    BackendCapabilities* absl_nonnull caps, std::string_view payload) {
  const size_t nul1 = payload.find('\0');
  if (nul1 == std::string_view::npos) {
    return;
  }
  const std::string_view key = payload.substr(0, nul1);
  const size_t val_start = nul1 + 1;
  if (val_start > payload.size()) {
    return;
  }
  const size_t nul2 = payload.find('\0', val_start);
  const std::string_view val =
      (nul2 == std::string_view::npos)
          ? payload.substr(val_start)
          : payload.substr(val_start, nul2 - val_start);

  if (key == "server_version") {
    caps->engine_version = std::string(val);
    if (caps->version_number == 0) {
      // Parse leading major.minor (e.g. "16.4 ..." -> 160004).
      int64_t major = 0;
      int64_t minor = 0;
      size_t dot = val.find('.');
      std::string_view major_sv =
          (dot == std::string_view::npos) ? val : val.substr(0, dot);
      if (absl::SimpleAtoi(major_sv, &major) && major > 0) {
        if (dot != std::string_view::npos) {
          size_t end = dot + 1;
          while (end < val.size() &&
                 std::isdigit(static_cast<unsigned char>(val[end])) != 0) {
            ++end;
          }
          (void)absl::SimpleAtoi(val.substr(dot + 1, end - (dot + 1)), &minor);
        }
        caps->version_number = (major >= 10) ? (major * 10000 + minor)
                                             : (major * 10000 + minor * 100);
      }
    }
  } else if (key == "server_version_num") {
    int64_t ver_num = 0;
    if (absl::SimpleAtoi(val, &ver_num) && ver_num > 0) {
      caps->version_number = ver_num;
      if (ver_num < 90500) {
        caps->row_lock_skip_locked = SupportLevel::kUnsupported;
        caps->on_conflict_upsert = SupportLevel::kUnsupported;
      }
      if (ver_num < 90400) {
        caps->pg_jsonb_operators = SupportLevel::kUnsupported;
      }
    }
  } else if (key == "default_transaction_read_only") {
    caps->read_only = (val == "on");
  }
}

std::string BuildBeginSql(const TxOptions& options) {
  std::string sql = "BEGIN";
  switch (options.isolation) {
    case TxOptions::Isolation::kReadCommitted:
      sql.append(" ISOLATION LEVEL READ COMMITTED");
      break;
    case TxOptions::Isolation::kRepeatableRead:
      sql.append(" ISOLATION LEVEL REPEATABLE READ");
      break;
    case TxOptions::Isolation::kSerializable:
      sql.append(" ISOLATION LEVEL SERIALIZABLE");
      break;
  }
  if (options.read_only) {
    sql.append(" READ ONLY");
  }
  return sql;
}

absl::StatusOr<std::string> BuildCopySql(
    std::string_view table_name, std::span<const std::string_view> columns,
    std::string_view payload, PgCopyFormat format) {
  ABSL_ASSIGN_OR_RETURN(auto tbl_id, Identifier::Create(table_name));
  std::string sql = absl::StrCat("COPY ", tbl_id.Quote());
  if (!columns.empty()) {
    sql.append(" (");
    for (size_t i = 0; i < columns.size(); ++i) {
      if (i > 0) {
        sql.append(", ");
      }
      ABSL_ASSIGN_OR_RETURN(auto col_id, Identifier::Create(columns[i]));
      sql.append(col_id.Quote());
    }
    sql.push_back(')');
  }
  bool use_csv = false;
  switch (format) {
    case PgCopyFormat::kCsv:
      use_csv = true;
      break;
    case PgCopyFormat::kText:
      use_csv = false;
      break;
    case PgCopyFormat::kAuto:
      use_csv = (payload.find('\t') == std::string_view::npos &&
                 payload.find(',') != std::string_view::npos);
      break;
  }
  if (use_csv) {
    sql.append(" FROM STDIN WITH (FORMAT csv)");
  } else {
    sql.append(" FROM STDIN");
  }
  return sql;
}

constexpr const char* absl_nonnull kPgTls13CipherSuites =
    "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384:"
    "TLS_CHACHA20_POLY1305_SHA256";
constexpr const char* absl_nonnull kPgTls12CipherList =
    "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
    "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
    "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305";

absl::StatusOr<SSL_CTX* absl_nonnull> CreatePgSslContext(
    std::string_view ssl_mode) {
  SSL_CTX* absl_nullable ctx = SSL_CTX_new(TLS_client_method());
  if (ctx == nullptr) {
    return absl::InternalError("SSL_CTX_new failed for PostgreSQL");
  }
  (void)SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
  SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
  (void)SSL_CTX_set_ciphersuites(ctx, kPgTls13CipherSuites);
  (void)SSL_CTX_set_cipher_list(ctx, kPgTls12CipherList);
  SSL_CTX_set_read_ahead(ctx, 1);
  SSL_CTX_set_mode(ctx, SSL_MODE_RELEASE_BUFFERS |
                            SSL_MODE_ENABLE_PARTIAL_WRITE |
                            SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT);
  SSL_CTX_set_default_verify_paths(ctx);
  for (const char* absl_nonnull ca_file :
       {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem"}) {
    if (SSL_CTX_load_verify_locations(ctx, ca_file, nullptr) == 1) {
      break;
    }
  }
  const bool verify_cert =
      (ssl_mode == "verify-ca" || ssl_mode == "verify-full");
  SSL_CTX_set_verify(ctx, verify_cert ? SSL_VERIFY_PEER : SSL_VERIFY_NONE,
                     nullptr);
  return ctx;
}

void AppendStartupMessage(std::string* absl_nonnull out,
                          const PostgresOptions& options) {
  std::string params;
  auto add_param = [&](std::string_view k, std::string_view v) {
    params.append(k.data(), k.size());
    params.push_back('\0');
    params.append(v.data(), v.size());
    params.push_back('\0');
  };
  add_param("user", options.user);
  add_param("database", options.database);
  add_param("application_name", options.application_name.empty()
                                    ? std::string_view("a11-sql")
                                    : std::string_view(options.application_name));
  if (!options.schema.empty()) {
    add_param("options",
              absl::StrCat("-c search_path=\"", options.schema, "\""));
  }
  params.push_back('\0');

  AppendBe32(out, static_cast<uint32_t>(8 + params.size()));
  AppendBe32(out, 0x00030000u);  // Protocol 3.0
  out->append(params);
}

template <typename EncodedParamT>
absl::Status EncodeOneSqlValue(const SqlValue& val,
                               EncodedParamT* absl_nonnull out) {
  if (std::holds_alternative<std::monostate>(val.data)) {
    out->type_oid = kPgOidUnspecified;
    out->wire_format = 0;
    out->is_null = true;
    out->payload.clear();
    return absl::OkStatus();
  }
  if (std::holds_alternative<bool>(val.data)) {
    out->type_oid = kPgOidBool;
    out->wire_format = 0;
    out->is_null = false;
    out->payload = std::get<bool>(val.data) ? "true" : "false";
    return absl::OkStatus();
  }
  if (std::holds_alternative<int64_t>(val.data)) {
    out->type_oid = kPgOidInt8;
    out->wire_format = 0;
    out->is_null = false;
    char buf[absl::numbers_internal::kFastToBufferSize];
    char* end = absl::numbers_internal::FastIntToBuffer(
        std::get<int64_t>(val.data), buf);
    out->payload.assign(buf, static_cast<size_t>(end - buf));
    return absl::OkStatus();
  }
  if (std::holds_alternative<double>(val.data)) {
    const double d = std::get<double>(val.data);
    if (std::isnan(d) || std::isinf(d)) {
      return absl::InvalidArgumentError(
          "PostgreSQL floating-point parameter must be finite");
    }
    out->type_oid = kPgOidFloat8;
    out->wire_format = 0;
    out->is_null = false;
    char buf[64];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
    if (ec == std::errc()) {
      out->payload.assign(buf, static_cast<size_t>(ptr - buf));
    } else {
      out->payload = absl::StrFormat("%.17g", d);
    }
    return absl::OkStatus();
  }
  if (std::holds_alternative<std::string>(val.data)) {
    const auto& s = std::get<std::string>(val.data);
    if (s.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "PostgreSQL text parameter must not contain embedded NUL bytes");
    }
    // Use OID 0 so PostgreSQL infers text / varchar / timestamptz / enum.
    out->type_oid = kPgOidUnspecified;
    out->wire_format = 0;
    out->is_null = false;
    out->payload = s;
    return absl::OkStatus();
  }
  if (std::holds_alternative<BlobData>(val.data)) {
    const auto& bd = std::get<BlobData>(val.data);
    // Send BYTEA in native PGWire binary format (wire_format = 1): avoids
    // 2x hex expansion and reuses immutable shared buffers zero-copy.
    out->type_oid = kPgOidBytea;
    out->wire_format = 1;
    out->is_null = false;
    if (bd.shared != nullptr) {
      out->shared_payload = bd.shared;
      out->payload.clear();
    } else {
      out->payload = bd.bytes;
    }
    return absl::OkStatus();
  }
  if (std::holds_alternative<UuidData>(val.data)) {
    const auto& s = std::get<UuidData>(val.data).canonical;
    if (s.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "PostgreSQL UUID parameter must not contain embedded NUL bytes");
    }
    out->type_oid = kPgOidUuid;
    out->wire_format = 0;
    out->is_null = false;
    out->payload = s;
    return absl::OkStatus();
  }
  if (std::holds_alternative<TimestampMicrosData>(val.data)) {
    out->type_oid = kPgOidInt8;
    out->wire_format = 0;
    out->is_null = false;
    char buf[absl::numbers_internal::kFastToBufferSize];
    char* end = absl::numbers_internal::FastIntToBuffer(
        std::get<TimestampMicrosData>(val.data).micros, buf);
    out->payload.assign(buf, static_cast<size_t>(end - buf));
    return absl::OkStatus();
  }
  if (std::holds_alternative<JsonData>(val.data)) {
    const auto& s = std::get<JsonData>(val.data).text;
    if (s.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "PostgreSQL JSON parameter must not contain embedded NUL bytes");
    }
    out->type_oid = kPgOidJsonb;
    out->wire_format = 0;
    out->is_null = false;
    out->payload = s;
    return absl::OkStatus();
  }
  if (const auto* be = val.AsBackendEncoded()) {
    if (be->target_dialect != Dialect::kPostgres) {
      return absl::FailedPreconditionError(
          "BackendEncodedParam targets non-PostgreSQL dialect");
    }
    if (be->wire_format != 0 && be->wire_format != 1) {
      return absl::InvalidArgumentError(
          "PostgreSQL wire_format must be 0 (text) or 1 (binary)");
    }
    if (!be->is_null && be->wire_format == 0 &&
        be->payload.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "PostgreSQL text BackendEncodedParam must not contain NUL bytes");
    }
    out->type_oid = be->type_oid;
    out->wire_format = be->wire_format;
    out->is_null = be->is_null;
    out->payload = be->is_null ? std::string{} : be->payload;
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError("Unsupported SqlValue variant");
}

template <typename EncodedParamT>
absl::StatusOr<std::vector<EncodedParamT>> EncodeParamSpan(
    std::span<const SqlValue> params) {
  if (params.size() > static_cast<size_t>(std::numeric_limits<uint16_t>::max())) {
    return absl::InvalidArgumentError(
        "PostgreSQL parameter count exceeds 65535 protocol limit");
  }
  std::vector<EncodedParamT> out;
  out.reserve(params.size());
  for (const SqlValue& v : params) {
    EncodedParamT ep{};
    ABSL_RETURN_IF_ERROR(EncodeOneSqlValue(v, &ep));
    out.push_back(std::move(ep));
  }
  return out;
}

template <typename EncodedParamT>
absl::StatusOr<std::vector<EncodedParamT>> EncodeParamPtrs(
    std::span<const SqlValue* const> params) {
  if (params.size() > static_cast<size_t>(std::numeric_limits<uint16_t>::max())) {
    return absl::InvalidArgumentError(
        "PostgreSQL parameter count exceeds 65535 protocol limit");
  }
  std::vector<EncodedParamT> out;
  out.reserve(params.size());
  for (const SqlValue* v : params) {
    EncodedParamT ep{};
    ABSL_RETURN_IF_ERROR(EncodeOneSqlValue(*v, &ep));
    out.push_back(std::move(ep));
  }
  return out;
}

template <typename EncodedParamT>
void AppendParseAndDescribe(std::string* absl_nonnull buf,
                            std::string_view stmt_name, std::string_view sql,
                            const std::vector<EncodedParamT>& params,
                            bool include_describe) {
  const size_t parse_len = BeginFramedMessage(buf, 'P');
  buf->append(stmt_name.data(), stmt_name.size());
  buf->push_back('\0');
  buf->append(sql.data(), sql.size());
  buf->push_back('\0');

  bool any_oid = false;
  for (const auto& p : params) {
    if (p.type_oid != 0) {
      any_oid = true;
      break;
    }
  }
  if (any_oid) {
    AppendBe16(buf, static_cast<uint16_t>(params.size()));
    for (const auto& p : params) {
      AppendBe32(buf, p.type_oid);
    }
  } else {
    AppendBe16(buf, 0);
  }
  EndFramedMessage(buf, parse_len);

  if (include_describe) {
    const size_t desc_len = BeginFramedMessage(buf, 'D');
    buf->push_back('S');
    buf->append(stmt_name.data(), stmt_name.size());
    buf->push_back('\0');
    EndFramedMessage(buf, desc_len);
  }
}

template <typename EncodedParamT>
void AppendBindAndExecute(std::string* absl_nonnull buf,
                          std::string_view stmt_name,
                          const std::vector<EncodedParamT>& params,
                          std::span<const uint16_t> result_formats = {}) {
  const size_t bind_len = BeginFramedMessage(buf, 'B');
  buf->push_back('\0');  // unnamed portal
  buf->append(stmt_name.data(), stmt_name.size());
  buf->push_back('\0');

  bool any_binary = false;
  for (const auto& p : params) {
    if (p.wire_format != 0) {
      any_binary = true;
      break;
    }
  }
  if (any_binary) {
    AppendBe16(buf, static_cast<uint16_t>(params.size()));
    for (const auto& p : params) {
      AppendBe16(buf, static_cast<uint16_t>(p.wire_format));
    }
  } else {
    AppendBe16(buf, 0);  // all text format
  }

  AppendBe16(buf, static_cast<uint16_t>(params.size()));
  for (const auto& p : params) {
    if (p.is_null) {
      AppendBe32(buf, 0xFFFFFFFFu);
    } else {
      const std::string_view pv = p.payload_view();
      AppendBe32(buf, static_cast<uint32_t>(pv.size()));
      buf->append(pv.data(), pv.size());
    }
  }
  if (!result_formats.empty()) {
    AppendBe16(buf, static_cast<uint16_t>(result_formats.size()));
    for (uint16_t fmt : result_formats) {
      AppendBe16(buf, fmt);
    }
  } else {
    AppendBe16(buf, 0);  // all result columns in text format
  }
  EndFramedMessage(buf, bind_len);

  const size_t exec_len = BeginFramedMessage(buf, 'E');
  buf->push_back('\0');  // unnamed portal
  AppendBe32(buf, 0);    // unlimited rows
  EndFramedMessage(buf, exec_len);
}

absl::Status CheckPreFlightQueryOptions(const QueryOptions& options) {
  if (options.cancel_flag != nullptr &&
      options.cancel_flag->load(std::memory_order_acquire)) {
    return CancelledStatus("PostgreSQL query cancelled before execution");
  }
  if (options.timeout.has_value() && *options.timeout <= absl::ZeroDuration()) {
    return absl::DeadlineExceededError(
        "PostgreSQL query deadline already exceeded");
  }
  return absl::OkStatus();
}

}  // namespace

// ---- Error mapping ----

absl::Status MapPgErrorPayload(std::string_view payload) {
  const ParsedPgError err = ParsePgErrorFields(payload);
  const std::string text = FormatPgErrorText(err);
  absl::Status status;
  SqlErrorCategory category = SqlErrorCategory::kNone;

  if (err.sqlstate == "23505") {
    status = absl::AlreadyExistsError(text);
    category = SqlErrorCategory::kUniqueViolation;
  } else if (err.sqlstate == "23503") {
    status = absl::FailedPreconditionError(text);
    category = SqlErrorCategory::kForeignKeyViolation;
  } else if (err.sqlstate == "23502") {
    status = absl::InvalidArgumentError(text);
    category = SqlErrorCategory::kNotNullViolation;
  } else if (err.sqlstate == "23514") {
    status = absl::InvalidArgumentError(text);
    category = SqlErrorCategory::kCheckViolation;
  } else if (err.sqlstate == "22P02" || err.sqlstate == "22001" ||
             err.sqlstate == "22003" || err.sqlstate == "22021") {
    status = absl::InvalidArgumentError(text);
    category = SqlErrorCategory::kInvalidData;
  } else if (err.sqlstate == "40001" || err.sqlstate == "40P01") {
    status = absl::AbortedError(text);
    category = SqlErrorCategory::kSerializationFailure;
  } else if (err.sqlstate == "57014") {
    status = absl::CancelledError(text);
    category = SqlErrorCategory::kCancelled;
  } else if (err.sqlstate == "55P03") {
    status = absl::AbortedError(text);
    category = SqlErrorCategory::kBusyOrLocked;
  } else if (err.sqlstate == "08000" || err.sqlstate == "08003" ||
             err.sqlstate == "08006" || err.sqlstate == "57P01" ||
             err.sqlstate == "57P02" || err.sqlstate == "57P03") {
    status = absl::UnavailableError(text);
    category = SqlErrorCategory::kConnectionLost;
  } else {
    status = absl::InternalError(absl::StrCat("PostgreSQL SQL error: ", text));
  }

  if (!err.sqlstate.empty()) {
    status.SetPayload(kSqlStatePayloadKey, absl::Cord(err.sqlstate));
  }
  if (category != SqlErrorCategory::kNone) {
    AttachSqlErrorCategory(&status, category);
  }
  return status;
}

// ---- PgTextArray BackendEncoder & Reader ----

absl::Status BackendEncoder<PostgresTag, PgTextArray>::Encode(
    BackendParamWriter& writer, const PgTextArray& arr) {
  std::string encoded;
  encoded.push_back('{');
  for (size_t i = 0; i < arr.elements.size(); ++i) {
    const std::string& elem = arr.elements[i];
    if (elem.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "PgTextArray element must not contain embedded NUL bytes");
    }
    if (i > 0) {
      encoded.push_back(',');
    }
    encoded.push_back('"');
    for (char ch : elem) {
      if (ch == '\\' || ch == '"') {
        encoded.push_back('\\');
      }
      encoded.push_back(ch);
    }
    encoded.push_back('"');
  }
  encoded.push_back('}');
  return writer.WriteText(encoded, kPgOidTextArray, "text[]");
}

absl::StatusOr<PgTextArray> Reader<PgTextArray>::Read(ReadContext& ctx) {
  ABSL_ASSIGN_OR_RETURN(BorrowedText raw, ctx.Read<BorrowedText>());
  const std::string_view s = raw.value;
  if (s.size() < 2 || s.front() != '{' || s.back() != '}') {
    return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                           "invalid PostgreSQL text[] array literal");
  }
  PgTextArray out;
  const std::string_view inner = s.substr(1, s.size() - 2);
  if (inner.empty()) {
    return out;
  }
  size_t pos = 0;
  while (pos < inner.size()) {
    if (inner[pos] == '"') {
      ++pos;
      std::string elem;
      bool closed = false;
      while (pos < inner.size()) {
        const char ch = inner[pos++];
        if (ch == '\\') {
          if (pos >= inner.size()) {
            return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                                   "truncated escape in PostgreSQL text[]");
          }
          elem.push_back(inner[pos++]);
        } else if (ch == '"') {
          closed = true;
          break;
        } else {
          elem.push_back(ch);
        }
      }
      if (!closed) {
        return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                               "unterminated quoted element in text[]");
      }
      out.elements.push_back(std::move(elem));
      if (pos < inner.size()) {
        if (inner[pos] != ',') {
          return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                                 "expected comma separator in text[]");
        }
        ++pos;
        if (pos == inner.size()) {
          return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                                 "trailing comma in PostgreSQL text[]");
        }
      }
    } else {
      const size_t comma = inner.find(',', pos);
      const std::string_view token =
          (comma == std::string_view::npos) ? inner.substr(pos)
                                            : inner.substr(pos, comma - pos);
      if (token == "NULL") {
        return ctx.ColumnError(absl::StatusCode::kFailedPrecondition,
                               "unexpected NULL element in PgTextArray");
      }
      out.elements.emplace_back(token);
      if (comma == std::string_view::npos) {
        break;
      }
      pos = comma + 1;
      if (pos == inner.size()) {
        return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                               "trailing comma in PostgreSQL text[]");
      }
    }
  }
  return out;
}

// ---- PostgresConnection (standalone synchronous connection) ----

PostgresConnection::PostgresConnection(PostgresOptions options)
    : options_(std::move(options)) {}

PostgresConnection::~PostgresConnection() { Close(); }

void PostgresConnection::Close() {
  if (fd_ >= 0) {
    const char term[5] = {'X', 0, 0, 0, 4};
    (void)WriteAll(std::string_view(term, sizeof(term)), nullptr, nullptr);
  }
  if (ssl_ != nullptr) {
    SSL_shutdown(ssl_);
    SSL_free(ssl_);
    ssl_ = nullptr;
  }
  if (ssl_ctx_ != nullptr) {
    SSL_CTX_free(ssl_ctx_);
    ssl_ctx_ = nullptr;
  }
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  backend_pid_ = 0;
  backend_secret_ = 0;
  write_buf_.clear();
  read_buf_.clear();
  read_pos_ = 0;
  stmt_map_.clear();
  stmt_lru_.clear();
  next_stmt_id_ = 1;
}

absl::Status PostgresConnection::CancelRunningQuery() const {
  return SendCancelRequestBlocking(options_, backend_pid_, backend_secret_);
}

absl::Status PostgresConnection::WriteAll(
    std::string_view data, const QueryOptions* absl_nullable opts,
    bool* absl_nullable cancel_sent) {
  const int base_timeout_ms =
      (opts != nullptr && opts->timeout.has_value())
          ? static_cast<int>(std::max<int64_t>(
                1, absl::ToInt64Milliseconds(*opts->timeout)))
          : options_.io_timeout_ms;
  const absl::Time deadline = absl::Now() + absl::Milliseconds(base_timeout_ms);

  auto wait_io = [&](short events) -> absl::Status {
    while (true) {
      if (opts != nullptr && opts->cancel_flag != nullptr &&
          opts->cancel_flag->load(std::memory_order_acquire)) {
        if (cancel_sent != nullptr && !*cancel_sent && backend_pid_ != 0) {
          *cancel_sent = true;
          (void)CancelRunningQuery();
        }
        return CancelledStatus("PostgreSQL query cancelled");
      }
      const absl::Duration remaining = deadline - absl::Now();
      if (remaining <= absl::ZeroDuration()) {
        if (cancel_sent != nullptr && !*cancel_sent && backend_pid_ != 0) {
          *cancel_sent = true;
          (void)CancelRunningQuery();
        }
        return absl::DeadlineExceededError("PostgreSQL I/O timed out");
      }
      const int slice_ms = static_cast<int>(
          std::min<int64_t>(50, std::max<int64_t>(
                                    1, absl::ToInt64Milliseconds(remaining))));
      absl::Status wst = WaitFdSimple(fd_, events, slice_ms);
      if (wst.ok()) {
        return absl::OkStatus();
      }
      if (!absl::IsDeadlineExceeded(wst)) {
        return wst;
      }
    }
  };

  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = 0;
    const size_t chunk = std::min<size_t>(
        data.size() - off,
        static_cast<size_t>(std::numeric_limits<int>::max()));
    if (ssl_ != nullptr) {
      const int rc =
          SSL_write(ssl_, data.data() + off, static_cast<int>(chunk));
      if (rc > 0) {
        n = rc;
      } else {
        const int err = SSL_get_error(ssl_, rc);
        if (err == SSL_ERROR_WANT_WRITE) {
          ABSL_RETURN_IF_ERROR(wait_io(POLLOUT));
          continue;
        }
        if (err == SSL_ERROR_WANT_READ) {
          ABSL_RETURN_IF_ERROR(wait_io(POLLIN));
          continue;
        }
        return absl::UnavailableError(
            absl::StrCat("PostgreSQL SSL_write failed: ", OpenSslError()));
      }
    } else {
      n = ::send(fd_, data.data() + off, chunk,
#ifdef MSG_NOSIGNAL
                 MSG_NOSIGNAL
#else
                 0
#endif
      );
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          ABSL_RETURN_IF_ERROR(wait_io(POLLOUT));
          continue;
        }
        return absl::UnavailableError(
            absl::StrCat("PostgreSQL send() failed: ", std::strerror(errno)));
      }
      if (n == 0) {
        return absl::UnavailableError("PostgreSQL socket closed on write");
      }
    }
    off += static_cast<size_t>(n);
  }
  return absl::OkStatus();
}

absl::Status PostgresConnection::FillBuffer(
    const QueryOptions* absl_nullable opts, bool* absl_nullable cancel_sent) {
  if (read_pos_ > 0) {
    if (read_pos_ == read_buf_.size()) {
      read_buf_.clear();
      read_pos_ = 0;
    } else if (read_pos_ > 4096) {
      read_buf_.erase(0, read_pos_);
      read_pos_ = 0;
    }
  }
  const int base_timeout_ms =
      (opts != nullptr && opts->timeout.has_value())
          ? static_cast<int>(std::max<int64_t>(
                1, absl::ToInt64Milliseconds(*opts->timeout)))
          : options_.io_timeout_ms;
  const absl::Time deadline = absl::Now() + absl::Milliseconds(base_timeout_ms);
  std::optional<absl::Time> cancel_grace;

  auto wait_io = [&](short events) -> absl::Status {
    while (true) {
      if (opts != nullptr && opts->cancel_flag != nullptr &&
          opts->cancel_flag->load(std::memory_order_acquire)) {
        if (cancel_sent != nullptr && !*cancel_sent && backend_pid_ != 0) {
          *cancel_sent = true;
          (void)CancelRunningQuery();
          cancel_grace = absl::Now() + absl::Milliseconds(kCancelGraceMs);
        } else if (cancel_grace.has_value() && absl::Now() >= *cancel_grace) {
          return CancelledStatus("PostgreSQL query cancelled");
        } else if (backend_pid_ == 0) {
          return CancelledStatus("PostgreSQL query cancelled");
        }
      }
      const absl::Time effective_deadline =
          cancel_grace.has_value() ? std::min(deadline, *cancel_grace)
                                   : deadline;
      const absl::Duration remaining = effective_deadline - absl::Now();
      if (remaining <= absl::ZeroDuration()) {
        if (cancel_grace.has_value() && absl::Now() >= *cancel_grace) {
          return CancelledStatus("PostgreSQL query cancelled");
        }
        if (cancel_sent != nullptr && !*cancel_sent && backend_pid_ != 0) {
          *cancel_sent = true;
          (void)CancelRunningQuery();
        }
        return absl::DeadlineExceededError("PostgreSQL I/O timed out");
      }
      const int slice_ms = static_cast<int>(
          std::min<int64_t>(50, std::max<int64_t>(
                                    1, absl::ToInt64Milliseconds(remaining))));
      absl::Status wst = WaitFdSimple(fd_, events, slice_ms);
      if (wst.ok()) {
        return absl::OkStatus();
      }
      if (!absl::IsDeadlineExceeded(wst)) {
        return wst;
      }
    }
  };

  char tmp[8192];
  while (true) {
    if (ssl_ != nullptr) {
      const int rc = SSL_read(ssl_, tmp, static_cast<int>(sizeof(tmp)));
      if (rc > 0) {
        read_buf_.append(tmp, static_cast<size_t>(rc));
        return absl::OkStatus();
      }
      const int err = SSL_get_error(ssl_, rc);
      if (err == SSL_ERROR_WANT_READ) {
        ABSL_RETURN_IF_ERROR(wait_io(POLLIN));
        continue;
      }
      if (err == SSL_ERROR_WANT_WRITE) {
        ABSL_RETURN_IF_ERROR(wait_io(POLLOUT));
        continue;
      }
      return absl::UnavailableError("PostgreSQL TLS connection closed");
    }
    const ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
    if (n > 0) {
      read_buf_.append(tmp, static_cast<size_t>(n));
      return absl::OkStatus();
    }
    if (n == 0) {
      return absl::UnavailableError("PostgreSQL connection closed by peer");
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      ABSL_RETURN_IF_ERROR(wait_io(POLLIN));
      continue;
    }
    return absl::UnavailableError(
        absl::StrCat("PostgreSQL recv() failed: ", std::strerror(errno)));
  }
}

absl::Status PostgresConnection::EnsureBuffered(
    size_t n, const QueryOptions* absl_nullable opts,
    bool* absl_nullable cancel_sent) {
  while (read_buf_.size() - read_pos_ < n) {
    ABSL_RETURN_IF_ERROR(FillBuffer(opts, cancel_sent));
  }
  return absl::OkStatus();
}

absl::StatusOr<PostgresConnection::BackendMessageView>
PostgresConnection::ReadMessageView(const QueryOptions* absl_nullable opts,
                                    bool* absl_nullable cancel_sent) {
  ABSL_RETURN_IF_ERROR(EnsureBuffered(5, opts, cancel_sent));
  const char type = read_buf_[read_pos_];
  const uint32_t len = ReadBe32(read_buf_.data() + read_pos_ + 1);
  if (len < 4) {
    return absl::DataLossError("Malformed PostgreSQL backend message length");
  }
  const size_t body_len = static_cast<size_t>(len - 4);
  ABSL_RETURN_IF_ERROR(EnsureBuffered(5 + body_len, opts, cancel_sent));
  const std::string_view payload(read_buf_.data() + read_pos_ + 5, body_len);
  read_pos_ += 5 + body_len;
  return BackendMessageView{type, payload};
}

absl::Status PostgresConnection::NegotiateTls() {
  const std::string mode = absl::AsciiStrToLower(options_.ssl_mode);
  const bool want_tls = !mode.empty() && mode != "disable";
  if (!want_tls) {
    return absl::OkStatus();
  }
  const bool require_tls =
      (mode == "require" || mode == "verify-ca" || mode == "verify-full");

  std::string ssl_req;
  AppendBe32(&ssl_req, 8);
  AppendBe32(&ssl_req, kPgSslRequestCode);
  ABSL_RETURN_IF_ERROR(WriteAll(ssl_req, nullptr, nullptr));
  ABSL_RETURN_IF_ERROR(EnsureBuffered(1, nullptr, nullptr));
  const char resp_byte = read_buf_[read_pos_++];
  if (resp_byte != 'S') {
    if (require_tls) {
      return absl::UnavailableError(
          "PostgreSQL server rejected TLS SSLRequest");
    }
    return absl::OkStatus();
  }

  ABSL_ASSIGN_OR_RETURN(ssl_ctx_, CreatePgSslContext(mode));
  ssl_ = SSL_new(ssl_ctx_);
  if (ssl_ == nullptr) {
    return absl::InternalError("SSL_new failed for PostgreSQL");
  }
  SSL_set_tlsext_host_name(ssl_, options_.host.c_str());
  if (mode == "verify-full") {
    SSL_set1_host(ssl_, options_.host.c_str());
  }
  SSL_set_fd(ssl_, fd_);

  while (true) {
    const int rc = SSL_connect(ssl_);
    if (rc == 1) {
      return absl::OkStatus();
    }
    const int err = SSL_get_error(ssl_, rc);
    if (err == SSL_ERROR_WANT_READ) {
      ABSL_RETURN_IF_ERROR(
          WaitFdSimple(fd_, POLLIN, options_.connect_timeout_ms));
    } else if (err == SSL_ERROR_WANT_WRITE) {
      ABSL_RETURN_IF_ERROR(
          WaitFdSimple(fd_, POLLOUT, options_.connect_timeout_ms));
    } else {
      return absl::UnavailableError(
          absl::StrCat("PostgreSQL TLS handshake failed: ", OpenSslError()));
    }
  }
}

absl::Status PostgresConnection::HandleScramSha256() {
  ABSL_ASSIGN_OR_RETURN(std::string nonce_bytes, RandomBytes(18));
  const std::string client_nonce = absl::Base64Escape(nonce_bytes);
  const std::string client_first_bare = absl::StrCat("n=,r=", client_nonce);
  const std::string client_first = absl::StrCat("n,,", client_first_bare);

  std::string init_payload;
  init_payload.append("SCRAM-SHA-256");
  init_payload.push_back('\0');
  AppendBe32(&init_payload, static_cast<uint32_t>(client_first.size()));
  init_payload.append(client_first);
  ABSL_RETURN_IF_ERROR(
      WriteAll(FrameMessage('p', init_payload), nullptr, nullptr));

  ABSL_ASSIGN_OR_RETURN(BackendMessageView msg,
                        ReadMessageView(nullptr, nullptr));
  if (msg.type == 'E') {
    return absl::UnauthenticatedError(
        FormatPgErrorText(ParsePgErrorFields(msg.payload)));
  }
  if (msg.type != 'R' || msg.payload.size() < 4 ||
      ReadBe32(msg.payload.data()) != 11) {
    return absl::DataLossError("Expected PostgreSQL SASLContinue (type 11)");
  }
  const std::string server_first(msg.payload.substr(4));

  std::string full_nonce;
  std::string salt_b64;
  int iterations = 0;
  for (std::string_view part : absl::StrSplit(server_first, ',')) {
    if (part.size() > 2 && part[1] == '=') {
      if (part[0] == 'r') {
        full_nonce = std::string(part.substr(2));
      } else if (part[0] == 's') {
        salt_b64 = std::string(part.substr(2));
      } else if (part[0] == 'i') {
        (void)absl::SimpleAtoi(part.substr(2), &iterations);
      }
    }
  }
  if (full_nonce.rfind(client_nonce, 0) != 0 || salt_b64.empty() ||
      iterations < 1) {
    return absl::UnauthenticatedError(
        "Invalid SCRAM-SHA-256 server challenge");
  }
  std::string salt;
  if (!absl::Base64Unescape(salt_b64, &salt)) {
    return absl::UnauthenticatedError("Invalid SCRAM-SHA-256 base64 salt");
  }

  std::array<unsigned char, 32> salted_pw{};
  if (PKCS5_PBKDF2_HMAC(options_.password.data(),
                        static_cast<int>(options_.password.size()),
                        reinterpret_cast<const unsigned char*>(salt.data()),
                        static_cast<int>(salt.size()), iterations, EVP_sha256(),
                        static_cast<int>(salted_pw.size()),
                        salted_pw.data()) != 1) {
    return absl::InternalError("PBKDF2-HMAC-SHA256 failed");
  }
  const std::string_view salted_sv(
      reinterpret_cast<const char*>(salted_pw.data()), salted_pw.size());
  const std::string client_key = HmacSha256Raw(salted_sv, "Client Key");
  const std::string stored_key = Sha256Raw(client_key);
  const std::string server_key = HmacSha256Raw(salted_sv, "Server Key");

  const std::string client_final_without_proof =
      absl::StrCat("c=biws,r=", full_nonce);
  const std::string auth_message = absl::StrCat(
      client_first_bare, ",", server_first, ",", client_final_without_proof);
  const std::string client_sig = HmacSha256Raw(stored_key, auth_message);
  const std::string expected_server_sig =
      HmacSha256Raw(server_key, auth_message);

  std::string client_proof(client_key.size(), '\0');
  for (size_t i = 0; i < client_key.size(); ++i) {
    client_proof[i] = static_cast<char>(static_cast<uint8_t>(client_key[i]) ^
                                        static_cast<uint8_t>(client_sig[i]));
  }
  const std::string client_final = absl::StrCat(
      client_final_without_proof, ",p=", absl::Base64Escape(client_proof));
  ABSL_RETURN_IF_ERROR(
      WriteAll(FrameMessage('p', client_final), nullptr, nullptr));

  ABSL_ASSIGN_OR_RETURN(BackendMessageView fin,
                        ReadMessageView(nullptr, nullptr));
  if (fin.type == 'E') {
    return absl::UnauthenticatedError(
        FormatPgErrorText(ParsePgErrorFields(fin.payload)));
  }
  if (fin.type != 'R' || fin.payload.size() < 4 ||
      ReadBe32(fin.payload.data()) != 12) {
    return absl::DataLossError("Expected PostgreSQL SASLFinal (type 12)");
  }
  const std::string_view server_final = fin.payload.substr(4);
  std::string verifier_b64;
  for (std::string_view part : absl::StrSplit(server_final, ',')) {
    if (part.size() > 2 && part[0] == 'v' && part[1] == '=') {
      verifier_b64 = std::string(part.substr(2));
    }
  }
  std::string server_sig;
  if (!absl::Base64Unescape(verifier_b64, &server_sig) ||
      !ConstantTimeEquals(server_sig, expected_server_sig)) {
    return absl::UnauthenticatedError(
        "SCRAM-SHA-256 server signature verification failed");
  }
  return absl::OkStatus();
}

absl::Status PostgresConnection::Authenticate() {
  if (!ValidSchemaName(options_.schema)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid PostgreSQL schema name: ", options_.schema));
  }

  std::string startup;
  AppendStartupMessage(&startup, options_);
  ABSL_RETURN_IF_ERROR(WriteAll(startup, nullptr, nullptr));

  while (true) {
    ABSL_ASSIGN_OR_RETURN(BackendMessageView msg,
                          ReadMessageView(nullptr, nullptr));
    if (msg.type == 'E') {
      return absl::UnauthenticatedError(
          FormatPgErrorText(ParsePgErrorFields(msg.payload)));
    }
    if (msg.type == 'K' && msg.payload.size() >= 8) {
      backend_pid_ = static_cast<int32_t>(ReadBe32(msg.payload.data()));
      backend_secret_ = static_cast<int32_t>(ReadBe32(msg.payload.data() + 4));
      continue;
    }
    if (msg.type == 'S') {
      UpdateCapabilitiesFromParameterStatus(&capabilities_, msg.payload);
      continue;
    }
    if (msg.type == 'Z') {
      return absl::OkStatus();
    }
    if (msg.type != 'R') {
      continue;
    }
    if (msg.payload.size() < 4) {
      return absl::DataLossError("Short PostgreSQL Authentication message");
    }
    const uint32_t auth_type = ReadBe32(msg.payload.data());
    if (auth_type == 0) {
      continue;
    }
    if (auth_type == 3) {
      std::string pw = options_.password;
      pw.push_back('\0');
      ABSL_RETURN_IF_ERROR(WriteAll(FrameMessage('p', pw), nullptr, nullptr));
    } else if (auth_type == 5) {
      if (msg.payload.size() < 8) {
        return absl::DataLossError("Short PostgreSQL MD5 salt");
      }
      const std::string inner =
          Md5Hex(absl::StrCat(options_.password, options_.user));
      const std::string_view salt(msg.payload.data() + 4, 4);
      std::string pw = absl::StrCat("md5", Md5Hex(absl::StrCat(inner, salt)));
      pw.push_back('\0');
      ABSL_RETURN_IF_ERROR(WriteAll(FrameMessage('p', pw), nullptr, nullptr));
    } else if (auth_type == 10) {
      if (msg.payload.find("SCRAM-SHA-256") == std::string_view::npos) {
        return absl::UnimplementedError(
            "PostgreSQL SASL mechanism does not include SCRAM-SHA-256");
      }
      ABSL_RETURN_IF_ERROR(HandleScramSha256());
    } else {
      return absl::UnimplementedError(
          absl::StrCat("Unsupported PostgreSQL auth method: ", auth_type));
    }
  }
}

absl::Status PostgresConnection::Connect() {
  Close();

  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* absl_nullable res = nullptr;
  const std::string port_str = std::to_string(options_.port);
  const int gai =
      ::getaddrinfo(options_.host.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    return absl::UnavailableError(absl::StrCat(
        "Failed to resolve PostgreSQL host ", options_.host, ": ",
        gai_strerror(gai)));
  }

  int sock = -1;
  absl::Status last_err =
      absl::UnavailableError("Failed to connect to PostgreSQL");
  for (struct addrinfo* absl_nullable rp = res; rp != nullptr;
       rp = rp->ai_next) {
    sock = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (sock < 0) {
      continue;
    }
    ConfigureSocketOptions(sock);

    const int rc = ::connect(sock, rp->ai_addr, rp->ai_addrlen);
    if (rc == 0) {
      break;
    }
    if (errno == EINPROGRESS) {
      const absl::Status wait_st =
          WaitFdSimple(sock, POLLOUT, options_.connect_timeout_ms);
      if (wait_st.ok()) {
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 &&
            so_err == 0) {
          break;
        }
        last_err = absl::UnavailableError(absl::StrCat(
            "PostgreSQL connect failed: ", std::strerror(so_err)));
      } else {
        last_err = wait_st;
      }
    } else {
      last_err = absl::UnavailableError(
          absl::StrCat("PostgreSQL connect failed: ", std::strerror(errno)));
    }
    ::close(sock);
    sock = -1;
  }
  ::freeaddrinfo(res);

  if (sock < 0) {
    return last_err;
  }
  fd_ = sock;

  if (absl::Status st = NegotiateTls(); !st.ok()) {
    Close();
    return st;
  }
  if (absl::Status st = Authenticate(); !st.ok()) {
    Close();
    return st;
  }
  return absl::OkStatus();
}

absl::Status PostgresConnection::RunExtended(
    const std::string& sql, const std::vector<EncodedParam>& params,
    RowCallback on_row, ResultSet* absl_nullable result_out,
    int64_t* absl_nullable affected_out, const QueryOptions& options) {
  if (!IsOpen()) {
    return absl::FailedPreconditionError("PostgresConnection is not open");
  }
  ABSL_RETURN_IF_ERROR(CheckPreFlightQueryOptions(options));

  StmtCacheKey key;
  key.sql = sql;
  key.param_oids.reserve(params.size());
  for (const auto& p : params) {
    key.param_oids.push_back(p.type_oid);
  }

  write_buf_.clear();
  auto cached_it = stmt_map_.find(key);
  const bool cache_hit = (cached_it != stmt_map_.end());
  std::string stmt_name;
  std::shared_ptr<const std::vector<std::string>> cols;
  std::vector<uint16_t> result_formats;
  bool has_binary_result = false;
  bool used_binary_results = false;

  if (cache_hit) {
    stmt_lru_.splice(stmt_lru_.begin(), stmt_lru_, cached_it->second);
    stmt_name = cached_it->second->name;
    cols = cached_it->second->columns;
    if (cached_it->second->has_binary_result) {
      result_formats = cached_it->second->result_formats;
      used_binary_results = true;
    }
  } else {
    if (options_.statement_cache_capacity > 0 &&
        stmt_lru_.size() >= options_.statement_cache_capacity) {
      const CachedStmtEntry& victim = stmt_lru_.back();
      const size_t close_len = BeginFramedMessage(&write_buf_, 'C');
      write_buf_.push_back('S');
      write_buf_.append(victim.name);
      write_buf_.push_back('\0');
      EndFramedMessage(&write_buf_, close_len);
      stmt_map_.erase(victim.key);
      stmt_lru_.pop_back();
    }
    stmt_name = (options_.statement_cache_capacity > 0)
                    ? absl::StrCat("s", next_stmt_id_++)
                    : std::string{};
    AppendParseAndDescribe(&write_buf_, stmt_name, sql, params,
                           /*include_describe=*/true);
  }

  AppendBindAndExecute(
      &write_buf_, stmt_name, params,
      used_binary_results ? std::span<const uint16_t>(result_formats)
                          : std::span<const uint16_t>{});
  AppendFramedEmpty(&write_buf_, 'S');

  bool cancel_sent = false;
  ABSL_RETURN_IF_ERROR(WriteAll(write_buf_, &options, &cancel_sent));

  bool parse_complete = false;
  absl::Status query_error = absl::OkStatus();
  absl::Status callback_error = absl::OkStatus();
  bool stopped_early = false;
  int64_t affected = 0;
  size_t rows_received = 0;
  size_t bytes_received = 0;
  absl::InlinedVector<ReadContext::Cell, 32> cell_scratch;

  while (true) {
    ABSL_ASSIGN_OR_RETURN(BackendMessageView msg,
                          ReadMessageView(&options, &cancel_sent));
    if (msg.type == '1') {
      parse_complete = true;
    } else if (msg.type == 'T') {
      cols = ParseRowDescription(msg.payload, &result_formats,
                                 &has_binary_result);
      if (result_out != nullptr) {
        result_out->columns = cols;
      }
    } else if (msg.type == 'D') {
      if (query_error.ok() && callback_error.ok() && !stopped_early) {
        size_t row_bytes = 0;
        const absl::Status parse_st = ParseDataRowCells(
            msg.payload, &cell_scratch, &row_bytes,
            used_binary_results ? std::span<const uint16_t>(result_formats)
                                : std::span<const uint16_t>{});
        if (!parse_st.ok()) {
          query_error = parse_st;
          continue;
        }
        ++rows_received;
        bytes_received += row_bytes;
        if (options.max_rows > 0 && rows_received > options.max_rows) {
          callback_error = absl::ResourceExhaustedError(
              "PostgreSQL query exceeded max_rows limit");
          continue;
        }
        if (options.max_bytes > 0 && bytes_received > options.max_bytes) {
          callback_error = absl::ResourceExhaustedError(
              "PostgreSQL query exceeded max_bytes limit");
          continue;
        }
        if (on_row) {
          const std::span<const std::string> col_span =
              cols != nullptr ? std::span<const std::string>(*cols)
                              : std::span<const std::string>{};
          RowView view(col_span, std::span<const ReadContext::Cell>(
                                     cell_scratch.data(), cell_scratch.size()));
          absl::Status cb_st = on_row(view);
          if (!cb_st.ok()) {
            if (IsStopStreaming(cb_st)) {
              stopped_early = true;
            } else {
              callback_error = std::move(cb_st);
            }
          }
        } else if (result_out != nullptr) {
          if (result_out->columns == nullptr) {
            result_out->columns = cols;
          }
          std::vector<OwnedCell> owned;
          owned.reserve(cell_scratch.size());
          for (const ReadContext::Cell& c : cell_scratch) {
            OwnedCell oc;
            oc.kind = c.kind;
            if (c.kind != ReadContext::CellKind::kNull) {
              oc.bytes.assign(c.bytes.data(), c.bytes.size());
            }
            owned.push_back(std::move(oc));
          }
          result_out->rows.emplace_back(result_out->columns, std::move(owned));
        }
      }
    } else if (msg.type == 'C') {
      affected = ParseCommandTagAffected(msg.payload);
    } else if (msg.type == 'E') {
      if (query_error.ok()) {
        query_error = MapPgErrorPayload(msg.payload);
      }
    } else if (msg.type == 'S') {
      UpdateCapabilitiesFromParameterStatus(&capabilities_, msg.payload);
    } else if (msg.type == 'Z') {
      if (read_pos_ == read_buf_.size()) {
        read_buf_.clear();
        read_pos_ = 0;
      }
      if (!query_error.ok()) {
        if (cache_hit) {
          const std::optional<std::string> code = GetSqlState(query_error);
          if (code.has_value() && (*code == "26000" || *code == "0A000")) {
            auto it = stmt_map_.find(key);
            if (it != stmt_map_.end()) {
              stmt_lru_.erase(it->second);
              stmt_map_.erase(it);
            }
          }
        }
        return query_error;
      }
      if (!cache_hit && parse_complete &&
          options_.statement_cache_capacity > 0 && !stmt_name.empty()) {
        stmt_lru_.push_front(CachedStmtEntry{
            .key = key,
            .name = std::move(stmt_name),
            .columns = cols,
            .result_formats = std::move(result_formats),
            .has_binary_result = has_binary_result});
        stmt_map_.emplace(stmt_lru_.front().key, stmt_lru_.begin());
      }
      if (!callback_error.ok()) {
        return callback_error;
      }
      if (result_out != nullptr) {
        if (result_out->columns == nullptr) {
          result_out->columns = cols;
        }
        result_out->affected_rows = affected;
      }
      if (affected_out != nullptr) {
        *affected_out = affected;
      }
      return absl::OkStatus();
    }
  }
}

absl::Status PostgresConnection::RunSimple(
    const std::string& sql, ResultSet* absl_nullable result_out,
    int64_t* absl_nullable affected_out, const QueryOptions& options) {
  if (!IsOpen()) {
    return absl::FailedPreconditionError("PostgresConnection is not open");
  }
  ABSL_RETURN_IF_ERROR(CheckPreFlightQueryOptions(options));

  write_buf_.clear();
  const size_t q_len = BeginFramedMessage(&write_buf_, 'Q');
  write_buf_.append(sql);
  write_buf_.push_back('\0');
  EndFramedMessage(&write_buf_, q_len);

  bool cancel_sent = false;
  ABSL_RETURN_IF_ERROR(WriteAll(write_buf_, &options, &cancel_sent));

  absl::Status query_error = absl::OkStatus();
  absl::Status limit_error = absl::OkStatus();
  int64_t affected = 0;
  size_t rows_received = 0;
  size_t bytes_received = 0;
  std::shared_ptr<const std::vector<std::string>> cols;
  absl::InlinedVector<ReadContext::Cell, 32> cell_scratch;

  while (true) {
    ABSL_ASSIGN_OR_RETURN(BackendMessageView msg,
                          ReadMessageView(&options, &cancel_sent));
    if (msg.type == 'T') {
      cols = ParseRowDescription(msg.payload);
      if (result_out != nullptr) {
        result_out->columns = cols;
      }
    } else if (msg.type == 'D') {
      if (query_error.ok() && limit_error.ok() && result_out != nullptr) {
        size_t row_bytes = 0;
        const absl::Status parse_st =
            ParseDataRowCells(msg.payload, &cell_scratch, &row_bytes);
        if (!parse_st.ok()) {
          query_error = parse_st;
          continue;
        }
        ++rows_received;
        bytes_received += row_bytes;
        if (options.max_rows > 0 && rows_received > options.max_rows) {
          limit_error = absl::ResourceExhaustedError(
              "PostgreSQL query exceeded max_rows limit");
          continue;
        }
        if (options.max_bytes > 0 && bytes_received > options.max_bytes) {
          limit_error = absl::ResourceExhaustedError(
              "PostgreSQL query exceeded max_bytes limit");
          continue;
        }
        std::vector<OwnedCell> owned;
        owned.reserve(cell_scratch.size());
        for (const ReadContext::Cell& c : cell_scratch) {
          OwnedCell oc;
          oc.kind = c.kind;
          if (c.kind != ReadContext::CellKind::kNull) {
            oc.bytes.assign(c.bytes.data(), c.bytes.size());
          }
          owned.push_back(std::move(oc));
        }
        result_out->rows.emplace_back(cols, std::move(owned));
      }
    } else if (msg.type == 'C') {
      affected = ParseCommandTagAffected(msg.payload);
    } else if (msg.type == 'E') {
      if (query_error.ok()) {
        query_error = MapPgErrorPayload(msg.payload);
      }
    } else if (msg.type == 'S') {
      UpdateCapabilitiesFromParameterStatus(&capabilities_, msg.payload);
    } else if (msg.type == 'Z') {
      if (read_pos_ == read_buf_.size()) {
        read_buf_.clear();
        read_pos_ = 0;
      }
      if (!query_error.ok()) {
        return query_error;
      }
      if (!limit_error.ok()) {
        return limit_error;
      }
      if (result_out != nullptr) {
        result_out->affected_rows = affected;
      }
      if (affected_out != nullptr) {
        *affected_out = affected;
      }
      return absl::OkStatus();
    }
  }
}

absl::StatusOr<int64_t> PostgresConnection::RunCopyIn(
    const std::string& copy_sql, std::string_view payload,
    const QueryOptions& options) {
  if (!IsOpen()) {
    return absl::FailedPreconditionError("PostgresConnection is not open");
  }
  ABSL_RETURN_IF_ERROR(CheckPreFlightQueryOptions(options));

  write_buf_.clear();
  const size_t q_len = BeginFramedMessage(&write_buf_, 'Q');
  write_buf_.append(copy_sql);
  write_buf_.push_back('\0');
  EndFramedMessage(&write_buf_, q_len);

  bool cancel_sent = false;
  ABSL_RETURN_IF_ERROR(WriteAll(write_buf_, &options, &cancel_sent));

  absl::Status query_error = absl::OkStatus();
  int64_t copied_rows = 0;

  while (true) {
    ABSL_ASSIGN_OR_RETURN(BackendMessageView msg,
                          ReadMessageView(&options, &cancel_sent));
    if (msg.type == 'G') {
      // Server entered COPY-IN mode: stream CopyData ('d') chunks + CopyDone ('c').
      size_t off = 0;
      while (off < payload.size()) {
        const size_t chunk = std::min(kCopyChunkSize, payload.size() - off);
        write_buf_.clear();
        AppendFramedMessage(&write_buf_, 'd', payload.substr(off, chunk));
        ABSL_RETURN_IF_ERROR(WriteAll(write_buf_, &options, &cancel_sent));
        off += chunk;
      }
      write_buf_.clear();
      AppendFramedEmpty(&write_buf_, 'c');
      ABSL_RETURN_IF_ERROR(WriteAll(write_buf_, &options, &cancel_sent));
    } else if (msg.type == 'C') {
      copied_rows = ParseCommandTagAffected(msg.payload);
    } else if (msg.type == 'E') {
      if (query_error.ok()) {
        query_error = MapPgErrorPayload(msg.payload);
      }
    } else if (msg.type == 'Z') {
      if (read_pos_ == read_buf_.size()) {
        read_buf_.clear();
        read_pos_ = 0;
      }
      if (!query_error.ok()) {
        return query_error;
      }
      return copied_rows;
    }
  }
}

absl::StatusOr<ResultSet> PostgresConnection::Query(
    const class Query& query, const QueryOptions& options) {
  ABSL_RETURN_IF_ERROR(
      CheckExecutionPolicy(query, options_.policy, options_.catalogue.get()));
  ABSL_ASSIGN_OR_RETURN(
      auto rendered, query.Render(Dialect::kPostgres, &capabilities_));
  ABSL_ASSIGN_OR_RETURN(auto encoded,
                        EncodeParamSpan<EncodedParam>(rendered.params));
  ResultSet rs;
  ABSL_RETURN_IF_ERROR(
      RunExtended(rendered.sql, encoded, nullptr, &rs, nullptr, options));
  return rs;
}

absl::StatusOr<int64_t> PostgresConnection::Execute(
    const class Query& query, const QueryOptions& options) {
  ABSL_RETURN_IF_ERROR(
      CheckExecutionPolicy(query, options_.policy, options_.catalogue.get()));
  ABSL_ASSIGN_OR_RETURN(
      auto rendered, query.Render(Dialect::kPostgres, &capabilities_));
  ABSL_ASSIGN_OR_RETURN(auto encoded,
                        EncodeParamSpan<EncodedParam>(rendered.params));
  int64_t affected = 0;
  ABSL_RETURN_IF_ERROR(
      RunExtended(rendered.sql, encoded, nullptr, nullptr, &affected, options));
  return affected;
}

absl::Status PostgresConnection::QueryRows(const class Query& query,
                                           RowCallback on_row,
                                           const QueryOptions& options) {
  ABSL_RETURN_IF_ERROR(
      CheckExecutionPolicy(query, options_.policy, options_.catalogue.get()));
  ABSL_ASSIGN_OR_RETURN(
      auto rendered, query.Render(Dialect::kPostgres, &capabilities_));
  ABSL_ASSIGN_OR_RETURN(auto encoded,
                        EncodeParamSpan<EncodedParam>(rendered.params));
  return RunExtended(rendered.sql, encoded, std::move(on_row), nullptr, nullptr,
                     options);
}

absl::StatusOr<ResultSet> PostgresConnection::QueryRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this PostgreSQL connection");
  }
  ABSL_ASSIGN_OR_RETURN(auto encoded,
                        EncodeParamSpan<EncodedParam>(raw.params()));
  ResultSet rs;
  ABSL_RETURN_IF_ERROR(
      RunExtended(raw.sql(), encoded, nullptr, &rs, nullptr, options));
  return rs;
}

absl::StatusOr<int64_t> PostgresConnection::ExecuteRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this PostgreSQL connection");
  }
  int64_t affected = 0;
  if (!raw.params().empty()) {
    ABSL_ASSIGN_OR_RETURN(auto encoded,
                          EncodeParamSpan<EncodedParam>(raw.params()));
    ABSL_RETURN_IF_ERROR(RunExtended(raw.sql(), encoded, nullptr, nullptr,
                                     &affected, options));
    return affected;
  }
  ABSL_RETURN_IF_ERROR(RunSimple(raw.sql(), nullptr, &affected, options));
  return affected;
}

// ============================================================================
// Async Event-Driven Pipelined PGWire v3 Engine over libuv (PostgresPool::Engine)
// ============================================================================

struct PostgresPool::SharedCapabilities {
  static constexpr size_t kCacheLineBytes = 128;

  SharedCapabilities() {
    static std::atomic<uint64_t> g_next_id{1};
    id_ = g_next_id.fetch_add(1, std::memory_order_relaxed);
  }

  // Lock-free hot path using per-thread cached snapshot keyed by (id_, version).
  BackendCapabilities Snapshot() const {
    const uint64_t v = version_.load(std::memory_order_acquire);
    struct ThreadCache {
      uint64_t id = 0;
      uint64_t version = 0;
      BackendCapabilities caps = BackendCapabilities::DefaultPostgres();
    };
    thread_local ThreadCache tl_cache;
    if (tl_cache.id == id_ && tl_cache.version == v) {
      return tl_cache.caps;
    }
    thread::MutexLock lock(&mu_);
    tl_cache.id = id_;
    tl_cache.version = version_.load(std::memory_order_acquire);
    tl_cache.caps = caps_;
    return tl_cache.caps;
  }

  void ApplyParameterStatus(std::string_view payload) {
    // Fast pre-lock key filter: ignore the ~10 non-capability PG parameters
    // (client_encoding, TimeZone, DateStyle, etc.) without taking any lock.
    const size_t nul = payload.find('\0');
    if (nul == std::string_view::npos) {
      return;
    }
    const std::string_view key = payload.substr(0, nul);
    if (key != "server_version" && key != "server_version_num" &&
        key != "default_transaction_read_only") {
      return;
    }
    thread::MutexLock lock(&mu_);
    const std::string prev_ver = caps_.engine_version;
    const int64_t prev_num = caps_.version_number;
    const bool prev_ro = caps_.read_only;
    UpdateCapabilitiesFromParameterStatus(&caps_, payload);
    if (caps_.engine_version != prev_ver || caps_.version_number != prev_num ||
        caps_.read_only != prev_ro) {
      version_.fetch_add(1, std::memory_order_release);
    }
  }

 private:
  uint64_t id_ = 0;
  alignas(kCacheLineBytes) std::atomic<uint64_t> version_{1};
  alignas(kCacheLineBytes) mutable thread::Mutex mu_;
  BackendCapabilities caps_ ABSL_GUARDED_BY(mu_) =
      BackendCapabilities::DefaultPostgres();
};

struct PostgresPool::WireParam {
  uint32_t type_oid = 0;
  int16_t wire_format = 0;
  bool is_null = false;
  std::string payload{};
  std::shared_ptr<const std::string> shared_payload{};

  [[nodiscard]] std::string_view payload_view() const noexcept {
    if (shared_payload != nullptr) {
      return *shared_payload;
    }
    return payload;
  }
};

struct alignas(128) PostgresPool::Engine
    : public std::enable_shared_from_this<PostgresPool::Engine> {
  static constexpr size_t kCacheLineBytes = 128;
  struct StmtCacheKeyView {
    std::string_view sql{};
    std::span<const uint32_t> param_oids{};
  };

  struct StmtCacheKey {
    std::string sql{};
    absl::InlinedVector<uint32_t, 8> param_oids{};

    bool operator==(const StmtCacheKey& other) const noexcept {
      return sql == other.sql && param_oids == other.param_oids;
    }

    static std::string_view OidBytes(std::span<const uint32_t> oids) noexcept {
      return std::string_view(reinterpret_cast<const char*>(oids.data()),
                              oids.size() * sizeof(uint32_t));
    }

    template <typename H>
    friend H AbslHashValue(H h, const StmtCacheKey& k) {
      return H::combine(std::move(h), std::string_view(k.sql),
                        OidBytes(k.param_oids));
    }
  };

  struct StmtCacheKeyHash {
    using is_transparent = void;
    size_t operator()(const StmtCacheKey& k) const noexcept {
      return absl::HashOf(std::string_view(k.sql),
                          StmtCacheKey::OidBytes(k.param_oids));
    }
    size_t operator()(const StmtCacheKeyView& k) const noexcept {
      return absl::HashOf(k.sql, StmtCacheKey::OidBytes(k.param_oids));
    }
  };

  struct StmtCacheKeyEq {
    using is_transparent = void;
    static bool SpanEq(std::span<const uint32_t> a,
                       std::span<const uint32_t> b) noexcept {
      return a.size() == b.size() &&
             (a.empty() ||
              std::memcmp(a.data(), b.data(), a.size() * sizeof(uint32_t)) ==
                  0);
    }
    bool operator()(const StmtCacheKey& a,
                    const StmtCacheKey& b) const noexcept {
      return a.sql == b.sql && SpanEq(a.param_oids, b.param_oids);
    }
    bool operator()(const StmtCacheKey& a,
                    const StmtCacheKeyView& b) const noexcept {
      return a.sql == b.sql && SpanEq(a.param_oids, b.param_oids);
    }
    bool operator()(const StmtCacheKeyView& a,
                    const StmtCacheKey& b) const noexcept {
      return a.sql == b.sql && SpanEq(a.param_oids, b.param_oids);
    }
  };

  struct StmtMeta {
    std::shared_ptr<const std::vector<std::string>> columns{};
    std::vector<uint16_t> result_formats{};
    bool has_binary_result = false;
  };

  struct CachedStmtEntry {
    StmtCacheKey key{};
    std::string name{};
    std::shared_ptr<StmtMeta> meta{};
  };

  enum class OpKind : uint8_t {
    kQueryResult,
    kExecute,
    kQueryRows,
    kPing,
    kBeginTx,
    kCopyIn,
  };

  struct QueryOp {
    OpKind kind = OpKind::kQueryResult;
    uint64_t target_conn_id = 0;  // 0 = pool-dispatched, >0 = pinned to tx conn
    bool use_simple_query = false;
    std::string sql{};
    std::vector<WireParam> params{};
    std::string copy_payload{};
    RowCallback on_row{};
    size_t max_rows = 0;
    size_t max_bytes = 0;
    std::optional<absl::Duration> custom_timeout{};
    std::shared_ptr<std::atomic<bool>> cancel_flag{};

    int attempt = 0;
    bool rows_emitted = false;
    bool stopped_early = false;
    bool cache_hit = false;
    bool used_binary_results = false;
    bool expects_sync = true;
    bool release_exclusive_on_done = false;
    bool cancel_sent = false;
    bool cancelled_by_flag = false;
    uint64_t cancel_grace_deadline_ms = 0;
    size_t rows_received = 0;
    size_t bytes_received = 0;

    std::optional<StmtCacheKey> parsed_cache_key{};
    std::shared_ptr<StmtMeta> stmt_meta{};
    ResultSet result{};
    absl::Status query_error = absl::OkStatus();
    absl::Status callback_error = absl::OkStatus();
    uint64_t deadline_ms = 0;

    std::optional<a11::Promise<ResultSet>> result_promise;
    std::optional<a11::Promise<a11::Unit>> unit_promise;
    std::optional<a11::Promise<uint64_t>> tx_promise;
    std::optional<a11::Promise<int64_t>> int64_promise;

    void Fail(const absl::Status& st) {
      if (result_promise.has_value()) {
        (void)result_promise->SetStatus(st);
        result_promise.reset();
      }
      if (unit_promise.has_value()) {
        (void)unit_promise->SetStatus(st);
        unit_promise.reset();
      }
      if (tx_promise.has_value()) {
        (void)tx_promise->SetStatus(st);
        tx_promise.reset();
      }
      if (int64_promise.has_value()) {
        (void)int64_promise->SetStatus(st);
        int64_promise.reset();
      }
    }

    void Succeed(uint64_t conn_id) {
      if (result_promise.has_value()) {
        (void)result_promise->SetValue(std::move(result));
        result_promise.reset();
      }
      if (unit_promise.has_value()) {
        (void)unit_promise->SetValue(a11::Unit{});
        unit_promise.reset();
      }
      if (tx_promise.has_value()) {
        (void)tx_promise->SetValue(conn_id);
        tx_promise.reset();
      }
      if (int64_promise.has_value()) {
        (void)int64_promise->SetValue(result.affected_rows);
        int64_promise.reset();
      }
    }
  };

  struct ReleaseTxCmd {
    uint64_t conn_id = 0;
    bool healthy = true;
  };

  struct PrewarmCmd {
    size_t count = 0;
  };

  struct ShutdownCmd {};

  using Command = std::variant<QueryOp, ReleaseTxCmd, PrewarmCmd, ShutdownCmd>;

  enum class ConnState : uint8_t {
    kTcpConnecting,
    kSslNegotiate,
    kTlsHandshake,
    kAuthenticating,
    kReady,
    kClosing,
  };

  struct AsyncConn {
    Engine* absl_nullable engine = nullptr;
    uint64_t id = 0;
    int fd = -1;
    uv_poll_t poll{};
    bool poll_initialized = false;
    int poll_events = 0;
    SSL* absl_nullable ssl = nullptr;
    ConnState state = ConnState::kTcpConnecting;
    bool exclusive = false;
    bool want_write = false;
    bool ssl_read_wants_write = false;
    bool ssl_write_wants_read = false;
    uint64_t connect_deadline_ms = 0;

    int32_t backend_pid = 0;
    int32_t backend_secret = 0;

    std::string write_buf{};
    size_t write_pos = 0;
    std::string read_buf{};
    size_t read_pos = 0;

    // SCRAM-SHA-256 handshake state.
    std::string scram_client_nonce{};
    std::string scram_client_first_bare{};
    std::string scram_expected_server_sig{};

    std::list<CachedStmtEntry> stmt_lru{};
    absl::flat_hash_map<StmtCacheKey, std::list<CachedStmtEntry>::iterator,
                        StmtCacheKeyHash, StmtCacheKeyEq>
        stmt_map{};
    uint64_t next_stmt_id = 1;
    bool ping_prepared = false;
    bool needs_sync = false;
    bool batch_errored = false;
    std::deque<QueryOp> in_flight{};
    absl::InlinedVector<ReadContext::Cell, 32> cell_scratch{};

    ~AsyncConn() {
      if (ssl != nullptr) {
        SSL_free(ssl);
        ssl = nullptr;
      }
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  };

  struct PendingCancel {
    Engine* absl_nullable engine = nullptr;
    uint64_t id = 0;
    int fd = -1;
    uv_poll_t poll{};
    bool poll_initialized = false;
    bool closing = false;
    std::string packet{};
    size_t written = 0;
    uint64_t deadline_ms = 0;

    ~PendingCancel() {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  };

  Engine(PostgresOptions options,
         std::shared_ptr<SharedCapabilities> shared_caps)
      : options_(std::move(options)), shared_caps_(std::move(shared_caps)) {
    if (options_.pool_size == 0) {
      options_.pool_size = 1;
    }
    if (options_.max_pipeline_depth == 0) {
      options_.max_pipeline_depth = 1;
    }
    overload_threshold_ = std::max<size_t>(
        16, options_.pool_size * options_.max_pipeline_depth);
    options_.ssl_mode = absl::AsciiStrToLower(options_.ssl_mode);
    Start();
  }

  ~Engine() { Close(); }

  [[nodiscard]] bool IsOverloaded() const noexcept {
    return overloaded_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] bool IsClosed() const noexcept {
    return closed_hint_.load(std::memory_order_relaxed);
  }

  void Start() {
    if (options_.use_shared_uv_loop) {
      loop_ptr_ = a11::uv::UvExecutor::Instance().loop()->raw();
      auto init_on_loop = [this]() {
        uv_timer_init(loop_ptr_, &timer_);
        timer_.data = this;
        timer_initialized_ = true;
        uv_timer_start(&timer_, &Engine::OnTimer, 50, 50);

        uv_check_init(loop_ptr_, &check_);
        check_.data = this;
        check_initialized_ = true;

        thread::MutexLock lock(&start_mu_);
        started_ = true;
        start_cv_.SignalAll();
      };
      if (a11::uv::UvExecutor::Instance().IsLoopThread()) {
        init_on_loop();
      } else {
        (void)a11::uv::UvExecutor::Instance().Post(std::move(init_on_loop),
                                                   this);
        thread::MutexLock lock(&start_mu_);
        while (!started_) {
          start_cv_.Wait(&start_mu_);
        }
      }
      return;
    }

    thread_ = std::thread([this]() { LoopMain(); });
    thread::MutexLock lock(&start_mu_);
    while (!started_) {
      start_cv_.Wait(&start_mu_);
    }
  }

  void Close() {
    closed_hint_.store(true, std::memory_order_relaxed);
    if (options_.use_shared_uv_loop) {
      bool first_close = false;
      {
        thread::MutexLock lock(&queue_mu_);
        if (!closed_) {
          closed_ = true;
          first_close = true;
        }
      }
      if (first_close) {
        if (a11::uv::UvExecutor::Instance().IsLoopThread()) {
          ShutdownOnLoop();
        } else {
          (void)a11::uv::UvExecutor::Instance().Post(
              [this]() { ShutdownOnLoop(); }, this);
        }
      }
      if (!a11::uv::UvExecutor::Instance().IsLoopThread()) {
        thread::MutexLock lock(&start_mu_);
        while (!shutdown_complete_) {
          start_cv_.Wait(&start_mu_);
        }
      }
      return;
    }

    std::thread to_join;
    bool on_loop_thread = false;
    {
      thread::MutexLock lock(&queue_mu_);
      if (!closed_) {
        closed_ = true;
        incoming_.push_back(ShutdownCmd{});
        wakeup_armed_ = true;
        uv_async_send(&wake_);
      }
      on_loop_thread =
          thread_.joinable() && (std::this_thread::get_id() == thread_.get_id());
      if (thread_.joinable() && !on_loop_thread) {
        to_join = std::move(thread_);
      }
    }
    if (to_join.joinable()) {
      to_join.join();
    } else if (!on_loop_thread) {
      thread::MutexLock lock(&start_mu_);
      while (!shutdown_complete_) {
        start_cv_.Wait(&start_mu_);
      }
    }
  }

  bool IsOnLoopThread() const {
    return options_.use_shared_uv_loop &&
           a11::uv::UvExecutor::Instance().IsLoopThread();
  }

  bool Enqueue(Command cmd) {
    if (IsOnLoopThread()) {
      if (shutting_down_) {
        return false;
      }
      HandleCommandOnLoop(std::move(cmd));
      if (!shutting_down_) {
        DispatchPending(/*defer_flush=*/true);
      }
      return true;
    }
    bool post_shared_wake = false;
    {
      thread::MutexLock lock(&queue_mu_);
      if (closed_) {
        return false;
      }
      incoming_.push_back(std::move(cmd));
      if (!overloaded_.load(std::memory_order_relaxed) &&
          incoming_.size() >= overload_threshold_) {
        overloaded_.store(true, std::memory_order_relaxed);
      }
      // Coalesce wakeups strictly to the false -> true armed transition.
      if (!wakeup_armed_) {
        wakeup_armed_ = true;
        if (options_.use_shared_uv_loop) {
          post_shared_wake = true;
        } else {
          // Invoke uv_async_send under queue_mu_ so Close() cannot tear down
          // `wake_` concurrently with a wakeup signal.
          uv_async_send(&wake_);
        }
      }
    }
    if (post_shared_wake) {
      (void)a11::uv::UvExecutor::Instance().Post(
          [this]() { DrainIncoming(); }, this);
    }
    return true;
  }

  a11::Future<ResultSet> SubmitQuery(std::string sql,
                                     std::vector<WireParam> params,
                                     bool use_simple_query,
                                     const QueryOptions& options,
                                     uint64_t target_conn_id = 0) {
    if (absl::Status pre = CheckPreFlightQueryOptions(options); !pre.ok()) {
      return a11::FailedFuture<ResultSet>(std::move(pre));
    }
    a11::Promise<ResultSet> p;
    a11::Future<ResultSet> f = p.future();
    QueryOp op;
    op.kind = OpKind::kQueryResult;
    op.target_conn_id = target_conn_id;
    op.use_simple_query = use_simple_query;
    op.sql = std::move(sql);
    op.params = std::move(params);
    op.max_rows = options.max_rows;
    op.max_bytes = options.max_bytes;
    op.custom_timeout = options.timeout;
    op.cancel_flag = options.cancel_flag;
    op.result_promise.emplace(std::move(p));
    if (!Enqueue(std::move(op))) {
      return a11::FailedFuture<ResultSet>(
          absl::FailedPreconditionError("PostgresPool is closed"));
    }
    return f;
  }

  a11::Future<a11::Unit> SubmitQueryRows(std::string sql,
                                         std::vector<WireParam> params,
                                         RowCallback on_row,
                                         const QueryOptions& options,
                                         uint64_t target_conn_id = 0) {
    if (absl::Status pre = CheckPreFlightQueryOptions(options); !pre.ok()) {
      return a11::FailedTask(std::move(pre));
    }
    a11::Promise<a11::Unit> p;
    a11::Future<a11::Unit> f = p.future();
    QueryOp op;
    op.kind = OpKind::kQueryRows;
    op.target_conn_id = target_conn_id;
    op.use_simple_query = false;
    op.sql = std::move(sql);
    op.params = std::move(params);
    op.on_row = std::move(on_row);
    op.max_rows = options.max_rows;
    op.max_bytes = options.max_bytes;
    op.custom_timeout = options.timeout;
    op.cancel_flag = options.cancel_flag;
    op.unit_promise.emplace(std::move(p));
    if (!Enqueue(std::move(op))) {
      return a11::FailedTask(
          absl::FailedPreconditionError("PostgresPool is closed"));
    }
    return f;
  }

  a11::Future<int64_t> SubmitExecute(std::string sql,
                                     std::vector<WireParam> params,
                                     bool use_simple_query,
                                     const QueryOptions& options,
                                     uint64_t target_conn_id = 0) {
    if (absl::Status pre = CheckPreFlightQueryOptions(options); !pre.ok()) {
      return a11::FailedFuture<int64_t>(std::move(pre));
    }
    a11::Promise<int64_t> p;
    a11::Future<int64_t> f = p.future();
    QueryOp op;
    op.kind = OpKind::kExecute;
    op.target_conn_id = target_conn_id;
    op.use_simple_query = use_simple_query;
    op.sql = std::move(sql);
    op.params = std::move(params);
    op.custom_timeout = options.timeout;
    op.cancel_flag = options.cancel_flag;
    op.int64_promise.emplace(std::move(p));
    if (!Enqueue(std::move(op))) {
      return a11::FailedFuture<int64_t>(
          absl::FailedPreconditionError("PostgresPool is closed"));
    }
    return f;
  }

  a11::Future<int64_t> SubmitCopyIn(std::string copy_sql, std::string payload,
                                    const QueryOptions& options,
                                    uint64_t target_conn_id = 0) {
    if (absl::Status pre = CheckPreFlightQueryOptions(options); !pre.ok()) {
      return a11::FailedFuture<int64_t>(std::move(pre));
    }
    a11::Promise<int64_t> p;
    a11::Future<int64_t> f = p.future();
    QueryOp op;
    op.kind = OpKind::kCopyIn;
    op.target_conn_id = target_conn_id;
    op.use_simple_query = true;
    op.sql = std::move(copy_sql);
    op.copy_payload = std::move(payload);
    op.custom_timeout = options.timeout;
    op.cancel_flag = options.cancel_flag;
    op.int64_promise.emplace(std::move(p));
    if (!Enqueue(std::move(op))) {
      return a11::FailedFuture<int64_t>(
          absl::FailedPreconditionError("PostgresPool is closed"));
    }
    return f;
  }

  a11::Future<a11::Unit> SubmitPing() {
    a11::Promise<a11::Unit> p;
    a11::Future<a11::Unit> f = p.future();
    QueryOp op;
    op.kind = OpKind::kPing;
    op.unit_promise.emplace(std::move(p));
    if (!Enqueue(std::move(op))) {
      return a11::FailedTask(
          absl::FailedPreconditionError("PostgresPool is closed"));
    }
    return f;
  }

  a11::Future<uint64_t> SubmitBeginTx(std::string begin_sql) {
    a11::Promise<uint64_t> p;
    a11::Future<uint64_t> f = p.future();
    QueryOp op;
    op.kind = OpKind::kBeginTx;
    op.use_simple_query = true;
    op.sql = std::move(begin_sql);
    op.tx_promise.emplace(std::move(p));
    if (!Enqueue(std::move(op))) {
      return a11::FailedFuture<uint64_t>(
          absl::FailedPreconditionError("PostgresPool is closed"));
    }
    return f;
  }

  void SubmitReleaseTx(uint64_t conn_id, bool healthy) {
    (void)Enqueue(ReleaseTxCmd{conn_id, healthy});
  }

  void SubmitPrewarm(size_t count) {
    if (count > 0) {
      (void)Enqueue(PrewarmCmd{count});
    }
  }

 private:
  void LoopMain() {
    uv_loop_init(&owned_loop_);
    loop_ptr_ = &owned_loop_;
    uv_async_init(loop_ptr_, &wake_, &Engine::OnWake);
    wake_.data = this;
    uv_timer_init(loop_ptr_, &timer_);
    timer_.data = this;
    timer_initialized_ = true;
    uv_timer_start(&timer_, &Engine::OnTimer, 50, 50);

    {
      thread::MutexLock lock(&start_mu_);
      started_ = true;
      start_cv_.SignalAll();
    }

    uv_run(loop_ptr_, UV_RUN_DEFAULT);

    if (cached_ssl_session_ != nullptr) {
      SSL_SESSION_free(cached_ssl_session_);
      cached_ssl_session_ = nullptr;
    }
    if (shared_ssl_ctx_ != nullptr) {
      SSL_CTX_free(shared_ssl_ctx_);
      shared_ssl_ctx_ = nullptr;
    }
    uv_loop_close(&owned_loop_);

    thread::MutexLock lock(&start_mu_);
    shutdown_complete_ = true;
    start_cv_.SignalAll();
  }

  static void OnWake(uv_async_t* absl_nonnull handle) {
    auto* absl_nullable self = static_cast<Engine*>(handle->data);
    if (self != nullptr) {
      self->DrainIncoming();
    }
  }

  static void OnTimer(uv_timer_t* absl_nonnull handle) {
    auto* absl_nullable self = static_cast<Engine*>(handle->data);
    if (self != nullptr) {
      self->CheckTimeouts();
    }
  }

  static void OnCheckFlush(uv_check_t* absl_nonnull handle) {
    auto* absl_nullable self = static_cast<Engine*>(handle->data);
    if (self != nullptr) {
      self->FlushDeferredWrites();
    }
  }

  static void OnAuxHandleClosed(uv_handle_t* absl_nonnull handle) {
    auto* absl_nullable self = static_cast<Engine*>(handle->data);
    if (self != nullptr) {
      self->OnOneHandleClosed();
    }
  }

  void OnOneHandleClosed() {
    if (pending_close_handles_ > 0) {
      --pending_close_handles_;
    }
    MaybeCompleteSharedShutdown();
  }

  void MaybeCompleteSharedShutdown() {
    if (!options_.use_shared_uv_loop || !shutting_down_ ||
        pending_close_handles_ > 0 || !closing_conns_.empty() ||
        !closing_cancels_.empty()) {
      return;
    }
    if (cached_ssl_session_ != nullptr) {
      SSL_SESSION_free(cached_ssl_session_);
      cached_ssl_session_ = nullptr;
    }
    if (shared_ssl_ctx_ != nullptr) {
      SSL_CTX_free(shared_ssl_ctx_);
      shared_ssl_ctx_ = nullptr;
    }
    thread::MutexLock lock(&start_mu_);
    shutdown_complete_ = true;
    start_cv_.SignalAll();
  }

  static void OnPoll(uv_poll_t* absl_nonnull handle, int status, int events) {
    auto* absl_nullable conn = static_cast<AsyncConn*>(handle->data);
    if (conn == nullptr || conn->engine == nullptr ||
        conn->state == ConnState::kClosing) {
      return;
    }
    conn->engine->HandlePollEvent(conn, status, events);
  }

  static void OnPollClosed(uv_handle_t* absl_nonnull handle) {
    auto* absl_nullable conn = static_cast<AsyncConn*>(handle->data);
    if (conn == nullptr || conn->engine == nullptr) {
      return;
    }
    Engine* absl_nonnull engine = conn->engine;
    engine->closing_conns_.erase(conn->id);
    engine->OnOneHandleClosed();
  }

  static void OnCancelPoll(uv_poll_t* absl_nonnull handle, int status,
                           int events) {
    auto* absl_nullable cancel = static_cast<PendingCancel*>(handle->data);
    if (cancel == nullptr || cancel->engine == nullptr || cancel->closing) {
      return;
    }
    cancel->engine->HandleCancelPoll(cancel, status, events);
  }

  static void OnCancelClosed(uv_handle_t* absl_nonnull handle) {
    auto* absl_nullable cancel = static_cast<PendingCancel*>(handle->data);
    if (cancel == nullptr || cancel->engine == nullptr) {
      return;
    }
    Engine* absl_nonnull engine = cancel->engine;
    engine->closing_cancels_.erase(cancel->id);
    engine->OnOneHandleClosed();
  }

  uint64_t NowMs() { return uv_now(loop_ptr_); }

  void CloseCancelConn(PendingCancel* absl_nonnull cancel) {
    if (cancel->closing) {
      return;
    }
    cancel->closing = true;
    const uint64_t id = cancel->id;
    auto it = active_cancels_.find(id);
    if (it == active_cancels_.end()) {
      return;
    }
    if (cancel->poll_initialized) {
      uv_poll_stop(&cancel->poll);
      std::unique_ptr<PendingCancel> owned = std::move(it->second);
      active_cancels_.erase(it);
      PendingCancel* absl_nonnull raw = owned.get();
      closing_cancels_.emplace(id, std::move(owned));
      ++pending_close_handles_;
      uv_close(reinterpret_cast<uv_handle_t*>(&raw->poll),
               &Engine::OnCancelClosed);
    } else {
      active_cancels_.erase(it);
    }
  }

  void HandleCancelPoll(PendingCancel* absl_nonnull cancel, int status,
                        int /*events*/) {
    if (status < 0) {
      CloseCancelConn(cancel);
      return;
    }
    while (cancel->written < cancel->packet.size()) {
      const ssize_t n = ::send(cancel->fd, cancel->packet.data() + cancel->written,
                               cancel->packet.size() - cancel->written,
#ifdef MSG_NOSIGNAL
                               MSG_NOSIGNAL
#else
                               0
#endif
      );
      if (n > 0) {
        cancel->written += static_cast<size_t>(n);
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return;
      }
      CloseCancelConn(cancel);
      return;
    }
    CloseCancelConn(cancel);
  }

  void SendCancelRequestAsync(int32_t backend_pid, int32_t backend_secret) {
    if (shutting_down_ || backend_pid == 0 || !has_cached_addr_) {
      return;
    }
    const int sock = ::socket(cached_family_, cached_socktype_, cached_protocol_);
    if (sock < 0) {
      return;
    }
    ConfigureSocketOptions(sock);
    const int rc = ::connect(
        sock, reinterpret_cast<const struct sockaddr*>(&cached_addr_),
        cached_addr_len_);
    if (rc < 0 && errno != EINPROGRESS) {
      ::close(sock);
      return;
    }

    std::string pkt = BuildCancelPacket(backend_pid, backend_secret);
    size_t written = 0;
    if (rc == 0) {
      while (written < pkt.size()) {
        const ssize_t n = ::send(sock, pkt.data() + written,
                                 pkt.size() - written,
#ifdef MSG_NOSIGNAL
                                 MSG_NOSIGNAL
#else
                                 0
#endif
        );
        if (n > 0) {
          written += static_cast<size_t>(n);
          continue;
        }
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          break;
        }
        ::close(sock);
        return;
      }
      if (written == pkt.size()) {
        ::close(sock);
        return;
      }
    }

    auto cancel = std::make_unique<PendingCancel>();
    cancel->engine = this;
    cancel->id = next_cancel_id_++;
    cancel->fd = sock;
    cancel->packet = std::move(pkt);
    cancel->written = written;
    cancel->deadline_ms = NowMs() + kCancelGraceMs;
    if (uv_poll_init_socket(loop_ptr_, &cancel->poll, sock) != 0) {
      return;
    }
    cancel->poll_initialized = true;
    cancel->poll.data = cancel.get();
    PendingCancel* absl_nonnull raw = cancel.get();
    active_cancels_.emplace(raw->id, std::move(cancel));
    uv_poll_start(&raw->poll, UV_WRITABLE, &Engine::OnCancelPoll);
  }

  void ScheduleDeferredFlush(AsyncConn* absl_nonnull conn) {
    for (AsyncConn* absl_nonnull existing : deferred_flush_conns_) {
      if (existing == conn) {
        return;
      }
    }
    deferred_flush_conns_.push_back(conn);
    if (check_initialized_ && !check_active_) {
      check_active_ = true;
      uv_check_start(&check_, &Engine::OnCheckFlush);
    }
  }

  void AppendSyncIfNeeded(AsyncConn* absl_nonnull conn) {
    if (!conn->needs_sync) {
      return;
    }
    conn->needs_sync = false;
    AppendFramedEmpty(&conn->write_buf, 'S');
    if (!conn->in_flight.empty()) {
      conn->in_flight.back().expects_sync = true;
    }
  }

  void FlushDeferredWrites() {
    if (check_active_) {
      check_active_ = false;
      uv_check_stop(&check_);
    }
    if (deferred_flush_conns_.empty() || shutting_down_) {
      deferred_flush_conns_.clear();
      return;
    }
    absl::InlinedVector<AsyncConn* absl_nonnull, 16> batch;
    batch.swap(deferred_flush_conns_);
    for (AsyncConn* absl_nonnull c : batch) {
      if (c->state == ConnState::kReady) {
        AppendSyncIfNeeded(c);
        FlushWrites(c);
      }
    }
  }

  void HandleCommandOnLoop(Command cmd) {
    if (std::holds_alternative<ShutdownCmd>(cmd)) {
      ShutdownOnLoop();
      return;
    }
    if (auto* absl_nullable pw = std::get_if<PrewarmCmd>(&cmd); pw != nullptr) {
      if (!shutting_down_) {
        const size_t target = std::min(pw->count, options_.pool_size);
        while (conns_.size() < target) {
          if (!StartNewConnection().ok()) {
            break;
          }
        }
      }
      return;
    }
    if (auto* absl_nullable rel = std::get_if<ReleaseTxCmd>(&cmd);
        rel != nullptr) {
      auto it = conns_.find(rel->conn_id);
      if (it != conns_.end()) {
        AsyncConn* absl_nonnull conn = it->second.get();
        conn->exclusive = false;
        if (!rel->healthy || conn->state != ConnState::kReady ||
            !conn->in_flight.empty()) {
          FailAndCloseConn(
              conn, absl::UnavailableError("PostgreSQL transaction closed"));
        }
      }
      return;
    }
    QueryOp& op = std::get<QueryOp>(cmd);
    if (shutting_down_) {
      op.Fail(absl::FailedPreconditionError("PostgresPool is closed"));
      return;
    }
    if (op.cancel_flag != nullptr &&
        op.cancel_flag->load(std::memory_order_acquire)) {
      op.Fail(CancelledStatus("PostgreSQL query cancelled before dispatch"));
      return;
    }
    uint64_t timeout_ms =
        static_cast<uint64_t>(std::max(1000, options_.io_timeout_ms));
    if (op.custom_timeout.has_value()) {
      const int64_t ms = absl::ToInt64Milliseconds(*op.custom_timeout);
      if (ms <= 0) {
        op.Fail(absl::DeadlineExceededError(
            "PostgreSQL query deadline already exceeded"));
        return;
      }
      timeout_ms = static_cast<uint64_t>(ms);
    }
    op.deadline_ms = NowMs() + timeout_ms;
    if (op.target_conn_id != 0) {
      auto it = conns_.find(op.target_conn_id);
      if (it == conns_.end() || it->second->state != ConnState::kReady) {
        op.Fail(absl::UnavailableError(
            "PostgreSQL transaction connection is no longer open"));
      } else {
        EnqueueOnConn(it->second.get(), std::move(op));
      }
    } else if (op.kind == OpKind::kBeginTx || op.kind == OpKind::kCopyIn) {
      pending_exclusive_.push_back(std::move(op));
    } else {
      pending_queries_.push_back(std::move(op));
    }
  }

  void DrainIncoming() {
    drain_buf_.clear();
    {
      thread::MutexLock lock(&queue_mu_);
      drain_buf_.swap(incoming_);
      wakeup_armed_ = false;
    }
    for (Command& cmd : drain_buf_) {
      HandleCommandOnLoop(std::move(cmd));
      if (shutting_down_) {
        drain_buf_.clear();
        return;
      }
    }
    drain_buf_.clear();
    DispatchPending(/*defer_flush=*/false);
  }

  void ShutdownOnLoop() {
    if (shutting_down_) {
      return;
    }
    shutting_down_ = true;
    deferred_flush_conns_.clear();
    const absl::Status closed_st =
        absl::FailedPreconditionError("PostgresPool is closed");
    while (!pending_queries_.empty()) {
      pending_queries_.front().Fail(closed_st);
      pending_queries_.pop_front();
    }
    while (!pending_exclusive_.empty()) {
      pending_exclusive_.front().Fail(closed_st);
      pending_exclusive_.pop_front();
    }
    std::vector<uint64_t> ids;
    ids.reserve(conns_.size());
    for (const auto& [id, unused] : conns_) {
      (void)unused;
      ids.push_back(id);
    }
    for (uint64_t id : ids) {
      auto it = conns_.find(id);
      if (it != conns_.end()) {
        FailAndCloseConn(it->second.get(), closed_st);
      }
    }
    std::vector<uint64_t> cancel_ids;
    cancel_ids.reserve(active_cancels_.size());
    for (const auto& [id, unused] : active_cancels_) {
      (void)unused;
      cancel_ids.push_back(id);
    }
    for (uint64_t id : cancel_ids) {
      auto it = active_cancels_.find(id);
      if (it != active_cancels_.end()) {
        CloseCancelConn(it->second.get());
      }
    }
    if (timer_initialized_) {
      timer_initialized_ = false;
      uv_timer_stop(&timer_);
      ++pending_close_handles_;
      uv_close(reinterpret_cast<uv_handle_t*>(&timer_),
               &Engine::OnAuxHandleClosed);
    }
    if (check_initialized_) {
      check_initialized_ = false;
      if (check_active_) {
        check_active_ = false;
        uv_check_stop(&check_);
      }
      ++pending_close_handles_;
      uv_close(reinterpret_cast<uv_handle_t*>(&check_),
               &Engine::OnAuxHandleClosed);
    }
    if (!options_.use_shared_uv_loop) {
      uv_close(reinterpret_cast<uv_handle_t*>(&wake_), nullptr);
    } else {
      MaybeCompleteSharedShutdown();
    }
  }

  void CheckTimeouts() {
    if (shutting_down_) {
      return;
    }
    const uint64_t now = NowMs();

    // Clean up timed-out out-of-band cancel sockets.
    std::vector<PendingCancel* absl_nonnull> expired_cancels;
    for (const auto& [id, cancel_ptr] : active_cancels_) {
      (void)id;
      if (cancel_ptr->deadline_ms > 0 && now >= cancel_ptr->deadline_ms) {
        expired_cancels.push_back(cancel_ptr.get());
      }
    }
    for (PendingCancel* absl_nonnull c : expired_cancels) {
      CloseCancelConn(c);
    }

    std::vector<std::pair<AsyncConn* absl_nonnull, absl::Status>> to_fail;
    for (const auto& [id, conn_ptr] : conns_) {
      (void)id;
      AsyncConn* absl_nonnull conn = conn_ptr.get();
      if (conn->state != ConnState::kReady &&
          conn->state != ConnState::kClosing &&
          conn->connect_deadline_ms > 0 && now >= conn->connect_deadline_ms) {
        to_fail.emplace_back(
            conn, absl::DeadlineExceededError("PostgreSQL connect timed out"));
      } else if (conn->state == ConnState::kReady && !conn->in_flight.empty()) {
        QueryOp& front = conn->in_flight.front();
        const bool flag_cancelled =
            front.cancel_flag != nullptr &&
            front.cancel_flag->load(std::memory_order_acquire);
        if (flag_cancelled) {
          if (!front.cancel_sent && conn->backend_pid != 0) {
            front.cancel_sent = true;
            front.cancelled_by_flag = true;
            front.cancel_grace_deadline_ms = now + kCancelGraceMs;
            SendCancelRequestAsync(conn->backend_pid, conn->backend_secret);
          } else if (conn->backend_pid == 0 ||
                     (front.cancel_grace_deadline_ms > 0 &&
                      now >= front.cancel_grace_deadline_ms)) {
            to_fail.emplace_back(
                conn, CancelledStatus("PostgreSQL query cancelled"));
          }
        } else if (front.deadline_ms > 0 && now >= front.deadline_ms) {
          if (!front.cancel_sent && conn->backend_pid != 0) {
            front.cancel_sent = true;
            SendCancelRequestAsync(conn->backend_pid, conn->backend_secret);
          }
          to_fail.emplace_back(
              conn, absl::DeadlineExceededError("PostgreSQL I/O timed out"));
        }
      }
    }
    for (const auto& [conn, st] : to_fail) {
      FailAndCloseConn(conn, st);
    }

    // Fail pending ops that were cancelled or timed out waiting for a socket.
    auto prune_pending = [&](std::deque<QueryOp>& q) {
      std::deque<QueryOp> keep;
      while (!q.empty()) {
        QueryOp op = std::move(q.front());
        q.pop_front();
        if (op.cancel_flag != nullptr &&
            op.cancel_flag->load(std::memory_order_acquire)) {
          op.Fail(CancelledStatus("PostgreSQL query cancelled while queued"));
        } else if (op.deadline_ms > 0 && now >= op.deadline_ms) {
          op.Fail(
              absl::DeadlineExceededError("PostgreSQL pool wait timed out"));
        } else {
          keep.push_back(std::move(op));
        }
      }
      q.swap(keep);
    };
    prune_pending(pending_queries_);
    prune_pending(pending_exclusive_);

    if (!pending_queries_.empty() || !pending_exclusive_.empty()) {
      DispatchPending();
    }
  }

  void UpdatePollEvents(AsyncConn* absl_nonnull conn) {
    if (!conn->poll_initialized || conn->state == ConnState::kClosing) {
      return;
    }
    int desired = UV_READABLE;
    if (conn->state == ConnState::kTcpConnecting) {
      desired = UV_WRITABLE;
    } else if (conn->want_write || conn->ssl_read_wants_write ||
               conn->write_pos < conn->write_buf.size()) {
      desired |= UV_WRITABLE;
    }
    if (desired != conn->poll_events) {
      conn->poll_events = desired;
      uv_poll_start(&conn->poll, desired, &Engine::OnPoll);
    }
  }

  absl::Status ResolveHostIfNeeded() {
    if (has_cached_addr_) {
      return absl::OkStatus();
    }
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* absl_nullable res = nullptr;
    const std::string port_str = std::to_string(options_.port);
    const int gai =
        ::getaddrinfo(options_.host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || res == nullptr) {
      return absl::UnavailableError(absl::StrCat(
          "Failed to resolve PostgreSQL host ", options_.host, ": ",
          gai_strerror(gai)));
    }
    std::memcpy(&cached_addr_, res->ai_addr, res->ai_addrlen);
    cached_addr_len_ = res->ai_addrlen;
    cached_family_ = res->ai_family;
    cached_socktype_ = res->ai_socktype;
    cached_protocol_ = res->ai_protocol;
    has_cached_addr_ = true;
    ::freeaddrinfo(res);
    return absl::OkStatus();
  }

  absl::Status StartNewConnection() {
    if (shutting_down_ || conns_.size() >= options_.pool_size) {
      return absl::OkStatus();
    }
    ABSL_RETURN_IF_ERROR(ResolveHostIfNeeded());
    const int sock = ::socket(cached_family_, cached_socktype_, cached_protocol_);
    if (sock < 0) {
      return absl::UnavailableError(
          absl::StrCat("PostgreSQL socket() failed: ", std::strerror(errno)));
    }
    ConfigureSocketOptions(sock);

    const int rc = ::connect(
        sock, reinterpret_cast<const struct sockaddr*>(&cached_addr_),
        cached_addr_len_);
    if (rc < 0 && errno != EINPROGRESS) {
      const int err = errno;
      ::close(sock);
      has_cached_addr_ = false;
      return absl::UnavailableError(
          absl::StrCat("PostgreSQL connect() failed: ", std::strerror(err)));
    }

    auto conn = std::make_unique<AsyncConn>();
    conn->engine = this;
    conn->id = next_conn_id_++;
    conn->fd = sock;
    conn->connect_deadline_ms =
        NowMs() + static_cast<uint64_t>(
                      std::max(1000, options_.connect_timeout_ms));
    conn->state = (rc == 0) ? ConnState::kSslNegotiate
                            : ConnState::kTcpConnecting;

    const int init_rc = uv_poll_init_socket(loop_ptr_, &conn->poll, sock);
    if (init_rc != 0) {
      return absl::UnavailableError(
          absl::StrCat("uv_poll_init_socket failed: ", uv_strerror(init_rc)));
    }
    conn->poll_initialized = true;
    conn->poll.data = conn.get();

    AsyncConn* absl_nonnull raw = conn.get();
    conns_.emplace(raw->id, std::move(conn));

    if (raw->state == ConnState::kSslNegotiate) {
      BeginPostTcpHandshake(raw);
    } else {
      UpdatePollEvents(raw);
    }
    return absl::OkStatus();
  }

  void BeginPostTcpHandshake(AsyncConn* absl_nonnull conn) {
    const bool want_tls =
        !options_.ssl_mode.empty() && options_.ssl_mode != "disable";
    if (want_tls) {
      conn->state = ConnState::kSslNegotiate;
      AppendBe32(&conn->write_buf, 8);
      AppendBe32(&conn->write_buf, kPgSslRequestCode);
      FlushWrites(conn);
    } else {
      BeginStartup(conn);
    }
  }

  void BeginStartup(AsyncConn* absl_nonnull conn) {
    if (!ValidSchemaName(options_.schema)) {
      FailAndCloseConn(conn, absl::InvalidArgumentError(absl::StrCat(
                                 "Invalid PostgreSQL schema: ", options_.schema)));
      return;
    }
    conn->state = ConnState::kAuthenticating;
    AppendStartupMessage(&conn->write_buf, options_);
    FlushWrites(conn);
  }

  static int OnNewSslSession(SSL* absl_nonnull ssl,
                             SSL_SESSION* absl_nonnull session) {
    auto* absl_nullable engine = static_cast<Engine*>(SSL_get_ex_data(ssl, 0));
    if (engine == nullptr) {
      return 0;
    }
    if (engine->cached_ssl_session_ != nullptr) {
      SSL_SESSION_free(engine->cached_ssl_session_);
    }
    engine->cached_ssl_session_ = session;
    return 1;  // Engine now owns the SSL_SESSION reference.
  }

  void BeginTlsHandshake(AsyncConn* absl_nonnull conn) {
    if (shared_ssl_ctx_ == nullptr) {
      absl::StatusOr<SSL_CTX* absl_nonnull> ctx =
          CreatePgSslContext(options_.ssl_mode);
      if (!ctx.ok()) {
        FailAndCloseConn(conn, ctx.status());
        return;
      }
      shared_ssl_ctx_ = *ctx;
      SSL_CTX_sess_set_new_cb(shared_ssl_ctx_, &Engine::OnNewSslSession);
    }
    conn->ssl = SSL_new(shared_ssl_ctx_);
    if (conn->ssl == nullptr) {
      FailAndCloseConn(conn,
                       absl::InternalError("SSL_new failed for PostgreSQL"));
      return;
    }
    SSL_set_ex_data(conn->ssl, 0, this);
    if (cached_ssl_session_ != nullptr) {
      (void)SSL_set_session(conn->ssl, cached_ssl_session_);
    }
    SSL_set_tlsext_host_name(conn->ssl, options_.host.c_str());
    if (options_.ssl_mode == "verify-full") {
      SSL_set1_host(conn->ssl, options_.host.c_str());
    }
    SSL_set_fd(conn->ssl, conn->fd);
    conn->state = ConnState::kTlsHandshake;
    DriveTlsHandshake(conn);
  }

  void DriveTlsHandshake(AsyncConn* absl_nonnull conn) {
    const int rc = SSL_connect(conn->ssl);
    if (rc == 1) {
      conn->want_write = false;
      BeginStartup(conn);
      return;
    }
    const int err = SSL_get_error(conn->ssl, rc);
    if (err == SSL_ERROR_WANT_READ) {
      conn->want_write = false;
      UpdatePollEvents(conn);
      return;
    }
    if (err == SSL_ERROR_WANT_WRITE) {
      conn->want_write = true;
      UpdatePollEvents(conn);
      return;
    }
    FailAndCloseConn(conn, absl::UnavailableError(absl::StrCat(
                               "PostgreSQL TLS handshake failed: ",
                               OpenSslError())));
  }

  void FlushWrites(AsyncConn* absl_nonnull conn) {
    if (conn->state == ConnState::kClosing) {
      return;
    }
    conn->ssl_write_wants_read = false;
    while (conn->write_pos < conn->write_buf.size()) {
      const char* absl_nonnull data = conn->write_buf.data() + conn->write_pos;
      const size_t remaining = conn->write_buf.size() - conn->write_pos;
      const size_t chunk = std::min<size_t>(
          remaining, static_cast<size_t>(std::numeric_limits<int>::max()));
      if (conn->ssl != nullptr) {
        const int rc = SSL_write(conn->ssl, data, static_cast<int>(chunk));
        if (rc > 0) {
          conn->write_pos += static_cast<size_t>(rc);
          continue;
        }
        const int err = SSL_get_error(conn->ssl, rc);
        if (err == SSL_ERROR_WANT_WRITE) {
          conn->want_write = true;
          UpdatePollEvents(conn);
          return;
        }
        if (err == SSL_ERROR_WANT_READ) {
          conn->ssl_write_wants_read = true;
          conn->want_write = false;
          UpdatePollEvents(conn);
          return;
        }
        FailAndCloseConn(
            conn, absl::UnavailableError(absl::StrCat(
                      "PostgreSQL SSL_write failed: ", OpenSslError())));
        return;
      }
      const ssize_t n = ::send(conn->fd, data, chunk,
#ifdef MSG_NOSIGNAL
                               MSG_NOSIGNAL
#else
                               0
#endif
      );
      if (n > 0) {
        conn->write_pos += static_cast<size_t>(n);
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        conn->want_write = true;
        UpdatePollEvents(conn);
        return;
      }
      FailAndCloseConn(
          conn, absl::UnavailableError(absl::StrCat(
                    "PostgreSQL send() failed: ", std::strerror(errno))));
      return;
    }
    conn->write_buf.clear();
    conn->write_pos = 0;
    conn->want_write = false;
    UpdatePollEvents(conn);
  }

  void DrainReads(AsyncConn* absl_nonnull conn) {
    if (conn->state == ConnState::kClosing) {
      return;
    }
    conn->ssl_read_wants_write = false;
    char tmp[65536];
    while (true) {
      if (conn->ssl != nullptr) {
        const int rc = SSL_read(conn->ssl, tmp, static_cast<int>(sizeof(tmp)));
        if (rc > 0) {
          conn->read_buf.append(tmp, static_cast<size_t>(rc));
          if (rc < static_cast<int>(sizeof(tmp)) &&
              SSL_has_pending(conn->ssl) == 0) {
            break;
          }
          continue;
        }
        const int err = SSL_get_error(conn->ssl, rc);
        if (err == SSL_ERROR_WANT_READ) {
          break;
        }
        if (err == SSL_ERROR_WANT_WRITE) {
          conn->ssl_read_wants_write = true;
          UpdatePollEvents(conn);
          break;
        }
        FailAndCloseConn(
            conn, absl::UnavailableError("PostgreSQL TLS connection closed"));
        return;
      }
      const ssize_t n = ::recv(conn->fd, tmp, sizeof(tmp), 0);
      if (n > 0) {
        conn->read_buf.append(tmp, static_cast<size_t>(n));
        if (n < static_cast<ssize_t>(sizeof(tmp))) {
          break;
        }
        continue;
      }
      if (n == 0) {
        FailAndCloseConn(
            conn, absl::UnavailableError("PostgreSQL connection closed"));
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      FailAndCloseConn(
          conn, absl::UnavailableError(absl::StrCat(
                    "PostgreSQL recv() failed: ", std::strerror(errno))));
      return;
    }

    if (conn->state == ConnState::kSslNegotiate) {
      if (conn->read_buf.size() - conn->read_pos < 1) {
        return;
      }
      const char resp = conn->read_buf[conn->read_pos++];
      if (conn->read_pos == conn->read_buf.size()) {
        conn->read_buf.clear();
        conn->read_pos = 0;
      }
      if (resp == 'S') {
        BeginTlsHandshake(conn);
      } else {
        const bool require_tls =
            (options_.ssl_mode == "require" ||
             options_.ssl_mode == "verify-ca" ||
             options_.ssl_mode == "verify-full");
        if (require_tls) {
          FailAndCloseConn(
              conn, absl::UnavailableError(
                        "PostgreSQL server rejected TLS SSLRequest"));
        } else {
          BeginStartup(conn);
        }
      }
      return;
    }

    if (conn->state == ConnState::kAuthenticating) {
      ProcessAuthMessages(conn);
    }
    if (conn->state == ConnState::kReady) {
      ProcessReadyMessages(conn);
    }
    CompactReadBuffer(conn);
  }

  void CompactReadBuffer(AsyncConn* absl_nonnull conn) {
    if (conn->read_pos == 0) {
      return;
    }
    if (conn->read_pos >= conn->read_buf.size()) {
      conn->read_buf.clear();
      conn->read_pos = 0;
    } else if (conn->read_pos >= 65536 &&
               conn->read_pos * 2 >= conn->read_buf.size()) {
      conn->read_buf.erase(0, conn->read_pos);
      conn->read_pos = 0;
    }
  }

  bool TryReadMessage(AsyncConn* absl_nonnull conn,
                      char* absl_nonnull type_out,
                      std::string_view* absl_nonnull payload_out,
                      absl::Status* absl_nonnull err_out) {
    const size_t avail = conn->read_buf.size() - conn->read_pos;
    if (avail < 5) {
      return false;
    }
    const char type = conn->read_buf[conn->read_pos];
    const uint32_t len = ReadBe32(conn->read_buf.data() + conn->read_pos + 1);
    if (len < 4) {
      *err_out = absl::DataLossError("Malformed PostgreSQL message length");
      return false;
    }
    const size_t total = 1 + static_cast<size_t>(len);
    if (avail < total) {
      return false;
    }
    *type_out = type;
    *payload_out =
        std::string_view(conn->read_buf.data() + conn->read_pos + 5, len - 4);
    conn->read_pos += total;
    return true;
  }

  void ProcessAuthMessages(AsyncConn* absl_nonnull conn) {
    while (conn->state == ConnState::kAuthenticating) {
      char type = 0;
      std::string_view payload;
      absl::Status parse_err = absl::OkStatus();
      if (!TryReadMessage(conn, &type, &payload, &parse_err)) {
        if (!parse_err.ok()) {
          FailAndCloseConn(conn, parse_err);
        }
        return;
      }
      if (type == 'E') {
        FailAndCloseConn(conn, absl::UnauthenticatedError(FormatPgErrorText(
                                   ParsePgErrorFields(payload))));
        return;
      }
      if (type == 'K' && payload.size() >= 8) {
        conn->backend_pid = static_cast<int32_t>(ReadBe32(payload.data()));
        conn->backend_secret =
            static_cast<int32_t>(ReadBe32(payload.data() + 4));
        continue;
      }
      if (type == 'S') {
        if (shared_caps_ != nullptr) {
          shared_caps_->ApplyParameterStatus(payload);
        }
        continue;
      }
      if (type == 'Z') {
        conn->state = ConnState::kReady;
        conn->connect_deadline_ms = 0;
        conn->scram_client_nonce.clear();
        conn->scram_client_first_bare.clear();
        conn->scram_expected_server_sig.clear();
        UpdatePollEvents(conn);
        DispatchPending();
        return;
      }
      if (type != 'R') {
        continue;
      }
      if (payload.size() < 4) {
        FailAndCloseConn(
            conn, absl::DataLossError("Short PostgreSQL Authentication msg"));
        return;
      }
      const uint32_t auth_type = ReadBe32(payload.data());
      if (auth_type == 0) {
        continue;
      }
      if (auth_type == 3) {
        std::string pw = options_.password;
        pw.push_back('\0');
        AppendFramedMessage(&conn->write_buf, 'p', pw);
        FlushWrites(conn);
      } else if (auth_type == 5) {
        if (payload.size() < 8) {
          FailAndCloseConn(conn,
                           absl::DataLossError("Short PostgreSQL MD5 salt"));
          return;
        }
        const std::string inner =
            Md5Hex(absl::StrCat(options_.password, options_.user));
        const std::string_view salt(payload.data() + 4, 4);
        std::string pw = absl::StrCat("md5", Md5Hex(absl::StrCat(inner, salt)));
        pw.push_back('\0');
        AppendFramedMessage(&conn->write_buf, 'p', pw);
        FlushWrites(conn);
      } else if (auth_type == 10) {
        if (payload.find("SCRAM-SHA-256") == std::string_view::npos) {
          FailAndCloseConn(
              conn, absl::UnimplementedError(
                        "PostgreSQL SASL does not offer SCRAM-SHA-256"));
          return;
        }
        absl::StatusOr<std::string> nonce_bytes = RandomBytes(18);
        if (!nonce_bytes.ok()) {
          FailAndCloseConn(conn, nonce_bytes.status());
          return;
        }
        conn->scram_client_nonce = absl::Base64Escape(*nonce_bytes);
        conn->scram_client_first_bare =
            absl::StrCat("n=,r=", conn->scram_client_nonce);
        const std::string client_first =
            absl::StrCat("n,,", conn->scram_client_first_bare);
        std::string init_payload;
        init_payload.append("SCRAM-SHA-256");
        init_payload.push_back('\0');
        AppendBe32(&init_payload, static_cast<uint32_t>(client_first.size()));
        init_payload.append(client_first);
        AppendFramedMessage(&conn->write_buf, 'p', init_payload);
        FlushWrites(conn);
      } else if (auth_type == 11) {
        const std::string server_first(payload.substr(4));
        std::string full_nonce;
        std::string salt_b64;
        int iterations = 0;
        for (std::string_view part : absl::StrSplit(server_first, ',')) {
          if (part.size() > 2 && part[1] == '=') {
            if (part[0] == 'r') {
              full_nonce = std::string(part.substr(2));
            } else if (part[0] == 's') {
              salt_b64 = std::string(part.substr(2));
            } else if (part[0] == 'i') {
              (void)absl::SimpleAtoi(part.substr(2), &iterations);
            }
          }
        }
        if (full_nonce.rfind(conn->scram_client_nonce, 0) != 0 ||
            salt_b64.empty() || iterations < 1) {
          FailAndCloseConn(conn, absl::UnauthenticatedError(
                                     "Invalid SCRAM-SHA-256 challenge"));
          return;
        }
        std::string salt;
        if (!absl::Base64Unescape(salt_b64, &salt)) {
          FailAndCloseConn(conn, absl::UnauthenticatedError(
                                     "Invalid SCRAM-SHA-256 salt"));
          return;
        }
        std::array<unsigned char, 32> salted_pw{};
        if (PKCS5_PBKDF2_HMAC(
                options_.password.data(),
                static_cast<int>(options_.password.size()),
                reinterpret_cast<const unsigned char*>(salt.data()),
                static_cast<int>(salt.size()), iterations, EVP_sha256(),
                static_cast<int>(salted_pw.size()), salted_pw.data()) != 1) {
          FailAndCloseConn(conn,
                           absl::InternalError("PBKDF2-HMAC-SHA256 failed"));
          return;
        }
        const std::string_view salted_sv(
            reinterpret_cast<const char*>(salted_pw.data()), salted_pw.size());
        const std::string client_key = HmacSha256Raw(salted_sv, "Client Key");
        const std::string stored_key = Sha256Raw(client_key);
        const std::string server_key = HmacSha256Raw(salted_sv, "Server Key");

        const std::string client_final_no_proof =
            absl::StrCat("c=biws,r=", full_nonce);
        const std::string auth_message =
            absl::StrCat(conn->scram_client_first_bare, ",", server_first, ",",
                         client_final_no_proof);
        const std::string client_sig = HmacSha256Raw(stored_key, auth_message);
        conn->scram_expected_server_sig =
            HmacSha256Raw(server_key, auth_message);

        std::string client_proof(client_key.size(), '\0');
        for (size_t i = 0; i < client_key.size(); ++i) {
          client_proof[i] = static_cast<char>(
              static_cast<uint8_t>(client_key[i]) ^
              static_cast<uint8_t>(client_sig[i]));
        }
        const std::string client_final = absl::StrCat(
            client_final_no_proof, ",p=", absl::Base64Escape(client_proof));
        AppendFramedMessage(&conn->write_buf, 'p', client_final);
        FlushWrites(conn);
      } else if (auth_type == 12) {
        const std::string_view server_final = payload.substr(4);
        std::string verifier_b64;
        for (std::string_view part : absl::StrSplit(server_final, ',')) {
          if (part.size() > 2 && part[0] == 'v' && part[1] == '=') {
            verifier_b64 = std::string(part.substr(2));
          }
        }
        std::string server_sig;
        if (!absl::Base64Unescape(verifier_b64, &server_sig) ||
            !ConstantTimeEquals(server_sig, conn->scram_expected_server_sig)) {
          FailAndCloseConn(
              conn, absl::UnauthenticatedError(
                        "SCRAM-SHA-256 server verification failed"));
          return;
        }
      } else {
        FailAndCloseConn(
            conn, absl::UnimplementedError(absl::StrCat(
                      "Unsupported PostgreSQL auth method: ", auth_type)));
        return;
      }
    }
  }

  template <typename KeyT>
  void EraseCachedStmt(AsyncConn* absl_nonnull conn, const KeyT& key) {
    auto it = conn->stmt_map.find(key);
    if (it != conn->stmt_map.end()) {
      conn->stmt_lru.erase(it->second);
      conn->stmt_map.erase(it);
    }
  }

  void CompleteFrontOp(AsyncConn* absl_nonnull conn) {
    QueryOp done = std::move(conn->in_flight.front());
    conn->in_flight.pop_front();
    if (done.release_exclusive_on_done) {
      conn->exclusive = false;
    }
    if (!done.query_error.ok()) {
      if (done.kind == OpKind::kPing) {
        conn->ping_prepared = false;
      } else if (done.parsed_cache_key.has_value()) {
        EraseCachedStmt(conn, *done.parsed_cache_key);
      } else if (done.cache_hit) {
        const std::optional<std::string> code = GetSqlState(done.query_error);
        if (code.has_value() && (*code == "26000" || *code == "0A000")) {
          absl::InlinedVector<uint32_t, 8> oids;
          oids.reserve(done.params.size());
          for (const WireParam& p : done.params) {
            oids.push_back(p.type_oid);
          }
          EraseCachedStmt(conn, StmtCacheKeyView{done.sql, oids});
        }
      }
      if (done.kind == OpKind::kBeginTx) {
        conn->exclusive = false;
      }
      done.Fail(done.query_error);
    } else if (!done.callback_error.ok()) {
      done.Fail(done.callback_error);
    } else {
      if (done.kind == OpKind::kQueryResult && done.result.columns == nullptr &&
          done.stmt_meta != nullptr && done.stmt_meta->columns != nullptr) {
        done.result.columns = done.stmt_meta->columns;
      }
      done.Succeed(conn->id);
    }
  }

  void ProcessReadyMessages(AsyncConn* absl_nonnull conn) {
    bool completed_any = false;
    while (conn->state == ConnState::kReady) {
      char type = 0;
      std::string_view payload;
      absl::Status parse_err = absl::OkStatus();
      if (!TryReadMessage(conn, &type, &payload, &parse_err)) {
        if (!parse_err.ok()) {
          FailAndCloseConn(conn, parse_err);
        }
        break;
      }
      if (type == 'S') {
        if (shared_caps_ != nullptr) {
          shared_caps_->ApplyParameterStatus(payload);
        }
        continue;
      }
      if (conn->in_flight.empty()) {
        // Ignore asynchronous Notice ('N') / Notification ('A') when idle.
        continue;
      }
      QueryOp& op = conn->in_flight.front();
      if (type == 'G' && op.kind == OpKind::kCopyIn) {
        // Stream CopyData ('d') chunks + CopyDone ('c').
        size_t off = 0;
        while (off < op.copy_payload.size()) {
          const size_t chunk =
              std::min(kCopyChunkSize, op.copy_payload.size() - off);
          AppendFramedMessage(
              &conn->write_buf, 'd',
              std::string_view(op.copy_payload.data() + off, chunk));
          off += chunk;
        }
        AppendFramedEmpty(&conn->write_buf, 'c');
        FlushWrites(conn);
        if (conn->state == ConnState::kClosing) {
          return;
        }
      } else if (type == 'T') {
        auto cols =
            op.stmt_meta != nullptr
                ? ParseRowDescription(payload, &op.stmt_meta->result_formats,
                                      &op.stmt_meta->has_binary_result)
                : ParseRowDescription(payload);
        if (op.stmt_meta != nullptr) {
          op.stmt_meta->columns = cols;
        }
        if (op.kind == OpKind::kQueryResult) {
          op.result.columns = std::move(cols);
        }
      } else if (type == 'D') {
        const std::span<const uint16_t> row_formats =
            (op.used_binary_results && op.stmt_meta != nullptr)
                ? std::span<const uint16_t>(op.stmt_meta->result_formats)
                : std::span<const uint16_t>{};
        if (op.kind == OpKind::kQueryRows) {
          if (op.callback_error.ok() && op.query_error.ok() &&
              !op.stopped_early) {
            size_t row_bytes = 0;
            const absl::Status parse_row_st = ParseDataRowCells(
                payload, &conn->cell_scratch, &row_bytes, row_formats);
            if (!parse_row_st.ok()) {
              op.query_error = parse_row_st;
            } else {
              ++op.rows_received;
              op.bytes_received += row_bytes;
              if (op.max_rows > 0 && op.rows_received > op.max_rows) {
                op.callback_error = absl::ResourceExhaustedError(
                    "PostgreSQL query exceeded max_rows limit");
              } else if (op.max_bytes > 0 && op.bytes_received > op.max_bytes) {
                op.callback_error = absl::ResourceExhaustedError(
                    "PostgreSQL query exceeded max_bytes limit");
              } else {
                op.rows_emitted = true;
                std::shared_ptr<const std::vector<std::string>> cols_ptr =
                    op.stmt_meta != nullptr ? op.stmt_meta->columns : nullptr;
                const std::span<const std::string> col_span =
                    cols_ptr != nullptr
                        ? std::span<const std::string>(*cols_ptr)
                        : std::span<const std::string>{};
                RowView view(
                    col_span,
                    std::span<const ReadContext::Cell>(
                        conn->cell_scratch.data(), conn->cell_scratch.size()));
                const absl::Status cb_st = op.on_row(view);
                if (!cb_st.ok()) {
                  if (IsStopStreaming(cb_st)) {
                    op.stopped_early = true;
                  } else {
                    op.callback_error = cb_st;
                  }
                }
              }
            }
          }
        } else if (op.kind == OpKind::kQueryResult && op.query_error.ok() &&
                   op.callback_error.ok()) {
          size_t row_bytes = 0;
          const absl::Status parse_row_st = ParseDataRowCells(
              payload, &conn->cell_scratch, &row_bytes, row_formats);
          if (!parse_row_st.ok()) {
            op.query_error = parse_row_st;
          } else {
            ++op.rows_received;
            op.bytes_received += row_bytes;
            if (op.max_rows > 0 && op.rows_received > op.max_rows) {
              op.callback_error = absl::ResourceExhaustedError(
                  "PostgreSQL query exceeded max_rows limit");
            } else if (op.max_bytes > 0 && op.bytes_received > op.max_bytes) {
              op.callback_error = absl::ResourceExhaustedError(
                  "PostgreSQL query exceeded max_bytes limit");
            } else {
              if (op.result.columns == nullptr && op.stmt_meta != nullptr) {
                op.result.columns = op.stmt_meta->columns;
              }
              if (op.rows_received == 2) {
                op.result.rows.reserve(32);
              }
              Row& row = op.result.rows.emplace_back(op.result.columns);
              Row::CellList& owned = row.mutable_cells();
              owned.reserve(conn->cell_scratch.size());
              for (const ReadContext::Cell& c : conn->cell_scratch) {
                OwnedCell& oc = owned.emplace_back();
                oc.kind = c.kind;
                if (c.kind != ReadContext::CellKind::kNull) {
                  oc.bytes.assign(c.bytes.data(), c.bytes.size());
                }
              }
            }
          }
        }
      } else if (type == 'C' || type == 'I') {
        if (type == 'C' &&
            (op.kind == OpKind::kQueryResult || op.kind == OpKind::kExecute ||
             op.kind == OpKind::kCopyIn)) {
          op.result.affected_rows = ParseCommandTagAffected(payload);
        }
        if (!op.expects_sync && !conn->batch_errored) {
          CompleteFrontOp(conn);
          completed_any = true;
        }
      } else if (type == 'E') {
        if (op.query_error.ok()) {
          op.query_error = MapPgErrorPayload(payload);
        }
        if (!op.expects_sync) {
          conn->batch_errored = true;
        }
      } else if (type == 'Z') {
        if (conn->batch_errored) {
          conn->batch_errored = false;
          CompleteFrontOp(conn);
          // Re-queue remaining ops in this Sync batch that PostgreSQL skipped.
          std::vector<QueryOp> skipped;
          while (!conn->in_flight.empty()) {
            QueryOp next = std::move(conn->in_flight.front());
            conn->in_flight.pop_front();
            const bool batch_end = next.expects_sync;
            if (next.parsed_cache_key.has_value()) {
              EraseCachedStmt(conn, *next.parsed_cache_key);
            }
            if (next.kind == OpKind::kPing) {
              conn->ping_prepared = false;
            }
            next.expects_sync = true;
            next.cache_hit = false;
            next.parsed_cache_key.reset();
            next.stmt_meta.reset();
            next.rows_emitted = false;
            next.stopped_early = false;
            next.rows_received = 0;
            next.bytes_received = 0;
            next.result = ResultSet{};
            next.query_error = absl::OkStatus();
            next.callback_error = absl::OkStatus();
            skipped.push_back(std::move(next));
            if (batch_end) {
              break;
            }
          }
          for (auto it = skipped.rbegin(); it != skipped.rend(); ++it) {
            pending_queries_.push_front(std::move(*it));
          }
        } else {
          CompleteFrontOp(conn);
        }
        completed_any = true;
      }
    }
    if (completed_any && conn->state == ConnState::kReady) {
      DispatchPending();
    }
  }

  void HandlePollEvent(AsyncConn* absl_nonnull conn, int status, int events) {
    if (status < 0) {
      FailAndCloseConn(conn, absl::UnavailableError(absl::StrCat(
                                 "PostgreSQL poll error: ",
                                 uv_strerror(status))));
      return;
    }
    if (conn->state == ConnState::kTcpConnecting) {
      int so_err = 0;
      socklen_t len = sizeof(so_err);
      if (::getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 ||
          so_err != 0) {
        has_cached_addr_ = false;
        FailAndCloseConn(conn, absl::UnavailableError(absl::StrCat(
                                   "PostgreSQL connect failed: ",
                                   std::strerror(so_err))));
        return;
      }
      BeginPostTcpHandshake(conn);
      return;
    }
    if (conn->state == ConnState::kTlsHandshake) {
      DriveTlsHandshake(conn);
      return;
    }
    if ((events & UV_READABLE) != 0) {
      if (conn->ssl_write_wants_read) {
        FlushWrites(conn);
        if (conn->state == ConnState::kClosing) {
          return;
        }
      }
      DrainReads(conn);
      if (conn->state == ConnState::kClosing) {
        return;
      }
    }
    if ((events & UV_WRITABLE) != 0) {
      if (conn->ssl_read_wants_write) {
        DrainReads(conn);
        if (conn->state == ConnState::kClosing) {
          return;
        }
      }
      FlushWrites(conn);
    }
  }

  void EnqueueOnConn(AsyncConn* absl_nonnull conn, QueryOp op,
                     bool flush_now = true, bool defer_sync = false) {
    const bool allow_defer_sync = defer_sync && !flush_now &&
                                  !conn->exclusive && op.target_conn_id == 0 &&
                                  op.kind != OpKind::kBeginTx &&
                                  op.kind != OpKind::kCopyIn;
    if (op.kind == OpKind::kPing) {
      constexpr std::string_view kPingStmt = "s0";
      if (!conn->ping_prepared) {
        conn->ping_prepared = true;
        const size_t parse_len = BeginFramedMessage(&conn->write_buf, 'P');
        conn->write_buf.append(kPingStmt.data(), kPingStmt.size());
        conn->write_buf.push_back('\0');
        conn->write_buf.append("SELECT 1");
        conn->write_buf.push_back('\0');
        AppendBe16(&conn->write_buf, 0);
        EndFramedMessage(&conn->write_buf, parse_len);
      }
      // Pre-framed Bind("", "s0", 0, 0, 0) + Execute("", 0) [+ Sync].
      static constexpr char kPingWire[] = {
          'B', 0, 0, 0, 14, 0, 's', '0', 0, 0, 0, 0, 0, 0, 0,
          'E', 0, 0, 0, 9,  0, 0,   0,   0, 0,
          'S', 0, 0, 0, 4,
      };
      static_assert(sizeof(kPingWire) == 1 + 14 + 1 + 9 + 1 + 4);
      if (allow_defer_sync) {
        conn->write_buf.append(kPingWire, 1 + 14 + 1 + 9);
        op.expects_sync = false;
        conn->needs_sync = true;
      } else {
        AppendSyncIfNeeded(conn);
        conn->write_buf.append(kPingWire, sizeof(kPingWire));
        op.expects_sync = true;
      }
      conn->in_flight.push_back(std::move(op));
      if (flush_now) {
        AppendSyncIfNeeded(conn);
        FlushWrites(conn);
      }
      return;
    }

    if (op.use_simple_query) {
      AppendSyncIfNeeded(conn);
      const size_t q_len = BeginFramedMessage(&conn->write_buf, 'Q');
      conn->write_buf.append(op.sql);
      conn->write_buf.push_back('\0');
      EndFramedMessage(&conn->write_buf, q_len);
      op.expects_sync = true;
    } else {
      absl::InlinedVector<uint32_t, 8> oid_scratch;
      oid_scratch.reserve(op.params.size());
      for (const WireParam& p : op.params) {
        oid_scratch.push_back(p.type_oid);
      }
      const StmtCacheKeyView key_view{
          .sql = op.sql,
          .param_oids = std::span<const uint32_t>(oid_scratch),
      };

      auto cached_it = conn->stmt_map.find(key_view);
      const bool cache_hit = (cached_it != conn->stmt_map.end());
      op.cache_hit = cache_hit;

      std::string_view stmt_name_view;
      std::string owned_stmt_name;
      if (cache_hit) {
        if (cached_it->second != conn->stmt_lru.begin()) {
          conn->stmt_lru.splice(conn->stmt_lru.begin(), conn->stmt_lru,
                                cached_it->second);
        }
        stmt_name_view = cached_it->second->name;
        op.stmt_meta = cached_it->second->meta;
      } else {
        StmtCacheKey key;
        key.sql = op.sql;
        key.param_oids = std::move(oid_scratch);
        if (options_.statement_cache_capacity > 0 &&
            conn->stmt_lru.size() >= options_.statement_cache_capacity) {
          const CachedStmtEntry& victim = conn->stmt_lru.back();
          const size_t close_len = BeginFramedMessage(&conn->write_buf, 'C');
          conn->write_buf.push_back('S');
          conn->write_buf.append(victim.name);
          conn->write_buf.push_back('\0');
          EndFramedMessage(&conn->write_buf, close_len);
          conn->stmt_map.erase(victim.key);
          conn->stmt_lru.pop_back();
        }
        auto meta = std::make_shared<StmtMeta>();
        op.stmt_meta = meta;
        if (options_.statement_cache_capacity > 0) {
          owned_stmt_name = absl::StrCat("s", conn->next_stmt_id++);
          stmt_name_view = owned_stmt_name;
          conn->stmt_lru.push_front(CachedStmtEntry{
              .key = key, .name = owned_stmt_name, .meta = std::move(meta)});
          conn->stmt_map.emplace(conn->stmt_lru.front().key,
                                 conn->stmt_lru.begin());
          op.parsed_cache_key = std::move(key);
        }
        AppendParseAndDescribe(&conn->write_buf, stmt_name_view, op.sql,
                               op.params, /*include_describe=*/true);
      }

      std::span<const uint16_t> bind_result_formats;
      if (cache_hit && op.stmt_meta != nullptr &&
          op.stmt_meta->has_binary_result) {
        bind_result_formats = op.stmt_meta->result_formats;
        op.used_binary_results = true;
      } else {
        op.used_binary_results = false;
      }
      AppendBindAndExecute(&conn->write_buf, stmt_name_view, op.params,
                           bind_result_formats);

      if (allow_defer_sync) {
        op.expects_sync = false;
        conn->needs_sync = true;
      } else {
        AppendFramedEmpty(&conn->write_buf, 'S');
        conn->needs_sync = false;
        op.expects_sync = true;
      }
    }

    conn->in_flight.push_back(std::move(op));
    if (flush_now) {
      AppendSyncIfNeeded(conn);
      FlushWrites(conn);
    }
  }

  void DispatchPending(bool defer_flush = false) {
    if (shutting_down_) {
      return;
    }
    // 1. Dispatch pending BeginTx / pool-level CopyIn onto strictly idle conns.
    while (!pending_exclusive_.empty()) {
      AsyncConn* absl_nullable idle = nullptr;
      for (const auto& [id, conn_ptr] : conns_) {
        (void)id;
        AsyncConn* absl_nonnull c = conn_ptr.get();
        if (c->state == ConnState::kReady && !c->exclusive &&
            c->in_flight.empty()) {
          idle = c;
          break;
        }
      }
      if (idle != nullptr) {
        idle->exclusive = true;
        QueryOp op = std::move(pending_exclusive_.front());
        pending_exclusive_.pop_front();
        if (op.kind == OpKind::kCopyIn) {
          op.release_exclusive_on_done = true;
        }
        EnqueueOnConn(idle, std::move(op), /*flush_now=*/true);
        continue;
      }
      if (conns_.size() < options_.pool_size) {
        const absl::Status st = StartNewConnection();
        if (!st.ok()) {
          pending_exclusive_.front().Fail(st);
          pending_exclusive_.pop_front();
          continue;
        }
      }
      break;
    }

    // 2. Dispatch non-transactional queries: prefer idle conns, grow pool
    //    lazily up to pool_size, and pipeline up to max_pipeline_depth while
    //    coalescing writes per connection into one SSL_write/send call.
    absl::InlinedVector<AsyncConn* absl_nonnull, 16> dirty_conns;
    auto mark_dirty = [&](AsyncConn* absl_nonnull c) {
      if (defer_flush && options_.use_shared_uv_loop) {
        ScheduleDeferredFlush(c);
        return;
      }
      for (AsyncConn* absl_nonnull existing : dirty_conns) {
        if (existing == c) {
          return;
        }
      }
      dirty_conns.push_back(c);
    };

    while (!pending_queries_.empty()) {
      AsyncConn* absl_nullable best = nullptr;
      size_t best_depth = options_.max_pipeline_depth;
      size_t connecting_count = 0;

      const size_t pack_limit =
          std::min<size_t>(options_.max_pipeline_depth, 16);
      if (defer_flush && options_.use_shared_uv_loop &&
          !deferred_flush_conns_.empty()) {
        for (AsyncConn* absl_nonnull c : deferred_flush_conns_) {
          if (c->state == ConnState::kReady && !c->exclusive &&
              c->in_flight.size() < pack_limit) {
            best = c;
            best_depth = c->in_flight.size();
            break;
          }
        }
      } else if (!defer_flush && !dirty_conns.empty()) {
        for (AsyncConn* absl_nonnull c : dirty_conns) {
          if (c->state == ConnState::kReady && !c->exclusive &&
              c->in_flight.size() < pack_limit) {
            best = c;
            best_depth = c->in_flight.size();
            break;
          }
        }
      }

      if (best == nullptr) {
        for (const auto& [id, conn_ptr] : conns_) {
          (void)id;
          AsyncConn* absl_nonnull c = conn_ptr.get();
          if (c->state == ConnState::kClosing) {
            continue;
          }
          if (c->state != ConnState::kReady) {
            ++connecting_count;
            continue;
          }
          if (c->exclusive) {
            continue;
          }
          if (c->in_flight.size() < best_depth) {
            best = c;
            best_depth = c->in_flight.size();
            if (best_depth == 0) {
              break;
            }
          }
        }
      }

      if ((best == nullptr || best_depth > 0) &&
          conns_.size() < options_.pool_size && connecting_count < 4) {
        const absl::Status st = StartNewConnection();
        if (!st.ok() && best == nullptr) {
          pending_queries_.front().Fail(st);
          pending_queries_.pop_front();
          continue;
        }
      }

      if (best == nullptr) {
        break;
      }

      QueryOp op = std::move(pending_queries_.front());
      pending_queries_.pop_front();
      EnqueueOnConn(best, std::move(op), /*flush_now=*/false,
                    /*defer_sync=*/true);
      mark_dirty(best);
    }

    for (AsyncConn* absl_nonnull c : dirty_conns) {
      if (c->state == ConnState::kReady) {
        AppendSyncIfNeeded(c);
        FlushWrites(c);
      }
    }

    const bool now_overloaded = pending_queries_.size() >= options_.pool_size;
    if (overloaded_.load(std::memory_order_relaxed) != now_overloaded) {
      overloaded_.store(now_overloaded, std::memory_order_relaxed);
    }
  }

  void FailAndCloseConn(AsyncConn* absl_nonnull conn,
                        const absl::Status& status) {
    if (conn->state == ConnState::kClosing) {
      return;
    }
    const bool was_connecting = (conn->state != ConnState::kReady);
    conn->state = ConnState::kClosing;
    deferred_flush_conns_.erase(
        std::remove(deferred_flush_conns_.begin(), deferred_flush_conns_.end(),
                    conn),
        deferred_flush_conns_.end());

    std::deque<QueryOp> stranded;
    stranded.swap(conn->in_flight);

    const uint64_t id = conn->id;
    if (conn->poll_initialized) {
      uv_poll_stop(&conn->poll);
      auto it = conns_.find(id);
      if (it != conns_.end()) {
        std::unique_ptr<AsyncConn> owned = std::move(it->second);
        conns_.erase(it);
        AsyncConn* absl_nonnull raw = owned.get();
        closing_conns_.emplace(id, std::move(owned));
        ++pending_close_handles_;
        uv_close(reinterpret_cast<uv_handle_t*>(&raw->poll),
                 &Engine::OnPollClosed);
      }
    } else {
      conns_.erase(id);
    }

    const bool can_retry_err = IsTransportError(status) && !shutting_down_;
    for (QueryOp& op : stranded) {
      const bool cancelled =
          op.cancelled_by_flag ||
          (op.cancel_flag != nullptr &&
           op.cancel_flag->load(std::memory_order_acquire));
      if (!cancelled && can_retry_err && op.target_conn_id == 0 &&
          op.attempt == 0 && !op.rows_emitted && op.kind != OpKind::kCopyIn) {
        op.attempt = 1;
        op.cache_hit = false;
        op.expects_sync = true;
        op.parsed_cache_key.reset();
        op.stmt_meta.reset();
        op.rows_received = 0;
        op.bytes_received = 0;
        op.result = ResultSet{};
        op.query_error = absl::OkStatus();
        op.callback_error = absl::OkStatus();
        if (op.kind == OpKind::kBeginTx) {
          pending_exclusive_.push_front(std::move(op));
        } else {
          pending_queries_.push_front(std::move(op));
        }
      } else {
        op.Fail(cancelled ? CancelledStatus("PostgreSQL query cancelled")
                          : status);
      }
    }

    if (was_connecting && conns_.empty()) {
      while (!pending_queries_.empty()) {
        pending_queries_.front().Fail(status);
        pending_queries_.pop_front();
      }
      while (!pending_exclusive_.empty()) {
        pending_exclusive_.front().Fail(status);
        pending_exclusive_.pop_front();
      }
    } else if (!shutting_down_) {
      DispatchPending();
    }
  }

  // Cold configuration & lifecycle synchronization.
  PostgresOptions options_;
  std::shared_ptr<SharedCapabilities> shared_caps_;
  size_t overload_threshold_ = 4;

  thread::Mutex start_mu_;
  thread::CondVar start_cv_;
  bool started_ ABSL_GUARDED_BY(start_mu_) = false;
  bool shutdown_complete_ ABSL_GUARDED_BY(start_mu_) = false;
  std::thread thread_;

  // Read-mostly routing hints on an isolated cache line (stays Shared in L1
  // under normal 1-to-1 shard-affinity traffic).
  alignas(kCacheLineBytes) std::atomic<bool> overloaded_{false};
  std::atomic<bool> closed_hint_{false};

  // Producer-consumer submission queue on its own cache line.
  alignas(kCacheLineBytes) thread::Mutex queue_mu_;
  bool closed_ ABSL_GUARDED_BY(queue_mu_) = false;
  bool wakeup_armed_ ABSL_GUARDED_BY(queue_mu_) = false;
  std::vector<Command> incoming_ ABSL_GUARDED_BY(queue_mu_);
  uv_async_t wake_{};

  // Loop-thread-only hot state on its own cache line (zero false sharing with
  // producer threads).
  alignas(kCacheLineBytes) uv_loop_t owned_loop_{};
  uv_loop_t* absl_nullable loop_ptr_ = nullptr;
  uv_timer_t timer_{};
  uv_check_t check_{};
  bool timer_initialized_ = false;
  bool check_initialized_ = false;
  bool check_active_ = false;
  size_t pending_close_handles_ = 0;

  bool shutting_down_ = false;
  std::vector<Command> drain_buf_;
  absl::InlinedVector<AsyncConn* absl_nonnull, 16> deferred_flush_conns_;
  SSL_CTX* absl_nullable shared_ssl_ctx_ = nullptr;
  SSL_SESSION* absl_nullable cached_ssl_session_ = nullptr;
  bool has_cached_addr_ = false;
  sockaddr_storage cached_addr_{};
  socklen_t cached_addr_len_ = 0;
  int cached_family_ = 0;
  int cached_socktype_ = 0;
  int cached_protocol_ = 0;
  uint64_t next_conn_id_ = 1;
  uint64_t next_cancel_id_ = 1;
  absl::flat_hash_map<uint64_t, std::unique_ptr<AsyncConn>> conns_;
  absl::flat_hash_map<uint64_t, std::unique_ptr<AsyncConn>> closing_conns_;
  absl::flat_hash_map<uint64_t, std::unique_ptr<PendingCancel>> active_cancels_;
  absl::flat_hash_map<uint64_t, std::unique_ptr<PendingCancel>> closing_cancels_;
  std::deque<QueryOp> pending_queries_;
  std::deque<QueryOp> pending_exclusive_;
};

// ---- PostgresPreparedStmtImpl ----

class PostgresPreparedStmtImpl final : public PreparedStatement {
 public:
  PostgresPreparedStmtImpl(PostgresPool* absl_nonnull pool,
                           std::weak_ptr<std::atomic<bool>> owner_alive,
                           std::string sql, size_t expected_param_count,
                           bool is_tx_pinned, size_t shard_idx,
                           uint64_t conn_id,
                           PostgresTransaction* absl_nullable tx)
      : pool_(pool),
        owner_alive_(std::move(owner_alive)),
        sql_(std::move(sql)),
        expected_param_count_(expected_param_count),
        is_tx_pinned_(is_tx_pinned),
        shard_idx_(shard_idx),
        conn_id_(conn_id),
        tx_(tx) {}

  absl::StatusOr<ResultSet> Query(std::span<const SqlValue> params,
                                  const QueryOptions& options) override {
    ABSL_RETURN_IF_ERROR(CheckValid(params.size()));
    ABSL_ASSIGN_OR_RETURN(
        auto wire_params,
        EncodeParamSpan<PostgresPool::WireParam>(params));
    if (is_tx_pinned_) {
      auto res = pool_->QueryRenderedOnConn(shard_idx_, conn_id_, sql_,
                                            std::move(wire_params),
                                            /*use_simple_query=*/false, options);
      if (!res.ok() && tx_ != nullptr && IsTransportError(res.status())) {
        tx_->healthy_ = false;
      }
      return res;
    }
    return pool_->shards_[pool_->PickShard()]
        ->SubmitQuery(sql_, std::move(wire_params), /*use_simple_query=*/false,
                      options)
        .Await();
  }

  absl::StatusOr<int64_t> Execute(std::span<const SqlValue> params,
                                  const QueryOptions& options) override {
    ABSL_ASSIGN_OR_RETURN(ResultSet rs, Query(params, options));
    return rs.affected_rows;
  }

  absl::Status QueryRows(std::span<const SqlValue> params, RowCallback on_row,
                         const QueryOptions& options) override {
    ABSL_RETURN_IF_ERROR(CheckValid(params.size()));
    ABSL_ASSIGN_OR_RETURN(
        auto wire_params,
        EncodeParamSpan<PostgresPool::WireParam>(params));
    if (is_tx_pinned_) {
      absl::Status st = pool_->QueryRowsRenderedOnConn(
          shard_idx_, conn_id_, sql_, std::move(wire_params), std::move(on_row),
          options);
      if (!st.ok() && tx_ != nullptr && IsTransportError(st)) {
        tx_->healthy_ = false;
      }
      return st;
    }
    return pool_->shards_[pool_->PickShard()]
        ->SubmitQueryRows(sql_, std::move(wire_params), std::move(on_row),
                          options)
        .Await()
        .status();
  }

 private:
  absl::Status CheckValid(size_t got_params) const {
    auto alive = owner_alive_.lock();
    if (alive == nullptr || !alive->load(std::memory_order_acquire)) {
      return absl::FailedPreconditionError(
          is_tx_pinned_
              ? "PostgreSQL prepared statement outlived its transaction"
              : "PostgreSQL prepared statement outlived its pool");
    }
    if (is_tx_pinned_ && (tx_ == nullptr || !tx_->active())) {
      return absl::FailedPreconditionError(
          "PostgreSQL transaction is no longer active");
    }
    if (got_params != expected_param_count_) {
      return absl::InvalidArgumentError(absl::StrCat(
          "PostgreSQL prepared statement parameter count mismatch: expected ",
          expected_param_count_, ", got ", got_params));
    }
    return absl::OkStatus();
  }

  PostgresPool* absl_nonnull pool_;
  std::weak_ptr<std::atomic<bool>> owner_alive_;
  std::string sql_;
  size_t expected_param_count_ = 0;
  bool is_tx_pinned_ = false;
  size_t shard_idx_ = 0;
  uint64_t conn_id_ = 0;
  PostgresTransaction* absl_nullable tx_ = nullptr;
};

// ---- PostgresExtension ----

absl::Status PostgresExtension::AdvisoryLock(int64_t key,
                                             const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(
      auto q, Compose(TrustedSql::From<"SELECT pg_advisory_lock(">(),
                      Bind(key), TrustedSql::From<")">()));
  if (tx_ != nullptr) {
    return tx_->Execute(q, options).status();
  }
  if (pool_ != nullptr) {
    return pool_->Execute(q, options).status();
  }
  if (conn_ != nullptr) {
    return conn_->Execute(q, options).status();
  }
  return absl::FailedPreconditionError("PostgresExtension has no owner");
}

absl::StatusOr<bool> PostgresExtension::TryAdvisoryLock(
    int64_t key, const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(
      auto q, Compose(TrustedSql::From<"SELECT pg_try_advisory_lock(">(),
                      Bind(key), TrustedSql::From<")">()));
  if (tx_ != nullptr) {
    ABSL_ASSIGN_OR_RETURN(auto row, tx_->QueryOne(q, options));
    return row.Get<bool>(0);
  }
  if (pool_ != nullptr) {
    ABSL_ASSIGN_OR_RETURN(auto row, pool_->QueryOne(q, options));
    return row.Get<bool>(0);
  }
  if (conn_ != nullptr) {
    ABSL_ASSIGN_OR_RETURN(auto rs, conn_->Query(q, options));
    if (rs.rows.size() != 1) {
      return absl::InternalError("pg_try_advisory_lock returned unexpected rows");
    }
    return rs.rows[0].Get<bool>(0);
  }
  return absl::FailedPreconditionError("PostgresExtension has no owner");
}

absl::StatusOr<bool> PostgresExtension::AdvisoryUnlock(
    int64_t key, const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(
      auto q, Compose(TrustedSql::From<"SELECT pg_advisory_unlock(">(),
                      Bind(key), TrustedSql::From<")">()));
  if (tx_ != nullptr) {
    ABSL_ASSIGN_OR_RETURN(auto row, tx_->QueryOne(q, options));
    return row.Get<bool>(0);
  }
  if (pool_ != nullptr) {
    ABSL_ASSIGN_OR_RETURN(auto row, pool_->QueryOne(q, options));
    return row.Get<bool>(0);
  }
  if (conn_ != nullptr) {
    ABSL_ASSIGN_OR_RETURN(auto rs, conn_->Query(q, options));
    if (rs.rows.size() != 1) {
      return absl::InternalError("pg_advisory_unlock returned unexpected rows");
    }
    return rs.rows[0].Get<bool>(0);
  }
  return absl::FailedPreconditionError("PostgresExtension has no owner");
}

absl::Status PostgresExtension::AdvisoryXactLock(int64_t key,
                                                 const QueryOptions& options) {
  if (tx_ == nullptr || !tx_->active()) {
    return absl::FailedPreconditionError(
        "AdvisoryXactLock requires an active PostgresTransaction");
  }
  ABSL_ASSIGN_OR_RETURN(
      auto q, Compose(TrustedSql::From<"SELECT pg_advisory_xact_lock(">(),
                      Bind(key), TrustedSql::From<")">()));
  return tx_->Execute(q, options).status();
}

absl::StatusOr<bool> PostgresExtension::TryAdvisoryXactLock(
    int64_t key, const QueryOptions& options) {
  if (tx_ == nullptr || !tx_->active()) {
    return absl::FailedPreconditionError(
        "TryAdvisoryXactLock requires an active PostgresTransaction");
  }
  ABSL_ASSIGN_OR_RETURN(
      auto q, Compose(TrustedSql::From<"SELECT pg_try_advisory_xact_lock(">(),
                      Bind(key), TrustedSql::From<")">()));
  ABSL_ASSIGN_OR_RETURN(auto row, tx_->QueryOne(q, options));
  return row.Get<bool>(0);
}

absl::StatusOr<int64_t> PostgresExtension::CopyFromStdin(
    std::string_view table_name, std::span<const std::string_view> columns,
    std::string_view csv_or_tsv_payload, PgCopyFormat format,
    const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(
      std::string copy_sql,
      BuildCopySql(table_name, columns, csv_or_tsv_payload, format));
  if (tx_ != nullptr) {
    return tx_->RunCopyIn(std::move(copy_sql), csv_or_tsv_payload, options);
  }
  if (pool_ != nullptr) {
    const size_t shard = pool_->PickShard();
    return pool_->CopyInOnConn(shard, /*conn_id=*/0, std::move(copy_sql),
                               csv_or_tsv_payload, options);
  }
  if (conn_ != nullptr) {
    return conn_->RunCopyIn(copy_sql, csv_or_tsv_payload, options);
  }
  return absl::FailedPreconditionError("PostgresExtension has no owner");
}

// ---- PostgresTransaction ----

PostgresTransaction::PostgresTransaction(PostgresPool* absl_nonnull pool,
                                         size_t shard_idx, uint64_t conn_id)
    : pool_(pool),
      shard_idx_(shard_idx),
      conn_id_(conn_id),
      active_(true),
      healthy_(true) {}

PostgresTransaction::~PostgresTransaction() {
  if (active_) {
    (void)Rollback();
  } else {
    ReleaseConnection();
  }
}

BackendCapabilities PostgresTransaction::Capabilities() const {
  return pool_ != nullptr ? pool_->Capabilities()
                          : BackendCapabilities::DefaultPostgres();
}

ExecutionPolicy PostgresTransaction::Policy() const {
  return pool_ != nullptr ? pool_->Policy() : ExecutionPolicy::kCompileTimeOnly;
}

void PostgresTransaction::ReleaseConnection() {
  alive_->store(false, std::memory_order_release);
  if (pool_ != nullptr && conn_id_ != 0) {
    pool_->ReleaseTxConn(shard_idx_, conn_id_, healthy_);
  }
  conn_id_ = 0;
  active_ = false;
}

absl::Status PostgresTransaction::ExecuteControlSql(
    std::string sql, const QueryOptions& options) {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  auto res = pool_->QueryRenderedOnConn(shard_idx_, conn_id_, std::move(sql),
                                        {}, /*use_simple_query=*/true, options);
  if (!res.ok()) {
    if (IsTransportError(res.status())) {
      healthy_ = false;
    }
    return res.status();
  }
  return absl::OkStatus();
}

absl::StatusOr<int64_t> PostgresTransaction::RunCopyIn(
    std::string copy_sql, std::string_view payload,
    const QueryOptions& options) {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  auto res = pool_->CopyInOnConn(shard_idx_, conn_id_, std::move(copy_sql),
                                 payload, options);
  if (!res.ok() && IsTransportError(res.status())) {
    healthy_ = false;
  }
  return res;
}

absl::StatusOr<ResultSet> PostgresTransaction::Query(
    const class Query& query, const QueryOptions& options) {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  ABSL_RETURN_IF_ERROR(CheckExecutionPolicy(query, pool_->options_.policy,
                                            pool_->options_.catalogue.get()));
  const BackendCapabilities caps = pool_->Capabilities();
  ABSL_ASSIGN_OR_RETURN(auto rendered,
                        query.Render(Dialect::kPostgres, &caps));
  ABSL_ASSIGN_OR_RETURN(
      auto wire_params,
      EncodeParamSpan<PostgresPool::WireParam>(rendered.params));
  auto res = pool_->QueryRenderedOnConn(shard_idx_, conn_id_,
                                        std::move(rendered.sql),
                                        std::move(wire_params),
                                        /*use_simple_query=*/false, options);
  if (!res.ok() && IsTransportError(res.status())) {
    healthy_ = false;
  }
  return res;
}

absl::StatusOr<int64_t> PostgresTransaction::Execute(
    const class Query& query, const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(ResultSet rs, Query(query, options));
  return rs.affected_rows;
}

absl::Status PostgresTransaction::QueryRows(const class Query& query,
                                            RowCallback on_row,
                                            const QueryOptions& options) {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  ABSL_RETURN_IF_ERROR(CheckExecutionPolicy(query, pool_->options_.policy,
                                            pool_->options_.catalogue.get()));
  const BackendCapabilities caps = pool_->Capabilities();
  ABSL_ASSIGN_OR_RETURN(auto rendered,
                        query.Render(Dialect::kPostgres, &caps));
  ABSL_ASSIGN_OR_RETURN(
      auto wire_params,
      EncodeParamSpan<PostgresPool::WireParam>(rendered.params));
  absl::Status st = pool_->QueryRowsRenderedOnConn(
      shard_idx_, conn_id_, std::move(rendered.sql), std::move(wire_params),
      std::move(on_row), options);
  if (!st.ok() && IsTransportError(st)) {
    healthy_ = false;
  }
  return st;
}

absl::StatusOr<std::unique_ptr<PreparedStatement>>
PostgresTransaction::Prepare(const class Query& template_query) {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  ABSL_RETURN_IF_ERROR(CheckExecutionPolicy(
      template_query, pool_->options_.policy, pool_->options_.catalogue.get()));
  const BackendCapabilities caps = pool_->Capabilities();
  ABSL_ASSIGN_OR_RETURN(auto rendered,
                        template_query.Render(Dialect::kPostgres, &caps));
  return std::make_unique<PostgresPreparedStmtImpl>(
      pool_, alive_, std::move(rendered.sql), rendered.params.size(),
      /*is_tx_pinned=*/true, shard_idx_, conn_id_, this);
}

absl::StatusOr<ResultSet> PostgresTransaction::QueryRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  if (!pool_->options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this PostgreSQL pool");
  }
  ABSL_ASSIGN_OR_RETURN(
      auto wire_params,
      EncodeParamSpan<PostgresPool::WireParam>(raw.params()));
  auto res = pool_->QueryRenderedOnConn(shard_idx_, conn_id_, raw.sql(),
                                        std::move(wire_params),
                                        /*use_simple_query=*/false, options);
  if (!res.ok() && IsTransportError(res.status())) {
    healthy_ = false;
  }
  return res;
}

absl::StatusOr<int64_t> PostgresTransaction::ExecuteRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  if (!pool_->options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this PostgreSQL pool");
  }
  const bool use_simple = raw.params().empty();
  std::vector<PostgresPool::WireParam> wire_params;
  if (!use_simple) {
    ABSL_ASSIGN_OR_RETURN(
        wire_params, EncodeParamSpan<PostgresPool::WireParam>(raw.params()));
  }
  auto res = pool_->QueryRenderedOnConn(shard_idx_, conn_id_, raw.sql(),
                                        std::move(wire_params), use_simple,
                                        options);
  if (!res.ok()) {
    if (IsTransportError(res.status())) {
      healthy_ = false;
    }
    return res.status();
  }
  return res->affected_rows;
}

absl::Status PostgresTransaction::Commit() {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    return absl::FailedPreconditionError("PostgresTransaction is not active");
  }
  active_ = false;
  absl::Status commit_st = absl::OkStatus();
  if (healthy_) {
    auto res = pool_->QueryRenderedOnConn(shard_idx_, conn_id_, "COMMIT", {},
                                          /*use_simple_query=*/true, {});
    if (!res.ok()) {
      commit_st = res.status();
      if (IsTransportError(commit_st)) {
        healthy_ = false;
      }
    }
  } else {
    commit_st = absl::UnavailableError(
        "PostgresTransaction connection became unhealthy before commit");
  }
  ReleaseConnection();
  return commit_st;
}

absl::Status PostgresTransaction::Rollback() {
  if (!active_ || conn_id_ == 0 || pool_ == nullptr) {
    ReleaseConnection();
    return absl::OkStatus();
  }
  active_ = false;
  absl::Status rb_st = absl::OkStatus();
  if (healthy_) {
    auto res = pool_->QueryRenderedOnConn(shard_idx_, conn_id_, "ROLLBACK", {},
                                          /*use_simple_query=*/true, {});
    if (!res.ok()) {
      healthy_ = false;
      rb_st = res.status();
    }
  }
  ReleaseConnection();
  return rb_st;
}

absl::Status PostgresTransaction::Savepoint(std::string_view name) {
  ABSL_ASSIGN_OR_RETURN(auto id, Identifier::Create(name));
  return ExecuteControlSql(absl::StrCat("SAVEPOINT ", id.Quote()));
}

absl::Status PostgresTransaction::ReleaseSavepoint(std::string_view name) {
  ABSL_ASSIGN_OR_RETURN(auto id, Identifier::Create(name));
  return ExecuteControlSql(absl::StrCat("RELEASE SAVEPOINT ", id.Quote()));
}

absl::Status PostgresTransaction::RollbackToSavepoint(std::string_view name) {
  ABSL_ASSIGN_OR_RETURN(auto id, Identifier::Create(name));
  return ExecuteControlSql(absl::StrCat("ROLLBACK TO SAVEPOINT ", id.Quote()));
}

// ---- PostgresPool ----

PostgresPool::PostgresPool(PostgresOptions options)
    : options_(std::move(options)),
      shared_caps_(std::make_shared<SharedCapabilities>()) {
  static std::atomic<size_t> g_pool_salt{0};
  pool_salt_ = g_pool_salt.fetch_add(1, std::memory_order_relaxed);

  const size_t total_pool = std::max<size_t>(1, options_.pool_size);
  size_t requested_loops = options_.io_loops;
  if (requested_loops == 0) {
    requested_loops = std::max<size_t>(
        1, static_cast<size_t>(std::thread::hardware_concurrency()));
  }
  const bool dedicated_shards =
      (requested_loops > 1) || !options_.use_shared_uv_loop;
  const size_t num_shards =
      dedicated_shards ? std::min<size_t>(total_pool, requested_loops) : 1;

  shards_.reserve(num_shards);
  for (size_t i = 0; i < num_shards; ++i) {
    PostgresOptions shard_opts = options_;
    shard_opts.use_shared_uv_loop = !dedicated_shards;
    const size_t base = total_pool / num_shards;
    const size_t extra = (i < (total_pool % num_shards)) ? 1 : 0;
    shard_opts.pool_size = std::max<size_t>(1, base + extra);
    shards_.push_back(
        std::make_shared<Engine>(std::move(shard_opts), shared_caps_));
  }
}

PostgresPool::~PostgresPool() { Close(); }

BackendCapabilities PostgresPool::Capabilities() const {
  return shared_caps_->Snapshot();
}

void PostgresPool::Close() {
  alive_->store(false, std::memory_order_release);
  for (const std::shared_ptr<Engine>& shard : shards_) {
    if (shard != nullptr) {
      shard->Close();
    }
  }
}

size_t PostgresPool::PickShard() {
  const size_t n = shards_.size();
  if (n <= 1) {
    return 0;
  }
  // Thread-local affinity seed assigned once per thread lifetime (zero shared
  // atomics on the hot path). N concurrent threads hit N independent shards.
  static std::atomic<size_t> g_thread_shard_seed{0};
  thread_local const size_t tl_seed =
      g_thread_shard_seed.fetch_add(1, std::memory_order_relaxed);
  thread_local size_t tl_spill_cursor = 0;

  const size_t home = (tl_seed + pool_salt_) % n;
  if (!shards_[home]->IsOverloaded() && !shards_[home]->IsClosed()) {
    return home;
  }
  for (size_t offset = 1; offset < n; ++offset) {
    const size_t candidate = (home + offset) % n;
    if (!shards_[candidate]->IsOverloaded() &&
        !shards_[candidate]->IsClosed()) {
      return candidate;
    }
  }
  // All shards busy (e.g., single-thread async fan-out burst): distribute via
  // thread-local cursor with zero cross-thread contention.
  return (home + (++tl_spill_cursor)) % n;
}

void PostgresPool::Prewarm(size_t count) {
  if (shards_.empty() || count == 0) {
    return;
  }
  const size_t n = shards_.size();
  for (size_t i = 0; i < n; ++i) {
    const size_t per_shard = (count / n) + (i < (count % n) ? 1 : 0);
    if (per_shard > 0) {
      shards_[i]->SubmitPrewarm(per_shard);
    }
  }
}

a11::Future<ResultSet> PostgresPool::QueryAsync(const class Query& query,
                                                const QueryOptions& options) {
  if (absl::Status pol = CheckExecutionPolicy(query, options_.policy,
                                              options_.catalogue.get());
      !pol.ok()) {
    return a11::FailedFuture<ResultSet>(std::move(pol));
  }
  std::string sql;
  absl::InlinedVector<const SqlValue*, 16> param_ptrs;
  absl::Status render_st;
  if (query.required_features().empty()) {
    render_st = query.RenderBorrowed(Dialect::kPostgres, &sql, &param_ptrs);
  } else {
    const BackendCapabilities caps = Capabilities();
    render_st =
        query.RenderBorrowed(Dialect::kPostgres, &sql, &param_ptrs, &caps);
  }
  if (!render_st.ok()) {
    return a11::FailedFuture<ResultSet>(std::move(render_st));
  }
  auto wire_params = EncodeParamPtrs<WireParam>(param_ptrs);
  if (!wire_params.ok()) {
    return a11::FailedFuture<ResultSet>(wire_params.status());
  }
  return shards_[PickShard()]->SubmitQuery(
      std::move(sql), std::move(*wire_params),
      /*use_simple_query=*/false, options);
}

a11::Future<int64_t> PostgresPool::ExecuteAsync(const class Query& query,
                                                const QueryOptions& options) {
  if (absl::Status pol = CheckExecutionPolicy(query, options_.policy,
                                              options_.catalogue.get());
      !pol.ok()) {
    return a11::FailedFuture<int64_t>(std::move(pol));
  }
  std::string sql;
  absl::InlinedVector<const SqlValue*, 16> param_ptrs;
  absl::Status render_st;
  if (query.required_features().empty()) {
    render_st = query.RenderBorrowed(Dialect::kPostgres, &sql, &param_ptrs);
  } else {
    const BackendCapabilities caps = Capabilities();
    render_st =
        query.RenderBorrowed(Dialect::kPostgres, &sql, &param_ptrs, &caps);
  }
  if (!render_st.ok()) {
    return a11::FailedFuture<int64_t>(std::move(render_st));
  }
  auto wire_params = EncodeParamPtrs<WireParam>(param_ptrs);
  if (!wire_params.ok()) {
    return a11::FailedFuture<int64_t>(wire_params.status());
  }
  return shards_[PickShard()]->SubmitExecute(
      std::move(sql), std::move(*wire_params),
      /*use_simple_query=*/false, options);
}

a11::Future<a11::Unit> PostgresPool::QueryRowsAsync(
    const class Query& query, RowCallback on_row, const QueryOptions& options) {
  if (absl::Status pol = CheckExecutionPolicy(query, options_.policy,
                                              options_.catalogue.get());
      !pol.ok()) {
    return a11::FailedTask(std::move(pol));
  }
  std::string sql;
  absl::InlinedVector<const SqlValue*, 16> param_ptrs;
  absl::Status render_st;
  if (query.required_features().empty()) {
    render_st = query.RenderBorrowed(Dialect::kPostgres, &sql, &param_ptrs);
  } else {
    const BackendCapabilities caps = Capabilities();
    render_st =
        query.RenderBorrowed(Dialect::kPostgres, &sql, &param_ptrs, &caps);
  }
  if (!render_st.ok()) {
    return a11::FailedTask(std::move(render_st));
  }
  auto wire_params = EncodeParamPtrs<WireParam>(param_ptrs);
  if (!wire_params.ok()) {
    return a11::FailedTask(wire_params.status());
  }
  return shards_[PickShard()]->SubmitQueryRows(
      std::move(sql), std::move(*wire_params), std::move(on_row), options);
}

a11::Future<a11::Unit> PostgresPool::PingAsync() {
  return shards_[PickShard()]->SubmitPing();
}

absl::StatusOr<ResultSet> PostgresPool::Query(const class Query& query,
                                              const QueryOptions& options) {
  return QueryAsync(query, options).Await();
}

absl::StatusOr<int64_t> PostgresPool::Execute(const class Query& query,
                                              const QueryOptions& options) {
  return ExecuteAsync(query, options).Await();
}

absl::Status PostgresPool::QueryRows(const class Query& query,
                                     RowCallback on_row,
                                     const QueryOptions& options) {
  return QueryRowsAsync(query, std::move(on_row), options).Await().status();
}

absl::StatusOr<std::unique_ptr<PreparedStatement>> PostgresPool::Prepare(
    const class Query& template_query) {
  if (!alive_->load(std::memory_order_acquire)) {
    return absl::FailedPreconditionError("PostgresPool is closed");
  }
  ABSL_RETURN_IF_ERROR(CheckExecutionPolicy(template_query, options_.policy,
                                            options_.catalogue.get()));
  const BackendCapabilities caps = Capabilities();
  ABSL_ASSIGN_OR_RETURN(auto rendered,
                        template_query.Render(Dialect::kPostgres, &caps));
  return std::make_unique<PostgresPreparedStmtImpl>(
      this, alive_, std::move(rendered.sql), rendered.params.size(),
      /*is_tx_pinned=*/false, /*shard_idx=*/0, /*conn_id=*/0, nullptr);
}

absl::StatusOr<ResultSet> PostgresPool::QueryRaw(const ExplicitRawSql& raw,
                                                 const QueryOptions& options) {
  if (!options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this PostgreSQL pool");
  }
  ABSL_ASSIGN_OR_RETURN(auto wire_params,
                        EncodeParamSpan<WireParam>(raw.params()));
  return shards_[PickShard()]
      ->SubmitQuery(raw.sql(), std::move(wire_params),
                    /*use_simple_query=*/false, options)
      .Await();
}

absl::StatusOr<int64_t> PostgresPool::ExecuteRaw(const ExplicitRawSql& raw,
                                                 const QueryOptions& options) {
  if (!options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this PostgreSQL pool");
  }
  const bool use_simple = raw.params().empty();
  std::vector<WireParam> wire_params;
  if (!use_simple) {
    ABSL_ASSIGN_OR_RETURN(wire_params,
                          EncodeParamSpan<WireParam>(raw.params()));
  }
  ABSL_ASSIGN_OR_RETURN(
      ResultSet rs,
      shards_[PickShard()]
          ->SubmitQuery(raw.sql(), std::move(wire_params), use_simple, options)
          .Await());
  return rs.affected_rows;
}

absl::StatusOr<std::unique_ptr<PostgresTransaction>>
PostgresPool::BeginPostgres(TxOptions options) {
  const size_t shard = PickShard();
  ABSL_ASSIGN_OR_RETURN(
      uint64_t conn_id,
      shards_[shard]->SubmitBeginTx(BuildBeginSql(options)).Await());
  return std::unique_ptr<PostgresTransaction>(
      new PostgresTransaction(this, shard, conn_id));
}

absl::StatusOr<std::unique_ptr<Transaction>> PostgresPool::Begin(
    TxOptions options) {
  ABSL_ASSIGN_OR_RETURN(auto tx, BeginPostgres(options));
  return std::unique_ptr<Transaction>(std::move(tx));
}

absl::Status PostgresPool::Ping() { return PingAsync().Await().status(); }

absl::StatusOr<ResultSet> PostgresPool::QueryRenderedOnConn(
    size_t shard_idx, uint64_t conn_id, std::string sql,
    std::vector<WireParam> params, bool use_simple_query,
    const QueryOptions& options) {
  return shards_[shard_idx]
      ->SubmitQuery(std::move(sql), std::move(params), use_simple_query,
                    options, conn_id)
      .Await();
}

absl::Status PostgresPool::QueryRowsRenderedOnConn(
    size_t shard_idx, uint64_t conn_id, std::string sql,
    std::vector<WireParam> params, RowCallback on_row,
    const QueryOptions& options) {
  return shards_[shard_idx]
      ->SubmitQueryRows(std::move(sql), std::move(params), std::move(on_row),
                        options, conn_id)
      .Await()
      .status();
}

absl::StatusOr<int64_t> PostgresPool::CopyInOnConn(
    size_t shard_idx, uint64_t conn_id, std::string copy_sql,
    std::string_view payload, const QueryOptions& options) {
  return shards_[shard_idx]
      ->SubmitCopyIn(std::move(copy_sql), std::string(payload), options,
                     conn_id)
      .Await();
}

void PostgresPool::ReleaseTxConn(size_t shard_idx, uint64_t conn_id,
                                 bool healthy) {
  if (shard_idx < shards_.size() && shards_[shard_idx] != nullptr) {
    shards_[shard_idx]->SubmitReleaseTx(conn_id, healthy);
  }
}

}  // namespace a11::sql
