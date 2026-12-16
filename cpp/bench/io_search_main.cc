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
#include <cstdio>
#include <string>
#include <vector>

#include <absl/strings/numbers.h>

#include "bench/io_search_suites.h"
#include "bench/search_perf_suites.h"

int main(int argc, char** argv) {
  double scale = 1;
  std::string json;
  std::vector<std::string> chosen;
  for (int i = 1; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (flag == "--scale" && i + 1 < argc) {
      if (!absl::SimpleAtod(argv[++i], &scale) || scale <= 0) {
        return 2;
      }
    } else if (flag == "--suite" && i + 1 < argc) {
      chosen.emplace_back(argv[++i]);
    } else if (flag == "--json" && i + 1 < argc) {
      json = argv[++i];
    } else {
      std::fprintf(stderr,
                   "a11_bench [--suite io|search|search_files|search_scan] "
                   "[--scale N] "
                   "[--json PATH]\n");
      return 2;
    }
  }
  a11::bench::Recorder recorder;
  for (const auto& [name, run] : std::vector<
           std::pair<std::string, void (*)(a11::bench::Recorder&, double)>>{
           {"io", a11::bench::IoSuite},
#if !defined(A11_BENCH_IO_ONLY)
           {"search", a11::bench::SearchSuite},
           {"search_files", a11::bench::SearchFilesSuite},
           {"search_scan", a11::bench::SearchScanSuite},
#endif
       }) {
    if (chosen.empty() ||
        std::find(chosen.begin(), chosen.end(), name) != chosen.end()) {
      run(recorder, scale);
      recorder.PrintTable(name);
    }
  }
  return json.empty() || recorder.WriteJson(json) ? 0 : 1;
}
