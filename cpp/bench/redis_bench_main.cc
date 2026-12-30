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
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <hiredis/hiredis.h>
#include <openssl/sha.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/stores/redis_chunk_store.h"
#include "redis/client.h"
#include "redis/command.h"
#include "redis/key.h"
#include "redis/reply.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Stats {
  double mean_us = 0.0;
  double p50_us = 0.0;
  double p95_us = 0.0;
  double p99_us = 0.0;
  double ops_per_sec = 0.0;
};

template <typename Fn>
Stats Measure(int warmup, int iters, Fn&& fn, int ops_per_iter = 1) {
  for (int i = 0; i < warmup; ++i) {
    fn(i);
  }
  std::vector<double> samples;
  samples.reserve(static_cast<size_t>(iters));
  const auto total_start = Clock::now();
  for (int i = 0; i < iters; ++i) {
    const auto t0 = Clock::now();
    fn(i);
    const auto t1 = Clock::now();
    samples.push_back(
        std::chrono::duration<double, std::micro>(t1 - t0).count());
  }
  const double total_sec =
      std::chrono::duration<double>(Clock::now() - total_start).count();
  std::sort(samples.begin(), samples.end());
  double sum = 0.0;
  for (double s : samples) sum += s;
  auto pct = [&](double p) {
    const size_t idx = std::min(
        samples.size() - 1,
        static_cast<size_t>(p * static_cast<double>(samples.size())));
    return samples[idx];
  };
  return Stats{
      .mean_us = sum / static_cast<double>(samples.size()),
      .p50_us = pct(0.50),
      .p95_us = pct(0.95),
      .p99_us = pct(0.99),
      .ops_per_sec = static_cast<double>(iters * ops_per_iter) /
                     std::max(total_sec, 1e-9),
  };
}

void PrintRow(const char* name, int iters, const Stats& s) {
  std::printf("%-48s %6d  mean=%8.2f us  p50=%8.2f us  p95=%8.2f us  "
              "p99=%8.2f us  (%10.0f ops/s)\n",
              name, iters, s.mean_us, s.p50_us, s.p95_us, s.p99_us,
              s.ops_per_sec);
}

void PrintScalingRow(const char* label, size_t concurrency, size_t io_threads,
                     double ops_per_sec, double baseline_ops) {
  const double ratio =
      baseline_ops > 0.0 ? (ops_per_sec / baseline_ops) : 1.0;
  std::printf("%-44s  C=%2zu  io=%2zu  %11.0f ops/s   scaling=%5.2fx\n", label,
              concurrency, io_threads, ops_per_sec, ratio);
}

std::string Sha1Hex(std::string_view src) {
  std::array<unsigned char, SHA_DIGEST_LENGTH> digest{};
  SHA1(reinterpret_cast<const unsigned char*>(src.data()), src.size(),
       digest.data());
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(digest.size() * 2, '\0');
  for (size_t i = 0; i < digest.size(); ++i) {
    out[i * 2] = kHex[digest[i] >> 4U];
    out[i * 2 + 1] = kHex[digest[i] & 0x0fU];
  }
  return out;
}

double MeasureRawHiredisSingleOpScaling(const std::string& host, int port,
                                        const std::string& key,
                                        size_t num_threads,
                                        int ops_per_thread) {
  std::atomic<size_t> ready{0};
  std::atomic<bool> start{false};
  std::atomic<size_t> sink{0};
  std::vector<std::thread> threads;
  threads.reserve(num_threads);

  std::vector<redisContext*> conns(num_threads, nullptr);
  for (size_t t = 0; t < num_threads; ++t) {
    conns[t] = redisConnect(host.c_str(), port);
    if (conns[t] == nullptr || conns[t]->err != 0) {
      std::fprintf(stderr, "raw hiredis connect failed on thread %zu\n", t);
      std::abort();
    }
  }

  for (size_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([&, t]() {
      redisContext* c = conns[t];
      for (int w = 0; w < 200; ++w) {
        freeReplyObject(redisCommand(c, "GET %b", key.data(), key.size()));
      }
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      size_t local = 0;
      for (int i = 0; i < ops_per_thread; ++i) {
        auto* r = static_cast<redisReply*>(
            redisCommand(c, "GET %b", key.data(), key.size()));
        local += r->len;
        freeReplyObject(r);
      }
      sink.fetch_add(local, std::memory_order_relaxed);
    });
  }

  while (ready.load(std::memory_order_acquire) < num_threads) {
    std::this_thread::yield();
  }
  const auto t0 = Clock::now();
  start.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();
  const double sec = std::chrono::duration<double>(Clock::now() - t0).count();
  for (redisContext* c : conns) redisFree(c);
  return (static_cast<double>(num_threads) *
          static_cast<double>(ops_per_thread)) /
         std::max(sec, 1e-9);
}

