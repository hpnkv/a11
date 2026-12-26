// Copyright 2026 The A11 Authors
// SPDX-License-Identifier: Apache-2.0

#ifndef A11_TESTS_REDIS_TEST_ENVIRONMENT_H_
#define A11_TESTS_REDIS_TEST_ENVIRONMENT_H_

#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "redis/client.h"

namespace a11::testing {

inline absl::StatusOr<std::shared_ptr<redis::Client>> ConnectRedisForTest(
    std::string client_name, absl::Duration command_timeout) {
  const char* configured = std::getenv("A11_TEST_REDIS_URL");
  const bool required = configured != nullptr && configured[0] != '\0';
  auto result = [&]() -> absl::StatusOr<std::shared_ptr<redis::Client>> {
    redis::ClientOptions options;
    if (required) {
      auto parsed = redis::ClientOptions::FromUrl(configured);
      if (!parsed.ok()) {
        return absl::InvalidArgumentError("Invalid A11_TEST_REDIS_URL");
      }
      options = std::move(*parsed);
    }
    options.client_name = std::move(client_name);
    options.connect_timeout = absl::Milliseconds(250);
    options.command_timeout = command_timeout;
    ABSL_ASSIGN_OR_RETURN(auto client,
                          redis::Client::CreateShared(std::move(options)));
    ABSL_RETURN_IF_ERROR(
        client->Ready().Await(absl::Now() + absl::Seconds(2)).status());
    return client;
  }();
  if (required && !result.ok()) {
    ADD_FAILURE() << "The required A11_TEST_REDIS_URL fixture failed";
    return absl::Status(result.status().code(),
                        "Required Redis fixture failed");
  }
  return result;
}

}  // namespace a11::testing

#endif  // A11_TESTS_REDIS_TEST_ENVIRONMENT_H_
