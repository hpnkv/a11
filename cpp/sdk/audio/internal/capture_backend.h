/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef A11_SDK_AUDIO_INTERNAL_CAPTURE_BACKEND_H_
#define A11_SDK_AUDIO_INTERNAL_CAPTURE_BACKEND_H_

#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "sdk/audio/device.h"
#include "sdk/audio/internal/sample_ring.h"

namespace a11::sdk::audio::internal {

using AndroidAudioDevicesProvider =
    std::function<absl::StatusOr<std::vector<DeviceInfo>>()>;

void SetAndroidAudioDevicesProvider(AndroidAudioDevicesProvider provider);

class CaptureSession {
 public:
  virtual ~CaptureSession() = default;
};

absl::StatusOr<std::shared_ptr<CaptureSession>> AcquireCaptureSession();
absl::StatusOr<std::vector<DeviceInfo>> BackendListDevices();
absl::StatusOr<DeviceInfo> BackendDefaultInputDevice();
absl::StatusOr<DeviceInfo> BackendDeviceInfoAt(int index);

absl::StatusOr<void* absl_nonnull> OpenAndStartCaptureStream(
    const DeviceInfo& device, int channels, double sample_rate,
    size_t block_frames, SampleRing* absl_nonnull ring);

void StopAndCloseCaptureStream(void* absl_nullable stream);

}  // namespace a11::sdk::audio::internal

#endif  // A11_SDK_AUDIO_INTERNAL_CAPTURE_BACKEND_H_