double MeasureA11SingleOpSequentialScaling(
    const a11::redis::ClientOptions& base_opts,
    const a11::redis::StringKey<std::string>& key, size_t num_threads,
    size_t io_threads, int ops_per_thread) {
  a11::redis::ClientOptions opts = base_opts;
  opts.pool_size = num_threads;
  opts.io_threads = io_threads;
  auto client_or = a11::redis::Client::CreateShared(opts);
  if (!client_or.ok() || !(*client_or)->Ready().Await().ok()) {
    std::fprintf(stderr, "a11::redis::Client connect failed (io=%zu)\n",
                 io_threads);
    std::abort();
  }
  std::shared_ptr<a11::redis::Client> client = *client_or;
  const a11::redis::EncodedCommand get_template = a11::redis::Get(key).encoded;

  std::atomic<size_t> ready{0};
  std::atomic<bool> start{false};
  std::atomic<size_t> sink{0};
  std::vector<std::thread> threads;
  threads.reserve(num_threads);

  for (size_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([&]() {
      for (int w = 0; w < 200; ++w) {
        (void)client->ExecuteEncoded(get_template).Await();
      }
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      size_t local = 0;
      for (int i = 0; i < ops_per_thread; ++i) {
        auto r = client->ExecuteEncoded(get_template).Await();
        if (r.ok()) {
          auto sv = r->AsStringView();
          if (sv.ok()) local += sv->size();
        }
      }
      sink.fetch_add(local, std::memory_order_relaxed);
    });
  }

  while (ready.load(std::memory_order_acquire) < num_threads) {
    std::this_thread::yield();
  }
  const auto t0 = Clock::now();
  start.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();
  const double sec = std::chrono::duration<double>(Clock::now() - t0).count();
  (void)client->Close();
  return (static_cast<double>(num_threads) *
          static_cast<double>(ops_per_thread)) /
         std::max(sec, 1e-9);
}

double MeasureRawHiredisPipelineScaling(const std::string& host, int port,
                                        const std::string& key,
                                        size_t num_threads, int batch_size,
                                        int batches_per_thread) {
  std::atomic<size_t> ready{0};
  std::atomic<bool> start{false};
  std::atomic<size_t> sink{0};
  std::vector<std::thread> threads;
  threads.reserve(num_threads);

  std::vector<redisContext*> conns(num_threads, nullptr);
  for (size_t t = 0; t < num_threads; ++t) {
    conns[t] = redisConnect(host.c_str(), port);
    if (conns[t] == nullptr || conns[t]->err != 0) {
      std::fprintf(stderr, "raw hiredis connect failed on thread %zu\n", t);
      std::abort();
    }
  }

  for (size_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([&, t]() {
      redisContext* c = conns[t];
      // Warmup
      for (int w = 0; w < 20; ++w) {
        for (int j = 0; j < batch_size; ++j) {
          redisAppendCommand(c, "GET %b", key.data(), key.size());
        }
        for (int j = 0; j < batch_size; ++j) {
          void* r = nullptr;
          redisGetReply(c, &r);
          freeReplyObject(r);
        }
      }
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      size_t local = 0;
      for (int b = 0; b < batches_per_thread; ++b) {
        for (int j = 0; j < batch_size; ++j) {
          redisAppendCommand(c, "GET %b", key.data(), key.size());
        }
        for (int j = 0; j < batch_size; ++j) {
          void* r = nullptr;
          redisGetReply(c, &r);
          local += static_cast<redisReply*>(r)->len;
          freeReplyObject(r);
        }
      }
      sink.fetch_add(local, std::memory_order_relaxed);
    });
  }

  while (ready.load(std::memory_order_acquire) < num_threads) {
    std::this_thread::yield();
  }
  const auto t0 = Clock::now();
  start.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();
  const double sec = std::chrono::duration<double>(Clock::now() - t0).count();
  for (redisContext* c : conns) redisFree(c);
  const double total_ops = static_cast<double>(num_threads) *
                           static_cast<double>(batches_per_thread) *
                           static_cast<double>(batch_size);
  return total_ops / std::max(sec, 1e-9);
}

