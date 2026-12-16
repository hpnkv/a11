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

#if defined(A11_FLOW_LANG_ONLY)
#include "a11/flow/catalogue.h"
#include "a11/flow/discover.h"

int main() {
  std::vector<a11::flow::catalogue::ActionInfo> actions(128);
  for (size_t i = 0; i < actions.size(); ++i) {
    actions[i].name = "action" + std::to_string(i);
  }
  auto known = a11::flow::catalogue::Catalogue::Of(std::move(actions));
  if (known.Action("action127") == nullptr) {
    return 1;
  }
  auto found = a11::flow::discover::DiscoverInSource(
      "schema = ActionSchema(name=\"local\", outputs={})\n", "input.py",
      a11::flow::discover::Language::kPython);
  return found.Action("local") == nullptr ? 2 : 0;
}
#else
#include <cstring>

#include "a11/io/read_all.h"
#include "a11/io/read_buffer.h"
#include "a11/search/sorted_table.h"

int main() {
  using Names = a11::search::SortedTable<std::string, unsigned, std::less<>>;
  const auto names = Names::Build({{"read", 1}, {"write", 2}});
  if (names.Equal(std::string_view("read")).size() != 1) {
    return 1;
  }
  a11::io::ReadBuffer buffer;
  auto writable = buffer.Prepare(4);
  std::memcpy(writable.data(), "data", 4);
  if (!buffer.Commit(4).ok()) {
    return 2;
  }
  auto input = buffer.bytes();
  auto read = a11::io::ReadAll(
      [&](std::span<char> destination) -> absl::StatusOr<size_t> {
        const auto n = std::min(input.size(), destination.size());
        std::memcpy(destination.data(), input.data(), n);
        input.remove_prefix(n);
        return n;
      },
      {.max_bytes = 4, .expected_bytes = 4});
  return read.ok() && *read == "data" ? 0 : 3;
}
#endif
