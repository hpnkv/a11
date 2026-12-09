<p align="center">
  <img src="https://docs.a11.to/assets/a11-logo.svg"
       width="260" alt="A11">
</p>

# A11

**Build AI applications like normal software.**

A11 is the open-source runtime for connecting models, tools and interfaces
while keeping your architecture. It gives ordinary asynchronous code named
streams, concurrency, tools and local-to-remote execution, and exposes the
running application to Studio.

The Python API runs on a native C++20 runtime. TypeScript, Kotlin, C++ and Flow
use the same action boundary where an application needs another language or
process.

- **Named streams instead of mixed provider events.** Read model text,
  reasoning, tool activity, progress, and durable interaction state from
  separate ports.
- **The same action contract locally and remotely.** Move a handler to a GPU
  host, browser, or service without changing its inputs and outputs.
- **Deterministic runtime composition with Flow.** Check and load compositions
  at runtime with defined concurrency, draining, deadlines, cancellation, and
  error propagation.

**[Run the first action](#run-your-first-streaming-action)** · **[Try the live research agent][live-demo]** ·
**[Read the documentation](https://docs.a11.to/)** · **[Cite A11](#cite-a11)** ·
**[Star A11](https://github.com/hpnkv/a11)**

[live-demo]: https://docs.a11.to/guides/deep-research.html#try-the-deployed-agent

## Try A11 live

The hosted [parallel research
agent](https://docs.a11.to/guides/deep-research.html#try-the-deployed-agent)
plans a topic, searches the web for each brief, reviews the returned evidence
concurrently, and streams a cited report to the browser. Its default model and
search backends need no visitor account or API key.

## Run your first streaming action

Install the core runtime on Python 3.11 or later:

```sh
python -m venv .venv
source .venv/bin/activate
pip install a11-kit
```

Save this as `quickstart.py`. The function signature becomes an action schema,
and its asynchronous iterator becomes a named streaming output:

```python
import asyncio
from collections.abc import AsyncIterator

import a11

REGISTRY = a11.ActionRegistry()


@REGISTRY.action(name="split-words", output="words")
async def split_words(text: str) -> AsyncIterator[str]:
    """Emit the words in a line as they become available."""
    for word in text.split():
        yield word


async def main() -> None:
    action = REGISTRY.make_action("split-words")
    await action["text"].finalize("named streams arrive early")
    action.run()

    async for word in action["words"]:
        print(word)
    await action.wait()


asyncio.run(main())
```

Run it:

```sh
python quickstart.py
```

The output port streams four values and then closes successfully. The same
`REGISTRY` can be served over WebSocket, HTTP SSE, or WebRTC; callers still use
the `text` and `words` ports.

Add model providers when the application needs them. With Ollama already
running locally:

```sh
pip install "a11-kit[llm]"
a11 chat --provider ollama --no-voice --no-shell-tools
```

`a11 chat` reuses a gateway at the default endpoint, or starts one for the
duration of the chat with the current directory as its coding workspace.
`--cwd PATH` selects another workspace for a new gateway. An explicit
`--gateway URL` must be reachable.

In a coding chat, `/sandbox unrestricted` grants host filesystem access and
disables kernel process confinement. `/sandbox workspace-write` or
`/sandbox read-only` restores confinement. Approval remains a separate setting (`/approval suggest|auto`). Sandbox
changes affect subsequent tool calls for
all clients of that gateway, not already-running processes.

Studio and IDE clients can call the UI-only `configure_coding_agent` action
with `sandbox_mode` (`read-only`, `workspace-write`, or `unrestricted`) and/or
`approval_mode` (`suggest` or `auto`). Omitted fields keep their current values;
the result contains `approval_mode`, `sandbox_ceiling`, and `network`. This
control is excluded from the coding agent's model-facing action list.

Input questions appear above the TUI composer. Use Up/Down to select and Enter
to answer, or type a response when free text is allowed. An output-area status
line shows `Working` during model calls and `Waiting for input` while a
question is pending.

## Add capabilities incrementally

**Streaming.** An asynchronous iterator yields values before it finishes.
Named outputs give model text, reasoning, progress and structured values their
own interfaces. The caller reads those streams and checks the action's final
status separately.

**Concurrency.** Use ordinary Python tasks or C++ runtime primitives for
independent work. Use nested A11 actions when the runtime should understand a
parent/child relationship and propagate cancellation.

**Tools.** Expose registered actions to model calls through the SDK, or serve
the same registry through MCP. The application still owns validation,
authorization and policy.

**Remote execution.** Serve a registry from another process or machine. The
caller configures a connection and calls the action; the handler's input and
output contract stays stable.

Flow is available when an application needs a composition expressed as data.
It is optional: model APIs, MCP, LangGraph and existing application code can
remain part of the stack.

## Inspect the work with Studio

[Open Studio](https://a11.to/studio) to explore an endpoint's action schemas,
run calls and inspect streamed outputs, logs, timings, failures and
cancellation.

![A11 Studio showing an action and streamed results](https://a11.to/examples/studio-poster.jpg)

## Explore complete applications

- [Deep research](https://docs.a11.to/guides/deep-research.html) plans a topic,
  searches the web in parallel and streams a cited synthesis.
- [Model interactions](https://docs.a11.to/guides/llm.html) present one
  streaming interface across Claude, Gemini, Ollama and OpenAI-compatible
  providers.
- The `a11 chat --voice-model ...` path keeps audio capture, transcription and
  model interaction on separate streams.
- [Generative media](https://docs.a11.to/guides/generative-media.html) streams
  progress independently from generated image bytes.
- [Browser tools](https://docs.a11.to/guides/browser-tools.html) let a model
  call typed actions implemented inside an existing page.

Each guide names its provider, model and hardware prerequisites. Local actions
and remote transports do not require a model.

## Install only what the application needs

The Python distribution is `a11-kit`, imported as `a11`. Provider integrations
are optional extras such as `a11-kit[ollama]`, `a11-kit[claude]` and
`a11-kit[openai]`. Browser and TypeScript applications use:

```sh
npm install @curiositystack/a11
```

The standalone C++20 runtime needs no Python installation. Build and link it
through its exported CMake targets using the instructions below.

## Go deeper

- [Build a parallel research agent in
  Python](https://docs.a11.to/guides/deep-research.html).
- [Stream one model interface across Claude, Gemini, and
  Ollama](https://docs.a11.to/guides/llm.html).
- [Turn an application action into an LLM
  tool](https://docs.a11.to/guides/agent-tool.html).
- [Move a local action behind a remote
  service](https://docs.a11.to/guides/local-to-remote.html).
- [Compose allowed actions safely at
  runtime](https://docs.a11.to/guides/flow.html).

Questions and rough edges are useful project signals:
**[start a discussion](https://github.com/hpnkv/a11/discussions)**,
**[report friction](https://github.com/hpnkv/a11/issues/new?template=question.yml)**,
or **[tell us about an
integration](https://github.com/hpnkv/a11/issues/new?template=adoption.yml)**.

## Building the C++ runtime

Build and link A11 from C++20 projects without Python. Install CMake 3.28 or
newer, Ninja, a C++20 compiler, Git, curl, Make, and Perl. The first configure
builds pinned static dependencies in the build directory.

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DCMAKE_INSTALL_PREFIX="$PWD/install"
cmake --build build --parallel 8
cmake --install build
```

The installation includes managed dependencies and can be moved to another
prefix. Point the consumer's `CMAKE_PREFIX_PATH` at that prefix:

```cmake
find_package(a11 CONFIG REQUIRED)
add_executable(my_agent main.cc)
target_link_libraries(my_agent PRIVATE a11::service)
```

For development against a checkout, add its sources to the downstream build.
Building the downstream target also rebuilds changed A11 sources:

```cmake
add_subdirectory("/path/to/a11" "${CMAKE_CURRENT_BINARY_DIR}/a11"
                 EXCLUDE_FROM_ALL)
add_executable(my_agent main.cc)
target_link_libraries(my_agent PRIVATE a11::service)
```

Bindings, tests, and command-line tools default off in a downstream build.
`A11_USE_SYSTEM_UVW=ON` and the other `A11_USE_SYSTEM_*` switches select standard
package discovery for individual dependencies. Managed dependencies remain the
default. See [the C++ dependency guide](doc/docs/guides/cpp-dependencies.md) for
component selection, dependency reuse, offline builds, and feature switches.

The following program registers a streaming action:

```cpp
#include <cstddef>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/str_split.h>

#include "a11/actions/registry.h"
#include "a11/nodes/async_node.h"

namespace {

using a11::actions::Action;
using a11::actions::ActionPortSchema;
using a11::actions::ActionRegistry;
using a11::actions::ActionSchema;
using a11::nodes::AsyncNode;

ActionSchema SplitWordsSchema() {
  return ActionSchema{
      .name = "split-words",
      .inputs = {{"text", ActionPortSchema{
                             .name = "text", .type = "text/plain"}}},
      .outputs = {{"words", ActionPortSchema{
                               .name = "words", .type = "text/plain"}}},
  };
}

absl::Status SplitWords(std::shared_ptr<Action> action) {
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<AsyncNode> input,
                        action->GetInput("text"));
  ABSL_ASSIGN_OR_RETURN(
      std::optional<std::string> text,
      input->NextObject<std::string>().Await());
  if (!text.has_value()) {
    return absl::FailedPreconditionError("text input ended before a value");
  }

  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<AsyncNode> output,
                        action->GetOutput("words"));
  std::vector<std::string> words =
      absl::StrSplit(*text, absl::ByAnyChar(" \t\n"), absl::SkipWhitespace());
  if (words.empty()) {
    return output->Finalize({.wait = true}).Await().status();
  }
  for (size_t index = 0; index + 1 < words.size(); ++index) {
    ABSL_RETURN_IF_ERROR(output->Put(words[index]).Await().status());
  }
  return output->Finalize(words.back(), {.wait = true}).Await().status();
}

absl::Status RunExample() {
  auto registry = std::make_shared<ActionRegistry>();
  ABSL_RETURN_IF_ERROR(registry->RegisterSync(
      "split-words", SplitWordsSchema(), SplitWords));
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<Action> action,
                        registry->MakeAction("split-words"));

  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<AsyncNode> input,
                        action->GetInput("text"));
  ABSL_RETURN_IF_ERROR(
      input->Finalize(std::string("named streams arrive early"),
                      {.wait = true})
          .Await()
          .status());
  ABSL_RETURN_IF_ERROR(action->Run().status());

  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<AsyncNode> output,
                        action->GetOutput("words"));
  while (true) {
    ABSL_ASSIGN_OR_RETURN(std::optional<std::string> word,
                          output->NextObject<std::string>().Await());
    if (!word.has_value()) break;
    std::cout << *word << '\n';
  }
  return action->Wait().Await().status();
}

}  // namespace

int main() {
  const absl::Status status = RunExample();
  if (!status.ok()) {
    LOG(ERROR) << status;
    return 1;
  }
  return 0;
}
```

This is the same `split-words` action as the Python quickstart: the registry
owns its schema and handler, the input carries one complete value, and the
output emits words as a stream. Reading the output before `Wait()` drains it
while the handler is running and preserves backpressure.

Configure your project with `-DCMAKE_PREFIX_PATH=/path/to/install` so
`find_package` locates it. The generated C++ API reference is published
[alongside the docs](https://docs.a11.to/cpp/).

## Cite A11

Use the release tag or commit used in your paper. Replace the placeholders
below with its year, full commit hash, and access date.

Both [hpnkv/a11](https://github.com/hpnkv/a11) and
[JetBrains/actionengine](https://github.com/JetBrains/actionengine) provide
source code for the same A11 software project. The canonical project website
is [a11.to](https://a11.to).

Free-form reference:

> Helena Pankov (JetBrains; Google DeepMind), JetBrains, and Google DeepMind.
> *Action Engine (A11)*, version VERSION (commit COMMIT).
> Software, YEAR. https://a11.to (accessed DATE).

BibTeX:

```bibtex
@misc{a11_VERSION,
  author       = {Pankov, Helena and {JetBrains} and {Google DeepMind}},
  title        = {{Action Engine (A11)}},
  institution  = {JetBrains; Google DeepMind},
  year         = {YEAR},
  url          = {https://a11.to},
  howpublished = {\url{https://a11.to}},
  note         = {Software, version VERSION (commit COMMIT); accessed DATE}
}
```

The example includes version and commit details, institutional authorship,
and institutional attribution. `cffconvert` 2.0.0 exports institutional author
names without protective BibTeX braces. GitHub's citation export uses the
source repository URL. Both exports omit the `institution` field. Use the
example above to retain the canonical URL and institutional attribution.
