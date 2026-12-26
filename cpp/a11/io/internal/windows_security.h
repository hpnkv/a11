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

#ifndef A11_IO_INTERNAL_WINDOWS_SECURITY_H_
#define A11_IO_INTERNAL_WINDOWS_SECURITY_H_

#include <array>
#include <cstddef>
#include <vector>

#include <absl/status/status_macros.h>
#include <windows.h>

#include "a11/factory.h"
#include "a11/internal/windows_error.h"

namespace a11::io::internal {
// The protected DACL applies at creation, including temporary-file creation.
// Owner, primary group and Everyone receive the corresponding mode rights.
class CreationSecurity final : public a11::Factory<CreationSecurity> {
  friend class a11::Factory<CreationSecurity>;

 public:
  CreationSecurity(const CreationSecurity&) = delete;
  CreationSecurity& operator=(const CreationSecurity&) = delete;

  SECURITY_ATTRIBUTES* absl_nonnull get() { return &attributes_; }

 private:
  explicit CreationSecurity(unsigned permissions) : permissions_(permissions) {}

  absl::Status Initialize() {
    HANDLE token = nullptr;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
      if (GetLastError() != ERROR_NO_TOKEN ||
          !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return a11::internal::WindowsError("Query file creator token");
      }
    }
    const auto user_status = ReadToken(token, TokenUser, &user_);
    const auto group_status = ReadToken(token, TokenPrimaryGroup, &group_);
    CloseHandle(token);
    ABSL_RETURN_IF_ERROR(user_status);
    ABSL_RETURN_IF_ERROR(group_status);
    const auto owner = reinterpret_cast<TOKEN_USER*>(user_.data())->User.Sid;
    const auto group =
        reinterpret_cast<TOKEN_PRIMARY_GROUP*>(group_.data())->PrimaryGroup;
    DWORD world_size = sizeof(world_);
    if (!CreateWellKnownSid(WinWorldSid, nullptr, world_.data(), &world_size)) {
      return a11::internal::WindowsError("Create public file principal");
    }
    const DWORD acl_size =
        sizeof(ACL) + 3 * (sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD)) +
        GetLengthSid(owner) + GetLengthSid(group) + GetLengthSid(world_.data());
    acl_.resize(acl_size);
    auto* acl = reinterpret_cast<ACL*>(acl_.data());
    if (!InitializeAcl(acl, acl_size, ACL_REVISION) ||
        !AddAccessAllowedAce(
            acl, ACL_REVISION,
            Rights((permissions_ >> 6U) & 7U) | READ_CONTROL | WRITE_DAC,
            owner)) {
      return a11::internal::WindowsError("Set file owner permissions");
    }
    if (((permissions_ >> 3U) & 7U) != 0 &&
        !AddAccessAllowedAce(acl, ACL_REVISION,
                             Rights((permissions_ >> 3U) & 7U), group)) {
      return a11::internal::WindowsError("Set file group permissions");
    }
    if ((permissions_ & 7U) != 0 &&
        !AddAccessAllowedAce(acl, ACL_REVISION, Rights(permissions_ & 7U),
                             world_.data())) {
      return a11::internal::WindowsError("Set public file permissions");
    }
    if (!InitializeSecurityDescriptor(&descriptor_,
                                      SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorOwner(&descriptor_, owner, FALSE) ||
        !SetSecurityDescriptorGroup(&descriptor_, group, FALSE) ||
        !SetSecurityDescriptorDacl(&descriptor_, TRUE, acl, FALSE) ||
        !SetSecurityDescriptorControl(&descriptor_, SE_DACL_PROTECTED,
                                      SE_DACL_PROTECTED)) {
      return a11::internal::WindowsError("Create file security descriptor");
    }
    attributes_.nLength = sizeof(attributes_);
    attributes_.lpSecurityDescriptor = &descriptor_;
    return absl::OkStatus();
  }

  static DWORD Rights(unsigned mode) {
    DWORD rights = 0;
    if ((mode & 4U) != 0) {
      rights |= FILE_GENERIC_READ;
    }
    if ((mode & 2U) != 0) {
      rights |= FILE_GENERIC_WRITE | DELETE;
    }
    if ((mode & 1U) != 0) {
      rights |= FILE_GENERIC_EXECUTE;
    }
    return rights;
  }

  static absl::Status ReadToken(HANDLE token, TOKEN_INFORMATION_CLASS kind,
                                std::vector<std::byte>* absl_nonnull storage) {
    DWORD size = 0;
    GetTokenInformation(token, kind, nullptr, 0, &size);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
      return a11::internal::WindowsError("Size file creator identity");
    }
    storage->resize(size);
    if (!GetTokenInformation(token, kind, storage->data(), size, &size)) {
      return a11::internal::WindowsError("Read file creator identity");
    }
    return absl::OkStatus();
  }

  unsigned permissions_ = 0;
  std::vector<std::byte> user_;
  std::vector<std::byte> group_;
  std::vector<std::byte> acl_;
  std::array<DWORD, SECURITY_MAX_SID_SIZE / sizeof(DWORD)> world_{};
  SECURITY_DESCRIPTOR descriptor_{};
  SECURITY_ATTRIBUTES attributes_{};
};
}  // namespace a11::io::internal

#endif  // A11_IO_INTERNAL_WINDOWS_SECURITY_H_
