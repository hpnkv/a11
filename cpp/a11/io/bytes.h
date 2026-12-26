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
 * @brief Header-only byte operations without an I/O link dependency.
 *
 * Operations use exact accessible spans, permit unaligned storage, and impose
 * no scheduling or ownership policy. AppendBigEndian emits network byte order.
 * The compiler can vectorize word loops without a hardware header dependency.
 */
#ifndef A11_IO_BYTES_H_
#define A11_IO_BYTES_H_
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace a11::io {
namespace internal {
template <class T>
inline T ReverseByteOrder(T value) {
  auto bytes = std::bit_cast<std::array<char, sizeof(T)>>(value);
  std::reverse(bytes.begin(), bytes.end());
  return std::bit_cast<T>(bytes);
}
}  // namespace internal

/// Loads one unsigned integer in network byte order from unaligned storage.
/// The caller supplies at least sizeof(T) accessible bytes. Reads exactly
/// sizeof(T) bytes, including when the view contains a longer suffix.
template <class T>
inline T LoadBigEndian(std::string_view bytes) {
  static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool>);
  if constexpr (std::endian::native == std::endian::little ||
                std::endian::native == std::endian::big) {
    T value;
    std::memcpy(&value, bytes.data(), sizeof(T));
    if constexpr (std::endian::native == std::endian::little) {
      value = internal::ReverseByteOrder(value);
    }
    return value;
  } else {
    T value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      value =
          static_cast<T>((value << 8U) | static_cast<unsigned char>(bytes[i]));
    }
    return value;
  }
}

/// Stores one unsigned integer in network byte order into unaligned storage.
/// The caller supplies at least sizeof(T) writable bytes. Writes exactly
/// sizeof(T) bytes and leaves any remaining bytes unchanged.
template <class T>
inline void StoreBigEndian(std::span<char> bytes, T value) {
  static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool>);
  if constexpr (std::endian::native == std::endian::little ||
                std::endian::native == std::endian::big) {
    if constexpr (std::endian::native == std::endian::little) {
      value = internal::ReverseByteOrder(value);
    }
    std::memcpy(bytes.data(), &value, sizeof(T));
  } else {
    for (size_t i = 0; i < sizeof(T); ++i) {
      bytes[sizeof(T) - i - 1] = static_cast<char>(value & 255U);
      if constexpr (sizeof(T) > 1) {
        value >>= 8U;
      }
    }
  }
}

/// Loads one unsigned integer in little-endian byte order from unaligned
/// storage. The caller supplies at least sizeof(T) accessible bytes. Reads
/// exactly sizeof(T) bytes, including when the view contains a longer suffix.
template <class T>
inline T LoadLittleEndian(std::string_view bytes) {
  static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool>);
  if constexpr (std::endian::native == std::endian::little ||
                std::endian::native == std::endian::big) {
    T value;
    std::memcpy(&value, bytes.data(), sizeof(T));
    if constexpr (std::endian::native == std::endian::big) {
      value = internal::ReverseByteOrder(value);
    }
    return value;
  } else {
    T value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      value = static_cast<T>(
          value |
          (static_cast<T>(static_cast<unsigned char>(bytes[i])) << (i * 8U)));
    }
    return value;
  }
}

/// Stores one unsigned integer in little-endian byte order into unaligned
/// storage. The caller supplies at least sizeof(T) writable bytes. Writes
/// exactly sizeof(T) bytes and leaves any remaining bytes unchanged.
template <class T>
inline void StoreLittleEndian(std::span<char> bytes, T value) {
  static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool>);
  if constexpr (std::endian::native == std::endian::little ||
                std::endian::native == std::endian::big) {
    if constexpr (std::endian::native == std::endian::big) {
      value = internal::ReverseByteOrder(value);
    }
    std::memcpy(bytes.data(), &value, sizeof(T));
  } else {
    for (size_t i = 0; i < sizeof(T); ++i) {
      bytes[i] = static_cast<char>(value & 255U);
      if constexpr (sizeof(T) > 1) {
        value >>= 8U;
      }
    }
  }
}

/// Tests whether every byte is in [0, 127]. Empty input is ASCII.
inline bool IsAscii(std::string_view bytes) {
  size_t at = 0;
  for (; bytes.size() - at >= sizeof(std::uint64_t);
       at += sizeof(std::uint64_t)) {
    std::uint64_t word;
    std::memcpy(&word, bytes.data() + at, sizeof(word));
    if ((word & 0x8080808080808080ULL) != 0) {
      return false;
    }
  }
  for (; at < bytes.size(); ++at) {
    if (static_cast<unsigned char>(bytes[at]) >= 128) {
      return false;
    }
  }
  return true;
}

