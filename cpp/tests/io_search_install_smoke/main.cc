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

#if defined(A11_IO_BYTES_ONLY)
#include "a11/io/bytes.h"

int main() {
  std::string bytes;
  a11::io::AppendBigEndian(bytes, std::uint32_t{0x61626364});
  if (bytes != "abcd" || !a11::io::IsAscii(bytes)) {
    return 1;
  }
  if (!a11::io::AppendPrefixed(bytes, "h", bytes)) {
    return 2;
  }
  return bytes == "abcdhabcd" ? 0 : 3;
}
#else
#include "a11/io/buffer.h"
#include "a11/io/source.h"
#ifndef A11_IO_ONLY
#include "a11/search/scan.h"
#endif
class Counter final : public a11::io::Sink {
 public:
  absl::StatusOr<size_t> Write(a11::io::Bytes bytes) override {
    return bytes.size();
  }
};

int main() {
  a11::io::MemorySource input("abc");
  Counter output;
  const auto copied = a11::io::Transfer(input, output);
  if (!copied.status.ok() || !copied.eof || copied.bytes_written != 3) {
    return 4;
  }
  if (a11::io::CountByte("a\nb\n", '\n') != 2) {
    return 1;
  }
  if (a11::io::FindAnyByte("abc", "xb") != 1 ||
      a11::io::FindAnyByte("abc", "xz") != a11::io::Bytes::npos) {
    return 5;
  }
#ifndef A11_IO_ONLY
  auto query = a11::search::Query::Compile(
      "needle", {.kind = a11::search::PatternKind::kLiteral});
  if (!query.ok()) {
    return 2;
  }
  auto result = a11::search::Scan("a needle\n", *query, {},
                                  {.mode = a11::search::ResultMode::kCount});
  if (!result.complete() || result.matches != 1) {
    return 3;
  }
#endif
  return 0;
}

#endif
