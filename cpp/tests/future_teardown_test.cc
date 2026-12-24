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

#include <atomic>
#include <thread>

#include <absl/log/check.h>

#include "a11/concurrency/future.h"

namespace {
class TeardownCheck {
 public:
  TeardownCheck()
      : worker_([this] {
          proceed_.wait(false);
          CHECK(a11::ReadyTask().Await().ok());
        }) {}

  ~TeardownCheck() {
    proceed_.store(true);
    proceed_.notify_one();
    worker_.join();
  }

 private:
  std::atomic<bool> proceed_{false};
  std::thread worker_;
};
}  // namespace

int main() {
  // Construct before ReadyTask so its destructor calls the helper afterward.
  static TeardownCheck check;
  CHECK(a11::ReadyTask().Await().ok());
  return 0;
}
