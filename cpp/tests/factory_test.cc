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

#include "a11/factory.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <gtest/gtest.h>

#if defined(__has_feature)
#define A11_FACTORY_TEST_HAS_ASAN __has_feature(address_sanitizer)
#define A11_FACTORY_TEST_HAS_TSAN __has_feature(thread_sanitizer)
#else
#define A11_FACTORY_TEST_HAS_ASAN 0
#define A11_FACTORY_TEST_HAS_TSAN 0
#endif

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) && \
    !A11_FACTORY_TEST_HAS_ASAN && !A11_FACTORY_TEST_HAS_TSAN
#define A11_FACTORY_TEST_COUNT_ALLOCS 1

namespace {

constinit thread_local bool g_count_allocations = false;
constinit thread_local size_t g_allocation_count = 0;

void* AllocateRaw(size_t size) {
  if (g_count_allocations) {
    ++g_allocation_count;
  }
  const size_t bytes = size == 0 ? 1 : size;
  void* ptr = std::malloc(bytes);
  if (ptr == nullptr) {
    std::abort();
  }
  return ptr;
}

void* AllocateAlignedRaw(size_t size, std::align_val_t alignment) {
  if (g_count_allocations) {
    ++g_allocation_count;
  }
  const size_t align = static_cast<size_t>(alignment);
  const size_t bytes = size == 0 ? align : size;
  void* ptr = nullptr;
#if defined(_WIN32)
  ptr = _aligned_malloc(bytes, align);
#else
  const size_t effective_align = align < sizeof(void*) ? sizeof(void*) : align;
  if (posix_memalign(&ptr, effective_align, bytes) != 0) {
    ptr = nullptr;
  }
#endif
  if (ptr == nullptr) {
    std::abort();
  }
  return ptr;
}

void FreeAlignedRaw(void* ptr) noexcept {
#if defined(_WIN32)
  _aligned_free(ptr);
#else
  std::free(ptr);
#endif
}

}  // namespace

void* operator new(size_t size) {
  return AllocateRaw(size);
}

void* operator new(size_t size, std::align_val_t alignment) {
  return AllocateAlignedRaw(size, alignment);
}

void operator delete(void* ptr) noexcept {
  std::free(ptr);
}

void operator delete(void* ptr, size_t) noexcept {
  std::free(ptr);
}

void operator delete(void* ptr, std::align_val_t) noexcept {
  FreeAlignedRaw(ptr);
}

void operator delete(void* ptr, size_t, std::align_val_t) noexcept {
  FreeAlignedRaw(ptr);
}

#else
#define A11_FACTORY_TEST_COUNT_ALLOCS 0
#endif

namespace a11 {
namespace {

struct LifecycleCounters {
  int constructed = 0;
  int initialized = 0;
  int destroyed = 0;
};

class PinnedWidget final : public Factory<PinnedWidget> {
  friend class Factory<PinnedWidget>;

 public:
  PinnedWidget(const PinnedWidget&) = delete;
  PinnedWidget& operator=(const PinnedWidget&) = delete;

  ~PinnedWidget() {
    if (counters_ != nullptr) {
      ++counters_->destroyed;
    }
  }

  [[nodiscard]] int value() const { return value_; }

  [[nodiscard]] bool initialized() const { return initialized_; }

  void set_value(int value) { value_ = value; }

 private:
  PinnedWidget(int value, absl::Status init_status, LifecycleCounters* counters)
      : value_(value),
        init_status_(std::move(init_status)),
        counters_(counters) {
    if (counters_ != nullptr) {
      ++counters_->constructed;
    }
  }

  absl::Status Initialize() {
    if (counters_ != nullptr) {
      ++counters_->initialized;
    }
    if (!init_status_.ok()) {
      return init_status_;
    }
    initialized_ = true;
    return absl::OkStatus();
  }

  int value_ = 0;
  absl::Status init_status_;
  LifecycleCounters* counters_ = nullptr;
  bool initialized_ = false;
};

class NoInitWidget final : public Factory<NoInitWidget> {
  friend class Factory<NoInitWidget>;

 public:
  NoInitWidget(const NoInitWidget&) = delete;
  NoInitWidget& operator=(const NoInitWidget&) = delete;

  [[nodiscard]] const std::string& name() const { return name_; }

 private:
  explicit NoInitWidget(std::string name) : name_(std::move(name)) {}

