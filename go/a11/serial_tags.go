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

package a11

// Canonical media types and status chunk metadata constants pinned to testdata/.
const (
	MediaTypeJSON    = "application/json"
	MediaTypeMsgpack = "application/x-msgpack"
	MediaTypeText    = "text/plain"
	MediaTypeBytes   = "application/octet-stream"

	StatusChunkMimetype       = "application/x-a11-status"
	StatusChunkCloseAttribute = "a11-close"
)

// Canonical core wire tags pinned to testdata/serial_tags.json.
const (
	TagChunkMetadata = "a11.ChunkMetadata"
	TagChunk         = "a11.Chunk"
	TagNodeRef       = "a11.NodeRef"
	TagNodeFragment  = "a11.NodeFragment"
	TagPort          = "a11.Port"
	TagActionMessage = "a11.ActionMessage"
	TagWireMessage   = "a11.WireMessage"
	TagStatus        = "a11.Status"
	TagTime          = "a11.Time"
	TagDuration      = "a11.Duration"
)

// Canonical SDK wire tags pinned to testdata/serial_tags.json.
const (
	TagInteraction                   = "a11.sdk.Interaction"
	TagPeer                          = "a11.sdk.Peer"
	TagActionConfig                  = "a11.sdk.ActionConfig"
	TagUsageMetadata                 = "a11.sdk.UsageMetadata"
	TagInteractWithAntigravityConfig = "a11.sdk.InteractWithAntigravityConfig"
	TagInteractWithClaudeConfig      = "a11.sdk.InteractWithClaudeConfig"
	TagInteractWithClaudeCodeConfig  = "a11.sdk.InteractWithClaudeCodeConfig"
	TagInteractWithGeminiConfig      = "a11.sdk.InteractWithGeminiConfig"
	TagInteractWithGptConfig         = "a11.sdk.InteractWithGptConfig"
	TagInteractWithCodexConfig       = "a11.sdk.InteractWithCodexConfig"
	TagInteractWithOllamaConfig      = "a11.sdk.InteractWithOllamaConfig"
	TagInteractWithOpenRouterConfig  = "a11.sdk.InteractWithOpenRouterConfig"
	TagInteractWithVllmConfig        = "a11.sdk.InteractWithVllmConfig"
	TagInteractWithGemmaConfig       = "a11.sdk.InteractWithGemmaConfig"
)

// Canonical audio SDK wire tags pinned to testdata/serial_tags.json.
const (
	TagAudioBuffer             = "a11.sdk.AudioBuffer"
	TagAudioInputOptions       = "a11.sdk.AudioInputOptions"
	TagSpeechRecognizerOptions = "a11.sdk.SpeechRecognizerOptions"
	TagAudioDeviceInfo         = "a11.sdk.AudioDeviceInfo"
	TagAudioControlEvent       = "a11.sdk.AudioControlEvent"
	TagAudioCaptureEvent       = "a11.sdk.AudioCaptureEvent"
	TagTranscriptionEvent      = "a11.sdk.TranscriptionEvent"
)

// SerialTags exposes the canonical tag tables keyed by testdata/serial_tags.json names.
var SerialTags = struct {
	MediaTypes map[string]string
	Core       map[string]string
	SDK        map[string]string
	Audio      map[string]string
}{
	MediaTypes: map[string]string{
		"json":    MediaTypeJSON,
		"msgpack": MediaTypeMsgpack,
		"text":    MediaTypeText,
		"bytes":   MediaTypeBytes,
	},
	Core: map[string]string{
		"chunk_metadata": TagChunkMetadata,
		"chunk":          TagChunk,
		"node_ref":       TagNodeRef,
		"node_fragment":  TagNodeFragment,
		"port":           TagPort,
		"action_message": TagActionMessage,
		"wire_message":   TagWireMessage,
		"status":         TagStatus,
		"time":           TagTime,
		"duration":       TagDuration,
	},
	SDK: map[string]string{
		"interaction":                      TagInteraction,
		"peer":                             TagPeer,
		"action_config":                    TagActionConfig,
		"usage_metadata":                   TagUsageMetadata,
		"interact_with_antigravity_config": TagInteractWithAntigravityConfig,
		"interact_with_claude_config":      TagInteractWithClaudeConfig,
		"interact_with_claude_code_config": TagInteractWithClaudeCodeConfig,
		"interact_with_gemini_config":      TagInteractWithGeminiConfig,
		"interact_with_gpt_config":         TagInteractWithGptConfig,
		"interact_with_codex_config":       TagInteractWithCodexConfig,
		"interact_with_ollama_config":      TagInteractWithOllamaConfig,
		"interact_with_openrouter_config":  TagInteractWithOpenRouterConfig,
		"interact_with_vllm_config":        TagInteractWithVllmConfig,
		"interact_with_gemma_config":       TagInteractWithGemmaConfig,
	},
	Audio: map[string]string{
		"audio_buffer":              TagAudioBuffer,
		"audio_input_options":       TagAudioInputOptions,
		"speech_recognizer_options": TagSpeechRecognizerOptions,
		"audio_device_info":         TagAudioDeviceInfo,
		"audio_control_event":       TagAudioControlEvent,
		"audio_capture_event":       TagAudioCaptureEvent,
		"transcription_event":       TagTranscriptionEvent,
	},
}