double MeasureA11PipelineScaling(const a11::redis::ClientOptions& base_opts,
                                 const a11::redis::StringKey<std::string>& key,
                                 size_t num_threads, size_t io_threads,
                                 int batch_size, int batches_per_thread) {
  a11::redis::ClientOptions opts = base_opts;
  opts.pool_size = num_threads;
  opts.io_threads = io_threads;
  auto client_or = a11::redis::Client::CreateShared(opts);
  if (!client_or.ok() || !(*client_or)->Ready().Await().ok()) {
    std::fprintf(stderr, "a11::redis::Client connect failed (io=%zu)\n",
                 io_threads);
    std::abort();
  }
  std::shared_ptr<a11::redis::Client> client = *client_or;

  // Pre-build one template EncodedCommand to benchmark client I/O & pipeline
  // execution cleanly without repeating key-string allocation noise.
  const a11::redis::EncodedCommand get_template =
      a11::redis::Get(key).encoded;

  std::atomic<size_t> ready{0};
  std::atomic<bool> start{false};
  std::atomic<size_t> sink{0};
  std::vector<std::thread> threads;
  threads.reserve(num_threads);

  for (size_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([&, t]() {
      (void)t;
      auto run_one_batch = [&]() -> size_t {
        a11::redis::Pipeline pipe;
        for (int j = 0; j < batch_size; ++j) {
          pipe.Add(get_template);
        }
        auto res = client->ExecutePipeline(std::move(pipe)).Await();
        size_t acc = 0;
        if (res.ok()) {
          for (const auto& r : *res) {
            if (r.ok()) {
              auto sv = r->AsStringView();
              if (sv.ok()) acc += sv->size();
            }
          }
        }
        return acc;
      };
      // Warmup
      for (int w = 0; w < 20; ++w) {
        (void)run_one_batch();
      }
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      size_t local = 0;
      for (int b = 0; b < batches_per_thread; ++b) {
        local += run_one_batch();
      }
      sink.fetch_add(local, std::memory_order_relaxed);
    });
  }

  while (ready.load(std::memory_order_acquire) < num_threads) {
    std::this_thread::yield();
  }
  const auto t0 = Clock::now();
  start.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();
  const double sec = std::chrono::duration<double>(Clock::now() - t0).count();
  (void)client->Close();
  const double total_ops = static_cast<double>(num_threads) *
                           static_cast<double>(batches_per_thread) *
                           static_cast<double>(batch_size);
  return total_ops / std::max(sec, 1e-9);
}

double MeasureA11SingleOpFanoutScaling(
    const a11::redis::ClientOptions& base_opts,
    const a11::redis::StringKey<std::string>& key, size_t num_threads,
    size_t io_threads, int inflight_per_thread, int rounds_per_thread) {
  a11::redis::ClientOptions opts = base_opts;
  opts.pool_size = num_threads;
  opts.io_threads = io_threads;
  auto client_or = a11::redis::Client::CreateShared(opts);
  if (!client_or.ok() || !(*client_or)->Ready().Await().ok()) {
    std::fprintf(stderr, "a11::redis::Client connect failed (io=%zu)\n",
                 io_threads);
    std::abort();
  }
  std::shared_ptr<a11::redis::Client> client = *client_or;
  const a11::redis::EncodedCommand get_template = a11::redis::Get(key).encoded;

  std::atomic<size_t> ready{0};
  std::atomic<bool> start{false};
  std::atomic<size_t> sink{0};
  std::vector<std::thread> threads;
  threads.reserve(num_threads);

  for (size_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([&]() {
      std::vector<a11::Future<a11::redis::Reply>> futs;
      futs.reserve(static_cast<size_t>(inflight_per_thread));
      auto run_round = [&]() -> size_t {
        futs.clear();
        for (int j = 0; j < inflight_per_thread; ++j) {
          futs.push_back(client->ExecuteEncoded(get_template));
        }
        size_t acc = 0;
        for (auto& f : futs) {
          auto r = f.Await();
          if (r.ok()) {
            auto sv = r->AsStringView();
            if (sv.ok()) acc += sv->size();
          }
        }
        return acc;
      };
      for (int w = 0; w < 20; ++w) {
        (void)run_round();
      }
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      size_t local = 0;
      for (int r = 0; r < rounds_per_thread; ++r) {
        local += run_round();
      }
      sink.fetch_add(local, std::memory_order_relaxed);
    });
  }

  while (ready.load(std::memory_order_acquire) < num_threads) {
    std::this_thread::yield();
  }
  const auto t0 = Clock::now();
  start.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();
  const double sec = std::chrono::duration<double>(Clock::now() - t0).count();
  (void)client->Close();
  const double total_ops = static_cast<double>(num_threads) *
                           static_cast<double>(rounds_per_thread) *
                           static_cast<double>(inflight_per_thread);
  return total_ops / std::max(sec, 1e-9);
}

