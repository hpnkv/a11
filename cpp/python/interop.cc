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

#include "python/interop.h"

#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <Python.h>
#include <absl/base/no_destructor.h>
#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/synchronization/mutex.h>
#include <absl/time/time.h>
#include <nlohmann/json.hpp>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11_abseil/absl_casters.h>
#include <pybind11_abseil/compat/status_from_py_exc.h>
#include <pybind11_abseil/status_casters.h>
#include <pythread.h>

#include "a11/status.h"
#include "python/native_types.h"

namespace a11::python {
namespace {

// (GilForDestructor was here.

// The last event loop A11 was seen running on, for an owner that could not
// capture one when it was created.
absl::Mutex& RememberedLoopMutex() {
  static absl::NoDestructor<absl::Mutex> mutex;
  return *mutex;
}

std::shared_ptr<PythonLoop>& RememberedLoop() {
  static absl::NoDestructor<std::shared_ptr<PythonLoop>> loop;
  return *loop;
}

struct CachedAsyncio {
  PyObject* absl_nullable get_running_loop = nullptr;
  PyObject* absl_nullable create_native_future = nullptr;
  PyObject* absl_nullable complete_future = nullptr;
  PyObject* absl_nullable schedule_awaitable_threadsafe = nullptr;
  PyObject* absl_nullable invoke_async = nullptr;
  PyObject* absl_nullable run_call_direct = nullptr;
  PyObject* absl_nullable run_awaitable_direct = nullptr;
  PyObject* absl_nullable asyncio_future_type = nullptr;
  PyObject* absl_nullable cancelled_error = nullptr;
  PyObject* absl_nullable status_exception = nullptr;

  PyObject* absl_nullable name_create_future = nullptr;
  PyObject* absl_nullable name_set_result = nullptr;
  PyObject* absl_nullable name_set_exception = nullptr;
  PyObject* absl_nullable name_done = nullptr;
  PyObject* absl_nullable name_call_soon_threadsafe = nullptr;
  PyObject* absl_nullable name_call_soon = nullptr;
  PyObject* absl_nullable name_create_task = nullptr;
  PyObject* absl_nullable name_is_closed = nullptr;
  PyObject* absl_nullable name_cancel = nullptr;
  PyObject* absl_nullable name_close = nullptr;

  bool atexit_registered = false;
  bool shutdown = false;

  void ClearWithGilHeld() {
    shutdown = true;
    LoopCompletionQueue::ClearRegistryWithGilHeld();
    Py_CLEAR(get_running_loop);
    Py_CLEAR(create_native_future);
    Py_CLEAR(complete_future);
    Py_CLEAR(schedule_awaitable_threadsafe);
    Py_CLEAR(invoke_async);
    Py_CLEAR(run_call_direct);
    Py_CLEAR(run_awaitable_direct);
    Py_CLEAR(asyncio_future_type);
    Py_CLEAR(cancelled_error);
    Py_CLEAR(status_exception);
    Py_CLEAR(name_create_future);
    Py_CLEAR(name_set_result);
    Py_CLEAR(name_set_exception);
    Py_CLEAR(name_done);
    Py_CLEAR(name_call_soon_threadsafe);
    Py_CLEAR(name_call_soon);
    Py_CLEAR(name_create_task);
    Py_CLEAR(name_is_closed);
    Py_CLEAR(name_cancel);
    Py_CLEAR(name_close);
    DeferredPythonRefs::Drain();
  }
};

CachedAsyncio& AsyncioCache() {
  static absl::NoDestructor<CachedAsyncio> cache;
  return *cache;
}

void EnsureAsyncioAtexit(CachedAsyncio* absl_nonnull cache) {
  if (cache->atexit_registered) {
    return;
  }
  cache->atexit_registered = true;
  try {
    py::module_::import("atexit").attr("register")(
        py::cpp_function([cache] { cache->ClearWithGilHeld(); }));
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  }
}

py::object CachedAttr(PyObject* absl_nullable* absl_nonnull slot,
                      const char* absl_nonnull module_name,
                      const char* absl_nonnull attr_name) {
  CachedAsyncio& cache = AsyncioCache();
  if (!InterpreterIsGoingAway() && !cache.shutdown) {
    if (*slot != nullptr) {
      return py::reinterpret_borrow<py::object>(*slot);
    }
    py::object loaded = py::module_::import(module_name).attr(attr_name);
    EnsureAsyncioAtexit(&cache);
    if (!cache.shutdown && *slot == nullptr) {
      *slot = loaded.inc_ref().ptr();
    }
    return loaded;
  }
  return py::module_::import(module_name).attr(attr_name);
}

PyObject* absl_nullable GetOrInternName(
    PyObject* absl_nullable* absl_nonnull slot, const char* absl_nonnull name,
    bool* absl_nonnull owned_out) {
  CachedAsyncio& cache = AsyncioCache();
  if (!InterpreterIsGoingAway() && !cache.shutdown) {
    if (*slot == nullptr) {
      EnsureAsyncioAtexit(&cache);
      if (!cache.shutdown) {
        *slot = PyUnicode_InternFromString(name);
      }
    }
    if (*slot != nullptr) {
      *owned_out = false;
      return *slot;
    }
  }
  *owned_out = true;
  return PyUnicode_FromString(name);
}

PyObject* absl_nullable CallMethodNoArgsCached(
    PyObject* absl_nonnull obj, PyObject* absl_nullable* absl_nonnull slot,
    const char* absl_nonnull name) {
  bool owned = false;
  PyObject* attr_name = GetOrInternName(slot, name, &owned);
  if (attr_name == nullptr) {
    return nullptr;
  }
  PyObject* result = PyObject_CallMethodNoArgs(obj, attr_name);
  if (owned) {
    Py_DECREF(attr_name);
  }
  return result;
}

PyObject* absl_nullable CallMethodOneArgCached(
    PyObject* absl_nonnull obj, PyObject* absl_nullable* absl_nonnull slot,
    const char* absl_nonnull name, PyObject* absl_nonnull arg) {
  bool owned = false;
  PyObject* attr_name = GetOrInternName(slot, name, &owned);
  if (attr_name == nullptr) {
    return nullptr;
  }
  PyObject* result = PyObject_CallMethodOneArg(obj, attr_name, arg);
  if (owned) {
    Py_DECREF(attr_name);
  }
  return result;
}

PyObject* absl_nullable GetAttrCached(
    PyObject* absl_nonnull obj, PyObject* absl_nullable* absl_nonnull slot,
    const char* absl_nonnull name) {
  bool owned = false;
  PyObject* attr_name = GetOrInternName(slot, name, &owned);
  if (attr_name == nullptr) {
    return nullptr;
  }
  PyObject* result = PyObject_GetAttr(obj, attr_name);
  if (owned) {
    Py_DECREF(attr_name);
  }
  return result;
}

PyObject* absl_nullable LockWeakref(PyObject* absl_nullable weakref) {
  if (weakref == nullptr) {
    return nullptr;
  }
#if PY_VERSION_HEX >= 0x030D0000
  PyObject* strong = nullptr;
  const int status = PyWeakref_GetRef(weakref, &strong);
  if (status < 0) {
    PyErr_Clear();
    return nullptr;
  }
  return strong;
#else
  PyObject* borrowed = PyWeakref_GetObject(weakref);
  if (borrowed == nullptr) {
    PyErr_Clear();
    return nullptr;
  }
  if (borrowed == Py_None) {
    return nullptr;
  }
  Py_INCREF(borrowed);
  return borrowed;
#endif
}

bool IsLoopObjectClosed(PyObject* absl_nullable loop) {
  if (loop == nullptr) {
    return true;
  }
  PyObject* res =
      CallMethodNoArgsCached(loop, &AsyncioCache().name_is_closed, "is_closed");
  if (res == nullptr) {
    PyErr_Clear();
    return true;
  }
  const int closed = PyObject_IsTrue(res);
  Py_DECREF(res);
  if (closed < 0) {
    PyErr_Clear();
    return true;
  }
  return closed != 0;
}

absl::Mutex& LoopQueueRegistryMutex() {
  static absl::NoDestructor<absl::Mutex> mutex;
  return *mutex;
}

absl::flat_hash_map<PyObject*, std::shared_ptr<LoopCompletionQueue>>&
LoopQueueRegistry() {
  static absl::NoDestructor<
      absl::flat_hash_map<PyObject*, std::shared_ptr<LoopCompletionQueue>>>
      registry;
  return *registry;
}

struct LastLoopQueueCache {
  PyObject* absl_nullable loop = nullptr;
  std::shared_ptr<LoopCompletionQueue> queue;
};

// Accessed only while holding the GIL.
LastLoopQueueCache& LastLoopQueue() {
  static absl::NoDestructor<LastLoopQueueCache> cache;
  return *cache;
}

void EraseLoopQueueFromRegistry(PyObject* absl_nonnull raw_loop) {
  LastLoopQueueCache& fast = LastLoopQueue();
  if (fast.loop == raw_loop) {
    fast.loop = nullptr;
    fast.queue.reset();
  }
  std::shared_ptr<LoopCompletionQueue> removed;
  {
    absl::MutexLock lock(LoopQueueRegistryMutex());
    auto& registry = LoopQueueRegistry();
    auto it = registry.find(raw_loop);
    if (it != registry.end()) {
      removed = std::move(it->second);
      registry.erase(it);
    }
  }
  if (removed != nullptr) {
    removed->MarkClosedWithGilHeld();
  }
}

void CloseCoroutineQuietly(PyObject* absl_nullable coro) {
  if (coro == nullptr) {
    return;
  }
  PyObject* close_res =
      CallMethodNoArgsCached(coro, &AsyncioCache().name_close, "close");
  if (close_res == nullptr) {
    PyErr_Clear();
  } else {
    Py_DECREF(close_res);
  }
}

PyObject* absl_nullable MakeCancelFlagList() {
  PyObject* list = PyList_New(1);
  if (list == nullptr) {
    return nullptr;
  }
  PyList_SET_ITEM(list, 0, Py_NewRef(Py_False));
  return list;
}

absl::StatusCode CanonicalStatusCode(int value) {
  if (value < static_cast<int>(absl::StatusCode::kOk) ||
      value > static_cast<int>(absl::StatusCode::kUnauthenticated)) {
    return absl::StatusCode::kUnknown;
  }
  return static_cast<absl::StatusCode>(value);
}

}  // namespace

struct PythonLoop::Cancellation::State {
  State(std::shared_ptr<LoopCompletionQueue> loop_queue,
        std::optional<std::thread::id> thread_id)
      : queue(std::move(loop_queue)), loop_thread_id(thread_id) {}

