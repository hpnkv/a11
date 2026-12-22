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

"""Describe one conversational turn through the Google Antigravity SDK."""

import enum
from typing import Any, ClassVar, Literal

from pydantic import BaseModel, Field

import a11
from a11.data import serial_tags
from a11.sdk.llm import Interaction, InteractionAdapter, LlmHeaders, Role
from a11.sdk.llm_context.config import LLM_CONTEXT_HEADERS
from a11.status import Status, StatusCode


class AntigravityHeaders(enum.StrEnum):
    """Headers this provider reads beyond the shared `LlmHeaders`."""

    SYSTEM_PRESET = "x-a11-antigravity-system-preset"


#: `AntigravityHeaders.SYSTEM_PRESET` value that keeps Antigravity's templated
#: system instructions and appends the interaction's system instructions.
ANTIGRAVITY_TEMPLATED_PRESET = "templated"

#: `AntigravityHeaders.SYSTEM_PRESET` value that replaces Antigravity's built-in
#: system instructions completely with the interaction's system instructions.
ANTIGRAVITY_CUSTOM_PRESET = "custom"

DEFAULT_MODEL = "gemini-4-hydrogen"
CONVERSATION_ID_METADATA_KEY = "conversation_id"
SAVE_DIR_METADATA_KEY = "save_dir"

RuntimeMode = Literal["auto", "acp", "local", "vertex", "litert", "openai"]
AcpMode = Literal["default", "accept-edits", "auto", "plan"]
BuiltinToolPreset = Literal[
    "default", "read_only", "nondestructive", "minimal", "file_tools"
]
BuiltinToolName = Literal[
    "view_file",
    "create_file",
    "edit_file",
    "run_command",
    "invoke_subagent",
    "run_workflow",
    "generate_image",
    "search_web",
    "read_url_content",
    "schedule",
    "finish",
    "ask_question",
    "list_directory",
    "search_directory",
    "find_file",
]
ThinkingLevel = Literal["minimal", "low", "medium", "high", "xhigh"]
ServiceTier = Literal["standard", "priority", "flex"]
AgentBehavior = Literal["autonomous", "interactive", "minimal"]
PermissionMode = Literal["deny_all", "allow_all", "workspace_only", "auto"]
SessionContinuationMode = Literal["resume", "create_or_resume", "create_only"]
LiteRTBackend = Literal["cpu", "gpu", "npu"]


class AntigravityRunCommandConfig(BaseModel):
    """Execution controls for Antigravity's built-in `run_command` tool."""

    enable_daemons: bool = Field(
        default=False,
        description="Allow long-running background daemon commands.",
        exclude_if=lambda x: not x,
    )
    timeout_seconds: float | None = Field(
        default=None,
        description="Per-command timeout in seconds.",
        exclude_if=lambda x: x is None,
    )
    enable_sandbox: bool = Field(
        default=False,
        description="Run commands inside the OS-level command sandbox.",
        exclude_if=lambda x: not x,
    )


class AntigravityBudgetConfig(BaseModel):
    """Call and token budget limits enforced by the Antigravity harness."""

    max_model_calls: int | None = Field(
        default=None,
        ge=1,
        description="Maximum model calls allowed.",
        exclude_if=lambda x: x is None,
    )
    max_tool_calls: int | None = Field(
        default=None,
        ge=1,
        description="Maximum tool calls allowed.",
        exclude_if=lambda x: x is None,
    )
    max_input_tokens: int | None = Field(
        default=None,
        ge=1,
        description="Maximum net uncached input tokens.",
        exclude_if=lambda x: x is None,
    )
    max_output_tokens: int | None = Field(
        default=None,
        ge=1,
        description="Maximum generated output tokens.",
        exclude_if=lambda x: x is None,
    )
    max_total_tokens: int | None = Field(
        default=None,
        ge=1,
        description="Maximum total tokens across input and output.",
        exclude_if=lambda x: x is None,
    )
    scope: Literal["LIFETIME", "FORWARD_LOOKING"] = Field(
        default="LIFETIME",
        description="Whether limits apply across the full session or forward.",
        exclude_if=lambda x: x == "LIFETIME",
    )


