/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "bench/consumer_suites.h"

#include <atomic>
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include <absl/log/check.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>

#include "a11/actions/log.h"
#include "a11/data/msgpack.h"
#include "a11/flow/diagnostic.h"
#include "a11/flow/offsets.h"
#include "a11/io/bytes.h"
#include "a11/json_codec.h"
#include "a11/net/byte_chunking.h"
#include "a11/net/http/download.h"
#include "a11/net/http2.h"
#if defined(A11_BENCH_FLOW_ACTIONS)
#include "a11/actions/action.h"
#include "a11/nodes/async_node.h"
#include "sdk/flow/actions/flow_actions.h"
#include "sdk/flow/actions/fs_actions.h"
#include "sdk/flow/actions/policy.h"
#endif

namespace a11::bench {
namespace {
std::atomic<std::uint64_t> consumed{0};

void NumericMsgpackSuite(Recorder& recorder, double scale) {
  for (const size_t count : {size_t{16}, size_t{4096}, size_t{65536}}) {
    for (const std::string_view kind :
         {"uint32", "uint64", "float32", "float64", "mixed_late", "fixint"}) {
      std::string encoded;
      data::MsgpackWriter header(&encoded);
      CHECK_OK(header.PackArrayHeader(count));
      for (size_t index = 0; index < count; ++index) {
        if (kind == "fixint") {
          encoded.push_back(static_cast<char>(index % 128));
        } else if (kind == "uint32") {
          encoded.push_back(static_cast<char>(0xce));
          io::AppendBigEndian(encoded,
                              static_cast<std::uint32_t>(65536 + index));
        } else if (kind == "float32") {
          encoded.push_back(static_cast<char>(0xca));
          io::AppendBigEndian(encoded,
                              std::bit_cast<std::uint32_t>(
                                  1.25F + static_cast<float>(index) * 0.125F));
        } else if (kind == "float64") {
          encoded.push_back(static_cast<char>(0xcb));
          io::AppendBigEndian(
              encoded, std::bit_cast<std::uint64_t>(
                           1.2345678901 + static_cast<double>(index) * 0.001));
        } else {
          encoded.push_back(static_cast<char>(
              kind == "mixed_late" && index + 1 == count ? 0xcb : 0xcf));
          io::AppendBigEndian(encoded, std::uint64_t{1} << 40U | index);
        }
      }
      const auto iterations =
          Scaled(2000000 / static_cast<std::int64_t>(count), scale, 8);
      const auto decoded = UnpackMsgpack(encoded, "benchmark array");
      CHECK_OK(decoded.status());
      CHECK_EQ(decoded->size(), count);
      recorder.Add(
          {.suite = "consumers",
           .name = "msgpack_numeric_decode",
           .metrics = Throughput(
               [&](std::int64_t) {
                 auto result = UnpackMsgpack(encoded, "benchmark array");
                 CHECK_OK(result.status());
                 consumed.fetch_add(result->size(), std::memory_order_relaxed);
               },
               iterations, iterations / 10, 1,
               static_cast<std::int64_t>(encoded.size())),
           .params = {{"kind", std::string(kind)},
                      {"elements", absl::StrCat(count)}}});
      if (kind == "uint64") {
        const auto checked = PackMsgpack(*decoded, "benchmark array");
        CHECK_OK(checked.status());
        CHECK_EQ(*checked, encoded);
        recorder.Add({.suite = "consumers",
                      .name = "msgpack_numeric_encode",
                      .metrics = Throughput(
                          [&](std::int64_t) {
                            auto result =
                                PackMsgpack(*decoded, "benchmark array");
                            CHECK_OK(result.status());
                            consumed.fetch_add(result->size(),
                                               std::memory_order_relaxed);
                          },
                          iterations, iterations / 10, 1,
                          static_cast<std::int64_t>(encoded.size())),
                      .params = {{"kind", std::string(kind)},
                                 {"elements", absl::StrCat(count)}}});
      }
    }
  }
}

}  // namespace

void ConsumerSuite(Recorder& recorder, double scale) {
  NumericMsgpackSuite(recorder, scale);
  const auto count = Scaled(10000, scale, 100);
  for (size_t length : {size_t{64}, size_t{65536}}) {
    const std::string line(length, 'x');
    flow::LineIndex lines(line);
    flow::TextIndex text(line);
    for (bool utf16 : {false, true}) {
      recorder.Add(
          {.suite = "consumers",
           .name = utf16 ? "flow_utf16_lookup" : "flow_diagnostic_lookup",
           .metrics = Latency(
               [&](std::int64_t i) {
                 const auto at = (static_cast<size_t>(i) * 977) % length;
                 consumed.fetch_add(
                     utf16 ? text.Utf16Of(at)
                           : static_cast<size_t>(lines.At(at).column),
                     std::memory_order_relaxed);
               },
               count, 10),
           .params = {{"line_bytes", absl::StrCat(length)}}});
    }
  }
  for (const auto level : {"info", "WARNING", "not-a-log-level"}) {
    recorder.Add({.suite = "consumers",
                  .name = "log_level_parse",
                  .metrics = Throughput(
                      [&](std::int64_t) {
                        consumed.fetch_add(actions::ParseLogLevel(level).ok(),
                                           std::memory_order_relaxed);
                      },
                      count * 20, 100),
                  .params = {{"level", level}}});
  }
  recorder.Add({.suite = "consumers",
                .name = "msgpack_typed_fields",
                .metrics = Throughput(
                    [&](std::int64_t) {
                      data::MsgpackWriter writer;
                      for (unsigned i = 0; i < 100; ++i) {
                        writer.PackUint(0x123456789abcdef0ULL + i);
                        CHECK_OK(
                            writer.PackBinary("a representative binary field"));
                      }
                      consumed.fetch_add(writer.bytes().size(),
                                         std::memory_order_relaxed);
                    },
                    count, 10, 100),
                .params = {{"fields_per_record", "200"}}});
  for (size_t length : {size_t{64}, size_t{4 * 1024 * 1024}}) {
    const std::string bytes(length, 'x');
    auto packets = net::SplitBytesIntoPackets(bytes, 1, 16384);
    CHECK_OK(packets.status());
    recorder.Add({.suite = "consumers",
                  .name = "channel_reassembly",
                  .metrics = Throughput(
                      [&](std::int64_t) {
                        net::ByteReassembler reassembler({});
                        for (const auto& packet : *packets) {
                          auto result = reassembler.Feed(packet);
                          CHECK_OK(result.status());
                          if (*result) {
                            CHECK_EQ((**result).size(), length);
                            consumed.fetch_add((**result).size(),
                                               std::memory_order_relaxed);
                          }
                        }
                      },
                      Scaled(length > 1000 ? 40 : 10000, scale, 10), 2, 1,
                      static_cast<std::int64_t>(length)),
                  .params = {{"message_bytes", absl::StrCat(length)},
                             {"packet_bytes", "16384"}}});
  }
  const auto root =
      std::filesystem::temp_directory_path() /
      absl::StrCat("a11-consumer-bench-", absl::ToUnixNanos(absl::Now()));
  std::filesystem::create_directory(root);
  const std::string body(4 * 1024 * 1024, 'x');
  const auto path = root / "source";
  {
    std::ofstream file(path, std::ios::binary);
    file.write(body.data(), static_cast<std::streamsize>(body.size()));
  }
  recorder.Add(
      {.suite = "consumers",
       .name = "cache_sha1",
       .metrics = Throughput(
           [&](std::int64_t) {
             auto digest = net::FileSha1(path);
             CHECK_OK(digest.status());
             CHECK_EQ(digest->size(), 40);
           },
           Scaled(30, scale, 5), 2, 1, static_cast<std::int64_t>(body.size())),
       .params = {{"cache", "warm-filesystem"}, {"integrity", "sha1"}}});
  auto server = net::Http2Server::Create(
      "127.0.0.1", 0,
      [&](const net::HttpRequest&,
          const std::shared_ptr<net::Http2ResponseWriter>& response) {
        auto status = response->SendResponse(
            200, {{"content-length", absl::StrCat(body.size())}}, body);
        return status.ok() ? ReadyTask() : FailedTask(status);
      });
  CHECK_OK(server.status());
  const char* remote_url = std::getenv("A11_BENCH_DOWNLOAD_URL");
  const auto url =
      remote_url != nullptr
          ? std::string(remote_url)
          : absl::StrCat("http://127.0.0.1:", (*server)->port(), "/data");
  const auto digest = net::FileSha1(path);
  CHECK_OK(digest.status());
  recorder.Add(
      {.suite = "consumers",
       .name = "http_download_verified",
       .metrics = Throughput(
           [&](std::int64_t i) {
             net::DownloadOptions options;
             options.destination = root / absl::StrCat("download-", i);
             options.expected_sha1 = *digest;
             auto result = net::Download(url, options)
                               .Await(absl::Now() + absl::Seconds(20));
             CHECK_OK(result.status());
             std::filesystem::remove(options.destination);
           },
           Scaled(12, scale, 5), 0, 1, static_cast<std::int64_t>(body.size())),
       .params = {
           {"network", remote_url != nullptr ? remote_url : "loopback-http2"},
           {"integrity", "sha1"},
           {"durable", "false"}}});
  CHECK_OK((*server)->Stop());
#if defined(A11_BENCH_FLOW_ACTIONS)
  auto capabilities = sdk::flow::WorkspaceCapabilities({root.string()});
  for (const auto port : {"bytes", "lines"}) {
    recorder.Add(
        {.suite = "consumers",
         .name = "flow_read_file",
         .metrics = Throughput(
             [&](std::int64_t) {
               auto action = actions::Action::Create(
                   sdk::flow::ReadFileSchema(), "bench",
                   sdk::flow::ReadFileHandler(capabilities));
               CHECK_OK(action.status());
               const auto put = [&](const std::string& name,
                                    const nlohmann::json& value) {
                 auto node = (*action)->GetInput(name);
                 CHECK_OK(node.status());
                 data::Chunk chunk;
                 chunk.metadata =
                     data::ChunkMetadata{.mimetype = "application/json"};
                 chunk.data = value.dump();
                 CHECK_OK((*node)
                              ->PutChunk(std::move(chunk), std::nullopt, true)
                              .Await()
                              .status());
               };
               put("path", path.string());
               put("options",
                   {{"omit",
                     {"info", "text",
                      std::string(port) == "bytes" ? "lines" : "bytes"}}});
               CHECK_OK((*action)->Run());
               auto output = (*action)->GetOutput(port);
               CHECK_OK(output.status());
               size_t total = 0;
               while (true) {
                 auto chunk = (*output)->NextChunk(absl::Seconds(20)).Await();
                 CHECK_OK(chunk.status());
                 if (!*chunk) {
                   break;
                 }
                 if (!(**chunk).IsNull()) {
                   total += (**chunk).data.size();
                 }
               }
               consumed.fetch_add(total, std::memory_order_relaxed);
               CHECK_OK((*action)->Wait(absl::Seconds(20)).Await().status());
             },
             Scaled(10, scale, 3), 1, 1,
             static_cast<std::int64_t>(body.size())),
         .params = {{"port", port},
                    {"cache", "warm-filesystem"},
                    {"record_bytes", absl::StrCat(body.size())}}});
  }
#endif
  std::filesystem::remove_all(root);
}
}  // namespace a11::bench
