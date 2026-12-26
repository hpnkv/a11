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

#ifndef A11_PYTHON_INTEROP_H_
#define A11_PYTHON_INTEROP_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <Python.h>
#include <absl/base/no_destructor.h>
#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/synchronization/mutex.h>
#include <absl/time/time.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/typing.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/status.h"
#include "python/native_types.h"

namespace a11::python {

namespace py = pybind11;

/**
 * @brief Whether Python has begun finalization or is uninitialized.
 *
 * Py_IsInitialized() remains true during finalization. Destructors must leave
 * Python references unreleased once finalization begins; acquiring the GIL
 * then can terminate a worker thread. Python 3.12 uses _Py_IsFinalizing();
 * Python 3.13 and later provide Py_IsFinalizing().
 */
inline bool InterpreterIsGoingAway() {
  if (Py_IsInitialized() == 0) {
    return true;
  }
  // `Py_IsFinalizing` became public in 3.13; before that only the underscored
  // `_Py_IsFinalizing` exists.
#if PY_VERSION_HEX >= 0x030D0000
  return Py_IsFinalizing() != 0;
#else
  return _Py_IsFinalizing() != 0;
#endif
}

/**
 * @brief Defers Python reference release until a thread holds the GIL.
 *
 * Destructors queue references without acquiring the GIL. Binding entry
 * points and the atexit handler drain the queue with the GIL held. References
 * still queued at process exit remain unreleased.
 */
class DeferredPythonRefs {
 public:
  /// Release @p object, now if that is provably safe and otherwise later.
  ///
  /// Safe from any thread and takes no Python lock in the deferring case.
  static void Retire(PyObject* absl_nullable object) {
    if (object == nullptr) {
      return;
    }
    // Release immediately when the caller already holds the GIL.
    if (Py_IsInitialized() != 0 && PyGILState_Check() != 0) {
      Py_DECREF(object);
      return;
    }
    absl::MutexLock lock(Mutex());
    Pending().push_back(object);
    Size().store(Pending().size(), std::memory_order_relaxed);
    std::size_t seen = HighWater().load(std::memory_order_relaxed);
    while (Pending().size() > seen &&
           !HighWater().compare_exchange_weak(seen, Pending().size(),
                                              std::memory_order_relaxed)) {}
  }

  /// Release everything queued. **The caller must hold the GIL.**
  static void Drain() {
    // Keep the empty path lock-free; callbacks check it for every message.
    if (Size().load(std::memory_order_relaxed) == 0) {
      return;
    }
    std::vector<PyObject*> objects;
    {
      absl::MutexLock lock(Mutex());
      objects.swap(Pending());
      Size().store(0, std::memory_order_relaxed);
    }
    for (PyObject* object : objects) {
      Py_DECREF(object);
    }
  }

  /// How many references are queued right now. Diagnostics and tests.
  static std::size_t PendingCount() {
    return Size().load(std::memory_order_relaxed);
  }

  /// The highest number of queued references, for diagnostics.
  static std::size_t HighWaterCount() {
    return HighWater().load(std::memory_order_relaxed);
  }

 private:
  static std::atomic<std::size_t>& Size() {
    static absl::NoDestructor<std::atomic<std::size_t>> size{0};
    return *size;
  }

  static std::atomic<std::size_t>& HighWater() {
    static absl::NoDestructor<std::atomic<std::size_t>> high{0};
    return *high;
  }

  // Uses absl::Mutex, not thread::Mutex, because this is reachable from a
  // fiber destructor, and a fiber-aware mutex would want a scheduler that a
  // teardown path may no longer have.
  static absl::Mutex& Mutex() {
    static absl::NoDestructor<absl::Mutex> mutex;
    return *mutex;
  }

  static std::vector<PyObject*>& Pending() {
    static absl::NoDestructor<std::vector<PyObject*>> pending;
    return *pending;
  }
};

/**
 * @brief Move-only owning Python reference safe to destroy on any thread.
 *
 * Releases immediately when destroyed with the GIL held, and otherwise queues
 * into DeferredPythonRefs without acquiring the GIL.
 */
class DeferredPyRef {
 public:
  DeferredPyRef() = default;

  explicit DeferredPyRef(PyObject* absl_nullable ptr) noexcept : ptr_(ptr) {}

  static DeferredPyRef Borrow(py::handle handle) {
    return DeferredPyRef(handle ? handle.inc_ref().ptr() : nullptr);
  }

  DeferredPyRef(const DeferredPyRef&) = delete;
  DeferredPyRef& operator=(const DeferredPyRef&) = delete;

  DeferredPyRef(DeferredPyRef&& other) noexcept
      : ptr_(std::exchange(other.ptr_, nullptr)) {}

  DeferredPyRef& operator=(DeferredPyRef&& other) noexcept {
    if (this != &other) {
      DeferredPythonRefs::Retire(std::exchange(ptr_, nullptr));
      ptr_ = std::exchange(other.ptr_, nullptr);
    }
    return *this;
  }

  ~DeferredPyRef() { DeferredPythonRefs::Retire(std::exchange(ptr_, nullptr)); }

  [[nodiscard]] PyObject* absl_nullable get() const noexcept { return ptr_; }

  [[nodiscard]] py::handle handle() const noexcept { return py::handle(ptr_); }

  void ClearWithGilHeld() noexcept { Py_CLEAR(ptr_); }

