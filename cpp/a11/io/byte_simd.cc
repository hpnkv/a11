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

#include "a11/io/buffer.h"

#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "a11/io/byte_simd.cc"
#include <hwy/foreach_target.h>
#include <hwy/highway.h>

HWY_BEFORE_NAMESPACE();

namespace a11::io {
namespace HWY_NAMESPACE {
size_t CountImpl(Bytes bytes, char byte) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const auto needle = hn::Set(d, static_cast<std::uint8_t>(byte));
  const size_t lanes = hn::Lanes(d);
  const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
  size_t i = 0, count = 0;
  if (bytes.size() >= lanes) {
    for (; i <= bytes.size() - lanes; i += lanes) {
      count += hn::CountTrue(d, hn::Eq(hn::LoadU(d, data + i), needle));
    }
  }
  for (; i < bytes.size(); ++i) {
    count += bytes[i] == byte ? 1U : 0U;
  }
  return count;
}

void MaskImpl(MutableBytes bytes, const std::array<char, 4>& key) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const size_t lanes = hn::Lanes(d);
  std::uint8_t pattern[16];
  for (size_t i = 0; i < sizeof(pattern); ++i) {
    pattern[i] = static_cast<std::uint8_t>(key[i & 3U]);
  }
  const auto mask = hn::LoadDup128(d, pattern);
  auto* data = reinterpret_cast<std::uint8_t*>(bytes.data());
  if (lanes < 4 || (lanes & 3U) != 0) {
    for (size_t i = 0; i < bytes.size(); ++i) {
      data[i] ^= pattern[i & 3U];
    }
    return;
  }
  size_t i = 0;
  if (bytes.size() >= lanes) {
    for (; i <= bytes.size() - lanes; i += lanes) {
      hn::StoreU(hn::Xor(hn::LoadU(d, data + i), mask), d, data + i);
    }
  }
  for (; i < bytes.size(); ++i) {
    data[i] ^= pattern[i & 3U];
  }
}

size_t PairImpl(Bytes bytes, char first, char second, size_t distance) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const auto a = hn::Set(d, static_cast<std::uint8_t>(first));
  const auto b = hn::Set(d, static_cast<std::uint8_t>(second));
  const size_t lanes = hn::Lanes(d);
  const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
  const size_t candidates = bytes.size() - distance;
  size_t i = 0;
  // The second unaligned load also fits: candidates excludes the pair distance.
  if (candidates >= lanes) {
    for (; i <= candidates - lanes; i += lanes) {
      const auto mask = hn::And(hn::Eq(hn::LoadU(d, data + i), a),
                                hn::Eq(hn::LoadU(d, data + i + distance), b));
      const auto found = hn::FindFirstTrue(d, mask);
      if (found >= 0) {
        return i + static_cast<size_t>(found);
      }
    }
  }
  for (; i < candidates; ++i) {
    if (bytes[i] == first && bytes[i + distance] == second) {
      return i;
    }
  }
  return Bytes::npos;
}

size_t AnyImpl(Bytes bytes, Bytes needles) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const size_t lanes = hn::Lanes(d);
  const auto a = hn::Set(d, static_cast<std::uint8_t>(needles[0]));
  const auto b = hn::Set(d, static_cast<std::uint8_t>(needles[1]));
  const auto c =
      hn::Set(d, static_cast<std::uint8_t>(needles[needles.size() - 1]));
  const auto e =
      hn::Set(d, static_cast<std::uint8_t>(needles[needles.size() / 2]));
  const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
  size_t i = 0;
  if (bytes.size() >= lanes) {
    for (; i <= bytes.size() - lanes; i += lanes) {
      const auto value = hn::LoadU(d, data + i);
      auto mask = hn::Or(hn::Eq(value, a), hn::Eq(value, b));
      if (needles.size() >= 3) {
        mask = hn::Or(mask, hn::Eq(value, c));
      }
      if (needles.size() == 4) {
        mask = hn::Or(mask, hn::Eq(value, e));
      }
      const auto found = hn::FindFirstTrue(d, mask);
      if (found >= 0) {
        return i + static_cast<size_t>(found);
      }
    }
  }
  const auto tail = bytes.substr(i).find_first_of(needles);
  return tail == Bytes::npos ? tail : i + tail;
}
}  // namespace HWY_NAMESPACE
}  // namespace a11::io

HWY_AFTER_NAMESPACE();

#if HWY_ONCE
namespace a11::io {
HWY_EXPORT(CountImpl);
HWY_EXPORT(PairImpl);
HWY_EXPORT(AnyImpl);
HWY_EXPORT(MaskImpl);

void XorMaskHighway(MutableBytes bytes, const std::array<char, 4>& key) {
  HWY_DYNAMIC_DISPATCH(MaskImpl)(bytes, key);
}

size_t FindBytePairHighway(Bytes bytes, char first, char second,
                           size_t distance) {
  return HWY_DYNAMIC_DISPATCH(PairImpl)(bytes, first, second, distance);
}

size_t FindAnyByteHighway(Bytes bytes, Bytes needles) {
  return HWY_DYNAMIC_DISPATCH(AnyImpl)(bytes, needles);
}

size_t CountByteHighway(Bytes bytes, char byte) {
  return HWY_DYNAMIC_DISPATCH(CountImpl)(bytes, byte);
}
}  // namespace a11::io
#endif
