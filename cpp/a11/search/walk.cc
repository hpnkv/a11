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

#include <absl/container/flat_hash_set.h>

#include "a11/exception_guard.h"
#include "a11/search/tree.h"

namespace a11::search {
WalkResult WalkTree(TreeProvider& provider, WalkVisitor visit,
                    const WalkOptions& options, IssueVisitor issue) {
  WalkResult result;
  if (options.max_depth == 0 || options.max_depth > 256) {
    result.status = absl::InvalidArgumentError("Tree depth must be 1..256");
    return result;
  }
  auto visitor =
      exception_guard::WrapNoexcept(std::move(visit), "tree walk visitor");
  auto issues =
      exception_guard::WrapNoexcept(std::move(issue), "tree walk issue");

  struct Frame {
    TreeEntry entry;
    std::string path;
    std::unique_ptr<TreeCursor> cursor;
  };

  std::vector<Frame> stack;
  absl::flat_hash_set<std::string> ancestry;
  auto check = [&] {
    if (!result.status.ok() || result.stopped) {
      return false;
    }
    result.status = options.control.Check();
    return result.status.ok();
  };
  auto report = [&](const TreeEntry& entry, std::string_view path,
                    absl::Status status) {
    ++result.issues;
    if (issues) {
      auto reported = issues({entry.identity, path, std::move(status), false});
      if (!reported.ok()) {
        result.status = std::move(reported);
      }
    }
  };
  auto enter = [&](TreeEntry entry, std::string path) {
    if (!check()) {
      return;
    }
    if (result.visited == options.max_entries) {
      result.status =
          absl::ResourceExhaustedError("Tree entry budget exhausted");
      return;
    }
    ++result.visited;
    if (visitor) {
      auto decision = visitor(entry, path);
      if (!decision.ok()) {
        result.status = decision.status();
        return;
      }
      if (*decision == WalkDecision::kStop) {
        result.stopped = true;
        return;
      }
      if (*decision == WalkDecision::kPrune) {
        return;
      }
    }
    if (entry.kind != EntryKind::kDirectory) {
      return;
    }
    if (stack.size() >= options.max_depth ||
        ancestry.find(entry.identity) != ancestry.end()) {
      report(entry, path,
             absl::ResourceExhaustedError("Tree depth or cycle bound reached"));
      return;
    }
    auto cursor = provider.Children(entry);
    if (!cursor.ok()) {
      report(entry, path, cursor.status());
      return;
    }
    if (*cursor == nullptr) {
      report(entry, path,
             absl::DataLossError("Provider returned null child cursor"));
      return;
    }
    ancestry.insert(entry.identity);
    stack.push_back({std::move(entry), std::move(path), std::move(*cursor)});
  };
  if (!check()) {
    return result;
  }
  auto root = provider.Root();
  if (!root.ok()) {
    result.status = root.status();
    return result;
  }
  std::string path =
      root->kind == EntryKind::kFile ? root->name : std::string{};
  enter(std::move(*root), std::move(path));
  while (!stack.empty() && check()) {
    auto next = stack.back().cursor->Next();
    if (!next.ok()) {
      report(stack.back().entry, stack.back().path, next.status());
    }
    if (!next.ok() || !*next) {
      ancestry.erase(stack.back().entry.identity);
      stack.pop_back();
      continue;
    }
    auto entry = std::move(**next);
    auto relative = stack.back().path.empty()
                        ? entry.name
                        : stack.back().path + "/" + entry.name;
    enter(std::move(entry), std::move(relative));
  }
  return result;
}
}  // namespace a11::search
