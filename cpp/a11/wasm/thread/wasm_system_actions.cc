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

#include "thread/wasm_system_actions.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <nlohmann/json.hpp>

#include "a11/actions/action.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "a11/flow/catalogue_data.h"
#include "a11/json_codec.h"
#include "a11/nodes/async_node.h"
#include "openssl/rand.h"
#include "sdk/flow/actions/options.h"
#include "sdk/flow/actions/ports.h"

namespace a11::wasm {
namespace {

using ::a11::nodes::AsyncNode;

absl::StatusOr<actions::ActionPortSchema> PortFromCatalogue(
    const nlohmann::json& value) {
  if (!value.is_object()) {
    return absl::DataLossError("catalogue port is not an object");
  }
  const auto name = value.find("name");
  const auto type = value.find("type");
  if (name == value.end() || !name->is_string() ||
      type == value.end() || !type->is_string()) {
    return absl::DataLossError("catalogue port lacks a name or type");
  }
  actions::ActionPortSchema port;
  port.name = name->get<std::string>();
  port.type = type->get<std::string>();
  if (auto field = value.find("description");
      field != value.end() && field->is_string()) {
    port.description = field->get<std::string>();
  }
  if (auto field = value.find("required");
      field != value.end() && field->is_boolean()) {
    port.required = field->get<bool>();
  }
  if (auto field = value.find("unary");
      field != value.end() && field->is_boolean()) {
    port.unary = field->get<bool>();
  }
  return port;
}

absl::StatusOr<std::string> SecureBytes(size_t count) {
  std::string bytes(count, '\0');
  if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()),
                 static_cast<int>(count)) != 1) {
    return absl::UnavailableError("secure host entropy is unavailable");
  }
  return bytes;
}

absl::Status FormatUuidV4(char (&out)[36]) {
  unsigned char bytes[16];
  if (RAND_bytes(bytes, 16) != 1) {
    return absl::UnavailableError("secure host entropy is unavailable");
  }
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0fU) | 0x40U);
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3fU) | 0x80U);
  static constexpr char kHex[] = "0123456789abcdef";
  size_t pos = 0;
  for (size_t i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out[pos++] = '-';
    }
    out[pos++] = kHex[bytes[i] >> 4];
    out[pos++] = kHex[bytes[i] & 0x0fU];
  }
  return absl::OkStatus();
}

absl::StatusOr<std::optional<nlohmann::json>> DecodeJsonChunk(
    const std::optional<data::Chunk>& chunk) {
  if (!chunk.has_value() || chunk->IsNull()) {
    return std::optional<nlohmann::json>(std::nullopt);
  }
  const std::string mimetype = chunk->GetMimetype();
  if (absl::StartsWith(mimetype, data::kMsgpackMimetype)) {
    ABSL_ASSIGN_OR_RETURN(
        nlohmann::json unpacked,
        a11::UnpackMsgpack(chunk->data, "a Flow action's input"));
    return std::optional<nlohmann::json>(std::move(unpacked));
  }
  if (!absl::StartsWith(mimetype, data::kJsonMimetype)) {
    return std::optional<nlohmann::json>(nlohmann::json(chunk->data));
  }
  ABSL_ASSIGN_OR_RETURN(nlohmann::json parsed,
                        a11::ParseJson(chunk->data, "a Flow action's input"));
  return std::optional<nlohmann::json>(std::move(parsed));
}

absl::StatusOr<sdk::flow::Options> ParseOptionsChunk(
    const std::optional<data::Chunk>& chunk) {
  ABSL_ASSIGN_OR_RETURN(auto input, DecodeJsonChunk(chunk));
  return sdk::flow::Options::Parse(input.has_value() ? &*input : nullptr);
}

absl::Status ValidateOmittedPorts(const actions::Action& action,
                                  const std::vector<std::string>& omitted) {
  if (omitted.empty()) return absl::OkStatus();
  const actions::ActionSchema& schema = action.GetSchema();
  for (const std::string& name : omitted) {
    if (!schema.outputs.contains(name)) {
      return absl::InvalidArgumentError(
          absl::StrCat("options.omit names '", name,
                       "', which is not an output of ", schema.name));
    }
  }
  return absl::OkStatus();
}

