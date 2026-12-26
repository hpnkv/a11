// Copyright 2026 The Action Engine Authors.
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

#include "thread/util.h"

#include <cstdint>

#include <absl/base/optimization.h>
#include <absl/random/distributions.h>
#include <absl/random/random.h>

namespace thread {
namespace {

uint32_t InitThreadRand32Seed() {
  uint32_t seed = absl::Uniform<uint32_t>(absl::BitGen());
  // Avoid 0 which generates a sequence of 0s.
  if (seed == 0) {
    seed = 1;
  }
  return seed;
}

}  // namespace

uint32_t Rand32() {
  // Primitive polynomial: x^32+x^22+x^2+x^1+1
  static constexpr uint32_t kPoly = (1u << 22) | (1u << 2) | (1u << 1) | 1u;

  thread_local uint32_t state = 0;
  uint32_t r = state;
  if (ABSL_PREDICT_FALSE(r == 0)) {
    r = InitThreadRand32Seed();
  }
  // Signed right shift sign-extends bit 31 across all 32 bits.
  r = (r << 1) ^ ((static_cast<int32_t>(r) >> 31) & kPoly);
  state = r;
  return r;
}
}  // namespace thread
