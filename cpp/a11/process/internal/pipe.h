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
#include "a11/factory.h"

namespace a11::process::internal {

/// A libuv-owned pipe or terminal endpoint. Create/CreateUnique consumes the
/// descriptor, including on errors. Descriptor release follows the uv close
/// callback, preventing reuse while an old watcher remains registered.
class Pipe final : public a11::Factory<Pipe> {
  friend class a11::Factory<Pipe>;

 public:
  ~Pipe();
  Pipe(const Pipe&) = delete;
  Pipe& operator=(const Pipe&) = delete;
  Future<std::string> Read(size_t max_bytes = 64 * 1024);
  Task Write(std::string bytes);
  Task Close();

 private:
  struct State;
  Pipe(int descriptor, bool readable);
  absl::Status Initialize();
  std::shared_ptr<State> state_;
  int descriptor_ = -1;
  bool readable_ = false;
};

}  // namespace a11::process::internal
#endif  // A11_PROCESS_INTERNAL_PIPE_H_
