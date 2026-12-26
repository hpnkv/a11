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

/**
 * @file
 * @brief A11's unit of work: the Action and its supporting types.
 *
 * An a11::actions::Action is a named, schema-described operation with typed
 * input and output ports -- each an a11::nodes::AsyncNode -- and a handler
 * that runs asynchronously, streaming results into its outputs as they are
 * produced. Actions compose: a handler can create nested actions (MakeNested)
 * and run or call them. An action can run locally against in-process nodes
 * (Run / run-in-background) or be dispatched across an a11::net::WireStream to
 * a peer that executes it (Call). The various @c Bind* methods wire an action
 * up to the collaborators it needs -- a handler, node map, stream, registry
 * and session.
 */

#ifndef A11_ACTIONS_ACTION_H_
#define A11_ACTIONS_ACTION_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_format.h>
#include <absl/time/time.h>

#include "a11/actions/log.h"
#include "a11/actions/schema.h"
#include "a11/actions/stream_reference.h"
#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/semaphore.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/obs/span.h"
#include "thread/boost_primitives.h"
#include "thread/internal/spinlock.h"

namespace a11::net {
class WireStream;
}  // namespace a11::net

namespace a11::nodes {
class AsyncNode;
class NodeMap;
}  // namespace a11::nodes

namespace a11::service {
class Session;
}  // namespace a11::service

namespace a11::actions {

class Action;
class ActionRegistry;
class ReferenceMirrorRegistry;
struct VerifiedAuthorization;

/** @brief Default cap on concurrently running nested actions. */
inline constexpr size_t kDefaultMaxConcurrentNestedActions = 64;

/**
 * @brief Asynchronous action handler: runs the action, returns an awaitable.
 */
using ActionHandler = std::function<a11::Task(std::shared_ptr<Action>)>;
/** @brief Synchronous action handler returning a completion status. */
using SyncActionHandler = std::function<absl::Status(std::shared_ptr<Action>)>;
/** @brief Callback invoked when an action is cancelled. */
using OnActionCancelled = std::function<absl::Status(std::shared_ptr<Action>)>;

/** @brief Adapts a synchronous handler into an asynchronous ActionHandler. */
ActionHandler MakeAsyncActionHandler(SyncActionHandler handler);

/**
 * @brief Cancellation-aware counting semaphore for nested-action concurrency.
 *
 * Bounds how many nested actions a root (or its descendants) may run at once;
 * Acquire blocks until a slot is free and unblocks if the owning action is
 * cancelled.
 */
class ActionLimiter final : public a11::Factory<ActionLimiter> {
  friend class a11::Factory<ActionLimiter>;

 public:
  using a11::Factory<ActionLimiter>::CreateUnique;
  using a11::Factory<ActionLimiter>::CreateShared;

  /** @brief Creates a limiter admitting at most @p maximum holders. */
  static absl::StatusOr<std::shared_ptr<ActionLimiter>> Create(size_t maximum);
  /** @brief Acquires a slot if one is immediately available. */
  bool TryAcquire();
  /** @brief Acquires a slot, blocking until one is free or cancelled. */
  absl::Status Acquire();
  /** @brief Releases a previously acquired slot. */
  void Release();

  /** @brief Acquires an RAII permit if one is immediately available. */
  [[nodiscard]] std::optional<a11::Semaphore::Permit> TryAcquirePermit();
  /** @brief Acquires an RAII permit, blocking until free, cancelled, or
   *   @p deadline expires. */
  absl::StatusOr<a11::Semaphore::Permit> AcquirePermit(
      absl::Time deadline = absl::InfiniteFuture(),
      a11::CancellationToken cancel = {});

  /** @brief Accesses the underlying fair counting semaphore. */
  [[nodiscard]] a11::Semaphore* absl_nonnull semaphore() noexcept {
    return &semaphore_;
  }

  [[nodiscard]] const a11::Semaphore* absl_nonnull semaphore() const noexcept {
    return &semaphore_;
  }

 private:
  explicit ActionLimiter(size_t maximum);
  absl::Status Initialize();

