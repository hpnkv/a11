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

"""Gateway configuration independent of its invocation method.

Embedded gateways, tests, and the CLI share this plain value instead of
depending on argparse-specific attributes.

Flags are positive here. The negation belongs to argparse, where ``--no-x``
reads naturally on a command line; a config object that has to be read as
``not no_shell_tools`` does not.
"""

from __future__ import annotations

import argparse
import dataclasses
import pathlib
import sys

from a11.gateway import conversations
from a11.sdk.llm_context.config import LlmContextServices


def _is_mobile_platform() -> bool:
    return sys.platform in ("ios", "android")

#: Default address for the gateway and its clients.
DEFAULT_HOST = "127.0.0.1"
DEFAULT_A11_PORT = 8011
DEFAULT_PATH = "/a11"
DEFAULT_GATEWAY_URL = f"ws://{DEFAULT_HOST}:{DEFAULT_A11_PORT}{DEFAULT_PATH}"


@dataclasses.dataclass(frozen=True)
class GatewayConfig:
    """Everything a gateway needs to be built and served."""

    host: str = DEFAULT_HOST
    a11_port: int = DEFAULT_A11_PORT
    path: str = DEFAULT_PATH
    conversation_store_root: pathlib.Path = dataclasses.field(
        default_factory=conversations.default_root
    )
    #: Serve ``run_command`` for coding gateways, or ``shell_*`` without one.
    shell_tools: bool = dataclasses.field(
        default_factory=lambda: not _is_mobile_platform()
    )
    #: Serve the sandboxed coding workspace, file, command, and agent actions.
    coding_tools: bool = True
    coding_cwd: str = "."
    coding_add_dirs: tuple[str, ...] = ()
    coding_approval: str = "auto"
    coding_sandbox: str = "workspace-write"
    #: Keep the older coding-agent Flow wrapper independently selectable.
    #: Modern flow_run/flow_actions/flow_check use flow_tools below.
    coding_flow_tools: bool = True
    #: Serve ``flow_actions``, ``flow_check`` and ``flow_run``, which let a
    #: caller compose the gateway's other actions into one step.
    flow_tools: bool = True
    #: Serve ``list_audio_inputs`` and ``capture_audio``.
    audio_capture: bool = dataclasses.field(
        default_factory=lambda: not _is_mobile_platform()
    )
    #: Serve ``capture_transcription`` and ``transcribe_audio``.
    speech_recognition: bool = True
    #: Default LLM context header and receiving-host dependencies.
    llm_context_config: str | None = None
    llm_context_services: LlmContextServices | None = None

    @property
    def url(self) -> str:
        """The ``ws://`` URL this configuration serves on."""
        return f"ws://{self.host}:{self.a11_port}{self.path}"

    @classmethod
    def from_args(cls, args: argparse.Namespace) -> GatewayConfig:
        """Build a configuration from parsed CLI arguments.

        Reads the ``no_*`` flags argparse produces and flips them, so the
        double negative stops at this boundary.
        """
        return cls(
            llm_context_config=getattr(args, "llm_context_config", None),
            host=getattr(args, "host", DEFAULT_HOST),
            a11_port=getattr(args, "a11_port", DEFAULT_A11_PORT),
            conversation_store_root=getattr(
                args, "conversation_store_root", conversations.default_root()
            ),
            shell_tools=not getattr(args, "no_shell_tools", False),
            coding_tools=not getattr(args, "no_coding_tools", False),
            coding_cwd=getattr(args, "coding_cwd", "."),
            coding_add_dirs=tuple(getattr(args, "coding_add_dir", ()) or ()),
            coding_approval=getattr(args, "coding_approval", "auto"),
            coding_sandbox=getattr(args, "coding_sandbox", "workspace-write"),
            flow_tools=not getattr(args, "no_flow_tools", False),
            audio_capture=not getattr(args, "no_audio_capture", False),
            speech_recognition=not getattr(
                args, "no_speech_recognition", False
            ),
        )

    @classmethod
    def mobile_defaults(
        cls,
        workspace_root: str | pathlib.Path,
        *,
        audio_capture: bool = False,
        speech_recognition: bool = True,
    ) -> GatewayConfig:
        """Build a mobile-scoped configuration for embedded iOS/Android hosts.

        Disables local shell registration, scopes coding tools to
        ``workspace_root``, keeps file speech recognition independent of
        microphone capture, and stores conversations under app-private storage.
        """
        root = pathlib.Path(workspace_root)
        return cls(
            conversation_store_root=root / "conversations",
            shell_tools=False,
            coding_tools=True,
            coding_cwd=str(root),
            coding_sandbox="workspace-write",
            flow_tools=True,
            audio_capture=audio_capture,
            speech_recognition=speech_recognition,
        )


__all__ = [
    "DEFAULT_A11_PORT",
    "DEFAULT_GATEWAY_URL",
    "DEFAULT_HOST",
    "DEFAULT_PATH",
    "GatewayConfig",
]
