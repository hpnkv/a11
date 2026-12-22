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

from typing import Any, ClassVar, Literal

from pydantic import BaseModel, Field

import a11
from a11.data import serial_tags
from a11.sdk.llm import Interaction, InteractionAdapter, LlmHeaders, Role
from a11.sdk.llm_context.config import LLM_CONTEXT_HEADERS
from a11.status import Status, StatusCode

# Conversation state modes for the Interactions API:
# "last-id" chains by server-stored id; "full-history" replays every step;
# "auto" falls back to full history when an id cannot be resolved.
StateMode = Literal["full-history", "last-id", "auto"]

ThinkingLevel = Literal["minimal", "low", "medium", "high", "xhigh"]
ServiceTier = Literal["flex", "standard", "priority", "deferred"]
ResponseModality = Literal["text", "image", "audio", "video", "document"]
ToolChoiceMode = Literal["auto", "any", "none", "validated"]
GoogleSearchType = Literal[
    "web_search", "image_search", "enterprise_web_search"
]
HarmCategory = Literal[
    "hate_speech",
    "dangerous_content",
    "harassment",
    "sexually_explicit",
    "civic_integrity",
    "image_hate",
    "image_dangerous_content",
    "image_harassment",
    "image_sexually_explicit",
    "jailbreak",
]
SafetyThreshold = Literal[
    "block_low_and_above",
    "block_medium_and_above",
    "block_only_high",
    "block_none",
    "off",
]


class GeminiAllowedTools(BaseModel):
    """Restrict which declared tools the model may invoke."""

    mode: ToolChoiceMode | None = Field(
        default=None,
        description="Function-calling mode for the allowed tool list.",
        exclude_if=lambda x: x is None,
    )
    tools: list[str] = Field(
        default_factory=list,
        description="Tool names permitted under this choice config.",
        exclude_if=lambda x: not x,
    )


class GeminiToolChoiceConfig(BaseModel):
    """Fine-grained tool choice configuration."""

    allowed_tools: GeminiAllowedTools | None = Field(
        default=None,
        description="Restrict callable tools and mode.",
        exclude_if=lambda x: x is None,
    )


class GeminiImageConfig(BaseModel):
    """Configuration for generated image outputs."""

    aspect_ratio: str | None = Field(
        default=None,
        description="Target aspect ratio such as '1:1' or '16:9'.",
        exclude_if=lambda x: x is None,
    )
    image_size: str | None = Field(
        default=None,
        description="Target output resolution such as '1K', '2K', or '4K'.",
        exclude_if=lambda x: x is None,
    )


class GeminiSpeechConfig(BaseModel):
    """Configuration for synthesized speech output."""

    voice: str | None = Field(
        default=None,
        description="Voice identifier for speech output.",
        exclude_if=lambda x: x is None,
    )
    language: str | None = Field(
        default=None,
        description="BCP-47 language tag for speech output.",
        exclude_if=lambda x: x is None,
    )
    speaker: str | None = Field(
        default=None,
        description="Speaker label for multi-speaker synthesis.",
        exclude_if=lambda x: x is None,
    )


class GeminiGoogleSearchConfig(BaseModel):
    """Options for the built-in Google Search grounding tool."""

    search_types: list[GoogleSearchType] = Field(
        default_factory=list,
        description="Search channels to enable (web, image, enterprise).",
        exclude_if=lambda x: not x,
    )


class GeminiGoogleMapsConfig(BaseModel):
    """Options for the built-in Google Maps grounding tool."""

    latitude: float | None = Field(
        default=None,
        description="User latitude for location-grounded queries.",
        exclude_if=lambda x: x is None,
    )
    longitude: float | None = Field(
        default=None,
        description="User longitude for location-grounded queries.",
        exclude_if=lambda x: x is None,
    )
    enable_widget: bool | None = Field(
        default=None,
        description="Request a Google Maps widget context token.",
        exclude_if=lambda x: x is None,
    )


