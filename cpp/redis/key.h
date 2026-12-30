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
 * @brief Scoped Redis key namespaces, CRC16 cluster slot calculation, channels,
 *        and typed key families.
 */

#ifndef A11_REDIS_KEY_H_
#define A11_REDIS_KEY_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>

namespace a11::redis {

inline constexpr std::uint16_t kClusterSlotCount = 16384;

namespace key_detail {

inline constexpr std::array<std::uint16_t, 256> MakeCrc16Table() noexcept {
  std::array<std::uint16_t, 256> table{};
  for (std::uint16_t i = 0; i < 256; ++i) {
    std::uint16_t crc = static_cast<std::uint16_t>(i << 8U);
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 0x8000U) != 0U) {
        crc = static_cast<std::uint16_t>(
            (static_cast<unsigned int>(crc) << 1U) ^ 0x1021U);
      } else {
        crc = static_cast<std::uint16_t>(static_cast<unsigned int>(crc) << 1U);
      }
    }
    table[i] = crc;
  }
  return table;
}

inline constexpr std::array<std::uint16_t, 256> kCrc16Table = MakeCrc16Table();

}  // namespace key_detail

/**
 * Compute the Redis Cluster hash slot (0..16383) using CRC16-CCITT (XMODEM)
 * with Redis's `{hashtag}` extraction rule: the first non-empty substring
 * between `{` and the first subsequent `}` is hashed; otherwise the full key
 * is hashed.
 */
[[nodiscard]] constexpr std::uint16_t KeySlot(std::string_view key) noexcept {
  std::string_view hashed = key;
  const size_t open = key.find('{');
  if (open != std::string_view::npos) {
    const size_t close = key.find('}', open + 1);
    if (close != std::string_view::npos && close > open + 1) {
      hashed = key.substr(open + 1, close - open - 1);
    }
  }
  std::uint16_t crc = 0;
  for (char ch : hashed) {
    const auto byte = static_cast<unsigned char>(ch);
    const std::uint8_t idx =
        static_cast<std::uint8_t>(((crc >> 8U) ^ byte) & 0xFFU);
    crc = static_cast<std::uint16_t>((static_cast<unsigned int>(crc) << 8U) ^
                                     key_detail::kCrc16Table[idx]);
  }
  return static_cast<std::uint16_t>(crc & (kClusterSlotCount - 1U));
}

/** Validated Redis Cluster hash tag (forbids braces inside the tag itself). */
class HashTag {
 public:
  static absl::StatusOr<HashTag> Create(std::string tag) {
    if (tag.empty()) {
      return absl::InvalidArgumentError("Redis hash tag must not be empty");
    }
    if (absl::StrContains(tag, "{") || absl::StrContains(tag, "}")) {
      return absl::InvalidArgumentError(
          "Redis hash tag must not contain '{' or '}'");
    }
    return HashTag(std::move(tag));
  }

  [[nodiscard]] std::string_view value() const noexcept { return tag_; }
  [[nodiscard]] std::string Bracketed() const {
    return absl::StrCat("{", tag_, "}");
  }

  friend bool operator==(const HashTag&, const HashTag&) = default;

 private:
  explicit HashTag(std::string tag) : tag_(std::move(tag)) {}
  std::string tag_;
};

/** Raw binary-safe Redis key value (untyped escape hatch for interop). */
class Key {
 public:
  Key() = default;
  explicit Key(std::string bytes) : bytes_(std::move(bytes)) {}

  [[nodiscard]] std::string_view bytes() const noexcept { return bytes_; }
  [[nodiscard]] const std::string& str() const noexcept { return bytes_; }
  [[nodiscard]] bool empty() const noexcept { return bytes_.empty(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return KeySlot(bytes_); }

  friend bool operator==(const Key&, const Key&) = default;

 private:
  std::string bytes_;
};

/** Explicit Redis Pub/Sub literal channel name (distinct from key/pattern). */
class Channel {
 public:
  static absl::StatusOr<Channel> Create(std::string name) {
    if (name.empty()) {
      return absl::InvalidArgumentError("Redis channel must not be empty");
    }
    return Channel(std::move(name));
  }

  [[nodiscard]] std::string_view bytes() const noexcept { return name_; }
  [[nodiscard]] const std::string& str() const noexcept { return name_; }
  [[nodiscard]] std::uint16_t slot() const noexcept { return KeySlot(name_); }

  friend bool operator==(const Channel&, const Channel&) = default;

 private:
  explicit Channel(std::string name) : name_(std::move(name)) {}
  std::string name_;
};

/** Explicit Redis glob pattern (for PSUBSCRIBE / SCAN MATCH; never a literal key). */
class Pattern {
 public:
  static absl::StatusOr<Pattern> Create(std::string glob) {
    if (glob.empty()) {
      return absl::InvalidArgumentError("Redis pattern must not be empty");
    }
    return Pattern(std::move(glob));
  }

