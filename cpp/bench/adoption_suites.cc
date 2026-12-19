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

#include "bench/adoption_suites.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/log/check.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif
#include <uv.h>

#include "a11/flow/catalogue.h"
#include "a11/flow/discover.h"
#include "a11/net/http_sse_wire_stream.h"
#include "bench/allocation_counter.h"
#if defined(A11_BENCH_SQLITE)
#include "a11/stores/internal/sqlite_database.h"
#endif
#if defined(A11_BENCH_FLOW_ACTIONS)
#include "a11/process/internal/pipe.h"
#endif

namespace a11::bench {
namespace {
std::atomic<size_t> observed{0};

bool Wanted(std::string_view name) {
  const auto* selected = std::getenv("A11_BENCH_ADOPTION");
  return selected == nullptr || name == selected;
}

absl::Time Deadline() {
  return absl::Now() + absl::Seconds(15);
}

void CatalogueBench(Recorder& out, double scale) {
  for (size_t count : {size_t{8}, size_t{128}, size_t{8192}}) {
    std::vector<flow::catalogue::ActionInfo> actions;
    std::vector<flow::catalogue::TypeInfo> types;
    std::vector<std::string> names, tags;
    for (size_t i = 0; i < count; ++i) {
      names.push_back(absl::StrCat("workspace.action_", i));
      tags.push_back(absl::StrCat("a11.WorkspaceType", i));
      flow::catalogue::ActionInfo action;
      action.name = names.back();
      actions.push_back(std::move(action));
      flow::catalogue::TypeInfo type;
      type.tag = tags.back();
      types.push_back(std::move(type));
    }
    const auto catalogue = flow::catalogue::Catalogue::Of(actions, types);
    names.emplace_back("absent");
    tags.emplace_back("absent");
    out.Add(
        {.suite = "adoption",
         .name = "catalogue_lookup",
         .metrics = Throughput(
             [&](std::int64_t i) {
               const auto at = (static_cast<size_t>(i) * 977) % names.size();
               const auto* action = catalogue.Action(names[at]);
               const auto* type = catalogue.Type(tags[at]);
               CHECK_EQ(action != nullptr, at < count);
               CHECK_EQ(type != nullptr, at < count);
               observed.fetch_add(action == nullptr ? 0 : action->name.size(),
                                  std::memory_order_relaxed);
             },
             Scaled(20000, scale, 1000), 10, 2),
         .params = {{"entries_each", std::to_string(count)}}});
    out.Add({.suite = "adoption",
             .name = "catalogue_build",
             .metrics = Throughput(
                 [&](std::int64_t) {
                   auto built = flow::catalogue::Catalogue::Of(actions, types);
                   observed.fetch_add(built.actions().size(),
                                      std::memory_order_relaxed);
                 },
                 Scaled(count > 1000 ? 20 : 200, scale, 5), 1),
             .params = {{"entries_each", std::to_string(count)}}});
  }
}

void DiscoveryBench(Recorder& out, double scale,
                    const std::filesystem::path& root) {
  for (size_t size : {size_t{1024}, size_t{65536}}) {
    const auto directory = root / absl::StrCat("sources-", size);
    std::filesystem::create_directory(directory);
    constexpr size_t files = 128;
    for (size_t i = 0; i < files; ++i) {
      const auto path = directory / absl::StrCat("module", i, ".py");
      std::string source;
      if (i % 16 == 0) {
        source = absl::StrCat("schema = ActionSchema(name=\"bench.action", i,
                              "\", outputs={})\n");
      }
      source += "#";
      source.append(size - source.size() - 1, 'x');
      source += '\n';
      std::ofstream stream(path, std::ios::binary);
      stream.write(source.data(), static_cast<std::streamsize>(source.size()));
    }
    const std::vector<std::string> roots{directory.string()};
    auto probe = flow::discover::Discover(roots);
    CHECK_EQ(probe.files_read, files);
    CHECK_EQ(probe.found.actions().size(), files / 16);
    out.Add({.suite = "adoption",
             .name = "workspace_discovery",
             .metrics = Throughput(
                 [&](std::int64_t) {
                   auto result = flow::discover::Discover(roots);
                   CHECK_EQ(result.files_read, files);
                   CHECK_EQ(result.found.actions().size(), files / 16);
                   observed.fetch_add(result.files_read,
                                      std::memory_order_relaxed);
                 },
                 Scaled(20, scale, 3), 1, files,
                 static_cast<std::int64_t>(files) *
                     static_cast<std::int64_t>(size)),
             .params = {{"cache", "warm-filesystem"},
                        {"files", std::to_string(files)},
                        {"file_bytes", std::to_string(size)}}});
  }
}

#if defined(A11_BENCH_SQLITE)
void BlobBench(Recorder& out, double scale, const std::filesystem::path& root) {
  auto database = stores::internal::SqliteDatabase::Open(root / "store", {});
  CHECK_OK(database.status());
  for (size_t size : {size_t{0}, size_t{4096}, size_t{4 * 1024 * 1024}}) {
    const std::string bytes(size, 'x');
    auto name = (*database)->WriteBlob(bytes);
    CHECK_OK(name.status());
    auto operation = [&](std::int64_t) {
      auto contents = (*database)->ReadBlob(*name);
      CHECK_OK(contents.status());
      CHECK_EQ(contents->size(), bytes.size());
      if (!contents->empty()) {
        CHECK_EQ(contents->front(), 'x');
        CHECK_EQ(contents->back(), 'x');
      }
      observed.fetch_add(contents->size(), std::memory_order_relaxed);
    };
    auto metrics =
        Throughput(operation, Scaled(size > 4096 ? 25 : 100, scale, 5), 1, 1,
                   static_cast<std::int64_t>(size));
    if (AllocationSamplesAvailable()) {
      BeginAllocationSample();
      for (int i = 0; i < 5; ++i) {
        operation(i);
      }
      const auto sample = EndAllocationSample();
      metrics["allocations_per_op"] = static_cast<double>(sample.calls) / 5;
      metrics["allocated_bytes_per_op"] =
          static_cast<double>(sample.requested_bytes) / 5;
    }
    out.Add({.suite = "adoption",
             .name = "blob_read",
             .metrics = metrics,
             .params = {{"cache", "warm-filesystem"},
                        {"bytes", std::to_string(size)}}});
    out.Add({.suite = "adoption",
             .name = "blob_publish",
             .metrics = Throughput(
                 [&](std::int64_t) {
                   auto created = (*database)->WriteBlob(bytes);
                   CHECK_OK(created.status());
                   (*database)->RemoveBlob(*created);
                 },
                 Scaled(10, scale, 3), 1, 1, static_cast<std::int64_t>(size)),
             .params = {{"durability", "file-and-directory-fsync"},
                        {"bytes", std::to_string(size)}}});
    (*database)->RemoveBlob(*name);
  }
}
#endif

#if defined(A11_BENCH_FLOW_ACTIONS)
void PipeBench(Recorder& out, double scale) {
  for (size_t size : {size_t{64}, size_t{4096}, size_t{65536}}) {
    int descriptors[2];
    CHECK_EQ(uv_pipe(descriptors, UV_NONBLOCK_PIPE, UV_NONBLOCK_PIPE), 0);
    auto reader = process::internal::Pipe::Adopt(descriptors[0], true);
    auto writer = process::internal::Pipe::Adopt(descriptors[1], false);
    CHECK_OK(reader.status());
    CHECK_OK(writer.status());
    const std::string bytes(size, 'x');
    auto operation = [&](std::int64_t) {
      auto sent = (*writer)->Write(bytes);
      size_t received = 0;
      while (received < size) {
        auto read = (*reader)->Read().Await(Deadline());
        CHECK_OK(read.status());
        CHECK(!read->empty());
        CHECK_EQ(read->front(), 'x');
        received += read->size();
      }
      CHECK_EQ(received, size);
      CHECK_OK(sent.Await(Deadline()).status());
    };
    auto metrics = Throughput(operation, Scaled(500, scale, 50), 10, 1,
                              static_cast<std::int64_t>(size));
    if (AllocationSamplesAvailable()) {
      BeginAllocationSample();
      for (int i = 0; i < 10; ++i) {
        operation(i);
      }
      const auto sample = EndAllocationSample();
      metrics["allocations_per_op"] = static_cast<double>(sample.calls) / 10;
      metrics["allocated_bytes_per_op"] =
          static_cast<double>(sample.requested_bytes) / 10;
    }
    out.Add({.suite = "adoption",
             .name = "process_pipe",
             .metrics = metrics,
             .params = {{"bytes", std::to_string(size)}}});
    CHECK_OK((*writer)->Close().Await(Deadline()).status());
    CHECK_OK((*reader)->Close().Await(Deadline()).status());
  }
}
#endif

void SseBench(Recorder& out, double scale) {
  for (size_t size : {size_t{64}, size_t{65536}, size_t{1024 * 1024},
                      size_t{8 * 1024 * 1024}}) {
    Promise<std::shared_ptr<net::HttpSseServerWireStream>> connected;
    auto server = net::HttpSseServer::Create(
        "127.0.0.1", 0,
        [&](const std::shared_ptr<net::HttpSseServerWireStream>& stream) {
          connected.SetValue(stream).IgnoreError();
          return stream->Accept(
              [](const std::optional<data::WireMessage>&) {
                return ReadyTask();
              },
              [] { return ReadyTask(); });
        });
    CHECK_OK(server.status());
    auto client = net::HttpSseClientWireStream::Create(
        absl::StrCat("http://127.0.0.1:", (*server)->port()));
    CHECK_OK(client.status());

    struct Arrival {
      thread::Mutex mu;
      thread::CondVar cv;
      size_t count ABSL_GUARDED_BY(mu) = 0;
    } arrival;

    CHECK_OK((*client)
                 ->Start(
                     [&](std::optional<data::WireMessage> message) {
                       if (message) {
                         CHECK_EQ(message->node_fragments.size(), 1);
                         CHECK_EQ(std::get<data::Chunk>(
                                      message->node_fragments[0].data)
                                      .data.size(),
                                  size);
                         thread::MutexLock lock(&arrival.mu);
                         ++arrival.count;
                         arrival.cv.SignalAll();
                       }
                       return ReadyTask();
                     },
                     [] { return ReadyTask(); })
                 .Await(Deadline())
                 .status());
    auto peer = connected.future().Await(Deadline());
    CHECK_OK(peer.status());
    data::WireMessage payload{
        .node_fragments = {data::NodeFragment{
            .id = "bench",
            .data = data::Chunk{.data = std::string(size, 'x')}}}};
    const size_t batch = size == 64 ? 32 : 1;
    size_t target = 0;
    auto operation = [&](std::int64_t) {
      target += batch;
      for (size_t n = 0; n < batch; ++n) {
        CHECK_OK((*peer)->Send(payload));
      }
      thread::MutexLock lock(&arrival.mu);
      const auto deadline = Deadline();
      while (arrival.count < target) {
        CHECK(!arrival.cv.WaitWithDeadline(&arrival.mu, deadline));
      }
    };
    auto metrics = Throughput(
        operation,
        Scaled(size > 1024 * 1024 ? 3
               : size > 65536     ? 15
                                  : 100,
               scale, size > 1024 * 1024 ? 2 : 5),
        1, static_cast<std::int64_t>(batch),
        static_cast<std::int64_t>(size) * static_cast<std::int64_t>(batch));
    if (AllocationSamplesAvailable()) {
      BeginAllocationSample();
      for (int i = 0; i < 3; ++i) {
        operation(i);
      }
      const auto sample = EndAllocationSample();
      metrics["allocations_per_op"] = static_cast<double>(sample.calls) / 3;
      metrics["allocated_bytes_per_op"] =
          static_cast<double>(sample.requested_bytes) / 3;
    }
    out.Add({.suite = "adoption",
             .name = "sse_receive",
             .metrics = metrics,
             .params = {{"bytes_each", std::to_string(size)},
                        {"batch", std::to_string(batch)},
                        {"network", "loopback-http2"}}});
    (*client)->Abort(absl::CancelledError("Benchmark complete")).IgnoreError();
    (*peer)->Abort(absl::CancelledError("Benchmark complete")).IgnoreError();
    CHECK_OK((*server)->Stop());
  }
}
}  // namespace

void AdoptionSuite(Recorder& recorder, double scale) {
  const auto root = std::filesystem::temp_directory_path() /
                    absl::StrCat("a11-adoption-", uv_os_getpid(), "-",
                                 absl::ToUnixNanos(absl::Now()));
  std::filesystem::create_directory(root);
  absl::Cleanup remove = [&] {
    std::filesystem::remove_all(root);
  };
  if (Wanted("catalogue")) {
    CatalogueBench(recorder, scale);
  }
  if (Wanted("discovery")) {
    DiscoveryBench(recorder, scale, root);
  }
#if defined(A11_BENCH_SQLITE)
  if (Wanted("blob")) {
    BlobBench(recorder, scale, root);
  }
#endif
#if defined(A11_BENCH_FLOW_ACTIONS)
  if (Wanted("pipes")) {
    PipeBench(recorder, scale);
  }
#endif
  if (Wanted("sse")) {
    SseBench(recorder, scale);
  }
}
}  // namespace a11::bench
