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

#ifndef A11_SQL_IDENTIFIER_H_
#define A11_SQL_IDENTIFIER_H_

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>

namespace a11::sql {

enum class Dialect : uint8_t;

// A single validated SQL identifier component (e.g. a table, column, schema, or
// index name). Quoting uses double quotes with doubled-quote escaping, which is
// standard SQL and valid for both SQLite and PostgreSQL.
//
// Note: A valid quoted identifier prevents SQL syntax injection, but does NOT
// establish authorization to access a given schema object.
class Identifier final {
 public:
  static constexpr size_t kMaxLength = 128;

  static absl::StatusOr<Identifier> Create(std::string_view name) {
    if (name.empty()) {
      return absl::InvalidArgumentError("SQL identifier must not be empty");
    }
    if (name.size() > kMaxLength) {
      return absl::InvalidArgumentError(
          "SQL identifier exceeds maximum length");
    }
    for (char ch_raw : name) {
      const unsigned char ch = static_cast<unsigned char>(ch_raw);
      if (ch == 0) {
        return absl::InvalidArgumentError(
            "SQL identifier must not contain embedded NUL bytes");
      }
      if (ch < 0x20 || ch == 0x7f) {
        return absl::InvalidArgumentError(
            "SQL identifier must not contain ASCII control characters");
      }
    }
    return Identifier(std::string(name));
  }

  [[nodiscard]] const std::string& name() const noexcept { return name_; }
  [[nodiscard]] std::string_view view() const noexcept { return name_; }

  // Quotes this single component for SQLite or PostgreSQL, preserving literal
  // dots and escaping any embedded double-quote characters.
  [[nodiscard]] std::string Quote() const {
    std::string out;
    out.reserve(name_.size() + 2);
    out.push_back('"');
    for (char ch : name_) {
      if (ch == '"') {
        out.push_back('"');
      }
      out.push_back(ch);
    }
    out.push_back('"');
    return out;
  }

  [[nodiscard]] bool operator==(const Identifier& other) const noexcept {
    return name_ == other.name_;
  }

 private:
  explicit Identifier(std::string name) : name_(std::move(name)) {}
  std::string name_;
};

// Component-wise qualified SQL identifier (e.g. schema.table or table.column).
// Preserves the distinction between a literal dot inside one Identifier and
// multi-component qualification ("a.b" vs "a"."b").
class QualifiedIdentifier final {
 public:
  static constexpr size_t kMaxComponents = 4;

  static absl::StatusOr<QualifiedIdentifier> Create(
      std::vector<Identifier> parts) {
    if (parts.empty()) {
      return absl::InvalidArgumentError(
          "Qualified SQL identifier requires at least one component");
    }
    if (parts.size() > kMaxComponents) {
      return absl::InvalidArgumentError(
          "Qualified SQL identifier exceeds maximum component depth");
    }
    return QualifiedIdentifier(std::move(parts));
  }

  static absl::StatusOr<QualifiedIdentifier> FromNames(
      std::initializer_list<std::string_view> names) {
    if (names.size() == 0) {
      return absl::InvalidArgumentError(
          "Qualified SQL identifier requires at least one component");
    }
    if (names.size() > kMaxComponents) {
      return absl::InvalidArgumentError(
          "Qualified SQL identifier exceeds maximum component depth");
    }
    std::vector<Identifier> parts;
    parts.reserve(names.size());
    for (std::string_view n : names) {
      auto id = Identifier::Create(n);
      if (!id.ok()) {
        return id.status();
      }
      parts.push_back(std::move(*id));
    }
    return QualifiedIdentifier(std::move(parts));
  }

  explicit QualifiedIdentifier(Identifier single) {
    parts_.push_back(std::move(single));
  }

  [[nodiscard]] const std::vector<Identifier>& parts() const noexcept {
    return parts_;
  }

  [[nodiscard]] std::string Quote() const {
    std::string out;
    for (size_t i = 0; i < parts_.size(); ++i) {
      if (i > 0) {
        out.push_back('.');
      }
      out.append(parts_[i].Quote());
    }
    return out;
  }

  [[nodiscard]] bool operator==(
      const QualifiedIdentifier& other) const noexcept {
    return parts_ == other.parts_;
  }

 private:
  explicit QualifiedIdentifier(std::vector<Identifier> parts)
      : parts_(std::move(parts)) {}
  std::vector<Identifier> parts_;
};

// Convenience factories.
inline absl::StatusOr<Identifier> Id(std::string_view name) {
  return Identifier::Create(name);
}

inline absl::StatusOr<QualifiedIdentifier> QualifiedId(
    std::initializer_list<std::string_view> names) {
  return QualifiedIdentifier::FromNames(names);
}

}  // namespace a11::sql

#endif  // A11_SQL_IDENTIFIER_H_