 private:
  PyObject* absl_nullable ptr_ = nullptr;
};

/**
 * @brief Per-loop coalesced queue for off-thread native-to-asyncio callbacks.
 *
 * Worker threads append C++ thunks under an `absl::Mutex` (never a fiber
 * mutex) with zero GIL acquisition and zero `call_soon_threadsafe` syscalls
 * except on the 0 -> 1 transition, which wakes the loop once to drain the
 * entire accumulated batch on the loop thread.
 */
class LoopCompletionQueue
    : public std::enable_shared_from_this<LoopCompletionQueue> {
 public:
  /// Returns the shared coalescing queue for @p loop, or nullptr if @p loop
  /// does not support weak references or shutdown has begun. Caller must hold
  /// the GIL.
  static std::shared_ptr<LoopCompletionQueue> ForLoop(py::handle loop);

  /// Clears all cached loop queues at interpreter exit. Caller must hold the
  /// GIL.
  static void ClearRegistryWithGilHeld();

  LoopCompletionQueue(const LoopCompletionQueue&) = delete;
  LoopCompletionQueue& operator=(const LoopCompletionQueue&) = delete;
  ~LoopCompletionQueue();

  /// Enqueues @p work to run on the loop thread with the GIL held. Safe from
  /// any OS thread or fiber, with or without the GIL.
  void Enqueue(absl::AnyInvocable<void() &&> work);

  /// Marks this queue closed and releases its weakref/drain callback. Caller
  /// must hold the GIL.
  void MarkClosedWithGilHeld();

 private:
  LoopCompletionQueue() = default;

  void ScheduleDrain();
  void DrainOnLoopThread();

  absl::Mutex mu_;
  std::vector<absl::AnyInvocable<void() &&>> pending_ ABSL_GUARDED_BY(mu_);
  bool scheduled_ ABSL_GUARDED_BY(mu_) = false;
  bool closed_ ABSL_GUARDED_BY(mu_) = false;

  // Accessed only while holding the GIL (or in ~LoopCompletionQueue).
  PyObject* absl_nullable loop_weakref_ = nullptr;
  PyObject* absl_nullable drain_fn_ = nullptr;
};

/**
 * An `asyncio.Future` resolving to @c T.
 *
 * Bindings return this annotation so generated stubs say
 * @c asyncio.Future[T]. FutureToPythonConverted() builds the Python object.
 */
template <typename T>
class PyFuture : public py::object {
  PYBIND11_OBJECT_DEFAULT(PyFuture, object, PyObject_Type)
  using object::object;
};

/**
 * A `collections.abc.Awaitable[T]` (such as a pooled `_FastCoroutine`).
 */
template <typename T>
class PyAwaitable : public py::object {
  PYBIND11_OBJECT_DEFAULT(PyAwaitable, object, PyObject_Type)
  using object::object;
};

/**
 * An opaque Python `object` annotation for internal helpers without introducing
 * `typing.Any` into generated stubs.
 */
class PyAnyObject : public py::object {
  PYBIND11_OBJECT_DEFAULT(PyAnyObject, object, PyObject_Type)
  using object::object;
};

/**
 * A @c py::object a signature reports as @c T.
 *
 * Annotates a parameter without pybind conversion. The binding handles
 * coercion for accepted representations of @c T.
 */
template <typename T>
class PyLike : public py::object {
  PYBIND11_OBJECT_DEFAULT(PyLike, object, PyObject_Type)
  using object::object;
};

/**
 * A read-only mapping parameter, which @c pybind11/typing.h has no wrapper
 * for. Annotation-only, like PyLike.
 */
template <typename K, typename V>
class PyMapping : public py::object {
  PYBIND11_OBJECT_DEFAULT(PyMapping, object, PyObject_Type)
  using object::object;
};

/// The HTTP header pairs a handshake carries, as they read back.
using PyHeaderPairs = py::typing::List<py::typing::Tuple<py::str, py::str>>;

/**
 * And as one may be *given*: pairs, or a mapping of name to value.
 *
 * Annotated rather than converted, because HeaderPairsFromPython() does the
 * coercion and needs to see what the caller actually passed.
 */
using PyHeadersLike =
    PyLike<py::typing::Union<PyMapping<py::str, py::str>, PyHeaderPairs>>;

/// Render header pairs as the list of tuples Python reads them back as.
inline PyHeaderPairs HeaderPairsToPython(
    const std::vector<std::pair<std::string, std::string>>& headers) {
  py::list result;
  for (const auto& [name, value] : headers) {
    result.append(py::make_tuple(name, value));
  }
  return result;
}

/**
 * Read header pairs from a mapping or a sequence of pairs.
 *
 * @return The pairs, or `INVALID_ARGUMENT` when the value is not either shape.
 */
inline absl::StatusOr<std::vector<std::pair<std::string, std::string>>>
HeaderPairsFromPython(const py::handle& value, const char* absl_nonnull what) {
  std::vector<std::pair<std::string, std::string>> headers;
  py::object entries =
      PyMapping_Check(value.ptr()) != 0 && py::hasattr(value, "items")
          ? value.attr("items")()
          : py::reinterpret_borrow<py::object>(value);
  for (const py::handle item : entries) {
    auto pair = py::reinterpret_borrow<py::sequence>(item);
    if (pair.size() != 2 || !py::isinstance<py::str>(pair[0]) ||
        !py::isinstance<py::str>(pair[1])) {
      return absl::InvalidArgumentError(std::string(what) +
                                        " must contain pairs of strings");
    }
    headers.emplace_back(pair[0].cast<std::string>(),
                         pair[1].cast<std::string>());
  }
  return headers;
}

/**
 * The `a11.status.StatusCode` enum member a binding hands back.
 *
 * The enum itself is written in Python, so pybind has no type to name; this
 * carries the name into the signature.
 */
class PyStatusCode : public py::object {
  PYBIND11_OBJECT_DEFAULT(PyStatusCode, object, PyObject_Type)
  using object::object;
};

/**
 * Runs a blocking native call with the GIL released, and hands back its result.
 *
 * Synchronous waits release the GIL so Python callbacks can complete them.
 * The GIL is reacquired before converting the result to a Python object.
 */
template <typename Callable>
auto WithoutGil(Callable&& call) -> decltype(call()) {
  const py::gil_scoped_release release;
  return std::forward<Callable>(call)();
}

/**
 * A JSON object as Python holds it: @c dict[str,Any] in a signature.
 *
 * Used for JSON data with string keys and arbitrary values in generated stubs.
 */
using PyJsonObject = py::typing::Dict<py::str, py::object>;

/** A JSON array whose elements are whatever they are: @c list[Any]. */
using PyJsonArray = py::typing::List<py::object>;

/** A JSON array of objects: @c list[dict[str,Any]]. */
using PyJsonObjects = py::typing::List<PyJsonObject>;

/** A mapping of strings to strings: @c dict[str,str]. */
using PyStringMap = py::typing::Dict<py::str, py::str>;

/** A11's header map as Python holds it: @c dict[str,bytes]. */
using PyByteMap = py::typing::Dict<py::str, py::bytes>;

/// Whether the global Python SerializationRegistry currently has only built-in
/// codecs installed (no user-registered serializers, deserializers, or custom
/// type tags). Safe to read from any thread without holding the GIL.
bool IsGlobalRegistryBuiltinOnly() noexcept;
void SetGlobalRegistryBuiltinOnly(bool builtin_only) noexcept;

/// Creates a pooled C coroutine (`a11._native._FastCoroutine`, registered with
/// `collections.abc.Coroutine`) that resolves immediately to @p value without
/// allocating an `asyncio.Future` or touching the event loop. Caller must hold
/// the GIL.
py::object MakeFastCoroutineValue(py::handle value);
py::object MakeFastCoroutineValueSteal(PyObject* absl_nonnull value);
py::object MakeFastCoroutineError(const absl::Status& status);
py::object MakeFastCoroutineException(py::handle exception);
py::object MakeFastCoroutinePending(py::handle pending_future);
py::object MakeFastCoroutineStopAsyncIteration();

namespace future_internal {

// The Python type a Future<T> resolves to, for the annotation.
template <typename T>
struct Payload {
  using type = T;
};

template <>
struct Payload<a11::Unit> {
  using type = py::none;
};

template <>
struct Payload<absl::Status> {
  using type = NativeStatus;
};

template <typename T>
using PayloadType = typename Payload<T>::type;

}  // namespace future_internal

// Owns the event loop used by a Python override. Python methods may be invoked
// by ordinary libuv/libdatachannel threads or by A11 fibers, so they must be
// marshalled back to their asyncio loop.
class PythonLoop {
 public:
  /**
   * The loop to marshal onto, resolved now.
   *
   * Uses the running loop or the event loop policy's loop.
   */
  static absl::StatusOr<std::shared_ptr<PythonLoop>> Capture();

