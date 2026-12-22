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

"""Drive one conversational turn through the Google Antigravity Python SDK.

`google.antigravity.Agent` runs the local Antigravity agent harness. A11
registry actions are registered as native custom tools via `ToolWithSchema` so
tool calls execute through A11's shared `execute_actions_from_interaction`
runner with consistent permissions, logs, statuses, and multimodal images.
"""

from __future__ import annotations

import base64
import binascii
import os
import traceback
import uuid
from typing import Any

import google.antigravity as ag
from absl import logging
from google.antigravity import hooks as ag_hooks
from google.antigravity import policy as ag_policy
from google.antigravity import types as ag_types
from google.antigravity.tools.tool_runner import ToolWithSchema
from pydantic_core import to_json

import a11
from a11.sdk import llm
from a11.sdk.acp import (
    ACP_SESSION_ID_METADATA_KEY,
    AcpClient,
    AcpTurnOptions,
    run_acp_turn,
)
from a11.sdk.anthropic.messages import Conversation, to_normalized
from a11.sdk.antigravity.interact_with_antigravity_schema import (
    ANTIGRAVITY_CUSTOM_PRESET,
    ANTIGRAVITY_TEMPLATED_PRESET,
    CONVERSATION_ID_METADATA_KEY,
    DEFAULT_MODEL,
    SAVE_DIR_METADATA_KEY,
    AntigravityHeaders,
    CreateAntigravitySessionConfig,
)
from a11.sdk.llm_context.runtime import (
    llm_context_handler,
    prepare_interaction_stream,
    prepare_messages,
)
from a11.sdk.llm_tools import runner
from a11.sdk.usage import UsageReporter, UsageScope
from a11.status import Status, StatusCode, StatusException

llm.register_interaction_normalizer(
    llm.Backend.ANTIGRAVITY,
    to_normalized,
    replay_metadata_keys=(
        ACP_SESSION_ID_METADATA_KEY,
        CONVERSATION_ID_METADATA_KEY,
        SAVE_DIR_METADATA_KEY,
        "antigravity_runtime",
        "stop_reason",
        "service_tier",
        "structured_output",
        "sandbox_status",
        "trajectory_usages",
    ),
)

_NATIVE_BACKENDS = (
    llm.Backend.ANTIGRAVITY,
    llm.Backend.CLAUDE,
    llm.Backend.CLAUDE_CODE,
)

_IMAGE_MIME_TYPES = frozenset(
    {"image/bmp", "image/jpeg", "image/png", "image/webp"}
)


def _new_agent(config: ag.AgentConfig) -> ag.Agent:
    """Create the Antigravity SDK `Agent` for one session."""
    return ag.Agent(config)


def _new_acp_client(*args: Any, **kwargs: Any) -> AcpClient:
    """Create the ACP client for one `agy acp` session."""
    return AcpClient(*args, **kwargs)


def _as_event(value: Any) -> dict[str, Any]:
    """Convert an SDK chunk, step, or result into a JSON-encodable dict."""
    kind = _snake_case(type(value).__name__)
    if hasattr(value, "model_dump"):
        dumped = value.model_dump(mode="json", exclude_none=True)
        if isinstance(dumped, dict):
            return {"type": kind, **dumped}
    return {"type": kind, "value": llm.stringify_content(value)}


def _snake_case(name: str) -> str:
    out: list[str] = []
    for index, ch in enumerate(name):
        if ch.isupper() and index:
            out.append("_")
        out.append(ch.lower())
    return "".join(out)


def _antigravity_status(exc: BaseException) -> Status:
    """Map Antigravity SDK exceptions onto A11 status codes."""
    if isinstance(exc, ag_types.AntigravityValidationError):
        return Status(code=StatusCode.INVALID_ARGUMENT, message=str(exc))
    if isinstance(exc, ag_types.AntigravityConnectionError):
        return Status(code=StatusCode.UNAVAILABLE, message=str(exc))
    if isinstance(exc, ag_types.AntigravityCancelledError):
        return Status(code=StatusCode.CANCELLED, message=str(exc))
    if isinstance(exc, ag_types.AntigravityExecutionError):
        return Status(code=StatusCode.INTERNAL, message=str(exc))
    return Status(code=StatusCode.INTERNAL, message=str(exc))


# --- tool bridge -------------------------------------------------------------


def _as_antigravity_tool_result(
    call_id: str,
    content: str,
    failure: str | None,
    images: list[llm.NormalizedPart],
) -> dict[str, Any]:
    """Pack one executed A11 action result for the Antigravity tool wrapper."""
    return {
        "call_id": call_id,
        "content": content,
        "failure": failure,
        "images": images,
    }


def _to_ag_image(part: llm.NormalizedPart) -> ag.Image | None:
    """Convert a normalized image part into an Antigravity `Image`."""
    if not part.data:
        return None
    mime_type = (part.mime_type or "image/png").split(";", 1)[0].strip().lower()
    if mime_type not in _IMAGE_MIME_TYPES:
        return None
    try:
        raw = base64.b64decode(part.data)
    except (binascii.Error, ValueError):
        return None
    return ag.Image(data=raw, mime_type=mime_type)