  ~State() {
    DeferredPythonRefs::Retire(std::exchange(cancel_flag, nullptr));
    DeferredPythonRefs::Retire(std::exchange(task, nullptr));
    DeferredPythonRefs::Retire(std::exchange(loop, nullptr));
  }

  [[nodiscard]] bool OnLoopThread() const noexcept {
    return loop_thread_id.has_value() &&
           *loop_thread_id == std::this_thread::get_id();
  }

  void ClearWithGilHeld() {
    PyObject* old_flag = nullptr;
    PyObject* old_task = nullptr;
    PyObject* old_loop = nullptr;
    {
      absl::MutexLock lock(mu);
      old_flag = std::exchange(cancel_flag, nullptr);
      old_task = std::exchange(task, nullptr);
      old_loop = std::exchange(loop, nullptr);
    }
    Py_XDECREF(old_flag);
    Py_XDECREF(old_task);
    Py_XDECREF(old_loop);
  }

  void InstallWithGilHeld(PyObject* absl_nonnull new_loop,
                          PyObject* absl_nonnull new_task,
                          PyObject* absl_nonnull new_flag) {
    PyObject* old_flag = nullptr;
    PyObject* old_task = nullptr;
    PyObject* old_loop = nullptr;
    {
      absl::MutexLock lock(mu);
      old_loop = std::exchange(loop, Py_NewRef(new_loop));
      old_task = std::exchange(task, Py_NewRef(new_task));
      old_flag = std::exchange(cancel_flag, Py_NewRef(new_flag));
    }
    Py_XDECREF(old_flag);
    Py_XDECREF(old_task);
    Py_XDECREF(old_loop);
  }