class AntigravityRetryConfig(BaseModel):
    """Retry and backoff controls for Antigravity API and output loops."""

    benchmark: bool = Field(
        default=False,
        description="Use `RetryConfig.benchmark()` high-resilience retries.",
        exclude_if=lambda x: not x,
    )
    api_max_retries: int | None = Field(
        default=None,
        ge=0,
        description="Maximum retries for transient model API failures.",
        exclude_if=lambda x: x is None,
    )
    api_initial_sleep_duration_ms: int | None = Field(
        default=None,
        ge=0,
        description="Initial exponential backoff delay in milliseconds.",
        exclude_if=lambda x: x is None,
    )
    api_exponential_multiplier: float | None = Field(
        default=None,
        gt=0,
        description="Backoff multiplier between retries.",
        exclude_if=lambda x: x is None,
    )
    api_jitter_range: float | None = Field(
        default=None,
        ge=0,
        description="Random jitter range applied to backoff sleeps.",
        exclude_if=lambda x: x is None,
    )
    output_max_retries: int | None = Field(
        default=None,
        ge=0,
        description="Retries for malformed tool calls or schema failures.",
        exclude_if=lambda x: x is None,
    )


class AntigravityInlineSkill(BaseModel):
    """In-memory Antigravity skill definition."""

    name: str
    description: str
    content: str
    allowed_tools: list[str] = Field(
        default_factory=list, exclude_if=lambda x: not x
    )
    dependent_tools: list[str] = Field(
        default_factory=list, exclude_if=lambda x: not x
    )
    dependent_skills: list[str] = Field(
        default_factory=list, exclude_if=lambda x: not x
    )
    metadata: dict[str, str] = Field(
        default_factory=dict, exclude_if=lambda x: not x
    )


class AntigravityMcpServer(BaseModel):
    """External MCP server attached to the Antigravity harness."""

    type: Literal["stdio", "http"] = Field(
        default="stdio",
        description="Transport type: `'stdio'` subprocess or `'http'` URL.",
    )
    name: str = Field(
        description="Server identifier matching `[a-zA-Z0-9_-]+`."
    )
    command: str | None = Field(
        default=None,
        description="Executable for `stdio` MCP servers.",
        exclude_if=lambda x: x is None,
    )
    args: list[str] = Field(
        default_factory=list,
        description="Command arguments for `stdio` MCP servers.",
        exclude_if=lambda x: not x,
    )
    env: dict[str, str] | None = Field(
        default=None,
        description="Environment variables for `stdio` MCP servers.",
        exclude_if=lambda x: x is None,
    )
    url: str | None = Field(
        default=None,
        description="Streamable HTTP URL for `http` MCP servers.",
        exclude_if=lambda x: x is None,
    )
    headers: dict[str, str] | None = Field(
        default=None,
        description="HTTP headers for `http` MCP servers.",
        exclude_if=lambda x: x is None,
    )
    timeout_seconds: int | None = Field(
        default=None,
        description="Connection and per-call timeout in seconds.",
        exclude_if=lambda x: x is None,
    )
    enabled_tools: list[str] | None = Field(
        default=None,
        description="Allowlist of MCP tools exposed from this server.",
        exclude_if=lambda x: x is None,
    )
    disabled_tools: list[str] | None = Field(
        default=None,
        description="Denylist of MCP tools hidden from this server.",
        exclude_if=lambda x: x is None,
    )
    force_all_tools_eager: bool = Field(
        default=False,
        description="Load all server tool schemas eagerly instead of lazily.",
        exclude_if=lambda x: not x,
    )


