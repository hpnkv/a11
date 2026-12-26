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
#include <string>
#include <thread>

#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "a11/io/internal/windows_path.h"
#include "a11/io/internal/windows_security.h"
#else
#include <unistd.h>
#endif

#include "a11/io/shm/manager.h"
#include "thread/boost_primitives.h"

namespace a11::io {
namespace {

Offset NativePageSize() {
#if defined(_WIN32)
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  return static_cast<Offset>(info.dwPageSize);
#else
  return static_cast<Offset>(::sysconf(_SC_PAGESIZE));
#endif
}

void CreatePrivateDirectory(const std::filesystem::path& path) {
#if defined(_WIN32)
  auto security = internal::CreationSecurity::Create(0700U);
  ASSERT_TRUE(security.ok()) << security.status();
  ASSERT_TRUE(CreateDirectoryW(path.c_str(), security->get()))
      << "CreateDirectoryW failed: " << GetLastError();
#else
  ASSERT_TRUE(std::filesystem::create_directory(path));
  std::filesystem::permissions(path, std::filesystem::perms::owner_all);
#endif
}

class ManagerFixture : public testing::Test {
 protected:
  void SetUp() override {
    directory_ =
        std::filesystem::temp_directory_path() /
        ("a11-manager-" + std::to_string(absl::ToUnixNanos(absl::Now())));
    CreatePrivateDirectory(directory_);
#if defined(_WIN32)
    auto endpoint =
        internal::FromWindowsPath((directory_ / L"socket").native());
    ASSERT_TRUE(endpoint.ok()) << endpoint.status();
    endpoint_ = *endpoint;
#else
    endpoint_ = (directory_ / "socket").string();
#endif
    SharedMemoryManagerOptions options;
    options.endpoint = endpoint_;
    options.max_bytes = NativePageSize() * 2;
    maximum_ = options.max_bytes;
    options.control.cancel = &cancel_;
    server_ = std::thread(
        [this, options] { status_ = RunSharedMemoryManager(options); });
    for (int i = 0; i < 200 && !std::filesystem::exists(directory_ / "socket");
         ++i) {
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

TEST_F(ManagerFixture, DisconnectedClientReleasesItsLeases) {
  auto first = SharedMemoryClient::Connect(endpoint_);
  ASSERT_TRUE(first.ok()) << first.status();
  auto second = SharedMemoryClient::Connect(endpoint_);
  ASSERT_TRUE(second.ok()) << second.status();
  auto region = (*first)->Create(4096);
  ASSERT_TRUE(region.ok()) << region.status();
  const std::string name(region->name());
  // Dropping both the region and its client releases the lease on the server.
  *region = {};
  first->reset();
  EXPECT_TRUE(absl::IsNotFound((*second)->Attach(name).status()));
}

TEST(ManagerStandaloneTest, ExitsOnIdleTimeoutAndRejectsPublicDirectory) {
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("a11-manager-idle-" + std::to_string(absl::ToUnixNanos(absl::Now())));
  CreatePrivateDirectory(directory);
  std::string endpoint;
#if defined(_WIN32)
  auto utf8 = internal::FromWindowsPath((directory / L"socket").native());
  ASSERT_TRUE(utf8.ok()) << utf8.status();
  endpoint = *utf8;
#else
  endpoint = (directory / "socket").string();
#endif
  SharedMemoryManagerOptions options;
  options.endpoint = endpoint;
  options.idle_timeout = absl::Milliseconds(50);
  EXPECT_TRUE(RunSharedMemoryManager(options).ok());
  EXPECT_FALSE(std::filesystem::exists(directory / "socket"));

  const auto shared_dir =
      std::filesystem::temp_directory_path() /
      ("a11-manager-public-" + std::to_string(absl::ToUnixNanos(absl::Now())));
#if defined(_WIN32)
  auto public_security = internal::CreationSecurity::Create(0755U);
  ASSERT_TRUE(public_security.ok()) << public_security.status();
  ASSERT_TRUE(CreateDirectoryW(shared_dir.c_str(), public_security->get()));
  auto shared_utf8 =
      internal::FromWindowsPath((shared_dir / L"socket").native());
  ASSERT_TRUE(shared_utf8.ok()) << shared_utf8.status();
  options.endpoint = *shared_utf8;
#else
  ASSERT_TRUE(std::filesystem::create_directory(shared_dir));
  std::filesystem::permissions(shared_dir, std::filesystem::perms::all);
  options.endpoint = (shared_dir / "socket").string();
#endif
  EXPECT_TRUE(absl::IsPermissionDenied(RunSharedMemoryManager(options)));

  std::error_code error;
  std::filesystem::remove_all(directory, error);
  std::filesystem::remove_all(shared_dir, error);
}
}  // namespace
}  // namespace a11::io