  a11::Semaphore semaphore_;
  thread::Mutex legacy_permits_mu_;
  absl::InlinedVector<a11::Semaphore::Permit, 4> legacy_permits_
      ABSL_GUARDED_BY(legacy_permits_mu_);
};

/**
 * @brief A11's unit of work: a schema-described, asynchronously run operation.
 *
 * An action pairs an a11::actions::ActionSchema with a handler and a set of
 * typed input/output ports (each an a11::nodes::AsyncNode). Running the action
 * invokes its handler, which reads from the inputs and streams into the
 * outputs. The same action can either run locally (Run) or be dispatched to a
 * peer over a bound a11::net::WireStream (Call). Actions are always held by
 * @c std::shared_ptr and compose recursively via MakeNested.
 */
class Action final : public std::enable_shared_from_this<Action>,
                     public a11::Factory<Action> {
  friend class a11::Factory<Action>;

 public:
  using a11::Factory<Action>::CreateShared;

  /**
   * @brief Creates an action.
   * @param schema Schema describing ports, headers and outputs.
   * @param action_id Instance id; generated when empty.
   * @param handler Handler run by Run/Call; may be bound later.
   * @param node_map Node map backing the action's ports.
   * @param stream Optional wire stream enabling remote Call.
   * @param session Optional owning session.
   * @param registry Optional registry used to resolve nested actions.
   * @param max_concurrent_nested_actions Cap on concurrent nested actions.
   * @return The new action, or an error when the schema is invalid.
   */
  static absl::StatusOr<std::shared_ptr<Action>> Create(
      ActionSchema schema, std::string action_id = {},
      ActionHandler handler = {},
      std::shared_ptr<nodes::NodeMap> node_map = nullptr,
      std::shared_ptr<net::WireStream> stream = nullptr,
      std::shared_ptr<service::Session> session = nullptr,
      std::shared_ptr<ActionRegistry> registry = nullptr,
      size_t max_concurrent_nested_actions =
          kDefaultMaxConcurrentNestedActions);

  /**
   * @brief Derives the node id for port @p node_name of action @p action_id.
   */
  static absl::StatusOr<std::string> MakeNodeId(std::string_view action_id,
                                                std::string_view node_name);

  /** @brief Returns this action's instance id. */
  [[nodiscard]] std::string GetId() const;
  /// Actual in-process execution parent; supplied correlation IDs grant none.
  [[nodiscard]] std::shared_ptr<Action> GetParent() const;
  /** @brief Sets this action's instance id. */
  absl::Status SetId(std::string action_id);
  /** @brief Returns this action's schema. */
  [[nodiscard]] ActionSchema GetSchema() const;
  /** @brief Returns a shared immutable handle to this action's schema. */
  [[nodiscard]] std::shared_ptr<const ActionSchema> GetSharedSchema() const;
  /** @brief Replaces this action's schema (validated). */
  absl::Status SetSchema(ActionSchema schema);
  /** @brief Binds the handler invoked when the action runs. */
  absl::Status BindHandler(ActionHandler handler);
  /** @brief Returns the currently bound handler. */
  [[nodiscard]] ActionHandler GetHandler() const;
  /** @brief Whether a handler is bound. */
  [[nodiscard]] bool HasHandler() const;

  /** @brief Returns the action's current settings. */
  [[nodiscard]] ActionSettings GetSettings() const;
  /** @brief Replaces the action's settings. */
  absl::Status SetSettings(ActionSettings settings);
  /** @brief Sets whether input port streams are bound by default. */
  absl::Status BindStreamsOnInputsByDefault(bool bind);
  /** @brief Sets whether output port streams are bound by default. */
  absl::Status BindStreamsOnOutputsByDefault(bool bind);
  /** @brief Releases input bindings after local or remote execution completes.
   * Remote mirrors remain bound until their backing writers close. Retained
   * AsyncNode references remain readable after removal from the map.
   */
  absl::Status ClearInputsAfterRun(bool clear = true);
  /** @brief Releases output bindings after local or remote execution completes.
   * A locally cancelled call retains its bindings until the peer completes.
   */
  absl::Status ClearOutputsAfterRun(bool clear = true);

  /** @brief Binds the node map that backs this action's ports. */
  absl::Status BindNodeMap(std::shared_ptr<nodes::NodeMap> node_map);
  /** @brief Returns the bound node map. */
  [[nodiscard]] std::shared_ptr<nodes::NodeMap> GetNodeMap() const;
  /** @brief Binds the wire stream used to dispatch the action remotely.
   * A locally cancelled call repeats its cancellation on the replacement
   * stream without rebinding payload mirrors. The caller must verify that
   * the replacement belongs to the same logical Session.
   */
  absl::Status BindStream(std::shared_ptr<net::WireStream> stream);
  /** @brief Returns the bound wire stream. */
  [[nodiscard]] std::shared_ptr<net::WireStream> GetStream() const;
  /** @brief Binds the registry used to resolve nested actions by name. */
  absl::Status BindRegistry(std::shared_ptr<ActionRegistry> registry);
  /** @brief Returns the bound registry. */
  [[nodiscard]] std::shared_ptr<ActionRegistry> GetRegistry() const;
  /** @brief Binds the owning session. */
  absl::Status BindSession(const std::shared_ptr<service::Session>& session);
  /** @brief Returns the owning session, if any. */
  [[nodiscard]] std::shared_ptr<service::Session> GetSession() const;
  /** @brief Binds identity and authority already verified for this action. */
  absl::Status BindVerifiedAuthorization(
      std::shared_ptr<const VerifiedAuthorization> authorization);
  /** @brief Returns the verified authorization bound to this action. */
  [[nodiscard]] std::shared_ptr<const VerifiedAuthorization>
  GetVerifiedAuthorization() const;

  /** @brief Returns the port node with raw id @p node_id. */
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> GetNode(
      std::string node_id);
  /**
   * @brief Returns the input port node named @p name.
   * @param name Input port name from the schema.
   * @param bind_stream Override for whether the node's stream is bound.
   * @return The port's node, or an error when @p name is not an input.
   */
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> GetInput(
      std::string_view name, std::optional<bool> bind_stream = std::nullopt);
  /**
   * Whether an input has a producer binding. Required local inputs are
   * supplied; optional local inputs are supplied by GetInput before Run/Call.
   * Incoming actions preserve exactly the input bindings in their message.
   * Reading an input in a running handler does not change this fact.
   */
  absl::StatusOr<bool> InputWasSupplied(std::string_view name) const;
  /**
   * @brief Returns the output port node named @p name.
   * @param name Output port name from the schema.
   * @param bind_stream Override for whether the node's stream is bound.
   * @return The port's node, or an error when @p name is not an output.
   */
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> GetOutput(
      std::string_view name, std::optional<bool> bind_stream = std::nullopt);
  /** @brief Returns the input or output port node named @p name. */
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> GetPort(
      std::string_view name);
  /** @brief Whether the schema declares a port named @p name. */
  [[nodiscard]] bool ContainsPort(std::string_view name) const;

  /**
   * @brief Logs @p value on the reserved ::kActionLogOutput port.
   *
   * The object is converted into a ::a11::data::Chunk similar to
   * ::a11::nodes::AsyncNode::Put, mapping string types (@c std::string,
   * @c std::string_view, string literals, and @c const @c char*) to
   * ::a11::data::kTextMimetype. @p options carries the
   * level, the media type, the channel, the source location and any extra
   * metadata; see a11::actions::LogOptions. The chunk's timestamp is always
   * set.
   *
   * Only a running handler may log. Logging before Run, from the calling side
   * of a Call, or after a cancellation that beat the start returns
   * @c FailedPrecondition -- the log would have nowhere to go and no reader to
   * close it. Nothing else about logging can fail the action: once the chunk is
   * built, a transport or lifecycle failure is reported through the sink rather
   * than returned, so an action never fails because it narrated itself.
   *
   * Where the log goes: an unclaimed nested action forwards it through its
   * parent's log, while an unclaimed root action reports it to the process's
   * a11::actions::ActionLogSink and also to an attached peer. A local consumer
   * that claimed the port with GetLogNode receives it there instead. Nobody
   * has to close the port; the action closes it with its other outputs.
   *
   * @param value Object to log.
   * @param options Level, media type, channel, location and extra metadata.
   * @return OK once the log has been reported, or an error when the action is
   *         not running or @p value cannot be serialized.
   */
  template <typename T>
  absl::Status Log(const T& value, const LogOptions& options = {});
  /**
   * @brief Logs an already-built chunk, keeping its mimetype and data.
   *
   * LogOptions::mimetype must be empty here: the chunk already says what it is,
   * and two answers to that question is a bug rather than a precedence rule.
   */
  absl::Status Log(data::Chunk chunk, const LogOptions& options = {});
  /**
   * @brief Logs a formatted string, as ::absl::StrFormat would format it.
   *
   * @code
   *   action->Logf("read %d of %d pages", done, total);
   *   action->LogfWith({.level = "warning", .channel = "fetch"},
   *                    "retrying %s", url);
   * @endcode
   *
   * The format is checked at compile time, so it must be a literal or an
   * ::absl::ParsedFormat; to log a string computed at runtime, use Log.
   */
  template <typename... Args>
  absl::Status Logf(const absl::FormatSpec<Args...>& format,
                    const Args&... args);
  /**
   * @brief Logs a formatted string with explicit options.
   *
   * A second name rather than a leading-LogOptions overload of Logf, because
   * ::absl::FormatSpec has a catch-all constructor to diagnose a non-constexpr
   * format: it makes @c Logf(options, ...) match both overloads, one better in
   * its first argument and the other in its second, which is ambiguous. Keeping
   * the format spec a direct parameter is what keeps the format checked at
   * compile time, so the name gives way rather than the checking.
   */
  template <typename... Args>
  absl::Status LogfWith(const LogOptions& options,
                        const absl::FormatSpec<Args...>& format,
                        const Args&... args);
  /**
   * @brief Returns the log port's node, claiming it for this consumer.
   *
   * Claiming suppresses default forwarding and the process sink for this
   * action, so a consumer that presents the logs itself does not also have them
   * reported twice. Claim before the action runs: logs written earlier have
   * already followed the default route.
   *
   * The node's stream is not bound: on the calling side, binding an output
   * would echo received fragments back to the peer.
   */
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> GetLogNode();

  /// Return references to auxiliary streams produced by this action subtree.
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> GetStreamSourcesNode(
      bool request_payload = true);

  /// Publish references of @p purpose on a declared output @p port.
  absl::Status ExposeStreamSources(std::string port, std::string purpose);

  /// Create an owned auxiliary stream and publish its JSON reference.
  /// References contain producer_id, parent_producer_id, node, purpose,
  /// and source. Each producer id is unique within an accounting scope.
  absl::StatusOr<StreamReference> RegisterStream(
      std::string purpose, data::Chunk source, std::string producer_id = {},
      std::string parent_producer_id = {});

  /**
   * @brief Returns the wire ::a11::data::ActionMessage describing this action.
   */
  [[nodiscard]] data::ActionMessage GetActionMessage() const;
  /** @brief Binds this action's ports to the nodes named in @p message. */
  absl::Status MapPortsFromMessage(const data::ActionMessage& message);

  /** @brief Returns a copy of all headers. */
  [[nodiscard]] data::ByteMap Headers() const;
  /** @brief Returns header @p name, or nullopt when absent. */
  absl::StatusOr<std::optional<data::Bytes>> GetHeader(
      std::string_view name) const;
  /** @brief Whether header @p name is set. */
  [[nodiscard]] bool HasHeader(std::string_view name) const;
  /** @brief Sets header @p name to @p value. */
  absl::Status SetHeader(std::string_view name, data::Bytes value);
  /** @brief Removes header @p name. */
  absl::Status RemoveHeader(std::string_view name);
  /** @brief Copies header @p name from this action onto @p target. */
  absl::Status ForwardHeader(const std::shared_ptr<Action>& target,
                             std::string_view name) const;
  /** @brief Copies all headers starting with @p prefix onto @p target. */
  absl::Status ForwardHeadersWithPrefix(
      const std::shared_ptr<Action>& target,
      std::string_view prefix = kActionHeaderPrefix) const;

  /**
   * @brief Creates a nested action from a schema, parented to this action.
   *
   * The child always receives a new action id and therefore new derived port
   * ids. With @p propagate_io it shares this action's NodeMap, stream, and
   * Session; it does not copy this action's port mappings. Registry and nested
   * concurrency context are inherited in either mode. Unclaimed child logs
   * forward through this action by default.
   *
   * @param schema Schema for the nested action.
   * @param propagate_io Share this action's NodeMap, stream, and Session.
   * @param forward_headers Copy this action's framework headers to the child.
   * @return The nested action.
   */
  absl::StatusOr<std::shared_ptr<Action>> MakeNested(
      const ActionSchema& schema, bool propagate_io = true,
      bool forward_headers = true);
  /**
   * @brief Creates a nested action by name from the bound registry.
   *
   * The child has its own id and port ids. With @p propagate_io it shares this
   * action's NodeMap, stream, and Session, but not its port mappings.
   *
   * @param action_name Registered action to instantiate.
   * @param propagate_io Share this action's NodeMap, stream, and Session.
   * @param forward_headers Copy this action's framework headers to the child.
   * @return The nested action, or NotFound when @p action_name is unknown.
   */
  absl::StatusOr<std::shared_ptr<Action>> MakeNested(
      std::string_view action_name, bool propagate_io = true,
      bool forward_headers = true);
  /**
   * @brief Creates a nested action sharing an immutable schema and optional
   *   pre-guarded handler without copying either.
   */
  absl::StatusOr<std::shared_ptr<Action>> MakeNestedShared(
      std::shared_ptr<const ActionSchema> schema,
      std::shared_ptr<const ActionHandler> handler = nullptr,
      bool propagate_io = true, bool forward_headers = true);

  /**
   * @brief Runs the action's handler locally.
   *
   * Starts the handler and returns the action immediately; use Wait or the
   * completion status to observe the outcome. (The Python binding also exposes
   * this as @c run_in_background.)
   *
   * @return This action, or an error when it cannot be started.
   */
  absl::StatusOr<std::shared_ptr<Action>> Run();
  /**
   * @brief Dispatches the action to a peer over the bound wire stream.
   * @param wire_headers Extra headers to send with the dispatch.
   * @return An awaitable resolving to this action once the local transport
   *   accepts the dispatch. WaitForDispatch observes the peer's admission.
   */
  a11::Future<std::shared_ptr<Action>> Call(data::ByteMap wire_headers = {});
  /**
   * @brief Awaits acceptance of a remote dispatch.
   * @param timeout Maximum time to wait.
   * @return An awaitable resolving to the dispatch status.
   */
  a11::Future<absl::Status> WaitForDispatch(
      absl::Duration timeout = absl::InfiniteDuration());
  /**
   * @brief Awaits completion of the action.
   * @param timeout Maximum time to wait.
   * @return An awaitable resolving to this action when it finishes (or fails
   *         with the action's error status).
   */
  a11::Future<std::shared_ptr<Action>> Wait(
      absl::Duration timeout = absl::InfiniteDuration());
  /**
   * @brief Joins execution cleanup before the caller releases its port nodes.
   *
   * A canceled Call's Wait() completes promptly. Cleanup additionally waits
   * for peer completion or a terminal Session and local cancellation output
   * finalization. Explicit Session::AbandonCallAfterStreamDone instead joins
   * only local finalization; remote execution/outcome remains unknown. Action
   * failure is separate from this successful cleanup.
   */
  a11::Task WaitForCleanup(absl::Duration timeout = absl::InfiniteDuration());
  /** @brief Requests cancellation of the action (local or remote). */
  absl::Status Cancel();
  /** @brief Registers a callback invoked when the action is cancelled. */
  absl::Status SetOnCancelled(OnActionCancelled callback);

  /**
   * @brief This action's trace id as lowercase hex.
   *
   * Empty when the action is not traced (no OTel context / tracing not
   * configured). Valid once the action has started and until it finishes.
   */
  [[nodiscard]] std::string TraceId() const;
  /** @brief This action's span id as lowercase hex, or empty when untraced. */
  [[nodiscard]] std::string SpanId() const;

  /**
   * @brief Sets a string attribute on this action's span.
   *
   * No-op when the action is not traced. Intended to be called from the
   * handler while the span is active (e.g. langfuse.observation.input /
   * .output).
   */
  void SetSpanAttribute(std::string_view key, std::string_view value);
  /** @brief Sets an integer attribute on this action's span. */
  void SetSpanAttribute(std::string_view key, std::int64_t value);
  /** @brief Sets a boolean attribute on this action's span. */
  void SetSpanAttribute(std::string_view key, bool value);
  /** @brief Sets a floating-point attribute on this action's span. */
  void SetSpanAttribute(std::string_view key, double value);
  /** @brief Overrides the display name of this action's span. */
  void SetSpanName(std::string_view name);
  /**
   * @brief Sets the span status explicitly.
   *
   * Suppresses the automatic status the framework would otherwise record from
   * the action's completion status.
   */
  void SetSpanStatus(obs::SpanStatus status, std::string_view description = {});

  /** @brief Whether the action has finished (successfully or not). */
  [[nodiscard]] bool IsDone() const;
  /** @brief Whether the action has been started with Run. */
  [[nodiscard]] bool HasBeenRun() const;
  /** @brief Whether the action has been dispatched with Call. */
  [[nodiscard]] bool HasBeenCalled() const;
  /** @brief Whether cancellation has been requested/applied. */
  [[nodiscard]] bool Cancelled() const;
  /** @brief The action's completion status (OK while still running). */
  [[nodiscard]] absl::Status GetStatus() const;
  /**
   * @brief The remote dispatch status, or nullopt when not (yet) dispatched.
   */
  [[nodiscard]] std::optional<absl::Status> GetDispatchStatus() const;

 private:
  enum class InitMode { kValidated };
  enum class Mode : std::uint8_t {
    kNone = 0,
    kRun = 1,
    kCall = 2,
    kCancelled = 3
  };

  struct PortOverrides {
    absl::flat_hash_map<std::string, std::string> inputs;
    absl::flat_hash_map<std::string, std::string> outputs;
  };

  struct StreamState {
    bool reader_requested = false;
    absl::flat_hash_set<std::string> direct_ids;
    absl::flat_hash_map<std::string, std::string> source_ports;
    absl::flat_hash_map<std::string, std::shared_ptr<const StreamReference>>
        references;
    absl::flat_hash_set<std::string> owned_ids;
  };

  struct DispatchState {
    enum class SendPhase : std::uint8_t {
      kPreparing = 0,
      kSending = 1,
      kSent = 2,
      kAborted = 3,
    };

    DispatchState() : future(promise.future()) {}

    std::optional<absl::Status> status;
    a11::Promise<a11::Unit> promise;
    a11::Task future;
    SendPhase send_phase = SendPhase::kPreparing;
    bool peer_finished = false;
    bool cancellation_pending = false;
    bool deferred_remote_cancel = false;
    std::optional<a11::Promise<a11::Unit>> cleanup;
  };

  struct CoalesceState {
    std::thread::id thread_id;
    const void* absl_nullable fiber = nullptr;
    std::shared_ptr<net::WireStream> stream;
    size_t max_message_size = 0;
    absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2>
        deferred_output_stream_binds;
    bool finish_ready = false;
    data::WireMessage reply;
    std::optional<absl::Status> deferred_finish_status;
  };

  struct ColdState {
    data::ByteMap headers;
    std::shared_ptr<const VerifiedAuthorization> verified_authorization;
    std::shared_ptr<ReferenceMirrorRegistry> reference_mirrors;
    std::vector<OnActionCancelled> cancel_callbacks;
    std::weak_ptr<Action> parent;
    absl::flat_hash_set<std::shared_ptr<Action>> children;
    std::shared_ptr<ActionLimiter> nested_limiter;
    std::shared_ptr<ActionLimiter> acquired_limiter;
    a11::Semaphore::Permit acquired_permit;
    size_t max_concurrent_nested_actions = kDefaultMaxConcurrentNestedActions;
    absl::flat_hash_set<std::string> supplied_inputs_overflow;
  };

  struct PortBinding {
    static constexpr std::uint8_t kInput = 1u << 0;
    static constexpr std::uint8_t kOutput = 1u << 1;
    static constexpr std::uint8_t kStreamBound = 1u << 2;
    static constexpr std::uint8_t kDeferredInputBind = 1u << 3;

    std::shared_ptr<nodes::AsyncNode> node;
    std::uint8_t flags = 0;
  };

  static constexpr std::uint32_t kModeMask = 0x3u;
  static constexpr std::uint32_t kBindInputsShift = 2u;
  static constexpr std::uint32_t kBindOutputsShift = 4u;
  static constexpr std::uint32_t kFlagClearInputsAfterRun = 1u << 6;
  static constexpr std::uint32_t kFlagClearOutputsAfterRun = 1u << 7;
  static constexpr std::uint32_t kFlagMappedInputs = 1u << 8;
  static constexpr std::uint32_t kFlagHasInputAutofills = 1u << 9;
  static constexpr std::uint32_t kFlagInputAutofillsApplied = 1u << 10;
  static constexpr std::uint32_t kFlagSpanStatusSetByUser = 1u << 11;
  static constexpr std::uint32_t kFlagCancelRequested = 1u << 12;
  static constexpr std::uint32_t kFlagFinishing = 1u << 13;
  static constexpr std::uint32_t kFlagOutputsFinished = 1u << 14;
  static constexpr std::uint32_t kFlagLogClaimed = 1u << 15;
  static constexpr std::uint32_t kFlagStreamsEnabled = 1u << 16;
  static constexpr std::uint32_t kFlagTrackedInSession = 1u << 17;
  static constexpr std::uint32_t kFlagHasCompletionStatus = 1u << 18;
  static constexpr std::uint32_t kFlagStatusNodeWritten = 1u << 19;
  static constexpr std::uint32_t kFlagStatusNodeRequested = 1u << 20;
  static constexpr std::uint32_t kFlagCoalescedLogClosed = 1u << 21;
  static constexpr std::uint32_t kFlagCoalescedStatusClosed = 1u << 22;

  [[nodiscard]] Mode mode_locked() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return static_cast<Mode>(flags_ & kModeMask);
  }

