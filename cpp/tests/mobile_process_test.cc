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

#include <absl/status/status.h>
#include <gtest/gtest.h>

#include "a11/process/process.h"
#include "a11/process/terminal.h"

namespace {

TEST(MobileProcessTest, CreateProcessReturnsUnimplemented) {
  a11::process::Options opts;
  opts.program = "/bin/true";
  auto proc = a11::process::Process::CreateShared(opts);
  ASSERT_FALSE(proc.ok());
  EXPECT_EQ(proc.status().code(), absl::StatusCode::kUnimplemented);
}

TEST(MobileProcessTest, CreateTerminalReturnsUnimplemented) {
  a11::process::TerminalOptions opts;
  opts.program = "/bin/sh";
  auto term = a11::process::Terminal::CreateShared(opts);
  ASSERT_FALSE(term.ok());
  EXPECT_EQ(term.status().code(), absl::StatusCode::kUnimplemented);
}

}  // namespace
