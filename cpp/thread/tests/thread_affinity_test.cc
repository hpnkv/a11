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

// The worker pool's CPU affinity (A11_POOL_PIN).

#include <atomic>
#include <bit>
#include <cstdlib>
#include <limits>
#include <set>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif

#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "thread/concurrency.h"
#include "thread/thread_pool.h"

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace thread {
namespace {

// A stand-in process mask, so the parsing cases say the same thing on every
// platform.
const std::vector<int>& Allowed() {
  static const std::vector<int> allowed = {0, 1, 2, 3, 6, 7};
  return allowed;
}

std::vector<int> Parse(const char* spec) {
  return internal::ParsePoolAffinitySpec(spec, Allowed());
}

TEST(PoolAffinitySpecTest, OffSpellingsDisablePinning) {
  EXPECT_TRUE(Parse(nullptr).empty());
  EXPECT_TRUE(Parse("").empty());
  EXPECT_TRUE(Parse("0").empty());
  EXPECT_TRUE(Parse("off").empty());
  EXPECT_TRUE(Parse("OFF").empty());
  EXPECT_TRUE(Parse("no").empty());
  EXPECT_TRUE(Parse("false").empty());
  EXPECT_TRUE(Parse(" off ").empty());
}

// A bare 1 means "on", matching A11_POOL_STATS and A11_POOL_ALWAYS_WAKE.
TEST(PoolAffinitySpecTest, OnSpellingsTakeTheWholeAllowedMask) {
  EXPECT_EQ(Parse("1"), Allowed());
  EXPECT_EQ(Parse("on"), Allowed());
  EXPECT_EQ(Parse("ALL"), Allowed());
  EXPECT_EQ(Parse("true"), Allowed());
  EXPECT_EQ(Parse("1-1"), std::vector<int>({1}));
}

TEST(PoolAffinitySpecTest, ListsRangesAndMixturesKeepTheirGivenOrder) {
  EXPECT_EQ(Parse("2,0"), std::vector<int>({2, 0}));
  EXPECT_EQ(Parse("1-3"), std::vector<int>({1, 2, 3}));
  EXPECT_EQ(Parse("6-7,0-1"), std::vector<int>({6, 7, 0, 1}));
  EXPECT_EQ(Parse(" 3 , 1 "), std::vector<int>({3, 1}));
  EXPECT_EQ(Parse("1,,2"), std::vector<int>({1, 2}));
  // Worker index modulo the list is what maps workers to CPUs, so the order is
  // the placement and not a detail.
  EXPECT_EQ(Parse("7,6"), std::vector<int>({7, 6}));
}

TEST(PoolAffinitySpecTest, DropsDuplicatesAndCpusOutsideTheProcessMask) {
  EXPECT_EQ(Parse("1,1,2,1"), std::vector<int>({1, 2}));
  // 4 and 5 are not in Allowed(): a spec written for the host still does
  // something sensible inside a narrower cpuset rather than failing outright.
  EXPECT_EQ(Parse("0-7"), Allowed());
  EXPECT_EQ(Parse("4,5,3"), std::vector<int>({3}));
}

// Every one of these means "the pool runs unpinned", and the caller warns. The
// alternative -- a best guess at what was meant -- would place the pool
// somewhere nobody asked for and report success.
TEST(PoolAffinitySpecTest, RefusesSpecsItCannotHonour) {
  EXPECT_TRUE(Parse("4,5").empty());  // allowed by nothing in the mask
  EXPECT_TRUE(Parse("two").empty());
  EXPECT_TRUE(Parse("1-").empty());
  EXPECT_TRUE(Parse("3-1").empty());  // descending
  EXPECT_TRUE(Parse("-2").empty());   // negative
  EXPECT_TRUE(Parse("1-2-3").empty());
}

TEST(PoolAffinitySpecTest, HugeRangesAreBoundedByTheAllowedCpuSet) {
  const int maximum = std::numeric_limits<int>::max();
  const std::vector<int> allowed{maximum, 2, 0, 2};
  EXPECT_EQ(internal::ParsePoolAffinitySpec("0-2147483647", allowed),
            (std::vector<int>{0, 2, maximum}));
}

TEST(PoolAffinityTest, ProcessMaskIsReadableExactlyWherePinningExists) {
#if defined(__linux__) || defined(_WIN32)
  EXPECT_FALSE(internal::ProcessAllowedCpus().empty());
#else
  // Not a limitation of this code.
  EXPECT_TRUE(internal::ProcessAllowedCpus().empty());
#endif
}

TEST(PoolAffinityTest, ThreadsOutsideThePoolAreNeverReportedAsPinned) {
  EXPECT_EQ(internal::ThisWorkerAffinityCpu(), -1);
}

// The contract, end to end: with A11_POOL_PIN=1 (set in main below), work that
// runs on a pool worker runs on a thread whose affinity mask holds exactly the
// one CPU the pool says it placed it on.
TEST(PoolAffinityTest, PoolWorkersRunOnTheOneCpuTheyWerePinnedTo) {
#if !defined(__linux__) && !defined(_WIN32)
  GTEST_SKIP()
      << "No per-core CPU affinity on this platform; see "
         "PoolAffinityTest.ProcessMaskIsReadableExactlyWherePinningExists.";
#else
  thread::Mutex mu;
  thread::CondVar cv;
  int outstanding = 0;
  std::set<int> cpus_seen;
  int unpinned = 0;
  int mask_disagreed = 0;
  int mask_not_singleton = 0;

  // Enough items, submitted from outside the pool, that some land on a worker
  // that has to be woken and some on one already awake -- the two paths through
  // RunWorker's prologue.
  constexpr int kItems = 64;
  {
    thread::MutexLock lock(&mu);
    outstanding = kItems;
  }
  for (int item = 0; item < kItems; ++item) {
    Post([&] {
      const int reported = internal::ThisWorkerAffinityCpu();
#if defined(_WIN32)
      GROUP_AFFINITY affinity{};
      const bool readable =
          GetThreadGroupAffinity(GetCurrentThread(), &affinity) != FALSE;
      const int width = readable ? std::popcount(affinity.Mask) : 0;
      const bool holds_reported =
          readable && reported >= 0 && reported / 64 == affinity.Group &&
          (affinity.Mask & (static_cast<KAFFINITY>(1) << (reported % 64))) != 0;
#elif defined(__ANDROID__)
      cpu_set_t set;
      CPU_ZERO(&set);
      const bool readable = sched_getaffinity(0, sizeof(set), &set) == 0;
      int width = 0;
      bool holds_reported = false;
      if (readable) {
        width = CPU_COUNT(&set);
        holds_reported = reported >= 0 && CPU_ISSET(reported, &set);
      }
#else
      cpu_set_t set;
      CPU_ZERO(&set);
      const bool readable =
          pthread_getaffinity_np(pthread_self(), sizeof(set), &set) == 0;
      int width = 0;
      bool holds_reported = false;
      if (readable) {
        width = CPU_COUNT(&set);
        holds_reported = reported >= 0 && CPU_ISSET(reported, &set);
      }
#endif

      thread::MutexLock lock(&mu);
      if (reported < 0) {
        ++unpinned;
      } else {
        cpus_seen.insert(reported);
        if (width != 1) {
          ++mask_not_singleton;
        }
        if (!holds_reported) {
          ++mask_disagreed;
        }
      }
      --outstanding;
      cv.SignalAll();
    });
  }

  thread::MutexLock lock(&mu);
  const absl::Time deadline = absl::Now() + absl::Seconds(10);
  while (outstanding > 0) {
    ASSERT_FALSE(cv.WaitWithDeadline(&mu, deadline)) << outstanding << " left";
  }

  EXPECT_EQ(unpinned, 0);
  EXPECT_EQ(mask_not_singleton, 0);
  EXPECT_EQ(mask_disagreed, 0);
  EXPECT_FALSE(cpus_seen.empty());
#endif
}

}  // namespace
}  // namespace thread

int main(int argc, char** argv) {
  // Before anything at all: the pool reads this when it starts, and it starts
  // on
  // first use, which gtest's own setup can reach.
#if defined(_WIN32)
  if (std::getenv("A11_POOL_PIN") == nullptr) {
    (void)::_putenv_s("A11_POOL_PIN", "1");
  }
#else
  ::setenv("A11_POOL_PIN", "1", /*overwrite=*/0);
#endif
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
