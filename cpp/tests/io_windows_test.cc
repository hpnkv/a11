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

#include <array>
#include <filesystem>
#include <random>
#include <string>

#include <aclapi.h>
#include <gtest/gtest.h>
#include <io.h>
#include <windows.h>

#include "a11/io/atomic_file.h"
#include "a11/io/file.h"
#include "a11/io/internal/windows_path.h"

namespace a11::io {
namespace {
class WindowsFileTest : public testing::Test {
 protected:
  void SetUp() override {
    directory_ = std::filesystem::temp_directory_path() /
                 (L"a11-windows-" + std::to_wstring(GetCurrentProcessId()) +
                  L"-" + std::to_wstring(std::random_device{}()));
    ASSERT_TRUE(std::filesystem::create_directory(directory_));
    const auto path = internal::FromWindowsPath(
        (directory_ / L"\u03bb-\u6587\u4ef6-\U0001f600.txt").native());
    ASSERT_TRUE(path.ok()) << path.status();
    path_ = *path;
  }

  void TearDown() override {
    std::error_code error;
    std::filesystem::remove_all(directory_, error);
    EXPECT_FALSE(error) << error.message();
  }

  std::filesystem::path directory_;
  std::string path_;
};

TEST_F(WindowsFileTest, MetadataUsesUnixEpochAndNanosecondRemainder) {
  auto file = File::Open(path_, OpenMode::kCreateExclusive);
  ASSERT_TRUE(file.ok()) << file.status();
  const auto handle =
      reinterpret_cast<HANDLE>(_get_osfhandle(file->descriptor()));
  for (const std::int64_t seconds : {-1LL, 0LL, 1LL, 1800000000LL}) {
    const auto ticks = static_cast<std::uint64_t>(
        (seconds + 11644473600LL) * 10000000LL + 1234567LL);
    const FILETIME timestamp{static_cast<DWORD>(ticks),
                             static_cast<DWORD>(ticks >> 32U)};
    ASSERT_TRUE(SetFileTime(handle, nullptr, nullptr, &timestamp));
    const auto metadata = file->Stat();
    ASSERT_TRUE(metadata.ok()) << metadata.status();
    EXPECT_EQ(metadata->modified_seconds, seconds);
    EXPECT_EQ(metadata->modified_nanoseconds, 123456700);
    EXPECT_GT(metadata->changed_seconds, 1500000000);
    EXPECT_LT(metadata->changed_seconds, 4000000000LL);
  }
}

TEST_F(WindowsFileTest, UnicodeBinaryPositionedIoPreservesSequentialCursor) {
  auto file = File::Open(path_, OpenMode::kCreateExclusive);
  ASSERT_TRUE(file.ok()) << file.status();
  const std::string bytes("a\0b\r\nc", 6);
  ASSERT_EQ(file->WriteAt(0, bytes).value_or(0), bytes.size());
  std::array<char, 6> read{};
  ASSERT_EQ(file->ReadAt(2, std::span<char>(read).first(3)).value_or(0), 3);
  EXPECT_EQ(std::string(read.data(), 3), "b\r\n");
  ASSERT_EQ(file->Read(read).value_or(0), bytes.size());
  EXPECT_EQ(std::string(read.data(), read.size()), bytes);
  EXPECT_TRUE(absl::IsAlreadyExists(
      File::Open(path_, OpenMode::kCreateExclusive).status()));
}

TEST_F(WindowsFileTest, AtomicReplacementPreservesAlreadyOpenFileIdentity) {
  auto original = File::Open(path_, OpenMode::kCreateExclusive);
  ASSERT_TRUE(original.ok()) << original.status();
  ASSERT_EQ(original->WriteAt(0, "old").value_or(0), 3);
  auto replacement = AtomicFile::Create(path_);
  ASSERT_TRUE(replacement.ok()) << replacement.status();
  ASSERT_EQ((*replacement)->Write("new").value_or(0), 3);
  const auto committed = (*replacement)->Commit();
  ASSERT_TRUE(committed.ok()) << committed;
  auto current = File::Open(path_);
  ASSERT_TRUE(current.ok()) << current.status();
  std::array<char, 3> read{};
  ASSERT_EQ(original->ReadAt(0, read).value_or(0), read.size());
  EXPECT_EQ(std::string(read.data(), read.size()), "old");
  ASSERT_EQ(current->ReadAt(0, read).value_or(0), read.size());
  EXPECT_EQ(std::string(read.data(), read.size()), "new");
  const auto before = original->Stat();
  const auto after = current->Stat();
  ASSERT_TRUE(before.ok());
  ASSERT_TRUE(after.ok());
  EXPECT_NE(before->inode, after->inode);
}

TEST_F(WindowsFileTest, OpaqueNativeNameSurvivesAtomicReplacement) {
  const std::wstring name =
      L"opaque-" + std::wstring(1, static_cast<wchar_t>(0xd800)) + L".bin";
  const auto native = directory_ / name;
  const auto bytes = internal::WindowsPathBytes(native.native());
  auto decoded = internal::WindowsPathFromBytes(bytes);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, native.native());
  auto file = AtomicFile::Create(bytes);
  ASSERT_TRUE(file.ok()) << file.status();
  ASSERT_EQ((*file)->Write("opaque bytes").value_or(0), 12);
  ASSERT_TRUE((*file)->Commit().ok());
  auto opened = File::Open(bytes);
  ASSERT_TRUE(opened.ok()) << opened.status();
  std::array<char, 12> read{};
  ASSERT_EQ(opened->Read(read).value_or(0), read.size());
  EXPECT_EQ(std::string(read.data(), read.size()), "opaque bytes");
}

TEST(WindowsPathBytesTest, RejectsMalformedBytesAndKeepsStrictUnicodeChecks) {
  for (const auto bytes :
       {"\x80", "\xc0\x80", "\xed\xa0", "\xf4\x90\x80\x80"}) {
    EXPECT_FALSE(internal::WindowsPathFromBytes(bytes).ok());
  }
  const std::string surrogate("\xed\xa0\x80", 3);
  EXPECT_FALSE(internal::ToWindowsPath(surrogate).ok());
  auto native = internal::WindowsPathFromBytes(surrogate);
  ASSERT_TRUE(native.ok()) << native.status();
  EXPECT_EQ(*native, std::wstring(1, static_cast<wchar_t>(0xd800)));
  EXPECT_EQ(internal::WindowsPathBytes(*native), surrogate);
  EXPECT_FALSE(internal::WindowsPathFromBytes(std::string("a\0b", 3)).ok());
}

TEST_F(WindowsFileTest, CreationPermissionsApplyBeforePublication) {
  HANDLE token = nullptr;
  ASSERT_TRUE(OpenProcessToken(GetCurrentProcess(),
                               TOKEN_QUERY | TOKEN_DUPLICATE, &token));
  std::array<DWORD, SECURITY_MAX_SID_SIZE / sizeof(DWORD)> world{};
  DWORD sid_size = sizeof(world);
  ASSERT_TRUE(
      CreateWellKnownSid(WinWorldSid, nullptr, world.data(), &sid_size));
  SID_AND_ATTRIBUTES restriction{world.data(), 0};
  HANDLE restricted = nullptr;
  ASSERT_TRUE(CreateRestrictedToken(token, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0,
                                    nullptr, 1, &restriction, &restricted));
  CloseHandle(token);
  HANDLE impersonation = nullptr;
  ASSERT_TRUE(
      DuplicateToken(restricted, SecurityImpersonation, &impersonation));
  CloseHandle(restricted);
  restricted = impersonation;
  for (const unsigned mode : {0600U, 0644U}) {
    auto file = File::Open(path_, OpenMode::kCreateExclusive, mode);
    ASSERT_TRUE(file.ok()) << file.status();
    const auto handle =
        reinterpret_cast<HANDLE>(_get_osfhandle(file->descriptor()));
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ASSERT_EQ(GetSecurityInfo(handle, SE_FILE_OBJECT,
                              OWNER_SECURITY_INFORMATION |
                                  GROUP_SECURITY_INFORMATION |
                                  DACL_SECURITY_INFORMATION,
                              nullptr, nullptr, nullptr, nullptr, &descriptor),
              ERROR_SUCCESS);
    GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE,
                            FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    std::array<std::byte, 1024> privileges{};
    DWORD privilege_size = sizeof(privileges);
    DWORD granted = 0;
    BOOL allowed = FALSE;
    ASSERT_TRUE(AccessCheck(descriptor, restricted, FILE_READ_DATA, &mapping,
                            reinterpret_cast<PRIVILEGE_SET*>(privileges.data()),
                            &privilege_size, &granted, &allowed));
    EXPECT_EQ(allowed != FALSE, mode == 0644U);
    LocalFree(descriptor);
    ASSERT_TRUE(file->Close().ok());
    const auto native = internal::ToWindowsPath(path_);
    ASSERT_TRUE(native.ok());
    ASSERT_TRUE(DeleteFileW(native->c_str()));
  }
  CloseHandle(restricted);
}
}  // namespace
}  // namespace a11::io