  std::atomic<bool> cancelled{false};
  absl::Mutex mu;
  PyObject* absl_nullable cancel_flag ABSL_GUARDED_BY(mu) = nullptr;
  PyObject* absl_nullable task ABSL_GUARDED_BY(mu) = nullptr;
  PyObject* absl_nullable loop ABSL_GUARDED_BY(mu) = nullptr;
  std::shared_ptr<LoopCompletionQueue> queue;
  std::optional<std::thread::id> loop_thread_id;
};

namespace {

// Starts `_run_call_direct(loop, function, args, completion, cancel_flag)` via
// `loop.create_task(...)` on the loop thread (GIL held). Returns nullptr and
// leaves a Python exception set on failure (closing any unawaited coroutine).
bool StartDirectCallOnLoopThread(
    PyObject* absl_nonnull loop, PyObject* absl_nonnull function,
    PyObject* absl_nonnull args, PyObject* absl_nonnull completion,
    const std::shared_ptr<PythonLoop::Cancellation::State>& cancel_state,
    bool direct_cancel_on_race) {
  PyObject* cancel_flag = MakeCancelFlagList();
  if (cancel_flag == nullptr) {
    return false;
  }
  py::object runner;
  try {
    runner = CachedAttr(&AsyncioCache().run_call_direct, "a11._asyncio",
                        "_run_call_direct");
  } catch (py::error_already_set& error) {
    Py_DECREF(cancel_flag);
    error.restore();
    return false;
  }
  PyObject* call_args[5] = {loop, function, args, completion, cancel_flag};
  PyObject* coro = PyObject_Vectorcall(runner.ptr(), call_args, 5, nullptr);
  if (coro == nullptr) {
    Py_DECREF(cancel_flag);
    return false;
  }
  PyObject* task = CallMethodOneArgCached(
      loop, &AsyncioCache().name_create_task, "create_task", coro);
  if (task == nullptr) {
    PyObject* exc_type = nullptr;
    PyObject* exc_val = nullptr;
    PyObject* exc_tb = nullptr;
    PyErr_Fetch(&exc_type, &exc_val, &exc_tb);
    CloseCoroutineQuietly(coro);
    Py_DECREF(coro);
    Py_DECREF(cancel_flag);
    PyErr_Restore(exc_type, exc_val, exc_tb);
    return false;
  }
  Py_DECREF(coro);

  if (cancel_state != nullptr) {
    cancel_state->InstallWithGilHeld(loop, task, cancel_flag);
    if (cancel_state->cancelled.load(std::memory_order_acquire)) {
      PyList_SetItem(cancel_flag, 0, Py_NewRef(Py_True));
      if (direct_cancel_on_race) {
        PyObject* res =
            CallMethodNoArgsCached(task, &AsyncioCache().name_cancel, "cancel");
        if (res == nullptr) {
          PyErr_Clear();
        } else {
          Py_DECREF(res);
        }
      } else {
        PyObject* cancel_method =
            GetAttrCached(task, &AsyncioCache().name_cancel, "cancel");
        if (cancel_method != nullptr) {
          PyObject* res = CallMethodOneArgCached(
              loop, &AsyncioCache().name_call_soon, "call_soon", cancel_method);
          Py_DECREF(cancel_method);
          if (res == nullptr) {
            PyErr_Clear();
          } else {
            Py_DECREF(res);
          }
        } else {
          PyErr_Clear();
        }
      }
    }
  }
  Py_DECREF(task);
  Py_DECREF(cancel_flag);
  return true;
}

bool StartDirectAwaitableOnLoopThread(
    PyObject* absl_nonnull loop, PyObject* absl_nonnull awaitable,
    PyObject* absl_nonnull completion,
    const std::shared_ptr<PythonLoop::Cancellation::State>& cancel_state,
    bool direct_cancel_on_race) {
  PyObject* cancel_flag = MakeCancelFlagList();
  if (cancel_flag == nullptr) {
    return false;
  }
  py::object runner;
  try {
    runner = CachedAttr(&AsyncioCache().run_awaitable_direct, "a11._asyncio",
                        "_run_awaitable_direct");
  } catch (py::error_already_set& error) {
    Py_DECREF(cancel_flag);
    error.restore();
    return false;
  }
  PyObject* call_args[4] = {loop, awaitable, completion, cancel_flag};
  PyObject* coro = PyObject_Vectorcall(runner.ptr(), call_args, 4, nullptr);
  if (coro == nullptr) {
    Py_DECREF(cancel_flag);
    return false;
  }
  PyObject* task = CallMethodOneArgCached(
      loop, &AsyncioCache().name_create_task, "create_task", coro);
  if (task == nullptr) {
    PyObject* exc_type = nullptr;
    PyObject* exc_val = nullptr;
    PyObject* exc_tb = nullptr;
    PyErr_Fetch(&exc_type, &exc_val, &exc_tb);
    CloseCoroutineQuietly(coro);
    Py_DECREF(coro);
    Py_DECREF(cancel_flag);
    PyErr_Restore(exc_type, exc_val, exc_tb);
    return false;
  }
  Py_DECREF(coro);

  if (cancel_state != nullptr) {
    cancel_state->InstallWithGilHeld(loop, task, cancel_flag);
    if (cancel_state->cancelled.load(std::memory_order_acquire)) {
      PyList_SetItem(cancel_flag, 0, Py_NewRef(Py_True));
      if (direct_cancel_on_race) {
        PyObject* res =
            CallMethodNoArgsCached(task, &AsyncioCache().name_cancel, "cancel");
        if (res == nullptr) {
          PyErr_Clear();
        } else {
          Py_DECREF(res);
        }
      } else {
        PyObject* cancel_method =
            GetAttrCached(task, &AsyncioCache().name_cancel, "cancel");
        if (cancel_method != nullptr) {
          PyObject* res = CallMethodOneArgCached(
              loop, &AsyncioCache().name_call_soon, "call_soon", cancel_method);
          Py_DECREF(cancel_method);
          if (res == nullptr) {
            PyErr_Clear();
          } else {
            Py_DECREF(res);
          }
        } else {
          PyErr_Clear();
        }
      }
    }
  }
  Py_DECREF(task);
  Py_DECREF(cancel_flag);
  return true;
}

void InvokeCompletionWithException(PyObject* absl_nonnull completion,
                                   PyObject* absl_nonnull exc) {
  PyObject* args[2] = {Py_None, exc};
  PyObject* res = PyObject_Vectorcall(completion, args, 2, nullptr);
  if (res == nullptr) {
    PyErr_Clear();
  } else {
    Py_DECREF(res);
  }
}

void InvokeCompletionCancelled(PyObject* absl_nonnull completion) {
  try {
    py::object cancelled_cls = CachedAttr(&AsyncioCache().cancelled_error,
                                          "asyncio", "CancelledError");
    PyObject* exc = PyObject_CallNoArgs(cancelled_cls.ptr());
    if (exc == nullptr) {
      PyErr_Clear();
      return;
    }
    InvokeCompletionWithException(completion, exc);
    Py_DECREF(exc);
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  }
}

}  // namespace

std::shared_ptr<LoopCompletionQueue> LoopCompletionQueue::ForLoop(
    py::handle loop) {
  CachedAsyncio& cache = AsyncioCache();
  if (!loop || InterpreterIsGoingAway() || cache.shutdown) {
    return nullptr;
  }
  PyObject* raw_loop = loop.ptr();
  LastLoopQueueCache& fast = LastLoopQueue();
  if (fast.loop == raw_loop && fast.queue != nullptr) {
    return fast.queue;
  }
  {
    absl::MutexLock lock(LoopQueueRegistryMutex());
    auto& registry = LoopQueueRegistry();
    auto it = registry.find(raw_loop);
    if (it != registry.end()) {
      fast.loop = raw_loop;
      fast.queue = it->second;
      return it->second;
    }
  }

  std::shared_ptr<LoopCompletionQueue> queue(new LoopCompletionQueue());
  std::weak_ptr<LoopCompletionQueue> weak_queue = queue;
  py::object drain_fn;
  py::object on_gc;
  try {
    drain_fn = py::cpp_function([weak_queue]() {
      if (std::shared_ptr<LoopCompletionQueue> self = weak_queue.lock()) {
        self->DrainOnLoopThread();
      }
    });
    const auto key = reinterpret_cast<std::uintptr_t>(raw_loop);
    on_gc = py::cpp_function([key](py::handle /*weakref*/) {
      EraseLoopQueueFromRegistry(reinterpret_cast<PyObject*>(key));
    });
  } catch (const py::error_already_set&) {
    PyErr_Clear();
    return nullptr;
  }

  PyObject* weakref = PyWeakref_NewRef(raw_loop, on_gc.ptr());
  if (weakref == nullptr) {
    PyErr_Clear();
    return nullptr;
  }
  queue->loop_weakref_ = weakref;
  queue->drain_fn_ = drain_fn.release().ptr();
  EnsureAsyncioAtexit(&cache);
  if (cache.shutdown) {
    queue->MarkClosedWithGilHeld();
    return nullptr;
  }
  {
    absl::MutexLock lock(LoopQueueRegistryMutex());
    auto [it, inserted] = LoopQueueRegistry().emplace(raw_loop, queue);
    if (!inserted) {
      queue->MarkClosedWithGilHeld();
      fast.loop = raw_loop;
      fast.queue = it->second;
      return it->second;
    }
  }
  fast.loop = raw_loop;
  fast.queue = queue;
  return queue;
}

void LoopCompletionQueue::ClearRegistryWithGilHeld() {
  LastLoopQueueCache& fast = LastLoopQueue();
  fast.loop = nullptr;
  fast.queue.reset();
  absl::flat_hash_map<PyObject*, std::shared_ptr<LoopCompletionQueue>> removed;
  {
    absl::MutexLock lock(LoopQueueRegistryMutex());
    removed.swap(LoopQueueRegistry());
  }
  for (auto& [key, queue] : removed) {
    if (queue != nullptr) {
      queue->MarkClosedWithGilHeld();
    }
  }
}

LoopCompletionQueue::~LoopCompletionQueue() {
  DeferredPythonRefs::Retire(std::exchange(loop_weakref_, nullptr));
  DeferredPythonRefs::Retire(std::exchange(drain_fn_, nullptr));
}

void LoopCompletionQueue::MarkClosedWithGilHeld() {
  std::vector<absl::AnyInvocable<void() &&>> dropped;
  {
    absl::MutexLock lock(mu_);
    closed_ = true;
    scheduled_ = false;
    dropped.swap(pending_);
  }
  Py_CLEAR(loop_weakref_);
  Py_CLEAR(drain_fn_);
  dropped.clear();
}

void LoopCompletionQueue::Enqueue(absl::AnyInvocable<void() &&> work) {
  bool should_schedule = false;
  {
    absl::MutexLock lock(mu_);
    if (!closed_) {
      pending_.push_back(std::move(work));
      if (!scheduled_) {
        scheduled_ = true;
        should_schedule = true;
      }
    }
  }
  if (should_schedule) {
    ScheduleDrain();
  }
}

void LoopCompletionQueue::ScheduleDrain() {
  if (InterpreterIsGoingAway()) {
    std::vector<absl::AnyInvocable<void() &&>> dropped;
    {
      absl::MutexLock lock(mu_);
      scheduled_ = false;
      closed_ = true;
      dropped.swap(pending_);
    }
    return;
  }

  py::gil_scoped_acquire acquire;
  if (InterpreterIsGoingAway()) {
    return;
  }
  DeferredPythonRefs::Drain();

  PyObject* loop_obj = LockWeakref(loop_weakref_);
  PyObject* drain_obj = drain_fn_;
  if (loop_obj == nullptr || drain_obj == nullptr) {
    Py_XDECREF(loop_obj);
    std::vector<absl::AnyInvocable<void() &&>> dropped;
    {
      absl::MutexLock lock(mu_);
      scheduled_ = false;
      dropped.swap(pending_);
    }
    dropped.clear();
    return;
  }

  PyObject* res = CallMethodOneArgCached(
      loop_obj, &AsyncioCache().name_call_soon_threadsafe,
      "call_soon_threadsafe", drain_obj);
  if (res != nullptr) {
    Py_DECREF(res);
    Py_DECREF(loop_obj);
    return;
  }

  PyErr_Clear();
  const bool loop_closed = IsLoopObjectClosed(loop_obj);
  Py_DECREF(loop_obj);
  std::vector<absl::AnyInvocable<void() &&>> dropped;
  {
    absl::MutexLock lock(mu_);
    scheduled_ = false;
    if (loop_closed) {
      closed_ = true;
    }
    dropped.swap(pending_);
  }
  dropped.clear();
}

void LoopCompletionQueue::DrainOnLoopThread() {
  if (InterpreterIsGoingAway()) {
    return;
  }
  DeferredPythonRefs::Drain();

  std::vector<absl::AnyInvocable<void() &&>> batch;
  bool is_closed = false;
  {
    absl::MutexLock lock(mu_);
    is_closed = closed_;
    batch.swap(pending_);
    scheduled_ = false;
  }
  if (is_closed) {
    batch.clear();
    return;
  }
  for (auto& work : batch) {
    try {
      std::move(work)();
    } catch (const py::error_already_set&) {
      PyErr_Clear();
    } catch (...) {}
  }
  batch.clear();
  if (batch.capacity() > 0 && batch.capacity() <= 1024) {
    absl::MutexLock lock(mu_);
    if (!closed_ && pending_.empty() && pending_.capacity() == 0) {
      pending_.swap(batch);
    }
  }
  DeferredPythonRefs::Drain();
}

std::shared_ptr<PythonLoop> PythonLoop::Adopt(
    py::object loop, std::optional<std::thread::id> loop_thread_id) {
  std::shared_ptr<LoopCompletionQueue> queue =
      LoopCompletionQueue::ForLoop(loop);

  struct MakeSharedEnabler final : PythonLoop {
    MakeSharedEnabler(PyObject* loop_obj,
                      std::optional<std::thread::id> thread_id,
                      std::shared_ptr<LoopCompletionQueue> loop_queue)
        : PythonLoop(loop_obj, thread_id, std::move(loop_queue)) {}
  };

  return std::make_shared<MakeSharedEnabler>(loop.release().ptr(),
                                             loop_thread_id, std::move(queue));
}

void PythonLoop::Remember(const std::shared_ptr<PythonLoop>& loop) {
  if (loop == nullptr) {
    return;
  }
  // Callers hold the GIL, so nothing inside this section may reach for it: the
  // assignment copies a shared_ptr and, at most, retires the previous loop's
  // reference, which only queues.
  absl::MutexLock lock(RememberedLoopMutex());
  RememberedLoop() = loop;
}

std::shared_ptr<PythonLoop> PythonLoop::Remembered() {
  absl::MutexLock lock(RememberedLoopMutex());
  return RememberedLoop();
}

std::shared_ptr<PythonLoop> PythonLoop::CaptureRunning() {
  py::gil_scoped_acquire acquire;
  py::object running;
  try {
    running = GetRunningLoop();
  } catch (const py::error_already_set&) {
    PyErr_Clear();
    return nullptr;
  } catch (...) {
    return nullptr;
  }
  std::shared_ptr<PythonLoop> loop =
      Adopt(std::move(running), std::this_thread::get_id());
  Remember(loop);
  return loop;
}

void PythonLoop::NoteRunningLoop() {
  (void)CaptureRunning();
}

absl::StatusOr<std::shared_ptr<PythonLoop>> PythonLoop::Capture() {
  if (std::shared_ptr<PythonLoop> running = CaptureRunning();
      running != nullptr) {
    return running;
  }
  py::gil_scoped_acquire acquire;
  try {
    return Adopt(
        py::module_::import("asyncio").attr("get_event_loop_policy")().attr(
            "get_event_loop")());
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::FailedPreconditionError(error.what());
  } catch (...) {
    return absl::FailedPreconditionError(
        "Unable to capture a Python asyncio event loop");
  }
}

absl::StatusOr<std::shared_ptr<PythonLoop>> PythonLoop::Resolve() {
  if (std::shared_ptr<PythonLoop> running = CaptureRunning();
      running != nullptr) {
    return running;
  }
  if (std::shared_ptr<PythonLoop> remembered = Remembered();
      remembered != nullptr && !remembered->IsClosed()) {
    return remembered;
  }
  py::gil_scoped_acquire acquire;
  try {
    py::object probed =
        py::module_::import("a11._asyncio").attr("_resolve_event_loop")();
    if (probed.is_none()) {
      return absl::FailedPreconditionError(
          "No asyncio event loop to run this Python callback on. A11 posts a "
          "handler to the loop it is used from, so one has to be running (or "
          "set with asyncio.set_event_loop) by the time the handler is "
          "invoked.");
    }
    std::shared_ptr<PythonLoop> loop = Adopt(std::move(probed));
    Remember(loop);
    return loop;
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::FailedPreconditionError(error.what());
  } catch (...) {
    return absl::FailedPreconditionError(
        "Unable to resolve a Python asyncio event loop");
  }
}

bool PythonLoop::IsClosedFast() const {
  return IsLoopObjectClosed(loop_);
}

bool PythonLoop::IsClosed() const {
  py::gil_scoped_acquire acquire;
  return IsClosedFast();
}

PythonLoop::~PythonLoop() {
  // Deferred, not released here.
  DeferredPythonRefs::Retire(std::exchange(loop_, nullptr));
}

std::shared_ptr<PythonLoop::Cancellation> PythonLoop::MakeCancellation() const {
  return std::make_shared<Cancellation>(
      std::make_shared<Cancellation::State>(queue_, loop_thread_id_));
}

absl::Status PythonLoop::ScheduleCall(
    const py::function& function, const py::tuple& args,
    const py::object& completion,
    const std::shared_ptr<Cancellation>& cancellation) const {
  const std::shared_ptr<Cancellation::State> cancel_state =
      cancellation != nullptr ? cancellation->state_ : nullptr;
  try {
    if (OnLoopThread()) {
      if (!StartDirectCallOnLoopThread(loop_, function.ptr(), args.ptr(),
                                       completion.ptr(), cancel_state,
                                       /*direct_cancel_on_race=*/false)) {
        throw py::error_already_set();
      }
      return absl::OkStatus();
    }

    if (IsClosedFast()) {
      return absl::UnknownError("Event loop is closed");
    }

    if (queue_ != nullptr) {
      DeferredPyRef loop_ref = DeferredPyRef::Borrow(loop_);
      DeferredPyRef fn_ref = DeferredPyRef::Borrow(function);
      DeferredPyRef args_ref = DeferredPyRef::Borrow(args);
      DeferredPyRef comp_ref = DeferredPyRef::Borrow(completion);
      queue_->Enqueue([loop_ref = std::move(loop_ref),
                       fn_ref = std::move(fn_ref),
                       args_ref = std::move(args_ref),
                       comp_ref = std::move(comp_ref), cancel_state]() mutable {
        if (cancel_state != nullptr &&
            cancel_state->cancelled.load(std::memory_order_acquire)) {
          InvokeCompletionCancelled(comp_ref.get());
          loop_ref.ClearWithGilHeld();
          fn_ref.ClearWithGilHeld();
          args_ref.ClearWithGilHeld();
          comp_ref.ClearWithGilHeld();
          return;
        }
        if (!StartDirectCallOnLoopThread(loop_ref.get(), fn_ref.get(),
                                         args_ref.get(), comp_ref.get(),
                                         cancel_state,
                                         /*direct_cancel_on_race=*/true)) {
          try {
            throw py::error_already_set();
          } catch (py::error_already_set& error) {
            py::object exc = error.value();
            error.restore();
            PyErr_Clear();
            InvokeCompletionWithException(comp_ref.get(), exc.ptr());
          }
        }
        loop_ref.ClearWithGilHeld();
        fn_ref.ClearWithGilHeld();
        args_ref.ClearWithGilHeld();
        comp_ref.ClearWithGilHeld();
      });
      return absl::OkStatus();
    }

    // Fallback when the loop type does not support weak references.
    py::object awaitable = future_internal::InvokeAsyncFn()(function, *args);
    py::object compat_completion =
        py::cpp_function([comp = completion](const py::object& completed) {
          try {
            py::object val = completed.attr("result")();
            comp(val, py::none());
          } catch (py::error_already_set& error) {
            py::object exc = error.value();
            error.restore();
            PyErr_Clear();
            comp(py::none(), exc);
          }
        });
    auto loop = py::reinterpret_borrow<py::object>(loop_);
    py::object cancel_fn = CachedAttr(
        &AsyncioCache().schedule_awaitable_threadsafe, "a11._asyncio",
        "_schedule_awaitable_threadsafe")(loop, awaitable, compat_completion);
    if (cancellation != nullptr) {
      cancellation->fallback_callback_ = DeferredPyRef::Borrow(cancel_fn);
    }
    return absl::OkStatus();
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::UnknownError(error.what());
  } catch (...) {
    return absl::UnknownError(
        "Scheduling work on the Python event loop raised an exception");
  }
}

absl::StatusOr<std::shared_ptr<PythonLoop::Cancellation>> PythonLoop::Schedule(
    const py::object& awaitable, const py::object& completion) const {
  try {
    // Consume an already-completed asyncio.Future immediately on this thread.
    py::object future_type =
        CachedAttr(&AsyncioCache().asyncio_future_type, "asyncio", "Future");
    if (PyObject_IsInstance(awaitable.ptr(), future_type.ptr()) == 1 &&
        future_internal::IsFutureDone(awaitable)) {
      completion(awaitable);
      return MakeCancellation();
    }

    if (OnLoopThread()) {
      std::shared_ptr<Cancellation> cancellation = MakeCancellation();
      if (!StartDirectAwaitableOnLoopThread(
              loop_, awaitable.ptr(), completion.ptr(), cancellation->state_,
              /*direct_cancel_on_race=*/false)) {
        throw py::error_already_set();
      }
      return cancellation;
    }

    if (IsClosedFast()) {
      return absl::UnknownError("Event loop is closed");
    }

    if (queue_ != nullptr) {
      std::shared_ptr<Cancellation> cancellation = MakeCancellation();
      std::shared_ptr<Cancellation::State> cancel_state = cancellation->state_;
      DeferredPyRef loop_ref = DeferredPyRef::Borrow(loop_);
      DeferredPyRef awaitable_ref = DeferredPyRef::Borrow(awaitable);
      DeferredPyRef comp_ref = DeferredPyRef::Borrow(completion);
      queue_->Enqueue([loop_ref = std::move(loop_ref),
                       awaitable_ref = std::move(awaitable_ref),
                       comp_ref = std::move(comp_ref),
                       cancel_state = std::move(cancel_state)]() mutable {
        if (cancel_state != nullptr &&
            cancel_state->cancelled.load(std::memory_order_acquire)) {
          CloseCoroutineQuietly(awaitable_ref.get());
          try {
            py::object failed =
                future_internal::CreatePlainFuture(loop_ref.handle());
            PyObject* cancel_res = CallMethodNoArgsCached(
                failed.ptr(), &AsyncioCache().name_cancel, "cancel");
            if (cancel_res == nullptr) {
              PyErr_Clear();
            } else {
              Py_DECREF(cancel_res);
            }
            py::reinterpret_borrow<py::object>(comp_ref.get())(failed);
          } catch (const py::error_already_set&) {
            PyErr_Clear();
          }
          loop_ref.ClearWithGilHeld();
          awaitable_ref.ClearWithGilHeld();
          comp_ref.ClearWithGilHeld();
          return;
        }
        if (!StartDirectAwaitableOnLoopThread(
                loop_ref.get(), awaitable_ref.get(), comp_ref.get(),
                cancel_state, /*direct_cancel_on_race=*/true)) {
          try {
            throw py::error_already_set();
          } catch (py::error_already_set& error) {
            py::object exc = error.value();
            error.restore();
            PyErr_Clear();
            try {
              py::object failed =
                  future_internal::CreatePlainFuture(loop_ref.handle());
              future_internal::SetFutureException(failed, exc);
              py::reinterpret_borrow<py::object>(comp_ref.get())(failed);
            } catch (const py::error_already_set&) {
              PyErr_Clear();
            }
          }
        }
        loop_ref.ClearWithGilHeld();
        awaitable_ref.ClearWithGilHeld();
        comp_ref.ClearWithGilHeld();
      });
      return cancellation;
    }

    auto loop = py::reinterpret_borrow<py::object>(loop_);
    py::object cancellation = CachedAttr(
        &AsyncioCache().schedule_awaitable_threadsafe, "a11._asyncio",
        "_schedule_awaitable_threadsafe")(loop, awaitable, completion);
    return std::make_shared<Cancellation>(cancellation);
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::UnknownError(error.what());
  } catch (...) {
    return absl::UnknownError(
        "Scheduling work on the Python event loop raised an exception");
  }
}

PythonLoop::Cancellation::Cancellation(py::handle callback)
    : fallback_callback_(DeferredPyRef::Borrow(callback)) {}

PythonLoop::Cancellation::Cancellation(std::shared_ptr<State> state)
    : state_(std::move(state)) {}

PythonLoop::Cancellation::~Cancellation() = default;

void PythonLoop::Cancellation::ClearWithGilHeld() const {
  if (state_ != nullptr) {
    state_->ClearWithGilHeld();
  }
}

void PythonLoop::Cancellation::Cancel() const {
  if (fallback_callback_.get() != nullptr) {
    if (InterpreterIsGoingAway()) {
      return;
    }
    py::gil_scoped_acquire acquire;
    try {
      py::reinterpret_borrow<py::function>(fallback_callback_.get())();
    } catch (const py::error_already_set&) {
      PyErr_Clear();
    }
    return;
  }
  if (state_ == nullptr) {
    return;
  }
  if (state_->cancelled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  if (InterpreterIsGoingAway()) {
    return;
  }
  if (state_->OnLoopThread()) {
    py::gil_scoped_acquire acquire;
    if (InterpreterIsGoingAway()) {
      return;
    }
    PyObject* flag = nullptr;
    PyObject* task = nullptr;
    PyObject* loop = nullptr;
    {
      absl::MutexLock lock(state_->mu);
      flag = state_->cancel_flag;
      task = state_->task;
      loop = state_->loop;
      Py_XINCREF(flag);
      Py_XINCREF(task);
      Py_XINCREF(loop);
    }
    if (flag != nullptr) {
      PyList_SetItem(flag, 0, Py_NewRef(Py_True));
      Py_DECREF(flag);
    }
    if (task != nullptr && loop != nullptr) {
      PyObject* cancel_method =
          GetAttrCached(task, &AsyncioCache().name_cancel, "cancel");
      if (cancel_method != nullptr) {
        PyObject* res = CallMethodOneArgCached(
            loop, &AsyncioCache().name_call_soon, "call_soon", cancel_method);
        Py_DECREF(cancel_method);
        if (res == nullptr) {
          PyErr_Clear();
        } else {
          Py_DECREF(res);
        }
      } else {
        PyErr_Clear();
      }
    }
    Py_XDECREF(task);
    Py_XDECREF(loop);
    return;
  }

  if (state_->queue != nullptr) {
    state_->queue->Enqueue([state = state_]() {
      PyObject* flag = nullptr;
      PyObject* task = nullptr;
      {
        absl::MutexLock lock(state->mu);
        flag = state->cancel_flag;
        task = state->task;
        Py_XINCREF(flag);
        Py_XINCREF(task);
      }
      if (flag != nullptr) {
        PyList_SetItem(flag, 0, Py_NewRef(Py_True));
        Py_DECREF(flag);
      }
      if (task != nullptr) {
        PyObject* res =
            CallMethodNoArgsCached(task, &AsyncioCache().name_cancel, "cancel");
        if (res == nullptr) {
          PyErr_Clear();
        } else {
          Py_DECREF(res);
        }
        Py_DECREF(task);
      }
    });
  }
}

absl::StatusOr<std::shared_ptr<AsyncPythonCallback>>
AsyncPythonCallback::Create(const py::object& callable) {
  if (!PyCallable_Check(callable.ptr())) {
    return absl::InvalidArgumentError("callback must be callable");
  }
  absl::StatusOr<std::shared_ptr<PythonLoop>> loop = PythonLoop::Capture();
  if (!loop.ok()) {
    return loop.status();
  }

  struct MakeSharedEnabler final : AsyncPythonCallback {
    MakeSharedEnabler(PyObject* callable, std::shared_ptr<PythonLoop> loop)
        : AsyncPythonCallback(callable, std::move(loop)) {}
  };

  return std::make_shared<MakeSharedEnabler>(callable.inc_ref().ptr(),
                                             std::move(*loop));
}

AsyncPythonCallback::~AsyncPythonCallback() {
  DeferredPythonRefs::Retire(std::exchange(callable_, nullptr));
}

absl::Status StatusFromPython(const py::handle& value) {
  try {
    if (py::isinstance<NativeStatus>(value)) {
      return value.cast<const NativeStatus&>().value();
    }
    py::object ground_status = py::module_::import("a11.status").attr("Status");
    if (py::isinstance(value, ground_status)) {
      const int code = value.attr("code").cast<int>();
      const auto message = value.attr("message").cast<std::string>();
      py::object details_object = value.attr("details");
      auto details_json = py::module_::import("json")
                              .attr("dumps")(details_object)
                              .cast<std::string>();
      nlohmann::json details = nlohmann::json::parse(details_json);
      return MakeStatus(CanonicalStatusCode(code), message, details);
    }
    return value.cast<absl::Status>();
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  } catch (...) {
    return absl::InvalidArgumentError(
        "Converting a Python status raised an exception");
  }
}

py::object StatusToPython(const absl::Status& status) {
  py::gil_scoped_acquire acquire;
  return py::cast(NativeStatus(status));
}

absl::Status StatusFromPythonExceptionObject(py::handle exception) {
  try {
    py::object cancelled_error = CachedAttr(&AsyncioCache().cancelled_error,
                                            "asyncio", "CancelledError");
    if (PyObject_IsInstance(exception.ptr(), cancelled_error.ptr()) == 1) {
      return absl::CancelledError("Python awaitable was cancelled");
    }
    py::object status_exception = CachedAttr(&AsyncioCache().status_exception,
                                             "a11.status", "StatusException");
    if (PyObject_IsInstance(exception.ptr(), status_exception.ptr()) == 1) {
      return StatusFromPython(exception.attr("status"));
    }
    const auto message = py::str(exception).cast<std::string>();
    return absl::UnknownError(message);
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  } catch (...) {
    PyErr_Clear();
  }
  return absl::UnknownError("Python callback raised an exception");
}

absl::Status StatusFromPythonException(py::error_already_set& error) {
  try {
    py::object exception = error.value();
    py::object cancelled_error = CachedAttr(&AsyncioCache().cancelled_error,
                                            "asyncio", "CancelledError");
    if (PyObject_IsInstance(exception.ptr(), cancelled_error.ptr()) == 1) {
      error.restore();
      PyErr_Clear();
      return absl::CancelledError("Python awaitable was cancelled");
    }
    py::object status_exception = CachedAttr(&AsyncioCache().status_exception,
                                             "a11.status", "StatusException");
    if (PyObject_IsInstance(exception.ptr(), status_exception.ptr()) == 1) {
      absl::Status status = StatusFromPython(exception.attr("status"));
      // Consume the fetched exception without reporting it as unraisable: it
      // is an expected, recoverable status crossing the language boundary.
      error.restore();
      PyErr_Clear();
      return status;
    }
    const auto message = py::str(exception).cast<std::string>();
    error.restore();
    PyErr_Clear();
    return absl::UnknownError(message);
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  } catch (...) {
    PyErr_Clear();
  }
  error.restore();
  return pybind11_abseil::compat::StatusFromPyExcGivenErrOccurred();
}

absl::StatusOr<absl::Time> TimeFromPython(const py::handle& value,
                                          bool none_is_infinite) {
  if (value.is_none()) {
    if (none_is_infinite) {
      return absl::InfiniteFuture();
    }
    return absl::InvalidArgumentError("time must not be None");
  }
  try {
    if (py::isinstance<NativeTime>(value)) {
      return value.cast<const NativeTime&>().value();
    }
    py::module_ timing = py::module_::import("a11.timing");
    if (py::isinstance(value, timing.attr("Time"))) {
      if (value.equal(timing.attr("infinite_future")())) {
        return absl::InfiniteFuture();
      }
      if (value.equal(timing.attr("infinite_past")())) {
        return absl::InfinitePast();
      }
      return absl::FromUnixNanos(
          value.attr("nanoseconds_since_epoch").cast<std::int64_t>());
    }
    return value.cast<absl::Time>();
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  } catch (...) {
    return absl::InvalidArgumentError("Invalid Python time value");
  }
}

py::object TimeToPython(absl::Time value) {
  py::gil_scoped_acquire acquire;
  return py::cast(NativeTime(value));
}

absl::StatusOr<absl::Duration> DurationFromPython(const py::handle& value,
                                                  bool none_is_infinite) {
  if (value.is_none()) {
    if (none_is_infinite) {
      return absl::InfiniteDuration();
    }
    return absl::InvalidArgumentError("duration must not be None");
  }
  try {
    if (py::isinstance<NativeDuration>(value)) {
      return value.cast<const NativeDuration&>().value();
    }
    py::module_ timing = py::module_::import("a11.timing");
    if (py::isinstance(value, timing.attr("Duration"))) {
      if (value.equal(timing.attr("infinite_duration")())) {
        return absl::InfiniteDuration();
      }
      if (value.equal(-timing.attr("infinite_duration")())) {
        return -absl::InfiniteDuration();
      }
      return absl::Nanoseconds(
          value.attr("nanoseconds_value").cast<std::int64_t>());
    }
    return value.cast<absl::Duration>();
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  } catch (...) {
    return absl::InvalidArgumentError("Invalid Python duration value");
  }
}

py::object DurationToPython(absl::Duration value) {
  py::gil_scoped_acquire acquire;
  return py::cast(NativeDuration(value));
}

absl::StatusOr<data::ByteMap> ByteMapFromPython(const py::handle& value,
                                                bool none_is_empty) {
  if (value.is_none()) {
    if (none_is_empty) {
      return data::ByteMap{};
    }
    return absl::InvalidArgumentError("mapping must not be None");
  }
  try {
    py::object items;
    if (py::isinstance<py::dict>(value)) {
      items = py::reinterpret_borrow<py::dict>(value).attr("items")();
    } else if (py::hasattr(value, "items")) {
      items = value.attr("items")();
    } else {
      return absl::InvalidArgumentError("expected a mapping of str to bytes");
    }
    data::ByteMap result;
    for (const py::handle raw_item : items) {
      const auto item = py::cast<py::tuple>(raw_item);
      if (item.size() != 2 || !py::isinstance<py::str>(item[0]) ||
          !py::isinstance<py::bytes>(item[1])) {
        return absl::InvalidArgumentError(
            "mapping keys must be str and values must be bytes");
      }
      result.emplace(item[0].cast<std::string>(), item[1].cast<std::string>());
    }
    return result;
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  }
}

PyByteMap ByteMapToPython(const data::ByteMap& value) {
  py::gil_scoped_acquire acquire;
  py::dict result;
  for (const auto& [key, bytes] : value) {
    result[py::str(key)] = py::bytes(bytes);
  }
  return result;
}

py::object StatusException(const absl::Status& status) {
  py::gil_scoped_acquire acquire;
  py::object cls = CachedAttr(&AsyncioCache().status_exception, "a11.status",
                              "StatusException");
  py::object native_status = StatusToPython(status);
  PyObject* exc = PyObject_CallOneArg(cls.ptr(), native_status.ptr());
  if (exc == nullptr) {
    throw py::error_already_set();
  }
  return py::reinterpret_steal<py::object>(exc);
}

[[noreturn]] void ThrowStatus(const absl::Status& status) {
  py::object exception = StatusException(status);
  PyErr_SetObject(reinterpret_cast<PyObject*>(Py_TYPE(exception.ptr())),
                  exception.ptr());
  throw py::error_already_set();
}

PythonReferences::PythonReferences(py::handle loop, py::handle future,
                                   std::shared_ptr<LoopCompletionQueue> queue)
    : loop_(loop.inc_ref().ptr()),
      future_(future.inc_ref().ptr()),
      queue_(std::move(queue)),
      // Recorded here rather than asked of the loop later: this runs on the
      // thread that is awaiting, which is the loop's thread by construction
      // (FutureToPythonConverted() got the loop from get_running_loop()).
      loop_thread_(PyThread_get_thread_ident()) {}

PythonReferences::~PythonReferences() {
  // Deferred; see DeferredPythonRefs. ClearWithGilHeld() remains for the
  // callers that genuinely hold the GIL and want the references gone now.
  DeferredPythonRefs::Retire(std::exchange(loop_, nullptr));
  DeferredPythonRefs::Retire(std::exchange(future_, nullptr));
}

py::object PythonReferences::loop() const {
  return py::reinterpret_borrow<py::object>(loop_);
}

py::object PythonReferences::future() const {
  return py::reinterpret_borrow<py::object>(future_);
}

bool PythonReferences::OnLoopThread() const {
  return PyThread_get_thread_ident() == loop_thread_;
}

py::object GetRunningLoop() {
  CachedAsyncio& cache = AsyncioCache();
  if (!InterpreterIsGoingAway() && !cache.shutdown &&
      cache.get_running_loop != nullptr) {
    PyObject* res = PyObject_CallNoArgs(cache.get_running_loop);
    if (res == nullptr) {
      throw py::error_already_set();
    }
    return py::reinterpret_steal<py::object>(res);
  }
  py::object fn = CachedAttr(&AsyncioCache().get_running_loop, "asyncio",
                             "get_running_loop");
  PyObject* res = PyObject_CallNoArgs(fn.ptr());
  if (res == nullptr) {
    throw py::error_already_set();
  }
  return py::reinterpret_steal<py::object>(res);
}

namespace future_internal {

py::object CreateNativeFuture(py::handle loop, py::handle on_cancel) {
  CachedAsyncio& cache = AsyncioCache();
  PyObject* fn = nullptr;
  py::object holder;
  if (!InterpreterIsGoingAway() && !cache.shutdown &&
      cache.create_native_future != nullptr) {
    fn = cache.create_native_future;
  } else {
    holder = CachedAttr(&AsyncioCache().create_native_future, "a11._asyncio",
                        "_create_native_future");
    fn = holder.ptr();
  }
  PyObject* args[2] = {loop.ptr(), on_cancel.ptr()};
  PyObject* res = PyObject_Vectorcall(fn, args, 2, nullptr);
  if (res == nullptr) {
    throw py::error_already_set();
  }
  return py::reinterpret_steal<py::object>(res);
}

py::object CreatePlainFuture(py::handle loop) {
  PyObject* res = CallMethodNoArgsCached(
      loop.ptr(), &AsyncioCache().name_create_future, "create_future");
  if (res == nullptr) {
    throw py::error_already_set();
  }
  return py::reinterpret_steal<py::object>(res);
}

bool IsFutureDone(py::handle future) {
  PyObject* res =
      CallMethodNoArgsCached(future.ptr(), &AsyncioCache().name_done, "done");
  if (res == nullptr) {
    PyErr_Clear();
    return true;
  }
  const int truthy = PyObject_IsTrue(res);
  Py_DECREF(res);
  if (truthy < 0) {
    PyErr_Clear();
    return true;
  }
  return truthy != 0;
}

void SetFutureResult(py::handle future, py::handle value) {
  PyObject* res = CallMethodOneArgCached(
      future.ptr(), &AsyncioCache().name_set_result, "set_result", value.ptr());
  if (res == nullptr) {
    PyErr_Clear();
    return;
  }
  Py_DECREF(res);
}

void SetFutureException(py::handle future, py::handle exception) {
  PyObject* res =
      CallMethodOneArgCached(future.ptr(), &AsyncioCache().name_set_exception,
                             "set_exception", exception.ptr());
  if (res == nullptr) {
    PyErr_Clear();
    return;
  }
  Py_DECREF(res);
}

py::object CreateNativeFutureFn() {
  return CachedAttr(&AsyncioCache().create_native_future, "a11._asyncio",
                    "_create_native_future");
}

py::object CompleteFutureFn() {
  return CachedAttr(&AsyncioCache().complete_future, "a11._asyncio",
                    "_complete_future");
}

py::object InvokeAsyncFn() {
  return CachedAttr(&AsyncioCache().invoke_async, "a11._asyncio",
                    "_invoke_async");
}

}  // namespace future_internal

void PythonReferences::ClearWithGilHeld() {
  Py_CLEAR(loop_);
  Py_CLEAR(future_);
}

}  // namespace a11::python
