// Copyright 2026 The A11 Authors
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <memory>
#include <semaphore>
#include <thread>
#include <utility>

#include <absl/base/nullability.h>
#include <boost/context/fiber.hpp>
#include <boost/context/fixedsize_stack.hpp>
#include <gtest/gtest.h>
#include <windows.h>

#if !defined(BOOST_CONTEXT_A11_WINDOWS_STACK_LIFECYCLE)
#error "The pinned Windows Boost.Context stack-lifecycle patch is required"
#endif

namespace thread {
namespace {

struct Lifecycle {
  int entered = 0;
  int left = 0;
  bool entered_on_stack = false;
  bool left_on_stack = false;
  bool body_destroyed = false;
  bool left_after_body = false;
};

class ProbeAllocator {
 public:
  explicit ProbeAllocator(Lifecycle* absl_nonnull lifecycle)
      : lifecycle_(lifecycle), backing_(512 * 1024) {}

  boost::context::stack_context allocate() { return backing_.allocate(); }

  void deallocate(boost::context::stack_context& context) {
    backing_.deallocate(context);
  }

  void A11WindowsEnterStack(
      const boost::context::stack_context& context) noexcept {
    ++lifecycle_->entered;
    lifecycle_->entered_on_stack = IsOnStack(context);
  }

  void A11WindowsLeaveStack(
      const boost::context::stack_context& context) noexcept {
    ++lifecycle_->left;
    lifecycle_->left_on_stack = IsOnStack(context);
    lifecycle_->left_after_body = lifecycle_->body_destroyed;
  }

 private:
  static bool IsOnStack(const boost::context::stack_context& context) {
    const std::byte marker{};
    const auto address = reinterpret_cast<std::uintptr_t>(&marker);
    const auto top = reinterpret_cast<std::uintptr_t>(context.sp);
    return address >= top - context.size && address < top;
  }

  Lifecycle* absl_nonnull lifecycle_;
  boost::context::fixedsize_stack backing_;
};

TEST(WindowsContextLifecycleTest, UnstartedContextStillLeavesItsStack) {
  Lifecycle lifecycle;
  bool ran = false;
  {
    boost::context::fiber child(std::allocator_arg, ProbeAllocator(&lifecycle),
                                [&](boost::context::fiber&& parent) {
                                  ran = true;
                                  return std::move(parent);
                                });
    EXPECT_EQ(lifecycle.entered, 1);
    EXPECT_TRUE(lifecycle.entered_on_stack);
    EXPECT_EQ(lifecycle.left, 0);
  }
  EXPECT_FALSE(ran);
  EXPECT_EQ(lifecycle.left, 1);
  EXPECT_TRUE(lifecycle.left_on_stack);
}

TEST(WindowsContextLifecycleTest, ForcedUnwindLeavesAfterBodyDestruction) {
  Lifecycle lifecycle;

  struct Guard {
    Lifecycle* absl_nonnull lifecycle;

    ~Guard() { lifecycle->body_destroyed = true; }
  };

  {
    boost::context::fiber child(std::allocator_arg, ProbeAllocator(&lifecycle),
                                [&](boost::context::fiber&& parent) {
                                  Guard guard{&lifecycle};
                                  parent = std::move(parent).resume();
                                  return std::move(parent);
                                });
    child = std::move(child).resume();
    EXPECT_FALSE(lifecycle.body_destroyed);
    EXPECT_EQ(lifecycle.left, 0);
  }
  EXPECT_EQ(lifecycle.entered, 1);
  EXPECT_EQ(lifecycle.left, 1);
  EXPECT_TRUE(lifecycle.body_destroyed);
  EXPECT_TRUE(lifecycle.left_after_body);
  EXPECT_TRUE(lifecycle.left_on_stack);
}

TEST(WindowsContextLifecycleTest, MigrationRestoresEachCallersStackBounds) {
  Lifecycle lifecycle;
  std::binary_semaphore first_ready{0};
  std::binary_semaphore second_ready{0};
  DWORD execution_threads[3]{};
  auto* main_tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
  const void* main_limit = main_tib->StackLimit;
  boost::context::fiber child(std::allocator_arg, ProbeAllocator(&lifecycle),
                              [&](boost::context::fiber&& parent) {
                                execution_threads[0] = GetCurrentThreadId();
                                parent = std::move(parent).resume();
                                execution_threads[1] = GetCurrentThreadId();
                                parent = std::move(parent).resume();
                                execution_threads[2] = GetCurrentThreadId();
                                return std::move(parent);
                              });
  std::thread first([&] {
    auto* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    const void* limit = tib->StackLimit;
    first_ready.acquire();
    child = std::move(child).resume();
    EXPECT_EQ(tib->StackLimit, limit);
    second_ready.release();
  });
  std::thread second([&] {
    auto* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    const void* limit = tib->StackLimit;
    second_ready.acquire();
    child = std::move(child).resume();
    EXPECT_EQ(tib->StackLimit, limit);
  });
  child = std::move(child).resume();
  EXPECT_EQ(main_tib->StackLimit, main_limit);
  first_ready.release();
  first.join();
  second.join();
  EXPECT_FALSE(child);
  EXPECT_EQ(lifecycle.entered, 1);
  EXPECT_EQ(lifecycle.left, 1);
  EXPECT_TRUE(lifecycle.entered_on_stack);
  EXPECT_TRUE(lifecycle.left_on_stack);
  EXPECT_NE(execution_threads[0], execution_threads[1]);
  EXPECT_NE(execution_threads[0], execution_threads[2]);
  EXPECT_NE(execution_threads[1], execution_threads[2]);
}

}  // namespace
}  // namespace thread
