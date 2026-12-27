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

#include "sdk/audio/internal/capture_backend.h"

#include <memory>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <portaudio.h>

#include "a11/time.h"
#include "sdk/audio/internal/portaudio_session.h"

namespace a11::sdk::audio::internal {
namespace {

class PortAudioCaptureSession final : public CaptureSession {
 public:
  explicit PortAudioCaptureSession(std::shared_ptr<PortAudioSession> session)
      : session_(std::move(session)) {}

 private:
  std::shared_ptr<PortAudioSession> session_;
};

DeviceInfo BuildDeviceInfo(int index, const PaDeviceInfo& info) {
  DeviceInfo device;
  device.index = index;
  device.name = info.name == nullptr ? "" : info.name;
  const PaHostApiInfo* host = Pa_GetHostApiInfo(info.hostApi);
  device.host_api = host != nullptr && host->name != nullptr ? host->name : "";
  device.max_input_channels = info.maxInputChannels;
  device.max_output_channels = info.maxOutputChannels;
  device.default_sample_rate = info.defaultSampleRate;
  device.default_low_input_latency = absl::Seconds(info.defaultLowInputLatency);
  device.default_high_input_latency =
      absl::Seconds(info.defaultHighInputLatency);
  device.is_default_input = index == Pa_GetDefaultInputDevice();
  device.is_default_output = index == Pa_GetDefaultOutputDevice();
  return device;
}

int PaCallback(const void* input, void*, unsigned long frame_count,
               const PaStreamCallbackTimeInfo*, PaStreamCallbackFlags,
               void* user_data) {
  auto* ring = static_cast<SampleRing*>(user_data);
  if (input != nullptr && frame_count > 0) {
    ring->Push(static_cast<const float*>(input),
               static_cast<size_t>(frame_count), a11::Now());
  }
  return paContinue;
}

}  // namespace

absl::StatusOr<std::shared_ptr<CaptureSession>> AcquireCaptureSession() {
  ABSL_ASSIGN_OR_RETURN(auto session, PortAudioSession::Acquire());
  return std::make_shared<PortAudioCaptureSession>(std::move(session));
}

absl::StatusOr<std::vector<DeviceInfo>> BackendListDevices() {
  ABSL_ASSIGN_OR_RETURN(const auto session, PortAudioSession::Acquire());
  const PaDeviceIndex count = Pa_GetDeviceCount();
  if (count < 0) {
    return PaErrorToStatus("Pa_GetDeviceCount", count);
  }
  std::vector<DeviceInfo> devices;
  devices.reserve(static_cast<size_t>(count));
  for (PaDeviceIndex index = 0; index < count; ++index) {
    const PaDeviceInfo* info = Pa_GetDeviceInfo(index);
    if (info != nullptr) {
      devices.push_back(BuildDeviceInfo(index, *info));
    }
  }
  return devices;
}

absl::StatusOr<DeviceInfo> BackendDefaultInputDevice() {
  ABSL_ASSIGN_OR_RETURN(const auto session, PortAudioSession::Acquire());
  const PaDeviceIndex index = Pa_GetDefaultInputDevice();
  if (index == paNoDevice) {
    return absl::NotFoundError("No default input device is available");
  }
  const PaDeviceInfo* info = Pa_GetDeviceInfo(index);
  if (info == nullptr) {
    return absl::NotFoundError("Default input device metadata is unavailable");
  }
  return BuildDeviceInfo(index, *info);
}

absl::StatusOr<DeviceInfo> BackendDeviceInfoAt(int index) {
  ABSL_ASSIGN_OR_RETURN(const auto session, PortAudioSession::Acquire());
  const PaDeviceIndex count = Pa_GetDeviceCount();
  if (count < 0) {
    return PaErrorToStatus("Pa_GetDeviceCount", count);
  }
  if (index < 0 || index >= count) {
    return absl::OutOfRangeError(absl::StrCat(
        "Audio device index ", index, " is out of range [0, ", count, ")"));
  }
  const PaDeviceInfo* info = Pa_GetDeviceInfo(index);
  if (info == nullptr) {
    return absl::NotFoundError(
        absl::StrCat("Metadata for audio device ", index, " is unavailable"));
  }
  return BuildDeviceInfo(index, *info);
}

absl::StatusOr<void* absl_nonnull> OpenAndStartCaptureStream(
    const DeviceInfo& device, int channels, double sample_rate,
    size_t block_frames, SampleRing* absl_nonnull ring) {
  PaStreamParameters input_parameters = {};
  input_parameters.device = device.index;
  input_parameters.channelCount = channels;
  input_parameters.sampleFormat = paFloat32;
  input_parameters.suggestedLatency =
      absl::ToDoubleSeconds(device.default_low_input_latency);
  input_parameters.hostApiSpecificStreamInfo = nullptr;

  PaStream* stream = nullptr;
  PaError error = Pa_OpenStream(&stream, &input_parameters, nullptr,
                                sample_rate, block_frames, paNoFlag,
                                &PaCallback, ring);
  if (error != paNoError) {
    return PaErrorToStatus("Pa_OpenStream", error);
  }
  error = Pa_StartStream(stream);
  if (error != paNoError) {
    Pa_CloseStream(stream);
    return PaErrorToStatus("Pa_StartStream", error);
  }
  return stream;
}

void StopAndCloseCaptureStream(void* absl_nullable stream) {
  if (stream == nullptr) {
    return;
  }
  auto* pa_stream = static_cast<PaStream*>(stream);
  Pa_StopStream(pa_stream);
  Pa_CloseStream(pa_stream);
}

}  // namespace a11::sdk::audio::internal