  /**
   * The loop running on this thread, or null when there is none.
   *
   * Returns null when no loop runs here. Found loops are remembered
   * process-wide for Resolve().
   */
  static std::shared_ptr<PythonLoop> CaptureRunning();

  /** Remember the running loop, if there is one, and nothing else. */
  static void NoteRunningLoop();

  /**
   * The loop to marshal onto, resolved as late as possible.
   *
   * For owners created before an event loop existed. Tries the current loop,
   * the last open loop A11 used, then the policy's existing loop. Reports an
   * error if none is available.
   */
  static absl::StatusOr<std::shared_ptr<PythonLoop>> Resolve();

  PythonLoop(const PythonLoop&) = delete;
  PythonLoop& operator=(const PythonLoop&) = delete;
  ~PythonLoop();

  /** Whether the loop is closed, so nothing posted to it will ever run. */
  [[nodiscard]] bool IsClosed() const;

  /** Whether the calling thread is the OS thread this loop was captured on. */
  [[nodiscard]] bool OnLoopThread() const noexcept {
    return loop_thread_id_.has_value() &&
           *loop_thread_id_ == std::this_thread::get_id();
  }

  class Cancellation;
  [[nodiscard]] std::shared_ptr<Cancellation> MakeCancellation() const;

  absl::StatusOr<std::shared_ptr<Cancellation>> Schedule(
      const py::object& awaitable, const py::object& completion) const;

  /// Schedules `await function(*args)` on this loop, invoking `completion(val,
  /// exc)` when finished. Uses direct `loop.create_task` on the loop thread and
  /// coalesces onto the loop's LoopCompletionQueue off-thread. Caller must hold
  /// the GIL.
  absl::Status ScheduleCall(
      const py::function& function, const py::tuple& args,
      const py::object& completion,
      const std::shared_ptr<Cancellation>& cancellation) const;

 private:
  PythonLoop(PyObject* absl_nonnull loop,
             std::optional<std::thread::id> loop_thread_id,
             std::shared_ptr<LoopCompletionQueue> queue)
      : loop_(loop),
        loop_thread_id_(loop_thread_id),
        queue_(std::move(queue)) {}

  [[nodiscard]] bool IsClosedFast() const;

  static std::shared_ptr<PythonLoop> Adopt(
      py::object loop,
      std::optional<std::thread::id> loop_thread_id = std::nullopt);
  static void Remember(const std::shared_ptr<PythonLoop>& loop);
  static std::shared_ptr<PythonLoop> Remembered();

