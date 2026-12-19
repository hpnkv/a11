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

#ifndef A11_PROCESS_INTERNAL_PIPE_H_
#define A11_PROCESS_INTERNAL_PIPE_H_

#include <memory>
#include <string>

#include <absl/status/statusor.h>

#include "a11/concurrency/future.h"

namespace a11::process::internal {

/// A libuv-owned pipe or terminal endpoint. Adopt consumes the descriptor, including
/// errors. Descriptor release follows the uv close callback, preventing reuse
/// while an old watcher remains registered.
class Pipe {
 public:
  static absl::StatusOr<std::unique_ptr<Pipe>> Adopt(int descriptor,
                                                     bool readable);
  ~Pipe();
  Pipe(const Pipe&) = delete;
  Pipe& operator=(const Pipe&) = delete;
  Future<std::string> Read(size_t max_bytes = 64 * 1024);
  Task Write(std::string bytes);
  Task Close();

 private:
  struct State;
  explicit Pipe(std::shared_ptr<State> state);
  std::shared_ptr<State> state_;
};

}  // namespace a11::process::internal
#endif  // A11_PROCESS_INTERNAL_PIPE_H_
