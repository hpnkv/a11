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

#include <algorithm>
#include <utility>

#include <absl/status/status_macros.h>
#include <absl/strings/match.h>

#include "a11/search/internal/tree_search.h"
#include "a11/search/tree.h"

namespace a11::search {
namespace {
struct IgnoreRule {
  Glob glob;
  bool negate = false;
  bool directories_only = false;
};

struct IgnoreScope {
  std::string base;
  std::vector<IgnoreRule> rules;
};

absl::StatusOr<std::optional<IgnoreRule>> ParseRule(io::Bytes line) {
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  while (!line.empty() && line.back() == ' ') {
    size_t slashes = 0, i = line.size() - 1;
    while (i != 0 && line[i - 1] == '\\') {
      ++slashes;
      --i;
    }
    if (slashes % 2 != 0) {
      break;
    }
    line.remove_suffix(1);
  }
  if (line.empty() || line.front() == '#') {
    return std::nullopt;
  }
  const bool negate = line.front() == '!';
  if (negate) {
    line.remove_prefix(1);
  }
  if (line.empty()) {
    return std::nullopt;
  }
  const bool directory = line.back() == '/';
  if (directory) {
    line.remove_suffix(1);
  }
  const bool anchored = !line.empty() && line.front() == '/';
  if (anchored) {
    line.remove_prefix(1);
  }
  const std::string pattern = !anchored && !absl::StrContains(line, '/')
                                  ? "**/" + std::string(line)
                                  : std::string(line);
  ABSL_ASSIGN_OR_RETURN(auto glob, Glob::Compile(pattern));
  return IgnoreRule{std::move(glob), negate, directory};
}

bool Under(std::string_view path, std::string_view base) {
  return base.empty() || (path.size() > base.size() && path.starts_with(base) &&
                          path[base.size()] == '/');
}
}  // namespace

absl::StatusOr<TreeFilter> NativeFileFilter(TreeProvider& provider,
                                            FileSelection selection,
                                            io::Control control) {
  ABSL_ASSIGN_OR_RETURN(
      auto plan,
      internal::PrepareNativeFilter(provider, std::move(selection), control));
  return std::move(plan.select);
}

namespace internal {
absl::StatusOr<NativeFilterPlan> PrepareNativeFilter(TreeProvider& provider,
                                                     FileSelection selection,
                                                     io::Control control) {
  struct Policy {
    TreeProvider& provider;
    FileSelection options;
    io::Control control;
    std::vector<Glob> include, exclude;
    std::vector<std::shared_ptr<const IgnoreScope>> scopes;
    bool first_entry = true;
    std::string root_identity, root_path;

    absl::StatusOr<bool> Select(const TreeEntry& entry, std::string_view path) {
      const bool explicit_root =
          first_entry || (entry.identity == root_identity && path == root_path);
      if (first_entry) {
        root_identity = entry.identity;
        root_path = path;
        first_entry = false;
      }
      if (explicit_root) {
        scopes.clear();
      }
      while (!scopes.empty() && !Under(path, scopes.back()->base)) {
        scopes.pop_back();
      }
      if (!explicit_root && !path.empty()) {
        if (!options.hidden && !entry.name.empty() &&
            entry.name.front() == '.') {
          return false;
        }
        if (entry.kind == EntryKind::kDirectory && entry.name == ".git") {
          return false;
        }
      }
      for (const auto& glob : exclude) {
        if (glob.Matches(path)) {
          return false;
        }
      }
      bool ignored = false;
      for (const auto& scope : scopes) {
        const auto relative =
            scope->base.empty() ? path : path.substr(scope->base.size() + 1);
        for (const auto& rule : scope->rules) {
          if ((!rule.directories_only || entry.kind == EntryKind::kDirectory) &&
              rule.glob.Matches(relative)) {
            ignored = !rule.negate;
          }
        }
      }
      if (ignored) {
        return false;
      }
      if (entry.kind == EntryKind::kFile && !include.empty()) {
        bool selected = false;
        for (const auto& glob : include) {
          selected |= glob.Matches(path);
        }
        if (!selected) {
          return false;
        }
      }
      if (entry.kind == EntryKind::kDirectory && options.gitignore) {
        IgnoreScope scope{std::string(path), {}};
#if defined(_WIN32)
        constexpr std::string_view separator = "\\";
#else
        constexpr std::string_view separator = "/";
#endif
        TreeEntry ignore_entry{
            entry.identity.empty()
                ? ".gitignore"
                : entry.identity + std::string(separator) + ".gitignore",
            ".gitignore",
            EntryKind::kFile,
            {},
            {}};
        auto content = provider.OpenContent(ignore_entry);
        if (!content.ok()) {
          if (!absl::IsNotFound(content.status())) {
            return content.status();
          }
        } else {
          io::RecordOptions read_options;
          read_options.input.control = control;
          read_options.input.max_bytes = 1024 * 1024;
          read_options.max_record_bytes = 64 * 1024;
          const auto read = io::ForEachRecord(
              **content,
              [&](const io::Record& record) -> absl::StatusOr<bool> {
                ABSL_ASSIGN_OR_RETURN(auto rule, ParseRule(record.bytes));
                if (rule) {
                  scope.rules.push_back(std::move(*rule));
                }
                return true;
              },
              read_options);
          ABSL_RETURN_IF_ERROR(read.status);
        }
        scopes.push_back(std::make_shared<const IgnoreScope>(std::move(scope)));
      }
      return true;
    }
  };

  auto policy = std::make_shared<Policy>(Policy{
      provider, std::move(selection), control, {}, {}, {}, true, {}, {}});
  for (const auto& pattern : policy->options.include) {
    ABSL_ASSIGN_OR_RETURN(auto glob, Glob::Compile(pattern));
    policy->include.push_back(std::move(glob));
  }
  for (const auto& pattern : policy->options.exclude) {
    ABSL_ASSIGN_OR_RETURN(auto glob, Glob::Compile(pattern));
    policy->exclude.push_back(std::move(glob));
  }
  auto select = [policy](const TreeEntry& entry, std::string_view path) {
    return policy->Select(entry, path);
  };
  auto fork = [policy]() -> TreeFilter {
    // Forks share immutable inherited rules and own their depth-first stack.
    auto child = std::make_shared<Policy>(*policy);
    return [child](const TreeEntry& entry, std::string_view path) {
      return child->Select(entry, path);
    };
  };
  return NativeFilterPlan{std::move(select), std::move(fork)};
}

}  // namespace internal

TreeResult SearchFiles(std::string root, const Query& query, TreeVisitor visit,
                       const FilesystemOptions& options, IssueVisitor issue) {
  auto native = NativeTree(std::move(root));
  if (!native.ok()) {
    TreeResult result;
    result.status = native.status();
    result.stop = StopReason::kError;
    return result;
  }
  auto filter = internal::PrepareNativeFilter(
      **native,
      {options.hidden, options.gitignore, options.include, options.exclude},
      options.execution.scan.control);
  if (!filter.ok()) {
    TreeResult result;
    result.status = filter.status();
    result.stop = StopReason::kError;
    return result;
  }
  return internal::SearchTreeWithFork(
      **native, query, std::move(visit), options.execution,
      std::move(filter->select), std::move(issue), std::move(filter->fork));
}
}  // namespace a11::search
