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
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Python.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/typing.h>

#include "a11/concurrency/future.h"
#include "python/bindings.h"
#include "python/interop.h"
#include "redis/client.h"
#include "redis/command.h"
#include "redis/key.h"
#include "redis/outcome.h"
#include "redis/primitives.h"
#include "redis/reply.h"
#include "redis/script.h"

namespace a11::python {
namespace {

bool IsBytesLikeOrStr(const py::handle& value) {
  return py::isinstance<py::str>(value) || py::isinstance<py::bytes>(value) ||
         PyByteArray_Check(value.ptr()) != 0 ||
         PyMemoryView_Check(value.ptr()) != 0;
}

std::string RedisBytes(const py::handle& value, const char* name) {
  try {
    if (py::isinstance<py::str>(value)) {
      return value.cast<std::string>();
    }
    if (py::isinstance<py::bytes>(value) ||
        PyByteArray_Check(value.ptr()) != 0 ||
        PyMemoryView_Check(value.ptr()) != 0) {
      const auto borrowed = py::reinterpret_borrow<py::object>(value);
      return py::bytes(borrowed).cast<std::string>();
    }
    ThrowStatus(absl::InvalidArgumentError(std::string(name) +
                                           " must be str or bytes-like"));
  } catch (py::error_already_set& error) {
    ThrowStatus(StatusFromPythonException(error));
  } catch (const std::exception& error) {
    ThrowStatus(absl::InvalidArgumentError(error.what()));
  } catch (...) {
    ThrowStatus(absl::UnknownError(std::string("Converting ") + name +
                                   " raised an exception"));
  }
}

std::vector<std::string> RedisParts(const py::handle& values,
                                    const char* name) {
  if (IsBytesLikeOrStr(values)) {
    ThrowStatus(absl::InvalidArgumentError(
        std::string(name) + " must be a sequence, not one byte string"));
  }
  try {
    std::vector<std::string> result;
    for (const py::handle value : values) {
      result.push_back(RedisBytes(value, name));
    }
    return result;
  } catch (py::error_already_set& error) {
    ThrowStatus(StatusFromPythonException(error));
  } catch (const std::exception& error) {
    ThrowStatus(absl::InvalidArgumentError(error.what()));
  } catch (...) {
    ThrowStatus(absl::UnknownError(std::string("Converting ") + name +
                                   " raised an exception"));
  }
}

std::vector<redis::Key> RedisKeys(const py::handle& values, const char* name) {
  if (IsBytesLikeOrStr(values)) {
    std::vector<redis::Key> single;
    single.emplace_back(RedisBytes(values, name));
    return single;
  }
  std::vector<std::string> raw = RedisParts(values, name);
  std::vector<redis::Key> keys;
  keys.reserve(raw.size());
  for (std::string& part : raw) {
    keys.emplace_back(std::move(part));
  }
  return keys;
}

std::vector<std::pair<std::string, std::string>> RedisFieldPairs(
    const py::handle& value, const char* name) {
  std::vector<std::pair<std::string, std::string>> pairs;
  try {
    py::object entries =
        PyMapping_Check(value.ptr()) != 0 && py::hasattr(value, "items")
            ? value.attr("items")()
            : py::reinterpret_borrow<py::object>(value);
    for (const py::handle item : entries) {
      auto pair = py::reinterpret_borrow<py::sequence>(item);
      if (pair.size() != 2) {
        ThrowStatus(absl::InvalidArgumentError(
            std::string(name) + " must contain (field, value) pairs"));
      }
      pairs.emplace_back(RedisBytes(pair[0], name), RedisBytes(pair[1], name));
    }
    return pairs;
  } catch (py::error_already_set& error) {
    ThrowStatus(StatusFromPythonException(error));
  } catch (const std::exception& error) {
    ThrowStatus(absl::InvalidArgumentError(error.what()));
  }
}

absl::Time RedisDeadline(const py::handle& value) {
  return ValueOrThrow(TimeFromPython(value));
}

absl::Duration RedisRequiredDuration(const py::handle& value) {
  return ValueOrThrow(DurationFromPython(value, false));
}

size_t CheckedSizeOption(std::int64_t value, const char* name) {
  if (value < 0) {
    ThrowStatus(absl::InvalidArgumentError(std::string(name) +
                                           " must be non-negative"));
  }
  return static_cast<size_t>(value);
}

void ValidateClientOptions(const redis::ClientOptions& options) {
  ThrowIfNotOk(options.Validate());
}

py::bytes ReplyBytes(const redis::Reply& reply) {
  const std::string_view value = ValueOrThrow(reply.AsStringView());
  return py::bytes(value.data(), value.size());
}

redis::HashTag HashTagFromPython(const py::handle& value) {
  if (py::isinstance<redis::HashTag>(value)) {
    return value.cast<redis::HashTag>();
  }
  return ValueOrThrow(
      redis::HashTag::Create(RedisBytes(value, "Redis hash tag")));
}

redis::SetOptions BuildSetOptions(const py::object& ttl,
                                  const py::object& expire_at, bool nx, bool xx,
                                  bool keep_ttl, bool get_old) {
  if (nx && xx) {
    ThrowStatus(
        absl::InvalidArgumentError("SET options nx and xx are mutually exclusive"));
  }
  const int expiry_count =
      (!ttl.is_none() ? 1 : 0) + (!expire_at.is_none() ? 1 : 0) +
      (keep_ttl ? 1 : 0);
  if (expiry_count > 1) {
    ThrowStatus(absl::InvalidArgumentError(
        "SET options ttl, expire_at, and keep_ttl are mutually exclusive"));
  }
  redis::SetOptions opts;
  if (nx) {
    opts.condition = redis::SetCondition::kIfNotExists;
  } else if (xx) {
    opts.condition = redis::SetCondition::kIfExists;
  }
  if (!ttl.is_none()) {
    opts.expiry_mode = redis::ExpiryMode::kExpireAfter;
    opts.ttl = RedisRequiredDuration(ttl);
  } else if (!expire_at.is_none()) {
    opts.expiry_mode = redis::ExpiryMode::kExpireAt;
    opts.expire_at = ValueOrThrow(TimeFromPython(expire_at, false));
  } else if (keep_ttl) {
    opts.expiry_mode = redis::ExpiryMode::kKeepTtl;
  }
  opts.get_old = get_old;
  return opts;
}

using PyReplyOrStatusList =
    py::typing::List<py::typing::Union<redis::Reply, NativeStatus>>;

PyReplyOrStatusList StatusOrReplyVectorToPython(
    const std::vector<absl::StatusOr<redis::Reply>>& items) {
  py::list out;
  for (const absl::StatusOr<redis::Reply>& item : items) {
    if (item.ok()) {
      out.append(py::cast(*item));
    } else {
      out.append(StatusToPython(item.status()));
    }
  }
  return out;
}

py::object OptionalBytesToPython(const std::optional<std::string>& value) {
  if (!value.has_value()) {
    return py::none();
  }
  return py::bytes(value->data(), value->size());
}

py::typing::List<py::bytes> BytesVectorToPython(
    const std::vector<std::string>& values) {
  py::list out;
  for (const std::string& item : values) {
    out.append(py::bytes(item.data(), item.size()));
  }
  return out;
}

redis::Client::OnMessage MakeOnMessageCallback(const py::object& on_message) {
  if (on_message.is_none()) {
    return {};
  }
  if (PyCallable_Check(on_message.ptr()) == 0) {
    ThrowStatus(
        absl::InvalidArgumentError("on_message must be callable or None"));
  }
  auto callback_ref =
      std::make_shared<DeferredPyRef>(DeferredPyRef::Borrow(on_message));
  return [callback_ref = std::move(callback_ref)](std::string payload) {
    if (InterpreterIsGoingAway()) {
      return;
    }
    py::gil_scoped_acquire acquire;
    DeferredPythonRefs::Drain();
    try {
      const py::handle fn = callback_ref->handle();
      if (!fn) {
        return;
      }
      fn(py::bytes(payload.data(), payload.size()));
    } catch (py::error_already_set& error) {
      error.restore();
      PyErr_WriteUnraisable(callback_ref->get());
      PyErr_Clear();
    } catch (...) {
      // Never propagate C++ exceptions out of a background fiber callback.
    }
  };
}

}  // namespace

void BindRedis(py::module_& module) {
  py::enum_<redis::ReplyType>(module, "RedisReplyType",
                              "The RESP value kind held by RedisReply.")
      .value("NULL", redis::ReplyType::kNull)
      .value("STRING", redis::ReplyType::kString)
      .value("INTEGER", redis::ReplyType::kInteger)
      .value("DOUBLE", redis::ReplyType::kDouble)
      .value("BOOLEAN", redis::ReplyType::kBoolean)
      .value("ARRAY", redis::ReplyType::kArray)
      .value("MAP", redis::ReplyType::kMap)
      .value("SET", redis::ReplyType::kSet)
      .value("ERROR", redis::ReplyType::kError);

  py::class_<redis::Reply>(
      module, "RedisReply",
      "An owned, binary-safe RESP value returned by RedisClient.")
      .def_property_readonly("type", &redis::Reply::type,
                             "The RESP kind of this value.")
      .def_property_readonly("is_null", &redis::Reply::is_null,
                             "Whether this is a null RESP value.")
      .def_property_readonly("is_error", &redis::Reply::is_error,
                             "Whether this is a nested RESP error value.")
      .def("as_bytes", &ReplyBytes,
           "Return string payload bytes, raising for another RESP kind.")
      .def(
          "as_integer",
          [](const redis::Reply& self) {
            return ValueOrThrow(self.AsInteger());
          },
          "Return the integer payload, raising for another RESP kind.")
      .def(
          "as_float",
          [](const redis::Reply& self) {
            return ValueOrThrow(self.AsDouble());
          },
          "Return the double payload, raising for another RESP kind.")
      .def(
          "as_boolean",
          [](const redis::Reply& self) {
            return ValueOrThrow(self.AsBoolean());
          },
          "Return the boolean payload, raising for another RESP kind.")
      .def(
          "as_elements",
          [](const redis::Reply& self) {
            const std::vector<redis::Reply>* elements =
                ValueOrThrow(self.AsElements());
            return *elements;
          },
          "Return aggregate children; maps alternate key and value entries.")
      .def(
          "as_error",
          [](const redis::Reply& self) {
            return std::string(ValueOrThrow(self.AsError()));
          },
          "Return the error message, raising for another RESP kind.")
      .def(
          "error_as_status",
          [](const redis::Reply& self) -> NativeStatus {
            return NativeStatus(self.ErrorAsStatus());
          },
          "Convert a nested ERROR reply into its mapped Status.")
      .def("debug_string", &redis::Reply::DebugString,
           "Return a diagnostic representation of the RESP value.")
      .def("__bytes__", &ReplyBytes, "Return the bytes held by a string reply.")
      .def("__repr__", &redis::Reply::DebugString,
           "Return a diagnostic representation of the RESP value.");

  py::enum_<redis::DispatchState>(
      module, "RedisDispatchState",
      "Transport-level dispatch disposition attached to Redis outcomes.")
      .value("NOT_SUBMITTED", redis::DispatchState::kNotSubmitted)
      .value("REJECTED_BEFORE_EXECUTION",
             redis::DispatchState::kRejectedBeforeExecution)
      .value("SUBMITTED_OUTCOME_UNKNOWN",
             redis::DispatchState::kSubmittedOutcomeUnknown)
      .value("COMPLETED", redis::DispatchState::kCompleted);

  module.def(
      "redis_dispatch_state",
      [](const PyAnyObject& status_or_error)
          -> std::optional<redis::DispatchState> {
        if (status_or_error.is_none()) {
          return std::nullopt;
        }
        if (py::isinstance<NativeStatus>(status_or_error)) {
          return redis::GetDispatchState(
              status_or_error.cast<const NativeStatus&>().value());
        }
        if (py::hasattr(status_or_error, "status")) {
          py::object status_obj = status_or_error.attr("status");
          if (py::isinstance<NativeStatus>(status_obj)) {
            return redis::GetDispatchState(
                status_obj.cast<const NativeStatus&>().value());
          }
        }
        return redis::GetDispatchState(StatusFromPython(status_or_error));
      },
      "Inspect the transport dispatch disposition attached to a Status or "
      "StatusException.",
      py::arg("status_or_error"));

  py::enum_<redis::ReplayPolicy>(
      module, "RedisReplayPolicy",
      "Conservative replay policy for Redis commands and Lua scripts.")
      .value("NEVER", redis::ReplayPolicy::kNever)
      .value("SAFE_BEFORE_EXECUTION",
             redis::ReplayPolicy::kSafeBeforeExecution)
      .value("IDEMPOTENT", redis::ReplayPolicy::kIdempotent);

  py::enum_<redis::ScriptProvenance>(
      module, "RedisScriptProvenance",
      "Origin classification for a trusted Redis Lua script.")
      .value("COMPILE_TIME", redis::ScriptProvenance::kCompileTime)
      .value("APPROVED_REGISTRY", redis::ScriptProvenance::kApprovedRegistry);

  py::class_<redis::ClientMetrics>(
      module, "RedisClientMetrics",
      "Bounded-cardinality diagnostic counters for one RedisClient.")
      .def_readonly("admitted_commands",
                    &redis::ClientMetrics::admitted_commands)
      .def_readonly("rejected_policy", &redis::ClientMetrics::rejected_policy)
      .def_readonly("rejected_overload",
                    &redis::ClientMetrics::rejected_overload)
      .def_readonly("dispatched_commands",
                    &redis::ClientMetrics::dispatched_commands)
      .def_readonly("completed_commands",
                    &redis::ClientMetrics::completed_commands)
      .def_readonly("failed_commands", &redis::ClientMetrics::failed_commands)
      .def_readonly("retries", &redis::ClientMetrics::retries)
      .def_readonly("unknown_outcomes", &redis::ClientMetrics::unknown_outcomes)
      .def_readonly("timeouts_connect", &redis::ClientMetrics::timeouts_connect)
      .def_readonly("timeouts_queue", &redis::ClientMetrics::timeouts_queue)
      .def_readonly("timeouts_inflight",
                    &redis::ClientMetrics::timeouts_inflight)
      .def_readonly("timeouts_subscribe",
                    &redis::ClientMetrics::timeouts_subscribe)
      .def_readonly("script_misses", &redis::ClientMetrics::script_misses)
      .def_readonly("cluster_redirects",
                    &redis::ClientMetrics::cluster_redirects)
      .def_readonly("reconnects", &redis::ClientMetrics::reconnects)
      .def_readonly("pubsub_gaps", &redis::ClientMetrics::pubsub_gaps)
      .def_readonly("pending_commands", &redis::ClientMetrics::pending_commands)
      .def_readonly("pending_bytes", &redis::ClientMetrics::pending_bytes)
      .def_readonly("active_command_connections",
                    &redis::ClientMetrics::active_command_connections)
      .def_readonly("active_blocking_connections",
                    &redis::ClientMetrics::active_blocking_connections)
      .def_readonly("active_transaction_connections",
                    &redis::ClientMetrics::active_transaction_connections)
      .def("__repr__", [](const redis::ClientMetrics& m) {
        return absl::StrCat(
            "RedisClientMetrics(admitted=", m.admitted_commands,
            ", completed=", m.completed_commands,
            ", failed=", m.failed_commands,
            ", pending=", m.pending_commands,
            ", reconnects=", m.reconnects,
            ", pubsub_gaps=", m.pubsub_gaps, ")");
      });

  py::class_<redis::SetResult>(
      module, "RedisSetResult",
      "Structured outcome of Redis SET (distinguishes applied vs conditional "
      "skip).")
      .def_readonly("applied", &redis::SetResult::applied,
                    "Whether Redis applied the SET operation.")
      .def_property_readonly(
          "previous_value",
          [](const redis::SetResult& self) -> py::typing::Optional<py::bytes> {
            return OptionalBytesToPython(self.previous_value);
          },
          "Previous value returned when get_old=True, otherwise None.")
      .def("__bool__", [](const redis::SetResult& self) { return self.applied; })
      .def("__repr__", [](const redis::SetResult& self) {
        return absl::StrCat(
            "RedisSetResult(applied=", self.applied ? "True" : "False",
            ", has_previous=",
            self.previous_value.has_value() ? "True" : "False", ")");
      });

  module.def(
      "key_slot",
      [](const PyAnyObject& key) -> std::uint16_t {
        return redis::KeySlot(RedisBytes(key, "Redis key"));
      },
      "Compute the Redis Cluster CRC16 hash slot (0..16383) honoring "
      "{hashtag}.",
      py::arg("key"));

  py::class_<redis::HashTag>(
      module, "RedisHashTag",
      "Validated Redis Cluster hash tag forbidding embedded braces.")
      .def(py::init([](std::string tag) {
             return ValueOrThrow(redis::HashTag::Create(std::move(tag)));
           }),
           "Create a validated hash tag.", py::arg("tag"))
      .def_static(
          "create",
          [](std::string tag) {
            return ValueOrThrow(redis::HashTag::Create(std::move(tag)));
          },
          "Create a validated hash tag.", py::arg("tag"))
      .def_property_readonly(
          "value",
          [](const redis::HashTag& self) { return std::string(self.value()); },
          "The unbracketed tag string.")
      .def("bracketed", &redis::HashTag::Bracketed,
           "Return `{tag}` formatted for Redis Cluster slot co-location.")
      .def(
          "__eq__",
          [](const redis::HashTag& self, const redis::HashTag& other) {
            return self == other;
          },
          py::is_operator())
      .def("__str__", &redis::HashTag::Bracketed)
      .def("__repr__", [](const redis::HashTag& self) {
        return absl::StrCat("RedisHashTag(", self.value(), ")");
      });

  py::class_<redis::Namespace>(
      module, "RedisNamespace",
      "Controlled namespace for composing Redis keys and channels without "
      "accidental hash-tag overrides.")
      .def(py::init([](std::string prefix) {
             return ValueOrThrow(redis::Namespace::Create(std::move(prefix)));
           }),
           "Create a validated Redis namespace.", py::arg("prefix"))
      .def_static(
          "create",
          [](std::string prefix) {
            return ValueOrThrow(redis::Namespace::Create(std::move(prefix)));
          },
          "Create a validated Redis namespace.", py::arg("prefix"))
      .def_property_readonly(
          "prefix",
          [](const redis::Namespace& self) {
            return std::string(self.prefix());
          },
          "The validated namespace prefix.")
      .def(
          "child",
          [](const redis::Namespace& self, std::string_view segment,
             std::string_view separator) {
            return ValueOrThrow(self.Child(segment, separator));
          },
          "Create a child namespace `<prefix><segment><separator>`.",
          py::arg("segment"), py::arg("separator") = ":")
      .def(
          "make_key",
          [](const redis::Namespace& self, const PyAnyObject& segments,
             std::string_view separator) {
            std::vector<std::string> parts;
            if (IsBytesLikeOrStr(segments)) {
              parts.push_back(RedisBytes(segments, "Redis key segment"));
            } else {
              parts = RedisParts(segments, "Redis key segment");
            }
            if (parts.empty()) {
              ThrowStatus(absl::InvalidArgumentError(
                  "Redis key requires at least one segment"));
            }
            std::string out(self.prefix());
            for (size_t i = 0; i < parts.size(); ++i) {
              if (absl::StrContains(parts[i], "{") ||
                  absl::StrContains(parts[i], "}")) {
                ThrowStatus(absl::InvalidArgumentError(
                    "Redis key segment must not contain '{' or '}'; use "
                    "make_tagged_key"));
              }
              if (i > 0) {
                out.append(separator.data(), separator.size());
              }
              out.append(parts[i]);
            }
            return out;
          },
          "Build a key under this namespace, rejecting braces in segments.",
          py::arg("segments"), py::arg("separator") = ":")
      .def(
          "make_tagged_key",
          [](const redis::Namespace& self, const PyAnyObject& tag,
             std::string_view suffix, std::string_view separator) {
            const redis::HashTag validated_tag = HashTagFromPython(tag);
            return ValueOrThrow(
                       self.MakeTaggedKey(validated_tag, suffix, separator))
                .str();
          },
          "Build `<prefix>{<tag>}<separator><suffix>` guaranteeing cluster "
          "slot co-location.",
          py::arg("tag"), py::arg("suffix") = "", py::arg("separator") = ":")
      .def(
          "make_channel",
          [](const redis::Namespace& self, std::string_view name) {
            return ValueOrThrow(self.MakeChannel(name)).str();
          },
          "Build a literal Pub/Sub channel under this namespace.",
          py::arg("name"))
      .def(
          "make_tagged_channel",
          [](const redis::Namespace& self, const PyAnyObject& tag,
             std::string_view suffix, std::string_view separator) {
            const redis::HashTag validated_tag = HashTagFromPython(tag);
            return ValueOrThrow(
                       self.MakeTaggedChannel(validated_tag, suffix, separator))
                .str();
          },
          "Build a hash-tagged Pub/Sub channel under this namespace.",
          py::arg("tag"), py::arg("suffix") = "", py::arg("separator") = ":")
      .def("__repr__", [](const redis::Namespace& self) {
        return absl::StrCat("RedisNamespace(", self.prefix(), ")");
      });

  py::class_<redis::TrustedScript>(
      module, "RedisTrustedScript",
      "Immutable trusted Lua script descriptor with precomputed SHA-1 cache "
      "digest.")
      .def_static(
          "from_source",
          [](std::string source, std::string name,
             redis::ReplayPolicy replay_policy, bool read_only,
             std::optional<size_t> expected_key_count) {
            if (source.empty()) {
              ThrowStatus(
                  absl::InvalidArgumentError("Script source must not be empty"));
            }
            if (name.empty()) {
              const std::string sha = redis::ComputeScriptSha1Hex(source);
              name = absl::StrCat("python:", sha.substr(0, 12));
            }
            redis::ApprovedScriptRegistry registry;
            ThrowIfNotOk(registry.Register(name, std::move(source),
                                           replay_policy, read_only,
                                           expected_key_count));
            return ValueOrThrow(registry.Lookup(name));
          },
          "Create an immutable script descriptor from vetted Lua source.",
          py::arg("source"), py::arg("name") = "",
          py::arg("replay_policy") = redis::ReplayPolicy::kSafeBeforeExecution,
          py::arg("read_only") = false,
          py::arg("expected_key_count") = std::nullopt)
      .def_property_readonly("name", &redis::TrustedScript::name,
                             "Observability name of this script.")
      .def_property_readonly("sha1", &redis::TrustedScript::sha1,
                             "Precomputed 40-hex-character Redis SHA-1 digest.")
      .def_property_readonly(
          "source",
          [](const redis::TrustedScript& self) { return *self.source(); },
          "Immutable Lua source used for NOSCRIPT fallback.")
      .def_property_readonly("provenance", &redis::TrustedScript::provenance,
                             "Provenance classification of this script.")
      .def_property_readonly("replay_policy",
                             &redis::TrustedScript::replay_policy,
                             "Configured replay policy.")
      .def_property_readonly("read_only", &redis::TrustedScript::read_only,
                             "Whether the script is declared read-only.")
      .def_property_readonly("expected_key_count",
                             &redis::TrustedScript::expected_key_count,
                             "Optional fixed key count validated before send.")
      .def("__repr__", [](const redis::TrustedScript& self) {
        return absl::StrCat("RedisTrustedScript(name=", self.name(),
                            ", sha1=", self.sha1(), ")");
      });

  py::class_<redis::ApprovedScriptRegistry>(
      module, "RedisApprovedScriptRegistry",
      "Sealable registry of host-approved Redis Lua scripts.")
      .def(py::init<>(), "Create an empty unsealed script registry.")
      .def(
          "register",
          [](redis::ApprovedScriptRegistry& self, std::string name,
             std::string source, redis::ReplayPolicy replay_policy,
             bool read_only, std::optional<size_t> expected_key_count) {
            ThrowIfNotOk(self.Register(std::move(name), std::move(source),
                                       replay_policy, read_only,
                                       expected_key_count));
          },
          "Register an approved Lua script before sealing.", py::arg("name"),
          py::arg("source"),
          py::arg("replay_policy") = redis::ReplayPolicy::kSafeBeforeExecution,
          py::arg("read_only") = false,
          py::arg("expected_key_count") = std::nullopt)
      .def("seal", &redis::ApprovedScriptRegistry::Seal,
           "Seal the registry so further runtime registrations fail.")
      .def_property_readonly("sealed", &redis::ApprovedScriptRegistry::sealed,
                             "Whether the registry has been sealed.")
      .def(
          "lookup",
          [](const redis::ApprovedScriptRegistry& self, std::string_view name) {
            return ValueOrThrow(self.Lookup(name));
          },
          "Look up a previously registered TrustedScript by name.",
          py::arg("name"));

  py::class_<redis::Pipeline>(
      module, "RedisPipeline",
      "Explicit batch of non-blocking commands flushed in one loop submission.")
      .def(py::init<>(), "Create an empty command pipeline.")
      .def(
          "add_command",
          [](redis::Pipeline& self,
             const PyAnyObject& parts) -> redis::Pipeline& {
            self.AddRaw(RedisParts(parts, "Redis command part"));
            return self;
          },
          "Append one raw binary-safe command to the pipeline.",
          py::arg("parts"), py::return_value_policy::reference_internal)
      .def(
          "add_get",
          [](redis::Pipeline& self,
             const PyAnyObject& key) -> redis::Pipeline& {
            auto cmd = redis::Get(redis::Key(RedisBytes(key, "Redis key")));
            if (!cmd.encoded.ok()) {
              ThrowStatus(cmd.encoded.build_error);
            }
            self.Add(std::move(cmd));
            return self;
          },
          "Append a GET command to the pipeline.", py::arg("key"),
          py::return_value_policy::reference_internal)
      .def(
          "add_set",
          [](redis::Pipeline& self, const PyAnyObject& key,
             const PyAnyObject& value, const py::object& ttl,
             const py::object& expire_at, bool nx, bool xx, bool keep_ttl,
             bool get_old) -> redis::Pipeline& {
            const redis::SetOptions opts =
                BuildSetOptions(ttl, expire_at, nx, xx, keep_ttl, get_old);
            auto cmd = redis::Set(redis::Key(RedisBytes(key, "Redis key")),
                                  RedisBytes(value, "Redis value"), opts);
            if (!cmd.encoded.ok()) {
              ThrowStatus(cmd.encoded.build_error);
            }
            self.Add(std::move(cmd));
            return self;
          },
          "Append a SET command to the pipeline.", py::arg("key"),
          py::arg("value"), py::arg("ttl") = py::none(),
          py::arg("expire_at") = py::none(), py::arg("nx") = false,
          py::arg("xx") = false, py::arg("keep_ttl") = false,
          py::arg("get_old") = false,
          py::return_value_policy::reference_internal)
      .def(
          "add_del",
          [](redis::Pipeline& self,
             const PyAnyObject& keys) -> redis::Pipeline& {
            std::vector<redis::Key> converted = RedisKeys(keys, "Redis key");
            auto cmd = redis::Del(converted);
            if (!cmd.encoded.ok()) {
              ThrowStatus(cmd.encoded.build_error);
            }
            self.Add(std::move(cmd));
            return self;
          },
          "Append a DEL command for one key or a sequence of keys.",
          py::arg("keys"), py::return_value_policy::reference_internal)
      .def(
          "add_script",
          [](redis::Pipeline& self, const redis::TrustedScript& script,
             const PyAnyObject& keys,
             const PyAnyObject& arguments) -> redis::Pipeline& {
            std::vector<std::string> key_names =
                RedisParts(keys, "Redis script key");
            std::vector<std::string> arg_values =
                RedisParts(arguments, "Redis script argument");
            self.AddScript(script, key_names, std::move(arg_values));
            return self;
          },
          "Append a TrustedScript invocation to the pipeline.",
          py::arg("script"), py::arg("keys"), py::arg("arguments") = py::tuple(),
          py::return_value_policy::reference_internal)
      .def_property_readonly("size", &redis::Pipeline::size,
                             "Number of queued commands in this pipeline.")
      .def_property_readonly("empty", &redis::Pipeline::empty,
                             "Whether the pipeline contains zero commands.")
      .def("__len__", &redis::Pipeline::size);

  py::class_<redis::ExecResult>(
      module, "RedisExecResult",
      "Outcome of Transaction.exec() distinguishing WATCH abort vs per-command "
      "results.")
      .def_readonly("aborted", &redis::ExecResult::aborted,
                    "True when EXEC returned nil (e.g. WATCHed key modified).")
      .def_property_readonly(
          "ok", &redis::ExecResult::ok,
          "True when EXEC succeeded and every queued command returned OK.")
      .def_property_readonly(
          "results",
          [](const redis::ExecResult& self) -> PyReplyOrStatusList {
            return StatusOrReplyVectorToPython(self.results);
          },
          "Per-queued-command RedisReply or Status (populated when not "
          "aborted).")
      .def("__repr__", [](const redis::ExecResult& self) {
        return absl::StrCat("RedisExecResult(aborted=",
                            self.aborted ? "True" : "False",
                            ", count=", self.results.size(), ")");
      });

  py::classh<redis::Transaction>(
      module, "RedisTransaction",
      "Exclusive lease over a dedicated connection for WATCH/MULTI/EXEC.")
      .def(
          "watch",
          [](const std::shared_ptr<redis::Transaction>& self,
             const PyAnyObject& keys,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<redis::Key> converted = RedisKeys(keys, "Redis key");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->Watch(converted, until);
            }));
          },
          "Execute WATCH on one key or a sequence of keys before multi().",
          py::arg("keys"), py::arg("deadline") = py::none())
      .def(
          "unwatch",
          [](const std::shared_ptr<redis::Transaction>& self,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Unwatch(until); }));
          },
          "Execute UNWATCH before multi().", py::arg("deadline") = py::none())
      .def(
          "command",
          [](const std::shared_ptr<redis::Transaction>& self,
             const PyAnyObject& parts,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<std::string> converted =
                RedisParts(parts, "Redis command part");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil(
                [&] { return self->Command(std::move(converted), until); }));
          },
          "Execute an ordinary read/command on this pinned connection before "
          "multi().",
          py::arg("parts"), py::arg("deadline") = py::none())
      .def(
          "multi",
          [](const std::shared_ptr<redis::Transaction>& self,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Multi(until); }));
          },
          "Begin a MULTI block on this pinned connection.",
          py::arg("deadline") = py::none())
      .def(
          "queue",
          [](const std::shared_ptr<redis::Transaction>& self,
             const PyAnyObject& parts,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<std::string> converted =
                RedisParts(parts, "Redis command part");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil(
                [&] { return self->QueueRaw(std::move(converted), until); }));
          },
          "Queue one command inside an active MULTI block.", py::arg("parts"),
          py::arg("deadline") = py::none())
      .def(
          "exec",
          [](const std::shared_ptr<redis::Transaction>& self,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Exec(until); }));
          },
          "Execute EXEC and return structured per-command outcomes.",
          py::arg("deadline") = py::none())
      .def(
          "discard",
          [](const std::shared_ptr<redis::Transaction>& self,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Discard(until); }));
          },
          "Execute DISCARD to abort an active MULTI block.",
          py::arg("deadline") = py::none())
      .def(
          "release",
          [](redis::Transaction& self) { WithoutGil([&] { self.Release(); }); },
          "Asynchronously release the pinned connection back to the pool.");

  py::classh<redis::BlockingLease>(
      module, "RedisBlockingLease",
      "Exclusive lease over a dedicated connection for blocking commands.")
      .def(
          "command",
          [](const std::shared_ptr<redis::BlockingLease>& self,
             const PyAnyObject& parts,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<std::string> converted =
                RedisParts(parts, "Redis command part");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil(
                [&] { return self->Command(std::move(converted), until); }));
          },
          "Execute one command (e.g. BLPOP, BRPOP, XREAD BLOCK) on this "
          "dedicated connection.",
          py::arg("parts"), py::arg("deadline") = py::none())
      .def(
          "release",
          [](redis::BlockingLease& self) {
            WithoutGil([&] { self.Release(); });
          },
          "Asynchronously release the dedicated blocking connection.");

  py::class_<redis::ClientOptions>(
      module, "RedisClientOptions",
      "Connection, TLS, pooling, cluster, resource bound, and timeout policy "
      "for Redis.")
      .def(py::init([](std::string host, int port, std::string username,
                       std::string password, int database,
                       std::string client_name, bool tls, bool tls_verify_peer,
                       std::string tls_ca_file, std::string tls_ca_path,
                       std::string tls_client_cert_file,
                       std::string tls_client_key_file,
                       std::string tls_server_name,
                       const py::object& connect_timeout,
                       const py::object& command_timeout, bool auto_reconnect,
                       const py::object& reconnect_initial_delay,
                       const py::object& reconnect_max_delay, bool resp3,
                       bool enable_cluster, int max_redirects,
                       std::int64_t pool_size, std::int64_t io_threads,
                       std::int64_t max_blocking_connections,
                       std::int64_t max_transaction_connections,
                       std::int64_t max_pending_commands,
                       std::int64_t max_pending_bytes,
                       std::int64_t max_reply_bytes,
                       std::int64_t max_pipeline_size,
                       std::int64_t max_pending_subscription_callbacks,
                       bool allow_unsafe_raw_commands) {
             redis::ClientOptions options{
                 .host = std::move(host),
                 .port = port,
                 .username = std::move(username),
                 .password = std::move(password),
                 .database = database,
                 .client_name = std::move(client_name),
                 .tls = tls,
                 .tls_verify_peer = tls_verify_peer,
                 .tls_ca_file = std::move(tls_ca_file),
                 .tls_ca_path = std::move(tls_ca_path),
                 .tls_client_cert_file = std::move(tls_client_cert_file),
                 .tls_client_key_file = std::move(tls_client_key_file),
                 .tls_server_name = std::move(tls_server_name),
                 .connect_timeout = absl::Seconds(10),
                 .command_timeout = absl::Seconds(10),
                 .auto_reconnect = auto_reconnect,
                 .reconnect_initial_delay = absl::Milliseconds(50),
                 .reconnect_max_delay = absl::Seconds(5),
                 .resp3 = resp3,
                 .enable_cluster = enable_cluster,
                 .max_redirects = max_redirects,
                 .pool_size = CheckedSizeOption(pool_size, "pool_size"),
                 .io_threads = CheckedSizeOption(io_threads, "io_threads"),
                 .max_blocking_connections = CheckedSizeOption(
                     max_blocking_connections, "max_blocking_connections"),
                 .max_transaction_connections = CheckedSizeOption(
                     max_transaction_connections,
                     "max_transaction_connections"),
                 .max_pending_commands = CheckedSizeOption(
                     max_pending_commands, "max_pending_commands"),
                 .max_pending_bytes =
                     CheckedSizeOption(max_pending_bytes, "max_pending_bytes"),
                 .max_reply_bytes =
                     CheckedSizeOption(max_reply_bytes, "max_reply_bytes"),
                 .max_pipeline_size =
                     CheckedSizeOption(max_pipeline_size, "max_pipeline_size"),
                 .max_pending_subscription_callbacks = CheckedSizeOption(
                     max_pending_subscription_callbacks,
                     "max_pending_subscription_callbacks"),
                 .allow_unsafe_raw_commands = allow_unsafe_raw_commands,
             };
             if (!connect_timeout.is_none()) {
               options.connect_timeout =
                   ValueOrThrow(DurationFromPython(connect_timeout, false));
             }
             if (!command_timeout.is_none()) {
               options.command_timeout =
                   ValueOrThrow(DurationFromPython(command_timeout, false));
             }
             if (!reconnect_initial_delay.is_none()) {
               options.reconnect_initial_delay = ValueOrThrow(
                   DurationFromPython(reconnect_initial_delay, false));
             }
             if (!reconnect_max_delay.is_none()) {
               options.reconnect_max_delay =
                   ValueOrThrow(DurationFromPython(reconnect_max_delay, false));
             }
             ValidateClientOptions(options);
             return options;
           }),
           "Construct validated Redis connection options.",
           py::arg("host") = "127.0.0.1", py::arg("port") = 6379,
           py::arg("username") = "", py::arg("password") = "",
           py::arg("database") = 0, py::arg("client_name") = "a11",
           py::arg("tls") = false, py::arg("tls_verify_peer") = true,
           py::arg("tls_ca_file") = "", py::arg("tls_ca_path") = "",
           py::arg("tls_client_cert_file") = "",
           py::arg("tls_client_key_file") = "",
           py::arg("tls_server_name") = "",
           py::arg("connect_timeout") = py::none(),
           py::arg("command_timeout") = py::none(),
           py::arg("auto_reconnect") = true,
           py::arg("reconnect_initial_delay") = py::none(),
           py::arg("reconnect_max_delay") = py::none(),
           py::arg("resp3") = false, py::arg("enable_cluster") = false,
           py::arg("max_redirects") = 5, py::arg("pool_size") = 1,
           py::arg("io_threads") = 1, py::arg("max_blocking_connections") = 8,
           py::arg("max_transaction_connections") = 16,
           py::arg("max_pending_commands") = 16384,
           py::arg("max_pending_bytes") = 64 * 1024 * 1024,
           py::arg("max_reply_bytes") = 64 * 1024 * 1024,
           py::arg("max_pipeline_size") = 4096,
           py::arg("max_pending_subscription_callbacks") = 4096,
           py::arg("allow_unsafe_raw_commands") = false)
      .def_readwrite("host", &redis::ClientOptions::host,
                     "Redis host name or IP address.")
      .def_readwrite("port", &redis::ClientOptions::port, "Redis TCP port.")
      .def_readwrite("username", &redis::ClientOptions::username,
                     "ACL username, if authentication is enabled.")
      .def_readwrite("password", &redis::ClientOptions::password,
                     "ACL password, if authentication is enabled.")
      .def_readwrite("database", &redis::ClientOptions::database,
                     "Logical Redis database selected after connection.")
      .def_readwrite("client_name", &redis::ClientOptions::client_name,
                     "Name reported through CLIENT SETNAME.")
      .def_readwrite("tls", &redis::ClientOptions::tls,
                     "Enable native TLS (never downgraded to plaintext).")
      .def_readwrite("tls_verify_peer", &redis::ClientOptions::tls_verify_peer,
                     "Verify server certificate chain and hostname/IP SAN.")
      .def_readwrite("tls_ca_file", &redis::ClientOptions::tls_ca_file,
                     "Path to PEM CA bundle file for TLS verification.")
      .def_readwrite("tls_ca_path", &redis::ClientOptions::tls_ca_path,
                     "Path to OpenSSL CA directory for TLS verification.")
      .def_readwrite("tls_client_cert_file",
                     &redis::ClientOptions::tls_client_cert_file,
                     "Path to client certificate PEM file for mTLS.")
      .def_readwrite("tls_client_key_file",
                     &redis::ClientOptions::tls_client_key_file,
                     "Path to client private key PEM file for mTLS.")
      .def_readwrite("tls_server_name", &redis::ClientOptions::tls_server_name,
                     "Optional SNI/SAN override for TLS verification.")
      .def_property(
          "connect_timeout",
          [](const redis::ClientOptions& self) -> NativeDuration {
            return NativeDuration(self.connect_timeout);
          },
          [](redis::ClientOptions& self, const py::handle& value) {
            self.connect_timeout =
                ValueOrThrow(DurationFromPython(value, false));
          },
          "Maximum time allowed for establishing a connection.")
      .def_property(
          "command_timeout",
          [](const redis::ClientOptions& self) -> NativeDuration {
            return NativeDuration(self.command_timeout);
          },
          [](redis::ClientOptions& self, const py::handle& value) {
            self.command_timeout =
                ValueOrThrow(DurationFromPython(value, false));
          },
          "Default maximum time allowed for one command.")
      .def_readwrite("auto_reconnect", &redis::ClientOptions::auto_reconnect,
                     "Automatically reconnect dropped connections.")
      .def_property(
          "reconnect_initial_delay",
          [](const redis::ClientOptions& self) -> NativeDuration {
            return NativeDuration(self.reconnect_initial_delay);
          },
          [](redis::ClientOptions& self, const py::handle& value) {
            self.reconnect_initial_delay =
                ValueOrThrow(DurationFromPython(value, false));
          },
          "Initial backoff delay before reconnecting.")
      .def_property(
          "reconnect_max_delay",
          [](const redis::ClientOptions& self) -> NativeDuration {
            return NativeDuration(self.reconnect_max_delay);
          },
          [](redis::ClientOptions& self, const py::handle& value) {
            self.reconnect_max_delay =
                ValueOrThrow(DurationFromPython(value, false));
          },
          "Maximum exponential backoff delay before reconnecting.")
      .def_readwrite("resp3", &redis::ClientOptions::resp3,
                     "Negotiate RESP3 via HELLO 3 on connection setup.")
      .def_readwrite("enable_cluster", &redis::ClientOptions::enable_cluster,
                     "Enable Redis Cluster slot routing and MOVED/ASK "
                     "handling.")
      .def_readwrite("max_redirects", &redis::ClientOptions::max_redirects,
                     "Maximum Cluster MOVED/ASK redirects per command.")
      .def_readwrite("pool_size", &redis::ClientOptions::pool_size,
                     "Number of multiplexed command connections.")
      .def_readwrite("io_threads", &redis::ClientOptions::io_threads,
                     "Number of sharded libuv I/O loops for Redis traffic.")
      .def_readwrite("max_blocking_connections",
                     &redis::ClientOptions::max_blocking_connections,
                     "Maximum concurrent leased blocking connections.")
      .def_readwrite("max_transaction_connections",
                     &redis::ClientOptions::max_transaction_connections,
                     "Maximum concurrent leased transaction connections.")
      .def_readwrite("max_pending_commands",
                     &redis::ClientOptions::max_pending_commands,
                     "Admission bound on queued + in-flight commands.")
      .def_readwrite("max_pending_bytes",
                     &redis::ClientOptions::max_pending_bytes,
                     "Admission bound on total pending outbound command bytes.")
      .def_readwrite("max_reply_bytes", &redis::ClientOptions::max_reply_bytes,
                     "Maximum byte budget accepted for a single RESP reply.")
      .def_readwrite("max_pipeline_size",
                     &redis::ClientOptions::max_pipeline_size,
                     "Maximum commands permitted in one pipeline submission.")
      .def_readwrite("max_pending_subscription_callbacks",
                     &redis::ClientOptions::max_pending_subscription_callbacks,
                     "Maximum queued Pub/Sub message callbacks before drop.")
      .def_readwrite(
          "allow_unsafe_raw_commands",
          &redis::ClientOptions::allow_unsafe_raw_commands,
          "Permit explicit_unsafe_command() for unrecognized/module commands.")
      .def("validate", &ValidateClientOptions,
           "Raise if these connection options are invalid.")
      .def("debug_string", &redis::ClientOptions::DebugString,
           "Return a secret-redacted diagnostic representation.")
      .def_static(
          "from_url",
          [](std::string_view url) {
            return ValueOrThrow(redis::ClientOptions::FromUrl(url));
          },
          "Parse a `redis://` or `rediss://` URL without exposing passwords in "
          "errors.",
          py::arg("url"))
      .def_static(
          "from_environment",
          [] { return ValueOrThrow(redis::ClientOptions::FromEnvironment()); },
          "Read A11_REDIS_URL and/or the individual A11_REDIS_* variables.")
      .def("__repr__", &redis::ClientOptions::DebugString,
           "Return a secret-redacted diagnostic representation.")
      .def(
          "__eq__",
          [](const redis::ClientOptions& self,
             const redis::ClientOptions& other) { return self == other; },
          py::is_operator());

  py::classh<redis::Subscription>(
      module, "RedisSubscription",
      "A broadcast Pub/Sub subscription with generation waits and reconnect "
      "gap tracking.")
      .def_property_readonly("channel", &redis::Subscription::channel,
                             "The subscribed Redis channel or pattern.")
      .def_property_readonly("is_pattern", &redis::Subscription::is_pattern,
                             "Whether this is a PSUBSCRIBE pattern.")
      .def_property_readonly("generation", &redis::Subscription::generation,
                             "The current broadcast generation.")
      .def_property_readonly(
          "reconnect_epoch", &redis::Subscription::reconnect_epoch,
          "Monotonic counter incremented when Pub/Sub reconnects after a gap.")
      .def(
          "wait",
          [](const std::shared_ptr<redis::Subscription>& self,
             std::uint64_t after,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Wait(after, until); }));
          },
          "Await a message or reconnect gap newer than generation `after`.",
          py::arg("after"), py::arg("deadline") = py::none());

  py::classh<redis::Client>(
      module, "RedisClient",
      "An asynchronous, hardened hiredis/libuv client using A11 futures.")
      .def(py::init([](redis::ClientOptions options) {
             return ValueOrThrow(
                 redis::Client::CreateShared(std::move(options)));
           }),
           "Create a client and begin connecting without blocking.",
           py::arg("options") = redis::ClientOptions{})
      .def_static(
          "create",
          [](redis::ClientOptions options) {
            return ValueOrThrow(
                redis::Client::CreateShared(std::move(options)));
          },
          "Create a client and begin connecting without blocking.",
          py::arg("options") = redis::ClientOptions{})
      .def_property_readonly(
          "options", [](const redis::Client& self) { return self.options(); },
          "A copy of the client's connection options.")
      .def("metrics", &redis::Client::Metrics,
           "Return a bounded-cardinality diagnostic metrics snapshot.")
      .def(
          "ready",
          [](const std::shared_ptr<redis::Client>& self) {
            return FutureToPython(WithoutGil([&] { return self->Ready(); }));
          },
          "Await initialization of command and Pub/Sub connections.")
      .def(
          "command",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& parts,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<std::string> converted =
                RedisParts(parts, "Redis command part");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil(
                [&] { return self->Command(std::move(converted), until); }));
          },
          "Execute a binary-safe command subject to shared-connection policy.",
          py::arg("parts"), py::arg("deadline") = py::none())
      .def(
          "explicit_unsafe_command",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& parts,
             const py::typing::Optional<NativeTime>& deadline,
             std::optional<std::uint16_t> target_slot) {
            std::vector<std::string> converted =
                RedisParts(parts, "Redis command part");
            const absl::Time until = RedisDeadline(deadline);
            redis::ExplicitUnsafeCommand cmd(std::move(converted), target_slot);
            return FutureToPython(WithoutGil(
                [&] { return self->UnsafeCommand(std::move(cmd), until); }));
          },
          "Execute an unrecognized/module command when "
          "allow_unsafe_raw_commands=True.",
          py::arg("parts"), py::arg("deadline") = py::none(),
          py::arg("target_slot") = std::nullopt)
      .def(
          "eval",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& script, const PyAnyObject& keys,
             const PyAnyObject& arguments,
             const py::typing::Optional<NativeTime>& deadline) {
            std::string source = RedisBytes(script, "Redis script");
            std::vector<std::string> key_names =
                RedisParts(keys, "Redis script key");
            std::vector<std::string> values =
                RedisParts(arguments, "Redis script argument");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->Eval(std::move(source), std::move(key_names),
                                std::move(values), until);
            }));
          },
          "Execute Lua while explicitly declaring every cluster-sensitive key.",
          py::arg("script"), py::arg("keys"),
          py::arg("arguments") = py::tuple(), py::arg("deadline") = py::none())
      .def(
          "eval_sha",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& sha1, const PyAnyObject& keys,
             const PyAnyObject& arguments,
             const py::typing::Optional<NativeTime>& deadline) {
            std::string sha = RedisBytes(sha1, "Redis script sha1");
            std::vector<std::string> key_names =
                RedisParts(keys, "Redis script key");
            std::vector<std::string> values =
                RedisParts(arguments, "Redis script argument");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->EvalSha(sha, key_names, std::move(values), until);
            }));
          },
          "Execute a cached Lua script by SHA-1 digest.", py::arg("sha1"),
          py::arg("keys"), py::arg("arguments") = py::tuple(),
          py::arg("deadline") = py::none())
      .def(
          "eval_sha_with_fallback",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& script, const PyAnyObject& keys,
             const PyAnyObject& arguments,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<std::string> key_names =
                RedisParts(keys, "Redis script key");
            std::vector<std::string> values =
                RedisParts(arguments, "Redis script argument");
            const absl::Time until = RedisDeadline(deadline);
            if (py::isinstance<redis::TrustedScript>(script)) {
              const auto& trusted = script.cast<const redis::TrustedScript&>();
              return FutureToPython(WithoutGil([&] {
                return self->ExecuteScript(trusted, key_names,
                                           std::move(values), until);
              }));
            }
            auto source = std::make_shared<const std::string>(
                RedisBytes(script, "Redis script"));
            const std::string sha = redis::ComputeScriptSha1Hex(*source);
            return FutureToPython(WithoutGil([&] {
              return self->EvalShaWithFallback(
                  sha, std::move(source), key_names, std::move(values), until);
            }));
          },
          "Execute via EVALSHA with automatic NOSCRIPT -> EVAL fallback.",
          py::arg("script"), py::arg("keys"),
          py::arg("arguments") = py::tuple(), py::arg("deadline") = py::none())
      .def(
          "execute_script",
          [](const std::shared_ptr<redis::Client>& self,
             const redis::TrustedScript& script, const PyAnyObject& keys,
             const PyAnyObject& arguments,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<std::string> key_names =
                RedisParts(keys, "Redis script key");
            std::vector<std::string> values =
                RedisParts(arguments, "Redis script argument");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->ExecuteScript(script, key_names, std::move(values),
                                         until);
            }));
          },
          "Execute a RedisTrustedScript via EVALSHA with automatic NOSCRIPT "
          "fallback.",
          py::arg("script"), py::arg("keys"),
          py::arg("arguments") = py::tuple(), py::arg("deadline") = py::none())
      .def(
          "execute_pipeline",
          [](const std::shared_ptr<redis::Client>& self,
             const redis::Pipeline& pipeline,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::Pipeline copy = pipeline;
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPythonAs<PyReplyOrStatusList>(
                WithoutGil([&] {
                  return self->ExecutePipeline(std::move(copy), until);
                }),
                [](const std::vector<absl::StatusOr<redis::Reply>>& items)
                    -> py::object {
                  return StatusOrReplyVectorToPython(items);
                });
          },
          "Flush a RedisPipeline and return one RedisReply or Status per "
          "command.",
          py::arg("pipeline"), py::arg("deadline") = py::none())
      .def(
          "begin_transaction",
          [](const std::shared_ptr<redis::Client>& self,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->BeginTransaction(until); }));
          },
          "Lease a dedicated connection for WATCH/MULTI/EXEC transactions.",
          py::arg("deadline") = py::none())
      .def(
          "acquire_blocking",
          [](const std::shared_ptr<redis::Client>& self,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->AcquireBlocking(until); }));
          },
          "Lease a dedicated connection for blocking commands (BLPOP/XREAD "
          "BLOCK).",
          py::arg("deadline") = py::none())
      .def(
          "subscribe",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& channel, const py::object& on_message,
             const py::object& deadline) {
            std::string name = RedisBytes(channel, "Redis channel");
            py::object cb_obj = on_message;
            py::object deadline_obj = deadline;
            // Backward compatibility: subscribe(channel, deadline)
            if (deadline_obj.is_none() &&
                py::isinstance<NativeTime>(cb_obj)) {
              deadline_obj = cb_obj;
              cb_obj = py::none();
            }
            const absl::Time until = RedisDeadline(deadline_obj);
            redis::Client::OnMessage callback = MakeOnMessageCallback(cb_obj);
            if (!callback) {
              return FutureToPython(WithoutGil(
                  [&] { return self->Subscribe(std::move(name), until); }));
            }
            return FutureToPython(WithoutGil([&] {
              return self->Subscribe(std::move(name), std::move(callback),
                                     until);
            }));
          },
          "Subscribe to a literal channel with optional payload callback.",
          py::arg("channel"), py::arg("on_message") = py::none(),
          py::arg("deadline") = py::none())
      .def(
          "psubscribe",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& pattern, const py::object& on_message,
             const py::object& deadline) {
            redis::Pattern pat = ValueOrThrow(
                redis::Pattern::Create(RedisBytes(pattern, "Redis pattern")));
            py::object cb_obj = on_message;
            py::object deadline_obj = deadline;
            if (deadline_obj.is_none() &&
                py::isinstance<NativeTime>(cb_obj)) {
              deadline_obj = cb_obj;
              cb_obj = py::none();
            }
            const absl::Time until = RedisDeadline(deadline_obj);
            redis::Client::OnMessage callback = MakeOnMessageCallback(cb_obj);
            return FutureToPython(WithoutGil([&] {
              return self->PSubscribe(pat, std::move(callback), until);
            }));
          },
          "Subscribe to a glob pattern via PSUBSCRIBE with optional payload "
          "callback.",
          py::arg("pattern"), py::arg("on_message") = py::none(),
          py::arg("deadline") = py::none())
      // ---- Typed convenience methods ----
      .def(
          "get",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::StringKey<std::string> k(RedisBytes(key, "Redis key"));
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPythonAs<py::typing::Optional<py::bytes>>(
                WithoutGil([&] { return self->Get(k, until); }),
                [](const std::optional<std::string>& value) {
                  return OptionalBytesToPython(value);
                });
          },
          "Execute GET key, returning bytes or None if missing.",
          py::arg("key"), py::arg("deadline") = py::none())
      .def(
          "set",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const PyAnyObject& value, const py::object& ttl,
             const py::object& expire_at, bool nx, bool xx, bool keep_ttl,
             bool get_old, const py::typing::Optional<NativeTime>& deadline) {
            redis::StringKey<std::string> k(RedisBytes(key, "Redis key"));
            std::string val = RedisBytes(value, "Redis value");
            const redis::SetOptions opts =
                BuildSetOptions(ttl, expire_at, nx, xx, keep_ttl, get_old);
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Set(k, val, opts, until); }));
          },
          "Execute SET key value with optional expiry and condition flags.",
          py::arg("key"), py::arg("value"), py::arg("ttl") = py::none(),
          py::arg("expire_at") = py::none(), py::arg("nx") = false,
          py::arg("xx") = false, py::arg("keep_ttl") = false,
          py::arg("get_old") = false, py::arg("deadline") = py::none())
      .def(
          "delete",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& keys,
             const py::typing::Optional<NativeTime>& deadline) {
            std::vector<redis::Key> converted = RedisKeys(keys, "Redis key");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->Execute(redis::Del(converted), until);
            }));
          },
          "Execute DEL for one key or a sequence of keys.", py::arg("keys"),
          py::arg("deadline") = py::none())
      .def(
          "increment",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             std::int64_t delta,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::CounterKey k(RedisBytes(key, "Redis key"));
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Increment(k, delta, until); }));
          },
          "Execute INCRBY key delta.", py::arg("key"), py::arg("delta") = 1,
          py::arg("deadline") = py::none())
      .def(
          "incr",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             std::int64_t delta,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::CounterKey k(RedisBytes(key, "Redis key"));
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Increment(k, delta, until); }));
          },
          "Alias for increment().", py::arg("key"), py::arg("delta") = 1,
          py::arg("deadline") = py::none())
      .def(
          "publish",
          [](const std::shared_ptr<redis::Client>& self,
             const PyAnyObject& channel, const PyAnyObject& payload,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::Channel ch = ValueOrThrow(
                redis::Channel::Create(RedisBytes(channel, "Redis channel")));
            std::string body = RedisBytes(payload, "Redis payload");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->Publish(ch, std::move(body), until);
            }));
          },
          "Execute PUBLISH channel payload.", py::arg("channel"),
          py::arg("payload"), py::arg("deadline") = py::none())
      .def(
          "ping",
          [](const std::shared_ptr<redis::Client>& self,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self->Ping(until); }));
          },
          "Execute PING.", py::arg("deadline") = py::none())
      .def(
          "hget",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const PyAnyObject& field,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::HashKey<std::string, std::string> k(
                RedisBytes(key, "Redis key"));
            std::string f = RedisBytes(field, "Redis field");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPythonAs<py::typing::Optional<py::bytes>>(
                WithoutGil([&] {
                  return self->Execute(redis::HGet(k, f), until);
                }),
                [](const std::optional<std::string>& value) {
                  return OptionalBytesToPython(value);
                });
          },
          "Execute HGET key field, returning bytes or None.", py::arg("key"),
          py::arg("field"), py::arg("deadline") = py::none())
      .def(
          "hset",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const PyAnyObject& field, const PyAnyObject& value,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::HashKey<std::string, std::string> k(
                RedisBytes(key, "Redis key"));
            std::string f = RedisBytes(field, "Redis field");
            std::string v = RedisBytes(value, "Redis value");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil(
                [&] { return self->Execute(redis::HSet(k, f, v), until); }));
          },
          "Execute HSET key field value.", py::arg("key"), py::arg("field"),
          py::arg("value"), py::arg("deadline") = py::none())
      .def(
          "sadd",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const PyAnyObject& member,
             const py::typing::Optional<NativeTime>& deadline) {
            std::string k = RedisBytes(key, "Redis key");
            const absl::Time until = RedisDeadline(deadline);
            if (IsBytesLikeOrStr(member)) {
              std::string m = RedisBytes(member, "Redis set member");
              return FutureToPython(WithoutGil([&] {
                return self->Execute(
                    redis::SAdd(redis::SetKey<std::string>(std::move(k)), m),
                    until);
              }));
            }
            std::vector<std::string> members =
                RedisParts(member, "Redis set member");
            if (members.empty()) {
              ThrowStatus(absl::InvalidArgumentError(
                  "SADD requires at least one member"));
            }
            std::vector<std::string> parts;
            parts.reserve(members.size() + 2);
            parts.emplace_back("SADD");
            parts.push_back(std::move(k));
            for (std::string& m : members) {
              parts.push_back(std::move(m));
            }
            return FutureToPython(WithoutGil([&] {
              return a11::Then(
                  self->Command(std::move(parts), until),
                  [](const absl::StatusOr<redis::Reply>& r)
                      -> absl::StatusOr<std::int64_t> {
                    if (!r.ok()) return r.status();
                    return r->AsInteger();
                  });
            }));
          },
          "Execute SADD key member(s).", py::arg("key"), py::arg("member"),
          py::arg("deadline") = py::none())
      .def(
          "smembers",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::SetKey<std::string> k(RedisBytes(key, "Redis key"));
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPythonAs<py::typing::List<py::bytes>>(
                WithoutGil([&] { return self->Members(k, until); }),
                [](const std::vector<std::string>& members) -> py::object {
                  return BytesVectorToPython(members);
                });
          },
          "Execute SMEMBERS key, returning a list of bytes.", py::arg("key"),
          py::arg("deadline") = py::none())
      .def(
          "zadd",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             double score, const PyAnyObject& member,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::SortedSetKey<std::string> k(RedisBytes(key, "Redis key"));
            std::string m = RedisBytes(member, "Redis sorted-set member");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->Execute(redis::ZAdd(k, score, m), until);
            }));
          },
          "Execute ZADD key score member.", py::arg("key"), py::arg("score"),
          py::arg("member"), py::arg("deadline") = py::none())
      .def(
          "zrange",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             std::int64_t start, std::int64_t stop,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::SortedSetKey<std::string> k(RedisBytes(key, "Redis key"));
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPythonAs<py::typing::List<py::bytes>>(
                WithoutGil([&] {
                  return self->Execute(redis::ZRange(k, start, stop), until);
                }),
                [](const std::vector<std::string>& members) -> py::object {
                  return BytesVectorToPython(members);
                });
          },
          "Execute ZRANGE key start stop, returning a list of bytes.",
          py::arg("key"), py::arg("start"), py::arg("stop"),
          py::arg("deadline") = py::none())
      .def(
          "xadd",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const PyAnyObject& fields, std::string entry_id,
             std::optional<std::int64_t> max_len,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::StreamKey k(RedisBytes(key, "Redis stream key"));
            auto pairs = RedisFieldPairs(fields, "Redis stream field");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self->Execute(
                  redis::XAdd(k, pairs, std::move(entry_id), max_len), until);
            }));
          },
          "Execute XADD key [MAXLEN ~ n] id field value ...", py::arg("key"),
          py::arg("fields"), py::arg("entry_id") = "*",
          py::arg("max_len") = std::nullopt, py::arg("deadline") = py::none())
      .def(
          "lpush",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const PyAnyObject& value,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::ListKey<std::string> k(RedisBytes(key, "Redis key"));
            std::string v = RedisBytes(value, "Redis list value");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil(
                [&] { return self->Execute(redis::LPush(k, v), until); }));
          },
          "Execute LPUSH key value.", py::arg("key"), py::arg("value"),
          py::arg("deadline") = py::none())
      .def(
          "rpush",
          [](const std::shared_ptr<redis::Client>& self, const PyAnyObject& key,
             const PyAnyObject& value,
             const py::typing::Optional<NativeTime>& deadline) {
            redis::ListKey<std::string> k(RedisBytes(key, "Redis key"));
            std::string v = RedisBytes(value, "Redis list value");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil(
                [&] { return self->Execute(redis::RPush(k, v), until); }));
          },
          "Execute RPUSH key value.", py::arg("key"), py::arg("value"),
          py::arg("deadline") = py::none())
      .def(
          "close", [](redis::Client& self) { ThrowIfNotOk(self.Close()); },
          "Begin an idempotent asynchronous disconnect.");

  // ---- Distributed Primitives ----

  py::class_<redis::LeaseToken>(
      module, "RedisLeaseToken",
      "Fenced ownership token returned by DistributedLease.try_acquire().")
      .def_readonly("owner_id", &redis::LeaseToken::owner_id,
                    "Identifier of the lease holder.")
      .def_readonly("fencing_token", &redis::LeaseToken::fencing_token,
                    "Monotonic fencing token incremented on each acquisition.")
      .def("__repr__", [](const redis::LeaseToken& self) {
        return absl::StrCat("RedisLeaseToken(owner_id=", self.owner_id,
                            ", fencing_token=", self.fencing_token, ")");
      });

  py::class_<redis::DistributedLease>(
      module, "RedisDistributedLease",
      "Atomic owner-checked distributed lease with monotonic fencing tokens.")
      .def(py::init([](std::shared_ptr<redis::Client> client,
                       const PyAnyObject& lock_key,
                       const PyAnyObject& fence_key) {
             if (client == nullptr) {
               ThrowStatus(
                   absl::InvalidArgumentError("client must not be None"));
             }
             return redis::DistributedLease(
                 std::move(client),
                 redis::Key(RedisBytes(lock_key, "lock_key")),
                 redis::Key(RedisBytes(fence_key, "fence_key")));
           }),
           "Create a fenced distributed lease over lock_key and fence_key.",
           py::arg("client"), py::arg("lock_key"), py::arg("fence_key"))
      .def(
          "try_acquire",
          [](redis::DistributedLease& self, std::string owner_id,
             const PyAnyObject& ttl,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Duration dur = RedisRequiredDuration(ttl);
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.TryAcquire(std::move(owner_id), dur, until);
            }));
          },
          "Attempt atomic acquire; resolves to RedisLeaseToken or None.",
          py::arg("owner_id"), py::arg("ttl"), py::arg("deadline") = py::none())
      .def(
          "renew",
          [](redis::DistributedLease& self, const redis::LeaseToken& token,
             const PyAnyObject& ttl,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Duration dur = RedisRequiredDuration(ttl);
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self.Renew(token, dur, until); }));
          },
          "Owner-checked renewal; resolves to False if ownership was lost.",
          py::arg("token"), py::arg("ttl"), py::arg("deadline") = py::none())
      .def(
          "release",
          [](redis::DistributedLease& self, const redis::LeaseToken& token,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(
                WithoutGil([&] { return self.Release(token, until); }));
          },
          "Owner-checked release; resolves to False if ownership was lost.",
          py::arg("token"), py::arg("deadline") = py::none());

  py::class_<redis::DistributedSemaphore>(
      module, "RedisDistributedSemaphore",
      "Bounded owner-checked distributed semaphore backed by a Redis sorted "
      "set.")
      .def(py::init([](std::shared_ptr<redis::Client> client,
                       const PyAnyObject& key, std::int64_t capacity) {
             if (client == nullptr) {
               ThrowStatus(
                   absl::InvalidArgumentError("client must not be None"));
             }
             return redis::DistributedSemaphore(
                 std::move(client), redis::Key(RedisBytes(key, "Redis key")),
                 capacity);
           }),
           "Create a bounded distributed semaphore.", py::arg("client"),
           py::arg("key"), py::arg("capacity"))
      .def(
          "try_acquire",
          [](redis::DistributedSemaphore& self, std::string permit_id,
             const PyAnyObject& ttl,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Duration dur = RedisRequiredDuration(ttl);
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.TryAcquire(std::move(permit_id), dur, until);
            }));
          },
          "Attempt atomic permit acquisition.", py::arg("permit_id"),
          py::arg("ttl"), py::arg("deadline") = py::none())
      .def(
          "renew",
          [](redis::DistributedSemaphore& self, std::string permit_id,
             const PyAnyObject& ttl,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Duration dur = RedisRequiredDuration(ttl);
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.Renew(std::move(permit_id), dur, until);
            }));
          },
          "Renew an active permit.", py::arg("permit_id"), py::arg("ttl"),
          py::arg("deadline") = py::none())
      .def(
          "release",
          [](redis::DistributedSemaphore& self, std::string permit_id,
             const py::typing::Optional<NativeTime>& deadline) {
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.Release(std::move(permit_id), until);
            }));
          },
          "Release a held permit.", py::arg("permit_id"),
          py::arg("deadline") = py::none());

  py::class_<redis::RateLimitDecision>(
      module, "RedisRateLimitDecision",
      "Outcome of a GCRA distributed rate-limit check.")
      .def_readonly("allowed", &redis::RateLimitDecision::allowed,
                    "Whether the request is permitted.")
      .def_readonly("remaining", &redis::RateLimitDecision::remaining,
                    "Estimated remaining burst capacity.")
      .def_property_readonly(
          "retry_after",
          [](const redis::RateLimitDecision& self) -> NativeDuration {
            return NativeDuration(self.retry_after);
          },
          "Recommended delay before retrying when not allowed.")
      .def("__repr__", [](const redis::RateLimitDecision& self) {
        return absl::StrCat(
            "RedisRateLimitDecision(allowed=",
            self.allowed ? "True" : "False", ", remaining=", self.remaining,
            ")");
      });

  py::class_<redis::GcraRateLimiter>(
      module, "RedisGcraRateLimiter",
      "Atomic GCRA rate limiter using Redis server TIME.")
      .def(py::init([](std::shared_ptr<redis::Client> client) {
             if (client == nullptr) {
               ThrowStatus(
                   absl::InvalidArgumentError("client must not be None"));
             }
             return redis::GcraRateLimiter(std::move(client));
           }),
           "Create a GCRA rate limiter over a shared RedisClient.",
           py::arg("client"))
      .def(
          "check",
          [](redis::GcraRateLimiter& self, const PyAnyObject& key,
             double rate_per_sec, std::int64_t burst, std::int64_t cost,
             const py::typing::Optional<NativeTime>& deadline) {
            const redis::Key k(RedisBytes(key, "Redis key"));
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.Check(k, rate_per_sec, burst, cost, until);
            }));
          },
          "Check and consume `cost` tokens against the GCRA bucket.",
          py::arg("key"), py::arg("rate_per_sec"), py::arg("burst"),
          py::arg("cost") = 1, py::arg("deadline") = py::none());

  py::enum_<redis::IdempotencyStatus>(
      module, "RedisIdempotencyStatus",
      "State returned by IdempotencyStore.try_claim().")
      .value("CLAIMED", redis::IdempotencyStatus::kClaimed)
      .value("IN_PROGRESS", redis::IdempotencyStatus::kInProgress)
      .value("COMPLETED", redis::IdempotencyStatus::kCompleted)
      .value("CONFLICT", redis::IdempotencyStatus::kConflict);

  py::class_<redis::IdempotencyOutcome>(
      module, "RedisIdempotencyOutcome",
      "Outcome of IdempotencyStore.try_claim().")
      .def_readonly("status", &redis::IdempotencyOutcome::status,
                    "Claim state (CLAIMED, IN_PROGRESS, COMPLETED, CONFLICT).")
      .def_property_readonly(
          "result_payload",
          [](const redis::IdempotencyOutcome& self) {
            return py::bytes(self.result_payload.data(),
                             self.result_payload.size());
          },
          "Cached result payload bytes when status == COMPLETED.")
      .def("__repr__", [](const redis::IdempotencyOutcome& self) {
        return absl::StrCat("RedisIdempotencyOutcome(status=",
                            static_cast<int>(self.status),
                            ", payload_bytes=", self.result_payload.size(),
                            ")");
      });

  py::class_<redis::IdempotencyStore>(
      module, "RedisIdempotencyStore",
      "Atomic claim/complete/conflict-detection idempotency store with TTL "
      "retention.")
      .def(py::init([](std::shared_ptr<redis::Client> client,
                       const PyAnyObject& ns) {
             if (client == nullptr) {
               ThrowStatus(
                   absl::InvalidArgumentError("client must not be None"));
             }
             if (py::isinstance<redis::Namespace>(ns)) {
               return redis::IdempotencyStore(
                   std::move(client), ns.cast<redis::Namespace>());
             }
             return redis::IdempotencyStore(
                 std::move(client),
                 ValueOrThrow(redis::Namespace::Create(
                     RedisBytes(ns, "Redis namespace"))));
           }),
           "Create an idempotency store under a validated namespace.",
           py::arg("client"), py::arg("namespace"))
      .def(
          "try_claim",
          [](redis::IdempotencyStore& self, std::string_view operation_id,
             const PyAnyObject& fingerprint,
             const PyAnyObject& in_progress_ttl,
             const py::typing::Optional<NativeTime>& deadline) {
            std::string fp = RedisBytes(fingerprint, "fingerprint");
            const absl::Duration ttl = RedisRequiredDuration(in_progress_ttl);
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.TryClaim(operation_id, std::move(fp), ttl, until);
            }));
          },
          "Atomically claim an operation ID or inspect its current state.",
          py::arg("operation_id"), py::arg("fingerprint"),
          py::arg("in_progress_ttl"), py::arg("deadline") = py::none())
      .def(
          "complete",
          [](redis::IdempotencyStore& self, std::string_view operation_id,
             const PyAnyObject& fingerprint, const PyAnyObject& result_payload,
             const PyAnyObject& retention_ttl,
             const py::typing::Optional<NativeTime>& deadline) {
            std::string fp = RedisBytes(fingerprint, "fingerprint");
            std::string payload = RedisBytes(result_payload, "result_payload");
            const absl::Duration ttl = RedisRequiredDuration(retention_ttl);
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.Complete(operation_id, std::move(fp),
                                   std::move(payload), ttl, until);
            }));
          },
          "Record a completed operation result for the retention window.",
          py::arg("operation_id"), py::arg("fingerprint"),
          py::arg("result_payload"), py::arg("retention_ttl"),
          py::arg("deadline") = py::none())
      .def(
          "release_claim",
          [](redis::IdempotencyStore& self, std::string_view operation_id,
             const PyAnyObject& fingerprint,
             const py::typing::Optional<NativeTime>& deadline) {
            std::string fp = RedisBytes(fingerprint, "fingerprint");
            const absl::Time until = RedisDeadline(deadline);
            return FutureToPython(WithoutGil([&] {
              return self.ReleaseClaim(operation_id, std::move(fp), until);
            }));
          },
          "Release an in-progress claim on transient failure.",
          py::arg("operation_id"), py::arg("fingerprint"),
          py::arg("deadline") = py::none());

  module.def(
      "default_redis_client",
      [] { return ValueOrThrow(redis::DefaultClient()); },
      "Return the process-global client configured from A11_REDIS_*.");
  module.def(
      "set_default_redis_client",
      [](std::shared_ptr<redis::Client> client) {
        ThrowIfNotOk(redis::SetDefaultClient(std::move(client)));
      },
      "Replace the process-global Redis client.", py::arg("client"));
  module.def("reset_default_redis_client", &redis::ResetDefaultClient,
             "Clear the global Redis client so its environment is reread.");
}

}  // namespace a11::python