class GeminiFileSearchConfig(BaseModel):
    """Options for the built-in File Search retrieval tool."""

    file_search_store_names: list[str] = Field(
        default_factory=list,
        description="Resource names of file search stores to query.",
        exclude_if=lambda x: not x,
    )
    metadata_filter: str | None = Field(
        default=None,
        description="Filter expression applied to store metadata.",
        exclude_if=lambda x: x is None,
    )
    top_k: int | None = Field(
        default=None,
        description="Maximum semantic retrieval chunks to return.",
        exclude_if=lambda x: x is None,
    )


class GeminiMcpServerConfig(BaseModel):
    """Remote MCP server exposed directly to Gemini on the server side."""

    name: str = Field(description="Server identifier.")
    url: str = Field(description="Streamable HTTP endpoint for the server.")
    headers: dict[str, str] = Field(
        default_factory=dict,
        description="HTTP headers sent with MCP requests.",
        exclude_if=lambda x: not x,
    )
    allowed_tools: list[GeminiAllowedTools] = Field(
        default_factory=list,
        description="Tool allow-list filters for this MCP server.",
        exclude_if=lambda x: not x,
    )


class GeminiComputerUseConfig(BaseModel):
    """Options for Gemini's built-in computer-use tool."""

    environment: str | None = Field(
        default=None,
        description="Target UI environment such as 'browser'.",
        exclude_if=lambda x: x is None,
    )
    excluded_predefined_functions: list[str] = Field(
        default_factory=list,
        description="Predefined UI actions to disable.",
        exclude_if=lambda x: not x,
    )
    enable_prompt_injection_detection: bool | None = Field(
        default=None,
        description="Enable prompt-injection detection on UI observations.",
        exclude_if=lambda x: x is None,
    )
    disabled_safety_policies: list[str] = Field(
        default_factory=list,
        description="Safety policy identifiers to disable.",
        exclude_if=lambda x: not x,
    )


class GeminiSafetySetting(BaseModel):
    """Content safety threshold for one harm category."""

    type: HarmCategory
    threshold: SafetyThreshold
    method: str | None = Field(
        default=None,
        description="Optional safety scoring method.",
        exclude_if=lambda x: x is None,
    )