class AntigravitySubagent(BaseModel):
    """Static subagent definition registered with the Antigravity harness."""

    name: str
    description: str
    system_instructions: str | None = Field(
        default=None, exclude_if=lambda x: x is None
    )
    model: str | None = Field(default=None, exclude_if=lambda x: x is None)
    agent_behavior: AgentBehavior = Field(
        default="autonomous", exclude_if=lambda x: x == "autonomous"
    )
    enabled_tools: list[BuiltinToolName] | None = Field(
        default=None, exclude_if=lambda x: x is None
    )
    disabled_tools: list[BuiltinToolName] | None = Field(
        default=None, exclude_if=lambda x: x is None
    )
    allowed_subagents: list[str] | None = Field(
        default=None, exclude_if=lambda x: x is None
    )
    tools: list[str] = Field(default_factory=list, exclude_if=lambda x: not x)


class CreateAntigravitySessionConfig(BaseModel):
    """Parameters for one Google Antigravity SDK session.

    Maps onto `google.antigravity.LocalAgentConfig`, `LiteRTAgentConfig`, or
    `LocalOpenAIAgentConfig`. Registry-backed A11 actions arrive through the
    `tools` port and are registered as native custom tools with explicit JSON
    schemas; the fields here configure the Antigravity harness around them.
    """

    A11_SERIAL_TAG: ClassVar[str] = serial_tags.INTERACT_WITH_ANTIGRAVITY_CONFIG

    runtime: RuntimeMode = Field(
        default="auto",
        description=(
            "Execution target: `'auto'` uses `'local'` when an API key or base"
            " URL is supplied and `'acp'` (`agy acp` with cached Antigravity"
            " login) otherwise; `'acp'` runs `agy acp`; `'local'` uses the"
            " Gemini Developer API; `'vertex'` uses Vertex AI; `'litert'` runs"
            " offline `.litertlm`; `'openai'` connects to a local server."
        ),
        exclude_if=lambda x: x == "auto",
    )
    cli_path: str = Field(
        default="agy",
        description="Path to the Antigravity CLI executable for `acp` mode.",
        exclude_if=lambda x: x == "agy",
    )
    acp_mode: AcpMode | None = Field(
        default=None,
        description=(
            "ACP session mode (`default`, `accept-edits`, `auto`, `plan`)."
        ),
        exclude_if=lambda x: x is None,
    )
    acp_agent: str | None = Field(
        default=None,
        description="Named agent passed via `agy acp --agent`.",
        exclude_if=lambda x: x is None,
    )
    acp_args: list[str] = Field(
        default_factory=list,
        description="Additional CLI flags passed to `agy acp`.",
        exclude_if=lambda x: not x,
    )
    sandbox: bool = Field(
        default=False,
        description="Enable terminal sandbox via `agy acp --sandbox`.",
        exclude_if=lambda x: not x,
    )
    add_dirs: list[str] = Field(
        default_factory=list,
        description="Extra workspace directories passed via `--add-dir`.",
        exclude_if=lambda x: not x,
    )
    preset: Literal["lightweight", "eval"] | None = Field(
        default=None,
        description="Optional fluent SDK config preset to apply.",
        exclude_if=lambda x: x is None,
    )
    thinking_level: ThinkingLevel | None = Field(
        default=None,
        description="Reasoning depth for thinking-capable Gemini models.",
        exclude_if=lambda x: x is None,
    )
    service_tier: ServiceTier | None = Field(
        default=None,
        description="Inference compute tier (`standard`, `priority`, `flex`).",
        exclude_if=lambda x: x is None,
    )
    max_output_tokens: int | None = Field(
        default=None,
        gt=0,
        description="Maximum generated output tokens per model call.",
        exclude_if=lambda x: x is None,
    )
    image_model: str | None = Field(
        default=None,
        description="Optional override for the image generation model target.",
        exclude_if=lambda x: x is None,
    )
    http_headers: dict[str, str] = Field(
        default_factory=dict,
        description="Additional HTTP headers sent to the model endpoint.",
        exclude_if=lambda x: not x,
    )
    builtin_tools: bool | BuiltinToolPreset | list[BuiltinToolName] = Field(
        default=False,
        description=(
            "Antigravity's built-in tools. `false` offers A11 actions alone;"
            " `true` or `'default'` offers the default toolset; a preset name"
            " (`read_only`, `nondestructive`, `minimal`, `file_tools`) or tool"
            " list selects a subset."
        ),
        exclude_if=lambda x: x is False,
    )
    disabled_tools: list[BuiltinToolName] = Field(
        default_factory=list,
        description="Built-in tools removed from the active toolset.",
        exclude_if=lambda x: not x,
    )
    agent_behavior: AgentBehavior = Field(
        default="autonomous",
        description="Agent harness behavior mode.",
        exclude_if=lambda x: x == "autonomous",
    )
    permission_mode: PermissionMode = Field(
        default="deny_all",
        description=(
            "Unattended policy posture: `'deny_all'` permits only A11 actions"
            " and `allowed_tools`; `'workspace_only'` confines edits/commands"
            " to workspaces; `'auto'` runs automated safety assessment;"
            " `'allow_all'` permits all active tools except `disallowed_tools`."
        ),
        exclude_if=lambda x: x == "deny_all",
    )
    allowed_tools: list[str] = Field(
        default_factory=list,
        description="Additional tool names explicitly permitted by policy.",
        exclude_if=lambda x: not x,
    )
    disallowed_tools: list[str] = Field(
        default_factory=list,
        description="Tool names unconditionally denied by policy.",
        exclude_if=lambda x: not x,
    )
    enable_subagents: bool = Field(
        default=False,
        description="Enable Antigravity subagent delegation.",
        exclude_if=lambda x: not x,
    )
    max_subagent_depth: int | None = Field(
        default=None,
        ge=1,
        description="Maximum nesting depth for spawned subagents.",
        exclude_if=lambda x: x is None,
    )
    allowed_subagents: list[str] | None = Field(
        default=None,
        description="Allowlist of subagent type names.",
        exclude_if=lambda x: x is None,
    )
    run_command: AntigravityRunCommandConfig | None = Field(
        default=None,
        description="Timeout, daemon, and OS sandbox controls for commands.",
        exclude_if=lambda x: x is None,
    )
    tool_output_max_tokens: int | None = Field(
        default=None,
        ge=0,
        description="Token cap for built-in tool output truncation (0=off).",
        exclude_if=lambda x: x is None,
    )
    mcp_max_output_bytes: int | None = Field(
        default=None,
        gt=0,
        description="Byte cap for MCP tool outputs.",
        exclude_if=lambda x: x is None,
    )
    cwd: str | None = Field(
        default=None,
        description="Primary workspace directory for Antigravity tools.",
        exclude_if=lambda x: x is None,
    )
    workspaces: list[str] = Field(
        default_factory=list,
        description="Workspace directories exposed to the harness.",
        exclude_if=lambda x: not x,
    )
    env: dict[str, str] = Field(
        default_factory=dict,
        description="Environment overrides for the local harness subprocess.",
        exclude_if=lambda x: not x,
    )
    resume: str | None = Field(
        default=None,
        description=(
            "Antigravity `conversation_id` (>=32 chars) to resume. Read from"
            " the newest Antigravity interaction's metadata when omitted."
        ),
        exclude_if=lambda x: x is None,
    )
    session_continuation_mode: SessionContinuationMode | None = Field(
        default=None,
        description="Session persistence mode (`resume`, `create_or_resume`).",
        exclude_if=lambda x: x is None,
    )
    save_dir: str | None = Field(
        default=None,
        description="Directory where Antigravity stores session trajectories.",
        exclude_if=lambda x: x is None,
    )
    app_data_dir: str | None = Field(
        default=None,
        description="Absolute directory overriding `~/.gemini/antigravity`.",
        exclude_if=lambda x: x is None,
    )
    response_schema: dict[str, Any] | None = Field(
        default=None,
        description="JSON Schema enforced on structured output via `finish`.",
        exclude_if=lambda x: x is None,
    )
    compaction_token_threshold: int | None = Field(
        default=None,
        gt=0,
        description="Token ceiling triggering Antigravity context compaction.",
        exclude_if=lambda x: x is None,
    )
    budget: AntigravityBudgetConfig | None = Field(
        default=None,
        description="Call and token execution budget limits.",
        exclude_if=lambda x: x is None,
    )
    retry: AntigravityRetryConfig | None = Field(
        default=None,
        description="Model API and structured-output retry settings.",
        exclude_if=lambda x: x is None,
    )
    skills_paths: list[str] = Field(
        default_factory=list,
        description="Directories containing `SKILL.md` definitions.",
        exclude_if=lambda x: not x,
    )
    inline_skills: list[AntigravityInlineSkill] = Field(
        default_factory=list,
        description="In-memory skill definitions.",
        exclude_if=lambda x: not x,
    )
    mcp_servers: list[AntigravityMcpServer] = Field(
        default_factory=list,
        description="External MCP servers connected to the harness.",
        exclude_if=lambda x: not x,
    )
    subagents: list[AntigravitySubagent] = Field(
        default_factory=list,
        description="Static subagent definitions.",
        exclude_if=lambda x: not x,
    )
    project: str | None = Field(
        default=None,
        description="Google Cloud project ID for Vertex AI standard mode.",
        exclude_if=lambda x: x is None,
    )
    location: str | None = Field(
        default=None,
        description="Google Cloud region for Vertex AI standard mode.",
        exclude_if=lambda x: x is None,
    )
    litert_model_path: str | None = Field(
        default=None,
        description="Absolute path to a `.litertlm` checkpoint.",
        exclude_if=lambda x: x is None,
    )
    litert_backend: LiteRTBackend = Field(
        default="gpu",
        description="Hardware accelerator for LiteRT (`cpu`, `gpu`, `npu`).",
        exclude_if=lambda x: x == "gpu",
    )
    litert_enable_speculative_decoding: bool = Field(
        default=False,
        description="Enable multi-token speculative decoding on LiteRT.",
        exclude_if=lambda x: not x,
    )
    litert_cache_dir: str | None = Field(
        default=None,
        description="Writable cache directory for LiteRT compilation.",
        exclude_if=lambda x: x is None,
    )
    litert_audio_backend: LiteRTBackend | None = Field(
        default=None,
        description="Hardware accelerator override for LiteRT audio.",
        exclude_if=lambda x: x is None,
    )
    litert_vision_backend: LiteRTBackend | None = Field(
        default=None,
        description="Hardware accelerator override for LiteRT vision.",
        exclude_if=lambda x: x is None,
    )
    litert_port: int = Field(
        default=0,
        ge=0,
        description="Loopback port for LiteRT server (0 selects ephemeral).",
        exclude_if=lambda x: x == 0,
    )
    debug: bool = Field(
        default=False,
        description="Enable Antigravity SDK debug logging.",
        exclude_if=lambda x: not x,
    )