  PyObject* absl_nullable loop_ = nullptr;
  std::optional<std::thread::id> loop_thread_id_;
  std::shared_ptr<LoopCompletionQueue> queue_;
};

class PythonLoop::Cancellation
    : public std::enable_shared_from_this<PythonLoop::Cancellation> {
 public:
  explicit Cancellation(py::handle callback);
  Cancellation(std::shared_ptr<LoopCompletionQueue> loop_queue,
               std::optional<std::thread::id> thread_id);
  Cancellation(const Cancellation&) = delete;
  Cancellation& operator=(const Cancellation&) = delete;
  ~Cancellation();

  void Cancel();
  void ClearWithGilHeld();

  [[nodiscard]] bool OnLoopThread() const noexcept {
    return loop_thread_id_.has_value() &&
           *loop_thread_id_ == std::this_thread::get_id();
  }

  [[nodiscard]] bool IsCancelled() const noexcept {
    return cancelled_.load(std::memory_order_acquire);
  }

  void InstallWithGilHeld(PyObject* absl_nonnull new_loop,
                          PyObject* absl_nonnull new_task,
                          PyObject* absl_nonnull new_flag);

 private:
  friend class PythonLoop;

  DeferredPyRef fallback_callback_;
  std::atomic<bool> cancelled_{false};
  absl::Mutex mu_;
  PyObject* absl_nullable cancel_flag_ ABSL_GUARDED_BY(mu_) = nullptr;
  PyObject* absl_nullable task_ ABSL_GUARDED_BY(mu_) = nullptr;
  PyObject* absl_nullable loop_ ABSL_GUARDED_BY(mu_) = nullptr;
  std::shared_ptr<LoopCompletionQueue> queue_;
  std::optional<std::thread::id> loop_thread_id_;
};

/// Returns `import(module_name).attr(attr_name)`, caching the attribute in
/// `*slot` and clearing it via `Py_CLEAR` at interpreter exit. Caller must hold
/// the GIL.
py::object CachedImportAttr(PyObject* absl_nullable* absl_nonnull slot,
                            const char* absl_nonnull module_name,
                            const char* absl_nonnull attr_name);

/// Returns `import(module_name)`, caching the module in `*slot` and clearing
/// it via `Py_CLEAR` at interpreter exit. Caller must hold the GIL.
py::object CachedImportModule(PyObject* absl_nullable* absl_nonnull slot,
                              const char* absl_nonnull module_name);

/// Registers a GIL-owned `PyObject*` cache slot to be cleared at interpreter
/// exit. Caller must hold the GIL.
void RegisterAtexitCacheSlot(PyObject* absl_nullable* absl_nonnull slot);

/// Interns `name` into `*slot` (cleared at exit). Caller must hold the GIL.
PyObject* absl_nullable GetOrInternNameCached(
    PyObject* absl_nullable* absl_nonnull slot, const char* absl_nonnull name,
    bool* absl_nonnull owned_out);

/// Calls `obj.<name>(arg1, arg2)` using an interned method name. Caller must
/// hold the GIL.
PyObject* absl_nullable CallMethodTwoArgsCached(
    PyObject* absl_nonnull obj, PyObject* absl_nullable* absl_nonnull slot,
    const char* absl_nonnull name, PyObject* absl_nonnull arg1,
    PyObject* absl_nonnull arg2);

/// Returns the cached `a11.data.types` module. Caller must hold the GIL.
py::object DataTypesModule();

absl::Status StatusFromPython(const py::handle& value);
py::object StatusToPython(const absl::Status& status);
absl::Status StatusFromPythonException(py::error_already_set& error);
absl::Status StatusFromPythonExceptionObject(py::handle exception);

absl::StatusOr<absl::Time> TimeFromPython(const py::handle& value,
                                          bool none_is_infinite = true);
py::object TimeToPython(absl::Time value);
absl::StatusOr<absl::Duration> DurationFromPython(const py::handle& value,
                                                  bool none_is_infinite = true);
py::object DurationToPython(absl::Duration value);

absl::StatusOr<data::ByteMap> ByteMapFromPython(const py::handle& value,
                                                bool none_is_empty = true);
PyByteMap ByteMapToPython(const data::ByteMap& value);

py::object StatusException(const absl::Status& status);
[[noreturn]] void ThrowStatus(const absl::Status& status);

template <typename T>
T ValueOrThrow(absl::StatusOr<T> value) {
  if (!value.ok()) {
    ThrowStatus(value.status());
  }
  T result = std::move(value).value();
  return result;
}

/// Raises the Python status exception for @p status unless it is OK.
inline void ThrowIfNotOk(const absl::Status& status) {
  if (!status.ok()) {
    ThrowStatus(status);
  }
}

/**
 * @brief Runs a blocking native operation with the GIL released.
 *
 * Convert Python arguments before this call, while holding the GIL. Native
 * waits release it so libuv completions can access Python objects.
 */
template <typename Operation>
void CallWithoutGil(Operation&& operation) {
  absl::Status status;
  {
    py::gil_scoped_release release;
    status = std::forward<Operation>(operation)();
  }
  ThrowIfNotOk(status);
}

/// As CallWithoutGil, for an operation yielding an `absl::StatusOr<T>`; the
/// value is unwrapped, or thrown, with the GIL re-held.
template <typename Operation>
auto ValueWithoutGil(Operation&& operation) {
  auto result = [&] {
    py::gil_scoped_release release;
    return std::forward<Operation>(operation)();
  }();
  return ValueOrThrow(std::move(result));
}

// Keeps Python references safe even when the final C++ owner is released by
// an external transport thread.
class PythonReferences {
 public:
  PythonReferences(py::handle loop, py::handle future,
                   std::shared_ptr<LoopCompletionQueue> queue);
  PythonReferences(const PythonReferences&) = delete;
  PythonReferences& operator=(const PythonReferences&) = delete;
  ~PythonReferences();

  [[nodiscard]] py::object loop() const;
  [[nodiscard]] py::object future() const;

  [[nodiscard]] const std::shared_ptr<LoopCompletionQueue>& queue()
      const noexcept {
    return queue_;
  }

  /**
   * Whether the calling thread is the one the loop runs on.
   *
   * Native work often finishes *on* the loop thread -- a store read or write
   * driven inline from a binding -- and a completion that lands there can
   * resolve its future directly rather than posting to the thread it is already
   * on, which would cost the awaiting coroutine an event-loop turn.
   */
  [[nodiscard]] bool OnLoopThread() const;
  void ClearWithGilHeld();