class CreateInteractionConfig(BaseModel):
    """Parameters for starting a Gemini interaction.

    These map onto `google.genai` Interactions API (`interactions.create`)
    generation controls, output formats, caching, server-side tools, safety
    settings, and endpoint options. Registry-backed A11 actions are surfaced
    separately through the `tools` input port.
    """

    A11_SERIAL_TAG: ClassVar[str] = serial_tags.INTERACT_WITH_GEMINI_CONFIG

    max_output_tokens: int = Field(
        default=10240,
        description="Maximum number of tokens to generate per step.",
    )
    temperature: float | None = Field(
        default=None,
        description="Sampling temperature.",
        exclude_if=lambda x: x is None,
    )
    top_p: float | None = Field(
        default=None,
        description="Nucleus-sampling probability.",
        exclude_if=lambda x: x is None,
    )
    seed: int | None = Field(
        default=None,
        description="Best-effort deterministic sampling seed.",
        exclude_if=lambda x: x is None,
    )
    stop_sequences: list[str] = Field(
        default_factory=list,
        description="Strings that terminate generation.",
        exclude_if=lambda x: not x,
    )
    state_mode: StateMode = Field(
        default="auto",
        description=(
            "How to carry conversation state across turns: resume by"
            " `previous_interaction_id` (`last-id`), replay the whole"
            " transcript every turn (`full-history`), or try the former and"
            " fall back to the latter (`auto`)."
        ),
        exclude_if=lambda x: x == "auto",
    )
    store: bool | None = Field(
        default=None,
        description=(
            "Whether Gemini persists the interaction server-side for later"
            " `previous_interaction_id` resumption."
        ),
        exclude_if=lambda x: x is None,
    )
    automatic_continuation: bool | None = Field(
        default=None,
        description=(
            "Whether the SDK automatically resumes decode hops when the"
            " response returns `requires_continuation`."
        ),
        exclude_if=lambda x: x is None,
    )
    thinking_level: ThinkingLevel | None = Field(
        default=None,
        description="How much internal reasoning the model may spend.",
        exclude_if=lambda x: x is None,
    )
    thinking_summaries: bool | Literal["auto", "none"] = Field(
        default=False,
        description="Stream summaries of the model's reasoning as it thinks.",
        exclude_if=lambda x: x is False,
    )
    tool_choice: ToolChoiceMode | GeminiToolChoiceConfig | None = Field(
        default=None,
        description="Tool selection policy for the model.",
        exclude_if=lambda x: x is None,
    )
    stream_function_call_arguments: bool | None = Field(
        default=None,
        description="Stream function-call argument JSON incrementally.",
        exclude_if=lambda x: x is None,
    )
    service_tier: ServiceTier | None = Field(
        default=None,
        description="Inference service tier (`flex`, `standard`, `priority`).",
        exclude_if=lambda x: x is None,
    )
    cache_control: Literal["off"] | dict[str, Any] | None = Field(
        default=None,
        description="Request-level prefix caching control (such as `'off'`).",
        exclude_if=lambda x: x is None,
    )
    cached_content: str | None = Field(
        default=None,
        description="Resource name of an explicit cached content context.",
        exclude_if=lambda x: x is None,
    )
    response_modalities: list[ResponseModality] = Field(
        default_factory=list,
        description="Output modalities requested from the model.",
        exclude_if=lambda x: not x,
    )
    json_output: bool = Field(
        default=False,
        description="Constrain text output to JSON (`application/json`).",
        exclude_if=lambda x: not x,
    )
    json_schema: dict[str, Any] | None = Field(
        default=None,
        description="JSON Schema enforced on structured text output.",
        exclude_if=lambda x: x is None,
    )
    response_format: dict[str, Any] | list[dict[str, Any]] | None = Field(
        default=None,
        description="Explicit polymorphic Interactions API `response_format`.",
        exclude_if=lambda x: x is None,
    )
    response_mime_type: str | None = Field(
        default=None,
        description="Response MIME type when using `response_format`.",
        exclude_if=lambda x: x is None,
    )
    image_config: GeminiImageConfig | None = Field(
        default=None,
        description="Image generation aspect ratio and resolution options.",
        exclude_if=lambda x: x is None,
    )
    speech_config: GeminiSpeechConfig | list[GeminiSpeechConfig] | None = Field(
        default=None,
        description="Speech synthesis voice and speaker options.",
        exclude_if=lambda x: x is None,
    )
    google_search: bool | GeminiGoogleSearchConfig = Field(
        default=False,
        description="Enable the built-in Google Search grounding tool.",
        exclude_if=lambda x: x is False,
    )
    code_execution: bool = Field(
        default=False,
        description="Enable the built-in code execution tool.",
        exclude_if=lambda x: not x,
    )
    url_context: bool = Field(
        default=False,
        description="Enable the built-in URL context tool.",
        exclude_if=lambda x: not x,
    )
    google_maps: bool | GeminiGoogleMapsConfig = Field(
        default=False,
        description="Enable the built-in Google Maps grounding tool.",
        exclude_if=lambda x: x is False,
    )
    file_search: GeminiFileSearchConfig | None = Field(
        default=None,
        description="Enable the built-in File Search retrieval tool.",
        exclude_if=lambda x: x is None,
    )
    mcp_servers: list[GeminiMcpServerConfig] = Field(
        default_factory=list,
        description="Remote MCP servers offered directly to Gemini.",
        exclude_if=lambda x: not x,
    )
    computer_use: GeminiComputerUseConfig | None = Field(
        default=None,
        description="Enable Gemini's built-in computer-use tool.",
        exclude_if=lambda x: x is None,
    )
    safety_settings: list[GeminiSafetySetting] = Field(
        default_factory=list,
        description="Safety thresholds overriding model defaults.",
        exclude_if=lambda x: not x,
    )
    labels: dict[str, str] = Field(
        default_factory=dict,
        description="User-defined billing and tracing labels.",
        exclude_if=lambda x: not x,
    )
    api_version: str | None = Field(
        default=None,
        description="Gemini API version override (for example, `'v1beta'`).",
        exclude_if=lambda x: x is None,
    )
    vertex: bool = Field(
        default=False,
        description="Route requests through Vertex AI / Gemini Enterprise.",
        exclude_if=lambda x: not x,
    )
    project: str | None = Field(
        default=None,
        description="Google Cloud project ID for Vertex AI mode.",
        exclude_if=lambda x: x is None,
    )
    location: str | None = Field(
        default=None,
        description="Google Cloud region for Vertex AI mode.",
        exclude_if=lambda x: x is None,
    )
    extra_body: dict[str, Any] = Field(
        default_factory=dict,
        description="Additional fields merged into the Interactions request.",
        exclude_if=lambda x: not x,
    )


