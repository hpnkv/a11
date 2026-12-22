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

import asyncio
import traceback
from typing import Any

import pydantic_core
from absl import logging
from google.genai import errors as genai_errors

import a11
from a11.sdk import llm
from a11.sdk.gemini.client import get_gemini_client
from a11.sdk.gemini.interact_with_gemini_schema import (
    DEFAULT_MODEL,
    CreateInteractionConfig,
    GeminiGoogleMapsConfig,
    GeminiGoogleSearchConfig,
    GeminiToolChoiceConfig,
)
from a11.sdk.llm_context.runtime import (
    llm_context_handler,
    prepare_interaction_result,
    prepare_interaction_stream,
    prepare_messages,
)
from a11.sdk.llm_tools import runner
from a11.sdk.usage import (
    UsageReporter,
    closing_stream,
    provider_event,
    summarize_usage,
)
from a11.status import Status, StatusCode, StatusException

# Server-side Gemini interaction id for `previous_interaction_id` resumption.
_GEMINI_INTERACTION_ID = "gemini_interaction_id"


# Discriminators of Interactions API *steps* (as opposed to content parts).
# A content list whose items are all steps is passed through untouched; any
# other list is wrapped in a `user_input` step.
_STEP_TYPES = frozenset(
    {
        "user_input",
        "model_output",
        "thought",
        "function_call",
        "function_result",
        "code_execution_call",
        "code_execution_result",
        "url_context_call",
        "url_context_result",
        "google_search_call",
        "google_search_result",
        "mcp_server_tool_call",
        "mcp_server_tool_result",
        "file_search_call",
        "file_search_result",
        "google_maps_call",
        "google_maps_result",
        "retrieval_call",
        "retrieval_result",
    }
)

# Steps the model itself produces; these are replayed as history in
# "full-history" mode. Server-tool call/result steps are managed by the server
# and are intentionally left out.
_MODEL_STEP_TYPES = frozenset({"model_output", "function_call", "thought"})


#: Recognize image bytes by their base64 prefix when a portable image block
#: omits the media type required by Gemini.
_IMAGE_MAGIC = (
    ("iVBORw0KGgo", "image/png"),
    ("/9j/", "image/jpeg"),
    ("R0lGOD", "image/gif"),
    ("UklGR", "image/webp"),
)


def _sniffed_mimetype(data: str | None) -> str | None:
    """The media type a base64 payload's own prefix names, or ``None``."""
    if not data:
        return None
    for prefix, mimetype in _IMAGE_MAGIC:
        if data.startswith(prefix):
            return mimetype
    return None


def _api_status(exc: Exception) -> Status:
    """Map Gemini SDK errors onto actionable A11 status codes."""
    if isinstance(exc, genai_errors.ContinuationInterruptedError):
        return Status(code=StatusCode.DEADLINE_EXCEEDED, message=str(exc))
    code = getattr(exc, "code", None)
    mapping = {
        400: StatusCode.INVALID_ARGUMENT,
        401: StatusCode.UNAUTHENTICATED,
        403: StatusCode.PERMISSION_DENIED,
        404: StatusCode.NOT_FOUND,
        408: StatusCode.DEADLINE_EXCEEDED,
        409: StatusCode.ABORTED,
        429: StatusCode.RESOURCE_EXHAUSTED,
        503: StatusCode.UNAVAILABLE,
        504: StatusCode.DEADLINE_EXCEEDED,
    }
    return Status(
        code=mapping.get(code, StatusCode.INTERNAL),
        message=str(exc),
    )


def _native_content_blocks(blocks: list[Any]) -> list[Any]:
    """User content blocks as Gemini's own parts.

    Native Gemini blocks pass through. Portable image blocks are translated
    through `llm.normalized_parts_by_shape` and require a media type, supplied
    explicitly or recognized from their bytes.
    """
    out: list[Any] = []
    for block in blocks:
        native = (
            isinstance(block, dict)
            and block.get("type") == "image"
            and isinstance(block.get("data"), str)
        )
        foreign = isinstance(block, dict) and block.get("type") in (
            "image",
            "image_url",
        )
        if native or not foreign:
            if native and not block.get("mime_type"):
                block = {
                    **block,
                    "mime_type": _sniffed_mimetype(block.get("data")),
                }
            out.append(block)
            continue
        for part in llm.normalized_parts_by_shape([block]):
            if part.type != llm.NormalizedContentType.IMAGE:
                continue
            out.append(
                {
                    "type": "image",
                    "data": part.data,
                    "mime_type": part.mime_type or _sniffed_mimetype(part.data),
                }
            )
    return out