  void set_mode_locked(Mode mode) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    flags_ = (flags_ & ~kModeMask) | static_cast<std::uint32_t>(mode);
  }

  [[nodiscard]] bool flag_locked(std::uint32_t bit) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return (flags_ & bit) != 0u;
  }

  void set_flag_locked(std::uint32_t bit, bool value)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (value) {
      flags_ |= bit;
    } else {
      flags_ &= ~bit;
    }
  }

  [[nodiscard]] static std::uint32_t EncodeOptionalBool(
      std::optional<bool> value) {
    if (!value.has_value()) {
      return 0u;
    }
    return *value ? 2u : 1u;
  }

  [[nodiscard]] static std::optional<bool> DecodeOptionalBool(
      std::uint32_t bits) {
    if (bits == 0u) {
      return std::nullopt;
    }
    return bits == 2u;
  }

  [[nodiscard]] std::optional<bool> bind_streams_on_inputs_locked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return DecodeOptionalBool((flags_ >> kBindInputsShift) & 0x3u);
  }

  void set_bind_streams_on_inputs_locked(std::optional<bool> value)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    flags_ = (flags_ & ~(0x3u << kBindInputsShift)) |
             (EncodeOptionalBool(value) << kBindInputsShift);
  }

  [[nodiscard]] std::optional<bool> bind_streams_on_outputs_locked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return DecodeOptionalBool((flags_ >> kBindOutputsShift) & 0x3u);
  }

  void set_bind_streams_on_outputs_locked(std::optional<bool> value)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    flags_ = (flags_ & ~(0x3u << kBindOutputsShift)) |
             (EncodeOptionalBool(value) << kBindOutputsShift);
  }

  [[nodiscard]] ActionSettings settings_locked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return ActionSettings{
        .bind_streams_on_inputs_by_default = bind_streams_on_inputs_locked(),
        .bind_streams_on_outputs_by_default = bind_streams_on_outputs_locked(),
        .clear_inputs_after_run = flag_locked(kFlagClearInputsAfterRun),
        .clear_outputs_after_run = flag_locked(kFlagClearOutputsAfterRun),
    };
  }

  void set_settings_locked(ActionSettings settings)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    set_bind_streams_on_inputs_locked(
        settings.bind_streams_on_inputs_by_default);
    set_bind_streams_on_outputs_locked(
        settings.bind_streams_on_outputs_by_default);
    set_flag_locked(kFlagClearInputsAfterRun, settings.clear_inputs_after_run);
    set_flag_locked(kFlagClearOutputsAfterRun,
                    settings.clear_outputs_after_run);
  }

  absl::Status ReceiveStreamReference(const StreamReference& reference);
  absl::Status PublishStreamReference(const StreamReference& reference);
  absl::Status WaitForStreamChildren();

  static absl::StatusOr<std::shared_ptr<Action>> CreateValidated(
      std::shared_ptr<const ActionSchema> schema, std::string action_id,
      std::shared_ptr<const ActionHandler> handler,
      std::shared_ptr<nodes::NodeMap> node_map,
      std::shared_ptr<net::WireStream> stream,
      std::shared_ptr<service::Session> session,
      std::shared_ptr<ActionRegistry> registry,
      size_t max_concurrent_nested_actions =
          kDefaultMaxConcurrentNestedActions);

  absl::StatusOr<std::shared_ptr<Action>> MakeNestedInternal(
      std::shared_ptr<const ActionSchema> schema,
      std::shared_ptr<const ActionHandler> handler, bool propagate_io,
      bool forward_headers);

  explicit Action(ActionSchema schema, std::string action_id = {},
                  ActionHandler handler = {},
                  std::shared_ptr<nodes::NodeMap> node_map = nullptr,
                  std::shared_ptr<net::WireStream> stream = nullptr,
                  std::shared_ptr<service::Session> session = nullptr,
                  std::shared_ptr<ActionRegistry> registry = nullptr,
                  size_t max_concurrent_nested_actions =
                      kDefaultMaxConcurrentNestedActions);
  absl::Status Initialize();

  Action(InitTag<InitMode::kValidated>,
         std::shared_ptr<const ActionSchema> schema, std::string id,
         std::shared_ptr<const ActionHandler> handler,
         std::shared_ptr<nodes::NodeMap> node_map,
         std::shared_ptr<net::WireStream> stream,
         const std::shared_ptr<service::Session>& session,
         std::shared_ptr<ActionRegistry> registry,
         size_t max_concurrent_nested_actions);

  absl::Status Initialize(InitTag<InitMode::kValidated>) {
    return absl::OkStatus();
  }

  absl::Status Begin(Mode mode);
  absl::Status BeginLocked(Mode mode) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  [[nodiscard]] bool IsOutputPortLocked(std::string_view name) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  [[nodiscard]] std::string InputIdLocked(std::string_view name) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  [[nodiscard]] std::string OutputIdLocked(std::string_view name) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  PortOverrides& EnsurePortOverridesLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  StreamState& EnsureStreamStateLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  ColdState& EnsureColdStateLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  [[nodiscard]] bool HasHeaderLocked(std::string_view folded_name) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  [[nodiscard]] bool HasTraceHeadersLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void MarkInputSuppliedLocked(std::string_view name)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  [[nodiscard]] bool IsInputSuppliedLocked(std::string_view name) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  [[nodiscard]] bool IsInputSuppliedAtLocked(size_t ordinal,
                                             std::string_view name) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  absl::Status MapPortsFromValidatedMessage(const data::ActionMessage& message);
  absl::Status AttachStreamIfRequested(
      const std::shared_ptr<nodes::AsyncNode>& node, bool bind);
  std::shared_ptr<ReferenceMirrorRegistry> MirrorRegistry();
  absl::Status ValidateMessagePorts(
      const std::vector<data::Port>& ports,
      const absl::flat_hash_map<std::string, ActionPortSchema>& schema_ports,
      std::string_view kind) const;
  void RunHandler(const std::shared_ptr<ActionLimiter>& limiter);
  absl::Status ApplyInputAutofills();
  [[nodiscard]] std::vector<data::NodeFragment> CollectAutofillFragments()
      const;
  void StartFinish(absl::Status status);
  absl::Status FinishRun(absl::Status status);
  void CompleteFinishRun(absl::Status final_status);
  void BeginCoalescedDispatch(std::shared_ptr<net::WireStream> stream,
                              size_t max_single_message_size);
  void AbortCoalescedDispatch();
  absl::Status FinishCoalescedDispatch(
      const std::shared_ptr<net::WireStream>& stream);
  bool TryCoalescedInlineFinish();
  bool TryCoalescedFinishRun(absl::Status* absl_nonnull final_status);
  // Whether any input port declares autofills, which are written before the
  // handler runs and so must not happen on the caller's thread.
  [[nodiscard]] bool HasInputAutofills() const;
  // Starts the handler on the calling thread and continues from its task
  // without a fiber. Only valid when nothing before the handler can block.
  absl::StatusOr<std::shared_ptr<Action>> RunHandlerWithoutFiber(
      const std::shared_ptr<Action>& self,
      std::shared_ptr<ActionLimiter> acquired_limiter = nullptr,
      a11::Semaphore::Permit acquired_permit = {});
  void ReleaseAcquiredLimiter();
  absl::Status FinishOutputNodes(const absl::Status& status);
  // Applies an already-finished Action's terminal state to an output node that
  // is only being materialised now, so a late reader sees the end of the
  // stream.
  static absl::Status CloseUnwrittenOutput(
      const std::shared_ptr<nodes::AsyncNode>& node,
      const absl::Status& status);
  // Materializes a status chunk and closes a lazily-created __status__ or
  // __dispatch_status__ node if it is still writable.
  static absl::Status MaterializeStatusNode(
      const std::shared_ptr<nodes::AsyncNode>& node,
      const absl::Status& status);
  // Applies `options` to `chunk`, reports it to the process sink, and writes it
  // to the log port when anything could read it. The one place the log policy
  // lives; the Log/Logf templates only build the chunk.
  absl::Status WriteLog(data::Chunk chunk, const LogOptions& options);
  absl::Status CommunicateStatus(const absl::Status& status);
  absl::Status AbortInputs(const absl::Status& status);
  absl::Status SendNodeAbortStatuses(
      const absl::flat_hash_set<std::string>& node_ids,
      const absl::Status& status);
  absl::Status ReleaseNodesAfterRun();
  absl::Status DetachBoundStreamNodes();
  absl::Status SendRemoteCancel();
  void CompleteCall(const absl::Status& status, bool remove_from_session);
  void AbortLocalCallOutputs(const absl::Status& status);
  void FinishCallCleanup(bool peer_finished, bool cancellation_finished);
  absl::Status TrackInSession(const std::shared_ptr<service::Session>& session);
  void UntrackFromSession(bool expect_retired_status = false);
  void SetDispatchStatus(absl::Status status);
  void SetCompletionStatus(const absl::Status& status);
  [[nodiscard]] bool ClearOutputsAfterRunEnabled() const;
  void MarkCoalescedLogClosed();
  void MarkCoalescedStatusClosed();

  // Tracing hooks (a11::obs).
  absl::Status StartActionSpan(Mode mode);
  void EndActionSpan(const absl::Status& status);
  obs::Span MakeChildSpan(std::string_view name, obs::SpanKind kind);
  void RecordActionCallEvent(std::string_view name, std::string_view id);

  mutable thread::internal::SpinLock mu_;
  std::uint32_t flags_ ABSL_GUARDED_BY(mu_) = 0;
  std::shared_ptr<const ActionSchema> schema_ ABSL_GUARDED_BY(mu_);
  std::shared_ptr<const ActionHandler> handler_ ABSL_GUARDED_BY(mu_);
  std::string id_ ABSL_GUARDED_BY(mu_);
  std::shared_ptr<nodes::NodeMap> node_map_ ABSL_GUARDED_BY(mu_);
  std::shared_ptr<net::WireStream> stream_ ABSL_GUARDED_BY(mu_);
  std::weak_ptr<service::Session> session_ ABSL_GUARDED_BY(mu_);
  std::shared_ptr<ActionRegistry> registry_ ABSL_GUARDED_BY(mu_);
  std::uint64_t supplied_inputs_mask_ ABSL_GUARDED_BY(mu_) = 0;
  absl::Status completion_status_ ABSL_GUARDED_BY(mu_);
  // Set once the Action has closed its output ports, with the status it closed
  // them under. Read by GetOutput() so a port materialised after that point
  // carries the same terminal state as one closed in place.
  absl::Status outputs_final_status_ ABSL_GUARDED_BY(mu_);
  std::unique_ptr<PortOverrides> port_overrides_ ABSL_GUARDED_BY(mu_);
  std::unique_ptr<StreamState> stream_state_ ABSL_GUARDED_BY(mu_);
  std::unique_ptr<DispatchState> dispatch_ ABSL_GUARDED_BY(mu_);
  std::unique_ptr<CoalesceState> coalesce_ ABSL_GUARDED_BY(mu_);
  std::unique_ptr<obs::Span> span_ ABSL_GUARDED_BY(mu_);
  std::unique_ptr<ColdState> cold_ ABSL_GUARDED_BY(mu_);
  a11::Task task_ ABSL_GUARDED_BY(mu_);
  std::optional<a11::Promise<a11::Unit>> done_promise_ ABSL_GUARDED_BY(mu_);
  absl::InlinedVector<PortBinding, 2> port_bindings_ ABSL_GUARDED_BY(mu_);

  friend class ActionRegistry;
  friend class service::Session;
};

