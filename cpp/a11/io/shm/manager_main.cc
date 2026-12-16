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

#include <absl/log/log.h>
#include <absl/strings/numbers.h>

#include "a11/io/shm/manager.h"

int main(int argc, char** argv) {
  a11::io::SharedMemoryManagerOptions options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (flag == "--socket" && i + 1 < argc) {
      options.endpoint = argv[++i];
    } else if (flag == "--max-bytes" && i + 1 < argc) {
      if (!absl::SimpleAtoi(argv[++i], &options.max_bytes)) {
        return 2;
      }
    } else if (flag == "--idle-ms" && i + 1 < argc) {
      std::int64_t millis = 0;
      if (!absl::SimpleAtoi(argv[++i], &millis)) {
        return 2;
      }
      options.idle_timeout = absl::Milliseconds(millis);
    } else {
      LOG(ERROR) << "Usage: a11-shm-manager --socket PRIVATE_DIR/socket "
                    "[--max-bytes N] [--idle-ms N]";
      return 2;
    }
  }
  const auto status = a11::io::RunSharedMemoryManager(options);
  if (!status.ok()) {
    LOG(ERROR) << status;
    return 1;
  }
  return 0;
}