def _content_to_steps(content: Any) -> list[dict[str, Any]]:
    """Normalize an interaction's content into a list of Interactions steps.

    User content — a bare string, a list of content parts (``{"type": "text",
    ...}``, ``{"type": "image", ...}``, ...), or a ``{"role", "content"}``
    envelope — becomes a single ``user_input`` step. Content that is already a
    list of steps (e.g. ``function_result`` steps) is passed through unchanged.
    """
    if isinstance(content, dict):
        inner = content.get("content")
        if isinstance(inner, (list, str)):
            content = inner
        elif content.get("type"):
            content = [content]

    if isinstance(content, str):
        return [
            {
                "type": "user_input",
                "content": [{"type": "text", "text": content}],
            }
        ]

    if isinstance(content, list):
        if content and all(
            isinstance(item, dict) and item.get("type") in _STEP_TYPES
            for item in content
        ):
            return content
        return [
            {"type": "user_input", "content": _native_content_blocks(content)}
        ]

    raise Status(
        code=StatusCode.INVALID_ARGUMENT,
        message=(
            "Interaction content must be a string, a list of parts or steps,"
            " or a mapping with a `content` field."
        ),
    ).to_exception()


def _normalized_parts_from_step(
    step: dict[str, Any],
) -> list[llm.NormalizedPart]:
    step_type = step.get("type")
    if step_type in ("user_input", "model_output"):
        parts: list[llm.NormalizedPart] = []
        for part in step.get("content") or []:
            part_type = part.get("type")
            if part_type == "text":
                parts.append(
                    llm.NormalizedPart(
                        type=llm.NormalizedContentType.TEXT,
                        text=part.get("text", ""),
                    )
                )
            elif part_type == "image":
                parts.append(
                    llm.NormalizedPart(
                        type=llm.NormalizedContentType.IMAGE,
                        data=part.get("data"),
                        mime_type=part.get("mime_type"),
                    )
                )
        return parts
    if step_type == "function_call":
        return [
            llm.NormalizedPart(
                type=llm.NormalizedContentType.TOOL_CALL,
                id=step.get("id"),
                name=step.get("name"),
                arguments=step.get("arguments") or {},
            )
        ]
    if step_type == "function_result":
        raw_result = step.get("result")
        result_parts: list[llm.NormalizedPart] = [
            llm.NormalizedPart(
                type=llm.NormalizedContentType.TOOL_RESULT,
                call_id=step.get("call_id"),
                content=llm.stringify_content(raw_result),
            )
        ]
        if isinstance(raw_result, list):
            for item in raw_result:
                if isinstance(item, dict) and item.get("type") == "image":
                    result_parts.append(
                        llm.NormalizedPart(
                            type=llm.NormalizedContentType.IMAGE,
                            data=item.get("data"),
                            mime_type=item.get("mime_type"),
                        )
                    )
        return result_parts
    # `thought` and server-tool steps carry no portable content.
    return []


def _gemini_to_normalized(
    interaction: llm.Interaction,
) -> llm.NormalizedMessage:
    """Produce the normalised view of a Gemini-native interaction."""
    content = a11.from_chunk(interaction.content[0])

    if isinstance(content, dict) and "steps" in content:
        # An assistant interaction dump: content lives in its steps.
        parts: list[llm.NormalizedPart] = []
        for step in content.get("steps") or []:
            if isinstance(step, dict):
                parts.extend(_normalized_parts_from_step(step))
        return llm.NormalizedMessage(role=llm.Role.ASSISTANT, parts=parts)

    role = (
        llm.Role.ASSISTANT
        if interaction.role == llm.Role.ASSISTANT
        else llm.Role.USER
    )
    parts = []
    for step in _content_to_steps(content):
        parts.extend(_normalized_parts_from_step(step))
    return llm.NormalizedMessage(role=role, parts=parts)


#: What a text-only function result says about the frames the step beside it
#: carries.
_IMAGE_RESULT_NOTE = "The images this tool returned follow in the next step."


def _gemini_from_normalized(
    message: llm.NormalizedMessage,
) -> list[dict[str, Any]]:
    """Translate a normalised message into Gemini Interactions steps."""
    steps: list[dict[str, Any]] = []
    content_parts: list[dict[str, Any]] = []
    for part in message.parts:
        if part.type == llm.NormalizedContentType.TEXT:
            content_parts.append({"type": "text", "text": part.text or ""})
        elif part.type == llm.NormalizedContentType.IMAGE:
            content_parts.append(
                {
                    "type": "image",
                    "data": part.data,
                    "mime_type": part.mime_type,
                }
            )
        elif part.type == llm.NormalizedContentType.TOOL_CALL:
            steps.append(
                {
                    "type": "function_call",
                    "id": part.id or "",
                    "name": part.name or "",
                    "arguments": part.arguments or {},
                }
            )
        elif part.type == llm.NormalizedContentType.TOOL_RESULT:
            steps.append(
                {
                    "type": "function_result",
                    "call_id": part.call_id or "",
                    "result": [{"type": "text", "text": part.content or ""}],
                }
            )

    if content_parts:
        step_type = (
            "model_output"
            if message.role == llm.Role.ASSISTANT
            else "user_input"
        )
        steps.insert(0, {"type": step_type, "content": content_parts})
    return steps


