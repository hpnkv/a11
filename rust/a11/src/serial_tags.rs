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

//! Canonical A11 wire serialization tags and status chunk constants.
//!
//! Verified against `testdata/serial_tags.json` and `testdata/status_chunk.json`.

/// Canonical media types for values described by their format.
pub mod media_types {
    pub const JSON: &str = "application/json";
    pub const MSGPACK: &str = "application/x-msgpack";
    pub const TEXT: &str = "text/plain";
    pub const BYTES: &str = "application/octet-stream";
}

/// Status chunk wire constants.
pub mod status_chunk {
    pub const MIMETYPE: &str = "application/x-a11-status";
    pub const CLOSE_ATTRIBUTE: &str = "a11-close";
}

/// Canonical wire tags for core runtime types.
pub mod core {
    pub const CHUNK_METADATA: &str = "a11.ChunkMetadata";
    pub const CHUNK: &str = "a11.Chunk";
    pub const NODE_REF: &str = "a11.NodeRef";
    pub const NODE_FRAGMENT: &str = "a11.NodeFragment";
    pub const PORT: &str = "a11.Port";
    pub const ACTION_MESSAGE: &str = "a11.ActionMessage";
    pub const WIRE_MESSAGE: &str = "a11.WireMessage";
    pub const STATUS: &str = "a11.Status";
    pub const TIME: &str = "a11.Time";
    pub const DURATION: &str = "a11.Duration";
}

/// Canonical wire tags for SDK types.
pub mod sdk {
    pub const INTERACTION: &str = "a11.sdk.Interaction";
    pub const PEER: &str = "a11.sdk.Peer";
    pub const ACTION_CONFIG: &str = "a11.sdk.ActionConfig";
    pub const USAGE_METADATA: &str = "a11.sdk.UsageMetadata";
    pub const INTERACT_WITH_ANTIGRAVITY_CONFIG: &str = "a11.sdk.InteractWithAntigravityConfig";
    pub const INTERACT_WITH_CLAUDE_CONFIG: &str = "a11.sdk.InteractWithClaudeConfig";
    pub const INTERACT_WITH_CLAUDE_CODE_CONFIG: &str = "a11.sdk.InteractWithClaudeCodeConfig";
    pub const INTERACT_WITH_GEMINI_CONFIG: &str = "a11.sdk.InteractWithGeminiConfig";
    pub const INTERACT_WITH_GPT_CONFIG: &str = "a11.sdk.InteractWithGptConfig";
    pub const INTERACT_WITH_CODEX_CONFIG: &str = "a11.sdk.InteractWithCodexConfig";
    pub const INTERACT_WITH_OLLAMA_CONFIG: &str = "a11.sdk.InteractWithOllamaConfig";
    pub const INTERACT_WITH_OPENROUTER_CONFIG: &str = "a11.sdk.InteractWithOpenRouterConfig";
    pub const INTERACT_WITH_VLLM_CONFIG: &str = "a11.sdk.InteractWithVllmConfig";
    pub const INTERACT_WITH_GEMMA_CONFIG: &str = "a11.sdk.InteractWithGemmaConfig";
}

/// Canonical wire tags for audio SDK types.
pub mod audio {
    pub const AUDIO_BUFFER: &str = "a11.sdk.AudioBuffer";
    pub const AUDIO_INPUT_OPTIONS: &str = "a11.sdk.AudioInputOptions";
    pub const SPEECH_RECOGNIZER_OPTIONS: &str = "a11.sdk.SpeechRecognizerOptions";
    pub const AUDIO_DEVICE_INFO: &str = "a11.sdk.AudioDeviceInfo";
    pub const AUDIO_CONTROL_EVENT: &str = "a11.sdk.AudioControlEvent";
    pub const AUDIO_CAPTURE_EVENT: &str = "a11.sdk.AudioCaptureEvent";
    pub const TRANSCRIPTION_EVENT: &str = "a11.sdk.TranscriptionEvent";
}