bool IsOmitted(const std::vector<std::string>& omitted, std::string_view name) {
  return std::find(omitted.begin(), omitted.end(), name) != omitted.end();
}

absl::StatusOr<data::Chunk> MakeTextChunk(std::string_view text,
                                          sdk::flow::Encoding encoding) {
  if (encoding == sdk::flow::Encoding::kMsgpack) {
    return sdk::flow::ValueChunk(data::Binary(text), encoding);
  }
  if (!a11::IsValidUtf8(text)) {
    return absl::InvalidArgumentError(
        "text output holds bytes that are not valid UTF-8");
  }
  data::Chunk chunk;
  chunk.metadata =
      data::ChunkMetadata{.mimetype = std::string(data::kTextMimetype)};
  chunk.data.assign(text.data(), text.size());
  return chunk;
}

// Joins two already-started tasks without spawning a fiber when both are ready.
a11::Task CombineTasks(a11::Task first, a11::Task second) {
  if (first.IsReady() && second.IsReady()) {
    absl::Status status = first.Await().status();
    absl::Status second_status = second.Await().status();
    if (status.ok()) status = std::move(second_status);
    return status.ok() ? a11::ReadyTask()
                       : a11::FailedTask(std::move(status));
  }
  if (first.IsReady()) {
    absl::Status status = first.Await().status();
    if (!status.ok()) return a11::FailedTask(std::move(status));
    return second;
  }
  if (second.IsReady()) {
    absl::Status status = second.Await().status();
    if (!status.ok()) return a11::FailedTask(std::move(status));
    return first;
  }
  a11::Promise<a11::Unit> promise;
  a11::Task combined = promise.future();
  first.OnReady(
      [second = std::move(second), promise = std::move(promise)](
          const absl::StatusOr<a11::Unit>& first_res) mutable {
        absl::Status first_err = first_res.status();
        if (second.IsReady()) {
          absl::Status second_err = second.Await().status();
          if (first_err.ok()) first_err = std::move(second_err);
          if (first_err.ok()) {
            promise.SetValue(a11::Unit{}).IgnoreError();
          } else {
            promise.SetResult(std::move(first_err)).IgnoreError();
          }
          return;
        }
        second.OnReady(
            [first_err = std::move(first_err), promise = std::move(promise)](
                const absl::StatusOr<a11::Unit>& second_res) mutable {
              absl::Status err = first_err.ok() ? second_res.status()
                                                : std::move(first_err);
              if (err.ok()) {
                promise.SetValue(a11::Unit{}).IgnoreError();
              } else {
                promise.SetResult(std::move(err)).IgnoreError();
              }
            });
      });
  return combined;
}

void ForwardTask(a11::Task task, a11::Promise<a11::Unit> promise) {
  if (task.IsReady()) {
    promise.SetResult(task.Await()).IgnoreError();
    return;
  }
  task.OnReady(
      [promise = std::move(promise)](
          const absl::StatusOr<a11::Unit>& result) mutable {
        promise.SetResult(result).IgnoreError();
      });
}

