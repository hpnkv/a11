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

package a11

import java.nio.file.Files
import java.nio.file.Path
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNotNull

/** Verifies Kotlin's [SerialTags] table matches `testdata/serial_tags.json`. */
class SerialTagsTest {
    private fun findTestdata(name: String): Path {
        var dir: Path? = Path.of("").toAbsolutePath()
        while (dir != null && !Files.exists(dir.resolve("testdata/$name"))) {
            dir = dir.parent
        }
        assertNotNull(dir, "could not find testdata/$name above working directory")
        return dir.resolve("testdata/$name")
    }

    private fun extractTagsFromFixture(json: String): List<String> {
        val regex = Regex(""""(a11\.[A-Za-z0-9_.]+)"""")
        return regex.findAll(json).map { it.groupValues[1] }.distinct().sorted().toList()
    }

    private fun kotlinTags(): List<String> =
        listOf(
                SerialTags.CHUNK_METADATA,
                SerialTags.CHUNK,
                SerialTags.NODE_REF,
                SerialTags.NODE_FRAGMENT,
                SerialTags.PORT,
                SerialTags.ACTION_MESSAGE,
                SerialTags.WIRE_MESSAGE,
                SerialTags.STATUS,
                SerialTags.TIME,
                SerialTags.DURATION,
                SerialTags.INTERACTION,
                SerialTags.PEER,
                SerialTags.ACTION_CONFIG,
                SerialTags.USAGE_METADATA,
                SerialTags.INTERACT_WITH_ANTIGRAVITY_CONFIG,
                SerialTags.INTERACT_WITH_CLAUDE_CONFIG,
                SerialTags.INTERACT_WITH_CLAUDE_CODE_CONFIG,
                SerialTags.INTERACT_WITH_GEMINI_CONFIG,
                SerialTags.INTERACT_WITH_OLLAMA_CONFIG,
                SerialTags.INTERACT_WITH_OPENROUTER_CONFIG,
                SerialTags.INTERACT_WITH_GPT_CONFIG,
                SerialTags.INTERACT_WITH_CODEX_CONFIG,
                SerialTags.INTERACT_WITH_VLLM_CONFIG,
                SerialTags.INTERACT_WITH_GEMMA_CONFIG,
                SerialTags.AUDIO_BUFFER,
                SerialTags.AUDIO_INPUT_OPTIONS,
                SerialTags.SPEECH_RECOGNIZER_OPTIONS,
                SerialTags.AUDIO_DEVICE_INFO,
                SerialTags.AUDIO_CONTROL_EVENT,
                SerialTags.AUDIO_CAPTURE_EVENT,
                SerialTags.TRANSCRIPTION_EVENT,
            )
            .sorted()

    @Test
    fun kotlinConstantsMatchSharedTable() {
        val text = Files.readString(findTestdata("serial_tags.json"))
        assertEquals(extractTagsFromFixture(text), kotlinTags())
    }
}
