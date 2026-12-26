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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <pybind11/operators.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/typing.h>

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/future.h"
#include "a11/data/serializable.h"
#include "a11/io/internal/native_path.h"
#include "a11/json_codec.h"
#include "python/bindings.h"
#include "python/interop.h"
#include "python/native_types.h"
#include "sdk/audio/actions/audio_actions.h"
#include "sdk/audio/actions/audio_events.h"
#include "sdk/audio/actions/audio_serialization.h"
#include "sdk/audio/audio_buffer.h"
#include "sdk/audio/audio_input.h"
#include "sdk/audio/device.h"
#include "sdk/audio/model_registry.h"
#include "sdk/audio/speech_recognizer.h"

namespace a11::python {
namespace {

namespace audio = a11::sdk::audio;

/// A model-download progress callback as Python sees it.
using OnAudioProgressPython =
    py::typing::Optional<py::typing::Callable<void(py::int_, py::int_)>>;

/**
 * Wraps a Python progress callable for a model download.
 *
 * Invoked from the fiber doing the download, so it takes the GIL itself; a
 * callback that raises is warned about and dropped rather than failing a
 * download that is otherwise fine.
 */
audio::OnModelProgress AudioProgressFromPython(const py::object& on_progress) {
  if (on_progress.is_none()) {
    return {};
  }
  auto shared = std::shared_ptr<PyObject>(on_progress.inc_ref().ptr(),
                                          [](PyObject* absl_nonnull object) {
                                            DeferredPythonRefs::Retire(object);
                                          });
  return [shared](std::uint64_t done, std::uint64_t total) {
    py::gil_scoped_acquire acquire;
    try {
      py::reinterpret_borrow<py::object>(shared.get())(done, total);
    } catch (const py::error_already_set& error) {
      PyErr_WarnFormat(PyExc_RuntimeWarning, 1,
                       "a11 model progress callback raised: %s", error.what());
    }
  };
}

py::buffer_info AudioBufferView(audio::AudioBuffer& buffer) {
  const size_t max_dimension =
      static_cast<size_t>(std::numeric_limits<py::ssize_t>::max());
  if (!buffer.HasValidDimensions() || buffer.num_channels > max_dimension ||
      buffer.num_frames > max_dimension / sizeof(float)) {
    ThrowStatus(absl::InvalidArgumentError(
        "audio buffer dimensions cannot be exposed to Python"));
  }
  const auto frames = static_cast<py::ssize_t>(buffer.num_frames);
  const auto channels = static_cast<py::ssize_t>(buffer.num_channels);
  return py::buffer_info(buffer.samples.data(),
                         static_cast<py::ssize_t>(sizeof(float)),
                         /*format=*/"f", /*ndim=*/2, {channels, frames},
                         {static_cast<py::ssize_t>(sizeof(float)) * frames,
                          static_cast<py::ssize_t>(sizeof(float))},
                         /*readonly=*/true);
}

// Builds an AudioBuffer from any Python buffer-protocol object (bytes, a NumPy
// array, a CPU PyTorch tensor, ...).
bool IsCContiguous(const py::buffer_info& info) {
  if (info.itemsize <= 0 || info.size < 0 || info.ndim < 0 ||
      info.shape.size() != static_cast<size_t>(info.ndim) ||
      info.strides.size() != static_cast<size_t>(info.ndim)) {
    return false;
  }
  py::ssize_t expected = info.itemsize;
  for (py::ssize_t axis = info.ndim - 1; axis >= 0; --axis) {
    // `shape` and `strides` are indexed by size_t; the walk is signed because
    // it runs down to -1.
    const auto at = static_cast<size_t>(axis);
    if (info.shape[at] < 0) {
      return false;
    }
    if (info.shape[at] == 0) {
      return info.size == 0;
    }
    if (info.strides[at] != expected) {
      return false;
    }
    if (expected > std::numeric_limits<py::ssize_t>::max() / info.shape[at]) {
      return false;
    }
    expected *= info.shape[at];
  }
  return expected / info.itemsize == info.size;
}

audio::AudioBuffer MakeAudioBufferFromBuffer(const py::buffer& data,
                                             double sample_rate,
                                             int num_channels) {
  const py::buffer_info info = data.request();
  if (!IsCContiguous(info)) {
    ThrowStatus(absl::InvalidArgumentError(
        "audio samples must be a C-contiguous buffer"));
  }
  if (info.size > 0 && info.ptr == nullptr) {
    ThrowStatus(absl::InvalidArgumentError("audio buffer has no sample data"));
  }
  std::vector<float> samples;
  if (info.format == py::format_descriptor<float>::format() &&
      info.itemsize == static_cast<py::ssize_t>(sizeof(float))) {
    const auto* first = static_cast<const float*>(info.ptr);
    if (info.size > 0) {
      samples.assign(first, first + info.size);
    }
  } else if (info.itemsize == 1) {
    const auto byte_count = static_cast<size_t>(info.size);
    if (byte_count % sizeof(float) != 0) {
      ThrowStatus(absl::InvalidArgumentError(
          "raw audio bytes must be a whole number of float32 samples"));
    }
    samples.resize(byte_count / sizeof(float));
    if (byte_count > 0) {
      std::memcpy(samples.data(), info.ptr, byte_count);
    }
  } else {
    ThrowStatus(absl::InvalidArgumentError(
        "audio samples must be float32 or a raw byte buffer"));
  }

  size_t channels = num_channels > 0 ? static_cast<size_t>(num_channels) : 1;
  if (info.ndim == 2) {
    // A 2-D (channels, frames) buffer names its own channel count.
    channels = static_cast<size_t>(info.shape[0]);
  }
  if (channels == 0 || samples.size() % channels != 0) {
    ThrowStatus(absl::InvalidArgumentError(
        "sample count is not a multiple of the channel count"));
  }
  if (!(sample_rate > 0.0)) {
    ThrowStatus(
        absl::InvalidArgumentError("sample_rate must be a positive number"));
  }
  audio::AudioBuffer buffer;
  buffer.num_channels = channels;
  buffer.num_frames = samples.size() / channels;
  buffer.sample_rate = sample_rate;
  buffer.samples = std::move(samples);
  return buffer;
}

std::shared_ptr<audio::AudioInput> OpenAudioInput(
    const audio::AudioInputOptions& options) {
  absl::StatusOr<std::shared_ptr<audio::AudioInput>> input;
  {
    py::gil_scoped_release release;
    input = audio::AudioInput::Open(options);
  }
  return ValueOrThrow(std::move(input));
}

std::shared_ptr<audio::SpeechRecognizer> CreateSpeechRecognizer(
    std::string model, const py::object& source,
    audio::SpeechRecognizerOptions options) {
  enum class SourceKind { kDefault, kInput, kSubscription };
  SourceKind source_kind = SourceKind::kDefault;
  std::shared_ptr<audio::AudioInput> input;
  std::shared_ptr<audio::AudioSubscription> subscription;
  if (!source.is_none()) {
    if (py::isinstance<audio::AudioInput>(source)) {
      source_kind = SourceKind::kInput;
      input = source.cast<std::shared_ptr<audio::AudioInput>>();
    } else if (py::isinstance<audio::AudioSubscription>(source)) {
      source_kind = SourceKind::kSubscription;
      subscription = source.cast<std::shared_ptr<audio::AudioSubscription>>();
    } else {
      ThrowStatus(absl::InvalidArgumentError(
          "source must be an AudioInput, AudioSubscription, or None"));
    }
  }

  absl::StatusOr<std::shared_ptr<audio::SpeechRecognizer>> recognizer;
  {
    py::gil_scoped_release release;
    switch (source_kind) {
      case SourceKind::kDefault:
        recognizer = audio::SpeechRecognizer::CreateShared(std::move(model),
                                                           std::move(options));
        break;
      case SourceKind::kInput:
        recognizer = audio::SpeechRecognizer::CreateShared(
            std::move(model), std::move(input), std::move(options));
        break;
      case SourceKind::kSubscription:
        recognizer = audio::SpeechRecognizer::CreateShared(
            std::move(model), std::move(subscription), std::move(options));
        break;
    }
  }
  return ValueOrThrow(std::move(recognizer));
}

absl::StatusOr<std::pair<audio::OnTranscription, audio::OnRecognitionDone>>
MakeRecognitionCallbacks(const py::object& on_transcription,
                         const py::object& on_done) {
  absl::StatusOr<std::shared_ptr<AsyncPythonCallback>> transcription =
      AsyncPythonCallback::Create(on_transcription);
  if (!transcription.ok()) {
    return transcription.status();
  }
  absl::StatusOr<std::shared_ptr<AsyncPythonCallback>> done =
      AsyncPythonCallback::Create(on_done);
  if (!done.ok()) {
    return done.status();
  }
  audio::OnTranscription native_transcription =
      [callback = std::move(*transcription)](std::optional<std::string> piece) {
        return callback->Call(std::move(piece));
      };
  audio::OnRecognitionDone native_done = [callback = std::move(*done)]() {
    return callback->Call();
  };
  return std::pair(std::move(native_transcription), std::move(native_done));
}

// Release for a Python type held as an ActionPortSchema typeinfo handle.
void ReleaseAudioTypeInfo(void* object) {
  DeferredPythonRefs::Retire(static_cast<PyObject*>(object));
}

std::shared_ptr<void> TypeInfoFromClass(const py::object& cls) {
  Py_INCREF(cls.ptr());
  return {cls.ptr(), &ReleaseAudioTypeInfo};
}

// Resolves the Python class a port's typeinfo should point at from the type tag
// embedded in the port's declared media type; str for text/plain; else empty.
std::shared_ptr<void> TypeInfoForPort(const py::module_& native,
                                      std::string_view port_type) {
  const std::pair<std::string_view, const char*> kByTag[] = {
      {audio::kAudioBufferTypeTag, "AudioBuffer"},
      {audio::kAudioInputOptionsTypeTag, "AudioInputOptions"},
      {audio::kSpeechRecognizerOptionsTypeTag, "SpeechRecognizerOptions"},
      {audio::kAudioDeviceInfoTypeTag, "AudioDeviceInfo"},
      {audio::kAudioControlEventTypeTag, "AudioControlEvent"},
      {audio::kAudioCaptureEventTypeTag, "AudioCaptureEvent"},
      {audio::kTranscriptionEventTypeTag, "TranscriptionEvent"},
  };
  for (const auto& [tag, attr] : kByTag) {
    if (absl::StrContains(port_type, absl::StrCat("type=", tag))) {
      return TypeInfoFromClass(native.attr(attr));
    }
  }
  if (port_type == "text/plain") {
    return TypeInfoFromClass(py::reinterpret_borrow<py::object>(
        reinterpret_cast<PyObject*>(&PyUnicode_Type)));
  }
  return nullptr;
}

void AttachTypeInfo(a11::actions::ActionSchema& schema,
                    const py::module_& native) {
  for (auto& [name, port] : schema.inputs) {
    port.typeinfo = TypeInfoForPort(native, port.type);
  }
  for (auto& [name, port] : schema.outputs) {
    port.typeinfo = TypeInfoForPort(native, port.type);
  }
}

// One audio Action, ready to register: its name, its schema with the bound
// Python audio classes attached as port typeinfo (C++ cannot fabricate those),
// and its native handler.
struct AudioActionEntry {
  std::string_view name;
  a11::actions::ActionSchema schema;
  a11::actions::ActionHandler handler;
};

// The four audio Actions in protocol order. Both the Python export and
// RegisterAudioActionsPy build from this, so they cannot drift apart.
std::vector<AudioActionEntry> AudioActionEntries() {
  if (const absl::Status status = audio::EnsureAudioTypesRegistered();
      !status.ok()) {
    ThrowStatus(status);
  }
  const py::module_ native = py::module_::import("a11._native");
  std::vector<AudioActionEntry> entries;
  const auto add = [&](std::string_view name, a11::actions::ActionSchema schema,
                       a11::actions::ActionHandler handler) {
    AttachTypeInfo(schema, native);
    entries.push_back(AudioActionEntry{.name = name,
                                       .schema = std::move(schema),
                                       .handler = std::move(handler)});
  };
  add(audio::kListAudioInputsAction, audio::ListAudioInputsSchema(),
      audio::ListAudioInputsHandler());
  add(audio::kCaptureAudioAction, audio::CaptureAudioSchema(),
      audio::CaptureAudioHandler());
  add(audio::kCaptureTranscriptionAction, audio::CaptureTranscriptionSchema(),
      audio::CaptureTranscriptionHandler());
  add(audio::kTranscribeAudioAction, audio::TranscribeAudioSchema(),
      audio::TranscribeAudioHandler());
  return entries;
}

// Returns the audio Actions as (name, schema, handler) triples.
// a11.sdk.audio.actions is the typed surface over this; PyActionTriples is what
// spells the element types out for the stub.
PyActionTriples AudioActionsPy() {
  py::list result;
  for (AudioActionEntry& entry : AudioActionEntries()) {
    result.append(py::make_tuple(
        py::str(std::string(entry.name)), py::cast(std::move(entry.schema)),
        py::cast(NativeActionHandler(std::move(entry.handler)))));
  }
  return result;
}

// Registers every C++ audio Action on `registry`.
void RegisterAudioActionsPy(
    const std::shared_ptr<a11::actions::ActionRegistry>& registry) {
  if (registry == nullptr) {
    ThrowStatus(absl::InvalidArgumentError("registry must not be None"));
  }
  for (AudioActionEntry& entry : AudioActionEntries()) {
    if (const absl::Status status =
            registry->Register(std::string(entry.name), std::move(entry.schema),
                               std::move(entry.handler));
        !status.ok()) {
      ThrowStatus(status);
    }
  }
}

void BindAudioEvents(py::module_& module) {
  py::class_<audio::AudioControlEvent>(
      module, "AudioControlEvent",
      "A command on an Action's control_events input; 'stop' finishes capture "
      "gracefully.")
      .def(py::init([](std::string_view command) {
             absl::StatusOr<audio::AudioControlEvent::Command> parsed =
                 audio::ParseControlCommand(command);
             if (!parsed.ok()) {
               ThrowStatus(parsed.status());
             }
             return audio::AudioControlEvent{*parsed};
           }),
           "Construct a control event.", py::arg("command") = "stop")
      .def_static("stop", &audio::AudioControlEvent::Stop,
                  "A stop command that finishes capture gracefully.")
      .def_property(
          "command",
          [](const audio::AudioControlEvent& self) {
            return std::string(audio::ToString(self.command));
          },
          [](audio::AudioControlEvent& self, std::string_view value) {
            absl::StatusOr<audio::AudioControlEvent::Command> parsed =
                audio::ParseControlCommand(value);
            if (!parsed.ok()) {
              ThrowStatus(parsed.status());
            }
            self.command = *parsed;
          },
          "The command name, e.g. 'stop'.")
      .def(py::self == py::self)
      .def("__repr__", [](const audio::AudioControlEvent& self) {
        return absl::StrCat("AudioControlEvent(command='",
                            audio::ToString(self.command), "')");
      });

  py::class_<audio::AudioCaptureEvent>(
      module, "AudioCaptureEvent",
      "A capture lifecycle or dropped-buffer notification from capture_audio.")
      .def(py::init([](std::string_view kind, std::uint64_t dropped) {
             absl::StatusOr<audio::AudioCaptureEvent::Kind> parsed =
                 audio::ParseCaptureKind(kind);
             if (!parsed.ok()) {
               ThrowStatus(parsed.status());
             }
             audio::AudioCaptureEvent event{*parsed, dropped};
             if (const absl::Status valid = event.Validate(); !valid.ok()) {
               ThrowStatus(valid);
             }
             return event;
           }),
           "Construct a capture event.", py::arg("kind") = "started",
           py::arg("dropped") = 0)
      .def_static("started", &audio::AudioCaptureEvent::Started)
      .def_static("stopped", &audio::AudioCaptureEvent::Stopped)
      .def_static("buffers_dropped", &audio::AudioCaptureEvent::BuffersDropped,
                  py::arg("count"))
      .def_property(
          "kind",
          [](const audio::AudioCaptureEvent& self) {
            return std::string(audio::ToString(self.kind));
          },
          [](audio::AudioCaptureEvent& self, std::string_view value) {
            absl::StatusOr<audio::AudioCaptureEvent::Kind> parsed =
                audio::ParseCaptureKind(value);
            if (!parsed.ok()) {
              ThrowStatus(parsed.status());
            }
            self.kind = *parsed;
          },
          "The event kind: 'started', 'buffers_dropped' or 'stopped'.")
      .def_readwrite("dropped", &audio::AudioCaptureEvent::dropped,
                     "Buffers dropped since the previous event.")
      .def(py::self == py::self)
      .def("__repr__", [](const audio::AudioCaptureEvent& self) {
        return absl::StrCat("AudioCaptureEvent(kind='",
                            audio::ToString(self.kind),
                            "', dropped=", self.dropped, ")");
      });

  py::class_<audio::TranscriptionEvent>(
      module, "TranscriptionEvent",
      "A capture/inference lifecycle notification from capture_transcription.")
      .def(py::init([](std::string_view kind) {
             absl::StatusOr<audio::TranscriptionEvent::Kind> parsed =
                 audio::ParseTranscriptionKind(kind);
             if (!parsed.ok()) {
               ThrowStatus(parsed.status());
             }
             return audio::TranscriptionEvent{*parsed};
           }),
           "Construct a transcription event.",
           py::arg("kind") = "capture_started")
      .def_static("capture_started", &audio::TranscriptionEvent::CaptureStarted)
      .def_static("inference_started",
                  &audio::TranscriptionEvent::InferenceStarted)
      .def_static("inference_stopped",
                  &audio::TranscriptionEvent::InferenceStopped)
      .def_static("capture_stopped", &audio::TranscriptionEvent::CaptureStopped)
      .def_property(
          "kind",
          [](const audio::TranscriptionEvent& self) {
            return std::string(audio::ToString(self.kind));
          },
          [](audio::TranscriptionEvent& self, std::string_view value) {
            absl::StatusOr<audio::TranscriptionEvent::Kind> parsed =
                audio::ParseTranscriptionKind(value);
            if (!parsed.ok()) {
              ThrowStatus(parsed.status());
            }
            self.kind = *parsed;
          },
          "The event kind, e.g. 'inference_started'.")
      .def(py::self == py::self)
      .def("__repr__", [](const audio::TranscriptionEvent& self) {
        return absl::StrCat("TranscriptionEvent(kind='",
                            audio::ToString(self.kind), "')");
      });
}

}  // namespace

void BindAudio(py::module_& module) {
  py::class_<audio::DeviceInfo>(
      module, "AudioDeviceInfo",
      "Static metadata describing one host audio device.")
      .def_readonly("index", &audio::DeviceInfo::index,
                    "PortAudio device index, stable within a process run.")
      .def_readonly("name", &audio::DeviceInfo::name, "Human-readable name.")
      .def_readonly("host_api", &audio::DeviceInfo::host_api,
                    "Host API backing the device (e.g. Core Audio, ALSA).")
      .def_readonly("max_input_channels",
                    &audio::DeviceInfo::max_input_channels,
                    "Maximum capture channels the device offers.")
      .def_readonly("max_output_channels",
                    &audio::DeviceInfo::max_output_channels,
                    "Maximum playback channels the device offers.")
      .def_readonly("default_sample_rate",
                    &audio::DeviceInfo::default_sample_rate,
                    "Default sample rate in hertz.")
      .def_property_readonly(
          "default_low_input_latency",
          [](const audio::DeviceInfo& self) -> NativeDuration {
            return NativeDuration(self.default_low_input_latency);
          },
          "Suggested latency for interactive input use.")
      .def_property_readonly(
          "default_high_input_latency",
          [](const audio::DeviceInfo& self) -> NativeDuration {
            return NativeDuration(self.default_high_input_latency);
          },
          "Suggested latency for robust, buffered input use.")
      .def_readonly("is_default_input", &audio::DeviceInfo::is_default_input,
                    "Whether this is the host default input device.")
      .def_readonly("is_default_output", &audio::DeviceInfo::is_default_output,
                    "Whether this is the host default output device.")
      .def("__repr__", [](const audio::DeviceInfo& self) {
        return "<AudioDeviceInfo index=" + std::to_string(self.index) +
               " name='" + self.name + "'>";
      });

  py::class_<audio::AudioBuffer>(
      module, "AudioBuffer",
      "A captured block of samples stored channel-major (planar). Use "
      "`memoryview(buffer)` for a zero-copy (channels x frames) float view, or "
      "`channel(i)` for one channel.",
      py::buffer_protocol())
      .def_buffer(&AudioBufferView)
      .def(py::init(&MakeAudioBufferFromBuffer),
           "Build an AudioBuffer from a buffer-protocol object (bytes, a NumPy "
           "array, a CPU PyTorch tensor, ...). Samples are read as "
           "channel-major "
           "float32 (raw bytes are reinterpreted as float32); a 2-D buffer's "
           "first dimension is the channel count.",
           py::arg("data"), py::arg("sample_rate"), py::arg("num_channels") = 1)
      .def_property_readonly(
          "num_channels",
          [](const audio::AudioBuffer& self) { return self.num_channels; },
          "Number of channels in this buffer.")
      .def_property_readonly(
          "num_frames",
          [](const audio::AudioBuffer& self) { return self.num_frames; },
          "Number of samples per channel in this buffer.")
      .def_property_readonly(
          "sample_rate",
          [](const audio::AudioBuffer& self) { return self.sample_rate; },
          "Sample rate, in hertz, the samples were captured at.")
      .def_property_readonly(
          "end_time",
          [](const audio::AudioBuffer& self) -> NativeTime {
            return NativeTime(self.end_time);
          },
          "Best-effort instant the final sample in this buffer was taken.");

  py::class_<audio::AudioInputOptions>(
      module, "AudioInputOptions",
      "How an AudioInput opens its capture stream.")
      .def(py::init([](int device_index, std::string device_name,
                       double sample_rate, int channels, size_t block_frames,
                       size_t ring_blocks, size_t buffer_frames) {
             audio::AudioInputOptions options{
                 .device_index = device_index,
                 .device_name = std::move(device_name),
                 .sample_rate = sample_rate,
                 .channels = channels,
                 .block_frames = block_frames,
                 .ring_blocks = ring_blocks,
                 .buffer_frames = buffer_frames,
             };
             if (const absl::Status valid = options.Validate(); !valid.ok()) {
               ThrowStatus(valid);
             }
             return options;
           }),
           "Construct validated audio input options.",
           py::arg("device_index") = -1, py::arg("device_name") = "",
           py::arg("sample_rate") = 0.0, py::arg("channels") = 0,
           py::arg("block_frames") = 256, py::arg("ring_blocks") = 32,
           py::arg("buffer_frames") = 0)
      .def_readwrite("device_index", &audio::AudioInputOptions::device_index,
                     "Device index to capture from, or negative for default.")
      .def_readwrite("device_name", &audio::AudioInputOptions::device_name,
                     "Input device name to capture from; empty selects by "
                     "index or the default input.")
      .def_readwrite("sample_rate", &audio::AudioInputOptions::sample_rate,
                     "Requested sample rate in hertz, or 0 for the default.")
      .def_readwrite("channels", &audio::AudioInputOptions::channels,
                     "Requested channel count, or 0 for the device's count.")
      .def_readwrite("block_frames", &audio::AudioInputOptions::block_frames,
                     "Frames per PortAudio callback block.")
      .def_readwrite("ring_blocks", &audio::AudioInputOptions::ring_blocks,
                     "Depth of the internal callback-to-fiber ring, in blocks.")
      .def_readwrite("buffer_frames", &audio::AudioInputOptions::buffer_frames,
                     "Frames per delivered subscription buffer, or 0 for the "
                     "block size.")
      .def(
          "__eq__",
          [](const audio::AudioInputOptions& self,
             const audio::AudioInputOptions& other) {
            return self.device_index == other.device_index &&
                   self.device_name == other.device_name &&
                   self.sample_rate == other.sample_rate &&
                   self.channels == other.channels &&
                   self.block_frames == other.block_frames &&
                   self.ring_blocks == other.ring_blocks &&
                   self.buffer_frames == other.buffer_frames;
          },
          py::is_operator());

  py::class_<audio::SpeechRecognizerOptions>(
      module, "SpeechRecognizerOptions",
      "Configuration for whisper.cpp transcription, a cheap energy VAD gate, "
      "and optional whisper.cpp Silero neural VAD.")
      .def(
          py::init([](std::string model, std::string language, bool translate,
                      int inference_threads, bool use_gpu, bool flash_attention,
                      bool use_context, std::string initial_prompt,
                      size_t subscription_buffer_millis, float vad_threshold,
                      float vad_noise_ratio, size_t vad_window_millis,
                      size_t min_speech_millis, size_t min_silence_millis,
                      size_t speech_pad_millis, size_t max_speech_seconds,
                      std::string vad_model, float silero_threshold) {
            audio::SpeechRecognizerOptions options{
                .model = std::move(model),
                .language = std::move(language),
                .translate = translate,
                .inference_threads = inference_threads,
                .use_gpu = use_gpu,
                .flash_attention = flash_attention,
                .use_context = use_context,
                .initial_prompt = std::move(initial_prompt),
                .subscription_buffer_millis = subscription_buffer_millis,
                .vad_threshold = vad_threshold,
                .vad_noise_ratio = vad_noise_ratio,
                .vad_window_millis = vad_window_millis,
                .min_speech_millis = min_speech_millis,
                .min_silence_millis = min_silence_millis,
                .speech_pad_millis = speech_pad_millis,
                .max_speech_seconds = max_speech_seconds,
                .vad_model = std::move(vad_model),
                .silero_threshold = silero_threshold,
            };
            const absl::Status valid = options.Validate();
            if (!valid.ok()) {
              ThrowStatus(valid);
            }
            return options;
          }),
          "Construct validated speech recognition options.",
          py::arg("model") = "", py::arg("language") = "auto",
          py::arg("translate") = false, py::arg("inference_threads") = 0,
          py::arg("use_gpu") = true, py::arg("flash_attention") = true,
          py::arg("use_context") = false, py::arg("initial_prompt") = "",
          py::arg("subscription_buffer_millis") = 100,
          py::arg("vad_threshold") = 0.01f, py::arg("vad_noise_ratio") = 2.5f,
          py::arg("vad_window_millis") = 20, py::arg("min_speech_millis") = 250,
          py::arg("min_silence_millis") = 600,
          py::arg("speech_pad_millis") = 160,
          py::arg("max_speech_seconds") = 30, py::arg("vad_model") = "",
          py::arg("silero_threshold") = 0.5f)
      .def_readwrite("model", &audio::SpeechRecognizerOptions::model,
                     "Path to the whisper.cpp model; used by the transcription "
                     "action (empty is rejected there).")
      .def_readwrite("language", &audio::SpeechRecognizerOptions::language,
                     "Whisper language code, or 'auto'.")
      .def_readwrite("translate", &audio::SpeechRecognizerOptions::translate,
                     "Translate speech to English.")
      .def_readwrite("inference_threads",
                     &audio::SpeechRecognizerOptions::inference_threads,
                     "Decoder threads, or zero for the bounded default.")
      .def_readwrite("use_gpu", &audio::SpeechRecognizerOptions::use_gpu,
                     "Use a compiled GPU backend when available.")
      .def_readwrite("flash_attention",
                     &audio::SpeechRecognizerOptions::flash_attention,
                     "Use flash attention when supported.")
      .def_readwrite("use_context",
                     &audio::SpeechRecognizerOptions::use_context,
                     "Carry decoder context between utterances.")
      .def_readwrite("initial_prompt",
                     &audio::SpeechRecognizerOptions::initial_prompt,
                     "Optional initial decoder prompt.")
      .def_readwrite(
          "subscription_buffer_millis",
          &audio::SpeechRecognizerOptions::subscription_buffer_millis,
          "Duration of internally-created capture buffers.")
      .def_readwrite("vad_threshold",
                     &audio::SpeechRecognizerOptions::vad_threshold,
                     "Absolute RMS speech threshold.")
      .def_readwrite("vad_noise_ratio",
                     &audio::SpeechRecognizerOptions::vad_noise_ratio,
                     "Speech threshold relative to learned noise.")
      .def_readwrite("vad_window_millis",
                     &audio::SpeechRecognizerOptions::vad_window_millis,
                     "RMS analysis window duration.")
      .def_readwrite("min_speech_millis",
                     &audio::SpeechRecognizerOptions::min_speech_millis,
                     "Minimum voiced duration accepted.")
      .def_readwrite("min_silence_millis",
                     &audio::SpeechRecognizerOptions::min_silence_millis,
                     "Silence needed to endpoint speech.")
      .def_readwrite("speech_pad_millis",
                     &audio::SpeechRecognizerOptions::speech_pad_millis,
                     "Audio retained around an utterance.")
      .def_readwrite("max_speech_seconds",
                     &audio::SpeechRecognizerOptions::max_speech_seconds,
                     "Maximum utterance duration before splitting.")
      .def_readwrite("vad_model", &audio::SpeechRecognizerOptions::vad_model,
                     "Path to a Silero VAD model; empty disables Silero VAD.")
      .def_readwrite("silero_threshold",
                     &audio::SpeechRecognizerOptions::silero_threshold,
                     "Silero speech-probability threshold in (0, 1].");

  py::classh<audio::AudioSubscription>(
      module, "AudioSubscription",
      "A live subscription delivering fixed-size buffers from an AudioInput.")
      .def_property_readonly("buffer_size",
                             &audio::AudioSubscription::buffer_size,
                             "Frames per channel in every delivered buffer.")
      .def_property_readonly("channels", &audio::AudioSubscription::channels,
                             "Number of channels in every delivered buffer.")
      .def_property_readonly(
          "sample_rate", &audio::AudioSubscription::sample_rate,
          "Sample rate, in hertz, of every delivered buffer.")
      .def_property_readonly(
          "dropped", &audio::AudioSubscription::dropped,
          "Buffers dropped because this subscription fell behind.")
      .def(
          "read",
          [](const std::shared_ptr<audio::AudioSubscription>& self) {
            // Without the GIL: starting a read takes the buffer's
            // fiber-aware lock, and a producer holding it may need the GIL.
            return FutureToPython(WithoutGil([&] { return self->Read(); }));
          },
          "Await the next captured buffer for this subscription.")
      .def(
          "close",
          [](audio::AudioSubscription& self) {
            py::gil_scoped_release release;
            self.Close();
          },
          "Stop delivering; stops capture if this was the last subscription.");

  py::classh<audio::AudioInput>(
      module, "AudioInput",
      "A capturable input device that samples continuously while at least one "
      "subscription is alive.")
      .def(py::init(&OpenAudioInput),
           "Resolve the device and validate options without starting capture.",
           py::arg("options") = audio::AudioInputOptions{})
      .def_static(
          "open", &OpenAudioInput,
          "Resolve the device and validate options without starting capture.",
          py::arg("options") = audio::AudioInputOptions{})
      .def_property_readonly(
          "device", [](const audio::AudioInput& self) { return self.device(); },
          "The captured device's metadata.")
      .def_property_readonly(
          "name", [](const audio::AudioInput& self) { return self.name(); },
          "The captured device's name.")
      .def_property_readonly(
          "device_index",
          [](const audio::AudioInput& self) { return self.device_index(); },
          "The captured device's index.")
      .def_property_readonly(
          "sample_rate",
          [](const audio::AudioInput& self) { return self.sample_rate(); },
          "Sample rate, in hertz, capture runs at.")
      .def_property_readonly(
          "channels",
          [](const audio::AudioInput& self) { return self.channels(); },
          "Number of channels every subscription receives.")
      .def_property_readonly(
          "capturing",
          [](const audio::AudioInput& self) { return self.capturing(); },
          "Whether a capture stream is currently open.")
      .def(
          "subscribe",
          [](const std::shared_ptr<audio::AudioInput>& self,
             size_t buffer_size) {
            absl::StatusOr<std::shared_ptr<audio::AudioSubscription>>
                subscription;
            {
              py::gil_scoped_release release;
              subscription = self->Subscribe(buffer_size);
            }
            return ValueOrThrow(std::move(subscription));
          },
          "Begin receiving buffers of `buffer_size` frames per channel.",
          py::arg("buffer_size"));

  py::classh<audio::SpeechRecognizer>(
      module, "SpeechRecognizer",
      "Restartable local automatic speech recognizer backed by whisper.cpp. A "
      "cheap energy gate endpoints utterances so silence never reaches the "
      "decoder; a Silero VAD model, when configured, then filters each "
      "utterance to genuine speech before inference.")
      .def(py::init(&CreateSpeechRecognizer),
           "Load a whisper.cpp GGML/GGUF model. `source` may be an AudioInput, "
           "an AudioSubscription, or None for the default input.",
           py::arg("model"), py::arg("source") = py::none(),
           py::arg("options") = audio::SpeechRecognizerOptions{})
      .def_static("create", &CreateSpeechRecognizer,
                  "Load a model and construct a speech recognizer.",
                  py::arg("model"), py::arg("source") = py::none(),
                  py::arg("options") = audio::SpeechRecognizerOptions{})
      .def(
          "start",
          [](const std::shared_ptr<audio::SpeechRecognizer>& self,
             const py::object& on_transcription, const py::object& on_done) {
            absl::StatusOr<
                std::pair<audio::OnTranscription, audio::OnRecognitionDone>>
                callbacks = MakeRecognitionCallbacks(on_transcription, on_done);
            if (!callbacks.ok()) {
              return FutureToPython(a11::FailedTask(callbacks.status()));
            }
            a11::Task started;
            {
              py::gil_scoped_release release;
              started = self->Start(std::move(callbacks->first),
                                    std::move(callbacks->second));
            }
            return FutureToPython(std::move(started));
          },
          "Start capture and deliver awaited text/None and done callbacks.",
          py::arg("on_transcription"), py::arg("on_done"))
      .def(
          "stop",
          [](audio::SpeechRecognizer& self) {
            a11::Task stopped;
            {
              py::gil_scoped_release release;
              stopped = self.Stop();
            }
            return FutureToPython(std::move(stopped));
          },
          "Request an orderly stop and await terminal callbacks.")
      .def_property_readonly("running", &audio::SpeechRecognizer::running,
                             "Whether a recognition run is active.")
      .def_property_readonly("model", &audio::SpeechRecognizer::model,
                             "Path of the loaded whisper model.")
      .def_property_readonly(
          "options", &audio::SpeechRecognizer::options,
          "The validated native options used by this recognizer.")
      .def(
          "get_status",
          [](const audio::SpeechRecognizer& self) -> NativeStatus {
            return NativeStatus(self.GetStatus());
          },
          "Return the current or final recognition status.");

  module.def(
      "list_audio_devices",
      [] {
        absl::StatusOr<std::vector<audio::DeviceInfo>> devices;
        {
          py::gil_scoped_release release;
          devices = audio::ListDevices();
        }
        return ValueOrThrow(std::move(devices));
      },
      "Return metadata for every audio device, in index order.");
  module.def(
      "default_audio_input_device",
      [] {
        absl::StatusOr<audio::DeviceInfo> device;
        {
          py::gil_scoped_release release;
          device = audio::DefaultInputDevice();
        }
        return ValueOrThrow(std::move(device));
      },
      "Return metadata for the host's default input device.");
  module.def(
      "audio_device_info",
      [](int index) {
        absl::StatusOr<audio::DeviceInfo> device;
        {
          py::gil_scoped_release release;
          device = audio::DeviceInfoAt(index);
        }
        return ValueOrThrow(std::move(device));
      },
      "Return metadata for the audio device at `index`.", py::arg("index"));

  module.def(
      "audio_device_info_to_json",
      [](const audio::DeviceInfo& device) {
        return ValueWithoutGil([&]() -> absl::StatusOr<std::string> {
          ABSL_ASSIGN_OR_RETURN(auto json, audio::A11ToJson(device));
          return DumpJson(json, "AudioDeviceInfo JSON");
        });
      },
      py::arg("device"),
      "Encode device metadata with A11's native JSON codec.");
  module.def(
      "audio_device_info_from_json",
      [](std::string_view text) {
        return ValueWithoutGil([&]() -> absl::StatusOr<audio::DeviceInfo> {
          ABSL_ASSIGN_OR_RETURN(auto json,
                                ParseJson(text, "AudioDeviceInfo JSON"));
          return audio::A11FromJson(data::TypeTag<audio::DeviceInfo>{}, json);
        });
      },
      py::arg("text"), "Decode device metadata with A11's native JSON codec.");

  module.def(
      "audio_buffer_to_msgpack",
      [](const audio::AudioBuffer& buffer) {
        absl::StatusOr<std::string> bytes = audio::A11ToMsgpackBytes(buffer);
        return py::bytes(ValueOrThrow(std::move(bytes)));
      },
      "Encode an AudioBuffer to A11's MessagePack representation.",
      py::arg("buffer"));
  module.def(
      "audio_buffer_from_msgpack",
      [](const py::bytes& data) {
        absl::StatusOr<audio::AudioBuffer> buffer =
            audio::A11FromMsgpackBytes(a11::data::TypeTag<audio::AudioBuffer>{},
                                       static_cast<std::string>(data));
        return ValueOrThrow(std::move(buffer));
      },
      "Decode an AudioBuffer from A11's MessagePack representation.",
      py::arg("data"));

  py::class_<audio::AudioModelSpec>(module, "AudioModelSpec")
      .def_readonly("name", &audio::AudioModelSpec::name,
                    "The shorthand it is known by.")
      .def_readonly("filename", &audio::AudioModelSpec::filename,
                    "Cache filename, ggml-<name>.bin.")
      .def_readonly("url", &audio::AudioModelSpec::url,
                    "Where the artifact is fetched from.")
      .def_readonly("sha1", &audio::AudioModelSpec::sha1,
                    "Published SHA-1, as lowercase hex.")
      .def_readonly("size_mib", &audio::AudioModelSpec::size_mib,
                    "Approximate size in MiB.")
      .def("__repr__", [](const audio::AudioModelSpec& spec) {
        return absl::StrCat("AudioModelSpec('", spec.name, "')");
      });

  module.def("asr_model_shorthands", &audio::AsrModelShorthands,
             "The accepted transcription-model shorthands, in a stable order.");
  module.def("vad_model_shorthands", &audio::VadModelShorthands,
             "The accepted VAD-model shorthands.");
  module.def(
      "lookup_asr_model",
      [](std::string_view shorthand) {
        return ValueOrThrow(audio::LookupAsrModel(shorthand));
      },
      "Look up a transcription model by shorthand.", py::arg("shorthand"));
  module.def(
      "lookup_vad_model",
      [](std::string_view shorthand) {
        return ValueOrThrow(audio::LookupVadModel(shorthand));
      },
      "Look up a VAD model by shorthand.", py::arg("shorthand"));
  module.def(
      "audio_model_cache_dir",
      [] { return io::internal::NativePathBytes(audio::ModelCacheDir()); },
      "The directory shorthand models are cached in.");
  module.def(
      "resolve_asr_model",
      [](std::string spec, const OnAudioProgressPython& on_progress) {
        audio::OnModelProgress progress = AudioProgressFromPython(on_progress);
        return FutureToPythonAs<py::str>(
            WithoutGil([&] {
              return audio::ResolveAsrModel(std::move(spec),
                                            std::move(progress));
            }),
            [](const std::string& path) -> py::object {
              return py::str(path);
            });
      },
      "Resolve a transcription model shorthand or path to a local file, "
      "downloading it if needed. Awaitable.",
      py::arg("spec"), py::arg("on_progress") = py::none());
  module.def(
      "resolve_vad_model",
      [](std::string spec, const OnAudioProgressPython& on_progress) {
        audio::OnModelProgress progress = AudioProgressFromPython(on_progress);
        return FutureToPythonAs<py::str>(
            WithoutGil([&] {
              return audio::ResolveVadModel(std::move(spec),
                                            std::move(progress));
            }),
            [](const std::string& path) -> py::object {
              return py::str(path);
            });
      },
      "Resolve a VAD model shorthand or path to a local file, downloading it "
      "if needed. An empty spec resolves to an empty path. Awaitable.",
      py::arg("spec"), py::arg("on_progress") = py::none());
  module.attr("DEFAULT_ASR_MODEL") = std::string(audio::kDefaultAsrModel);
  module.attr("DEFAULT_VAD_MODEL") = std::string(audio::kDefaultVadModel);

  BindAudioEvents(module);
  module.def("audio_actions", &AudioActionsPy,
             "Return the audio Actions as (name, schema, handler) triples in "
             "protocol order, each schema's ports already wired to the "
             "matching audio type and their serializers installed.");
  module.def("register_audio_actions", &RegisterAudioActionsPy,
             py::arg("registry"),
             "Register every audio Action on `registry`, wiring each port's "
             "typeinfo to the matching audio type and ensuring their "
             "serializers are installed.");
}

}  // namespace a11::python