double MeasureA11FiberScaling(const a11::redis::ClientOptions& base_opts,
                              const std::string& key, size_t concurrency,
                              size_t io_threads, int fibers_total,
                              int gets_per_fiber, int iters) {
  a11::redis::ClientOptions opts = base_opts;
  opts.pool_size = concurrency;
  opts.io_threads = io_threads;
  auto client_or = a11::redis::Client::CreateShared(opts);
  if (!client_or.ok() || !(*client_or)->Ready().Await().ok()) {
    std::fprintf(stderr, "a11::redis::Client connect failed (io=%zu)\n",
                 io_threads);
    std::abort();
  }
  std::shared_ptr<a11::redis::Client> client = *client_or;
  volatile size_t sink = 0;
  Stats s = Measure(
      10, iters,
      [&](int) {
        std::vector<a11::Future<size_t>> fibers;
        fibers.reserve(static_cast<size_t>(fibers_total));
        for (int f = 0; f < fibers_total; ++f) {
          fibers.push_back(a11::Submit<size_t>([&]() -> absl::StatusOr<size_t> {
            size_t acc = 0;
            for (int k = 0; k < gets_per_fiber; ++k) {
              auto r = client->Command({"GET", key}).Await();
              if (r.ok()) acc += r->AsStringView()->size();
            }
            return acc;
          }));
        }
        for (auto& fut : fibers) {
          auto v = fut.Await();
          if (v.ok()) sink += *v;
        }
      },
      fibers_total * gets_per_fiber);
  (void)client->Close();
  (void)sink;
  return s.ops_per_sec;
}

}  // namespace