  /** Escape a literal prefix into a safe glob matching `<literal>*`. */
  static Pattern PrefixMatch(std::string_view literal) {
    std::string escaped;
    escaped.reserve(literal.size() + 4);
    for (char c : literal) {
      if (c == '*' || c == '?' || c == '[' || c == ']' || c == '\\') {
        escaped.push_back('\\');
      }
      escaped.push_back(c);
    }
    escaped.push_back('*');
    return Pattern(std::move(escaped));
  }

  [[nodiscard]] std::string_view bytes() const noexcept { return glob_; }
  [[nodiscard]] const std::string& str() const noexcept { return glob_; }

  friend bool operator==(const Pattern&, const Pattern&) = default;

 private:
  explicit Pattern(std::string glob) : glob_(std::move(glob)) {}
  std::string glob_;
};

// ---- Typed Key Families ----
// Carry structure kind and value codec statically so incompatible operations
// (e.g. Increment on a SetKey or Members on a StringKey) fail at compile time.

template <typename ValueT = std::string>
class StringKey {
 public:
  using value_type = ValueT;
  explicit StringKey(std::string key) : key_(std::move(key)) {}
  explicit StringKey(Key key) : key_(std::move(key)) {}

  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return key_.bytes(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return key_.slot(); }

  friend bool operator==(const StringKey&, const StringKey&) = default;

 private:
  Key key_;
};

class CounterKey {
 public:
  using value_type = std::int64_t;
  explicit CounterKey(std::string key) : key_(std::move(key)) {}
  explicit CounterKey(Key key) : key_(std::move(key)) {}

  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return key_.bytes(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return key_.slot(); }

  friend bool operator==(const CounterKey&, const CounterKey&) = default;

 private:
  Key key_;
};

template <typename FieldT = std::string, typename ValueT = std::string>
class HashKey {
 public:
  using field_type = FieldT;
  using value_type = ValueT;
  explicit HashKey(std::string key) : key_(std::move(key)) {}
  explicit HashKey(Key key) : key_(std::move(key)) {}

  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return key_.bytes(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return key_.slot(); }

  friend bool operator==(const HashKey&, const HashKey&) = default;

 private:
  Key key_;
};

template <typename MemberT = std::string>
class SetKey {
 public:
  using value_type = MemberT;
  explicit SetKey(std::string key) : key_(std::move(key)) {}
  explicit SetKey(Key key) : key_(std::move(key)) {}

  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return key_.bytes(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return key_.slot(); }

  friend bool operator==(const SetKey&, const SetKey&) = default;

 private:
  Key key_;
};

template <typename MemberT = std::string>
class SortedSetKey {
 public:
  using value_type = MemberT;
  explicit SortedSetKey(std::string key) : key_(std::move(key)) {}
  explicit SortedSetKey(Key key) : key_(std::move(key)) {}

  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return key_.bytes(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return key_.slot(); }

  friend bool operator==(const SortedSetKey&, const SortedSetKey&) = default;

 private:
  Key key_;
};

template <typename ElemT = std::string>
class ListKey {
 public:
  using value_type = ElemT;
  explicit ListKey(std::string key) : key_(std::move(key)) {}
  explicit ListKey(Key key) : key_(std::move(key)) {}

  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return key_.bytes(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return key_.slot(); }

  friend bool operator==(const ListKey&, const ListKey&) = default;

 private:
  Key key_;
};

class StreamKey {
 public:
  explicit StreamKey(std::string key) : key_(std::move(key)) {}
  explicit StreamKey(Key key) : key_(std::move(key)) {}

  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] std::string_view bytes() const noexcept { return key_.bytes(); }
  [[nodiscard]] std::uint16_t slot() const noexcept { return key_.slot(); }

  friend bool operator==(const StreamKey&, const StreamKey&) = default;

 private:
  Key key_;
};

/**
 * Controlled namespace for composing binary-safe Redis keys and channels
 * without accidental hash-tag overrides.
 *
 * Preserves exact existing key layouts (e.g., prefix `"a11:"` with tag
 * `"chunk-store:node"` and suffix `"metadata"` produces
 * `"a11:{chunk-store:node}:metadata"`).
 */
class Namespace {
 public:
  static absl::StatusOr<Namespace> Create(std::string prefix) {
    if (absl::StrContains(prefix, "{") || absl::StrContains(prefix, "}")) {
      return absl::InvalidArgumentError(
          "Redis Namespace prefix must not contain '{' or '}' because they "
          "would override Redis Cluster hash tags");
    }
    return Namespace(std::move(prefix));
  }

  [[nodiscard]] std::string_view prefix() const noexcept { return prefix_; }

