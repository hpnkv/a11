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

/// Canonical status-chunk wire constants matching `testdata/status_chunk.json`.
public enum A11StatusChunk {
  public static let mimetype = "application/x-a11-status"
  public static let closeAttribute = "a11-close"
  public static let detailsPayloadTypeURL = "type.a11.dev/status-details+json"
}

/// Canonical A11 wire media types and serialization tags matching `testdata/serial_tags.json`.
public enum A11SerialTags {
  public enum MediaTypes {
    public static let json = "application/json"
    public static let msgpack = "application/x-msgpack"
    public static let text = "text/plain"
    public static let bytes = "application/octet-stream"
  }

  public enum Core {
    public static let chunkMetadata = "a11.ChunkMetadata"
    public static let chunk = "a11.Chunk"
    public static let nodeRef = "a11.NodeRef"
    public static let nodeFragment = "a11.NodeFragment"
    public static let port = "a11.Port"
    public static let actionMessage = "a11.ActionMessage"
    public static let wireMessage = "a11.WireMessage"
    public static let status = "a11.Status"
    public static let time = "a11.Time"
    public static let duration = "a11.Duration"
  }

  public enum SDK {
    public static let interaction = "a11.sdk.Interaction"
    public static let peer = "a11.sdk.Peer"
    public static let actionConfig = "a11.sdk.ActionConfig"
    public static let usageMetadata = "a11.sdk.UsageMetadata"
    public static let interactWithAntigravityConfig = "a11.sdk.InteractWithAntigravityConfig"
    public static let interactWithClaudeConfig = "a11.sdk.InteractWithClaudeConfig"
    public static let interactWithClaudeCodeConfig = "a11.sdk.InteractWithClaudeCodeConfig"
    public static let interactWithGeminiConfig = "a11.sdk.InteractWithGeminiConfig"
    public static let interactWithGptConfig = "a11.sdk.InteractWithGptConfig"
    public static let interactWithCodexConfig = "a11.sdk.InteractWithCodexConfig"
    public static let interactWithOllamaConfig = "a11.sdk.InteractWithOllamaConfig"
    public static let interactWithOpenRouterConfig = "a11.sdk.InteractWithOpenRouterConfig"
    public static let interactWithVllmConfig = "a11.sdk.InteractWithVllmConfig"
    public static let interactWithGemmaConfig = "a11.sdk.InteractWithGemmaConfig"
  }

  public enum Audio {
    public static let audioBuffer = "a11.sdk.AudioBuffer"
    public static let audioInputOptions = "a11.sdk.AudioInputOptions"
    public static let speechRecognizerOptions = "a11.sdk.SpeechRecognizerOptions"
    public static let audioDeviceInfo = "a11.sdk.AudioDeviceInfo"
    public static let audioControlEvent = "a11.sdk.AudioControlEvent"
    public static let audioCaptureEvent = "a11.sdk.AudioCaptureEvent"
    public static let transcriptionEvent = "a11.sdk.TranscriptionEvent"
  }
}