def _sdk_tool(
    action: a11.Action,
    registry: a11.ActionRegistry,
    definition: dict[str, Any],
    logs: dict[str, str],
    statuses: dict[str, Status],
) -> ToolWithSchema:
    """Wrap one A11 registry action as an Antigravity `ToolWithSchema`."""
    name = definition["name"]
    description = definition.get("description", "")
    schema = definition.get("input_schema") or {
        "type": "object",
        "properties": {},
    }

    async def run(**args: Any) -> Any:
        call_id = f"toolu_{uuid.uuid4().hex}"
        call = llm.ToolCall(name=name, id=call_id, params=dict(args or {}))
        holder = llm.Interaction(
            role=llm.Role.ASSISTANT,
            created_at_millis=a11.now().nanoseconds_since_epoch // 1000000,
        )
        rejected = await llm.add_tool_calls_to_interaction(
            [call], holder, registry
        )
        executed = await runner.execute_actions_from_interaction(
            holder, action, registry, rejected=rejected
        )
        logs.update(executed.logs)
        for cid in executed.outputs:
            statuses[cid] = executed.errors.get(cid, Status())
        results = await llm.build_tool_results(
            executed, _as_antigravity_tool_result, action=action
        )
        if not results:
            return ""
        first = results[0]
        if first["failure"] is not None:
            raise RuntimeError(first["failure"])
        media = [
            img
            for part in first["images"]
            if (img := _to_ag_image(part)) is not None
        ]
        if media:
            if first["content"]:
                return [first["content"], *media]
            return media if len(media) > 1 else media[0]
        return first["content"]

    run.__name__ = name
    run.__qualname__ = name
    run.__doc__ = description
    return ToolWithSchema(run, schema)


# --- config builders ---------------------------------------------------------


def _resolve_builtin_tools(
    config: CreateAntigravitySessionConfig,
) -> tuple[list[ag.BuiltinTools] | None, list[ag.BuiltinTools] | None]:
    """Return `(enabled_tools, disabled_tools)` for `CapabilitiesConfig`."""
    disabled = [ag.BuiltinTools(name) for name in config.disabled_tools]
    disabled_set = set(disabled)
    need_finish = (
        config.response_schema is not None
        and ag.BuiltinTools.FINISH not in disabled_set
    )
    need_subagents = (
        config.enable_subagents or bool(config.subagents)
    ) and ag.BuiltinTools.INVOKE_SUBAGENT not in disabled_set

    if config.builtin_tools is False:
        enabled: list[ag.BuiltinTools] = []
        if need_finish:
            enabled.append(ag.BuiltinTools.FINISH)
        if need_subagents:
            enabled.append(ag.BuiltinTools.INVOKE_SUBAGENT)
        return enabled, None

    if config.builtin_tools is True or config.builtin_tools == "default":
        if disabled:
            return None, disabled
        return None, None

    preset_map = {
        "read_only": ag.BuiltinTools.read_only,
        "nondestructive": ag.BuiltinTools.nondestructive,
        "minimal": ag.BuiltinTools.minimal,
        "file_tools": ag.BuiltinTools.file_tools,
    }
    if isinstance(config.builtin_tools, str):
        selected = list(preset_map[config.builtin_tools]())
    else:
        selected = [ag.BuiltinTools(name) for name in config.builtin_tools]

    enabled = [tool for tool in selected if tool not in disabled_set]
    if need_finish and ag.BuiltinTools.FINISH not in enabled:
        enabled.append(ag.BuiltinTools.FINISH)
    if need_subagents and ag.BuiltinTools.INVOKE_SUBAGENT not in enabled:
        enabled.append(ag.BuiltinTools.INVOKE_SUBAGENT)
    return enabled, None


def _build_capabilities(
    config: CreateAntigravitySessionConfig,
) -> ag.CapabilitiesConfig:
    enabled, disabled = _resolve_builtin_tools(config)
    kwargs: dict[str, Any] = {
        "enable_subagents": config.enable_subagents or bool(config.subagents),
        "agent_behavior": ag.AgentBehavior(config.agent_behavior),
    }
    if enabled is not None:
        kwargs["enabled_tools"] = enabled
    elif disabled is not None:
        kwargs["disabled_tools"] = disabled
    if config.max_subagent_depth is not None:
        kwargs["max_subagent_depth"] = config.max_subagent_depth
    if config.allowed_subagents is not None:
        kwargs["allowed_subagents"] = list(config.allowed_subagents)
    if config.run_command is not None:
        kwargs["run_command_config"] = ag_types.RunCommandConfig(
            enable_daemons=config.run_command.enable_daemons,
            timeout_seconds=config.run_command.timeout_seconds,
            enable_sandbox=config.run_command.enable_sandbox,
        )
    if config.tool_output_max_tokens is not None:
        kwargs["tool_output_truncation_config"] = ag.ToolOutputTruncationConfig(
            max_tokens=config.tool_output_max_tokens
        )
    if config.mcp_max_output_bytes is not None:
        kwargs["mcp_max_output_bytes"] = config.mcp_max_output_bytes
    return ag.CapabilitiesConfig(**kwargs)


def _build_policies(
    config: CreateAntigravitySessionConfig,
    custom_tool_names: list[str],
    workspaces: list[str],
) -> list[Any]:
    """Build deterministic unattended policies for the Antigravity harness."""
    rules: list[Any] = []
    if config.permission_mode == "allow_all":
        rules.append(ag_policy.allow_all())
    elif config.permission_mode == "workspace_only":
        rules.extend(ag_policy.workspace_only(workspaces or [os.getcwd()]))
        rules.append(ag_policy.allow_all())
    elif config.permission_mode == "auto":
        rules.append(ag_policy.auto())
        for name in custom_tool_names:
            rules.append(ag_policy.allow(name))
        if config.response_schema is not None:
            rules.append(ag_policy.allow(ag.BuiltinTools.FINISH.value))
    else:
        # deny_all: permit only A11-allowed custom tools and explicit allows.
        rules.append(ag_policy.deny_all())
        for name in custom_tool_names:
            rules.append(ag_policy.allow(name))
        if config.response_schema is not None:
            rules.append(ag_policy.allow(ag.BuiltinTools.FINISH.value))

    for name in config.allowed_tools:
        rules.append(ag_policy.allow(name))
    for name in config.disallowed_tools:
        rules.append(ag_policy.deny(name))
    return rules