 private:
  PyObject* absl_nullable loop_ = nullptr;
  PyObject* absl_nullable future_ = nullptr;
  std::shared_ptr<LoopCompletionQueue> queue_;
  unsigned long loop_thread_ = 0;
};

py::object GetRunningLoop();
/// Returns the running asyncio loop, or an empty `py::object` if no loop is
/// running on the calling thread (clears the RuntimeError). Caller must hold
/// the GIL.
py::object TryGetRunningLoop();
/// Returns a lazy coroutine that calls @p factory on the target loop when
/// awaited (for coroutines created on a worker thread for
/// `asyncio.run_coroutine_threadsafe`). Caller must hold the GIL.
py::object MakeLazyAwaitable(py::object factory);

/// Whether the global Python SerializationRegistry currently has only built-in
/// codecs installed (no user-registered serializers, deserializers, or custom
/// type tags). Safe to read from any thread without holding the GIL.
bool IsGlobalRegistryBuiltinOnly() noexcept;
void SetGlobalRegistryBuiltinOnly(bool builtin_only) noexcept;

/// Creates a pooled C coroutine (`a11._native._FastCoroutine`, registered with
/// `collections.abc.Coroutine`) that resolves immediately to @p value without
/// allocating an `asyncio.Future` or touching the event loop. Caller must hold
/// the GIL.
py::object MakeFastCoroutineValue(py::handle value);
py::object MakeFastCoroutineValueSteal(PyObject* absl_nonnull value);
py::object MakeFastCoroutineError(const absl::Status& status);
py::object MakeFastCoroutineException(py::handle exception);
py::object MakeFastCoroutinePending(py::handle pending_future);
py::object MakeFastCoroutineStopAsyncIteration();

namespace future_internal {

struct NativeCancelObject {
  PyObject_HEAD void (*absl_nullable cancel_fn)(void* absl_nonnull);
  void (*absl_nullable destroy_fn)(void* absl_nonnull);
  alignas(void*) unsigned char storage[sizeof(std::shared_ptr<void>)];
};

NativeCancelObject* absl_nonnull AllocNativeCancelObject();

template <typename T>
py::object MakeNativeFutureCancel(const a11::Future<T>& future) {
  NativeCancelObject* obj = AllocNativeCancelObject();
  using StatePtr = std::shared_ptr<a11::internal::FutureState<T>>;
  static_assert(sizeof(StatePtr) <= sizeof(obj->storage));
  static_assert(alignof(StatePtr) <= alignof(void*));
  if (StatePtr state = future.PendingState(); state != nullptr) {
    ::new (static_cast<void*>(obj->storage)) StatePtr(std::move(state));
    obj->cancel_fn = [](void* raw) {
      (*static_cast<StatePtr*>(raw))->Cancel().IgnoreError();
    };
    obj->destroy_fn = [](void* raw) {
      std::destroy_at(static_cast<StatePtr*>(raw));
    };
  }
  return py::reinterpret_steal<py::object>(reinterpret_cast<PyObject*>(obj));
}

struct NativeCallCompletionObject {
  PyObject_HEAD vectorcallfunc absl_nullable vectorcall;
  void (*absl_nullable invoke_fn)(void* absl_nonnull, PyObject* absl_nonnull,
                                  PyObject* absl_nonnull);
  void (*absl_nullable destroy_fn)(void* absl_nonnull);
  alignas(void*) unsigned char storage[48];
};

NativeCallCompletionObject* absl_nonnull AllocNativeCallCompletionObject();

py::object CreateNativeFuture(py::handle loop, py::handle on_cancel);
py::object CreateNodeFlushingNativeFuture(py::handle loop, py::handle on_cancel,
                                          py::handle node);
py::object CreatePlainFuture(py::handle loop);
py::object CreateResolvedFutureOnRunningLoop(py::handle value);
py::object CreateFailedFutureOnRunningLoop(const absl::Status& status);
bool IsFutureDone(py::handle future);
void SetFutureResult(py::handle future, py::handle value);
void SetFutureException(py::handle future, py::handle exception);
py::object CreateNativeFutureFn();
py::object CompleteFutureFn();
py::object InvokeAsyncFn();

template <typename T>
py::object DefaultToPython(const T& value) {
  if constexpr (std::is_same_v<T, a11::Unit>) {
    return py::none();
  } else if constexpr (std::is_same_v<T, bool>) {
    return py::reinterpret_borrow<py::object>(value ? Py_True : Py_False);
  } else if constexpr (std::is_same_v<T, std::uint32_t> ||
                       std::is_same_v<T, std::uint64_t> ||
                       std::is_same_v<T, size_t>) {
    PyObject* obj =
        PyLong_FromUnsignedLongLong(static_cast<unsigned long long>(value));
    if (obj == nullptr) {
      throw py::error_already_set();
    }
    return py::reinterpret_steal<py::object>(obj);
  } else if constexpr (std::is_same_v<T, std::int32_t> ||
                       std::is_same_v<T, std::int64_t>) {
    PyObject* obj = PyLong_FromLongLong(static_cast<long long>(value));
    if (obj == nullptr) {
      throw py::error_already_set();
    }
    return py::reinterpret_steal<py::object>(obj);
  } else if constexpr (std::is_same_v<T, absl::Status>) {
    return StatusToPython(value);
  } else {
    return py::cast(value);
  }
}

template <typename T, typename Converter>
py::object CreateResolvedFuture(py::handle loop,
                                const absl::StatusOr<T>& result,
                                Converter& converter) {
  py::object resolved = CreatePlainFuture(loop);
  try {
    if (result.ok()) {
      py::object value = converter(*result);
      SetFutureResult(resolved, value);
    } else {
      py::object exception = StatusException(result.status());
      SetFutureException(resolved, exception);
    }
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  }
  return resolved;
}

template <typename T, typename Converter>
void CompleteFutureWithGilHeld(py::handle target,
                               const absl::StatusOr<T>& result,
                               Converter& converter) {
  if (!target || IsFutureDone(target)) {
    return;
  }
  try {
    if (result.ok()) {
      py::object value = converter(*result);
      SetFutureResult(target, value);
    } else {
      py::object exception = StatusException(result.status());
      SetFutureException(target, exception);
    }
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  }
}

template <typename T, typename Converter>
struct OnReadyFunctor {
  std::shared_ptr<PythonReferences> references;
  [[no_unique_address]] Converter converter;

