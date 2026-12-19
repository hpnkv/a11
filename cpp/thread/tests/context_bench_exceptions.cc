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

// Raw same-thread continuation transfers, matching Boost.Context's documented
// callcc/resume workload. Each loop performs two switches; setup is untimed.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <boost/context/continuation.hpp>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
constexpr std::int64_t kRoundTrips = 5000000;

boost::context::continuation Respond(boost::context::continuation&& caller) {
  while (caller) {
    caller = caller.resume();
  }
  return std::move(caller);
}
}  // namespace

int main() {
#if defined(_WIN32)
  DWORD_PTR process_mask = 0;
  DWORD_PTR system_mask = 0;
  if (!GetProcessAffinityMask(GetCurrentProcess(), &process_mask,
                              &system_mask) ||
      process_mask == 0) {
    return 1;
  }
  const DWORD_PTR selected = process_mask & (~process_mask + 1);
  if (SetThreadAffinityMask(GetCurrentThread(), selected) == 0) {
    return 1;
  }
  std::printf("thread_affinity_mask=%llu\n",
              static_cast<unsigned long long>(selected));
#endif
  Clock::duration clock_overhead = Clock::duration::max();
  for (int sample = 0; sample < 1000; ++sample) {
    const auto before = Clock::now();
    const auto after = Clock::now();
    clock_overhead = std::min(clock_overhead, after - before);
  }
  for (int trial = 1; trial <= 5; ++trial) {
    auto context = boost::context::callcc(Respond);
    for (int warmup = 0; warmup < 256; ++warmup) {
      context = context.resume();
    }
    const auto started = Clock::now();
    for (std::int64_t round = 0; round < kRoundTrips; ++round) {
      context = context.resume();
    }
    const auto elapsed = Clock::now() - started - clock_overhead;
    const double nanoseconds =
        std::chrono::duration<double, std::nano>(elapsed).count();
    std::printf("trial=%d switches=%lld ns_per_switch=%.3f\n", trial,
                static_cast<long long>(2 * kRoundTrips),
                nanoseconds / static_cast<double>(2 * kRoundTrips));
  }
  return 0;
}