def _build_system_instructions(
    system_prompt: str | None, preset: str | None
) -> str | ag.SystemInstructions | None:
    if not system_prompt:
        return None
    if preset == ANTIGRAVITY_CUSTOM_PRESET:
        return ag.CustomSystemInstructions(text=system_prompt)
    if preset == ANTIGRAVITY_TEMPLATED_PRESET:
        return ag.TemplatedSystemInstructions(
            sections=[ag.SystemInstructionSection(content=system_prompt)]
        )
    return system_prompt


def _build_mcp_servers(
    config: CreateAntigravitySessionConfig,
) -> list[ag_types.McpStdioServer | ag_types.McpStreamableHttpServer]:
    servers: list[Any] = []
    for server in config.mcp_servers:
        common: dict[str, Any] = {
            "name": server.name,
            "timeout_seconds": server.timeout_seconds,
            "enabled_tools": server.enabled_tools,
            "disabled_tools": server.disabled_tools,
            "force_all_tools_eager": server.force_all_tools_eager,
        }
        if server.type == "http":
            if not server.url:
                raise Status(
                    code=StatusCode.INVALID_ARGUMENT,
                    message=f"HTTP MCP server {server.name!r} requires `url`.",
                ).to_exception()
            servers.append(
                ag_types.McpStreamableHttpServer(
                    url=server.url, headers=server.headers, **common
                )
            )
        else:
            if not server.command:
                raise Status(
                    code=StatusCode.INVALID_ARGUMENT,
                    message=(
                        f"Stdio MCP server {server.name!r} requires `command`."
                    ),
                ).to_exception()
            servers.append(
                ag_types.McpStdioServer(
                    command=server.command,
                    args=list(server.args),
                    env=server.env,
                    **common,
                )
            )
    return servers


def _build_subagents(
    config: CreateAntigravitySessionConfig,
) -> list[ag_types.SubagentConfig]:
    subagents: list[ag_types.SubagentConfig] = []
    for sub in config.subagents:
        caps_kwargs: dict[str, Any] = {
            "agent_behavior": ag.AgentBehavior(sub.agent_behavior),
        }
        if sub.enabled_tools is not None:
            caps_kwargs["enabled_tools"] = [
                ag.BuiltinTools(t) for t in sub.enabled_tools
            ]
        elif sub.disabled_tools is not None:
            caps_kwargs["disabled_tools"] = [
                ag.BuiltinTools(t) for t in sub.disabled_tools
            ]
        if sub.allowed_subagents is not None:
            caps_kwargs["allowed_subagents"] = list(sub.allowed_subagents)
        subagents.append(
            ag_types.SubagentConfig(
                name=sub.name,
                description=sub.description,
                system_instructions=sub.system_instructions,
                capabilities=ag_types.SubagentCapabilities(**caps_kwargs),
                tools=list(sub.tools),
                model=sub.model,
            )
        )
    return subagents


def _build_retry_config(
    config: CreateAntigravitySessionConfig,
) -> ag.RetryConfig | None:
    if config.retry is None:
        return None
    if config.retry.benchmark:
        return ag.RetryConfig.benchmark()
    api_kwargs: dict[str, Any] = {}
    if config.retry.api_max_retries is not None:
        api_kwargs["max_retries"] = config.retry.api_max_retries
    if config.retry.api_initial_sleep_duration_ms is not None:
        api_kwargs["initial_sleep_duration_ms"] = (
            config.retry.api_initial_sleep_duration_ms
        )
    if config.retry.api_exponential_multiplier is not None:
        api_kwargs["exponential_multiplier"] = (
            config.retry.api_exponential_multiplier
        )
    if config.retry.api_jitter_range is not None:
        api_kwargs["jitter_range"] = config.retry.api_jitter_range
    api_retry = ag.ModelAPIRetryConfig(**api_kwargs) if api_kwargs else None
    output_retry = (
        ag.ModelOutputRetryConfig(max_retries=config.retry.output_max_retries)
        if config.retry.output_max_retries is not None
        else None
    )
    if api_retry is None and output_retry is None:
        return None
    return ag.RetryConfig(api_retry=api_retry, model_output_retry=output_retry)


def _build_gemini_model_options(
    config: CreateAntigravitySessionConfig,
) -> ag.GeminiModelOptions | None:
    kwargs: dict[str, Any] = {}
    if config.thinking_level is not None:
        kwargs["thinking_level"] = ag.ThinkingLevel(config.thinking_level)
    if config.service_tier is not None:
        kwargs["service_tier"] = ag.ServiceTier(config.service_tier)
    if config.max_output_tokens is not None:
        kwargs["max_output_tokens"] = config.max_output_tokens
    return ag.GeminiModelOptions(**kwargs) if kwargs else None