llm.register_interaction_normalizer(
    llm.Backend.GEMINI,
    _gemini_to_normalized,
    replay_metadata_keys=(
        "gemini_interaction_id",
        "continuation_ids",
        "status",
        "service_tier",
        "object",
    ),
)


class Conversation:
    """Tracks A11 interactions and the Gemini state needed for the next turn.

    The Interactions API is stateful: the server stores each interaction and
    later turns can be resumed by id, so the cheap path sends only the newest
    input (`incremental_input`) plus a `previous_interaction_id`. For servers
    that do not retain interactions, the whole transcript is also kept as a flat
    list of steps (`full_input`) so the handler can replay it instead.
    """

    _interactions: list[llm.Interaction]
    _system_instructions: list[str]
    _history: list[dict[str, Any]]
    _pending: list[dict[str, Any]]
    _previous_server_interaction_id: str

    def __init__(self):
        self._interactions = []
        self._system_instructions = []
        self._history = []
        self._pending = []
        self._previous_server_interaction_id = ""

    @property
    def last_interaction_id(self):
        if not self._interactions:
            return None
        return self._interactions[-1].id

    @property
    def system_prompt(self) -> str | None:
        if not self._system_instructions:
            return None
        return "\n\n".join(self._system_instructions)

    @property
    def incremental_input(self) -> list[dict[str, Any]]:
        """The steps added since the last committed model turn."""
        return self._pending

    @property
    def full_input(self) -> list[dict[str, Any]]:
        """The entire transcript as a flat list of steps."""
        return self._history + self._pending

    @property
    def previous_server_interaction_id(self) -> str:
        return self._previous_server_interaction_id

    @staticmethod
    def _extract_model_steps(snapshot: dict[str, Any]) -> list[dict[str, Any]]:
        return [
            step
            for step in snapshot.get("steps") or []
            if isinstance(step, dict) and step.get("type") in _MODEL_STEP_TYPES
        ]

    def feed_next_interaction(
        self, interaction: llm.Interaction
    ) -> llm.Interaction:
        if interaction.previous_interaction_id:
            if (
                self._interactions
                and self._interactions[-1].id
                != interaction.previous_interaction_id
            ):
                raise Status(
                    code=StatusCode.INVALID_ARGUMENT,
                    message=(
                        "Interaction does not follow previous interaction:"
                        f" {interaction.previous_interaction_id} vs"
                        f" {self._interactions[-1].id}."
                    ),
                ).to_exception()

            elif not self._interactions:
                raise Status(
                    code=StatusCode.FAILED_PRECONDITION,
                    message=(
                        "Cannot insert a non-root interaction as conversation"
                        " root."
                    ),
                ).to_exception()

        if interaction.system_instructions:
            if self._system_instructions or self._interactions:
                raise Status(
                    code=StatusCode.INVALID_ARGUMENT,
                    message=(
                        "Cannot set system instructions after initial"
                        " interaction."
                    ),
                ).to_exception()

            for instruction_chunk in interaction.system_instructions:
                instruction = a11.from_chunk(instruction_chunk)
                if not isinstance(instruction, str):
                    raise Status(
                        code=StatusCode.INVALID_ARGUMENT,
                        message="Only text system instructions are allowed.",
                    ).to_exception()
                self._system_instructions.append(instruction)

        if not interaction.content:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="Interaction content is required.",
            ).to_exception()

        role, steps, server_id = self._interpret(interaction)

        if role == llm.Role.ASSISTANT:
            # Keep the sent input and response. A foreign assistant turn clears
            # the resumable id so the next turn replays the full transcript.
            self._history.extend(self._pending)
            self._pending = []
            self._history.extend(steps)
            self._previous_server_interaction_id = server_id or ""
        else:
            self._pending.extend(steps)
            if server_id:
                self._previous_server_interaction_id = server_id

        if self._interactions and not interaction.previous_interaction_id:
            interaction.previous_interaction_id = self._interactions[-1].id

        self._interactions.append(interaction)

        return interaction

    def _interpret(
        self, interaction: llm.Interaction
    ) -> tuple[llm.Role, list[dict[str, Any]], str | None]:
        """Resolve (role, Gemini steps, server id) for an interaction.

        A foreign-tagged interaction is bridged through the normalised
        representation; one tagged as ours — or untagged, optimistically — is
        read as native Gemini content, raising if that turns out incompatible.
        Foreign interactions never carry a Gemini server id, which forces the
        next turn to replay the full transcript rather than resume by id.
        """
        backend = llm.interaction_backend(interaction)
        if len(interaction.content) != 1 or llm.has_image_chunks(interaction):
            normalized = llm.normalize_by_shape(interaction)
            return normalized.role, _gemini_from_normalized(normalized), None
        if backend is not None and backend != llm.Backend.GEMINI:
            normalized = llm.normalize_interaction(interaction)
            return normalized.role, _gemini_from_normalized(normalized), None

        server_id = interaction.backend_specific_metadata.get(
            _GEMINI_INTERACTION_ID
        )
        if isinstance(server_id, bytes):
            server_id = server_id.decode()

        content = a11.from_chunk(interaction.content[0])
        if interaction.role == llm.Role.ASSISTANT:
            steps = (
                self._extract_model_steps(content)
                if isinstance(content, dict)
                else []
            )
            return llm.Role.ASSISTANT, steps, server_id

        return llm.Role.USER, _content_to_steps(content), server_id


