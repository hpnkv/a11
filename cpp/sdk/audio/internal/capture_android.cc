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

#include <aaudio/AAudio.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/base/thread_annotations.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>

#include "a11/time.h"
#include "thread/boost_primitives.h"

namespace a11::sdk::audio::internal {
namespace {

struct DevicesProviderSlot {
  thread::Mutex mu;
  AndroidAudioDevicesProvider provider ABSL_GUARDED_BY(mu);
};

DevicesProviderSlot& GlobalDevicesProvider() {
  static absl::NoDestructor<DevicesProviderSlot> slot;
  return *slot;
}

AndroidAudioDevicesProvider CurrentDevicesProvider() {
  auto& slot = GlobalDevicesProvider();
  thread::MutexLock lock(&slot.mu);
  return slot.provider;
}

class AAudioCaptureSession final : public CaptureSession {};

struct AAudioCaptureHandle {
  AAudioStream* stream = nullptr;
  SampleRing* ring = nullptr;
  std::atomic<bool> disconnected{false};
};

absl::Status AAudioResultToStatus(std::string_view op, aaudio_result_t res) {
  const char* text = AAudio_convertResultToText(res);
  const std::string msg =
      absl::StrCat(op, " failed: ", text != nullptr ? text : "unknown");
  switch (res) {
    case AAUDIO_ERROR_ILLEGAL_ARGUMENT:
    case AAUDIO_ERROR_INVALID_FORMAT:
    case AAUDIO_ERROR_INVALID_RATE:
      return absl::InvalidArgumentError(msg);
    case AAUDIO_ERROR_UNAVAILABLE:
    case AAUDIO_ERROR_DISCONNECTED:
      return absl::UnavailableError(msg);
    case AAUDIO_ERROR_NO_MEMORY:
      return absl::ResourceExhaustedError(msg);
    case AAUDIO_ERROR_TIMEOUT:
      return absl::DeadlineExceededError(msg);
    default:
      return absl::InternalError(msg);
  }
}

// Realtime AAudio callback: copies interleaved float32 samples into SampleRing
// with no allocations, blocking calls, or logging.
aaudio_data_callback_result_t OnAudioData(AAudioStream*, void* user_data,
                                          void* audio_data,
                                          int32_t num_frames) {
  auto* handle = static_cast<AAudioCaptureHandle*>(user_data);
  if (handle != nullptr && handle->ring != nullptr && audio_data != nullptr &&
      num_frames > 0) {
    handle->ring->Push(static_cast<const float*>(audio_data),
                       static_cast<size_t>(num_frames), a11::Now());
  }
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void OnAudioError(AAudioStream*, void* user_data, aaudio_result_t) {
  auto* handle = static_cast<AAudioCaptureHandle*>(user_data);
  if (handle != nullptr) {
    handle->disconnected.store(true, std::memory_order_release);
  }
}

DeviceInfo MakeDefaultAndroidDevice() {
  DeviceInfo dev;
  dev.index = 0;
  dev.name = "Android Default Microphone";
  dev.host_api = "AAudio";
  dev.max_input_channels = 2;
  dev.max_output_channels = 0;
  dev.default_sample_rate = 48000.0;
  dev.default_low_input_latency = absl::Milliseconds(10);
  dev.default_high_input_latency = absl::Milliseconds(40);
  dev.is_default_input = true;
  dev.is_default_output = false;
  return dev;
}

}  // namespace

void SetAndroidAudioDevicesProvider(AndroidAudioDevicesProvider provider) {
  auto& slot = GlobalDevicesProvider();
  thread::MutexLock lock(&slot.mu);
  slot.provider = std::move(provider);
}

absl::StatusOr<std::shared_ptr<CaptureSession>> AcquireCaptureSession() {
  return std::make_shared<AAudioCaptureSession>();
}

absl::StatusOr<std::vector<DeviceInfo>> BackendListDevices() {
  if (auto provider = CurrentDevicesProvider(); provider) {
    auto devices = provider();
    if (devices.ok() && !devices->empty()) {
      return devices;
    }
  }
  return std::vector<DeviceInfo>{MakeDefaultAndroidDevice()};
}

absl::StatusOr<DeviceInfo> BackendDefaultInputDevice() {
  auto devices = BackendListDevices();
  if (!devices.ok() || devices->empty()) {
    return MakeDefaultAndroidDevice();
  }
  for (const auto& d : *devices) {
    if (d.is_default_input) {
      return d;
    }
  }
  return devices->front();
}

absl::StatusOr<DeviceInfo> BackendDeviceInfoAt(int index) {
  auto devices = BackendListDevices();
  if (!devices.ok()) {
    return devices.status();
  }
  if (index < 0 || static_cast<size_t>(index) >= devices->size()) {
    return absl::OutOfRangeError(absl::StrCat("Audio device index ", index,
                                              " is out of range [0, ",
                                              devices->size(), ")"));
  }
  return (*devices)[static_cast<size_t>(index)];
}

absl::StatusOr<void* absl_nonnull> OpenAndStartCaptureStream(
    const DeviceInfo& device, int channels, double sample_rate,
    size_t block_frames, SampleRing* absl_nonnull ring) {
  AAudioStreamBuilder* builder = nullptr;
  aaudio_result_t res = AAudio_createStreamBuilder(&builder);
  if (res != AAUDIO_OK || builder == nullptr) {
    return AAudioResultToStatus("AAudio_createStreamBuilder", res);
  }
  auto handle = std::make_unique<AAudioCaptureHandle>();
  handle->ring = ring;

  if (device.index > 0) {
    AAudioStreamBuilder_setDeviceId(builder, device.index);
  }
  AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
  AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
  AAudioStreamBuilder_setPerformanceMode(builder,
                                         AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
  AAudioStreamBuilder_setChannelCount(builder, channels);
  AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(sample_rate));
  AAudioStreamBuilder_setFramesPerDataCallback(
      builder, static_cast<int32_t>(block_frames));
  AAudioStreamBuilder_setDataCallback(builder, &OnAudioData, handle.get());
  AAudioStreamBuilder_setErrorCallback(builder, &OnAudioError, handle.get());

  res = AAudioStreamBuilder_openStream(builder, &handle->stream);
  AAudioStreamBuilder_delete(builder);
  if (res != AAUDIO_OK || handle->stream == nullptr) {
    return AAudioResultToStatus("AAudioStreamBuilder_openStream", res);
  }

  res = AAudioStream_requestStart(handle->stream);
  if (res != AAUDIO_OK) {
    AAudioStream_close(handle->stream);
    handle->stream = nullptr;
    return AAudioResultToStatus("AAudioStream_requestStart", res);
  }
  return handle.release();
}

void StopAndCloseCaptureStream(void* absl_nullable stream) {
  if (stream == nullptr) {
    return;
  }
  auto* handle = static_cast<AAudioCaptureHandle*>(stream);
  if (handle->stream != nullptr) {
    (void)AAudioStream_requestStop(handle->stream);
    AAudioStream_close(handle->stream);
    handle->stream = nullptr;
  }
  delete handle;
}

}  // namespace a11::sdk::audio::internal