a11::Task CompleteUuid(const std::shared_ptr<actions::Action>& action,
                       const absl::StatusOr<std::optional<data::Chunk>>& raw) {
  if (!raw.ok()) return a11::FailedTask(raw.status());
  auto options_or = ParseOptionsChunk(*raw);
  if (!options_or.ok()) return a11::FailedTask(options_or.status());
  auto count_or = options_or->IntInRange("count", 1, 1, 100000);
  if (!count_or.ok()) return a11::FailedTask(count_or.status());
  auto omitted_or = options_or->Omit();
  if (!omitted_or.ok()) return a11::FailedTask(omitted_or.status());
  if (absl::Status valid = ValidateOmittedPorts(*action, *omitted_or);
      !valid.ok()) {
    return a11::FailedTask(std::move(valid));
  }
  auto encoding_or = sdk::flow::EncodingOption(*options_or);
  if (!encoding_or.ok()) return a11::FailedTask(encoding_or.status());

  auto ids_or = action->GetOutput("ids");
  if (!ids_or.ok()) return a11::FailedTask(ids_or.status());
  std::shared_ptr<AsyncNode> ids = *std::move(ids_or);

  if (IsOmitted(*omitted_or, "ids")) {
    return ids->Finalize({.wait = true, .close = true});
  }

  const std::int64_t count = *count_or;
  const sdk::flow::Encoding encoding = *encoding_or;
  char uuid[36];
  if (count == 1) {
    if (absl::Status st = FormatUuidV4(uuid); !st.ok()) {
      return a11::FailedTask(std::move(st));
    }
    auto chunk_or = MakeTextChunk(std::string_view(uuid, sizeof(uuid)),
                                  encoding);
    if (!chunk_or.ok()) return a11::FailedTask(chunk_or.status());
    return ids->Finalize(*std::move(chunk_or), {.wait = true, .close = true});
  }

  for (std::int64_t index = 0; index < count; ++index) {
    if (absl::Status st = FormatUuidV4(uuid); !st.ok()) {
      return a11::FailedTask(std::move(st));
    }
    auto chunk_or = MakeTextChunk(std::string_view(uuid, sizeof(uuid)),
                                  encoding);
    if (!chunk_or.ok()) return a11::FailedTask(chunk_or.status());
    const bool final = (index + 1 == count);
    if (final) {
      return ids->Finalize(*std::move(chunk_or), {.wait = true, .close = true});
    }
    a11::Future<std::uint32_t> put =
        ids->PutChunk(*std::move(chunk_or), std::nullopt, /*final=*/false);
    if (put.IsReady()) {
      absl::Status st = put.Await().status();
      if (!st.ok()) return a11::FailedTask(std::move(st));
      continue;
    }
    // Non-local async backpressure: continue the remainder on a fiber.
    return a11::SubmitTask(
        [ids = std::move(ids), put = std::move(put), next = index + 1, count,
         encoding]() mutable -> absl::Status {
      ABSL_RETURN_IF_ERROR(put.Await().status());
      char buf[36];
      for (std::int64_t i = next; i < count; ++i) {
        ABSL_RETURN_IF_ERROR(FormatUuidV4(buf));
        ABSL_ASSIGN_OR_RETURN(
            auto chunk,
            MakeTextChunk(std::string_view(buf, sizeof(buf)), encoding));
        if (i + 1 == count) {
          return ids->Finalize(std::move(chunk), {.wait = true, .close = true})
              .Await()
              .status();
        }
        ABSL_RETURN_IF_ERROR(
            ids->PutChunk(std::move(chunk), std::nullopt, /*final=*/false)
                .Await()
                .status());
      }
      return absl::OkStatus();
    });
  }
  return a11::ReadyTask();
}

