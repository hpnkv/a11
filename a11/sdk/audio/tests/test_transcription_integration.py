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

"""Real inference with a provisioned tiny.en model and whisper.cpp JFK sample.

Set A11_TEST_ASR_MODEL and A11_TEST_ASR_WAV to run these asset-dependent checks.
Set A11_TEST_ASR_VAD_MODEL to also exercise the neural VAD model loader.
The WAV is samples/jfk.wav from whisper.cpp v1.9.2; both files are verified
before inference. No microphone or automatic network download is needed.
"""

from __future__ import annotations

import array
import asyncio
import hashlib
import os
from pathlib import Path
import shutil
import sys
import wave

import pytest

import a11
from a11.sdk.audio import actions
from a11.sdk.audio.client import AudioBuffer, SpeechRecognizerOptions
from a11.status import StatusException


@pytest.mark.asyncio
@pytest.mark.parametrize("unicode_path", [False, True])
@pytest.mark.parametrize("use_vad", [False, True])
async def test_transcribes_real_speech_from_a_relocated_model(
    tmp_path, unicode_path, use_vad
):
    model_value = os.environ.get("A11_TEST_ASR_MODEL")
    wav_value = os.environ.get("A11_TEST_ASR_WAV")
    if not model_value or not wav_value:
        pytest.skip("Set A11_TEST_ASR_MODEL and A11_TEST_ASR_WAV for inference")
    vad_value = os.environ.get("A11_TEST_ASR_VAD_MODEL")
    if use_vad and not vad_value:
        pytest.skip("Set A11_TEST_ASR_VAD_MODEL for neural VAD inference")
    model = Path(model_value)
    assert (
        hashlib.sha1(model.read_bytes()).hexdigest()
        == "c78c86eb1a8faa21b369bcd33207cc90d64ae9df"
    )
    wav = Path(wav_value)
    assert (
        hashlib.sha256(wav.read_bytes()).hexdigest()
        == "59dfb9a4acb36fe2a2affc14bacbee2920ff435cb13cc314a08c13f66ba7860e"
    )
    directory = tmp_path / ("speech-λ-雪-😀" if unicode_path else "speech")
    directory.mkdir()
    relocated = directory / "model.bin"
    shutil.copyfile(model, relocated)
    relocated_vad = ""
    if use_vad:
        vad = Path(vad_value)
        assert (
            hashlib.sha1(vad.read_bytes()).hexdigest()
            == "a372f48dcf0bd9e4330eef2802bc46e061c19634"
        )
        vad_path = directory / "vad.bin"
        shutil.copyfile(vad, vad_path)
        relocated_vad = str(vad_path)
    with wave.open(str(wav)) as source:
        assert source.getnchannels() == 1
        assert source.getsampwidth() == 2
        assert source.getframerate() == 16000
        pcm = array.array("h", source.readframes(source.getnframes()))
    if sys.byteorder != "little":
        pcm.byteswap()
    samples = array.array("f", (value / 32768.0 for value in pcm))
    registry = a11.ActionRegistry()
    actions.register(registry)
    action = registry.make_action(actions.TRANSCRIBE_AUDIO)

    async def drain(name, value_type):
        values = []
        while (value := await action[name].next_object(value_type)) is not None:
            values.append(value)
        return values

    try:
        async with asyncio.timeout(60):
            await action["asr_options"].finalize(
                SpeechRecognizerOptions(
                    model=str(relocated),
                    language="en",
                    use_gpu=False,
                    inference_threads=2,
                    vad_model=relocated_vad,
                )
            )
            await action["audio"].finalize(
                AudioBuffer(samples, sample_rate=16000.0)
            )
            action.run_in_background()
            pieces, events = await asyncio.gather(
                drain("transcription_pieces", str),
                drain("events", actions.TranscriptionEvent),
            )
            await action.wait()
        text = " ".join("".join(pieces).lower().split())
        assert "ask not what your country can do for you" in text
        assert "ask what you can do for your country" in text
        assert [event.kind for event in events] == [
            "capture_started",
            "inference_started",
            "inference_stopped",
        ]
    finally:
        action.cancel()
        try:
            await action.wait()
        except StatusException:
            pass
