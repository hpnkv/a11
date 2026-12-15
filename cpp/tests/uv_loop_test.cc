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

#include <memory>

#include <absl/time/clock.h>
#include <gtest/gtest.h>

#include "a11/uv/loop.h"

namespace a11::uv {
namespace {

TEST(UvLoop, ExecutorHandleListSurvivesClosingOtherHandles) {
  auto completed = std::make_shared<Promise<Unit>>();
  auto future = completed->future();
  ASSERT_TRUE(
      UvExecutor::Instance()
          .Post([completed] {
            auto timer =
                UvExecutor::Instance().loop()->resource<uvw::timer_handle>();
            timer->on<uvw::close_event>([completed](const auto&, auto&) {
              completed->SetValue(Unit{}).IgnoreError();
            });
            // resource() initializes each handle exactly once. A
            // double-initialized executor handle corrupts this list;
            // walking or closing another handle then fails or loops.
            size_t handles = 0;
            uv_walk(
                UvExecutor::Instance().loop()->raw(),
                [](uv_handle_t*, void* count) {
                  ++*static_cast<size_t*>(count);
                },
                &handles);
            EXPECT_EQ(handles, 2);
            timer->close();
          })
          .ok());
  EXPECT_TRUE(future.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_TRUE(RunStatusOnUv([] { return absl::OkStatus(); }).ok());
}

}  // namespace
}  // namespace a11::uv
