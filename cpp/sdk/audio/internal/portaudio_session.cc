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

#include "sdk/audio/internal/portaudio_session.h"

#include <memory>
#include <string>
#include <string_view>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <portaudio.h>

#include "thread/boost_primitives.h"

namespace a11::sdk::audio::internal {
namespace {

thread::Mutex& SessionMutex() {
  static auto* const mu = new thread::Mutex();
  return *mu;
}

std::weak_ptr<PortAudioSession>& SessionCache() {
  static auto* const cache = new std::weak_ptr<PortAudioSession>();
  return *cache;
}

}  // namespace

absl::Status PaErrorToStatus(std::string_view context, PaError error) {
  const char* text = Pa_GetErrorText(error);
  return absl::InternalError(
      absl::StrCat(context, ": ", text == nullptr ? "unknown error" : text));
}

absl::Status PortAudioSession::Initialize() {
  const PaError error = Pa_Initialize();
  if (error != paNoError) {
    return PaErrorToStatus("Pa_Initialize", error);
  }
  initialized_ = true;
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<PortAudioSession>> PortAudioSession::Acquire() {
  // Serialize initialization with the final holder's teardown. PortAudio's
  // global Pa_Initialize/Pa_Terminate state is not safe to transition in both
  // directions concurrently.
  thread::MutexLock lock(&SessionMutex());
  if (std::shared_ptr<PortAudioSession> existing = SessionCache().lock()) {
    return existing;
  }
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<PortAudioSession> session,
                        CreateShared());
  SessionCache() = session;
  return session;
}

PortAudioSession::~PortAudioSession() {
  if (!initialized_) {
    return;
  }
  thread::MutexLock lock(&SessionMutex());
  Pa_Terminate();
}

}  // namespace a11::sdk::audio::internal
