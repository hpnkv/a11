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

"""Raw-QUIC reverse tunnel client for zero-RTT relayed hosting."""

from a11._native import QuicTunnelClient, QuicTunnelClientOptions
from a11._native_protocol import attach_protocol


class _QuicTunnelClientProtocol:
    """Context-manager protocol for a QUIC tunnel client (``close`` on exit)."""

    def __enter__(self) -> "QuicTunnelClient":
        return self

    def __exit__(self, exc_type, exc, traceback) -> None:
        del exc_type, exc, traceback
        self.close()


attach_protocol(QuicTunnelClient, _QuicTunnelClientProtocol)

for _class in (QuicTunnelClient, QuicTunnelClientOptions):
    _class.__module__ = __name__

__all__ = ["QuicTunnelClient", "QuicTunnelClientOptions"]
