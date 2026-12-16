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

#include <filesystem>
#include <thread>

#include <absl/time/clock.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include "a11/io/shm/manager.h"
#include "thread/boost_primitives.h"

namespace a11::io {
namespace {
class ManagerFixture : public testing::Test {
 protected:
  void SetUp() override {
    directory_ =
        std::filesystem::temp_directory_path() /
        ("a11-manager-" + std::to_string(absl::ToUnixNanos(absl::Now())));
    std::filesystem::create_directory(directory_);
    std::filesystem::permissions(directory_, std::filesystem::perms::owner_all);
    endpoint_ = (directory_ / "socket").string();
    SharedMemoryManagerOptions options;
    options.endpoint = endpoint_;
    options.max_bytes = static_cast<Offset>(::sysconf(_SC_PAGESIZE)) * 2;
    maximum_ = options.max_bytes;
    options.control.cancel = &cancel_;
    server_ = std::thread(
        [this, options] { status_ = RunSharedMemoryManager(options); });
    for (int i = 0; i < 200 && !std::filesystem::exists(endpoint_); ++i) {
      thread::SleepFor(absl::Milliseconds(5));
    }
  }

  void TearDown() override {
    cancel_.Notify();
    server_.join();
    EXPECT_TRUE(status_.ok() || absl::IsCancelled(status_)) << status_;
    std::error_code error;
    std::filesystem::remove_all(directory_, error);
  }

  std::filesystem::path directory_;
  std::string endpoint_;
  Offset maximum_ = 0;
  thread::PermanentEvent cancel_;
  std::thread server_;
  absl::Status status_;
};

TEST_F(ManagerFixture, SharedMappingsRetainClientAndLastLeaseRemovesName) {
  auto first = SharedMemoryClient::Connect(endpoint_);
  ASSERT_TRUE(first.ok()) << first.status();
  auto second = SharedMemoryClient::Connect(endpoint_);
  ASSERT_TRUE(second.ok());
  auto original = (*first)->Create(4096);
  ASSERT_TRUE(original.ok()) << original.status();
  const std::string name(original->name());
  auto attached = (*second)->Attach(name);
  ASSERT_TRUE(attached.ok()) << attached.status();
  original->bytes()[17] = 'x';
  EXPECT_EQ(attached->bytes()[17], 'x');
  first->reset();
  attached->bytes()[18] = 'y';
  EXPECT_EQ(original->bytes()[18], 'y');
  *original = {};
  auto still_live = (*second)->Attach(name);
  ASSERT_TRUE(still_live.ok());
  *attached = {};
  *still_live = {};
  EXPECT_TRUE(absl::IsNotFound((*second)->Attach(name).status()));
}

TEST_F(ManagerFixture, BoundsAndDuplicateConnectionLeases) {
  auto client = SharedMemoryClient::Connect(endpoint_);
  ASSERT_TRUE(client.ok());
  EXPECT_TRUE(absl::IsResourceExhausted(
      (*client)->Create(static_cast<size_t>(maximum_ + 1)).status()));
  auto region = (*client)->Create(4096);
  ASSERT_TRUE(region.ok());
  const std::string name(region->name());
  auto second_lease = (*client)->Attach(name);
  ASSERT_TRUE(second_lease.ok());
  *region = {};
  EXPECT_EQ(second_lease->bytes().size(), 4096);
  *second_lease = {};
  EXPECT_TRUE(absl::IsNotFound((*client)->Attach(name).status()));
  EXPECT_FALSE((*client)->Attach("/other").ok());
}
}  // namespace
}  // namespace a11::io