class _StepAccumulator:
    """Reconstructs the model's steps from streamed Interactions events.

    In streaming mode the terminal `interaction.completed` event carries only
    metadata: the model's produced content (text, media, thought signatures,
    function-call arguments) arrives incrementally as `step.delta`s keyed by a
    step index. This rebuilds the ordered list of steps so the assistant turn
    can be persisted and, in `full-history` mode, replayed back verbatim.
    """

    _steps: dict[int, dict[str, Any]]

    def __init__(self):
        self._steps = {}

    def start(self, index: int, step: Any) -> None:
        step_type = getattr(step, "type", None)
        entry: dict[str, Any] = {"type": step_type}
        if step_type == "function_call":
            entry["id"] = step.id
            entry["name"] = step.name
            entry["arguments"] = dict(step.arguments or {})
            entry["_partial"] = ""
        elif step_type == "model_output":
            entry["content"] = []
        elif hasattr(step, "model_dump"):
            dumped = step.model_dump(exclude_none=True)
            if isinstance(dumped, dict):
                entry.update(dumped)
        self._steps[index] = entry

    def _entry(self, index: int) -> dict[str, Any]:
        return self._steps.setdefault(index, {"type": None})

    def delta(self, index: int, delta: Any) -> None:
        entry = self._entry(index)
        delta_type = getattr(delta, "type", None)

        if delta_type == "text":
            self._append_text(entry, delta.text)
        elif delta_type == "image":
            entry.setdefault("type", "model_output")
            entry.setdefault("content", []).append(
                {
                    "type": "image",
                    "data": delta.data,
                    "mime_type": delta.mime_type,
                }
            )
        elif delta_type in ("audio", "video", "document"):
            entry.setdefault("type", "model_output")
            part = (
                delta.model_dump(exclude_none=True)
                if hasattr(delta, "model_dump")
                else {
                    "type": delta_type,
                    "data": getattr(delta, "data", None),
                    "mime_type": getattr(delta, "mime_type", None),
                }
            )
            entry.setdefault("content", []).append(part)
        elif delta_type == "text_annotation_delta":
            annotations = getattr(delta, "annotations", None)
            if annotations:
                content = entry.setdefault("content", [])
                if content and content[-1].get("type") == "text":
                    existing = content[-1].setdefault("annotations", [])
                    for ann in annotations:
                        existing.append(
                            ann.model_dump(exclude_none=True)
                            if hasattr(ann, "model_dump")
                            else ann
                        )
        elif delta_type == "arguments_delta":
            if delta.arguments:
                entry["_partial"] = entry.get("_partial", "") + delta.arguments
        elif delta_type == "thought_signature":
            entry.setdefault("type", "thought")
            if delta.signature:
                entry["signature"] = delta.signature
        elif delta_type == "thought_summary":
            entry.setdefault("type", "thought")
            content = getattr(delta, "content", None)
            if content is not None and getattr(content, "type", None) == "text":
                entry["summary"] = entry.get("summary", "") + getattr(
                    content, "text", ""
                )

    @staticmethod
    def _append_text(entry: dict[str, Any], text: str | None) -> None:
        if not text:
            return
        entry.setdefault("type", "model_output")
        content = entry.setdefault("content", [])
        if content and content[-1].get("type") == "text":
            content[-1]["text"] += text
        else:
            content.append({"type": "text", "text": text})

    def finalize(self) -> list[dict[str, Any]]:
        steps: list[dict[str, Any]] = []
        for index in sorted(self._steps):
            entry = self._steps[index]
            partial = entry.pop("_partial", None)
            if entry.get("type") == "function_call":
                if partial:
                    entry["arguments"] = pydantic_core.from_json(partial)
                entry.setdefault("arguments", {})
            if entry.get("type") == "thought":
                summary = entry.pop("summary", None)
                if summary:
                    entry["summary"] = [{"type": "text", "text": summary}]
            steps.append(entry)
        return steps

    @staticmethod
    def tool_calls(steps: list[dict[str, Any]]) -> list[llm.ToolCall]:
        return [
            llm.ToolCall(
                name=step["name"],
                id=step["id"],
                params=step.get("arguments", {}),
            )
            for step in steps
            if step.get("type") == "function_call"
        ]


