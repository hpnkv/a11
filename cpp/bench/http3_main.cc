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

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <numeric>
#include <vector>

#include <absl/log/log.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>

#include "a11/concurrency/executor.h"
#include "a11/net/http.h"
#include "thread/fiber.h"

using namespace a11;
using namespace a11::net;

int RunBenchmarks(int argc, char** argv) {
  if (argc < 2 || argc > 3) {
    return 2;
  }
  const std::filesystem::path certificates(argv[1]);
  std::cout << "protocol,bytes,concurrency,requests,seconds,requests_per_"
               "second,mib_per_second,p50_ms,p95_ms,max_ms,total_request_ms\n";
  for (bool quic : {false, true}) {
    if (argc == 3 && std::string_view(argv[2]) != (quic ? "h3" : "h2")) {
      continue;
    }
    for (size_t bytes : {size_t{64}, size_t{65536}, size_t{1048576}}) {
      for (int concurrency : {1, 16}) {
        HttpOptions options;
        options.enable_h3 = quic;
        options.client_preference =
            quic ? HttpOptions::ProtocolPreference::kHttp3
                 : HttpOptions::ProtocolPreference::kHttp2;
        options.http3_connect_timeout = absl::Seconds(5);
        options.tls.enabled = true;
        options.tls.certificate_pem_file =
            (certificates / "localhost-cert.pem").string();
        options.tls.key_pem_file =
            (certificates / "localhost-key.pem").string();
        auto payload = std::make_shared<const std::string>(bytes, 'x');
        auto server = HttpServer::Create(
            "127.0.0.1", 0,
            [payload](HttpRequest,
                      std::shared_ptr<HttpResponseWriter> response) {
              auto status = response->SendResponse(200, {}, *payload);
              return status.ok() ? ReadyTask() : FailedTask(status);
            },
            options);
        if (!server.ok()) {
          LOG(ERROR) << server.status();
          return 1;
        }
        options.tls.certificate_pem_file.clear();
        options.tls.key_pem_file.clear();
        options.tls.ca_certificate_pem_file =
            (certificates / "localhost-cert.pem").string();
        auto client =
            HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                .Await(absl::Now() + absl::Seconds(10));
        if (!client.ok()) {
          LOG(ERROR) << client.status();
          return 1;
        }
        for (int warmup = 0; warmup < 64; ++warmup) {
          auto response = (*client)
                              ->Request("GET", "/")
                              .Await(absl::Now() + absl::Seconds(10));
          if (!response.ok() || response->body != *payload) {
            return 1;
          }
        }
        const int batches = bytes == 64      ? (concurrency == 1 ? 8192 : 1024)
                            : bytes == 65536 ? (concurrency == 1 ? 2048 : 512)
                                             : (concurrency == 1 ? 256 : 64);
        std::vector<double> latency;
        const auto start = std::chrono::steady_clock::now();
        for (int batch = 0; batch < batches; ++batch) {
          std::vector<Future<double>> pending;
          for (int i = 0; i < concurrency; ++i) {
            pending.push_back(Submit<double>(
                [client = *client, bytes]() -> absl::StatusOr<double> {
                  const auto begin = std::chrono::steady_clock::now();
                  auto result = client->Request("GET", "/")
                                    .Await(absl::Now() + absl::Seconds(10));
                  if (!result.ok()) {
                    return result.status();
                  }
                  if (result->body.size() != bytes) {
                    return absl::DataLossError(
                        "Benchmark response size mismatch");
                  }
                  return std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - begin)
                      .count();
                }));
          }
          for (auto& request : pending) {
            auto result = request.Await();
            if (!result.ok()) {
              LOG(ERROR) << result.status();
              return 1;
            }
            latency.push_back(*result);
          }
        }
        const double seconds = std::chrono::duration<double>(
                                   std::chrono::steady_clock::now() - start)
                                   .count();
        std::sort(latency.begin(), latency.end());
        std::cout << (quic ? "h3" : "h2") << ',' << bytes << ',' << concurrency
                  << ',' << latency.size() << ',' << seconds << ','
                  << latency.size() / seconds << ','
                  << static_cast<double>(bytes) * latency.size() / seconds /
                         1048576
                  << ',' << latency[latency.size() / 2] << ','
                  << latency[latency.size() * 95 / 100] << ',' << latency.back()
                  << ',' << std::accumulate(latency.begin(), latency.end(), 0.0)
                  << '\n';
        (*client)->Close().IgnoreError();
        (*server)->Stop().IgnoreError();
      }
    }
  }
  return 0;
}

int main(int argc, char** argv) {
  int result = 0;
  auto driver = thread::NewTree({.name = "HTTP benchmark"},
                                [&] { result = RunBenchmarks(argc, argv); });
  driver->Join();
  return result;
}
