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

#include "a11/uuid.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

#include <absl/random/random.h>

namespace a11 {

std::uint64_t RandomUint64() {
  // Thread-local so a hot path does not reseed a generator per call. Seeding is
  // the expensive part -- it reads the OS entropy source -- and a fresh
  // `absl::BitGen` per call pays it every time.
  thread_local absl::BitGen generator;
  return absl::Uniform<std::uint64_t>(generator);
}

namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

void WriteHex(char* out, std::uint64_t value, int digits) {
  for (int index = digits - 1; index >= 0; --index) {
    out[index] = kHexDigits[value & 0xfU];
    value >>= 4U;
  }
}

}  // namespace

std::string NewUuid() {
  std::uint64_t high = RandomUint64();
  std::uint64_t low = RandomUint64();
  // Version 4 in the high nibble of octet 6, and the RFC 4122 variant in the
  // top two bits of octet 8.
  high = (high & ~UINT64_C(0xf000)) | UINT64_C(0x4000);
  low = (low & ~(UINT64_C(0xc) << 60U)) | (UINT64_C(0x8) << 60U);
  std::string out(36, '-');
  WriteHex(out.data(), high >> 32U, 8);
  WriteHex(out.data() + 9, high >> 16U, 4);
  WriteHex(out.data() + 14, high, 4);
  WriteHex(out.data() + 19, low >> 48U, 4);
  WriteHex(out.data() + 24, low, 12);
  return out;
}

std::string NewStreamId(std::string_view prefix) {
  std::string out;
  out.resize(prefix.size() + 32);
  if (!prefix.empty()) {
    std::memcpy(out.data(), prefix.data(), prefix.size());
  }
  WriteHex(out.data() + prefix.size(), RandomUint64(), 16);
  WriteHex(out.data() + prefix.size() + 16, RandomUint64(), 16);
  return out;
}

std::string NewShortId(int hex_digits) {
  hex_digits = std::clamp(hex_digits, 8, 16);
  const std::uint64_t value =
      hex_digits == 16
          ? RandomUint64()
          : RandomUint64() >> (64U - 4U * static_cast<unsigned>(hex_digits));
  std::string out(static_cast<size_t>(hex_digits), '0');
  WriteHex(out.data(), value, hex_digits);
  return out;
}

}  // namespace a11