namespace internal {

/**
 * @brief Whether Action::Log reads a @c T as text rather than as bytes.
 *
 * C++ does not distinguish the two -- a @c std::string is a sequence of bytes,
 * which is why ::a11::data::kBytesMimetype is what
 * ::a11::nodes::AsyncNode::Put defaults a string to. A log is the case where
 * the other reading is nearly always the intended one, so anything a
 * @c std::string_view can be made from is text here: @c std::string,
 * @c std::string_view, a literal, and @c const @c char*.
 */
template <typename T>
inline constexpr bool kLogsAsText =
    std::is_convertible_v<const T&, std::string_view>;

}  // namespace internal

template <typename T>
absl::Status Action::Log(const T& value, const LogOptions& options) {
  const data::SerializationRegistry& registry =
      data::GlobalSerializationRegistry();
  absl::StatusOr<data::Chunk> chunk;
  if constexpr (internal::kLogsAsText<T>) {
    // Normalised to std::string first: the registry has a codec for that, not
    // for a pointer or an array of char.
    const std::string text{std::string_view(value)};
    chunk = registry.ToChunk<std::string>(text, options.mimetype.empty()
                                                    ? data::kTextMimetype
                                                    : options.mimetype);
  } else {
    chunk = registry.ToChunk<T>(value, options.mimetype);
  }
  if (!chunk.ok()) {
    return chunk.status();
  }
  return WriteLog(*std::move(chunk), options);
}

template <typename... Args>
absl::Status Action::Logf(const absl::FormatSpec<Args...>& format,
                          const Args&... args) {
  return Log(absl::StrFormat(format, args...), LogOptions{});
}

template <typename... Args>
absl::Status Action::LogfWith(const LogOptions& options,
                              const absl::FormatSpec<Args...>& format,
                              const Args&... args) {
  return Log(absl::StrFormat(format, args...), options);
}

}  // namespace a11::actions

#endif  // A11_ACTIONS_ACTION_H_
