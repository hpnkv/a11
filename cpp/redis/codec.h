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

/**
 * @file
 * @brief Open, extensible value codecs (ADL and trait specialization) for
 *        a11::redis without modifying the client.
 */

#ifndef A11_REDIS_CODEC_H_
#define A11_REDIS_CODEC_H_

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>

#include "redis/key.h"
#include "redis/reply.h"

namespace a11::redis {

/** Tag type for ADL decode discovery: `A11RedisDecode(TypeTag<T>{}, reply)`. */
template <typename T>
struct TypeTag {};

/** Explicit binary buffer wrapper (distinguishes binary payloads clearly). */
struct Bytes {
  std::string data;
  friend bool operator==(const Bytes&, const Bytes&) = default;
};

/**
 * Open trait specialization point for third-party / domain types:
 *
 *   template <>
 *   struct a11::redis::Codec<MyType> {
 *     static absl::StatusOr<std::string> Encode(const MyType& value);
 *     static absl::StatusOr<MyType> Decode(const a11::redis::Reply& reply);
 *   };
 *
 * Alternatively, define ADL free functions in `MyType`'s namespace:
 *   absl::StatusOr<std::string> A11RedisEncode(const MyType& value);
 *   absl::StatusOr<MyType> A11RedisDecode(a11::redis::TypeTag<MyType>,
 *                                         const a11::redis::Reply& reply);
 *
 * Security invariant: codecs produce ONE scalar RESP argument (byte string) or
 * an error status. They can never inject command names, keys, options, or Lua.
 */
template <typename T, typename Enable = void>
struct Codec {
  static constexpr bool kIsPrimaryTemplate = true;
};

namespace codec_detail {

template <typename T>
struct IsOptional : std::false_type {};
template <typename U>
struct IsOptional<std::optional<U>> : std::true_type {};

template <typename T>
inline constexpr bool kIsForbiddenScalarType =
    std::same_as<std::remove_cvref_t<T>, Key> ||
    std::same_as<std::remove_cvref_t<T>, Channel> ||
    std::same_as<std::remove_cvref_t<T>, Pattern> ||
    std::same_as<std::remove_cvref_t<T>, HashTag> ||
    std::same_as<std::remove_cvref_t<T>, Namespace>;

template <typename T>
concept HasTraitEncode =
    !requires { Codec<T>::kIsPrimaryTemplate; } &&
    requires(const T& v) {
      { Codec<T>::Encode(v) } -> std::same_as<absl::StatusOr<std::string>>;
    };

template <typename T>
concept HasTraitDecode =
    !requires { Codec<T>::kIsPrimaryTemplate; } &&
    requires(const Reply& r) {
      { Codec<T>::Decode(r) } -> std::same_as<absl::StatusOr<T>>;
    };

namespace adl {
template <typename T>
concept HasAdlEncode = requires(const T& v) {
  { A11RedisEncode(v) } -> std::same_as<absl::StatusOr<std::string>>;
};

template <typename T>
concept HasAdlDecode = requires(const Reply& r) {
  { A11RedisDecode(TypeTag<T>{}, r) } -> std::same_as<absl::StatusOr<T>>;
};

template <typename T>
absl::StatusOr<std::string> InvokeEncode(const T& v) {
  return A11RedisEncode(v);
}

template <typename T>
absl::StatusOr<T> InvokeDecode(const Reply& r) {
  return A11RedisDecode(TypeTag<T>{}, r);
}
}  // namespace adl

template <typename T>
struct IsBuiltinEncodable : std::false_type {};
template <> struct IsBuiltinEncodable<std::string> : std::true_type {};
template <> struct IsBuiltinEncodable<std::string_view> : std::true_type {};
template <> struct IsBuiltinEncodable<const char*> : std::true_type {};
template <> struct IsBuiltinEncodable<Bytes> : std::true_type {};
template <> struct IsBuiltinEncodable<std::vector<std::byte>> : std::true_type {};
template <> struct IsBuiltinEncodable<std::span<const std::byte>> : std::true_type {};
template <> struct IsBuiltinEncodable<bool> : std::true_type {};
template <> struct IsBuiltinEncodable<std::int32_t> : std::true_type {};
template <> struct IsBuiltinEncodable<std::uint32_t> : std::true_type {};
template <> struct IsBuiltinEncodable<std::int64_t> : std::true_type {};
template <> struct IsBuiltinEncodable<std::uint64_t> : std::true_type {};
template <> struct IsBuiltinEncodable<double> : std::true_type {};
template <> struct IsBuiltinEncodable<float> : std::true_type {};

template <typename T>
struct IsBuiltinDecodable : std::false_type {};
template <> struct IsBuiltinDecodable<Reply> : std::true_type {};
template <> struct IsBuiltinDecodable<std::string> : std::true_type {};
template <> struct IsBuiltinDecodable<Bytes> : std::true_type {};
template <> struct IsBuiltinDecodable<std::vector<std::byte>> : std::true_type {};
template <> struct IsBuiltinDecodable<bool> : std::true_type {};
template <> struct IsBuiltinDecodable<std::int32_t> : std::true_type {};
template <> struct IsBuiltinDecodable<std::uint32_t> : std::true_type {};
template <> struct IsBuiltinDecodable<std::int64_t> : std::true_type {};
template <> struct IsBuiltinDecodable<std::uint64_t> : std::true_type {};
template <> struct IsBuiltinDecodable<double> : std::true_type {};
template <> struct IsBuiltinDecodable<float> : std::true_type {};

template <typename T>
consteval bool CheckEncodable() noexcept {
  using D = std::remove_cvref_t<T>;
  if constexpr (kIsForbiddenScalarType<D>) {
    return false;
  } else if constexpr (std::is_array_v<std::remove_reference_t<T>> &&
                       std::same_as<std::remove_cv_t<std::remove_extent_t<
                                        std::remove_reference_t<T>>>,
                                    char>) {
    return true;
  } else if constexpr (IsBuiltinEncodable<D>::value) {
    return true;
  } else {
    constexpr bool has_trait = HasTraitEncode<D>;
    constexpr bool has_adl = adl::HasAdlEncode<D>;
    static_assert(!(has_trait && has_adl),
                  "Ambiguous Redis encoder: type defines both Codec<T>::Encode "
                  "and A11RedisEncode ADL hook.");
    return has_trait || has_adl;
  }
}

template <typename T>
consteval bool CheckDecodable() noexcept {
  using D = std::remove_cvref_t<T>;
  if constexpr (kIsForbiddenScalarType<D>) {
    return false;
  } else if constexpr (IsOptional<D>::value) {
    return CheckDecodable<typename D::value_type>();
  } else if constexpr (IsBuiltinDecodable<D>::value) {
    return true;
  } else {
    constexpr bool has_trait = HasTraitDecode<D>;
    constexpr bool has_adl = adl::HasAdlDecode<D>;
    static_assert(!(has_trait && has_adl),
                  "Ambiguous Redis decoder: type defines both Codec<T>::Decode "
                  "and A11RedisDecode ADL hook.");
    return has_trait || has_adl;
  }
}

}  // namespace codec_detail

template <typename T>
concept Encodable = codec_detail::CheckEncodable<T>();

template <typename T>
concept Decodable = codec_detail::CheckDecodable<T>();

/** Encode one typed scalar value into a binary-safe RESP argument string. */
template <typename T>
requires Encodable<T>
absl::StatusOr<std::string> EncodeValue(const T& value) {
  using D = std::remove_cvref_t<T>;
  if constexpr (std::same_as<D, std::string>) {
    return value;
  } else if constexpr (std::same_as<D, std::string_view>) {
    return std::string(value);
  } else if constexpr (std::same_as<D, const char*> ||
                       (std::is_array_v<T> &&
                        std::same_as<std::remove_cv_t<std::remove_extent_t<T>>,
                                     char>)) {
    if constexpr (std::is_pointer_v<D>) {
      if (value == nullptr) {
        return absl::InvalidArgumentError("Redis string argument is null");
      }
      return std::string(value);
    } else {
      return std::string(value);
    }
  } else if constexpr (std::same_as<D, Bytes>) {
    return value.data;
  } else if constexpr (std::same_as<D, std::vector<std::byte>> ||
                       std::same_as<D, std::span<const std::byte>>) {
    return std::string(reinterpret_cast<const char*>(value.data()),
                       value.size());
  } else if constexpr (std::same_as<D, bool>) {
    return std::string(value ? "1" : "0");
  } else if constexpr (std::same_as<D, std::int32_t> ||
                       std::same_as<D, std::int64_t> ||
                       std::same_as<D, std::uint32_t> ||
                       std::same_as<D, std::uint64_t>) {
    char buf[absl::numbers_internal::kFastToBufferSize];
    char* end = absl::numbers_internal::FastIntToBuffer(value, buf);
    return std::string(buf, static_cast<size_t>(end - buf));
  } else if constexpr (std::same_as<D, double> || std::same_as<D, float>) {
    const double d = static_cast<double>(value);
    if (std::isnan(d) || std::isinf(d)) {
      return absl::InvalidArgumentError(
          "Redis floating-point value must be finite");
    }
    char buf[64];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
    if (ec == std::errc{}) {
      return std::string(buf, static_cast<size_t>(ptr - buf));
    }
    return absl::StrFormat("%.17g", d);
  } else if constexpr (codec_detail::HasTraitEncode<D>) {
    return Codec<D>::Encode(value);
  } else {
    return codec_detail::adl::InvokeEncode(value);
  }
}

/** Decode a Redis Reply into a typed C++ value (distinguishing null/empty/corrupt). */
template <typename T>
requires Decodable<T>
absl::StatusOr<T> DecodeReply(const Reply& reply) {
  using D = std::remove_cvref_t<T>;
  if constexpr (std::same_as<D, Reply>) {
    return reply;
  } else if constexpr (codec_detail::IsOptional<D>::value) {
    if (reply.is_null()) {
      return D{std::nullopt};
    }
    auto inner = DecodeReply<typename D::value_type>(reply);
    if (!inner.ok()) {
      return inner.status();
    }
    return D{std::move(*inner)};
  } else {
    if (reply.is_error()) {
      return reply.ErrorAsStatus();
    }
    if (reply.is_null()) {
      return absl::NotFoundError("Redis reply is null for non-optional type");
    }
    if constexpr (std::same_as<D, std::string>) {
      return reply.AsString();
    } else if constexpr (std::same_as<D, Bytes>) {
      auto sv = reply.AsStringView();
      if (!sv.ok()) return sv.status();
      return Bytes{std::string(*sv)};
    } else if constexpr (std::same_as<D, std::vector<std::byte>>) {
      auto sv = reply.AsStringView();
      if (!sv.ok()) return sv.status();
      std::vector<std::byte> out(sv->size());
      for (size_t i = 0; i < sv->size(); ++i) {
        out[i] = static_cast<std::byte>((*sv)[i]);
      }
      return out;
    } else if constexpr (std::same_as<D, bool>) {
      if (reply.type() == ReplyType::kBoolean) {
        return reply.AsBoolean();
      }
      if (reply.type() == ReplyType::kInteger) {
        const auto v = *reply.AsInteger();
        if (v == 0) return false;
        if (v == 1) return true;
        return absl::OutOfRangeError(
            "Redis integer reply out of boolean range (expected 0 or 1)");
      }
      if (reply.type() == ReplyType::kString) {
        const std::string_view sv = *reply.AsStringView();
        if (sv == "1" || sv == "true" || sv == "OK") return true;
        if (sv == "0" || sv == "false") return false;
        return absl::DataLossError("Invalid Redis boolean string encoding");
      }
      return absl::FailedPreconditionError("Redis reply cannot decode as bool");
    } else if constexpr (std::same_as<D, std::int64_t> ||
                         std::same_as<D, std::int32_t>) {
      std::int64_t parsed = 0;
      if (reply.type() == ReplyType::kInteger) {
        parsed = *reply.AsInteger();
      } else if (reply.type() == ReplyType::kString) {
        const std::string_view sv = *reply.AsStringView();
        if (!absl::SimpleAtoi(sv, &parsed)) {
          return absl::DataLossError("Invalid Redis integer string encoding");
        }
      } else {
        return absl::FailedPreconditionError(
            "Redis reply cannot decode as signed integer");
      }
      if (parsed < static_cast<std::int64_t>(std::numeric_limits<D>::min()) ||
          parsed > static_cast<std::int64_t>(std::numeric_limits<D>::max())) {
        return absl::OutOfRangeError("Redis integer overflows target type");
      }
      return static_cast<D>(parsed);
    } else if constexpr (std::same_as<D, std::uint64_t> ||
                         std::same_as<D, std::uint32_t>) {
      std::uint64_t parsed = 0;
      if (reply.type() == ReplyType::kInteger) {
        const std::int64_t v = *reply.AsInteger();
        if (v < 0) {
          return absl::OutOfRangeError(
              "Negative Redis integer cannot decode as unsigned type");
        }
        parsed = static_cast<std::uint64_t>(v);
      } else if (reply.type() == ReplyType::kString) {
        const std::string_view sv = *reply.AsStringView();
        if (!absl::SimpleAtoi(sv, &parsed)) {
          return absl::DataLossError(
              "Invalid Redis unsigned integer string encoding");
        }
      } else {
        return absl::FailedPreconditionError(
            "Redis reply cannot decode as unsigned integer");
      }
      if (parsed > static_cast<std::uint64_t>(std::numeric_limits<D>::max())) {
        return absl::OutOfRangeError(
            "Redis unsigned integer overflows target type");
      }
      return static_cast<D>(parsed);
    } else if constexpr (std::same_as<D, double> || std::same_as<D, float>) {
      double parsed = 0.0;
      if (reply.type() == ReplyType::kDouble) {
        parsed = *reply.AsDouble();
      } else if (reply.type() == ReplyType::kInteger) {
        parsed = static_cast<double>(*reply.AsInteger());
      } else if (reply.type() == ReplyType::kString) {
        const std::string_view sv = *reply.AsStringView();
        if (!absl::SimpleAtod(sv, &parsed)) {
          return absl::DataLossError("Invalid Redis floating-point encoding");
        }
      } else {
        return absl::FailedPreconditionError(
            "Redis reply cannot decode as floating-point");
      }
      if (std::isnan(parsed) || std::isinf(parsed)) {
        return absl::DataLossError("Non-finite Redis floating-point value");
      }
      return static_cast<D>(parsed);
    } else if constexpr (codec_detail::HasTraitDecode<D>) {
      return Codec<D>::Decode(reply);
    } else {
      return codec_detail::adl::InvokeDecode<D>(reply);
    }
  }
}

}  // namespace a11::redis

#endif  // A11_REDIS_CODEC_H_
