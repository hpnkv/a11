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

#import <AVFoundation/AVFoundation.h>

#include "sdk/audio/internal/capture_backend.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>

#include "a11/time.h"

namespace a11::sdk::audio::internal {
namespace {

class IosCaptureSession final : public CaptureSession {};

struct IosCaptureHandle {
  AVAudioEngine* engine = nil;
  SampleRing* ring = nullptr;
  std::vector<float> scratch;
  int target_channels = 1;
};

DeviceInfo MakeIosDeviceInfo(int index, AVAudioSessionPortDescription* port,
                             bool is_default) {
  AVAudioSession* session = [AVAudioSession sharedInstance];
  DeviceInfo dev;
  dev.index = index;
  dev.name = (port != nil && port.portName != nil)
                 ? std::string([port.portName UTF8String])
                 : "iOS Microphone";
  dev.host_api = "AVAudioEngine";
  const NSInteger chans = session.inputNumberOfChannels;
  dev.max_input_channels = chans > 0 ? static_cast<int>(chans) : 1;
  dev.max_output_channels = 0;
  const double rate = session.sampleRate;
  dev.default_sample_rate = rate > 0.0 ? rate : 48000.0;
  const double latency = session.inputLatency;
  dev.default_low_input_latency =
      latency > 0.0 ? absl::Seconds(latency) : absl::Milliseconds(10);
  dev.default_high_input_latency =
      dev.default_low_input_latency * 2;
  dev.is_default_input = is_default;
  dev.is_default_output = false;
  return dev;
}

}  // namespace

absl::StatusOr<std::shared_ptr<CaptureSession>> AcquireCaptureSession() {
  return std::make_shared<IosCaptureSession>();
}

absl::StatusOr<std::vector<DeviceInfo>> BackendListDevices() {
  @autoreleasepool {
    AVAudioSession* session = [AVAudioSession sharedInstance];
    NSArray<AVAudioSessionPortDescription*>* inputs = session.availableInputs;
    std::vector<DeviceInfo> devices;
    if (inputs != nil && inputs.count > 0) {
      devices.reserve(inputs.count);
      for (NSUInteger i = 0; i < inputs.count; ++i) {
        devices.push_back(
            MakeIosDeviceInfo(static_cast<int>(i), inputs[i], i == 0));
      }
      return devices;
    }
    devices.push_back(MakeIosDeviceInfo(0, nil, true));
    return devices;
  }
}

absl::StatusOr<DeviceInfo> BackendDefaultInputDevice() {
  auto devices = BackendListDevices();
  if (!devices.ok() || devices->empty()) {
    return absl::NotFoundError("No iOS audio input device is available");
  }
  return devices->front();
}

absl::StatusOr<DeviceInfo> BackendDeviceInfoAt(int index) {
  auto devices = BackendListDevices();
  if (!devices.ok()) {
    return devices.status();
  }
  if (index < 0 || static_cast<size_t>(index) >= devices->size()) {
    return absl::OutOfRangeError(absl::StrCat(
        "Audio device index ", index, " is out of range [0, ",
        devices->size(), ")"));
  }
  return (*devices)[static_cast<size_t>(index)];
}

absl::StatusOr<void* absl_nonnull> OpenAndStartCaptureStream(
    const DeviceInfo&, int channels, double sample_rate, size_t block_frames,
    SampleRing* absl_nonnull ring) {
  @autoreleasepool {
    AVAudioSession* session = [AVAudioSession sharedInstance];
    if (@available(iOS 17.0, *)) {
      if ([AVAudioApplication sharedInstance].recordPermission ==
          AVAudioApplicationRecordPermissionDenied) {
        return absl::PermissionDeniedError("Microphone permission denied");
      }
    }
    NSError* error = nil;
    if (![session setCategory:AVAudioSessionCategoryPlayAndRecord
                  withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker |
                              AVAudioSessionCategoryOptionAllowBluetooth
                        error:&error]) {
      return absl::FailedPreconditionError(
          error != nil ? [error.localizedDescription UTF8String]
                       : "AVAudioSession setCategory failed");
    }
    if (sample_rate > 0.0) {
      [session setPreferredSampleRate:sample_rate error:nil];
    }
    if (![session setActive:YES error:&error]) {
      return absl::UnavailableError(
          error != nil ? [error.localizedDescription UTF8String]
                       : "AVAudioSession setActive failed");
    }

    auto handle = std::make_unique<IosCaptureHandle>();
    handle->ring = ring;
    handle->target_channels = std::max(1, channels);
    handle->scratch.resize(block_frames * static_cast<size_t>(handle->target_channels) * 4);
    handle->engine = [[AVAudioEngine alloc] init];

    AVAudioInputNode* input = handle->engine.inputNode;
    AVAudioFormat* format = [input outputFormatForBus:0];
    if (format == nil || format.channelCount == 0 || format.sampleRate <= 0.0) {
      return absl::UnavailableError("AVAudioEngine input format unavailable");
    }

    IosCaptureHandle* raw = handle.get();
    [input installTapOnBus:0
                bufferSize:static_cast<AVAudioFrameCount>(block_frames)
                    format:format
                     block:^(AVAudioPCMBuffer* buffer, AVAudioTime*) {
                       if (buffer == nil || buffer.frameLength == 0 ||
                           raw->ring == nullptr) {
                         return;
                       }
                       const size_t frames = static_cast<size_t>(buffer.frameLength);
                       const size_t src_ch =
                           static_cast<size_t>(buffer.format.channelCount);
                       const size_t dst_ch =
                           static_cast<size_t>(raw->target_channels);
                       float* const* ch_data = buffer.floatChannelData;
                       if (ch_data == nullptr) {
                         return;
                       }
                       const size_t max_frames = raw->scratch.size() / dst_ch;
                       const size_t copy_frames = std::min(frames, max_frames);
                       for (size_t f = 0; f < copy_frames; ++f) {
                         for (size_t c = 0; c < dst_ch; ++c) {
                           const size_t sc = std::min(c, src_ch - 1);
                           raw->scratch[f * dst_ch + c] = ch_data[sc][f];
                         }
                       }
                       raw->ring->Push(raw->scratch.data(), copy_frames,
                                       a11::Now());
                     }];

    if (![handle->engine startAndReturnError:&error]) {
      [input removeTapOnBus:0];
      return absl::UnavailableError(
          error != nil ? [error.localizedDescription UTF8String]
                       : "AVAudioEngine start failed");
    }
    return handle.release();
  }
}

void StopAndCloseCaptureStream(void* absl_nullable stream) {
  if (stream == nullptr) {
    return;
  }
  @autoreleasepool {
    auto* handle = static_cast<IosCaptureHandle*>(stream);
    if (handle->engine != nil) {
      [handle->engine.inputNode removeTapOnBus:0];
      [handle->engine stop];
      handle->engine = nil;
    }
    delete handle;
  }
}

}  // namespace a11::sdk::audio::internal
