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

#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Python.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/typing.h>
#include <pybind11_abseil/no_throw_status.h>
#include <pybind11_abseil/status_casters.h>

#include "a11/concurrency/future.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "a11/net/wire_stream.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/chunk_store_reader.h"
#include "a11/stores/chunk_store_writer.h"
#include "a11/stores/local_chunk_store.h"
#include "python/bindings.h"
#include "python/casters.h"
#include "python/interop.h"
#include "python/local_chunk_object.h"

namespace a11::python {
namespace {

class PythonFactory {
 public:
  explicit PythonFactory(const py::object& function)
      : function_(function.inc_ref().ptr()) {}

  PythonFactory(const PythonFactory&) = delete;
  PythonFactory& operator=(const PythonFactory&) = delete;

  ~PythonFactory() {
    // Queued rather than released here: a destructor may run on a pool worker,
    // and taking the GIL there races interpreter finalization. See
    // DeferredPythonRefs.
    DeferredPythonRefs::Retire(std::exchange(function_, nullptr));
    for (PyObject*& value : values_) {
      DeferredPythonRefs::Retire(std::exchange(value, nullptr));
    }
  }

  absl::StatusOr<std::shared_ptr<stores::ChunkStore>> Call(
      const std::string& node_id) {
    py::gil_scoped_acquire acquire;
    try {
      auto function = py::reinterpret_borrow<py::function>(function_);
      py::object value = function(node_id);
      auto store = value.cast<std::shared_ptr<stores::ChunkStore>>();
      // A shared_ptr keeps the C++ trampoline alive, but pybind11 override
      // lookup also needs the corresponding Python instance.
      values_.push_back(value.inc_ref().ptr());
      return store;
    } catch (py::error_already_set& error) {
      return StatusFromPythonException(error);
    } catch (const std::exception& error) {
      return absl::InvalidArgumentError(error.what());
    } catch (...) {
      return absl::UnknownError(
          "Python ChunkStore factory raised an exception");
    }
  }

 private:
  PyObject* function_ = nullptr;
  std::vector<PyObject*> values_;
};

class PythonStorageResolver {
 public:
  explicit PythonStorageResolver(const py::object& function)
      : function_(function.inc_ref().ptr()) {}

  ~PythonStorageResolver() {
    DeferredPythonRefs::Retire(std::exchange(function_, nullptr));
  }

  absl::StatusOr<std::shared_ptr<nodes::NodeMap>> Call(
      data::StorageIdentity identity) {
    py::gil_scoped_acquire acquire;
    try {
      auto value =
          py::reinterpret_borrow<py::function>(function_)(std::move(identity));
      if (value.is_none()) {
        return absl::NotFoundError("Storage is unavailable on this host");
      }
      return value.cast<std::shared_ptr<nodes::NodeMap>>();
    } catch (py::error_already_set& error) {
      return StatusFromPythonException(error);
    } catch (const std::exception& error) {
      return absl::InvalidArgumentError(error.what());
    }
  }