a11::Task CompleteRandom(
    const std::shared_ptr<actions::Action>& action,
    const absl::StatusOr<std::optional<data::Chunk>>& raw) {
  if (!raw.ok()) return a11::FailedTask(raw.status());
  auto options_or = ParseOptionsChunk(*raw);
  if (!options_or.ok()) return a11::FailedTask(options_or.status());
  auto count_or = options_or->IntInRange("count", 32, 1, 1024 * 1024);
  if (!count_or.ok()) return a11::FailedTask(count_or.status());
  auto format_or = options_or->Enum("format", "hex",
                                    {"hex", "base64", "base64url", "raw"});
  if (!format_or.ok()) return a11::FailedTask(format_or.status());
  auto omitted_or = options_or->Omit();
  if (!omitted_or.ok()) return a11::FailedTask(omitted_or.status());
  if (absl::Status valid = ValidateOmittedPorts(*action, *omitted_or);
      !valid.ok()) {
    return a11::FailedTask(std::move(valid));
  }
  auto encoding_or = sdk::flow::EncodingOption(*options_or);
  if (!encoding_or.ok()) return a11::FailedTask(encoding_or.status());

  auto bytes_node_or = action->GetOutput("bytes");
  if (!bytes_node_or.ok()) return a11::FailedTask(bytes_node_or.status());
  auto text_node_or = action->GetOutput("text");
  if (!text_node_or.ok()) return a11::FailedTask(text_node_or.status());

  auto bytes_or = SecureBytes(static_cast<size_t>(*count_or));
  if (!bytes_or.ok()) return a11::FailedTask(bytes_or.status());

  a11::Task bytes_task;
  if (IsOmitted(*omitted_or, "bytes")) {
    bytes_task = (*bytes_node_or)->Finalize({.wait = true, .close = true});
  } else {
    bytes_task = (*bytes_node_or)
                     ->Finalize(sdk::flow::BytesChunk(*bytes_or),
                                {.wait = true, .close = true});
  }

  a11::Task text_task;
  if (IsOmitted(*omitted_or, "text")) {
    text_task = (*text_node_or)->Finalize({.wait = true, .close = true});
  } else if (*format_or == "raw") {
    auto chunk_or = sdk::flow::ValueChunk(nlohmann::json(), *encoding_or);
    if (!chunk_or.ok()) return a11::FailedTask(chunk_or.status());
    text_task = (*text_node_or)
                    ->Finalize(*std::move(chunk_or),
                               {.wait = true, .close = true});
  } else {
    const std::string rendered = *format_or == "hex"
        ? absl::BytesToHexString(*bytes_or)
        : *format_or == "base64" ? absl::Base64Escape(*bytes_or)
                                 : absl::WebSafeBase64Escape(*bytes_or);
    auto chunk_or = MakeTextChunk(rendered, *encoding_or);
    if (!chunk_or.ok()) return a11::FailedTask(chunk_or.status());
    text_task = (*text_node_or)
                    ->Finalize(*std::move(chunk_or),
                               {.wait = true, .close = true});
  }
  return CombineTasks(std::move(bytes_task), std::move(text_task));
}

a11::Task CompleteEnvironment(
    const std::shared_ptr<actions::Action>& action,
    const std::shared_ptr<const Environment>& host,
    const absl::StatusOr<std::optional<data::Chunk>>& names_raw,
    const absl::StatusOr<std::optional<data::Chunk>>& options_raw) {
  if (!names_raw.ok()) return a11::FailedTask(names_raw.status());
  if (!options_raw.ok()) return a11::FailedTask(options_raw.status());
  auto raw_or = DecodeJsonChunk(*names_raw);
  if (!raw_or.ok()) return a11::FailedTask(raw_or.status());
  auto options_or = ParseOptionsChunk(*options_raw);
  if (!options_or.ok()) return a11::FailedTask(options_or.status());
  auto omitted_or = options_or->Omit();
  if (!omitted_or.ok()) return a11::FailedTask(omitted_or.status());
  if (absl::Status valid = ValidateOmittedPorts(*action, *omitted_or);
      !valid.ok()) {
    return a11::FailedTask(std::move(valid));
  }
  auto encoding_or = sdk::flow::EncodingOption(*options_or);
  if (!encoding_or.ok()) return a11::FailedTask(encoding_or.status());
  if (!raw_or->has_value()) {
    return a11::FailedTask(
        absl::InvalidArgumentError("env_get needs explicit names"));
  }
  std::vector<std::string> names;
  if ((*raw_or)->is_string()) {
    names.push_back((*raw_or)->get<std::string>());
  } else if ((*raw_or)->is_array()) {
    for (const auto& value : **raw_or) {
      if (!value.is_string()) {
        return a11::FailedTask(
            absl::InvalidArgumentError("names must be strings"));
      }
      names.push_back(value.get<std::string>());
    }
  } else {
    return a11::FailedTask(
        absl::InvalidArgumentError("names must be a string or string list"));
  }
  nlohmann::json values = nlohmann::json::object();
  nlohmann::json missing = nlohmann::json::array();
  for (const auto& name : names) {
    if (host->allowed_names.find(name) == host->allowed_names.end()) {
      return a11::FailedTask(absl::PermissionDeniedError(
          absl::StrCat("environment name '", name, "' is not allowed")));
    }
    if (auto found = host->values.find(name); found != host->values.end()) {
      values[name] = found->second;
    } else {
      missing.push_back(name);
    }
  }

  auto values_node_or = action->GetOutput("values");
  if (!values_node_or.ok()) return a11::FailedTask(values_node_or.status());
  auto missing_node_or = action->GetOutput("missing");
  if (!missing_node_or.ok()) return a11::FailedTask(missing_node_or.status());

  a11::Task values_task;
  if (IsOmitted(*omitted_or, "values")) {
    values_task = (*values_node_or)->Finalize({.wait = true, .close = true});
  } else {
    auto chunk_or = sdk::flow::ValueChunk(values, *encoding_or);
    if (!chunk_or.ok()) return a11::FailedTask(chunk_or.status());
    values_task = (*values_node_or)
                      ->Finalize(*std::move(chunk_or),
                                 {.wait = true, .close = true});
  }

  a11::Task missing_task;
  if (IsOmitted(*omitted_or, "missing")) {
    missing_task = (*missing_node_or)->Finalize({.wait = true, .close = true});
  } else {
    auto chunk_or = sdk::flow::ValueChunk(missing, *encoding_or);
    if (!chunk_or.ok()) return a11::FailedTask(chunk_or.status());
    missing_task = (*missing_node_or)
                       ->Finalize(*std::move(chunk_or),
                                  {.wait = true, .close = true});
  }
  return CombineTasks(std::move(values_task), std::move(missing_task));
}