def _build_agent_config(
    config: CreateAntigravitySessionConfig,
    *,
    model: str | None,
    api_key: str | None,
    base_url: str | None,
    system_prompt: str | None,
    preset: str | None,
    tools: list[ToolWithSchema],
    hooks: list[Any],
    conversation_id: str | None,
    save_dir: str | None,
) -> ag.AgentConfig:
    workspaces = list(config.workspaces)
    if config.cwd and config.cwd not in workspaces:
        workspaces.insert(0, config.cwd)

    custom_tool_names = [tool.__name__ for tool in tools]
    capabilities = _build_capabilities(config)
    policies = _build_policies(config, custom_tool_names, workspaces)
    sys_inst = _build_system_instructions(system_prompt, preset)
    mcp_servers = _build_mcp_servers(config)
    subagents = _build_subagents(config)
    retry_config = _build_retry_config(config)

    compaction = (
        ag.CompactionConfig(token_threshold=config.compaction_token_threshold)
        if config.compaction_token_threshold is not None
        else None
    )
    budget = (
        ag_types.BudgetConfig(
            max_model_calls=config.budget.max_model_calls,
            max_tool_calls=config.budget.max_tool_calls,
            max_input_tokens=config.budget.max_input_tokens,
            max_output_tokens=config.budget.max_output_tokens,
            max_total_tokens=config.budget.max_total_tokens,
            scope=ag_types.BudgetScope(config.budget.scope),
        )
        if config.budget is not None
        else None
    )
    inline_skills = [
        ag.InlineSkill(
            name=skill.name,
            description=skill.description,
            content=skill.content,
            allowed_tools=list(skill.allowed_tools),
            dependent_tools=list(skill.dependent_tools),
            dependent_skills=list(skill.dependent_skills),
            metadata=dict(skill.metadata),
        )
        for skill in config.inline_skills
    ]
    continuation_mode = (
        ag_types.SessionContinuationMode(config.session_continuation_mode)
        if config.session_continuation_mode is not None
        else (
            ag_types.SessionContinuationMode.CREATE_OR_RESUME
            if conversation_id and save_dir
            else None
        )
    )

    common: dict[str, Any] = {
        "system_instructions": sys_inst,
        "capabilities": capabilities,
        "tools": tools,
        "policies": policies,
        "hooks": hooks,
        "mcp_servers": mcp_servers,
        "subagents": subagents,
        "conversation_id": conversation_id,
        "save_dir": save_dir,
        "app_data_dir": config.app_data_dir,
        "response_schema": config.response_schema,
        "skills_paths": list(config.skills_paths) or None,
        "inline_skills": inline_skills or None,
        "compaction_config": compaction,
        "budget_config": budget,
        "debug_config": True if config.debug else None,
    }
    if workspaces:
        common["workspaces"] = workspaces
    if config.env:
        common["env"] = dict(config.env)

    if config.runtime == "litert":
        if not config.litert_model_path:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message=(
                    "`litert_model_path` is required when `runtime='litert'`."
                ),
            ).to_exception()
        agent_config: ag.AgentConfig = ag.LiteRTAgentConfig(
            model_path=config.litert_model_path,
            backend=ag.LiteRTBackend(config.litert_backend),
            enable_speculative_decoding=(
                config.litert_enable_speculative_decoding
            ),
            cache_dir=config.litert_cache_dir,
            audio_backend=(
                ag.LiteRTBackend(config.litert_audio_backend)
                if config.litert_audio_backend
                else None
            ),
            vision_backend=(
                ag.LiteRTBackend(config.litert_vision_backend)
                if config.litert_vision_backend
                else None
            ),
            port=config.litert_port,
            **common,
        )
    elif config.runtime == "openai":
        resolved_url = (base_url or "").strip()
        if not resolved_url:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message=(
                    f"Set {llm.LlmHeaders.BASE_URL.value} when"
                    " `runtime='openai'`."
                ),
            ).to_exception()
        agent_config = ag.LocalOpenAIAgentConfig(
            model=model or DEFAULT_MODEL,
            base_url=resolved_url,
            retry_config=retry_config,
            session_continuation_mode=continuation_mode,
            **common,
        )
    else:
        is_vertex = config.runtime == "vertex"
        model_options = _build_gemini_model_options(config)
        resolved_model = model or DEFAULT_MODEL
        http_headers = dict(config.http_headers) or None
        resolved_url = (base_url or "").strip() or None

        endpoint: ag.ModelEndpoint
        if is_vertex:
            endpoint = ag.VertexEndpoint(
                project=config.project,
                location=config.location,
                api_key=api_key or None,
                options=model_options,
                base_url=resolved_url,
                http_headers=http_headers,
            )
        else:
            endpoint = ag.GeminiAPIEndpoint(
                api_key=api_key or None,
                options=model_options,
                base_url=resolved_url,
                http_headers=http_headers,
            )

        text_target = ag.ModelTarget(
            name=resolved_model,
            types=[ag.ModelType.TEXT],
            endpoint=endpoint,
        )
        targets: list[ag.ModelTarget] | None = None
        if config.image_model:
            targets = [
                text_target,
                ag.ModelTarget(
                    name=config.image_model,
                    types=[ag.ModelType.IMAGE],
                    endpoint=endpoint,
                ),
            ]
        agent_config = ag.LocalAgentConfig(
            model=None if targets else text_target,
            models=targets,
            api_key=api_key or None,
            vertex=True if is_vertex else None,
            project=config.project if is_vertex else None,
            location=config.location if is_vertex else None,
            retry_config=retry_config,
            session_continuation_mode=continuation_mode,
            **common,
        )

    if config.preset == "lightweight":
        agent_config = agent_config.lightweight()
    elif config.preset == "eval":
        level = (
            ag.ThinkingLevel(config.thinking_level)
            if config.thinking_level is not None
            else (
                None
                if config.runtime in ("litert", "openai")
                else ag.ThinkingLevel.HIGH
            )
        )
        agent_config = agent_config.eval(thinking_level=level)

    return agent_config


