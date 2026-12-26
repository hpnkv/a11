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

#ifndef A11_FACTORY_H_
#define A11_FACTORY_H_

#include <concepts>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

namespace a11 {

namespace factory_detail {

// Construct R directly in its final storage. The out parameter lets the
// macro check the status without parsing the identifier out of a declaration.
template <class R>
class DeclaredResult final {
  static_assert(!std::is_reference_v<R>, "Create() must return by value");

 public:
  template <class Make>
  requires std::same_as<std::invoke_result_t<Make&>, R> explicit DeclaredResult(
      Make&& make, const absl::Status*& status)
      : result_(make()) {
    status = std::addressof(result_.status());
  }

  [[nodiscard]] bool ok() const noexcept { return result_.ok(); }

  [[nodiscard]] const absl::Status& status() const noexcept {
    return result_.status();
  }

  decltype(auto) operator*() & noexcept { return *result_; }

  decltype(auto) operator*() const& noexcept { return *result_; }

  auto operator->() & noexcept { return std::addressof(*result_); }

  auto operator->() const& noexcept { return std::addressof(*result_); }

 private:
  R result_;
};

template <class Make>
DeclaredResult(Make&&, const absl::Status*&)
    -> DeclaredResult<std::invoke_result_t<Make&>>;

}  // namespace factory_detail

template <auto Mode>
using InitTag = std::integral_constant<decltype(Mode), Mode>;

template <class T>
class Factory {
  enum class NoTag { kDefault };

  template <class U>
  class PrivateAllocator {
   public:
    using value_type = U;
    using is_always_equal = std::true_type;

    template <class V>
    struct rebind {
      using other = PrivateAllocator<V>;
    };

    constexpr PrivateAllocator() noexcept = default;

    template <class V>
    constexpr PrivateAllocator(const PrivateAllocator<V>&) noexcept {}

    [[nodiscard]] U* allocate(size_t count) {
      return std::allocator<U>{}.allocate(count);
    }

    void deallocate(U* ptr, size_t count) noexcept {
      std::allocator<U>{}.deallocate(ptr, count);
    }

    template <class V, class... Args>
    void construct(V* ptr, Args&&... args) {
      ::new (static_cast<void*>(ptr)) V(std::forward<Args>(args)...);
    }

    template <class V>
    void destroy(V* ptr) {
      ptr->~V();
    }
  };

  template <class U, class V>
  friend constexpr bool operator==(const PrivateAllocator<U>&,
                                   const PrivateAllocator<V>&) noexcept {
    return true;
  }

  template <auto Mode>
  static constexpr bool tagged = !std::same_as<decltype(Mode), NoTag>;

  template <class U>
  static constexpr bool RequiresSharedOwnership = requires(U * ptr) {
    ptr->weak_from_this();
  };

  // Check private members here, in the context of T's friend.
  template <auto Mode, class... Args>
  static constexpr bool CanCreate = [] {
    if constexpr (tagged<Mode>) {
      return std::is_enum_v<decltype(Mode)> && requires(Args && ... args) {
        T(InitTag<Mode>{}, std::forward<Args>(args)...);
      };
    } else {
      return requires(Args && ... args) {
        T(std::forward<Args>(args)...);
      };
    }
  }();

  template <auto Mode>
  static absl::Status MaybeInitialize(T& obj) {
    if constexpr (tagged<Mode> &&
                  requires { obj.Initialize(InitTag<Mode>{}); }) {
      static_assert(
          std::same_as<decltype(obj.Initialize(InitTag<Mode>{})), absl::Status>,
          "Initialize(InitTag<Mode>) must return absl::Status");
      return obj.Initialize(InitTag<Mode>{});
    } else if constexpr (requires { obj.Initialize(); }) {
      static_assert(std::same_as<decltype(obj.Initialize()), absl::Status>,
                    "Initialize() must return absl::Status");
      return obj.Initialize();
    } else {
      return absl::OkStatus();
    }
  }

 public:
  class CreationResult {
    friend class Factory;

    struct Slot {
      template <class... Args>
      explicit Slot(Args&&... args) : object(std::forward<Args>(args)...) {}

      T object;
    };

    std::optional<Slot> slot_;
    absl::Status status_;

