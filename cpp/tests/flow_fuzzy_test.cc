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

#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "a11/flow/fuzzy.h"

namespace a11::flow {
namespace {

TEST(FlowFuzzyTest, TiersAndUnicodeSpanMapping) {
  const auto query = FuzzyQuery::Create("Foo");
  ASSERT_TRUE(query.ok());

  const auto exact = query->Match("Foo");
  const auto cs_prefix = query->Match("FooBar");
  const auto ci_prefix = query->Match("foobar");
  const auto sub = query->Match("x_Foo_y");
  const auto boundary = query->Match("FirstOrderOperation");
  const auto general = query->Match("axfxoxox");

  ASSERT_TRUE(exact.has_value());
  ASSERT_TRUE(cs_prefix.has_value());
  ASSERT_TRUE(ci_prefix.has_value());
  ASSERT_TRUE(sub.has_value());
  ASSERT_TRUE(boundary.has_value());
  ASSERT_TRUE(general.has_value());

  EXPECT_GT(exact->score, cs_prefix->score);
  EXPECT_GT(cs_prefix->score, ci_prefix->score);
  EXPECT_GT(ci_prefix->score, sub->score);
  EXPECT_GT(sub->score, boundary->score);
  EXPECT_GT(boundary->score, general->score);

  const auto ss = FuzzyMatcher::MatchOnce("ss", "Straße");
  ASSERT_TRUE(ss.ok());
  ASSERT_TRUE(ss->has_value());
  EXPECT_EQ((*ss)->spans, (std::vector<ByteSpan>{{4, 6}}));

  const auto istanbul = FuzzyMatcher::MatchOnce("i", "İstanbul");
  ASSERT_TRUE(istanbul.ok());
  ASSERT_TRUE(istanbul->has_value());
  EXPECT_EQ((*istanbul)->spans, (std::vector<ByteSpan>{{0, 2}}));
}

}  // namespace
}  // namespace a11::flow