async def _build_tool_results_from_outputs(
    executed: runner.ExecutedActions,
    call_names: dict[str, str],
    action=None,
) -> list[dict[str, Any]]:
    """Turn each nested-action output or failure into a function result.

    A call that wrote an `image/*` output is followed by a ``user_input`` step
    holding the frames alongside the function result.
    """

    def as_function_result(
        call_id: str,
        content: str,
        failure: str | None,
        images: list[llm.NormalizedPart],
    ) -> list[dict[str, Any]]:
        step: dict[str, Any] = {
            "type": "function_result",
            "call_id": call_id,
            "result": [{"type": "text", "text": content or _IMAGE_RESULT_NOTE}],
        }
        if failure is not None:
            step["is_error"] = True
        if call_names.get(call_id):
            step["name"] = call_names[call_id]
        steps = [step]
        if images:
            steps.append(
                {
                    "type": "user_input",
                    "content": [
                        {"type": "text", "text": _IMAGE_RESULT_NOTE},
                        *(
                            {
                                "type": "image",
                                "data": image.data,
                                "mime_type": image.mime_type,
                            }
                            for image in images
                        ),
                    ],
                }
            )
        return steps

    return await llm.build_tool_results(
        executed, as_function_result, action=action
    )


def _build_usage_metadata(
    usage: Any | None, *, incremental: bool = False
) -> llm.UsageMetadata | None:
    """Map Gemini's `Usage` onto the provider-independent `UsageMetadata`."""
    if usage is None:
        return None

    total_input = getattr(usage, "total_input_tokens", None)
    total_cached = getattr(usage, "total_cached_tokens", None)
    total_output = getattr(usage, "total_output_tokens", None)
    total_thought = getattr(usage, "total_thought_tokens", None)
    total_tokens = getattr(usage, "total_tokens", None)

    return llm.UsageMetadata(
        input_tokens=(
            total_input - (total_cached or 0)
            if total_input is not None
            else None
        ),
        output_tokens=(
            total_output + (total_thought or 0)
            if total_output is not None
            else None
        ),
        total_tokens=total_tokens,
        cached_input_tokens=total_cached,
        reasoning_tokens=total_thought,
        input_tokens_scope="incremental" if incremental else "context",
    )


def _build_backend_specific_metadata(
    snapshot: Any,
    interaction_id: str | None,
    *,
    continuation_ids: list[str] | None = None,
) -> dict[str, bytes]:
    """Collect Gemini-specific fields that don't map onto shared models."""
    metadata: dict[str, bytes] = {
        llm.BACKEND_METADATA_KEY: str(llm.Backend.GEMINI).encode()
    }

    server_id = getattr(snapshot, "id", None) or interaction_id
    if server_id:
        metadata[_GEMINI_INTERACTION_ID] = llm.encode_backend_value(
            str(server_id)
        )

    if continuation_ids and len(continuation_ids) > 1:
        metadata["continuation_ids"] = llm.encode_backend_value(
            continuation_ids
        )

    for field in ("status", "service_tier", "object"):
        value = getattr(snapshot, field, None)
        if value is not None:
            metadata[field] = llm.encode_backend_value(str(value))

    if getattr(snapshot, "usage", None) is not None:
        metadata["provider_usage"] = llm.encode_backend_value(snapshot.usage)

    return metadata


def _build_generation_config(config: CreateInteractionConfig) -> dict[str, Any]:
    generation_config: dict[str, Any] = {
        "max_output_tokens": config.max_output_tokens,
    }
    for field in (
        "temperature",
        "top_p",
        "seed",
        "thinking_level",
        "stream_function_call_arguments",
    ):
        value = getattr(config, field)
        if value is not None:
            generation_config[field] = value
    if config.stop_sequences:
        generation_config["stop_sequences"] = list(config.stop_sequences)
    if config.thinking_summaries is True:
        generation_config["thinking_summaries"] = "auto"
    elif isinstance(config.thinking_summaries, str):
        generation_config["thinking_summaries"] = config.thinking_summaries
    if config.tool_choice is not None:
        if isinstance(config.tool_choice, GeminiToolChoiceConfig):
            generation_config["tool_choice"] = config.tool_choice.model_dump(
                exclude_none=True
            )
        else:
            generation_config["tool_choice"] = config.tool_choice
    if config.image_config is not None:
        generation_config["image_config"] = config.image_config.model_dump(
            exclude_none=True
        )
    if config.speech_config is not None:
        if isinstance(config.speech_config, list):
            generation_config["speech_config"] = [
                item.model_dump(exclude_none=True)
                for item in config.speech_config
            ]
        else:
            generation_config["speech_config"] = (
                config.speech_config.model_dump(exclude_none=True)
            )
    return generation_config


def _build_response_format(
    config: CreateInteractionConfig,
) -> dict[str, Any] | list[dict[str, Any]] | None:
    if config.response_format is not None:
        return config.response_format
    if config.json_schema is not None:
        return {
            "type": "text",
            "mime_type": "application/json",
            "schema": config.json_schema,
        }
    if config.json_output:
        return {"type": "text", "mime_type": "application/json"}
    return None