int main() {
  using namespace a11::redis;

  const char* url_env = std::getenv("A11_TEST_REDIS_URL");
  const std::string url =
      (url_env != nullptr && url_env[0] != '\0') ? url_env
                                                 : "redis://127.0.0.1:16379/0";
  auto opts_or = ClientOptions::FromUrl(url);
  if (!opts_or.ok()) {
    std::fprintf(stderr, "Invalid Redis URL: %s\n",
                 std::string(opts_or.status().message()).c_str());
    return 1;
  }
  ClientOptions opts = *opts_or;
  opts.client_name = "a11-redis-bench";

  // 1. Raw hiredis synchronous ceiling (loopback TCP baseline)
  std::printf("=== 1. Raw hiredis Ceiling (%s:%d) ===\n", opts.host.c_str(),
              opts.port);
  redisContext* raw = redisConnect(opts.host.c_str(), opts.port);
  if (raw == nullptr || raw->err != 0) {
    std::fprintf(stderr, "Raw hiredis connect failed\n");
    return 1;
  }
  const std::string prefix =
      absl::StrCat("a11:bench:", absl::ToUnixNanos(absl::Now()), ":");
  const std::string k_small = prefix + "small";
  const std::string v_small =
      "hello-redis-benchmark-value-64bytes-padding-0123456789abcdefgh";
  const std::string k_64k = prefix + "blob64k";
  const std::string v_64k(64 * 1024, '\x5a');

  freeReplyObject(redisCommand(raw, "SET %b %b", k_small.data(), k_small.size(),
                               v_small.data(), v_small.size()));
  freeReplyObject(redisCommand(raw, "SET %b %b", k_64k.data(), k_64k.size(),
                               v_64k.data(), v_64k.size()));

  // Ramp CPU frequency before timing so section 1 and section 2 are comparable.
  for (int i = 0; i < 1000; ++i) {
    freeReplyObject(
        redisCommand(raw, "GET %b", k_small.data(), k_small.size()));
  }

  volatile size_t sink = 0;

  PrintRow("raw hiredis: SET 64B", 2000, Measure(200, 2000, [&](int) {
             auto* r = static_cast<redisReply*>(
                 redisCommand(raw, "SET %b %b", k_small.data(), k_small.size(),
                              v_small.data(), v_small.size()));
             sink += r->len;
             freeReplyObject(r);
           }));
  PrintRow("raw hiredis: GET 64B", 2000, Measure(200, 2000, [&](int) {
             auto* r = static_cast<redisReply*>(
                 redisCommand(raw, "GET %b", k_small.data(), k_small.size()));
             sink += r->len;
             freeReplyObject(r);
           }));
  PrintRow("raw hiredis: GET 64KiB binary", 1000, Measure(100, 1000, [&](int) {
             auto* r = static_cast<redisReply*>(
                 redisCommand(raw, "GET %b", k_64k.data(), k_64k.size()));
             sink += r->len;
             freeReplyObject(r);
           }));
  PrintRow("raw hiredis: pipeline 64x GET 64B", 500,
           Measure(
               50, 500,
               [&](int) {
                 for (int j = 0; j < 64; ++j) {
                   redisAppendCommand(raw, "GET %b", k_small.data(),
                                      k_small.size());
                 }
                 for (int j = 0; j < 64; ++j) {
                   void* r = nullptr;
                   redisGetReply(raw, &r);
                   sink += static_cast<redisReply*>(r)->len;
                   freeReplyObject(r);
                 }
               },
               64));

  // 2. a11::redis::Client (single loop, default io_threads=1, pool_size=1)
  std::printf("\n=== 2. a11::redis::Client (io_threads=1, pool_size=1) ===\n");
  auto client_or = Client::CreateShared(opts);
  if (!client_or.ok() || !(*client_or)->Ready().Await().ok()) {
    std::fprintf(stderr, "a11::redis::Client connect failed\n");
    return 1;
  }
  std::shared_ptr<Client> client = *client_or;
  const StringKey<std::string> typed_k_small{Key(k_small)};
  const EncodedCommand get_small_template = Get(typed_k_small).encoded;

  PrintRow("a11::redis: SET 64B", 2000, Measure(200, 2000, [&](int) {
             auto r = client->Command({"SET", k_small, v_small}).Await();
             sink += r.ok() ? 1 : 0;
           }));
  PrintRow("a11::redis: GET 64B", 2000, Measure(200, 2000, [&](int) {
             auto r = client->Command({"GET", k_small}).Await();
             sink += r.ok() ? r->AsStringView()->size() : 0;
           }));
  PrintRow("a11::redis: GET 64KiB binary", 1000, Measure(100, 1000, [&](int) {
             auto r = client->Command({"GET", k_64k}).Await();
             sink += r.ok() ? r->AsStringView()->size() : 0;
           }));
  PrintRow("a11::redis: SET 64KiB binary", 1000, Measure(100, 1000, [&](int) {
             auto r = client->Command({"SET", k_64k, v_64k}).Await();
             sink += r.ok() ? 1 : 0;
           }));
  PrintRow("a11::redis: ExecutePipeline 64x GET 64B", 500,
           Measure(
               50, 500,
               [&](int) {
                 Pipeline pipe;
                 for (int j = 0; j < 64; ++j) {
                   pipe.Add(get_small_template);
                 }
                 auto res = client->ExecutePipeline(std::move(pipe)).Await();
                 if (res.ok()) {
                   for (const auto& r : *res) {
                     if (r.ok()) sink += r->AsStringView()->size();
                   }
                 }
               },
               64));
  PrintRow("a11::redis: fanout 64x GET 64B", 500,
           Measure(
               50, 500,
               [&](int) {
                 std::vector<a11::Future<Reply>> futs;
                 futs.reserve(64);
                 for (int j = 0; j < 64; ++j) {
                   futs.push_back(client->Command({"GET", k_small}));
                 }
                 for (auto& f : futs) {
                   auto r = f.Await();
                   sink += r.ok() ? r->AsStringView()->size() : 0;
                 }
               },
               64));
  PrintRow("a11::redis: mixed 32R+32W fanout", 500,
           Measure(
               50, 500,
               [&](int) {
                 std::vector<a11::Future<Reply>> futs;
                 futs.reserve(64);
                 for (int j = 0; j < 32; ++j) {
                   futs.push_back(client->Command({"GET", k_small}));
                   futs.push_back(client->Command({"SET", k_small, v_small}));
                 }
                 for (auto& f : futs) {
                   auto r = f.Await();
                   sink += r.ok() ? 1 : 0;
                 }
               },
               64));

  // Lua script cache hit
  auto lua_src = std::make_shared<const std::string>(
      "return redis.call('GET', KEYS[1])");
  const std::string lua_sha = Sha1Hex(*lua_src);
  const std::vector<std::string> lua_keys = {k_small};
  (void)client->EvalShaWithFallback(lua_sha, lua_src, lua_keys, {}).Await();
  PrintRow("a11::redis: EvalSha cache hit", 2000, Measure(200, 2000, [&](int) {
             auto r =
                 client->EvalShaWithFallback(lua_sha, lua_src, lua_keys, {})
                     .Await();
             sink += r.ok() ? r->AsStringView()->size() : 0;
           }));

  // Multi-fiber 32 concurrent fibers x 16 GETs
  PrintRow("a11::redis: 32 fibers x 16 GETs", 100,
           Measure(
               10, 100,
               [&](int) {
                 std::vector<a11::Future<size_t>> fibers;
                 fibers.reserve(32);
                 for (int f = 0; f < 32; ++f) {
                   fibers.push_back(
                       a11::Submit<size_t>([&]() -> absl::StatusOr<size_t> {
                         size_t acc = 0;
                         for (int k = 0; k < 16; ++k) {
                           auto r = client->Command({"GET", k_small}).Await();
                           if (r.ok()) acc += r->AsStringView()->size();
                         }
                         return acc;
                       }));
                 }
                 for (auto& fut : fibers) {
                   auto v = fut.Await();
                   if (v.ok()) sink += *v;
                 }
               },
               32 * 16));

  // Pub/Sub notification wakeup roundtrip
  const std::string ch = prefix + "pubsub";
  auto sub_or = client->Subscribe(ch).Await();
  if (sub_or.ok()) {
    auto sub = *sub_or;
    PrintRow("a11::redis: PUBLISH -> Subscribe wakeup", 500,
             Measure(50, 500, [&](int) {
               const uint64_t gen = sub->generation();
               auto w = sub->Wait(gen, absl::Now() + absl::Seconds(2));
               (void)client->Command({"PUBLISH", ch, "1"}).Await();
               auto next_gen = w.Await();
               sink += next_gen.ok() ? *next_gen : 0;
             }));
  }

  // 3. Multi-Concurrency Scaling (1, 2, 4, 8 workers; pool_size=C, io_threads=C)
  std::printf("\n=== 3. Multi-Concurrency Scaling (1, 2, 4, 8) ===\n");
  constexpr std::array<size_t, 4> kConcurrencies = {1, 2, 4, 8};

  std::printf("-- 3A. Concurrent Single-Op GET 64B (RTT-bound, linear scaling check) --\n");
  double raw_single_base = 0.0;
  for (size_t c : kConcurrencies) {
    const double ops = MeasureRawHiredisSingleOpScaling(
        opts.host, opts.port, k_small, c, /*ops_per_thread=*/2000);
    if (c == 1) raw_single_base = ops;
    PrintScalingRow("raw hiredis: GET 64B (C threads)", c, c, ops,
                    raw_single_base);
  }
  double a11_single_base = 0.0;
  for (size_t c : kConcurrencies) {
    const double ops = MeasureA11SingleOpSequentialScaling(
        opts, typed_k_small, c, /*io_threads=*/c, /*ops_per_thread=*/2000);
    if (c == 1) a11_single_base = ops;
    PrintScalingRow("a11::redis: GET 64B (C threads, sharded)", c, c, ops,
                    a11_single_base);
  }
  {
    const double ops_unsharded = MeasureA11SingleOpSequentialScaling(
        opts, typed_k_small, /*num_threads=*/8, /*io_threads=*/1,
        /*ops_per_thread=*/2000);
    PrintScalingRow("a11::redis: GET 64B (8 threads, 1 loop)", 8, 1,
                    ops_unsharded, a11_single_base);
  }

  std::printf("\n-- 3B. Raw hiredis: C threads x 64-GET pipeline (server ceiling) --\n");
  double raw_pipe_base = 0.0;
  for (size_t c : kConcurrencies) {
    const double ops = MeasureRawHiredisPipelineScaling(
        opts.host, opts.port, k_small, c, /*batch_size=*/64,
        /*batches_per_thread=*/400);
    if (c == 1) raw_pipe_base = ops;
    PrintScalingRow("raw hiredis: pipeline 64x GET 64B", c, c, ops,
                    raw_pipe_base);
  }

  std::printf("\n-- 3C. a11::redis: C threads x ExecutePipeline 64x GET 64B "
              "(sharded io_threads=C) --\n");
  double a11_pipe_base = 0.0;
  for (size_t c : kConcurrencies) {
    const double ops = MeasureA11PipelineScaling(
        opts, typed_k_small, c, /*io_threads=*/c, /*batch_size=*/64,
        /*batches_per_thread=*/400);
    if (c == 1) a11_pipe_base = ops;
    PrintScalingRow("a11::redis: ExecutePipeline 64x GET 64B", c, c, ops,
                    a11_pipe_base);
  }
  {
    const double ops_unsharded = MeasureA11PipelineScaling(
        opts, typed_k_small, /*num_threads=*/8, /*io_threads=*/1,
        /*batch_size=*/64, /*batches_per_thread=*/400);
    PrintScalingRow("a11::redis: ExecutePipeline 64x (1 loop)", 8, 1,
                    ops_unsharded, a11_pipe_base);
  }

  std::printf("\n-- 3D. a11::redis: C threads x 32-op ExecuteEncoded fanout "
              "(sharded io_threads=C) --\n");
  double a11_fanout_base = 0.0;
  for (size_t c : kConcurrencies) {
    const double ops = MeasureA11SingleOpFanoutScaling(
        opts, typed_k_small, c, /*io_threads=*/c, /*inflight_per_thread=*/32,
        /*rounds_per_thread=*/300);
    if (c == 1) a11_fanout_base = ops;
    PrintScalingRow("a11::redis: 32x ExecuteEncoded fanout", c, c, ops,
                    a11_fanout_base);
  }
  {
    const double ops_unsharded = MeasureA11SingleOpFanoutScaling(
        opts, typed_k_small, /*num_threads=*/8, /*io_threads=*/1,
        /*inflight_per_thread=*/32, /*rounds_per_thread=*/300);
    PrintScalingRow("a11::redis: 32x ExecuteEncoded (1 loop)", 8, 1,
                    ops_unsharded, a11_fanout_base);
  }

  std::printf("\n-- 3E. a11::redis: (C * 8) concurrent fibers x 32 GETs "
              "(pool_size=C, io_threads=C) --\n");
  double a11_fiber_base = 0.0;
  for (size_t c : kConcurrencies) {
    const double ops = MeasureA11FiberScaling(
        opts, k_small, c, /*io_threads=*/c,
        /*fibers_total=*/static_cast<int>(c * 8),
        /*gets_per_fiber=*/32, /*iters=*/60);
    if (c == 1) a11_fiber_base = ops;
    PrintScalingRow("a11::redis: (C*8) fibers x 32 GETs", c, c, ops,
                    a11_fiber_base);
  }

  // 4. RedisChunkStore Put / Get
  std::printf("\n=== 4. RedisChunkStore ===\n");
  a11::stores::RedisChunkStoreOptions store_opts;
  store_opts.key_prefix = prefix;
  const std::string node_id = "bench_node";
  auto store_or =
      a11::stores::RedisChunkStore::CreateShared(node_id, client, store_opts);
  if (store_or.ok()) {
    auto store = *store_or;
    (void)store->Initialize().Await();
    std::string chunk_payload(1024, 'x');
    uint32_t seq = 0;
    PrintRow("redis_chunk_store: Put 1KiB", 500, Measure(50, 500, [&](int) {
               a11::data::Chunk c;
               c.data = chunk_payload;
               a11::data::NodeFragment frag;
               frag.id = node_id;
               frag.data = std::move(c);
               frag.seq = seq++;
               frag.continued = true;
               auto s = store->Put(std::move(frag)).Await();
               sink += s.ok() ? 1 : 0;
             }));
    PrintRow("redis_chunk_store: Get(seq) 1KiB", 500,
             Measure(50, 500, [&](int i) {
               auto f = store->Get(static_cast<uint32_t>(i % 500)).Await();
               sink += f.ok() ? 1 : 0;
             }));
    auto keys = store->keys().ScriptKeys();
    std::vector<std::string> del_cmd = {"DEL"};
    del_cmd.insert(del_cmd.end(), keys.begin(), keys.end());
    (void)client->Command(std::move(del_cmd)).Await();
  }

  // Cleanup
  (void)client->Command({"DEL", k_small, k_64k}).Await();
  (void)client->Close();
  redisFree(raw);
  (void)sink;
  return 0;
}