// Runs a single-input action inline when ready, or on completion without a
// dedicated fiber.
a11::actions::ActionHandler OptionsDriven(
    a11::Task (*complete)(const std::shared_ptr<actions::Action>&,
                          const absl::StatusOr<std::optional<data::Chunk>>&)) {
  return [complete](std::shared_ptr<actions::Action> action) -> a11::Task {
    auto opt_node = action->GetInput("options");
    if (!opt_node.ok()) return a11::FailedTask(opt_node.status());
    a11::Future<std::optional<data::Chunk>> opt_fut = (*opt_node)->NextChunk();
    if (opt_fut.IsReady()) {
      return complete(action, opt_fut.Await());
    }
    a11::Promise<a11::Unit> promise;
    a11::Task task = promise.future();
    promise.SetCancellationCallback([opt_fut]() mutable {
      opt_fut.Cancel().IgnoreError();
    }).IgnoreError();
    opt_fut.OnReady(
        [complete, action = std::move(action), promise = std::move(promise)](
            const absl::StatusOr<std::optional<data::Chunk>>& res) mutable {
          ForwardTask(complete(action, res), std::move(promise));
        });
    return task;
  };
}

}  // namespace

absl::StatusOr<actions::ActionSchema> SchemaFromCatalogue(
    std::string_view name) {
  ABSL_ASSIGN_OR_RETURN(
      auto snapshot,
      a11::ParseJson(a11::flow::catalogue::kCatalogueSnapshot,
                     "Flow action catalogue"));
  const auto actions = snapshot.find("actions");
  if (actions == snapshot.end() || !actions->is_array()) {
    return absl::DataLossError("Flow action catalogue has no actions");
  }
  for (const auto& item : *actions) {
    if (!item.is_object()) continue;
    const auto found = item.find("name");
    if (found == item.end() || !found->is_string() ||
        found->get_ref<const std::string&>() != name) continue;
    actions::ActionSchema schema;
    schema.name = std::string(name);
    if (auto description = item.find("description");
        description != item.end() && description->is_string()) {
      schema.description = description->get<std::string>();
    }
    for (auto [key, target] : {
             std::pair{"inputs", &schema.inputs},
             std::pair{"outputs", &schema.outputs}}) {
      auto ports = item.find(key);
      if (ports == item.end() || !ports->is_array()) continue;
      for (const auto& value : *ports) {
        ABSL_ASSIGN_OR_RETURN(auto port, PortFromCatalogue(value));
        target->emplace(port.name, std::move(port));
      }
    }
    if (auto headers = item.find("headers");
        headers != item.end() && headers->is_array()) {
      for (const auto& value : *headers) {
        if (!value.is_object()) continue;
        auto header_name = value.find("name");
        if (header_name == value.end() || !header_name->is_string()) continue;
        actions::ActionHeaderSchema header;
        header.name = header_name->get<std::string>();
        if (auto description = value.find("description");
            description != value.end() && description->is_string()) {
          header.description = description->get<std::string>();
        }
        schema.headers.emplace(header.name, std::move(header));
      }
    }
    ABSL_RETURN_IF_ERROR(schema.Validate());
    return schema;
  }
  return absl::NotFoundError(absl::StrCat("action schema not found: ", name));
}