def _build_tools(
    requested_tools: list[dict[str, Any]],
    config: CreateInteractionConfig,
) -> list[dict[str, Any]]:
    """Convert A11 tool definitions and config toggles into Gemini tools."""
    tools: list[dict[str, Any]] = []
    for tool in requested_tools:
        tools.append(
            {
                "type": "function",
                "name": tool["name"],
                "description": tool.get("description", ""),
                "parameters": tool.get("input_schema", {}),
            }
        )

    if isinstance(config.google_search, GeminiGoogleSearchConfig):
        tools.append(
            {
                "type": "google_search",
                **config.google_search.model_dump(exclude_none=True),
            }
        )
    elif config.google_search:
        tools.append({"type": "google_search"})

    if config.code_execution:
        tools.append({"type": "code_execution"})
    if config.url_context:
        tools.append({"type": "url_context"})

    if isinstance(config.google_maps, GeminiGoogleMapsConfig):
        tools.append(
            {
                "type": "google_maps",
                **config.google_maps.model_dump(exclude_none=True),
            }
        )
    elif config.google_maps:
        tools.append({"type": "google_maps"})

    if config.file_search is not None:
        tools.append(
            {
                "type": "file_search",
                **config.file_search.model_dump(exclude_none=True),
            }
        )

    for server in config.mcp_servers:
        tools.append(
            {"type": "mcp_server", **server.model_dump(exclude_none=True)}
        )

    if config.computer_use is not None:
        tools.append(
            {
                "type": "computer_use",
                **config.computer_use.model_dump(exclude_none=True),
            }
        )

    return tools


def _timeout_seconds(deadline: a11.Time) -> float | None:
    remaining = max(deadline - a11.now(), a11.zero_duration())
    seconds = remaining.float_seconds()
    # Guard against infinite deadlines overflowing httpx timeouts.
    if seconds is None or seconds <= 0 or seconds > 86_400:
        return None
    return seconds