DEFAULT_MODEL = "gemini-3.8-flash"


INTERACT_WITH_GEMINI_SCHEMA = a11.ActionSchema(
    name="interact_with_gemini",
    description=(
        "Run a streamed conversational turn through the Gemini Interactions"
        " API."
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
            typeinfo=CreateInteractionConfig,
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
            "Gemini API key; defaults to GEMINI_API_KEY or GOOGLE_API_KEY.",
        ),
        LlmHeaders.BASE_URL: a11.ActionHeaderSchema(
            LlmHeaders.BASE_URL, "Gemini API base URL override."
        ),
        LlmHeaders.MODEL: a11.ActionHeaderSchema(
            LlmHeaders.MODEL, f"Model to run; defaults to {DEFAULT_MODEL}."
        ),
        LlmHeaders.ALLOWED_LLM_ACTIONS: a11.ActionHeaderSchema(
            LlmHeaders.ALLOWED_LLM_ACTIONS,
            "The allowed LLM action (tool) name patterns, comma-separated.",
        ),
    },
)


def make_text_message_interaction(
    text: str, system_prompt: str = "", role: Role = Role.USER
) -> Interaction:
    """Build an `Interaction` carrying a single text part.

    The content is the backend-neutral ``{"role", "content": [text part]}``
    envelope, which every backend reads without a normalisation round-trip, so
    plain text messages stay portable across a mid-conversation model switch.
    """
    if role == Role.SYSTEM:
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="Gemini does not support a system role as message content.",
        ).to_exception()

    role_str = "model" if role == Role.ASSISTANT else "user"
    system_instructions = [a11.to_chunk(system_prompt)] if system_prompt else []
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


def get_interaction_content(interaction: Interaction) -> dict[str, Any]:
    if not interaction.content or len(interaction.content) > 1:
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="Expected exactly one content item.",
        ).to_exception()

    return a11.from_chunk(interaction.content[0], obj_type=dict)


def get_output_text_from_interaction(interaction: Interaction) -> str:
    """Extract the model's text from an assistant interaction's content.

    An assistant interaction stores the completed Gemini interaction dump; the
    text lives in `output_text` (when present) or in the `model_output` step's
    text content parts.
    """
    content = get_interaction_content(interaction)

    if content.get("output_text"):
        return content["output_text"]

    if isinstance(content.get("content"), str):
        return content["content"]
    if isinstance(content.get("content"), list):
        return "".join(
            part.get("text", "")
            for part in content["content"]
            if isinstance(part, dict) and part.get("type") == "text"
        )

    texts: list[str] = []
    for step in content.get("steps") or []:
        if step.get("type") != "model_output":
            continue
        for part in step.get("content") or []:
            if part.get("type") == "text":
                texts.append(part.get("text", ""))
    return "".join(texts)


class GeminiInteractionAdapter(InteractionAdapter):
    def __init__(self, interaction: Interaction):
        self._interaction = interaction

    @staticmethod
    def make_text_message_interaction(
        text: str, system_prompt: str = "", role: Role = Role.USER
    ) -> Interaction:
        return make_text_message_interaction(text, system_prompt, role)

    def get_message_text(self) -> str:
        return get_output_text_from_interaction(self._interaction)
