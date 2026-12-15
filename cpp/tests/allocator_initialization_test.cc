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

#include <string>

#include <gtest/gtest.h>

namespace a11 {
namespace {

// Keep this executable separate: GoogleTest registration allocates and frees
// memory before main. A late-linked macOS mimalloc object crashes there before
// any test can run; unrelated global constructors can mask the ordering bug.
TEST(Allocator, Registration) {
  const std::string bytes(4096, 'a');
  const std::string copied = bytes;
  EXPECT_EQ(copied, bytes);
}

}  // namespace
}  // namespace a11