# --- prompt & resume ---------------------------------------------------------


def _message_text(message: dict[str, Any]) -> str:
    content = message.get("content")
    if isinstance(content, str):
        return content
    parts: list[str] = []
    for block in content or []:
        if isinstance(block, str):
            parts.append(block)
            continue
        if not isinstance(block, dict):
            continue
        if block.get("type") == "text":
            parts.append(block.get("text", ""))
        elif block.get("type") == "tool_use":
            parts.append(f"[called {block.get('name', '')}]")
        elif block.get("type") == "tool_result":
            parts.append(
                f"[result] {llm.stringify_content(block.get('content'))}"
            )
    return "\n".join(part for part in parts if part)


def _extract_ag_images(messages: list[dict[str, Any]]) -> list[ag.Image]:
    images: list[ag.Image] = []
    for message in messages:
        content = message.get("content")
        if not isinstance(content, list):
            continue
        for part in llm.normalized_parts_by_shape(content):
            if part.type != llm.NormalizedContentType.IMAGE:
                continue
            if (img := _to_ag_image(part)) is not None:
                images.append(img)
    return images


def _resume_point(
    conversation: Conversation, config: CreateAntigravitySessionConfig
) -> tuple[str | None, str | None, list[dict[str, Any]]]:
    """Return `(conversation_id, save_dir, pending_messages)`."""
    for index in range(len(conversation.interactions) - 1, -1, -1):
        interaction = conversation.interactions[index]
        if llm.interaction_backend(interaction) != llm.Backend.ANTIGRAVITY:
            continue
        metadata = interaction.backend_specific_metadata
        raw_id = metadata.get(CONVERSATION_ID_METADATA_KEY)
        if not raw_id:
            continue
        conv_id = raw_id.decode() if isinstance(raw_id, bytes) else str(raw_id)
        if config.resume and conv_id != config.resume:
            continue
        raw_dir = metadata.get(SAVE_DIR_METADATA_KEY)
        recorded_dir = (
            (raw_dir.decode() if isinstance(raw_dir, bytes) else str(raw_dir))
            if raw_dir
            else None
        )
        save_dir = config.save_dir or recorded_dir
        if not save_dir:
            # Without a shared trajectory directory, replay full history.
            continue
        return conv_id, save_dir, list(conversation.messages[index + 1 :])

    if config.resume:
        return config.resume, config.save_dir, list(conversation.messages[-1:])
    return None, config.save_dir, list(conversation.messages)


def _prompt_content(messages: list[dict[str, Any]]) -> ag.Content:
    """Convert pending turns into Antigravity `Content` (text + images)."""
    if not messages:
        return ""
    images = _extract_ag_images(messages)
    if len(messages) == 1 and messages[0].get("role") == "user":
        text = _message_text(messages[0])
    else:
        lines = ["<conversation>"]
        for message in messages[:-1]:
            role = "Assistant" if message.get("role") == "assistant" else "User"
            lines.append(f"{role}: {_message_text(message)}")
        lines.append("</conversation>")
        lines.append(_message_text(messages[-1]))
        text = "\n".join(lines)

    if not images:
        return text
    parts: list[Any] = []
    if text:
        parts.append(text)
    parts.extend(images)
    return parts


# --- usage & metadata --------------------------------------------------------


def _build_usage_metadata(
    usage: ag_types.UsageMetadata | None,
) -> llm.UsageMetadata | None:
    """Map Antigravity `UsageMetadata` onto A11's provider-independent model."""
    if usage is None:
        return None
    prompt = usage.prompt_token_count
    cached = usage.cached_content_token_count
    candidates = usage.candidates_token_count
    thoughts = usage.thoughts_token_count
    total = usage.total_token_count

    input_tokens = prompt - (cached or 0) if prompt is not None else None
    output_tokens = (
        candidates + (thoughts or 0) if candidates is not None else None
    )
    if total is None and input_tokens is not None and output_tokens is not None:
        total = input_tokens + (cached or 0) + output_tokens

    return llm.UsageMetadata(
        input_tokens=input_tokens,
        output_tokens=output_tokens,
        total_tokens=total,
        cached_input_tokens=cached,
        reasoning_tokens=thoughts,
        usage_scope="turn",
    )


def _backend_metadata(
    conversation_id: str | None,
    save_dir: str | None,
    extra: dict[str, Any] | None = None,
) -> dict[str, bytes]:
    metadata: dict[str, bytes] = {
        llm.BACKEND_METADATA_KEY: str(llm.Backend.ANTIGRAVITY).encode()
    }
    if conversation_id:
        metadata[CONVERSATION_ID_METADATA_KEY] = conversation_id.encode()
    if save_dir:
        metadata[SAVE_DIR_METADATA_KEY] = save_dir.encode()
    for key, value in (extra or {}).items():
        if value is not None:
            metadata[key] = llm.encode_backend_value(value)
    return metadata


def _tool_log_metadata(
    logs: dict[str, str], statuses: dict[str, Status]
) -> dict[str, bytes]:
    metadata: dict[str, bytes] = {}
    if logs:
        metadata[llm.TOOL_LOGS_METADATA_KEY] = to_json(logs)
    if statuses:
        metadata[llm.TOOL_STATUSES_METADATA_KEY] = to_json(
            {
                call_id: status.model_dump(mode="json")
                for call_id, status in statuses.items()
            }
        )
    return metadata