  /** Create a child namespace `<prefix><segment><separator>`. */
  absl::StatusOr<Namespace> Child(std::string_view segment,
                                  std::string_view separator = ":") const {
    if (segment.empty()) {
      return absl::InvalidArgumentError("Namespace segment must not be empty");
    }
    if (absl::StrContains(segment, "{") || absl::StrContains(segment, "}")) {
      return absl::InvalidArgumentError(
          "Namespace segment must not contain '{' or '}'");
    }
    return Namespace(absl::StrCat(prefix_, segment, separator));
  }

  /** Build a key directly under this namespace (rejects braces in segments). */
  absl::StatusOr<Key> MakeKey(
      std::initializer_list<std::string_view> segments,
      std::string_view separator = ":") const {
    if (segments.size() == 0) {
      return absl::InvalidArgumentError("Redis key requires at least one segment");
    }
    std::string out = prefix_;
    size_t idx = 0;
    for (std::string_view seg : segments) {
      if (absl::StrContains(seg, "{") || absl::StrContains(seg, "}")) {
        return absl::InvalidArgumentError(
            "Redis key segment must not contain '{' or '}'; use MakeTaggedKey");
      }
      if (idx++ > 0) {
        out.append(separator.data(), separator.size());
      }
      out.append(seg.data(), seg.size());
    }
    return Key(std::move(out));
  }

  /** Build `<prefix>{<tag>}:<suffix>` guaranteeing cluster slot co-location. */
  absl::StatusOr<Key> MakeTaggedKey(const HashTag& tag,
                                    std::string_view suffix,
                                    std::string_view separator = ":") const {
    if (absl::StrContains(suffix, "{") || absl::StrContains(suffix, "}")) {
      return absl::InvalidArgumentError(
          "Tagged Redis key suffix must not contain '{' or '}'");
    }
    if (suffix.empty()) {
      return Key(absl::StrCat(prefix_, "{", tag.value(), "}"));
    }
    return Key(absl::StrCat(prefix_, "{", tag.value(), "}", separator, suffix));
  }

  /** Build a channel `<prefix><name>` or `<prefix>{<tag>}:<suffix>`. */
  absl::StatusOr<Channel> MakeChannel(std::string_view name) const {
    if (name.empty()) {
      return absl::InvalidArgumentError("Redis channel name must not be empty");
    }
    return Channel::Create(absl::StrCat(prefix_, name));
  }

  absl::StatusOr<Channel> MakeTaggedChannel(
      const HashTag& tag, std::string_view suffix,
      std::string_view separator = ":") const {
    if (suffix.empty()) {
      return Channel::Create(absl::StrCat(prefix_, "{", tag.value(), "}"));
    }
    return Channel::Create(
        absl::StrCat(prefix_, "{", tag.value(), "}", separator, suffix));
  }

  template <typename T = std::string>
  absl::StatusOr<StringKey<T>> String(std::string_view name) const {
    auto k = MakeKey({name});
    if (!k.ok()) return k.status();
    return StringKey<T>(std::move(*k));
  }

  absl::StatusOr<CounterKey> Counter(std::string_view name) const {
    auto k = MakeKey({name});
    if (!k.ok()) return k.status();
    return CounterKey(std::move(*k));
  }

  template <typename F = std::string, typename V = std::string>
  absl::StatusOr<HashKey<F, V>> Hash(std::string_view name) const {
    auto k = MakeKey({name});
    if (!k.ok()) return k.status();
    return HashKey<F, V>(std::move(*k));
  }

  template <typename T = std::string>
  absl::StatusOr<SetKey<T>> Set(std::string_view name) const {
    auto k = MakeKey({name});
    if (!k.ok()) return k.status();
    return SetKey<T>(std::move(*k));
  }

  template <typename T = std::string>
  absl::StatusOr<SortedSetKey<T>> SortedSet(std::string_view name) const {
    auto k = MakeKey({name});
    if (!k.ok()) return k.status();
    return SortedSetKey<T>(std::move(*k));
  }

  template <typename T = std::string>
  absl::StatusOr<ListKey<T>> List(std::string_view name) const {
    auto k = MakeKey({name});
    if (!k.ok()) return k.status();
    return ListKey<T>(std::move(*k));
  }

  absl::StatusOr<StreamKey> Stream(std::string_view name) const {
    auto k = MakeKey({name});
    if (!k.ok()) return k.status();
    return StreamKey(std::move(*k));
  }

  /**
   * Controlled interop reference to an existing pre-formatted key layout
   * (e.g. legacy keys containing custom separators).
   */
  static absl::StatusOr<Key> ExistingKey(std::string key) {
    if (key.empty()) {
      return absl::InvalidArgumentError("Redis key must not be empty");
    }
    return Key(std::move(key));
  }

 private:
  explicit Namespace(std::string prefix) : prefix_(std::move(prefix)) {}
  std::string prefix_;
};

}  // namespace a11::redis

#endif  // A11_REDIS_KEY_H_