@llm_context_handler
async def interact_with_gemini(action: a11.Action):
    output = llm.OrderedOutputStreams(action)
    deadline = a11.get_deadline(action)

    def remaining_timeout():
        return max(deadline - a11.now(), a11.zero_duration())

    api_key = action.get_header(llm.LlmHeaders.API_KEY.value, decode=True)
    base_url = action.get_header(llm.LlmHeaders.BASE_URL.value, decode=True)
    model: str = (
        action.get_header(llm.LlmHeaders.MODEL.value, decode=True)
        or DEFAULT_MODEL
    )

    config = await action["config"].consume(
        CreateInteractionConfig, timeout=remaining_timeout(), allow_none=True
    )
    if config is None:
        config = CreateInteractionConfig()

    if not api_key and not config.vertex:
        import os

        api_key = os.environ.get("GEMINI_API_KEY", "") or os.environ.get(
            "GOOGLE_API_KEY", ""
        )
        if not api_key:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="API key is required.",
            ).to_exception()

    previous_interaction_id = ""
    conversation = Conversation()
    async for interaction in prepare_interaction_stream(
        action,
        action["interactions"],
        stateful=lambda sources: (
            config.state_mode != "full-history"
            and any(
                item.backend_specific_metadata.get(_GEMINI_INTERACTION_ID)
                for item in sources
            )
        ),
    ):
        interaction = conversation.feed_next_interaction(interaction)
        previous_interaction_id = interaction.id

    # Record the LLM span's model and input for tracing backends (e.g.
    # Langfuse). Guarded: tracing must never affect the interaction.
    if action.trace_id:
        try:
            action.set_span_name("Gemini interaction")
            action.set_span_attribute("gen_ai.system", "google")
            action.set_span_attribute("gen_ai.request.model", model)
            action.set_span_input(conversation.full_input)
        except Exception:
            logging.debug("failed to record LLM span input", exc_info=True)

    client = get_gemini_client(
        api_key,
        base_url=base_url,
        api_version=config.api_version,
        vertexai=config.vertex,
        project=config.project,
        location=config.location,
    )

    tools = await runner.collect_tools(action, deadline)
    gemini_tools = _build_tools(tools, config)
    generation_config = _build_generation_config(config)
    response_format = _build_response_format(config)

    state_mode = config.state_mode
    # "full-history" pins to replay; "last-id" always chains by id; "auto"
    # starts by chaining and flips this flag on the first unresolvable id.
    replay_full_history = state_mode == "full-history"

    async def build_create_kwargs(full: bool) -> dict[str, Any]:
        kwargs: dict[str, Any] = {
            "model": model,
            "input": (
                conversation.full_input
                if full
                else conversation.incremental_input
            ),
            "stream": True,
            "generation_config": generation_config,
        }
        if conversation.system_prompt:
            kwargs["system_instruction"] = conversation.system_prompt
        if gemini_tools:
            kwargs["tools"] = gemini_tools
        if not full and conversation.previous_server_interaction_id:
            kwargs["previous_interaction_id"] = (
                conversation.previous_server_interaction_id
            )
        if config.store is not None:
            kwargs["store"] = config.store
        if config.automatic_continuation is not None:
            kwargs["automatic_continuation"] = config.automatic_continuation
        if config.service_tier is not None:
            kwargs["service_tier"] = config.service_tier
        if config.cache_control is not None:
            kwargs["cache_control"] = config.cache_control
        if config.cached_content is not None:
            kwargs["cached_content"] = config.cached_content
        if config.response_modalities:
            kwargs["response_modalities"] = list(config.response_modalities)
        if response_format is not None:
            kwargs["response_format"] = response_format
        if config.response_mime_type is not None:
            kwargs["response_mime_type"] = config.response_mime_type
        if config.safety_settings:
            kwargs["safety_settings"] = [
                setting.model_dump(exclude_none=True)
                for setting in config.safety_settings
            ]
        if config.labels:
            kwargs["labels"] = dict(config.labels)
        if config.extra_body:
            kwargs["extra_body"] = dict(config.extra_body)
        if (timeout := _timeout_seconds(deadline)) is not None:
            kwargs["timeout"] = timeout

        kwargs["input"] = await prepare_messages(
            action, kwargs["input"], stateful=not full
        )
        return kwargs

    try:
        failed_rounds = llm.FailedToolRounds()
        while True:
            snapshot = None
            gemini_interaction_id = None
            continuation_ids: list[str] = []
            have_prev = bool(conversation.previous_server_interaction_id)
            reporter = UsageReporter(action, "gemini", model)
            await reporter.report(
                llm.UsageMetadata(
                    input_tokens_scope=(
                        "incremental"
                        if have_prev and not replay_full_history
                        else "context"
                    )
                ),
                complete=False,
            )

            try:
                if replay_full_history or not have_prev:
                    # Nothing to resume from — a fresh conversation, or the
                    # previous turn was produced by another backend — so the
                    # whole transcript has to be replayed.
                    stream = await client.aio.interactions.create(
                        **await build_create_kwargs(full=True)
                    )
                elif state_mode == "auto":
                    try:
                        stream = await client.aio.interactions.create(
                            **await build_create_kwargs(full=False)
                        )
                    except genai_errors.APIError as exc:
                        logging.warning(
                            "Could not resume Gemini interaction %s (%s);"
                            " falling back to full-history replay.",
                            conversation.previous_server_interaction_id,
                            exc,
                        )
                        replay_full_history = True
                        await reporter.report(
                            reporter.usage,
                            {"error": type(exc).__name__, "code": exc.code},
                            complete=False,
                            coverage="resume_attempt_usage_unreported",
                        )
                        reporter = UsageReporter(action, "gemini", model)
                        reporter.operation = "retry"
                        await reporter.report(
                            llm.UsageMetadata(), complete=False
                        )
                        stream = await client.aio.interactions.create(
                            **await build_create_kwargs(full=True)
                        )
                else:
                    # "last-id" with a resumable server-side interaction.
                    stream = await client.aio.interactions.create(
                        **await build_create_kwargs(full=False)
                    )
            except (
                genai_errors.APIError,
                genai_errors.ContinuationInterruptedError,
            ) as exc:
                raise _api_status(exc).to_exception() from exc

            # Continuation hops each reset step indices and report hop usage.
            completed_hop_steps: list[dict[str, Any]] = []
            hop_usages: list[llm.UsageMetadata] = []
            accumulator = _StepAccumulator()

            try:
                async with closing_stream(stream):
                    async for event in stream:
                        await action["event_stream"].put(provider_event(event))

                        event_type = event.event_type
                        candidate = getattr(event, "interaction", None)
                        candidate_status = (
                            str(getattr(candidate, "status", ""))
                            if candidate is not None
                            else ""
                        )
                        if (
                            candidate is not None
                            and getattr(candidate, "usage", None) is not None
                        ):
                            await reporter.report(
                                _build_usage_metadata(
                                    candidate.usage,
                                    incremental=(
                                        (have_prev and not replay_full_history)
                                        or bool(hop_usages)
                                    ),
                                ),
                                candidate.usage,
                                source_id=getattr(candidate, "id", None),
                                complete=event_type
                                in {
                                    "interaction.completed",
                                    "interaction.failed",
                                },
                            )

                        if event_type == "interaction.created":
                            gemini_interaction_id = event.interaction.id
                            if gemini_interaction_id:
                                continuation_ids.append(gemini_interaction_id)

                        elif event_type == "step.start":
                            accumulator.start(event.index, event.step)

                        elif event_type == "step.delta":
                            accumulator.delta(event.index, event.delta)

                            delta = event.delta
                            delta_type = getattr(delta, "type", None)
                            if delta_type == "text":
                                if delta.text:
                                    await output.put(text=delta.text)
                            elif delta_type == "thought_summary":
                                content = getattr(delta, "content", None)
                                if (
                                    content is not None
                                    and getattr(content, "type", None) == "text"
                                    and getattr(content, "text", None)
                                ):
                                    await output.put(thought=content.text)

                        elif event_type == "interaction.completed":
                            if candidate_status == "requires_continuation":
                                completed_hop_steps.extend(
                                    accumulator.finalize()
                                )
                                accumulator = _StepAccumulator()
                                if reporter.usage is not None:
                                    hop_usages.append(reporter.usage)
                                reporter = UsageReporter(
                                    action, "gemini", model
                                )
                                reporter.operation = "continuation"
                                await reporter.report(
                                    llm.UsageMetadata(
                                        input_tokens_scope="incremental"
                                    ),
                                    complete=False,
                                )
                            else:
                                snapshot = event.interaction

                        elif event_type == "error":
                            message = "Gemini interaction failed."
                            if event.error is not None and event.error.message:
                                message = event.error.message
                            raise Status(
                                code=StatusCode.INTERNAL, message=message
                            ).to_exception()
            except (
                genai_errors.APIError,
                genai_errors.ContinuationInterruptedError,
            ) as exc:
                raise _api_status(exc).to_exception() from exc

            # The completed event only carries metadata; the model's produced
            # steps are reconstructed from the streamed deltas across all hops.
            reconstructed_steps = completed_hop_steps + accumulator.finalize()
            tool_calls = _StepAccumulator.tool_calls(reconstructed_steps)

            if snapshot is None:
                raise Status(
                    code=StatusCode.DATA_LOSS,
                    message="No interaction could be accumulated.",
                ).to_exception()

            if str(snapshot.status) == "failed":
                raise Status(
                    code=StatusCode.INTERNAL,
                    message="Gemini reported a failed interaction.",
                ).to_exception()
            if str(snapshot.status) == "cancelled":
                raise Status(
                    code=StatusCode.CANCELLED,
                    message="Gemini interaction was cancelled.",
                ).to_exception()
            if str(snapshot.status) == "budget_exceeded":
                raise Status(
                    code=StatusCode.RESOURCE_EXHAUSTED,
                    message="Gemini interaction exceeded its budget.",
                ).to_exception()

            if hop_usages:
                all_usages = [
                    *hop_usages,
                    *([] if reporter.usage is None else [reporter.usage]),
                ]
                final_usage = summarize_usage(all_usages)
            else:
                final_usage = reporter.usage

            snapshot_model = str(snapshot.model) if snapshot.model else model
            content_dict = snapshot.model_dump(exclude_none=True)
            content_dict["steps"] = reconstructed_steps
            interaction = llm.Interaction(
                previous_interaction_id=previous_interaction_id,
                role=llm.Role.ASSISTANT,
                created_at_millis=a11.now().nanoseconds_since_epoch // 1000000,
                model=snapshot_model,
                content=[await asyncio.to_thread(a11.to_chunk, content_dict)],
                backend_specific_metadata=_build_backend_specific_metadata(
                    snapshot,
                    gemini_interaction_id,
                    continuation_ids=continuation_ids,
                ),
                usage_metadata=final_usage,
            )
            previous_interaction_id = interaction.id
            rejected = await llm.add_tool_calls_to_interaction(
                tool_calls, interaction, action.get_registry()
            )

            interaction = conversation.feed_next_interaction(interaction)

            await action["new_interactions"].put(interaction)
            if not interaction.action_calls and not rejected:
                if action.trace_id:
                    try:
                        action.set_span_output(content_dict)
                    except Exception:
                        logging.debug(
                            "failed to record LLM span output", exc_info=True
                        )
                break

            executed = await runner.execute_actions_from_interaction(
                interaction, action, action.get_registry(), rejected=rejected
            )

            call_names = {call.id: call.name for call in tool_calls}
            tool_output_interaction = llm.Interaction(
                previous_interaction_id=previous_interaction_id,
                role=llm.Role.USER,
                created_at_millis=a11.now().nanoseconds_since_epoch // 1000000,
                action_outputs=executed.outputs,
                backend_specific_metadata={
                    llm.BACKEND_METADATA_KEY: str(llm.Backend.GEMINI).encode(),
                    # Keep tool logs in metadata, outside model content.
                    **executed.log_metadata(),
                },
                content=[
                    a11.to_chunk(
                        {
                            "role": "user",
                            "content": await _build_tool_results_from_outputs(
                                executed, call_names, action=action
                            ),
                        }
                    )
                ],
            )
            previous_interaction_id = tool_output_interaction.id
            conversation.feed_next_interaction(
                await prepare_interaction_result(
                    action, tool_output_interaction
                )
            )

            await action["new_interactions"].put(tool_output_interaction)

            if not failed_rounds.record(executed):
                logging.warning(
                    "ending the conversation after %d rounds in which every"
                    " tool call failed",
                    failed_rounds.rounds,
                )
                break

    except StatusException:
        raise

    except Exception as e:
        tb = traceback.format_exc()
        raise Status(code=StatusCode.INTERNAL, message=tb).to_exception() from e

    else:
        await action["event_stream"].finalize()
        await action["text_output"].finalize()
        await action["thoughts"].finalize()
        await action["new_interactions"].finalize()

    finally:
        pass
