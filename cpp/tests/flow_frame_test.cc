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

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "a11/flow/internal/frame.h"

namespace a11::flow::internal {
namespace {

TEST(FlowFrameTest, AlignmentAndIndependentStableBlocks) {
  struct alignas(128) Wide {
    int value = 17;
  };

  FrameLayout layout;
  auto bytes = layout.Add<char>(3);
  auto wide = layout.Add<Wide>(2);
  auto unused = layout.Add<std::optional<int>>(1);
  ASSERT_TRUE(bytes.ok());
  ASSERT_TRUE(wide.ok());
  ASSERT_TRUE(unused.ok());
  auto budget = std::make_shared<FrameBudget>(FrameOptions{});
  layout.Seal();
  FramePool pool(budget);
  auto first = pool.Acquire(layout);
  ASSERT_TRUE(first.ok());
  (*first)->Initialize();
  auto* address = (*first)->Get(*wide).data();
  EXPECT_EQ(reinterpret_cast<uintptr_t>(address) % alignof(Wide), 0);
  EXPECT_EQ(address[1].value, 17);
  EXPECT_FALSE((*first)->Get(*unused)[0].has_value());
  auto second = pool.Acquire(layout);
  ASSERT_TRUE(second.ok());
  (*second)->Initialize();
  EXPECT_NE(address, (*second)->Get(*wide).data());
  EXPECT_EQ(address, (*first)->Get(*wide).data());
  (*first)->Reset();
  pool.Return(*std::move(first));
  (*second)->Reset();
  pool.Return(*std::move(second));
}

TEST(FlowFrameTest, CheckedLayoutOverflowLeavesExistingSlotsValid) {
  FrameLayout layout;
  auto value = layout.Add<size_t>(1);
  ASSERT_TRUE(value.ok());
  const auto bytes = layout.bytes();
  EXPECT_EQ(
      layout.Add<size_t>(std::numeric_limits<size_t>::max()).status().code(),
      absl::StatusCode::kResourceExhausted);
  EXPECT_EQ(layout.bytes(), bytes);
  EXPECT_TRUE(layout.Add<char>(1).ok());
}

TEST(FlowFrameTest, PartialConstructionReleasesDataAndReusesCleanStorage) {
  struct Tracked {
    explicit Tracked(std::shared_ptr<int> payload, int* destroyed)
        : payload(std::move(payload)), destroyed(destroyed) {}

    ~Tracked() { ++*destroyed; }

    std::shared_ptr<int> payload;
    int* destroyed;
  };

  FrameLayout layout;
  auto slots = layout.Add<std::optional<Tracked>>(4);
  ASSERT_TRUE(slots.ok());
  auto stats = std::make_shared<FrameStats>();
  auto budget = std::make_shared<FrameBudget>(FrameOptions{.stats = stats});
  {
    layout.Seal();
    FramePool pool(budget);
    int destroyed = 0;
    auto payload = std::make_shared<int>(42);
    std::weak_ptr<int> weak = payload;
    auto acquired = pool.Acquire(layout);
    ASSERT_TRUE(acquired.ok());
    auto block = *std::move(acquired);
    auto* identity = block.get();
    block->Initialize();
    block->Get(*slots)[2].emplace(std::move(payload), &destroyed);
    auto escaped = block->Get(*slots)[2]->payload;
    block->Reset();
    EXPECT_EQ(destroyed, 1);
    EXPECT_EQ(*escaped, 42);
    escaped.reset();
    EXPECT_TRUE(weak.expired());
    pool.Return(std::move(block));
    EXPECT_EQ(stats->live_bytes, 0);
    EXPECT_GT(stats->cached_bytes, 0);
    acquired = pool.Acquire(layout);
    ASSERT_TRUE(acquired.ok());
    EXPECT_EQ(acquired->get(), identity);
    (*acquired)->Initialize();
    for (const auto& slot : (*acquired)->Get(*slots)) {
      EXPECT_FALSE(slot.has_value());
    }
    (*acquired)->Reset();
    pool.Return(*std::move(acquired));
    EXPECT_EQ(destroyed, 1);
    EXPECT_EQ(stats->allocations, 1);
    EXPECT_EQ(stats->reuses, 1);
  }
  EXPECT_EQ(stats->reserved_bytes, 0);
  EXPECT_EQ(stats->cached_bytes, 0);
}

TEST(FlowFrameTest, RetentionCapAndDisabledCaching) {
  for (const size_t cap : {size_t{0}, size_t{256}}) {
    FrameLayout layout;
    ASSERT_TRUE(layout.Add<char>(128).ok());
    auto stats = std::make_shared<FrameStats>();
    auto budget = std::make_shared<FrameBudget>(
        FrameOptions{.cache_limit_bytes = cap, .stats = stats});
    layout.Seal();
    FramePool pool(budget);
    auto one = pool.Acquire(layout);
    auto two = pool.Acquire(layout);
    ASSERT_TRUE(one.ok());
    ASSERT_TRUE(two.ok());
    pool.Return(*std::move(one));
    pool.Return(*std::move(two));
    EXPECT_LE(stats->cached_bytes, cap);
    EXPECT_EQ(stats->active_frames, 0);
    EXPECT_EQ(stats->reserved_bytes, stats->cached_bytes);
    if (cap == 0) {
      EXPECT_EQ(stats->reserved_bytes, 0);
    }
  }
}

TEST(FlowFrameTest, BudgetChargesCachedCapacityAndEvictsIncompatibleBlocks) {
  FrameLayout small;
  FrameLayout large;
  ASSERT_TRUE(small.Add<char>(128).ok());
  ASSERT_TRUE(large.Add<char>(512).ok());
  auto stats = std::make_shared<FrameStats>();
  auto budget = std::make_shared<FrameBudget>(FrameOptions{
      .max_reserved_bytes = 512 + sizeof(FrameBlock), .stats = stats});
  small.Seal();
  large.Seal();
  FramePool pool(budget);
  auto one = pool.Acquire(small);
  ASSERT_TRUE(one.ok());
  EXPECT_EQ(pool.Acquire(large).status().code(),
            absl::StatusCode::kResourceExhausted);
  pool.Return(*std::move(one));
  auto bigger = pool.Acquire(large);
  ASSERT_TRUE(bigger.ok());
  EXPECT_EQ(stats->cached_bytes, 0);
  EXPECT_EQ(stats->reserved_bytes, 512 + sizeof(FrameBlock));
  pool.Return(*std::move(bigger));
}

TEST(FlowFrameTest, FallibleBlockFailureReleasesBudget) {
  FrameLayout layout;
  ASSERT_TRUE(layout.Add<int>(1).ok());
  auto stats = std::make_shared<FrameStats>();
  auto budget = std::make_shared<FrameBudget>(FrameOptions{.stats = stats});
  layout.Seal();
  FramePool pool(budget,
                 [](size_t, std::align_val_t, const std::nothrow_t&) -> void* {
                   return nullptr;
                 });
  EXPECT_EQ(pool.Acquire(layout).status().code(),
            absl::StatusCode::kResourceExhausted);
  EXPECT_EQ(stats->reserved_bytes, 0);
  EXPECT_EQ(stats->allocations, 0);
}

TEST(FlowFrameTest, LazyObjectsDestroyExactlyOnceAndUnregisterBeforeReuse) {
  FrameLayout layout;
  FrameObjectLayout<std::shared_ptr<int>> objects;
  objects.Add(400);
  objects.Add(3);
  ASSERT_TRUE(objects.Finalize(layout).ok());
  auto budget = std::make_shared<FrameBudget>(FrameOptions{});
  layout.Seal();
  FramePool pool(budget);
  auto block = pool.Acquire(layout);
  ASSERT_TRUE(block.ok());
  (*block)->Initialize();
  FrameObjects<std::shared_ptr<int>> view;
  view.Bind(**block, objects);
  EXPECT_EQ(view.begin(), view.end());
  auto value = std::make_shared<int>(7);
  std::weak_ptr<int> weak = value;
  view.Construct(400, std::move(value));
  EXPECT_EQ(view.size(), 1);
  EXPECT_EQ(**view.find(400)->second, 7);
  EXPECT_EQ(view.find(3), view.end());
  view.clear();
  EXPECT_TRUE(weak.expired());
  (*block)->Reset();
  pool.Return(*std::move(block));
}

TEST(FlowFrameTest, ObjectKeysLiveInTheSharedLayout) {
  FrameLayout layout;
  FrameObjectLayout<int> objects;
  objects.Add(42);
  objects.Add(7);
  objects.Add(42);
  ASSERT_TRUE(objects.Finalize(layout).ok());
  EXPECT_EQ(objects.keys, (std::vector<size_t>{42, 7}));
  EXPECT_EQ(layout.bytes(), 2 * sizeof(std::optional<int>));

  auto budget = std::make_shared<FrameBudget>(FrameOptions{});
  layout.Seal();
  FramePool pool(budget);
  auto block = pool.Acquire(layout);
  ASSERT_TRUE(block.ok());
  (*block)->Initialize();
  FrameObjects<int> view;
  view.Bind(**block, objects);
  view.Construct(7, 70);
  view.Construct(42, 420);
  std::vector<std::pair<size_t, int>> found;
  for (auto& [key, value] : view) {
    found.emplace_back(key, *value);
  }
  EXPECT_EQ(found, (std::vector<std::pair<size_t, int>>{{42, 420}, {7, 70}}));
  view.clear();
  (*block)->Reset();
  pool.Return(*std::move(block));
}

TEST(FlowFrameTest, SingleCoAllocatedBlockHandlesOverAlignedLayouts) {
  struct alignas(256) OverAligned {
    int value = 99;
  };

  FrameLayout layout;
  auto slots = layout.Add<OverAligned>(2);
  ASSERT_TRUE(slots.ok());
  layout.Seal();

  static size_t calls = 0;
  static size_t last_size = 0;
  static size_t last_align = 0;
  calls = 0;
  last_size = 0;
  last_align = 0;
  const FramePool::Allocate track_allocate =
      [](size_t size, std::align_val_t align,
         const std::nothrow_t& tag) -> void* absl_nullable {
    ++calls;
    last_size = size;
    last_align = static_cast<size_t>(align);
    return ::operator new(size, align, tag);
  };

  auto stats = std::make_shared<FrameStats>();
  auto budget = std::make_shared<FrameBudget>(
      FrameOptions{.cache_limit_bytes = 0, .stats = stats});
  {
    FramePool pool(budget, track_allocate);
    auto block = pool.Acquire(layout);
    ASSERT_TRUE(block.ok());
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(last_align, alignof(OverAligned));
    EXPECT_EQ((*block)->capacity(), last_size);
    EXPECT_EQ(stats->reserved_bytes, last_size);
    EXPECT_EQ(stats->live_bytes, last_size);
    (*block)->Initialize();
    auto* data = (*block)->Get(*slots).data();
    EXPECT_EQ(reinterpret_cast<uintptr_t>(data) % alignof(OverAligned), 0);
    EXPECT_EQ(data[0].value, 99);
    EXPECT_EQ(data[1].value, 99);
    // Co-allocated payload sits inside the single allocation starting at block.
    const auto base = reinterpret_cast<uintptr_t>(block->get());
    const auto payload = reinterpret_cast<uintptr_t>(data);
    EXPECT_GE(payload, base + sizeof(FrameBlock));
    EXPECT_LT(payload, base + (*block)->capacity());
    (*block)->Reset();
    pool.Return(*std::move(block));
  }
  EXPECT_EQ(stats->reserved_bytes, 0);
  EXPECT_EQ(stats->live_bytes, 0);
  EXPECT_EQ(stats->cached_bytes, 0);
}

}  // namespace
}  // namespace a11::flow::internal