INTERACT_WITH_ANTIGRAVITY_SCHEMA = a11.ActionSchema(
    name="interact_with_antigravity",
    description=(
        "Drive a conversational turn through the Google Antigravity Python SDK"
        " agent harness."
    ),
    inputs={
        "interactions": a11.ActionPortSchema(
            "interactions",
            "application/json",
            typeinfo=Interaction,
            required=True,
        ),
        "tools": a11.ActionPortSchema(
            "tools",
            "application/json",
            typeinfo=dict,
            required=False,
        ),
        "config": a11.ActionPortSchema(
            "config",
            "application/json",
            unary=True,
            required=True,
            typeinfo=CreateAntigravitySessionConfig,
        ),
    },
    outputs={
        "usage_sources": a11.ActionPortSchema(
            "usage_sources",
            "application/json",
            typeinfo=dict,
            description="References to direct and nested usage producers.",
            required=False,
        ),
        "event_stream": a11.ActionPortSchema(
            "event_stream",
            "application/json",
            typeinfo=dict,
            required=False,
        ),
        "thoughts": a11.ActionPortSchema(
            "thoughts",
            "text/plain",
            required=False,
        ),
        "text_output": a11.ActionPortSchema(
            "text_output",
            "text/plain",
            required=False,
        ),
        "new_interactions": a11.ActionPortSchema(
            "new_interactions",
            "application/json",
            typeinfo=Interaction,
            required=True,
        ),
    },
    headers=a11.DEFAULT_ACTION_HEADERS
    | LLM_CONTEXT_HEADERS
    | {
        LlmHeaders.USAGE_TRACKING: a11.ActionHeaderSchema(
            LlmHeaders.USAGE_TRACKING,
            "Request dedicated usage streams with 'on'; inherited 'off'"
            " suppresses them.",
        ),
        LlmHeaders.API_KEY: a11.ActionHeaderSchema(
            LlmHeaders.API_KEY,
            "Gemini API key; optional in `acp` mode (reuses cached `agy`"
            " login) and defaults to GEMINI_API_KEY or GOOGLE_API_KEY.",
        ),
        LlmHeaders.BASE_URL: a11.ActionHeaderSchema(
            LlmHeaders.BASE_URL,
            "Model endpoint base URL override (required for `openai` runtime).",
        ),
        LlmHeaders.MODEL: a11.ActionHeaderSchema(
            LlmHeaders.MODEL, f"Model to run; defaults to {DEFAULT_MODEL}."
        ),
        LlmHeaders.ALLOWED_LLM_ACTIONS: a11.ActionHeaderSchema(
            LlmHeaders.ALLOWED_LLM_ACTIONS,
            "The allowed action (tool) name patterns, comma-separated.",
        ),
        AntigravityHeaders.SYSTEM_PRESET: a11.ActionHeaderSchema(
            AntigravityHeaders.SYSTEM_PRESET,
            f"Set to `{ANTIGRAVITY_TEMPLATED_PRESET}` to append instructions to"
            f" Antigravity's default prompt, or `{ANTIGRAVITY_CUSTOM_PRESET}`"
            " to replace it.",
        ),
    },
)