  std::string name_;
};

class SharedSelfWidget final
    : public std::enable_shared_from_this<SharedSelfWidget>,
      public Factory<SharedSelfWidget> {
  friend class Factory<SharedSelfWidget>;

 public:
  SharedSelfWidget(const SharedSelfWidget&) = delete;
  SharedSelfWidget& operator=(const SharedSelfWidget&) = delete;

  [[nodiscard]] std::weak_ptr<SharedSelfWidget> observed_self() const {
    return observed_self_;
  }

 private:
  explicit SharedSelfWidget(absl::Status init_status = absl::OkStatus())
      : init_status_(std::move(init_status)) {}

  absl::Status Initialize() {
    std::shared_ptr<SharedSelfWidget> self = shared_from_this();
    observed_self_ = self;
    return init_status_;
  }

  absl::Status init_status_;
  std::weak_ptr<SharedSelfWidget> observed_self_;
};

class TaggedWidget final : public Factory<TaggedWidget> {
  friend class Factory<TaggedWidget>;

 public:
  enum class Mode {
    kDirect,
    kFallbackInit,
    kTaggedFail,
  };

  TaggedWidget(const TaggedWidget&) = delete;
  TaggedWidget& operator=(const TaggedWidget&) = delete;

  [[nodiscard]] const std::string& label() const { return label_; }

  [[nodiscard]] const std::string& init_path() const { return init_path_; }

 private:
  TaggedWidget(InitTag<Mode::kDirect>, std::string label)
      : label_(std::move(label)) {}

  TaggedWidget(InitTag<Mode::kFallbackInit>, std::string label)
      : label_(std::move(label)) {}

  TaggedWidget(InitTag<Mode::kTaggedFail>, std::string label)
      : label_(std::move(label)) {}

  absl::Status Initialize() {
    init_path_ = "default";
    return absl::OkStatus();
  }

  absl::Status Initialize(InitTag<Mode::kDirect>) {
    init_path_ = "direct";
    return absl::OkStatus();
  }

  absl::Status Initialize(InitTag<Mode::kTaggedFail>) {
    init_path_ = "tagged_fail";
    return absl::PermissionDeniedError("tagged init rejected");
  }