  void operator()(const absl::StatusOr<T>& result) {
    if (InterpreterIsGoingAway()) {
      return;
    }
    if (references->OnLoopThread()) {
      // Resolve directly: the work finished on the loop's own thread, so an
      // await that follows in the same coroutine step sees a finished future
      // and never yields.
      py::gil_scoped_acquire acquire;
      DeferredPythonRefs::Drain();
      CompleteFutureWithGilHeld(references->future(), result, converter);
      references->ClearWithGilHeld();
      return;
    }
    if (const std::shared_ptr<LoopCompletionQueue>& loop_queue =
            references->queue();
        loop_queue != nullptr) {
      // Off-thread fast path: enqueue the C++ completion thunk without taking
      // the GIL. Only the 0 -> 1 queue transition wakes the loop once.
      loop_queue->Enqueue([references = std::move(references),
                           converter = std::move(converter),
                           result = result]() mutable {
        CompleteFutureWithGilHeld(references->future(), result, converter);
        references->ClearWithGilHeld();
      });
      return;
    }
    // Fallback for loops that do not support weak references.
    py::gil_scoped_acquire acquire;
    DeferredPythonRefs::Drain();
    try {
      py::object target = references->future();
      if (!IsFutureDone(target)) {
        py::object value = py::none();
        py::object exception = py::none();
        if (result.ok()) {
          value = converter(*result);
        } else {
          exception = StatusException(result.status());
        }
        references->loop().attr("call_soon_threadsafe")(
            CompleteFutureFn(), std::move(target), std::move(value),
            std::move(exception));
      }
    } catch (const py::error_already_set&) {
      PyErr_Clear();
    }
    references->ClearWithGilHeld();
  }
};

template <typename T, typename Converter>
py::object FutureToPythonPendingConverted(py::handle loop,
                                          a11::Future<T> future,
                                          Converter converter) {
  py::object on_cancel = MakeNativeFutureCancel(future);
  py::object py_future = CreateNativeFuture(loop, on_cancel);
  std::shared_ptr<LoopCompletionQueue> queue =
      LoopCompletionQueue::ForLoop(loop);
  auto references =
      std::make_shared<PythonReferences>(loop, py_future, std::move(queue));

  // Registration may park on the future's fiber-aware lock. Release the GIL
  // only for that handover; constructing the callable retains Python objects.
  OnReadyFunctor<T, Converter> on_ready{std::move(references),
                                        std::move(converter)};
  WithoutGil([&] { future.OnReady(std::move(on_ready)); });
  return py_future;
}

template <typename T, typename Converter>
py::object FutureToPythonNodeFlushingPendingConverted(py::handle loop,
                                                      py::handle node,
                                                      a11::Future<T> future,
                                                      Converter converter) {
  py::object on_cancel = MakeNativeFutureCancel(future);
  py::object py_future = CreateNodeFlushingNativeFuture(loop, on_cancel, node);
  std::shared_ptr<LoopCompletionQueue> queue =
      LoopCompletionQueue::ForLoop(loop);
  auto references =
      std::make_shared<PythonReferences>(loop, py_future, std::move(queue));

  OnReadyFunctor<T, Converter> on_ready{std::move(references),
                                        std::move(converter)};
  WithoutGil([&] { future.OnReady(std::move(on_ready)); });
  return py_future;
}

template <typename T>
struct SharedPromiseAbandonGuard {
  a11::SharedPromise<T> promise;

  explicit SharedPromiseAbandonGuard(a11::SharedPromise<T> p) noexcept
      : promise(std::move(p)) {}

  SharedPromiseAbandonGuard(const SharedPromiseAbandonGuard&) = delete;
  SharedPromiseAbandonGuard& operator=(const SharedPromiseAbandonGuard&) =
      delete;
  SharedPromiseAbandonGuard(SharedPromiseAbandonGuard&&) noexcept = default;
  SharedPromiseAbandonGuard& operator=(SharedPromiseAbandonGuard&&) noexcept =
      default;