 private:
  PyObject* function_;
};

NativeStatus StatusObject(const absl::Status& status) {
  return NativeStatus(status);
}

// A node map's readers take its mutex, which a fiber creating a node may be
// holding, so these wait without the GIL like everything else here. See
// [WithoutGil].
const auto Contains = [](const nodes::NodeMap& self, std::string_view node_id) {
  return WithoutGil([&] { return self.Contains(node_id); });
};

const auto Ids = [](const nodes::NodeMap& self) {
  return WithoutGil([&] { return self.Ids(); });
};

const auto Size = [](const nodes::NodeMap& self) {
  return WithoutGil([&] { return self.Size(); });
};

}  // namespace

void BindNodes(py::module_& module) {
  module.def("_make_local_object_chunk", &MakePythonObjectChunk,
             "Attach a pinned serializer and a Python value to a local chunk.",
             py::arg("value"), py::arg("serializer"), py::arg("tag"),
             py::arg("mimetype"));
  module.def(
      "_peek_local_object_chunk",
      [](const data::Chunk& chunk) -> py::object {
        const auto* object = PythonObjectIn(chunk);
        if (object == nullptr) {
          return py::none();
        }
        return py::make_tuple(object->value(), std::string(object->tag()),
                              std::string(object->mimetype()),
                              object->serializer());
      },
      "Inspect a Python object attached to a local chunk.", py::arg("chunk"));
  py::classh<data::SerializationRegistry>(module, "SerializationRegistry")
      .def(py::init<bool>(),
           "Creates a serialization registry, optionally pre-populated with "
           "the built-in serializers and deserializers.",
           py::arg("register_defaults") = false)
      .def(
          "register_defaults",
          [](data::SerializationRegistry& self) {
            const absl::Status status = self.RegisterDefaults();
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Registers the built-in serializers and deserializers on this "
          "registry.")
      .def_property_readonly("serializer_count",
                             &data::SerializationRegistry::serializer_count,
                             "Number of registered serializers.")
      .def_property_readonly("deserializer_count",
                             &data::SerializationRegistry::deserializer_count,
                             "Number of registered deserializers.");

  py::classh<nodes::NodeMap>(module, "NodeMap", py::dynamic_attr())
      .def(py::init([](const py::object& factory,
                       std::optional<data::StorageIdentity> storage_identity) {
             if (factory.is_none()) {
               return ValueOrThrow(nodes::NodeMap::CreateShared(
                   {}, std::move(storage_identity)));
             }
             if (PyCallable_Check(factory.ptr()) == 0) {
               ThrowStatus(
                   absl::InvalidArgumentError("factory must be callable"));
             }
             auto owner = std::make_shared<PythonFactory>(factory);
             return ValueOrThrow(nodes::NodeMap::CreateShared(
                 [owner](const std::string& node_id) {
                   return owner->Call(node_id);
                 },
                 std::move(storage_identity)));
           }),
           "Creates a node map, optionally backed by a chunk-store factory "
           "callable invoked to construct the backing store for each new node.",
           py::arg("chunk_store_factory") = py::none(),
           py::arg("storage") = std::nullopt)
      .def(
          "get",
          [](nodes::NodeMap& self, std::string node_id) {
            return ValueOrThrow(
                WithoutGil([&] { return self.Get(std::move(node_id)); }));
          },
          "Returns the node for the given id, creating it if it does not "
          "already exist.",
          py::arg("node_id"))
      .def(
          "set_storage_resolver",
          [](nodes::NodeMap& self, py::object resolver,
             std::vector<std::string> accessible_ids) {
            if (!PyCallable_Check(resolver.ptr())) {
              ThrowStatus(absl::InvalidArgumentError(
                  "Storage resolver must be callable"));
            }
            auto owner = std::make_shared<PythonStorageResolver>(resolver);
            ThrowIfNotOk(WithoutGil([&] {
              return self.SetStorageResolver(
                  [owner](data::StorageIdentity identity) {
                    return owner->Call(std::move(identity));
                  },
                  std::move(accessible_ids));
            }));
          },
          "Configure host connection policy and directly accessible storage "
          "identities.",
          py::arg("resolver"),
          py::arg("accessible_ids") = std::vector<std::string>{})
      .def_property_readonly(
          "storage", &nodes::NodeMap::Storage,
          "Identity of this map's backend, or None for local storage.")
      .def("storage_ids", &nodes::NodeMap::StorageIds,
           "Return the host's directly accessible storage identities.")
      .def("set_allow_lazy_read_resolution",
           &nodes::NodeMap::SetAllowLazyReadResolution,
           "Permit references to open uncached nodes through this map's "
           "factory.",
           py::arg("allowed"))
      .def(
          "register_storage",
          [](nodes::NodeMap& self, std::string identity,
             std::shared_ptr<nodes::NodeMap> storage) {
            ThrowIfNotOk(WithoutGil([&] {
              return self.RegisterStorage(std::move(identity),
                                          std::move(storage));
            }));
          },
          "Configure a host-accessible storage namespace and its backend.",
          py::arg("storage_id"), py::arg("storage"))
      .def(
          "resolve",
          [](nodes::NodeMap& self, const data::NodeRef& reference) {
            return ValueOrThrow(
                WithoutGil([&] { return self.Resolve(reference); }));
          },
          "Resolve a whole-node reference in this scope.", py::arg("reference"))
      .def(
          "resolve_for_read",
          [](nodes::NodeMap& self, const data::NodeRef& reference) {
            return ValueOrThrow(
                WithoutGil([&] { return self.ResolveForRead(reference); }));
          },
          "Resolve an existing target, honoring the host's lazy-read policy.",
          py::arg("reference"))
      .def(
          "import_reference",
          [](nodes::NodeMap& self, const data::NodeRef& reference,
             const std::shared_ptr<nodes::NodeMap>& source) {
            return ValueOrThrow(WithoutGil(
                [&] { return self.ImportReference(reference, source); }));
          },
          "Share a referenced node from another scope, preserving its "
          "identity.",
          py::arg("reference"), py::arg("source"))
      .def(
          "get_if_exists",
          [](const nodes::NodeMap& self, std::string_view node_id) {
            return ValueOrThrow(
                WithoutGil([&] { return self.GetIfExists(node_id); }));
          },
          "Returns the node for the given id, or None if it does not exist.",
          py::arg("node_id"))
      .def(
          "discard",
          [](nodes::NodeMap& self, std::string_view node_id,
             const std::shared_ptr<nodes::AsyncNode>& expected) {
            return ValueOrThrow(
                WithoutGil([&] { return self.Discard(node_id, expected); }));
          },
          "Removes the node for the given id, optionally only if it matches "
          "the expected node.",
          py::arg("node_id"), py::arg("expected") = nullptr)
      .def("contains", Contains,
           "Returns whether a node with the given id exists.",
           py::arg("node_id"))
      .def("__contains__", Contains,
           "Returns whether a node with the given id exists.",
           py::arg("node_id"))
      .def("ids", Ids,
           "The id of every node the map holds, sorted.\n\nA snapshot: nodes "
           "are created on demand, so this is what was there when it was asked "
           "for.")
      .def("size", Size, "Number of nodes in the map.")
      .def("__len__", Size, "Number of nodes in the map.");

  py::classh<nodes::AsyncNode>(module, "AsyncNode", py::dynamic_attr())
      .def(py::init([](std::shared_ptr<stores::ChunkStore> store,
                       std::shared_ptr<data::SerializationRegistry> registry,
                       stores::ChunkStoreReaderOptions reader_options,
                       stores::ChunkStoreWriterOptions writer_options) {
             return ValueOrThrow(nodes::AsyncNode::CreateShared(
                 std::move(store), std::move(registry), reader_options,
                 writer_options));
           }),
           "Creates an asynchronous node over a chunk store. An AsyncNode is "
           "the core streaming primitive in A11: it wraps a chunk store with a "
           "reader and a writer so an agent can push chunks in and pull "
           "fragments out concurrently, without blocking. The optional "
           "serialization registry lets typed values be encoded to and decoded "
           "from chunks; reader and writer options tune buffering and flow "
           "control.",
           py::arg("chunk_store"), py::arg("serialization_registry") = nullptr,
           py::arg("reader_options") = stores::ChunkStoreReaderOptions{},
           py::arg("writer_options") = stores::ChunkStoreWriterOptions{},
           py::keep_alive<1, 2>())
      .def(
          "get_id",
          [](const nodes::AsyncNode& self) {
            return ValueOrThrow(self.GetId());
          },
          "Returns the node's stable identifier. Raises if the id cannot be "
          "resolved.")
      .def_property_readonly(
          "id",
          [](const nodes::AsyncNode& self) {
            return ValueOrThrow(self.GetId());
          },
          "The node's stable identifier (see get_id).")
      .def(
          "ref",
          [](const nodes::AsyncNode& self, std::uint32_t offset,
             std::optional<std::uint64_t> length, py::object for_node,
             std::string storage) {
            std::shared_ptr<nodes::NodeMap> destination;
            if (!for_node.is_none()) {
              if (py::isinstance<nodes::NodeMap>(for_node)) {
                destination = for_node.cast<std::shared_ptr<nodes::NodeMap>>();
              } else if (py::isinstance<nodes::AsyncNode>(for_node)) {
                destination =
                    for_node.cast<std::shared_ptr<nodes::AsyncNode>>()->Owner();
                if (destination == nullptr) {
                  ThrowStatus(absl::FailedPreconditionError(
                      "Destination node has no owning node map"));
                }
              } else {
                ThrowStatus(absl::InvalidArgumentError(
                    "for_node must be an AsyncNode or NodeMap"));
              }
            }
            nodes::ReferenceStoragePolicy policy =
                nodes::ReferenceStoragePolicy::kAuto;
            if (storage == "include") {
              policy = nodes::ReferenceStoragePolicy::kInclude;
            } else if (storage == "omit") {
              policy = nodes::ReferenceStoragePolicy::kOmit;
            } else if (storage != "auto") {
              ThrowStatus(absl::InvalidArgumentError(
                  "storage must be auto, include, or omit"));
            }
            return ValueOrThrow(self.Ref(offset, length, destination, policy));
          },
          "Form a typed fragment reference using a destination hint.",
          py::arg("offset") = 0, py::arg("length") = std::nullopt,
          py::arg("for_node") = py::none(), py::arg("storage") = "auto")
      .def("get_chunk_store", &nodes::AsyncNode::GetChunkStore,
           "Returns the underlying chunk store backing this node. The chunk "
           "store is the ordered storage boundary that the node's reader and "
           "writer stream through; reach for it when you need lower-level "
           "access than the async put/next API provides.")
      .def_property_readonly("chunk_store", &nodes::AsyncNode::GetChunkStore,
                             "The underlying chunk store backing this node "
                             "(see get_chunk_store).")
      .def_property(
          "serialization_registry",
          [](const nodes::AsyncNode& self) {
            return WithoutGil([&] { return self.serialization_registry(); });
          },
          [](nodes::AsyncNode& self,
             std::shared_ptr<data::SerializationRegistry> registry) {
            const absl::Status status = WithoutGil([&] {
              return self.SetSerializationRegistry(std::move(registry));
            });
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "The serialization registry used to encode and decode "
          "typed values carried by this node. Set it to change "
          "how put()/next-object conversions map values to chunks.")
      .def(
          "reader",
          [](nodes::AsyncNode& self) {
            return ValueOrThrow(WithoutGil([&] { return self.reader(); }));
          },
          "Returns the node's chunk-store reader, the read end of the "
          "stream. Read from it to pull chunks as they become available; it is "
          "kept alive for as long as you hold the returned reader.",
          py::keep_alive<0, 1>())
      .def(
          "writer",
          [](nodes::AsyncNode& self) {
            return ValueOrThrow(WithoutGil([&] { return self.writer(); }));
          },
          "Returns the node's chunk-store writer, the producing end of the "
          "stream. Write to it to append chunks that readers can read "
          "concurrently; it is kept alive for as long as you hold the returned "
          "writer.",
          py::keep_alive<0, 1>())
      .def_property(
          "reader_options",
          [](const nodes::AsyncNode& self) {
            return WithoutGil([&] { return self.GetReaderOptions(); });
          },
          [](nodes::AsyncNode& self, stores::ChunkStoreReaderOptions options) {
            const absl::Status status =
                WithoutGil([&] { return self.SetReaderOptions(options); });
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Options controlling how this node reads from its chunk store, such "
          "as buffering and flow control.")
      .def(
          "reset_reader",
          [](nodes::AsyncNode& self,
             std::optional<stores::ChunkStoreReaderOptions> options) {
            const absl::Status status =
                WithoutGil([&] { return self.ResetReader(options); });
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Rewinds the node's reader back to the start of the stream, "
          "optionally applying new reader options.",
          py::arg("options") = std::nullopt)
      .def_property(
          "writer_options",
          [](const nodes::AsyncNode& self) {
            return WithoutGil([&] { return self.GetWriterOptions(); });
          },
          [](nodes::AsyncNode& self, stores::ChunkStoreWriterOptions options) {
            const absl::Status status =
                WithoutGil([&] { return self.SetWriterOptions(options); });
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Options controlling how this node writes to its chunk store, such "
          "as buffering and flow control.")
      .def(
          "get_reader_status",
          [](const nodes::AsyncNode& self) -> NativeStatus {
            return StatusObject(
                WithoutGil([&] { return self.GetReaderStatus(); }));
          },
          "Returns the current status of the node's reader. Check it to tell "
          "whether the read end of the stream is healthy, has completed, "
          "or has failed while streaming.")
      .def(
          "get_writer_status",
          [](const nodes::AsyncNode& self) -> NativeStatus {
            return StatusObject(
                WithoutGil([&] { return self.GetWriterStatus(); }));
          },
          "Returns the current status of the node's writer. Check it to tell "
          "whether the producing end of the stream is healthy, has completed, "
          "or has failed while streaming.")
      .def(
          "get_writer_abort_status",
          [](const nodes::AsyncNode& self)
              -> py::typing::Optional<NativeStatus> {
            const std::optional<absl::Status> status =
                WithoutGil([&] { return self.GetWriterAbortStatus(); });
            return status.has_value() ? StatusToPython(*status) : py::none();
          },
          "Returns the status the writer was aborted with, or None if the "
          "writer has not been aborted.")
      .def(
          "is_writable",
          [](const std::shared_ptr<nodes::AsyncNode>& self) {
            return FutureToPython(
                WithoutGil([&] { return self->IsWritable(); }));
          },
          "Returns a future that resolves once it is known whether the node "
          "can currently accept writes. Await it before producing chunks to "
          "respect backpressure rather than blocking a busy stream.")
      .def(
          "_reader_is_ordered",
          [](const nodes::AsyncNode& self) {
            return WithoutGil([&] { return self.GetReaderOptions().ordered; });
          },
          "Internal helper: whether the reader options are ordered.")
      .def(
          "_put_chunk_coro",
          [](py::handle py_self, data::Chunk chunk,
             std::optional<std::uint32_t> seq, bool final)
              -> py::typing::Optional<
                  py::typing::Union<PyAwaitable<PyFuture<std::uint32_t>>,
                                    py::tuple>> {
            py::object loop = TryGetRunningLoop();
            if (!loop) {
              return py::none();
            }
            auto self = py_self.cast<std::shared_ptr<nodes::AsyncNode>>();
            absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> writer;
            stores::ChunkStoreWrite write;
            std::optional<absl::StatusOr<a11::Unit>> admitted_result;
            WithoutGil([&] {
              writer = self->writer();
              if (!writer.ok()) {
                return;
              }
              write =
                  (*writer)->EnqueueChunk(std::move(chunk), seq, final, false);
              if (write.admitted.IsReady()) {
                admitted_result.emplace(write.admitted.Await());
                if (!admitted_result->ok()) {
                  write.confirmation.Cancel().IgnoreError();
                }
              }
            });
            if (!writer.ok()) {
              return MakeFastCoroutineError(writer.status());
            }
            if (admitted_result.has_value() && !admitted_result->ok()) {
              return MakeFastCoroutineError(admitted_result->status());
            }
            py::object confirmation =
                write.confirmation.TryGetReady() != nullptr
                    ? FutureToPython(std::move(write.confirmation))
                    : future_internal::FutureToPythonNodeFlushingPendingConverted(
                          loop, py_self, std::move(write.confirmation),
                          [](const std::uint32_t& value) -> py::object {
                            return future_internal::DefaultToPython(value);
                          });
            if (admitted_result.has_value()) {
              ScheduleWriterEnsureStarted(py_self, *writer, loop);
              return MakeFastCoroutineValue(confirmation);
            }
            py::object admission = FutureToPython(std::move(write.admitted));
            return py::make_tuple(std::move(confirmation),
                                  std::move(admission));
          },
          "Internal helper: enqueue a chunk and return a pooled C coroutine "
          "resolving to the confirmation Future, or (confirmation, admission) "
          "when backpressured.",
          py::arg("chunk"), py::arg("seq") = std::nullopt,
          py::arg("final") = false)
      .def(
          "_put_chunks_and_finalize",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             std::vector<data::Chunk> chunks)
              -> py::typing::Union<PyAwaitable<py::none>, py::tuple> {
            if (chunks.empty()) {
              return FutureToFastCoroutine(WithoutGil([&] {
                return self->Finalize(
                    nodes::FinalizeOptions{.wait = true, .close = true});
              }));
            }
            size_t pending_index = chunks.size();
            a11::Future<std::uint32_t> pending_put;
            a11::Task final_task;
            absl::Status error;
            WithoutGil([&] {
              const size_t last = chunks.size() - 1;
              for (size_t i = 0; i < last; ++i) {
                a11::Future<std::uint32_t> put =
                    self->PutChunk(std::move(chunks[i]));
                const absl::StatusOr<std::uint32_t>* ready = put.TryGetReady();
                if (ready == nullptr) {
                  pending_index = i;
                  pending_put = std::move(put);
                  return;
                }
                if (!ready->ok()) {
                  error = ready->status();
                  return;
                }
              }
              final_task = self->Finalize(
                  std::move(chunks[last]),
                  nodes::FinalizeOptions{.wait = true, .close = true});
            });
            if (!error.ok()) {
              return MakeFastCoroutineError(error);
            }
            if (pending_index < chunks.size()) {
              return py::make_tuple(
                  pending_index, FutureToPython(std::move(pending_put)));
            }
            return FutureToFastCoroutine(std::move(final_task));
          },
          "Internal helper: write a batch of chunks and finalize with wait.",
          py::arg("chunks"))
      .def(
          "_next_logical_decode_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self) -> py::tuple {
            a11::Future<std::optional<data::NodeFragment>> fut = WithoutGil([&] {
              return self->NextLogicalFragment(absl::InfiniteDuration());
            });
            const absl::StatusOr<std::optional<data::NodeFragment>>* ready =
                fut.TryGetReady();
            if (ready == nullptr) {
              py::object loop = TryGetRunningLoop();
              if (!loop) {
                return py::make_tuple(
                    3, MakeLazyAwaitable(
                           py::cpp_function([fut = std::move(fut)]() mutable {
                             return FutureToPython(std::move(fut));
                           })));
              }
              return py::make_tuple(3, FutureToPython(std::move(fut)));
            }
            if (!ready->ok()) {
              ThrowStatus(ready->status());
            }
            if (!(*ready)->has_value()) {
              return py::make_tuple(0);
            }
            const data::NodeFragment& frag = ***ready;
            if (const auto* chunk = std::get_if<data::Chunk>(&frag.data);
                chunk != nullptr && !chunk->IsNull() && chunk->ref.empty() &&
                !chunk->HasObject() && !data::IsStatusChunk(*chunk)) {
              const std::string mime = chunk->GetMimetype();
              if (!mime.empty()) {
                return py::make_tuple(
                    2, py::str(mime),
                    py::bytes(chunk->data.data(), chunk->data.size()));
              }
            }
            return py::make_tuple(1, py::cast(frag));
          },
          "Internal helper: read next logical fragment as (2, mime, bytes) "
          "when plain, (0,) at EOS, (1, fragment), or (3, future).")
      .def(
          "_next_fragment_coro",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout)
              -> PyAwaitable<std::optional<data::NodeFragment>> {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              return PyAwaitable<std::optional<data::NodeFragment>>(
                  MakeFastCoroutineError(converted.status()));
            }
            return FutureToFastCoroutine(
                WithoutGil([&] { return self->NextFragment(*converted); }));
          },
          "Internal helper: fast-coroutine next_fragment.",
          py::arg("timeout") = py::none())
      .def(
          "_next_chunk_coro",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout)
              -> PyAwaitable<std::optional<data::Chunk>> {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              return PyAwaitable<std::optional<data::Chunk>>(
                  MakeFastCoroutineError(converted.status()));
            }
            return FutureToFastCoroutine(
                WithoutGil([&] { return self->NextChunk(*converted); }));
          },
          "Internal helper: fast-coroutine next_chunk.",
          py::arg("timeout") = py::none())
      .def(
          "_next_fragments_coro",
          [](const std::shared_ptr<nodes::AsyncNode>& self, size_t limit,
             const py::typing::Optional<NativeDuration>& timeout)
              -> PyAwaitable<std::vector<std::optional<data::NodeFragment>>> {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              return PyAwaitable<
                  std::vector<std::optional<data::NodeFragment>>>(
                  MakeFastCoroutineError(converted.status()));
            }
            return FutureToFastCoroutine(WithoutGil(
                [&] { return self->NextFragments(limit, *converted); }));
          },
          "Internal helper: fast-coroutine next_fragments.", py::arg("limit"),
          py::arg("timeout") = py::none())
      .def(
          "_finalize_coro",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const std::optional<data::Chunk>& chunk,
             std::optional<std::uint32_t> seq, bool wait, bool close) {
            const nodes::FinalizeOptions options{
                .wait = wait, .close = close, .seq = seq};
            return FutureToFastCoroutine(WithoutGil([&] {
              return chunk.has_value() ? self->Finalize(*chunk, options)
                                       : self->Finalize(options);
            }));
          },
          "Internal helper: fast-coroutine finalize.",
          py::arg("chunk") = std::nullopt, py::arg("seq") = std::nullopt,
          py::arg("wait") = false, py::arg("close") = true)
      .def(
          "_close_coro",
          [](const std::shared_ptr<nodes::AsyncNode>& self) {
            return FutureToFastCoroutine(
                WithoutGil([&] { return self->Close(); }));
          },
          "Internal helper: fast-coroutine close.")
      .def(
          "_consume_logical_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout,
             bool allow_none, bool want_plain_bytes) -> py::tuple {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              ThrowStatus(converted.status());
            }
            bool ordered = false;
            a11::Future<std::optional<data::NodeFragment>> pending_fut;
            bool need_async = false;
            bool have_first = false;
            absl::Status sync_error;
            std::optional<data::NodeFragment> result_fragment;
            WithoutGil([&] {
              ordered = self->GetReaderOptions().ordered;
              if (!ordered) {
                sync_error = absl::FailedPreconditionError(
                    "consume() requires an ordered reader.");
                return;
              }
              auto read_next_value =
                  [&](std::optional<data::NodeFragment>* out) -> bool {
                while (true) {
                  a11::Future<std::optional<data::NodeFragment>> fut =
                      self->NextLogicalFragment(*converted);
                  const absl::StatusOr<std::optional<data::NodeFragment>>*
                      ready = fut.TryGetReady();
                  if (ready == nullptr) {
                    pending_fut = std::move(fut);
                    need_async = true;
                    return false;
                  }
                  if (!ready->ok()) {
                    sync_error = ready->status();
                    return false;
                  }
                  if (!(*ready)->has_value()) {
                    out->reset();
                    return true;
                  }
                  const data::NodeFragment& frag = ***ready;
                  absl::StatusOr<const data::Chunk*> chunk = frag.GetChunk();
                  if (!chunk.ok()) {
                    sync_error = chunk.status();
                    return false;
                  }
                  if (!(*chunk)->IsNull()) {
                    *out = frag;
                    return true;
                  }
                  if (!frag.continued) {
                    out->reset();
                    return true;
                  }
                }
              };
              if (!read_next_value(&result_fragment)) {
                return;
              }
              if (!result_fragment.has_value()) {
                if (!allow_none) {
                  sync_error = absl::FailedPreconditionError(
                      "AsyncNode is empty at the current reader offset.");
                }
                return;
              }
              have_first = true;
              std::optional<data::NodeFragment> second;
              if (!read_next_value(&second)) {
                return;
              }
              if (second.has_value()) {
                sync_error = absl::FailedPreconditionError(
                    "A consumed node contains more than one logical value.");
                return;
              }
              if (!self->LogicalSawFinal()) {
                sync_error = absl::FailedPreconditionError(
                    "A consumed node requires a final fragment.");
                return;
              }
            });
            if (!sync_error.ok()) {
              ThrowStatus(sync_error);
            }
            if (!need_async) {
              if (!result_fragment.has_value()) {
                return py::make_tuple(0, py::none());
              }
              if (want_plain_bytes) {
                if (const auto* chunk =
                        std::get_if<data::Chunk>(&result_fragment->data);
                    chunk != nullptr && chunk->ref.empty() &&
                    !chunk->HasObject() && !data::IsStatusChunk(*chunk)) {
                  const std::string mime = chunk->GetMimetype();
                  if (!mime.empty()) {
                    return py::make_tuple(
                        2, py::str(mime),
                        py::bytes(chunk->data.data(), chunk->data.size()));
                  }
                }
              }
              return py::make_tuple(1, py::cast(std::move(*result_fragment)));
            }
            py::object pending_obj;
            if (!TryGetRunningLoop()) {
              pending_obj = MakeLazyAwaitable(
                  py::cpp_function([fut = std::move(pending_fut)]() mutable {
                    return FutureToPython(std::move(fut));
                  }));
            } else {
              pending_obj = FutureToPython(std::move(pending_fut));
            }
            if (have_first && result_fragment.has_value()) {
              return py::make_tuple(3, py::cast(std::move(*result_fragment)),
                                    std::move(pending_obj));
            }
            return py::make_tuple(3, py::none(), std::move(pending_obj));
          },
          "Internal helper: fast-path consume for a ready logical fragment.",
          py::arg("timeout") = py::none(), py::arg("allow_none") = false,
          py::arg("want_plain_bytes") = false)
      .def(
          "_enqueue_chunk",
          [](py::handle py_self, data::Chunk chunk,
             std::optional<std::uint32_t> seq, bool final) {
            auto self = py_self.cast<std::shared_ptr<nodes::AsyncNode>>();
            absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> writer;
            stores::ChunkStoreWrite write;
            std::optional<absl::StatusOr<a11::Unit>> admitted_result;
            WithoutGil([&] {
              writer = self->writer();
              if (!writer.ok()) {
                return;
              }
              write =
                  (*writer)->EnqueueChunk(std::move(chunk), seq, final, false);
              if (write.admitted.IsReady()) {
                admitted_result.emplace(write.admitted.Await());
                if (!admitted_result->ok()) {
                  write.confirmation.Cancel().IgnoreError();
                }
              }
            });
            if (!writer.ok()) {
              ThrowStatus(writer.status());
            }
            if (admitted_result.has_value() && !admitted_result->ok()) {
              ThrowStatus(admitted_result->status());
            }
            py::object loop = GetRunningLoop();
            py::object confirmation =
                write.confirmation.TryGetReady() != nullptr
                    ? FutureToPython(std::move(write.confirmation))
                    : future_internal::FutureToPythonPendingConverted(
                          loop, std::move(write.confirmation),
                          [](const std::uint32_t& value) -> py::object {
                            return py::cast(value);
                          });
            py::object admission = py::none();
            if (admitted_result.has_value()) {
              ScheduleWriterEnsureStarted(py_self, *writer, loop);
            } else {
              admission = FutureToPython(std::move(write.admitted));
            }
            return py::make_tuple(std::move(confirmation),
                                  std::move(admission));
          },
          "Internal helper: enqueue a chunk onto this node's writer.",
          py::arg("chunk"), py::arg("seq") = std::nullopt,
          py::arg("final") = false)
      .def(
          "_flush_writer",
          [](nodes::AsyncNode& self) {
            WithoutGil([&] {
              absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> writer =
                  self.writer();
              if (writer.ok()) {
                (*writer)->Flush();
              }
            });
          },
          "Internal helper: flush this node's writer on the calling thread.")
      .def(
          "_finalize_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const std::optional<data::Chunk>& chunk,
             std::optional<std::uint32_t> seq, bool wait, bool close)
              -> py::typing::Optional<PyFuture<py::none>> {
            const nodes::FinalizeOptions options{
                .wait = wait, .close = close, .seq = seq};
            return FutureOrValueToPython(WithoutGil([&] {
              return chunk.has_value() ? self->Finalize(*chunk, options)
                                       : self->Finalize(options);
            }));
          },
          "Internal helper: finalize returning None directly when ready.",
          py::arg("chunk") = std::nullopt, py::arg("seq") = std::nullopt,
          py::arg("wait") = false, py::arg("close") = true)
      .def(
          "_close_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self)
              -> py::typing::Optional<PyFuture<py::none>> {
            return FutureOrValueToPython(
                WithoutGil([&] { return self->Close(); }));
          },
          "Internal helper: close returning None directly when ready.")
      .def(
          "_next_fragment_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout)
              -> py::typing::Union<std::optional<data::NodeFragment>,
                                   PyFuture<std::optional<data::NodeFragment>>> {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              ThrowStatus(converted.status());
            }
            return FutureOrValueToPython(
                WithoutGil([&] { return self->NextFragment(*converted); }));
          },
          "Internal helper: next_fragment returning value directly when ready.",
          py::arg("timeout") = py::none())
      .def(
          "_next_chunk_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout)
              -> py::typing::Union<std::optional<data::Chunk>,
                                   PyFuture<std::optional<data::Chunk>>> {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              ThrowStatus(converted.status());
            }
            return FutureOrValueToPython(
                WithoutGil([&] { return self->NextChunk(*converted); }));
          },
          "Internal helper: next_chunk returning value directly when ready.",
          py::arg("timeout") = py::none())
      .def(
          "_next_logical_fragment_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout)
              -> py::typing::Union<std::optional<data::NodeFragment>,
                                   PyFuture<std::optional<data::NodeFragment>>> {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              ThrowStatus(converted.status());
            }
            return FutureOrValueToPython(WithoutGil(
                [&] { return self->NextLogicalFragment(*converted); }));
          },
          "Internal helper: next_logical_fragment returning value when ready.",
          py::arg("timeout") = py::none())
      .def(
          "_next_logical_fragments_fast",
          [](const std::shared_ptr<nodes::AsyncNode>& self, size_t limit,
             const py::typing::Optional<NativeDuration>& timeout)
              -> py::typing::Union<
                  std::vector<std::optional<data::NodeFragment>>,
                  PyFuture<std::vector<std::optional<data::NodeFragment>>>> {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              ThrowStatus(converted.status());
            }
            return FutureOrValueToPython(WithoutGil(
                [&] { return self->NextLogicalFragments(limit, *converted); }));
          },
          "Internal helper: next_logical_fragments returning list when ready.",
          py::arg("limit"), py::arg("timeout") = py::none())
      .def(
          "put_chunk",
          [](const std::shared_ptr<nodes::AsyncNode>& self, data::Chunk chunk,
             std::optional<std::uint32_t> seq, bool final) {
            return FutureToPython(WithoutGil(
                [&] { return self->PutChunk(std::move(chunk), seq, final); }));
          },
          "Appends a chunk to the stream and returns a future resolving to its "
          "sequence number. This is the primary way an agent produces "
          "streaming output: call it repeatedly as data becomes available, "
          "passing final=True on the last chunk to establish the logical "
          "final sequence. Finality does not close the writer; finalize() is "
          "the one call that does both. An explicit seq can place the chunk "
          "at a specific position.",
          py::arg("chunk"), py::arg("seq") = std::nullopt,
          py::arg("final") = false)
      .def(
          "put_fragment",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             data::NodeFragment fragment) {
            return FutureToPython(WithoutGil(
                [&] { return self->PutFragment(std::move(fragment)); }));
          },
          "Appends a pre-assembled node fragment to the stream and returns a "
          "future resolving to its sequence number, for a NodeFragment "
          "already in hand (one forwarded from another node, say).",
          py::arg("fragment"))
      .def(
          "put_reference",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             data::NodeRef reference, std::optional<std::uint32_t> seq,
             bool final) {
            return FutureToPython(WithoutGil([&] {
              return self->PutReference(std::move(reference), seq, final);
            }));
          },
          "Write a typed node reference without materializing its target.",
          py::arg("reference"), py::arg("seq") = std::nullopt,
          py::arg("final") = false)
      .def(
          "finalize_reference",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             data::NodeRef reference, std::optional<std::uint32_t> seq,
             bool wait, bool close) {
            return FutureToPython(WithoutGil([&] {
              return self->Finalize(
                  std::move(reference),
                  nodes::FinalizeOptions{
                      .wait = wait, .close = close, .seq = seq});
            }));
          },
          "Finish a node with a typed reference fragment.",
          py::arg("reference"), py::arg("seq") = std::nullopt,
          py::arg("wait") = false, py::arg("close") = true)
      .def(
          "finalize",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const std::optional<data::Chunk>& chunk,
             std::optional<std::uint32_t> seq, bool wait, bool close) {
            const nodes::FinalizeOptions options{
                .wait = wait, .close = close, .seq = seq};
            return FutureToPython(WithoutGil([&] {
              return chunk.has_value() ? self->Finalize(*chunk, options)
                                       : self->Finalize(options);
            }));
          },
          "Ends the stream: appends `chunk` (or a null marker when it is "
          "omitted) as the logical final fragment and, unless close=False, "
          "closes the writer. Returns a future that resolves immediately "
          "unless wait=True, in which case it resolves once the backing store "
          "confirmed the write and closed. Not waiting is safe -- the writer's "
          "pump carries the work out after the producer has moved on -- and a "
          "failure is logged and left visible through get_writer_status(). "
          "This is the Chunk-level entry point; the Python AsyncNode wraps it "
          "as finalize(value=None, ...) and serializes for you.",
          py::arg("chunk") = std::nullopt, py::arg("seq") = std::nullopt,
          py::arg("wait") = false, py::arg("close") = true)
      .def(
          "next_fragment",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout) {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              return FutureToPython(
                  a11::FailedFuture<std::optional<data::NodeFragment>>(
                      converted.status()));
            }
            return FutureToPython(
                WithoutGil([&] { return self->NextFragment(*converted); }));
          },
          "Returns a future resolving to the next fragment in the stream, or "
          "None at end-of-stream. This is the read counterpart to "
          "put_fragment: await it in a loop to process a node's output "
          "incrementally as it arrives. The optional timeout bounds how long "
          "the future waits for the next fragment.",
          py::arg("timeout") = py::none())
      .def(
          "next_logical_fragment",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout) {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              ThrowStatus(converted.status());
            }
            return FutureToPython(WithoutGil(
                [&] { return self->NextLogicalFragment(*converted); }));
          },
          "Read a leaf fragment after expanding references.",
          py::arg("timeout") = py::none())
      .def(
          "next_logical_fragments",
          [](const std::shared_ptr<nodes::AsyncNode>& self, size_t limit,
             const py::typing::Optional<NativeDuration>& timeout) {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              ThrowStatus(converted.status());
            }
            return FutureToPython(WithoutGil(
                [&] { return self->NextLogicalFragments(limit, *converted); }));
          },
          "Read a batch of leaf fragments after expanding references.",
          py::arg("limit"), py::arg("timeout") = py::none())
      .def("logical_saw_final", &nodes::AsyncNode::LogicalSawFinal,
           "Whether the logical source has received a final fragment.")
      .def(
          "next_fragments",
          [](const std::shared_ptr<nodes::AsyncNode>& self, size_t limit,
             const py::typing::Optional<NativeDuration>& timeout) {
            using Batch = std::vector<std::optional<data::NodeFragment>>;
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              return FutureToPython(
                  a11::FailedFuture<Batch>(converted.status()));
            }
            return FutureToPython(WithoutGil(
                [&] { return self->NextFragments(limit, *converted); }));
          },
          "Returns a future resolving to a list of up to `limit` fragments, "
          "with a trailing None at end-of-stream. The batched counterpart to "
          "next_fragment, and the one to prefer when draining: every await "
          "costs an event-loop turn, so reading a hundred values one await at "
          "a time is a hundred turns. It returns whatever is already buffered "
          "and waits only when nothing is, so a live stream still yields each "
          "value as soon as it arrives.",
          py::arg("limit"), py::arg("timeout") = py::none())
      .def(
          "next_chunk",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const py::typing::Optional<NativeDuration>& timeout) {
            absl::StatusOr<absl::Duration> converted =
                DurationFromPython(timeout);
            if (!converted.ok()) {
              return FutureToPython(
                  a11::FailedFuture<std::optional<data::Chunk>>(
                      converted.status()));
            }
            return FutureToPython(
                WithoutGil([&] { return self->NextChunk(*converted); }));
          },
          "Returns a future resolving to the next chunk in the stream, or None "
          "at end-of-stream. This is the read counterpart to put_chunk: "
          "await it in a loop to read a node's raw chunks incrementally as "
          "they arrive. The optional timeout bounds how long the future waits "
          "for the next chunk.",
          py::arg("timeout") = py::none())
      .def(
          "observe_completion",
          [](const std::shared_ptr<nodes::AsyncNode>& self) {
            return FutureToPython(
                WithoutGil([&] { return self->ObserveCompletion(); }));
          },
          "Observe stream completion without consuming data or closing the "
          "node.")
      .def(
          "wait_for_buffer_to_drain",
          [](const std::shared_ptr<nodes::AsyncNode>& self) {
            return FutureToPython(
                WithoutGil([&] { return self->WaitForBufferToDrain(); }));
          },
          "Returns a future that resolves once the write buffer has drained. "
          "Await it to apply backpressure from a fast producer, letting "
          "readers catch up before you push more chunks.")
      .def(
          "close",
          [](const std::shared_ptr<nodes::AsyncNode>& self) {
            return FutureToPython(WithoutGil([&] { return self->Close(); }));
          },
          "Returns a future that resolves once all buffered chunks have been "
          "flushed and the writer is closed. This marks no chunk as final, so "
          "it is the specialised case -- a producer that cannot say which "
          "chunk was last, such as a log. Everywhere else use finalize(), "
          "which does both.")
      .def(
          "abort_with_status",
          [](const std::shared_ptr<nodes::AsyncNode>& self,
             const PyLike<NativeStatus>& status) {
            absl::Status aborted = StatusFromPython(status);
            return FutureToPython(WithoutGil(
                [&] { return self->AbortWithStatus(std::move(aborted)); }));
          },
          "Aborts the stream with the given error status and returns a future "
          "that resolves once the abort has propagated. Readers then "
          "observe the error rather than a normal end-of-stream.",
          py::arg("status"))
      .def(
          "attach_stream",
          [](nodes::AsyncNode& self, std::shared_ptr<net::WireStream> stream) {
            const absl::Status status = WithoutGil(
                [&] { return self.AttachStream(std::move(stream)); });
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Attaches a wire stream so this node's chunks are mirrored over the "
          "network transport. The stream is kept alive for the node's "
          "lifetime.",
          py::arg("stream"), py::keep_alive<1, 2>())
      .def(
          "detach_stream",
          [](nodes::AsyncNode& self,
             const std::shared_ptr<net::WireStream>& stream) {
            const absl::Status status =
                WithoutGil([&] { return self.DetachStream(stream); });
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Detaches a previously attached wire stream so the node stops "
          "mirroring its chunks over that transport.",
          py::arg("stream"))
      .def(
          "cancel_reader",
          [](nodes::AsyncNode& self) {
            WithoutGil([&] { self.CancelReader(); });
          },
          "Cancels the node's reader, unblocking any pending next-chunk or "
          "next-fragment awaits on the read side of the stream.")
      .def(
          "cancel_writer",
          [](nodes::AsyncNode& self) {
            WithoutGil([&] { self.CancelWriter(); });
          },
          "Cancels the node's writer, unblocking any pending put or drain "
          "awaits on the producing side of the stream.")
      .def(
          "cancel",
          [](nodes::AsyncNode& self) { WithoutGil([&] { self.Cancel(); }); },
          "Cancels both the reader and the writer, tearing down all pending "
          "streaming operations on the node at once.");

  module.def(
      "_create_local_async_node",
      [](std::string node_id) {
        std::shared_ptr<stores::LocalChunkStore> store = ValueOrThrow(
            stores::LocalChunkStore::CreateShared(std::move(node_id)));
        return ValueOrThrow(nodes::AsyncNode::CreateShared(std::move(store)));
      },
      "Internal helper: create a default AsyncNode backed by a "
      "LocalChunkStore.",
      py::arg("node_id"));
}

}  // namespace a11::python