  std::string label_;
  std::string init_path_;
};

absl::StatusOr<int> SumTwoInlineWidgets(absl::Status first_status,
                                        absl::Status second_status,
                                        LifecycleCounters* counters) {
  A11_CREATE_OR_RETURN(auto first,
                       PinnedWidget::Create(10, first_status, counters));
  A11_CREATE_OR_RETURN(auto second,
                       PinnedWidget::Create(32, second_status, counters));
  first->set_value(first->value() + 1);
  return (*first).value() + second->value();
}

absl::Status CheckInlineStatusOnly(absl::Status init_status,
                                   LifecycleCounters* counters) {
  A11_CREATE_OR_RETURN(auto widget,
                       PinnedWidget::Create(7, init_status, counters));
  if (!widget->initialized() || widget->value() != 7) {
    return absl::InternalError("unexpected widget state");
  }
  return absl::OkStatus();
}

TEST(FactoryTest, InlineCreateConstructsInitializesAndDestroys) {
  LifecycleCounters counters;
  {
    auto result = PinnedWidget::Create(42, absl::OkStatus(), &counters);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(counters.constructed, 1);
    EXPECT_EQ(counters.initialized, 1);
    EXPECT_EQ(counters.destroyed, 0);
    EXPECT_TRUE(result->initialized());
    EXPECT_EQ((*result).value(), 42);
    result->set_value(99);
    EXPECT_EQ(result->value(), 99);
  }
  EXPECT_EQ(counters.destroyed, 1);
}

TEST(FactoryTest, InlineCreateDestroysImmediatelyOnInitFailure) {
  LifecycleCounters counters;
  {
    auto result = PinnedWidget::Create(
        42, absl::InvalidArgumentError("bad config"), &counters);
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(counters.constructed, 1);
    EXPECT_EQ(counters.initialized, 1);
    // Slot must already be reset before CreationResult leaves scope.
    EXPECT_EQ(counters.destroyed, 1);
  }
  EXPECT_EQ(counters.destroyed, 1);
}

TEST(FactoryTest, WorksWithoutInitializeMethod) {
  auto inline_widget = NoInitWidget::Create("inline");
  ASSERT_TRUE(inline_widget.ok());
  EXPECT_EQ(inline_widget->name(), "inline");

  auto unique_widget = NoInitWidget::CreateUnique("unique");
  ASSERT_TRUE(unique_widget.ok());
  EXPECT_EQ((*unique_widget)->name(), "unique");

  auto shared_widget = NoInitWidget::CreateShared("shared");
  ASSERT_TRUE(shared_widget.ok());
  EXPECT_EQ((*shared_widget)->name(), "shared");
}

TEST(FactoryTest, CreateUniqueHandlesSuccessAndFailure) {
  LifecycleCounters counters;
  {
    auto ok = PinnedWidget::CreateUnique(11, absl::OkStatus(), &counters);
    ASSERT_TRUE(ok.ok()) << ok.status();
    ASSERT_NE(*ok, nullptr);
    EXPECT_EQ((*ok)->value(), 11);
    EXPECT_EQ(counters.destroyed, 0);
  }
  EXPECT_EQ(counters.destroyed, 1);

  auto failed = PinnedWidget::CreateUnique(
      12, absl::FailedPreconditionError("nope"), &counters);
  EXPECT_FALSE(failed.ok());
  EXPECT_EQ(failed.status().code(), absl::StatusCode::kFailedPrecondition);
  EXPECT_EQ(counters.constructed, 2);
  EXPECT_EQ(counters.initialized, 2);
  EXPECT_EQ(counters.destroyed, 2);
}

TEST(FactoryTest, CreateSharedHasLiveSharedFromThisInsideInitialize) {
  auto created = SharedSelfWidget::CreateShared();
  ASSERT_TRUE(created.ok()) << created.status();
  ASSERT_NE(*created, nullptr);
  std::shared_ptr<SharedSelfWidget> locked = (*created)->observed_self().lock();
  EXPECT_EQ(locked.get(), created->get());

  auto failed =
      SharedSelfWidget::CreateShared(absl::UnavailableError("init failed"));
  EXPECT_FALSE(failed.ok());
  EXPECT_EQ(failed.status().code(), absl::StatusCode::kUnavailable);

  static_assert(!std::is_constructible_v<PinnedWidget, int, absl::Status,
                                         LifecycleCounters*>);
  static_assert(!std::is_default_constructible_v<SharedSelfWidget>);
  constexpr auto can_create_inline = []<class T>() {
    return requires {
      T::Create();
    };
  };
  constexpr auto can_create_unique = []<class T>() {
    return requires {
      T::CreateUnique();
    };
  };
  constexpr auto can_create_shared = []<class T>() {
    return requires {
      T::CreateShared();
    };
  };
  static_assert(!can_create_inline.template operator()<SharedSelfWidget>());
  static_assert(!can_create_unique.template operator()<SharedSelfWidget>());
  static_assert(can_create_shared.template operator()<SharedSelfWidget>());
}

TEST(FactoryTest, InitTagDispatchesTaggedAndFallbackInitializers) {
  auto direct = TaggedWidget::Create<TaggedWidget::Mode::kDirect>("alpha");
  ASSERT_TRUE(direct.ok()) << direct.status();
  EXPECT_EQ(direct->label(), "alpha");
  EXPECT_EQ(direct->init_path(), "direct");

  auto fallback =
      TaggedWidget::CreateUnique<TaggedWidget::Mode::kFallbackInit>("beta");
  ASSERT_TRUE(fallback.ok()) << fallback.status();
  EXPECT_EQ((*fallback)->label(), "beta");
  EXPECT_EQ((*fallback)->init_path(), "default");

  auto failed =
      TaggedWidget::CreateShared<TaggedWidget::Mode::kTaggedFail>("gamma");
  EXPECT_FALSE(failed.ok());
  EXPECT_EQ(failed.status().code(), absl::StatusCode::kPermissionDenied);
}

class alignas(64) OverAlignedSharedWidget final
    : public std::enable_shared_from_this<OverAlignedSharedWidget>,
      public Factory<OverAlignedSharedWidget> {
  friend class Factory<OverAlignedSharedWidget>;

 public:
  OverAlignedSharedWidget(const OverAlignedSharedWidget&) = delete;
  OverAlignedSharedWidget& operator=(const OverAlignedSharedWidget&) = delete;

  [[nodiscard]] int value() const { return value_; }

  [[nodiscard]] std::weak_ptr<OverAlignedSharedWidget> observed_self() const {
    return observed_self_;
  }

 private:
  explicit OverAlignedSharedWidget(int value) : value_(value) {}

  absl::Status Initialize() {
    observed_self_ = shared_from_this();
    return absl::OkStatus();
  }

  int value_ = 0;
  std::weak_ptr<OverAlignedSharedWidget> observed_self_;
};

TEST(FactoryTest, CreateSharedPerformsSingleAllocation) {
#if A11_FACTORY_TEST_COUNT_ALLOCS
  g_allocation_count = 0;
  g_count_allocations = true;
#endif
  auto created = SharedSelfWidget::CreateShared();
#if A11_FACTORY_TEST_COUNT_ALLOCS
  g_count_allocations = false;
  const size_t shared_self_allocs = g_allocation_count;
#endif
  ASSERT_TRUE(created.ok()) << created.status();
  ASSERT_NE(*created, nullptr);
  EXPECT_EQ((*created)->observed_self().lock().get(), created->get());
#if A11_FACTORY_TEST_COUNT_ALLOCS
  EXPECT_EQ(shared_self_allocs, 1u);
#endif

  LifecycleCounters counters;
#if A11_FACTORY_TEST_COUNT_ALLOCS
  g_allocation_count = 0;
  g_count_allocations = true;
#endif
  auto pinned = PinnedWidget::CreateShared(7, absl::OkStatus(), &counters);
#if A11_FACTORY_TEST_COUNT_ALLOCS
  g_count_allocations = false;
  const size_t pinned_allocs = g_allocation_count;
#endif
  ASSERT_TRUE(pinned.ok()) << pinned.status();
  EXPECT_EQ((*pinned)->value(), 7);
  EXPECT_TRUE((*pinned)->initialized());
  EXPECT_EQ(counters.constructed, 1);
  EXPECT_EQ(counters.initialized, 1);
  EXPECT_EQ(counters.destroyed, 0);
#if A11_FACTORY_TEST_COUNT_ALLOCS
  EXPECT_EQ(pinned_allocs, 1u);
#endif
  pinned->reset();
  EXPECT_EQ(counters.destroyed, 1);

#if A11_FACTORY_TEST_COUNT_ALLOCS
  g_allocation_count = 0;
  g_count_allocations = true;
#endif
  auto aligned = OverAlignedSharedWidget::CreateShared(123);
#if A11_FACTORY_TEST_COUNT_ALLOCS
  g_count_allocations = false;
  const size_t aligned_allocs = g_allocation_count;
#endif
  ASSERT_TRUE(aligned.ok()) << aligned.status();
  EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned->get()) % 64u, 0u);
  EXPECT_EQ((*aligned)->value(), 123);
  EXPECT_EQ((*aligned)->observed_self().lock().get(), aligned->get());
#if A11_FACTORY_TEST_COUNT_ALLOCS
  EXPECT_EQ(aligned_allocs, 1u);
#endif
}