def _get_message_from_interaction(interaction: Interaction) -> dict[str, Any]:
    if not interaction.content or len(interaction.content) > 1:
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="Expected exactly one content item.",
        ).to_exception()

    return a11.from_chunk(interaction.content[0], obj_type=dict)


class AntigravityInteractionAdapter(InteractionAdapter):
    def __init__(self, interaction: Interaction):
        self._interaction = interaction

    @staticmethod
    def make_text_message_interaction(
        text: str, system_prompt: str = "", role: Role = Role.USER
    ) -> Interaction:
        if role == Role.SYSTEM:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="Antigravity takes system instructions separately.",
            ).to_exception()

        role_str = "assistant" if role == Role.ASSISTANT else "user"
        system_instructions = (
            [a11.to_chunk(system_prompt)] if system_prompt else []
        )
        return Interaction(
            role=role,
            content=[
                a11.to_chunk(
                    {
                        "role": role_str,
                        "content": [{"type": "text", "text": text}],
                    }
                )
            ],
            system_instructions=system_instructions,
        )

    def get_message_text(self) -> str:
        message = _get_message_from_interaction(self._interaction)
        content = message.get("content")
        if isinstance(content, str):
            return content
        if isinstance(content, list):
            return "".join(
                block["text"]
                for block in content
                if isinstance(block, dict)
                and isinstance(block.get("text"), str)
            )
        return ""


__all__ = [
    "ANTIGRAVITY_CUSTOM_PRESET",
    "ANTIGRAVITY_TEMPLATED_PRESET",
    "AntigravityBudgetConfig",
    "AntigravityHeaders",
    "AntigravityInlineSkill",
    "AntigravityInteractionAdapter",
    "AntigravityMcpServer",
    "AntigravityRetryConfig",
    "AntigravityRunCommandConfig",
    "AntigravitySubagent",
    "CONVERSATION_ID_METADATA_KEY",
    "CreateAntigravitySessionConfig",
    "DEFAULT_MODEL",
    "INTERACT_WITH_ANTIGRAVITY_SCHEMA",
    "SAVE_DIR_METADATA_KEY",
]