    template <auto Mode, class... Args>
    explicit CreationResult(InitTag<Mode>, Args&&... args) {
      if constexpr (tagged<Mode>) {
        slot_.emplace(InitTag<Mode>{}, std::forward<Args>(args)...);
      } else {
        slot_.emplace(std::forward<Args>(args)...);
      }
      status_ = Factory::MaybeInitialize<Mode>(slot_->object);
      if (!status_.ok()) {
        slot_.reset();
      }
    }

   public:
    [[nodiscard]] bool ok() const noexcept { return status_.ok(); }

    [[nodiscard]] const absl::Status& status() const noexcept {
      return status_;
    }

    T& operator*() & noexcept {
      CHECK_OK(status_);
      return slot_->object;
    }

    const T& operator*() const& noexcept {
      CHECK_OK(status_);
      return slot_->object;
    }

    T* operator->() & noexcept { return std::addressof(**this); }

    const T* operator->() const& noexcept { return std::addressof(**this); }
  };

  // The macro-declared owner holds the direct Create() result in place.
  using InlineResult = factory_detail::DeclaredResult<CreationResult>;

  template <auto Mode = NoTag::kDefault, class... Args>
      requires(!RequiresSharedOwnership<T>) &&
      CanCreate<Mode, Args...> [[nodiscard]] static CreationResult
      Create(Args&&... args) {
    return CreationResult(InitTag<Mode>{}, std::forward<Args>(args)...);
  }

  template <auto Mode = NoTag::kDefault, class... Args>
      requires(!RequiresSharedOwnership<T>) &&
      CanCreate<Mode, Args...> [[nodiscard]] static absl::StatusOr<
          std::unique_ptr<T>> CreateUnique(Args&&... args) {
    std::unique_ptr<T> obj;
    if constexpr (tagged<Mode>) {
      obj.reset(new T(InitTag<Mode>{}, std::forward<Args>(args)...));
    } else {
      obj.reset(new T(std::forward<Args>(args)...));
    }
    auto status = MaybeInitialize<Mode>(*obj);
    if (!status.ok()) {
      return status;
    }
    return obj;
  }

  template <auto Mode = NoTag::kDefault, class... Args>
  requires CanCreate<Mode, Args...> [[nodiscard]] static absl::StatusOr<
      std::shared_ptr<T>>
  CreateShared(Args&&... args) {
    std::shared_ptr<T> obj;
    if constexpr (tagged<Mode>) {
      obj = std::allocate_shared<T>(PrivateAllocator<T>{}, InitTag<Mode>{},
                                    std::forward<Args>(args)...);
    } else {
      obj = std::allocate_shared<T>(PrivateAllocator<T>{},
                                    std::forward<Args>(args)...);
    }
    auto status = MaybeInitialize<Mode>(*obj);
    if (!status.ok()) {
      return status;
    }
    return obj;
  }

 protected:
  Factory() = default;
  ~Factory() = default;
};

}  // namespace a11

// Use in a braced block. This expands to multiple statements so that the
// declared variable remains in the surrounding scope. EXPR must return a
// Factory<T>::Create() result by value. The declaration must name an owner.
#define A11_FACTORY_JOIN_IMPL_(a, b) a##b
#define A11_FACTORY_JOIN_(a, b) A11_FACTORY_JOIN_IMPL_(a, b)
#ifdef __COUNTER__
#define A11_FACTORY_ID_ __COUNTER__
#else
#define A11_FACTORY_ID_ __LINE__
#endif

#define A11_CREATE_OR_RETURN(decl, ...)                               \
  A11_CREATE_OR_RETURN_IMPL_(                                         \
      A11_FACTORY_JOIN_(a11_creation_status_, A11_FACTORY_ID_), decl, \
      __VA_ARGS__)

#define A11_CREATE_OR_RETURN_IMPL_(status_ptr, decl, ...)              \
  const ::absl::Status* status_ptr = nullptr;                          \
  decl{::a11::factory_detail::DeclaredResult(                          \
      [&]() -> decltype(auto) { return (__VA_ARGS__); }, status_ptr)}; \
  if (!status_ptr->ok()) {                                             \
    return *status_ptr;                                                \
  }

#endif  // A11_FACTORY_H_