/// Tests whether every byte is in [32, 126]. Empty input is printable ASCII.
/// Uses portable word operations, permits unaligned spans and reads exact tails.
inline bool IsPrintableAscii(std::string_view bytes) {
  constexpr std::uint64_t high = 0x8080808080808080ULL;
  constexpr std::uint64_t ones = 0x0101010101010101ULL;
  const auto has_zero = [](std::uint64_t word) {
    return ((word - ones) & ~word & high) != 0;
  };
  size_t at = 0;
  for (; bytes.size() - at >= sizeof(std::uint64_t);
       at += sizeof(std::uint64_t)) {
    std::uint64_t word;
    std::memcpy(&word, bytes.data() + at, sizeof(word));
    // High bits reject non-ASCII; a zero masked lane detects a control byte.
    // DEL is the remaining ASCII byte outside the printable range.
    if ((word & high) != 0 || has_zero(word & 0x6060606060606060ULL) ||
        has_zero(word ^ 0x7f7f7f7f7f7f7f7fULL)) {
      return false;
    }
  }
  for (; at < bytes.size(); ++at) {
    const auto byte = static_cast<unsigned char>(bytes[at]);
    if (byte < 32 || byte > 126) {
      return false;
    }
  }
  return true;
}

/// Copies an owned string only when unused capacity exceeds both max_slack
/// and its logical length. Invalidates borrowed views when a copy occurs.
/// Useful before queuing a tiny payload in a reused large receive allocation.
inline void DetachExcessCapacity(std::string& bytes, size_t max_slack = 4096) {
  const auto slack = bytes.capacity() - bytes.size();
  if (slack > max_slack && slack > bytes.size()) {
    std::string(bytes).swap(bytes);
  }
}

/// Appends a header and payload, allowing either view to borrow output's
/// existing contents. Returns false without mutation on size overflow. Views
/// must name accessible bytes; interior borrowed ranges stay valid during
/// growth.
inline bool AppendPrefixed(std::string& output, std::string_view header,
                           std::string_view payload) {
  if (header.size() > output.max_size() - output.size() ||
      payload.size() > output.max_size() - output.size() - header.size()) {
    return false;
  }
  const auto base = reinterpret_cast<std::uintptr_t>(output.data());
  auto relative = [&](std::string_view bytes) {
    const auto address = reinterpret_cast<std::uintptr_t>(bytes.data());
    return address >= base && address - base <= output.size() &&
           bytes.size() <= output.size() - (address - base);
  };
  const bool header_alias = relative(header), payload_alias = relative(payload);
  const auto header_offset =
      header_alias ? reinterpret_cast<std::uintptr_t>(header.data()) - base : 0;
  const auto payload_offset =
      payload_alias ? reinterpret_cast<std::uintptr_t>(payload.data()) - base
                    : 0;
  output.reserve(output.size() + header.size() + payload.size());
  // Interior aliases are restored after reserve, before either append mutates.
  if (header_alias) {
    header = {output.data() + header_offset, header.size()};
  }
  if (payload_alias) {
    payload = {output.data() + payload_offset, payload.size()};
  }
  output.append(header);
  output.append(payload);
  return true;
}

/// Appends one unsigned integer in network byte order. The caller ensures
/// string capacity limits as for ordinary std::string::append. No input bytes
/// are aliased; integer bits are copied before the output can reallocate.
template <class T>
inline void AppendBigEndian(std::string& output, T value) {
  static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool>);
  std::array<char, sizeof(T)> bytes;
  StoreBigEndian(bytes, value);
  output.append(bytes.data(), bytes.size());
}

/// Appends one unsigned integer in little-endian byte order. The caller ensures
/// string capacity limits as for ordinary std::string::append. No input bytes
/// are aliased; integer bits are copied before the output can reallocate.
template <class T>
inline void AppendLittleEndian(std::string& output, T value) {
  static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool>);
  std::array<char, sizeof(T)> bytes;
  StoreLittleEndian(bytes, value);
  output.append(bytes.data(), bytes.size());
}
}  // namespace a11::io
#endif  // A11_IO_BYTES_H_
