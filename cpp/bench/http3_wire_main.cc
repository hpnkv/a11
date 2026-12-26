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
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/log/log.h>
#include <absl/status/status_macros.h>
#include <absl/time/clock.h>

#include "a11/net/http.h"
#include "a11/net/http_sse_wire_stream.h"
#include "a11/net/websocket_wire_stream.h"
#include "a11/net/wire_stream_with_recv.h"
#include "thread/fiber.h"

namespace a11::net {
namespace {
Task Echo(const std::shared_ptr<WireStream>& stream,
          const std::shared_ptr<Promise<Unit>>& done) {
  return stream->Accept(
      [weak = std::weak_ptr<WireStream>(stream)](
          std::optional<data::WireMessage> message) {
        auto peer = weak.lock();
        if (peer == nullptr) {
          return ReadyTask();
        }
        auto status =
            message ? peer->Send(std::move(*message)) : peer->HalfClose();
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      [done] {
        done->SetValue(Unit{}).IgnoreError();
        return ReadyTask();
      });
}

absl::Status Run(const std::filesystem::path& certificates, bool quic, bool sse,
                 size_t bytes, int concurrency) {
  HttpOptions options;
  options.enable_h3 = quic;
  options.max_buffered_request_bytes = 64 * 1024 * 1024;
  options.max_buffered_response_bytes = 64 * 1024 * 1024;
  options.http3_max_pending_write_bytes = 64 * 1024 * 1024;
  options.client_preference = quic ? HttpOptions::ProtocolPreference::kHttp3
                                   : HttpOptions::ProtocolPreference::kHttp2;
  options.tls.enabled = true;
  options.tls.certificate_pem_file =
      (certificates / "localhost-cert.pem").string();
  options.tls.key_pem_file = (certificates / "localhost-key.pem").string();
  options.http3_connect_timeout = absl::Seconds(5);
  options.deadline = absl::Now() + absl::Seconds(60);

  struct Peers {
    thread::Mutex mu;
    std::vector<
        std::pair<std::shared_ptr<WireStream>, std::shared_ptr<Promise<Unit>>>>
        streams ABSL_GUARDED_BY(mu);
  };

  auto peers = std::make_shared<Peers>();
  const auto accept = [peers](const std::shared_ptr<WireStream>& stream) {
    auto done = std::make_shared<Promise<Unit>>();
    {
      thread::MutexLock lock(&peers->mu);
      peers->streams.emplace_back(stream, done);
    }
    return Echo(stream, done);
  };
  std::shared_ptr<WebSocketWireServer> ws_server;
  std::shared_ptr<HttpSseServer> sse_server;
  std::uint16_t port = 0;
  if (sse) {
    HttpSseOptions server_options;
    server_options.http2_options = options;
    ABSL_ASSIGN_OR_RETURN(
        sse_server,
        HttpSseServer::Create("127.0.0.1", 0, accept, server_options));
    port = sse_server->port();
  } else {
    WebSocketServerOptions server_options;
    server_options.bind_address = "127.0.0.1";
    server_options.port = 0;
    server_options.http2_options = options;
    ABSL_ASSIGN_OR_RETURN(ws_server,
                          WebSocketWireServer::Create(accept, server_options));
    ABSL_ASSIGN_OR_RETURN(port, ws_server->port());
  }
  const absl::Cleanup stop = [&] {
    if (ws_server != nullptr) {
      ws_server->Stop().IgnoreError();
    }
    if (sse_server != nullptr) {
      sse_server->Stop().IgnoreError();
    }
    std::vector<Task> completed;
    {
      thread::MutexLock lock(&peers->mu);
      for (const auto& peer : peers->streams) {
        completed.push_back(peer.second->future());
      }
    }
    for (auto& done : completed) {
      done.Await(options.deadline).status().IgnoreError();
    }
  };
  options.tls.certificate_pem_file.clear();
  options.tls.key_pem_file.clear();
  options.tls.ca_certificate_pem_file =
      (certificates / "localhost-cert.pem").string();
  std::shared_ptr<WireStream> raw;
  if (sse) {
    HttpSseOptions client_options;
    client_options.http2_options = options;
    client_options.outbound = SseOutboundDelivery::kStream;
    ABSL_ASSIGN_OR_RETURN(
        raw, HttpSseClientWireStream::CreateShared(
                 "https://127.0.0.1:" + std::to_string(port), client_options));
  } else {
    WebSocketClientOptions client_options;
    client_options.http2_options = options;
    ABSL_ASSIGN_OR_RETURN(
        raw, WebSocketWireStream::CreateClient(
                 "wss://127.0.0.1:" + std::to_string(port) + "/a11", {},
                 client_options));
  }
  ABSL_ASSIGN_OR_RETURN(auto client, WireStreamWithRecv::CreateShared(raw));
  auto client_done = std::make_shared<Promise<Unit>>();
  ABSL_RETURN_IF_ERROR(
      client
          ->Start({},
                  [client_done] {
                    client_done->SetValue(Unit{}).IgnoreError();
                    return ReadyTask();
                  })
          .Await(options.deadline)
          .status());
  const absl::Cleanup disconnect = [&] {
    client->Abort(absl::CancelledError("Benchmark complete")).IgnoreError();
    client_done->future().Await(options.deadline).status().IgnoreError();
  };
  data::WireMessage prototype;
  prototype.node_fragments.push_back(
      data::NodeFragment{.id = "bench",
                         .data = data::Chunk{.data = std::string(bytes, 'x')},
                         .seq = 0,
                         .continued = false});
  for (int warmup = 0; warmup < 64; ++warmup) {
    ABSL_RETURN_IF_ERROR(client->Send(prototype));
    ABSL_ASSIGN_OR_RETURN(auto result,
                          client->Receive().Await(options.deadline));
    if (!result || *result != prototype) {
      return absl::DataLossError("Wire benchmark warmup mismatch");
    }
  }
  std::vector<double> latency;
  const int batches = bytes == 64      ? (concurrency == 1 ? 8192 : 1024)
                      : bytes == 65536 ? (concurrency == 1 ? 1024 : 128)
                                       : (concurrency == 1 ? 128 : 16);
  const auto begin = std::chrono::steady_clock::now();
  for (int batch = 0; batch < batches; ++batch) {
    std::vector<std::chrono::steady_clock::time_point> started;
    for (int i = 0; i < concurrency; ++i) {
      prototype.node_fragments[0].seq =
          static_cast<std::uint32_t>(batch * concurrency + i);
      started.push_back(std::chrono::steady_clock::now());
      ABSL_RETURN_IF_ERROR(client->Send(prototype));
    }
    size_t received = 0;
    while (received < static_cast<size_t>(concurrency)) {
      ABSL_ASSIGN_OR_RETURN(auto result,
                            client->Receive().Await(options.deadline));
      if (!result || result->node_fragments.empty()) {
        return absl::DataLossError("Wire benchmark ended before echo");
      }
      for (const auto& fragment : result->node_fragments) {
        if (received >= static_cast<size_t>(concurrency) ||
            fragment.seq !=
                static_cast<std::uint32_t>(batch * concurrency) + received) {
          return absl::DataLossError(
              "Wire benchmark fragment ordering mismatch");
        }
        ABSL_ASSIGN_OR_RETURN(auto chunk, fragment.GetChunk());
        if (chunk->data.size() != bytes) {
          return absl::DataLossError("Wire benchmark body size mismatch");
        }
        latency.push_back(
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - started[received])
                .count());
        ++received;
      }
    }
  }
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - begin)
          .count();
  std::sort(latency.begin(), latency.end());
  std::cout << (sse ? "sse" : "websocket") << ',' << (quic ? "h3" : "h2") << ','
            << bytes << ',' << concurrency << ',' << latency.size() << ','
            << seconds << ',' << latency.size() / seconds << ','
            << static_cast<double>(bytes) * latency.size() / seconds / 1048576
            << ',' << latency[latency.size() / 2] << ','
            << latency[latency.size() * 95 / 100] << '\n';
  ABSL_RETURN_IF_ERROR(client->HalfClose());
  ABSL_RETURN_IF_ERROR(
      client->DrainOutgoingMessages().Await(options.deadline).status());
  ABSL_ASSIGN_OR_RETURN(auto end, client->Receive().Await(options.deadline));
  if (end) {
    return absl::DataLossError("Wire benchmark ended with unread messages");
  }
  ABSL_RETURN_IF_ERROR(client_done->future().Await(options.deadline).status());
  return absl::OkStatus();
}
}  // namespace
}  // namespace a11::net

int RunBenchmarks(int argc, char** argv) {
  if (argc < 2 || argc > 3) {
    return 2;
  }
  std::cout << "transport,protocol,bytes,concurrency,messages,seconds,messages_"
               "per_second,mib_per_second,p50_ms,p95_ms\n";
  for (bool sse : {false, true}) {
    for (bool quic : {false, true}) {
      if (argc == 3 && std::string_view(argv[2]) != (quic ? "h3" : "h2")) {
        continue;
      }
      for (size_t bytes : {size_t{64}, size_t{65536}, size_t{1048576}}) {
        for (int concurrency : {1, 16}) {
          auto status = a11::net::Run(argv[1], quic, sse, bytes, concurrency);
          if (!status.ok()) {
            LOG(ERROR) << status;
            return 1;
          }
        }
      }
    }
  }
  return 0;
}

int main(int argc, char** argv) {
  int result = 0;
  auto driver = thread::NewTree({.name = "WireStream benchmark"},
                                [&] { result = RunBenchmarks(argc, argv); });
  driver->Join();
  return result;
}