absl::Status RegisterSystemActions(actions::ActionRegistry& registry,
                                   std::shared_ptr<const Environment> environment,
                                   bool register_environment) {
  if (register_environment) {
    ABSL_ASSIGN_OR_RETURN(auto schema, SchemaFromCatalogue("env_get"));
    ABSL_RETURN_IF_ERROR(registry.Register(
        "env_get", std::move(schema),
        [environment = std::move(environment)](
            std::shared_ptr<actions::Action> action) -> a11::Task {
          auto names_node = action->GetInput("names");
          if (!names_node.ok()) return a11::FailedTask(names_node.status());
          auto opt_node = action->GetInput("options");
          if (!opt_node.ok()) return a11::FailedTask(opt_node.status());
          auto names_fut = (*names_node)->NextChunk();
          auto opt_fut = (*opt_node)->NextChunk();
          if (names_fut.IsReady() && opt_fut.IsReady()) {
            return CompleteEnvironment(action, environment, names_fut.Await(),
                                       opt_fut.Await());
          }
          a11::Promise<a11::Unit> promise;
          a11::Task task = promise.future();
          promise.SetCancellationCallback([names_fut, opt_fut]() mutable {
            names_fut.Cancel().IgnoreError();
            opt_fut.Cancel().IgnoreError();
          }).IgnoreError();
          if (names_fut.IsReady()) {
            auto names_val = names_fut.Await();
            opt_fut.OnReady(
                [action = std::move(action), environment,
                 names_val = std::move(names_val),
                 promise = std::move(promise)](
                    const absl::StatusOr<std::optional<data::Chunk>>& opt_val)
                    mutable {
                  ForwardTask(
                      CompleteEnvironment(action, environment, names_val,
                                          opt_val),
                      std::move(promise));
                });
            return task;
          }
          names_fut.OnReady(
              [action = std::move(action), environment,
               opt_fut = std::move(opt_fut), promise = std::move(promise)](
                  const absl::StatusOr<std::optional<data::Chunk>>& names_val)
                  mutable {
                if (opt_fut.IsReady()) {
                  ForwardTask(
                      CompleteEnvironment(action, environment, names_val,
                                          opt_fut.Await()),
                      std::move(promise));
                  return;
                }
                opt_fut.OnReady(
                    [action = std::move(action), environment, names_val,
                     promise = std::move(promise)](
                        const absl::StatusOr<std::optional<data::Chunk>>&
                            opt_val) mutable {
                      ForwardTask(
                          CompleteEnvironment(action, environment, names_val,
                                              opt_val),
                          std::move(promise));
                    });
              });
          return task;
        }));
  }
  ABSL_ASSIGN_OR_RETURN(auto random_schema,
                        SchemaFromCatalogue("random_bytes"));
  ABSL_RETURN_IF_ERROR(registry.Register(
      "random_bytes", std::move(random_schema),
      OptionsDriven(&CompleteRandom)));
  ABSL_ASSIGN_OR_RETURN(auto uuid_schema, SchemaFromCatalogue("new_uuid"));
  uuid_schema.description = "Create version 4 UUIDs from secure host entropy.";
  return registry.Register("new_uuid", std::move(uuid_schema),
                           OptionsDriven(&CompleteUuid));
}

}  // namespace a11::wasm