TEST(FactoryTest, CreateOrReturnMacroPropagatesErrorsAndKeepsScope) {
  LifecycleCounters counters;
  auto sum = SumTwoInlineWidgets(absl::OkStatus(), absl::OkStatus(), &counters);
  ASSERT_TRUE(sum.ok()) << sum.status();
  EXPECT_EQ(*sum, 43);
  EXPECT_EQ(counters.constructed, 2);
  EXPECT_EQ(counters.destroyed, 2);

  LifecycleCounters first_fail;
  auto err1 = SumTwoInlineWidgets(absl::InvalidArgumentError("first"),
                                  absl::OkStatus(), &first_fail);
  EXPECT_EQ(err1.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(first_fail.constructed, 1);
  EXPECT_EQ(first_fail.destroyed, 1);

  LifecycleCounters second_fail;
  auto err2 = SumTwoInlineWidgets(
      absl::OkStatus(), absl::ResourceExhaustedError("second"), &second_fail);
  EXPECT_EQ(err2.status().code(), absl::StatusCode::kResourceExhausted);
  EXPECT_EQ(second_fail.constructed, 2);
  EXPECT_EQ(second_fail.destroyed, 2);

  LifecycleCounters status_counters;
  EXPECT_TRUE(CheckInlineStatusOnly(absl::OkStatus(), &status_counters).ok());
  EXPECT_EQ(status_counters.destroyed, 1);
  EXPECT_EQ(CheckInlineStatusOnly(absl::DataLossError("bad"), &status_counters)
                .code(),
            absl::StatusCode::kDataLoss);
  EXPECT_EQ(status_counters.destroyed, 2);
}

}  // namespace
}  // namespace a11
