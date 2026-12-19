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
#include <string>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/actions/registry.h"
#include "a11/flow/interpreter/interpreter.h"
#include "sdk/flow/actions/flow_actions.h"
#include "sdk/flow/actions/stop.h"

namespace a11::flow::interpreter {
namespace {

enum class Failure { kRunDeadline, kUnmarkedDeadline, kEarlierDeadline };

absl::StatusOr<RunOutcome> RunDeadlineProbe(
    Failure failure, absl::Duration timeout = absl::Milliseconds(100)) {
  auto registry = std::make_shared<actions::ActionRegistry>();
  ABSL_RETURN_IF_ERROR(registry->RegisterSync(
      "probe", actions::ActionSchema{.name = "probe"},
      [failure](
          const std::shared_ptr<actions::Action>& action) -> absl::Status {
        ABSL_ASSIGN_OR_RETURN(auto stop, sdk::flow::StopSignal::Create(action));
        absl::Status earlier;
        if (failure == Failure::kEarlierDeadline) {
          ABSL_RETURN_IF_ERROR(action->SetHeader(
              "x-a11-deadline", absl::StrCat(absl::ToUnixMillis(
                                    stop->deadline() - absl::Hours(1)))));
          earlier = sdk::flow::StopSignal::Create(action).status();
          ABSL_RETURN_IF_ERROR(action->SetHeader(
              "x-a11-deadline",
              absl::StrCat(absl::ToUnixMillis(stop->deadline()))));
        }
        stop->WaitUntil(absl::InfiniteFuture());
        stop->Join();
        if (failure == Failure::kEarlierDeadline) {
          return earlier;
        }
        if (failure == Failure::kUnmarkedDeadline) {
          return absl::DeadlineExceededError(stop->Check().message());
        }
        return stop->Check();
      }));
  RunOptions options;
  options.capabilities = sdk::flow::ReadOnlyCapabilities({});
  options.registry = registry;
  options.timeout = timeout;
  options.standard_streams = false;
  return Run(
      Source{.text = "flow { result = run probe() }", .name = "deadline.flow"},
      options);
}

TEST(InterpreterDeadlineTest, OwnDeadlineEndsTheProgramNormally) {
  const auto outcome = RunDeadlineProbe(Failure::kRunDeadline);
  ASSERT_TRUE(outcome.ok()) << outcome.status();
  EXPECT_EQ(outcome->exit_code, 0);
}

TEST(InterpreterDeadlineTest, UnmarkedDeadlineErrorRemainsAnError) {
  const auto outcome = RunDeadlineProbe(Failure::kUnmarkedDeadline);
  ASSERT_FALSE(outcome.ok());
  EXPECT_TRUE(absl::IsDeadlineExceeded(outcome.status())) << outcome.status();
}

TEST(InterpreterDeadlineTest, AlreadyExpiredRunDeadlineEndsNormally) {
  const auto outcome =
      RunDeadlineProbe(Failure::kRunDeadline, absl::ZeroDuration());
  ASSERT_TRUE(outcome.ok()) << outcome.status();
  EXPECT_EQ(outcome->exit_code, 0);
}

TEST(InterpreterDeadlineTest, EarlierDeadlineRemainsAnErrorAfterRunDeadline) {
  const auto outcome = RunDeadlineProbe(Failure::kEarlierDeadline);
  ASSERT_FALSE(outcome.ok());
  EXPECT_TRUE(absl::IsDeadlineExceeded(outcome.status())) << outcome.status();
}

}  // namespace
}  // namespace a11::flow::interpreter
