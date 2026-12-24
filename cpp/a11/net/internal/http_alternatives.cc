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

#include "a11/net/internal/http_alternatives.h"

#include <algorithm>
#include <string>

#include <absl/base/no_destructor.h>
#include <absl/container/flat_hash_map.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>
#include <absl/time/clock.h>

#include "a11/net/http/url.h"

namespace a11::net::internal {
namespace {
struct Alternative {
  std::uint16_t port = 0;
  absl::Time expires = absl::InfinitePast();
  absl::Time retry_after = absl::InfinitePast();
};

struct Cache {
  thread::Mutex mu;
  absl::flat_hash_map<std::string, Alternative> entries ABSL_GUARDED_BY(mu);
};

Cache& Alternatives() {
  static absl::NoDestructor<Cache> cache;
  return *cache;
}

std::string Key(std::string_view host, std::uint16_t port,
                const Http2Options& options) {
  // Length prefixes preserve field boundaries in paths and IPv6 authorities.
  std::string key;
  const std::string origin =
      absl::StrCat(absl::AsciiStrToLower(host), ":", port);
  for (std::string_view value :
       {std::string_view(origin),
        std::string_view(options.tls.ca_certificate_pem_file),
        std::string_view(options.tls.certificate_pem_file),
        std::string_view(options.tls.key_pem_file)}) {
    absl::StrAppend(&key, value.size(), ":", value);
  }
  absl::StrAppend(&key, options.tls.verify_peer ? "verified" : "unverified");
  return key;
}

std::string_view Trim(std::string_view value) {
  return absl::StripAsciiWhitespace(value);
}
}  // namespace

void RememberHttpAlternative(std::string_view host, std::uint16_t port,
                             const Http2Options& options,
                             const HttpHeaders& headers) {
  if (!options.tls.enabled) {
    return;
  }
  for (const auto& [name, value] : headers) {
    if (!absl::EqualsIgnoreCase(name, "alt-svc") || value.size() > 8192) {
      continue;
    }
    auto& cache = Alternatives();
    const std::string key = Key(host, port, options);
    if (Trim(value) == "clear") {
      thread::MutexLock lock(&cache.mu);
      cache.entries.erase(key);
      return;
    }
    for (std::string_view field : absl::StrSplit(value, ',')) {
      const size_t equals = field.find('=');
      if (equals == std::string_view::npos ||
          Trim(field.substr(0, equals)) != "h3") {
        continue;
      }
      field = Trim(field.substr(equals + 1));
      if (field.empty() || field.front() != '"') {
        continue;
      }
      const size_t quote = field.find('"', 1);
      if (quote == std::string_view::npos) {
        continue;
      }
      std::string authority(field.substr(1, quote - 1));
      if (!authority.empty() && authority.front() == ':') {
        std::string origin_host(host);
        if (absl::StrContains(origin_host, ':')) {
          origin_host = absl::StrCat("[", origin_host, "]");
        }
        authority = absl::StrCat(origin_host, authority);
      }
      auto parsed = ParseUrl(absl::StrCat("https://", authority));
      if (!parsed.ok() || !absl::EqualsIgnoreCase(parsed->host, host) ||
          parsed->target() != "/") {
        continue;
      }
      uint64_t lifetime = 86400;
      bool valid = true;
      for (std::string_view parameter :
           absl::StrSplit(field.substr(quote + 1), ';')) {
        parameter = Trim(parameter);
        if (parameter.empty()) {
          continue;
        }
        const size_t separator = parameter.find('=');
        if (separator == std::string_view::npos) {
          valid = false;
          break;
        }
        if (Trim(parameter.substr(0, separator)) != "ma") {
          continue;
        }
        auto seconds = Trim(parameter.substr(separator + 1));
        if (seconds.size() >= 2 && seconds.front() == '"' &&
            seconds.back() == '"') {
          seconds = seconds.substr(1, seconds.size() - 2);
        }
        if (!absl::SimpleAtoi(seconds, &lifetime)) {
          valid = false;
          break;
        }
      }
      if (!valid) {
        continue;
      }
      uint64_t age = 0;
      if (auto age_field = GetHttpHeader(headers, "age");
          age_field && absl::SimpleAtoi(*age_field, &age)) {
        lifetime = lifetime > age ? lifetime - age : 0;
      }
      thread::MutexLock lock(&cache.mu);
      if (lifetime == 0) {
        cache.entries.erase(key);
        return;
      }
      if (cache.entries.size() >= 128 &&
          cache.entries.find(key) == cache.entries.end()) {
        const auto oldest =
            std::min_element(cache.entries.begin(), cache.entries.end(),
                             [](const auto& a, const auto& b) {
                               return a.second.expires < b.second.expires;
                             });
        cache.entries.erase(oldest);
      }
      absl::Time retry_after = absl::InfinitePast();
      const auto prior = cache.entries.find(key);
      if (prior != cache.entries.end() && prior->second.port == parsed->port) {
        retry_after = prior->second.retry_after;
      }
      cache.entries[key] = Alternative{
          .port = parsed->port,
          .expires =
              absl::Now() + absl::Seconds(std::min<uint64_t>(lifetime, 86400)),
          .retry_after = retry_after};
      return;
    }
  }
}

std::optional<std::uint16_t> FindHttpAlternative(std::string_view host,
                                                 std::uint16_t port,
                                                 const Http2Options& options) {
  auto& cache = Alternatives();
  thread::MutexLock lock(&cache.mu);
  auto found = cache.entries.find(Key(host, port, options));
  if (found == cache.entries.end()) {
    return std::nullopt;
  }
  if (found->second.expires <= absl::Now()) {
    cache.entries.erase(found);
    return std::nullopt;
  }
  if (found->second.retry_after > absl::Now()) {
    return std::nullopt;
  }
  return found->second.port;
}

void ForgetHttpAlternative(std::string_view host, std::uint16_t port,
                           const Http2Options& options) {
  auto& cache = Alternatives();
  thread::MutexLock lock(&cache.mu);
  auto found = cache.entries.find(Key(host, port, options));
  if (found != cache.entries.end()) {
    found->second.retry_after = absl::Now() + absl::Minutes(1);
  }
}

void ObserveHttpAlternative(
    const std::shared_ptr<Http2ResponseStream>& response, std::string host,
    std::uint16_t port, Http2Options options) {
  response->Headers().OnReady(
      [host = std::move(host), port, options = std::move(options)](
          const absl::StatusOr<HttpResponseHead>& head) {
        if (head.ok()) {
          RememberHttpAlternative(host, port, options, head->headers);
        }
      });
}

void SetHttpAlternativeUsed(HttpHeaders* headers, std::string_view host,
                            std::optional<std::uint16_t> port) {
  if (!port) {
    return;
  }
  std::string authority(host);
  if (absl::StrContains(authority, ':')) {
    authority = absl::StrCat("[", authority, "]");
  }
  SetHttpHeader(headers, "alt-used", absl::StrCat(authority, ":", *port));
}

void AdvertiseHttpAlternative(HttpHeaders* headers, const Http2Options& options,
                              std::uint16_t port) {
  if (options.enable_h3 && options.tls.enabled &&
      !GetHttpHeader(*headers, "alt-svc")) {
    headers->emplace_back("alt-svc",
                          absl::StrCat("h3=\":", port, "\"; ma=86400"));
  }
}
}  // namespace a11::net::internal