  ~SharedPromiseAbandonGuard() {
    if (!promise.valid()) {
      return;
    }
    if (!InterpreterIsGoingAway() && PyGILState_Check() != 0) {
      WithoutGil([&] { promise.Abandon(); });
    } else {
      promise.Abandon();
    }
  }
};

}  // namespace future_internal

template <typename T, typename Converter>
py::object FutureToPythonConverted(a11::Future<T> future, Converter converter) {
  // Lock-free fast path for inline-ready and already-resolved futures: skips
  // releasing and reacquiring the GIL, avoids touching the fiber scheduler,
  // and hands back a plain resolved asyncio.Future in a single C++ call.
  if (const absl::StatusOr<T>* ready = future.TryGetReady(); ready != nullptr) {
    if (ready->ok()) {
      py::object value;
      try {
        value = converter(**ready);
      } catch (const py::error_already_set&) {
        PyErr_Clear();
        return future_internal::CreatePlainFuture(GetRunningLoop());
      }
      return future_internal::CreateResolvedFutureOnRunningLoop(value);
    }
    return future_internal::CreateFailedFutureOnRunningLoop(ready->status());
  }

  py::object loop = GetRunningLoop();
  return future_internal::FutureToPythonPendingConverted(
      loop, std::move(future), std::move(converter));
}

/// Returns the converted value directly (or raises StatusException) when
/// `future` is already ready; otherwise returns a `_NativeFuture` that the
/// caller must await. Avoids allocating an `asyncio.Future` inside Python
/// `async def` wrappers that immediately await and unwrap the result.
template <typename T, typename Converter>
py::object FutureOrValueToPythonConverted(a11::Future<T> future,
                                          Converter converter) {
  if (const absl::StatusOr<T>* ready = future.TryGetReady(); ready != nullptr) {
    if (ready->ok()) {
      return converter(**ready);
    }
    ThrowStatus(ready->status());
  }
  py::object loop = GetRunningLoop();
  return future_internal::FutureToPythonPendingConverted(
      loop, std::move(future), std::move(converter));
}

template <typename T>
py::object FutureOrValueToPython(a11::Future<T> future) {
  return FutureOrValueToPythonConverted(
      std::move(future), [](const T& value) -> py::object {
        return future_internal::DefaultToPython(value);
      });
}

// Wraps a converted future so its Python result type is part of the
// signature. @c PyPayload must match what @p converter actually returns.
template <typename PyPayload, typename T, typename Converter>
PyFuture<PyPayload> FutureToPythonAs(a11::Future<T> future,
                                     Converter converter) {
  return PyFuture<PyPayload>(
      FutureToPythonConverted(std::move(future), std::move(converter)));
}

template <typename T>
PyFuture<future_internal::PayloadType<T>> FutureToPython(
    a11::Future<T> future) {
  return FutureToPythonAs<future_internal::PayloadType<T>>(
      std::move(future), [](const T& value) -> py::object {
        return future_internal::DefaultToPython(value);
      });
}

/// Converts @p future into a pooled `_FastCoroutine` (registered as a
/// `collections.abc.Coroutine`). When @p future is already ready, skips
/// `get_running_loop()` and `_asyncio.Future` allocation completely.
template <typename T, typename Converter>
PyAwaitable<future_internal::PayloadType<T>> FutureToFastCoroutineConverted(
    a11::Future<T> future, Converter converter) {
  if (const absl::StatusOr<T>* ready = future.TryGetReady(); ready != nullptr) {
    if (ready->ok()) {
      py::object value = converter(**ready);
      return PyAwaitable<future_internal::PayloadType<T>>(
          MakeFastCoroutineValue(value));
    }
    return PyAwaitable<future_internal::PayloadType<T>>(
        MakeFastCoroutineError(ready->status()));
  }
  py::object loop = TryGetRunningLoop();
  if (!loop) {
    return PyAwaitable<future_internal::PayloadType<T>>(MakeLazyAwaitable(
        py::cpp_function([future = std::move(future),
                          converter = std::move(converter)]() mutable {
          return FutureToPythonConverted(std::move(future),
                                         std::move(converter));
        })));
  }
  py::object py_future = future_internal::FutureToPythonPendingConverted(
      loop, std::move(future), std::move(converter));
  return PyAwaitable<future_internal::PayloadType<T>>(
      MakeFastCoroutinePending(py_future));
}

template <typename T>
PyAwaitable<future_internal::PayloadType<T>> FutureToFastCoroutine(
    a11::Future<T> future) {
  return FutureToFastCoroutineConverted(
      std::move(future), [](const T& value) -> py::object {
        return future_internal::DefaultToPython(value);
      });
}

template <typename T>
a11::Future<T> PythonAwaitableToFuture(const std::shared_ptr<PythonLoop>& loop,
                                       const py::object& awaitable) {
  a11::SharedPromise<T> promise;
  a11::Future<T> future = promise.future();
  // Declare completion outside the try block so a Schedule() failure cannot
  // destroy the closure and abandon the promise before schedule_error is set.
  py::object completion;
  absl::Status schedule_error;
  std::shared_ptr<PythonLoop::Cancellation> cancellation;
  try {
    completion =
        py::cpp_function([guard = future_internal::SharedPromiseAbandonGuard<T>(
                              promise)](const py::object& completed) mutable {
          a11::SharedPromise<T> local = std::move(guard.promise);
          if constexpr (std::is_same_v<T, a11::Unit>) {
            absl::Status status;
            try {
              py::object value = completed.attr("result")();
              if (!value.is_none()) {
                status = absl::InvalidArgumentError(
                    "Python async callback must return None");
              }
            } catch (py::error_already_set& error) {
              status = StatusFromPythonException(error);
            } catch (const std::exception& error) {
              status = absl::InvalidArgumentError(error.what());
            } catch (...) {
              status = absl::UnknownError(
                  "Converting a Python async result raised an exception");
            }
            WithoutGil([&] {
              a11::ResolveTask(&local, std::move(status)).IgnoreError();
            });
          } else {
            absl::StatusOr<T> outcome;
            const auto assign_error = [&outcome](absl::Status status) {
              if (status.ok()) {
                status = absl::UnknownError("Python async callback failed");
              }
              outcome.AssignStatus(std::move(status));
            };
            try {
              py::object value = completed.attr("result")();
              if constexpr (std::is_same_v<T, absl::Status>) {
                outcome.emplace(StatusFromPython(value));
              } else {
                outcome.emplace(value.cast<T>());
              }
            } catch (py::error_already_set& error) {
              assign_error(StatusFromPythonException(error));
            } catch (const std::exception& error) {
              assign_error(absl::InvalidArgumentError(error.what()));
            } catch (...) {
              assign_error(absl::UnknownError(
                  "Converting a Python async result raised an exception"));
            }
            WithoutGil(
                [&] { local.SetResult(std::move(outcome)).IgnoreError(); });
          }
        });
    absl::StatusOr<std::shared_ptr<PythonLoop::Cancellation>> scheduled =
        loop->Schedule(awaitable, completion);
    if (!scheduled.ok()) {
      schedule_error = std::move(scheduled).status();
    } else {
      cancellation = std::move(*scheduled);
    }
  } catch (py::error_already_set& error) {
    schedule_error = StatusFromPythonException(error);
    if (schedule_error.ok()) {
      schedule_error = absl::UnknownError(
          "Scheduling a Python awaitable raised an exception");
    }
  } catch (const std::exception& error) {
    schedule_error = absl::UnknownError(error.what());
  } catch (...) {
    schedule_error =
        absl::UnknownError("Scheduling a Python awaitable raised an exception");
  }
  if (!schedule_error.ok()) {
    WithoutGil(
        [&] { promise.SetStatus(std::move(schedule_error)).IgnoreError(); });
  } else if (cancellation != nullptr) {
    WithoutGil([&] {
      promise
          .SetCancellationCallback(
              [cancel = std::move(cancellation)] { cancel->Cancel(); })
          .IgnoreError();
    });
  }
  return future;
}

template <typename T, typename... Args>
a11::Future<T> CallPythonAsync(const std::shared_ptr<PythonLoop>& loop,
                               const py::function& function, Args&&... args) {
  py::gil_scoped_acquire acquire;
  // The GIL is held here, so this is a safe and frequent place to release
  // whatever native destructors could not.
  DeferredPythonRefs::Drain();
  a11::SharedPromise<T> promise;
  a11::Future<T> future = promise.future();
  // Declare completion outside the try block so a scheduling failure cannot
  // destroy the closure and abandon the promise before schedule_error is set.
  py::object completion;
  absl::Status schedule_error;
  std::shared_ptr<PythonLoop::Cancellation> cancellation;
  try {
    py::tuple args_tuple = py::make_tuple(std::forward<Args>(args)...);
    std::shared_ptr<PythonLoop::Cancellation> cancel_handle =
        loop->MakeCancellation();

    struct CompletionPayload {
      future_internal::SharedPromiseAbandonGuard<T> guard;
      std::shared_ptr<PythonLoop::Cancellation> cancel_handle;
    };

    future_internal::NativeCallCompletionObject* comp_obj =
        future_internal::AllocNativeCallCompletionObject();
    static_assert(sizeof(CompletionPayload) <= sizeof(comp_obj->storage));
    static_assert(alignof(CompletionPayload) <= alignof(void*));
    ::new (static_cast<void*>(comp_obj->storage)) CompletionPayload{
        future_internal::SharedPromiseAbandonGuard<T>(promise), cancel_handle};
    comp_obj->invoke_fn = [](void* raw, PyObject* raw_value,
                             PyObject* raw_exc) {
      auto* payload = static_cast<CompletionPayload*>(raw);
      payload->cancel_handle->ClearWithGilHeld();
      a11::SharedPromise<T> local = std::move(payload->guard.promise);
      const py::handle value(raw_value);
      const py::handle exc(raw_exc);
      if (!exc.is_none()) {
        absl::Status status = StatusFromPythonExceptionObject(exc);
        WithoutGil([&] {
          if constexpr (std::is_same_v<T, a11::Unit>) {
            a11::ResolveTask(&local, std::move(status)).IgnoreError();
          } else {
            local.SetStatus(std::move(status)).IgnoreError();
          }
        });
        return;
      }
      if constexpr (std::is_same_v<T, a11::Unit>) {
        absl::Status status;
        if (!value.is_none()) {
          status = absl::InvalidArgumentError(
              "Python async callback must return None");
        }
        WithoutGil(
            [&] { a11::ResolveTask(&local, std::move(status)).IgnoreError(); });
      } else {
        absl::StatusOr<T> outcome;
        const auto assign_error = [&outcome](absl::Status status) {
          if (status.ok()) {
            status = absl::UnknownError("Python async callback failed");
          }
          outcome.AssignStatus(std::move(status));
        };
        try {
          if constexpr (std::is_same_v<T, absl::Status>) {
            outcome.emplace(StatusFromPython(value));
          } else {
            outcome.emplace(value.cast<T>());
          }
        } catch (py::error_already_set& error) {
          assign_error(StatusFromPythonException(error));
        } catch (const std::exception& error) {
          assign_error(absl::InvalidArgumentError(error.what()));
        } catch (...) {
          assign_error(absl::UnknownError(
              "Converting a Python async result raised an exception"));
        }
        WithoutGil([&] { local.SetResult(std::move(outcome)).IgnoreError(); });
      }
    };
    comp_obj->destroy_fn = [](void* raw) {
      std::destroy_at(static_cast<CompletionPayload*>(raw));
    };
    completion = py::reinterpret_steal<py::object>(
        reinterpret_cast<PyObject*>(comp_obj));
    absl::Status scheduled =
        loop->ScheduleCall(function, args_tuple, completion, cancel_handle);
    if (!scheduled.ok()) {
      schedule_error = std::move(scheduled);
    } else {
      cancellation = std::move(cancel_handle);
    }
  } catch (py::error_already_set& error) {
    schedule_error = StatusFromPythonException(error);
    if (schedule_error.ok()) {
      schedule_error =
          absl::UnknownError("Calling a Python override raised an exception");
    }
  } catch (const std::exception& error) {
    schedule_error = absl::UnknownError(error.what());
  } catch (...) {
    schedule_error =
        absl::UnknownError("Calling a Python override raised an exception");
  }
  if (!schedule_error.ok()) {
    WithoutGil(
        [&] { promise.SetStatus(std::move(schedule_error)).IgnoreError(); });
  } else if (cancellation != nullptr) {
    WithoutGil([&] {
      promise
          .SetCancellationCallback(
              [cancel = std::move(cancellation)] { cancel->Cancel(); })
          .IgnoreError();
    });
  }
  return future;
}

/**
 * Owns an asynchronous Python callback and the asyncio loop it was created on.
 * Native fibers and transport threads may call it safely; invocation and
 * awaiting are marshalled to the captured loop and surfaced as an A11 Task.
 */
class AsyncPythonCallback {
 public:
  static absl::StatusOr<std::shared_ptr<AsyncPythonCallback>> Create(
      const py::object& callable);