def _acp_command(config: CreateAntigravitySessionConfig) -> list[str]:
    """Build the `agy acp` subprocess command from session config."""
    command = [config.cli_path, "acp"]
    if config.acp_agent:
        command.extend(["--agent", config.acp_agent])
    if config.app_data_dir:
        command.extend(["--app-data-dir", config.app_data_dir])
    if config.sandbox:
        command.append("--sandbox")
    if config.permission_mode == "allow_all":
        command.append("--dangerously-skip-permissions")
    for directory in config.add_dirs:
        command.extend(["--add-dir", directory])
    for workspace in config.workspaces[1:]:
        command.extend(["--add-dir", workspace])
    command.extend(config.acp_args)
    return command


def _acp_mcp_servers(
    config: CreateAntigravitySessionConfig,
) -> list[dict[str, Any]]:
    """Convert configured external MCP servers into ACP v1 `mcpServers`."""
    servers: list[dict[str, Any]] = []
    for server in config.mcp_servers:
        if server.type == "http":
            if not server.url:
                raise Status(
                    code=StatusCode.INVALID_ARGUMENT,
                    message=f"HTTP MCP server {server.name!r} requires `url`.",
                ).to_exception()
            servers.append(
                {
                    "type": "http",
                    "name": server.name,
                    "url": server.url,
                    "headers": [
                        {"name": key, "value": value}
                        for key, value in (server.headers or {}).items()
                    ],
                }
            )
        else:
            if not server.command:
                raise Status(
                    code=StatusCode.INVALID_ARGUMENT,
                    message=(
                        f"Stdio MCP server {server.name!r} requires `command`."
                    ),
                ).to_exception()
            servers.append(
                {
                    "type": "stdio",
                    "name": server.name,
                    "command": server.command,
                    "args": list(server.args),
                    "env": [
                        {"name": key, "value": value}
                        for key, value in (server.env or {}).items()
                    ],
                }
            )
    return servers


def _acp_resume_point(
    conversation: Conversation, config: CreateAntigravitySessionConfig
) -> tuple[str | None, list[dict[str, Any]]]:
    """Find the latest resumable ACP session id and unseen messages."""
    for index in range(len(conversation.interactions) - 1, -1, -1):
        interaction = conversation.interactions[index]
        if llm.interaction_backend(interaction) != llm.Backend.ANTIGRAVITY:
            continue
        raw_id = interaction.backend_specific_metadata.get(
            ACP_SESSION_ID_METADATA_KEY
        )
        if not raw_id:
            continue
        session_id = (
            raw_id.decode() if isinstance(raw_id, bytes) else str(raw_id)
        )
        if config.resume and session_id != config.resume:
            continue
        return session_id, list(conversation.messages[index + 1 :])

    if config.resume:
        return config.resume, list(conversation.messages[-1:])
    return None, list(conversation.messages)


# --- handler -----------------------------------------------------------------


