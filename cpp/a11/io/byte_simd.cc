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

size_t CountUtf8CodepointsImpl(Bytes bytes) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const size_t lanes = hn::Lanes(d);
  const auto mask = hn::Set(d, static_cast<std::uint8_t>(0xC0U));
  const auto cont = hn::Set(d, static_cast<std::uint8_t>(0x80U));
  const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
  size_t i = 0;
  size_t count = 0;
  if (bytes.size() >= lanes) {
    for (; i <= bytes.size() - lanes; i += lanes) {
      const auto v = hn::LoadU(d, data + i);
      const auto is_lead = hn::Ne(hn::And(v, mask), cont);
      count += hn::CountTrue(d, is_lead);
    }
  }
  for (; i < bytes.size(); ++i) {
    if ((data[i] & 0xC0U) != 0x80U) {
      ++count;
    }
  }
  return count;
}

bool IsAsciiNoTabsImpl(Bytes bytes) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const size_t lanes = hn::Lanes(d);
  const auto tab = hn::Set(d, static_cast<std::uint8_t>('\t'));
  const auto high = hn::Set(d, static_cast<std::uint8_t>(0x80U));
  const auto zero = hn::Zero(d);
  const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
  size_t i = 0;
  if (bytes.size() >= lanes) {
    for (; i <= bytes.size() - lanes; i += lanes) {
      const auto v = hn::LoadU(d, data + i);
      const auto bad = hn::Or(hn::Eq(v, tab), hn::Ne(hn::And(v, high), zero));
      if (!hn::AllFalse(d, bad)) {
        return false;
      }
    }
  }
  for (; i < bytes.size(); ++i) {
    if (data[i] >= 0x80U || data[i] == '\t') {
      return false;
    }
  }
  return true;
}

size_t CommonPrefixLengthImpl(Bytes a, Bytes b) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const size_t lanes = hn::Lanes(d);
  const size_t limit = std::min(a.size(), b.size());
  const auto* pa = reinterpret_cast<const std::uint8_t*>(a.data());
  const auto* pb = reinterpret_cast<const std::uint8_t*>(b.data());
  size_t i = 0;
  if (limit >= lanes) {
    for (; i <= limit - lanes; i += lanes) {
      const auto diff = hn::Ne(hn::LoadU(d, pa + i), hn::LoadU(d, pb + i));
      const auto first = hn::FindFirstTrue(d, diff);
      if (first >= 0) {
        return i + static_cast<size_t>(first);
      }
    }
  }
  while (i < limit && pa[i] == pb[i]) {
    ++i;
  }
  return i;
}

size_t CommonSuffixLengthImpl(Bytes a, Bytes b) {
  namespace hn = hwy::HWY_NAMESPACE;
  const hn::ScalableTag<std::uint8_t> d;
  const size_t lanes = hn::Lanes(d);
  const size_t limit = std::min(a.size(), b.size());
  const auto* pa = reinterpret_cast<const std::uint8_t*>(a.data() + a.size());
  const auto* pb = reinterpret_cast<const std::uint8_t*>(b.data() + b.size());
  size_t matched = 0;
  while (matched + lanes <= limit) {
    const auto diff = hn::Ne(hn::LoadU(d, pa - matched - lanes),
                             hn::LoadU(d, pb - matched - lanes));
    const auto last = hn::FindLastTrue(d, diff);
    if (last >= 0) {
      return matched + (lanes - 1 - static_cast<size_t>(last));
    }
    matched += lanes;
  }
  while (matched < limit && pa[-1 - static_cast<std::ptrdiff_t>(matched)] ==
                                pb[-1 - static_cast<std::ptrdiff_t>(matched)]) {
    ++matched;
  }
  return matched;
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
HWY_EXPORT(CountUtf8CodepointsImpl);
HWY_EXPORT(IsAsciiNoTabsImpl);
HWY_EXPORT(CommonPrefixLengthImpl);
HWY_EXPORT(CommonSuffixLengthImpl);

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

size_t CountUtf8CodepointsHighway(Bytes bytes) {
  return HWY_DYNAMIC_DISPATCH(CountUtf8CodepointsImpl)(bytes);
}

bool IsAsciiNoTabsHighway(Bytes bytes) {
  return HWY_DYNAMIC_DISPATCH(IsAsciiNoTabsImpl)(bytes);
}

size_t CommonPrefixLengthHighway(Bytes a, Bytes b) {
  return HWY_DYNAMIC_DISPATCH(CommonPrefixLengthImpl)(a, b);
}

size_t CommonSuffixLengthHighway(Bytes a, Bytes b) {
  return HWY_DYNAMIC_DISPATCH(CommonSuffixLengthImpl)(a, b);
}
}  // namespace a11::io
#endif