  AsyncPythonCallback(const AsyncPythonCallback&) = delete;
  AsyncPythonCallback& operator=(const AsyncPythonCallback&) = delete;
  ~AsyncPythonCallback();

  template <typename... Args>
  [[nodiscard]] a11::Task Call(Args&&... args) const {
    py::gil_scoped_acquire acquire;
    auto function = py::reinterpret_borrow<py::function>(callable_);
    return CallPythonAsync<a11::Unit>(loop_, function,
                                      std::forward<Args>(args)...);
  }

 private:
  AsyncPythonCallback(PyObject* absl_nonnull callable,
                      std::shared_ptr<PythonLoop> loop)
      : callable_(callable), loop_(std::move(loop)) {}

  PyObject* absl_nullable callable_ = nullptr;
  std::shared_ptr<PythonLoop> loop_;
};

template <typename T>
absl::StatusOr<T> DataFromPython(const py::handle& value) {
  try {
    auto packed = value.attr("to_msgpack")().cast<py::bytes>();
    std::string bytes = packed;
    return T::FromMsgpack(bytes);
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  } catch (...) {
    return absl::InvalidArgumentError(
        "Converting an A11 Python data object raised an exception");
  }
}

template <typename T>
py::handle DataToPython(const T& value, const char* absl_nonnull class_name) {
  py::gil_scoped_acquire acquire;
  absl::StatusOr<std::string> packed = value.ToMsgpack();
  if (!packed.ok()) {
    ThrowStatus(packed.status());
  }
  py::object cls = DataTypesModule().attr(class_name);
  return cls.attr("from_msgpack")(py::bytes(*packed)).release();
}

}  // namespace a11::python

PYBIND11_NAMESPACE_BEGIN(PYBIND11_NAMESPACE)
PYBIND11_NAMESPACE_BEGIN(detail)

// Renders PyFuture<T> as ``asyncio.Future[T]`` in generated signatures.
template <typename T>
struct handle_type_name<a11::python::PyFuture<T>> {
  static constexpr auto name =
      const_name("asyncio.Future[") + make_caster<T>::name + const_name("]");
};

template <typename T>
struct handle_type_name<a11::python::PyAwaitable<T>> {
  static constexpr auto name = const_name("collections.abc.Awaitable[") +
                               make_caster<T>::name + const_name("]");
};

template <>
struct handle_type_name<a11::python::PyAnyObject> {
  static constexpr auto name = const_name("object");
};

template <typename T>
struct handle_type_name<a11::python::PyLike<T>> {
  static constexpr auto name = make_caster<T>::name;
};

template <typename K, typename V>
struct handle_type_name<a11::python::PyMapping<K, V>> {
  static constexpr auto name = const_name("collections.abc.Mapping[") +
                               make_caster<K>::name + const_name(", ") +
                               make_caster<V>::name + const_name("]");
};

template <>
struct handle_type_name<a11::python::PyStatusCode> {
  static constexpr auto name = const_name("a11.status.StatusCode");
};

PYBIND11_NAMESPACE_END(detail)
PYBIND11_NAMESPACE_END(PYBIND11_NAMESPACE)

#endif  // A11_PYTHON_INTEROP_H_