@llm_context_handler
async def interact_with_antigravity(action: a11.Action) -> None:
    output = llm.OrderedOutputStreams(action)
    deadline = a11.get_deadline(action)

    def remaining_timeout():
        return max(deadline - a11.now(), a11.zero_duration())

    api_key = action.get_header(llm.LlmHeaders.API_KEY.value, decode=True)
    base_url = action.get_header(llm.LlmHeaders.BASE_URL.value, decode=True)
    explicit_model = action.get_header(llm.LlmHeaders.MODEL.value, decode=True)
    model = explicit_model or DEFAULT_MODEL
    preset = action.get_header(
        AntigravityHeaders.SYSTEM_PRESET.value, decode=True
    )

    config = await action["config"].consume(
        CreateAntigravitySessionConfig,
        timeout=remaining_timeout(),
        allow_none=True,
    )
    if config is None:
        config = CreateAntigravitySessionConfig()

    env_api_key = os.environ.get("GEMINI_API_KEY", "") or os.environ.get(
        "GOOGLE_API_KEY", ""
    )
    resolved_api_key = api_key or env_api_key
    effective_runtime = config.runtime
    if effective_runtime == "auto":
        effective_runtime = "local" if (resolved_api_key or base_url) else "acp"

    if effective_runtime == "local" and not resolved_api_key and not base_url:
        raise Status(
            code=StatusCode.UNAUTHENTICATED,
            message=(
                f"Set {llm.LlmHeaders.API_KEY.value} or GEMINI_API_KEY, or use"
                " `runtime='acp'` with cached `agy` authentication."
            ),
        ).to_exception()

    previous_interaction_id = ""
    conversation = Conversation(native_backends=_NATIVE_BACKENDS)
    async for interaction in prepare_interaction_stream(
        action,
        action["interactions"],
        stateful=lambda sources: bool(
            config.resume
            or any(
                item.backend_specific_metadata.get(ACP_SESSION_ID_METADATA_KEY)
                or (
                    item.backend_specific_metadata.get(
                        CONVERSATION_ID_METADATA_KEY
                    )
                    and item.backend_specific_metadata.get(
                        SAVE_DIR_METADATA_KEY
                    )
                )
                for item in sources
            )
        ),
    ):
        interaction = conversation.feed_next_interaction(interaction)
        previous_interaction_id = interaction.id

    if action.trace_id:
        try:
            action.set_span_name("Antigravity interaction")
            action.set_span_attribute("gen_ai.system", "antigravity")
            action.set_span_attribute("gen_ai.request.model", model)
            action.set_span_input(
                [
                    {"role": m["role"], "content": m["content"]}
                    for m in conversation.messages
                ]
            )
        except Exception:
            logging.debug("failed to record LLM span input", exc_info=True)

    registry = action.get_registry()
    definitions = await runner.collect_tools(action, deadline)
    if definitions and registry is None:
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="Tools were offered without a registry to run them.",
        ).to_exception()

    if effective_runtime == "acp":
        resume_session_id, pending = _acp_resume_point(conversation, config)
        pending = await prepare_messages(
            action,
            pending,
            stateful=bool(resume_session_id),
            native_compaction=True,
        )
        cwd = (
            config.cwd
            or (config.workspaces[0] if config.workspaces else None)
            or os.getcwd()
        )
        acp_env = dict(config.env)
        if api_key:
            acp_env["GEMINI_API_KEY"] = api_key
        config_options: dict[str, str] = {}
        if explicit_model:
            config_options["model"] = explicit_model
        if config.thinking_level in ("low", "medium", "high", "xhigh"):
            config_options["thought_level"] = config.thinking_level
        session_meta: dict[str, Any] | None = None
        if conversation.system_prompt:
            session_meta = {
                "antigravity": {
                    "systemPrompt": {"append": conversation.system_prompt}
                }
            }
        acp_options = AcpTurnOptions(
            provider="antigravity",
            backend=llm.Backend.ANTIGRAVITY,
            command=_acp_command(config),
            cwd=cwd,
            model=explicit_model or "",
            env=acp_env,
            resume_session_id=resume_session_id,
            session_meta=session_meta,
            extra_mcp_servers=_acp_mcp_servers(config),
            config_options=config_options,
            mode=config.acp_mode,
            permission_mode=config.permission_mode,
            allowed_tools=config.allowed_tools,
            disallowed_tools=config.disallowed_tools,
            extra_metadata_keys={"antigravity_runtime": "acp"},
        )
        try:
            await run_acp_turn(
                action,
                acp_options,
                pending_messages=pending,
                full_messages=list(conversation.messages),
                previous_interaction_id=previous_interaction_id,
                definitions=definitions,
                registry=registry,
                output=output,
                client_factory=_new_acp_client,
            )
        except StatusException:
            raise
        except Exception as exc:
            tb = traceback.format_exc()
            raise Status(
                code=StatusCode.INTERNAL, message=tb
            ).to_exception() from exc
        else:
            await action["event_stream"].finalize()
            await action["text_output"].finalize()
            await action["thoughts"].finalize()
            await action["new_interactions"].finalize()
        return

    api_key = resolved_api_key

    resume_id, save_dir, pending = _resume_point(conversation, config)
    pending = await prepare_messages(action, pending, stateful=bool(resume_id))
    prompt = _prompt_content(pending)
    if not prompt or (isinstance(prompt, str) and not prompt.strip()):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="The turn carries no message the session has not seen.",
        ).to_exception()

    conversation_id = resume_id or (str(uuid.uuid4()) if save_dir else None)

    logs: dict[str, str] = {}
    statuses: dict[str, Status] = {}
    sdk_tools = [
        _sdk_tool(action, registry, definition, logs, statuses)
        for definition in definitions
    ]

    reporter = UsageReporter(action, "antigravity", model)
    tool_results: list[ag_types.ToolResult] = []
    recorded_tool_calls: list[ag_types.ToolCall] = []

    @ag_hooks.post_tool_call
    async def on_post_tool_call(result: ag_types.ToolResult) -> None:
        tool_results.append(result)
        await action["event_stream"].put(_as_event(result))

    @ag_hooks.on_compaction
    async def on_compaction(step: ag_types.Step) -> None:
        await action["event_stream"].put(_as_event(step))
        await reporter.invalidate_context(
            _as_event(step), operation="compaction"
        )

    try:
        agent_config = _build_agent_config(
            config,
            model=model,
            api_key=api_key,
            base_url=base_url,
            system_prompt=conversation.system_prompt,
            preset=preset,
            tools=sdk_tools,
            hooks=[on_post_tool_call, on_compaction],
            conversation_id=conversation_id,
            save_dir=save_dir,
        )
    except StatusException:
        raise
    except (ValueError, ag_types.AntigravityValidationError) as exc:
        raise Status(
            code=StatusCode.INVALID_ARGUMENT, message=str(exc)
        ).to_exception() from exc

    text_parts: list[str] = []
    thought_parts: list[str] = []

    try:
        async with _new_agent(agent_config) as agent:
            await reporter.report(
                llm.UsageMetadata(usage_scope="turn"),
                complete=False,
                coverage="awaiting_harness_result",
            )
            response = await agent.chat(prompt)

            async for chunk in response.chunks:
                await action["event_stream"].put(_as_event(chunk))
                if isinstance(chunk, ag_types.Thought):
                    if chunk.text:
                        thought_parts.append(chunk.text)
                        await output.put(thought=chunk.text)
                elif isinstance(chunk, ag_types.Text):
                    if chunk.text:
                        text_parts.append(chunk.text)
                        await output.put(text=chunk.text)
                elif isinstance(chunk, ag_types.ToolCall):
                    recorded_tool_calls.append(chunk)
                elif isinstance(chunk, ag_types.ToolResult):
                    if chunk not in tool_results:
                        tool_results.append(chunk)

            resolved_conv_id = agent.conversation_id or conversation_id
            reporter.scope = UsageScope(
                session_id=resolved_conv_id,
                agent_id=resolved_conv_id,
                turn_id=action.id,
            )

            structured = await response.structured_output()
            raw_usage = response.usage_metadata
            stop_reason = response.stop_reason
            sandbox_status = agent.sandbox_status
            traj_usages = getattr(
                getattr(agent, "conversation", None), "trajectory_usages", None
            )

            usage = await reporter.report(
                _build_usage_metadata(raw_usage),
                raw_usage,
                source_id=resolved_conv_id,
                coverage="harness_turn_usage",
            )

            extra_meta: dict[str, Any] = {
                "stop_reason": (
                    str(stop_reason.value)
                    if stop_reason
                    and stop_reason != ag_types.StopReason.UNSPECIFIED
                    else None
                ),
                "service_tier": (
                    str(raw_usage.service_tier.value)
                    if raw_usage and raw_usage.service_tier
                    else None
                ),
                "provider_usage": raw_usage,
                "structured_output": structured,
                "sandbox_status": sandbox_status,
                "trajectory_usages": (
                    {
                        tid: u.model_dump(mode="json", exclude_none=True)
                        for tid, u in traj_usages.items()
                    }
                    if traj_usages
                    else None
                ),
            }

            if recorded_tool_calls:
                call_blocks = [
                    {
                        "type": "tool_use",
                        "id": call.id or f"toolu_{index}",
                        "name": (
                            call.name.value
                            if isinstance(call.name, ag.BuiltinTools)
                            else str(call.name)
                        ),
                        "input": dict(call.args or {}),
                    }
                    for index, call in enumerate(recorded_tool_calls)
                ]
                call_interaction = llm.Interaction(
                    previous_interaction_id=previous_interaction_id,
                    role=llm.Role.ASSISTANT,
                    created_at_millis=(
                        a11.now().nanoseconds_since_epoch // 1000000
                    ),
                    model=model,
                    content=[
                        a11.to_chunk(
                            {"role": "assistant", "content": call_blocks}
                        )
                    ],
                    backend_specific_metadata=_backend_metadata(
                        resolved_conv_id, save_dir
                    ),
                )
                previous_interaction_id = call_interaction.id
                await action["new_interactions"].put(call_interaction)

                if tool_results:
                    result_blocks: list[dict[str, Any]] = []
                    for idx, result in enumerate(tool_results):
                        block: dict[str, Any] = {
                            "type": "tool_result",
                            "tool_use_id": result.id or f"toolu_{idx}",
                            "content": (
                                result.error
                                if result.error is not None
                                else llm.stringify_content(result.result)
                            ),
                        }
                        if result.error is not None:
                            block["is_error"] = True
                        result_blocks.append(block)
                    result_interaction = llm.Interaction(
                        previous_interaction_id=previous_interaction_id,
                        role=llm.Role.USER,
                        created_at_millis=(
                            a11.now().nanoseconds_since_epoch // 1000000
                        ),
                        content=[
                            a11.to_chunk(
                                {"role": "user", "content": result_blocks}
                            )
                        ],
                        backend_specific_metadata=_backend_metadata(
                            resolved_conv_id, save_dir
                        )
                        | _tool_log_metadata(logs, statuses),
                    )
                    previous_interaction_id = result_interaction.id
                    await action["new_interactions"].put(result_interaction)

            final_blocks: list[dict[str, Any]] = []
            if thought_parts:
                final_blocks.append(
                    {"type": "thinking", "thinking": "".join(thought_parts)}
                )
            answer_text = "".join(text_parts)
            if not answer_text and structured is not None:
                answer_text = llm.stringify_content(structured)
                await output.put(text=answer_text)
            if answer_text:
                final_blocks.append({"type": "text", "text": answer_text})

            assistant_interaction = llm.Interaction(
                previous_interaction_id=previous_interaction_id,
                role=llm.Role.ASSISTANT,
                created_at_millis=a11.now().nanoseconds_since_epoch // 1000000,
                model=model,
                content=[
                    a11.to_chunk({"role": "assistant", "content": final_blocks})
                ],
                backend_specific_metadata=_backend_metadata(
                    resolved_conv_id, save_dir, extra_meta
                ),
                usage_metadata=usage,
            )
            await action["new_interactions"].put(assistant_interaction)

            if action.trace_id:
                try:
                    action.set_span_output(
                        {"role": "assistant", "content": final_blocks}
                    )
                except Exception:
                    logging.debug(
                        "failed to record LLM span output", exc_info=True
                    )

            if stop_reason == ag_types.StopReason.QUOTA_EXHAUSTED:
                raise Status(
                    code=StatusCode.RESOURCE_EXHAUSTED,
                    message="Antigravity session stopped: quota exhausted.",
                ).to_exception()

    except StatusException:
        raise

    except (
        ag_types.AntigravityValidationError,
        ag_types.AntigravityConnectionError,
        ag_types.AntigravityCancelledError,
        ag_types.AntigravityExecutionError,
    ) as exc:
        raise _antigravity_status(exc).to_exception() from exc

    except Exception as e:
        tb = traceback.format_exc()
        raise Status(code=StatusCode.INTERNAL, message=tb).to_exception() from e

    else:
        await action["event_stream"].finalize()
        await action["text_output"].finalize()
        await action["thoughts"].finalize()
        await action["new_interactions"].finalize()


__all__ = [
    "CONVERSATION_ID_METADATA_KEY",
    "SAVE_DIR_METADATA_KEY",
    "interact_with_antigravity",
]
