# Copyright 2026 The A11 Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import unittest

from bench.harness import current_rss_bytes
from bench.peer import ServerCost


class MeasurementTest(unittest.TestCase):
    def test_large_counter_origins_preserve_small_elapsed_values(self):
        origin = 2**60
        cost = ServerCost(
            {"monotonic_ns": origin, "cpu_ns": origin},
            {"monotonic_ns": origin + 1_000_000, "cpu_ns": origin + 1234},
        ).metrics(2)
        self.assertAlmostEqual(cost["server_cpu_us_per_op"], 0.617)
        self.assertAlmostEqual(cost["server_cores_busy"], 0.001234)

    def test_resident_memory_observes_a_live_touched_allocation(self):
        before = current_rss_bytes()
        self.assertGreater(before, 0)
        allocation = bytearray(32 * 1024 * 1024)
        for offset in range(0, len(allocation), 4096):
            allocation[offset] = 1
        after = current_rss_bytes()
        self.assertGreater(after, before + 16 * 1024 * 1024)


if __name__ == "__main__":
    unittest.main()
