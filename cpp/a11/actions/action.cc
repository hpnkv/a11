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

#include "a11/actions/action.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/log/log.h>
#include <absl/random/random.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/strings/str_join.h>
#include <absl/strings/str_split.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/actions/authorization.h"
#include "a11/actions/dispatch.h"
#include "a11/actions/internal/exception_guarded_handlers.h"
#include "a11/actions/log.h"
#include "a11/actions/reference_mirror.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/parallel.h"
#include "a11/data/types.h"
#include "a11/net/wire_stream.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/obs/provider.h"
#include "a11/obs/span.h"
#include "a11/obs/trace_context.h"
#include "a11/obs/tracer.h"
#include "a11/service/session.h"
#include "a11/status.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/internal/spinlock.h"

namespace a11::actions {
namespace {
/** How many times a generated id is retried against a session's live ones. */
constexpr int kActionIdAttempts = 4;

// Maximum drain time before a released node detaches its stream.
constexpr absl::Duration kDetachDrainWait = absl::Seconds(30);

std::string NewActionId() {
  // Process-unique bijective 48-bit permutation over a random-seeded counter:
  // uniformly distributed 12-hex-digit ids that cannot repeat within 2^48
  // generations, avoiding per-RPC Session lookup locks when no custom user ids
  // are present.
  static const std::uint64_t kMask =
      a11::RandomUint64() & UINT64_C(0x0000ffffffffffff);
  static std::atomic<std::uint64_t> counter{a11::RandomUint64() &
                                            UINT64_C(0x0000ffffffffffff)};
  const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  std::uint64_t mixed =
      ((seq * UINT64_C(0x5deece66d)) ^ kMask) & UINT64_C(0x0000ffffffffffff);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(12, '0');
  for (int index = 11; index >= 0; --index) {
    out[static_cast<size_t>(index)] = kHex[mixed & 0xfU];
    mixed >>= 4U;
  }
  return out;
}

/**
 * @brief An id for a fresh action, unused by @p session if one is given.
 */
std::string NewActionId(const std::shared_ptr<service::Session>& session,
                        bool check_collision) {
  if (session == nullptr || !check_collision) {
    return NewActionId();
  }
  for (int attempt = 0; attempt < kActionIdAttempts; ++attempt) {
    std::string candidate = NewActionId();
    if (!session->GetAction(candidate).ok()) {
      return candidate;
    }
  }
  return a11::NewUuid();
}

absl::Status CancelledStatus() {
  return absl::CancelledError("Action was cancelled");
}

absl::Time TimeoutDeadline(absl::Duration timeout) {
  return timeout == absl::InfiniteDuration() ? absl::InfiniteFuture()
                                             : absl::Now() + timeout;
}

void KeepFirstError(absl::Status candidate, absl::Status* first) {
  if (first->ok() && !candidate.ok()) {
    *first = std::move(candidate);
  }
}

// Records the status and canonical error code on an action span.
void RecordSpanOutcome(obs::Span& span, const absl::Status& status) {
  span.SetStatus(status);
  if (!status.ok()) {
    span.SetAttribute("error.type", absl::StatusCodeToString(status.code()));
  }
}

bool ComputeHasInputAutofills(const ActionSchema& schema) {
  for (const auto& port : schema.inputs | std::views::values) {
    if (!port.autofills.empty()) {
      return true;
    }
  }
  return false;
}

// Validates that "<action_id>#<port>" stays within ValidateName's length limit
// for every declared and reserved port, without allocating strings. Assumes
// both `action_id` and every port name in `schema` have already passed
// ValidateName (so start/end boundary and character-set rules already hold).
absl::Status ValidateDefaultPortIds(std::string_view action_id,
                                    const ActionSchema& schema) {
  constexpr size_t kMaxNameLength = 255;
  constexpr size_t kMaxReservedPortLength = std::max({
      kActionStatusOutput.size(),
      kActionDispatchStatusOutput.size(),
      kActionLogOutput.size(),
      kActionStreamsOutput.size(),
  });
  if (action_id.size() + 1 + kMaxReservedPortLength > kMaxNameLength) {
    return absl::InvalidArgumentError(
        "name must contain between 1 and 255 characters");
  }
  for (const auto& name : schema.inputs | std::views::keys) {
    if (action_id.size() + 1 + name.size() > kMaxNameLength) {
      return absl::InvalidArgumentError(
          "name must contain between 1 and 255 characters");
    }
  }
  for (const auto& name : schema.outputs | std::views::keys) {
    if (action_id.size() + 1 + name.size() > kMaxNameLength) {
      return absl::InvalidArgumentError(
          "name must contain between 1 and 255 characters");
    }
  }
  return absl::OkStatus();
}

bool IsDefaultPortId(std::string_view port_id, std::string_view action_id,
                     std::string_view port_name) {
  return port_id.size() == action_id.size() + 1 + port_name.size() &&
         port_id[action_id.size()] == '#' && port_id.starts_with(action_id) &&
         port_id.ends_with(port_name);
}

struct StackId {
  char buf[128];
  size_t len = 0;
  std::string overflow;

  void Assign(std::string_view value) {
    if (value.size() <= sizeof(buf)) {
      std::memcpy(buf, value.data(), value.size());
      len = value.size();
      overflow.clear();
    } else {
      overflow.assign(value.data(), value.size());
      len = 0;
    }
  }

  [[nodiscard]] std::string_view view() const {
    return overflow.empty() ? std::string_view(buf, len)
                            : std::string_view(overflow);
  }
};

std::string_view FormatDefaultPortId(std::string_view action_id,
                                     std::string_view port_name,
                                     char (&buf)[256],
                                     std::string* absl_nonnull overflow) {
  const size_t total = action_id.size() + 1 + port_name.size();
  if (total <= sizeof(buf)) {
    std::memcpy(buf, action_id.data(), action_id.size());
    buf[action_id.size()] = '#';
    std::memcpy(buf + action_id.size() + 1, port_name.data(), port_name.size());
    return std::string_view(buf, total);
  }
  *overflow = absl::StrCat(action_id, "#", port_name);
  return *overflow;
}

std::string_view ResolvePortId(
    const absl::flat_hash_map<std::string, std::string>* absl_nullable
        overrides,
    std::string_view action_id, std::string_view port_name, char (&buf)[256],
    std::string* absl_nonnull overflow) {
  if (overrides != nullptr) {
    const auto found = overrides->find(port_name);
    if (found != overrides->end()) {
      return found->second;
    }
  }
  return FormatDefaultPortId(action_id, port_name, buf, overflow);
}

bool HasTraceHeaders(const data::ByteMap& headers) {
  if (headers.empty()) {
    return false;
  }
  return headers.contains(obs::kTraceparentHeader) ||
         headers.contains(obs::kTracestateHeader) ||
         headers.contains(obs::kBaggageHeader);
}

std::optional<size_t> FindInputOrdinal(const ActionSchema& schema,
                                       std::string_view name) {
  size_t ordinal = 0;
  for (const auto& [key, unused] : schema.inputs) {
    (void)unused;
    if (key == name) {
      return ordinal;
    }
    ++ordinal;
  }
  return std::nullopt;
}

void InsertUniqueNode(
    absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2>* nodes,
    const std::shared_ptr<nodes::AsyncNode>& node) {
  for (const auto& existing : *nodes) {
    if (existing == node) {
      return;
    }
  }
  nodes->push_back(node);
}

bool ContainsNode(
    const absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2>& nodes,
    const std::shared_ptr<nodes::AsyncNode>& target) {
  return std::find(nodes.begin(), nodes.end(), target) != nodes.end();
}

template <typename BindingVector>
void AddPortBindingFlag(BindingVector* absl_nonnull bindings,
                        const std::shared_ptr<nodes::AsyncNode>& node,
                        std::uint8_t flag) {
  for (auto& entry : *bindings) {
    if (entry.node == node) {
      entry.flags |= flag;
      return;
    }
  }
  bindings->push_back(
      typename BindingVector::value_type{.node = node, .flags = flag});
}

template <typename BindingVector, typename DroppedVector>
void ClearPortBindingFlag(BindingVector* absl_nonnull bindings,
                          const std::shared_ptr<nodes::AsyncNode>& node,
                          std::uint8_t flag,
                          DroppedVector* absl_nullable dropped = nullptr) {
  for (size_t index = 0; index < bindings->size(); ++index) {
    if ((*bindings)[index].node == node) {
      (*bindings)[index].flags &= static_cast<std::uint8_t>(~flag);
      if ((*bindings)[index].flags == 0u) {
        if (dropped != nullptr) {
          dropped->push_back(std::move((*bindings)[index].node));
        }
        bindings->erase(bindings->begin() + static_cast<std::ptrdiff_t>(index));
      }
      return;
    }
  }
}

template <typename BindingVector, typename DroppedVector>
void ClearAllPortBindingFlag(BindingVector* absl_nonnull bindings,
                             std::uint8_t flag,
                             DroppedVector* absl_nonnull dropped) {
  size_t write = 0;
  for (size_t read = 0; read < bindings->size(); ++read) {
    (*bindings)[read].flags &= static_cast<std::uint8_t>(~flag);
    if ((*bindings)[read].flags == 0u) {
      dropped->push_back(std::move((*bindings)[read].node));
    } else {
      if (write != read) {
        (*bindings)[write] = std::move((*bindings)[read]);
      }
      ++write;
    }
  }
  bindings->resize(write);
}

template <typename BindingVector, typename OutVector>
void CollectPortBindingsWithFlag(const BindingVector& bindings,
                                 std::uint8_t flag,
                                 OutVector* absl_nonnull out) {
  for (const auto& entry : bindings) {
    if ((entry.flags & flag) != 0u) {
      out->push_back(entry.node);
    }
  }
}

template <typename BindingVector>
bool HasAnyPortBindingWithFlag(const BindingVector& bindings,
                               std::uint8_t flag) {
  for (const auto& entry : bindings) {
    if ((entry.flags & flag) != 0u) {
      return true;
    }
  }
  return false;
}

template <typename BindingVector>
size_t CountPortBindingsWithFlag(const BindingVector& bindings,
                                 std::uint8_t flag) {
  size_t count = 0;
  for (const auto& entry : bindings) {
    if ((entry.flags & flag) != 0u) {
      ++count;
    }
  }
  return count;
}

template <typename BindingVector>
bool HasPortBindingWithFlag(const BindingVector& bindings,
                            const std::shared_ptr<nodes::AsyncNode>& node,
                            std::uint8_t flag) {
  for (const auto& entry : bindings) {
    if (entry.node == node) {
      return (entry.flags & flag) != 0u;
    }
  }
  return false;
}

constexpr size_t kMsgpackFragmentOverheadBytes = 64;

absl::StatusOr<std::vector<data::WireMessage>> PackFragmentsRespectingLimit(
    data::WireMessage primary, std::vector<data::NodeFragment> extra_fragments,
    bool preserves_objects, size_t max_single_message_size) {
  std::vector<data::WireMessage> messages;
  if (extra_fragments.empty()) {
    messages.push_back(std::move(primary));
    return messages;
  }

  auto fits_limit = [&](const data::WireMessage& candidate,
                        size_t approx_bytes) -> absl::StatusOr<bool> {
    if (approx_bytes > max_single_message_size) {
      return false;
    }
    if (preserves_objects) {
      return true;
    }
    const size_t conservative_overhead =
        kMsgpackFragmentOverheadBytes *
        (candidate.node_fragments.size() + candidate.actions.size() + 1);
    if (conservative_overhead <= max_single_message_size - approx_bytes) {
      return true;
    }
    ABSL_ASSIGN_OR_RETURN(data::Bytes encoded, candidate.ToMsgpack());
    return encoded.size() <= max_single_message_size;
  };

  size_t current_approx = primary.ApproxBytes();
  size_t index = 0;
  while (index < extra_fragments.size()) {
    const size_t frag_approx = extra_fragments[index].ApproxBytes();
    const size_t next_approx =
        frag_approx > std::numeric_limits<size_t>::max() - current_approx
            ? std::numeric_limits<size_t>::max()
            : current_approx + frag_approx;
    primary.node_fragments.push_back(std::move(extra_fragments[index]));
    ABSL_ASSIGN_OR_RETURN(const bool fits, fits_limit(primary, next_approx));
    if (fits) {
      current_approx = next_approx;
      ++index;
      continue;
    }
    extra_fragments[index] = std::move(primary.node_fragments.back());
    primary.node_fragments.pop_back();
    break;
  }
  messages.push_back(std::move(primary));

  while (index < extra_fragments.size()) {
    data::WireMessage overflow;
    size_t overflow_approx = data::EmptyWireMessageSize();
    while (index < extra_fragments.size()) {
      const size_t frag_approx = extra_fragments[index].ApproxBytes();
      const size_t next_approx =
          frag_approx > std::numeric_limits<size_t>::max() - overflow_approx
              ? std::numeric_limits<size_t>::max()
              : overflow_approx + frag_approx;
      overflow.node_fragments.push_back(std::move(extra_fragments[index]));
      if (overflow.node_fragments.size() == 1) {
        overflow_approx = next_approx;
        ++index;
        continue;
      }
      ABSL_ASSIGN_OR_RETURN(const bool fits, fits_limit(overflow, next_approx));
      if (fits) {
        overflow_approx = next_approx;
        ++index;
        continue;
      }
      extra_fragments[index] = std::move(overflow.node_fragments.back());
      overflow.node_fragments.pop_back();
      break;
    }
    messages.push_back(std::move(overflow));
  }
  return messages;
}
}  // namespace

ActionLimiter::ActionLimiter(size_t maximum) : semaphore_(maximum) {}

absl::Status ActionLimiter::Initialize() {
  if (semaphore_.Capacity() == 0) {
    return absl::InvalidArgumentError(
        "Action concurrency limit must be positive");
  }
  return absl::OkStatus();
}

ActionHandler MakeAsyncActionHandler(SyncActionHandler handler) {
  auto guarded = std::make_shared<const SyncActionHandler>(
      internal::GuardSyncHandler(std::move(handler)));
  return [guarded = std::move(guarded)](std::shared_ptr<Action> action) {
    return a11::SubmitTask(
        [guarded, action = std::move(action)]() mutable -> absl::Status {
          return (*guarded)(std::move(action));
        });
  };
}

absl::StatusOr<std::shared_ptr<ActionLimiter>> ActionLimiter::Create(
    size_t maximum) {
  return CreateShared(maximum);
}

bool ActionLimiter::TryAcquire() {
  std::optional<a11::Semaphore::Permit> permit = semaphore_.TryAcquire();
  if (!permit.has_value()) {
    return false;
  }
  thread::MutexLock lock(&legacy_permits_mu_);
  legacy_permits_.push_back(std::move(*permit));
  return true;
}

absl::Status ActionLimiter::Acquire() {
  absl::StatusOr<a11::Semaphore::Permit> permit = AcquirePermit();
  if (!permit.ok()) {
    return permit.status();
  }
  thread::MutexLock lock(&legacy_permits_mu_);
  legacy_permits_.push_back(*std::move(permit));
  return absl::OkStatus();
}

void ActionLimiter::Release() {
  a11::Semaphore::Permit permit;
  {
    thread::MutexLock lock(&legacy_permits_mu_);
    if (legacy_permits_.empty()) {
      return;
    }
    permit = std::move(legacy_permits_.back());
    legacy_permits_.pop_back();
  }
  permit.Release();
}

std::optional<a11::Semaphore::Permit> ActionLimiter::TryAcquirePermit() {
  return semaphore_.TryAcquire();
}

absl::StatusOr<a11::Semaphore::Permit> ActionLimiter::AcquirePermit(
    absl::Time deadline, a11::CancellationToken cancel) {
  absl::StatusOr<a11::Semaphore::Permit> permit =
      semaphore_.Acquire(deadline, std::move(cancel));
  if (!permit.ok() && absl::IsCancelled(permit.status()) &&
      permit.status().message() == "Semaphore acquire cancelled") {
    return absl::CancelledError(
        "Action was cancelled while waiting for concurrency capacity");
  }
  return permit;
}

absl::StatusOr<std::shared_ptr<Action>> Action::Create(
    ActionSchema schema, std::string action_id, ActionHandler handler,
    std::shared_ptr<nodes::NodeMap> node_map,
    std::shared_ptr<net::WireStream> stream,
    std::shared_ptr<service::Session> session,
    std::shared_ptr<ActionRegistry> registry,
    size_t max_concurrent_nested_actions) {
  ABSL_RETURN_IF_ERROR(schema.Validate());
  std::shared_ptr<const ActionSchema> shared_schema =
      std::make_shared<const ActionSchema>(std::move(schema));
  std::shared_ptr<const ActionHandler> shared_handler;
  if (handler) {
    shared_handler = std::make_shared<const ActionHandler>(
        internal::GuardHandler(std::move(handler)));
  }
  return CreateValidated(std::move(shared_schema), std::move(action_id),
                         std::move(shared_handler), std::move(node_map),
                         std::move(stream), std::move(session),
                         std::move(registry), max_concurrent_nested_actions);
}

absl::StatusOr<std::shared_ptr<Action>> Action::CreateValidated(
    std::shared_ptr<const ActionSchema> schema, std::string action_id,
    std::shared_ptr<const ActionHandler> handler,
    std::shared_ptr<nodes::NodeMap> node_map,
    std::shared_ptr<net::WireStream> stream,
    std::shared_ptr<service::Session> session,
    std::shared_ptr<ActionRegistry> registry,
    size_t max_concurrent_nested_actions) {
  if (max_concurrent_nested_actions == 0) {
    return absl::InvalidArgumentError(
        "Action concurrency limit must be positive");
  }
  if (action_id.empty()) {
    action_id = NewActionId(
        session, session != nullptr && session->HasCustomActionIds());
  } else {
    ABSL_RETURN_IF_ERROR(data::ValidateName(action_id));
    if (session != nullptr) {
      session->MarkCustomActionId();
    }
  }
  ABSL_RETURN_IF_ERROR(ValidateDefaultPortIds(action_id, *schema));
  if (node_map == nullptr && session != nullptr) {
    node_map = session->GetNodeMap();
  }
  if (node_map == nullptr) {
    ABSL_ASSIGN_OR_RETURN(node_map, nodes::NodeMap::CreateShared());
  }

  return a11::Factory<Action>::CreateShared<InitMode::kValidated>(
      std::move(schema), std::move(action_id), std::move(handler),
      std::move(node_map), std::move(stream), std::move(session),
      std::move(registry), max_concurrent_nested_actions);
}

Action::Action(ActionSchema schema, std::string action_id,
               ActionHandler handler, std::shared_ptr<nodes::NodeMap> node_map,
               std::shared_ptr<net::WireStream> stream,
               std::shared_ptr<service::Session> session,
               std::shared_ptr<ActionRegistry> registry,
               size_t max_concurrent_nested_actions)
    : schema_(std::make_shared<const ActionSchema>(std::move(schema))),
      handler_(handler ? std::make_shared<const ActionHandler>(
                             internal::GuardHandler(std::move(handler)))
                       : nullptr),
      id_(std::move(action_id)),
      node_map_(std::move(node_map)),
      stream_(std::move(stream)),
      session_(std::move(session)),
      registry_(std::move(registry)) {
  if (max_concurrent_nested_actions != kDefaultMaxConcurrentNestedActions) {
    cold_ = std::make_unique<ColdState>();
    cold_->max_concurrent_nested_actions = max_concurrent_nested_actions;
  }
}

absl::Status Action::Initialize() {
  std::shared_ptr<const ActionSchema> schema;
  std::string id;
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<service::Session> bound_session;
  size_t max_nested = kDefaultMaxConcurrentNestedActions;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (cold_ != nullptr) {
      max_nested = cold_->max_concurrent_nested_actions;
    }
    schema = schema_;
    id = id_;
    node_map = node_map_;
    bound_session = session_.lock();
  }
  if (max_nested == 0) {
    return absl::InvalidArgumentError(
        "Action concurrency limit must be positive");
  }
  ABSL_RETURN_IF_ERROR(schema->Validate());
  if (id.empty()) {
    id = NewActionId(bound_session, bound_session != nullptr &&
                                        bound_session->HasCustomActionIds());
  } else {
    ABSL_RETURN_IF_ERROR(data::ValidateName(id));
    if (bound_session != nullptr) {
      bound_session->MarkCustomActionId();
    }
  }
  ABSL_RETURN_IF_ERROR(ValidateDefaultPortIds(id, *schema));
  if (node_map == nullptr && bound_session != nullptr) {
    node_map = bound_session->GetNodeMap();
  }
  if (node_map == nullptr) {
    ABSL_ASSIGN_OR_RETURN(node_map, nodes::NodeMap::CreateShared());
  }
  const bool has_autofills = ComputeHasInputAutofills(*schema);
  thread::internal::SpinLockGuard lock(&mu_);
  id_ = std::move(id);
  node_map_ = std::move(node_map);
  set_flag_locked(kFlagHasInputAutofills, has_autofills);
  for (const auto& [name, header] : schema_->headers) {
    if (header.default_value.has_value()) {
      EnsureColdStateLocked().headers.emplace(absl::AsciiStrToLower(name),
                                              *header.default_value);
    }
  }
  return absl::OkStatus();
}

Action::Action(InitTag<InitMode::kValidated>,
               std::shared_ptr<const ActionSchema> schema, std::string id,
               std::shared_ptr<const ActionHandler> handler,
               std::shared_ptr<nodes::NodeMap> node_map,
               std::shared_ptr<net::WireStream> stream,
               const std::shared_ptr<service::Session>& session,
               std::shared_ptr<ActionRegistry> registry,
               size_t max_concurrent_nested_actions)
    : flags_(ComputeHasInputAutofills(*schema) ? kFlagHasInputAutofills : 0u),
      schema_(std::move(schema)),
      handler_(std::move(handler)),
      id_(std::move(id)),
      node_map_(std::move(node_map)),
      stream_(std::move(stream)),
      session_(session),
      registry_(std::move(registry)) {
  if (max_concurrent_nested_actions != kDefaultMaxConcurrentNestedActions) {
    cold_ = std::make_unique<ColdState>();
    cold_->max_concurrent_nested_actions = max_concurrent_nested_actions;
  }
  for (const auto& [name, header] : schema_->headers) {
    if (header.default_value.has_value()) {
      if (cold_ == nullptr) {
        cold_ = std::make_unique<ColdState>();
      }
      cold_->headers.emplace(absl::AsciiStrToLower(name),
                             *header.default_value);
    }
  }
}

absl::StatusOr<std::string> Action::MakeNodeId(std::string_view action_id,
                                               std::string_view node_name) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_id));
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_name));
  std::string result = absl::StrCat(action_id, "#", node_name);
  ABSL_RETURN_IF_ERROR(data::ValidateName(result));
  return result;
}

std::string Action::GetId() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return id_;
}

absl::Status Action::SetId(std::string action_id) {
  absl::Status status = data::ValidateName(action_id);
  if (!status.ok()) {
    return status;
  }
  std::unique_ptr<PortOverrides> old_overrides;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() != Mode::kNone) {
      return absl::FailedPreconditionError(
          "Cannot change Action id after it has started");
    }
    ABSL_RETURN_IF_ERROR(ValidateDefaultPortIds(action_id, *schema_));
    id_ = std::move(action_id);
    old_overrides = std::exchange(port_overrides_, nullptr);
  }
  return absl::OkStatus();
}

ActionSchema Action::GetSchema() const {
  std::shared_ptr<const ActionSchema> schema;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    schema = schema_;
  }
  return *schema;
}

std::shared_ptr<const ActionSchema> Action::GetSharedSchema() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return schema_;
}

absl::Status Action::SetSchema(ActionSchema schema) {
  ABSL_RETURN_IF_ERROR(schema.Validate());
  std::shared_ptr<const ActionSchema> next_schema =
      std::make_shared<const ActionSchema>(std::move(schema));
  const bool has_autofills = ComputeHasInputAutofills(*next_schema);
  std::shared_ptr<const ActionSchema> old_schema;
  std::unique_ptr<PortOverrides> old_overrides;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() != Mode::kNone) {
      return absl::FailedPreconditionError(
          "Cannot change Action schema after it has started");
    }
    ABSL_RETURN_IF_ERROR(ValidateDefaultPortIds(id_, *next_schema));
    absl::InlinedVector<std::string, 4> prev_supplied;
    if (supplied_inputs_mask_ != 0u) {
      size_t ordinal = 0;
      for (const auto& [name, unused] : schema_->inputs) {
        (void)unused;
        if (ordinal < 64u &&
            (supplied_inputs_mask_ & (std::uint64_t{1} << ordinal)) != 0u) {
          prev_supplied.push_back(name);
        }
        ++ordinal;
      }
      supplied_inputs_mask_ = 0u;
    }
    if (cold_ != nullptr && !cold_->supplied_inputs_overflow.empty()) {
      for (const std::string& name : cold_->supplied_inputs_overflow) {
        prev_supplied.push_back(name);
      }
      cold_->supplied_inputs_overflow.clear();
    }
    old_schema = std::exchange(schema_, std::move(next_schema));
    set_flag_locked(kFlagHasInputAutofills, has_autofills);
    old_overrides = std::exchange(port_overrides_, nullptr);
    for (const std::string& name : prev_supplied) {
      MarkInputSuppliedLocked(name);
    }
  }
  return absl::OkStatus();
}

absl::Status Action::BindHandler(ActionHandler handler) {
  if (!handler) {
    return absl::InvalidArgumentError("handler must be callable");
  }
  std::shared_ptr<const ActionHandler> next_handler =
      std::make_shared<const ActionHandler>(
          internal::GuardHandler(std::move(handler)));
  std::shared_ptr<const ActionHandler> old_handler;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() != Mode::kNone) {
      return absl::FailedPreconditionError(
          "Cannot change Action handler after it has started");
    }
    old_handler = std::exchange(handler_, std::move(next_handler));
  }
  return absl::OkStatus();
}

ActionHandler Action::GetHandler() const {
  std::shared_ptr<const ActionHandler> handler;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    handler = handler_;
  }
  if (handler == nullptr) {
    return {};
  }
  return [handler = std::move(handler)](std::shared_ptr<Action> action) {
    return (*handler)(std::move(action));
  };
}

bool Action::HasHandler() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return handler_ != nullptr;
}

ActionSettings Action::GetSettings() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return settings_locked();
}

absl::Status Action::SetSettings(ActionSettings settings) {
  thread::internal::SpinLockGuard lock(&mu_);
  set_settings_locked(settings);
  return absl::OkStatus();
}

absl::Status Action::BindStreamsOnInputsByDefault(bool bind) {
  thread::internal::SpinLockGuard lock(&mu_);
  set_bind_streams_on_inputs_locked(bind);
  return absl::OkStatus();
}

absl::Status Action::BindStreamsOnOutputsByDefault(bool bind) {
  thread::internal::SpinLockGuard lock(&mu_);
  set_bind_streams_on_outputs_locked(bind);
  return absl::OkStatus();
}

absl::Status Action::ClearInputsAfterRun(bool clear) {
  thread::internal::SpinLockGuard lock(&mu_);
  set_flag_locked(kFlagClearInputsAfterRun, clear);
  return absl::OkStatus();
}

absl::Status Action::ClearOutputsAfterRun(bool clear) {
  thread::internal::SpinLockGuard lock(&mu_);
  set_flag_locked(kFlagClearOutputsAfterRun, clear);
  return absl::OkStatus();
}

absl::Status Action::BindNodeMap(std::shared_ptr<nodes::NodeMap> node_map) {
  std::shared_ptr<nodes::NodeMap> previous;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    previous = std::exchange(node_map_, std::move(node_map));
  }
  return absl::OkStatus();
}

std::shared_ptr<nodes::NodeMap> Action::GetNodeMap() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return node_map_;
}

absl::Status Action::BindStream(std::shared_ptr<net::WireStream> stream) {
  std::shared_ptr<net::WireStream> previous;
  std::shared_ptr<ReferenceMirrorRegistry> previous_registry;
  std::vector<std::string> direct;
  std::vector<std::shared_ptr<nodes::AsyncNode>> nodes;
  bool cancelled_call = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    previous = stream_;
    previous_registry = cold_ != nullptr ? cold_->reference_mirrors : nullptr;
    if (previous == stream) {
      return absl::OkStatus();
    }
    cancelled_call =
        mode_locked() == Mode::kCall && flag_locked(kFlagCancelRequested);
    CollectPortBindingsWithFlag(port_bindings_, PortBinding::kStreamBound,
                                &nodes);
    if (mode_locked() == Mode::kRun && cold_ != nullptr &&
        cold_->parent.expired()) {
      const auto found = cold_->headers.find(kStreamStorageHeader);
      if (found != cold_->headers.end()) {
        for (const auto id : absl::StrSplit(found->second, ',')) {
          if (!id.empty()) {
            direct.emplace_back(id);
          }
        }
      }
    }
  }
  auto next_registry = stream == nullptr || cancelled_call
                           ? std::shared_ptr<ReferenceMirrorRegistry>()
                           : std::make_shared<ReferenceMirrorRegistry>(
                                 stream, std::move(direct));
  const auto attach =
      [](const std::shared_ptr<nodes::AsyncNode>& node,
         const std::shared_ptr<net::WireStream>& wire,
         const std::shared_ptr<ReferenceMirrorRegistry>& registry)
      -> absl::Status {
    std::weak_ptr<nodes::NodeMap> source_map = node->Owner();
    return node->AttachStream(
        wire,
        [registry, source_map](
            const data::NodeRef& reference) -> absl::StatusOr<data::NodeRef> {
          return registry->Rewrite(reference, source_map.lock());
        });
  };
  std::vector<std::shared_ptr<nodes::AsyncNode>> rebound;
  for (const auto& node : nodes) {
    absl::Status status;
    if (previous != nullptr) {
      status = node->DetachStream(previous);
    }
    if (status.ok() && stream != nullptr && !cancelled_call) {
      status = attach(node, stream, next_registry);
    }
    if (!status.ok()) {
      for (const auto& completed : rebound) {
        if (stream != nullptr) {
          completed->DetachStream(stream).IgnoreError();
        }
        if (previous != nullptr && !cancelled_call) {
          if (previous_registry != nullptr) {
            attach(completed, previous, previous_registry).IgnoreError();
          } else {
            completed->AttachStream(previous).IgnoreError();
          }
        }
      }
      return status;
    }
    rebound.push_back(node);
  }
  bool cancel_peer = false;
  std::shared_ptr<net::WireStream> old_stream;
  std::shared_ptr<ReferenceMirrorRegistry> old_registry;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> dropped_nodes;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (stream_ != previous) {
      return absl::AbortedError("Action stream changed concurrently");
    }
    old_stream = std::exchange(stream_, std::move(stream));
    if (next_registry != nullptr || cold_ != nullptr) {
      old_registry = std::exchange(EnsureColdStateLocked().reference_mirrors,
                                   std::move(next_registry));
    }
    if (cancelled_call) {
      ClearAllPortBindingFlag(&port_bindings_, PortBinding::kStreamBound,
                              &dropped_nodes);
    }
    cancel_peer = stream_ != nullptr && mode_locked() == Mode::kCall &&
                  flag_locked(kFlagCancelRequested) && dispatch_ != nullptr &&
                  dispatch_->send_phase == DispatchState::SendPhase::kSent;
  }
  // A cancellation can be lost with its former physical stream. Repeat only
  // that idempotent control message on the same logical Session; a retired
  // call must never remirror its input or other payload nodes here.
  return cancel_peer ? SendRemoteCancel() : absl::OkStatus();
}

std::shared_ptr<net::WireStream> Action::GetStream() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return stream_;
}

absl::Status Action::BindRegistry(std::shared_ptr<ActionRegistry> registry) {
  std::shared_ptr<ActionRegistry> previous;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    previous = std::exchange(registry_, std::move(registry));
  }
  return absl::OkStatus();
}

std::shared_ptr<ActionRegistry> Action::GetRegistry() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return registry_;
}

absl::Status Action::BindSession(
    const std::shared_ptr<service::Session>& session) {
  std::shared_ptr<service::Session> previous_tracked;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    std::shared_ptr<service::Session> current = session_.lock();
    if (current == session) {
      return absl::OkStatus();
    }
    if (flag_locked(kFlagTrackedInSession)) {
      previous_tracked = std::move(current);
    }
  }
  if (previous_tracked != nullptr && session != nullptr) {
    ABSL_RETURN_IF_ERROR(session->TrackAction(shared_from_this()));
  }
  {
    thread::internal::SpinLockGuard lock(&mu_);
    session_ = session;
    set_flag_locked(kFlagTrackedInSession,
                    previous_tracked != nullptr && session != nullptr);
  }
  if (previous_tracked != nullptr) {
    previous_tracked->UntrackAction(shared_from_this());
  }
  return absl::OkStatus();
}

std::shared_ptr<service::Session> Action::GetSession() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return session_.lock();
}

absl::Status Action::BindVerifiedAuthorization(
    std::shared_ptr<const VerifiedAuthorization> authorization) {
  if (authorization == nullptr) {
    return absl::InvalidArgumentError("authorization must not be null");
  }
  std::shared_ptr<const VerifiedAuthorization> previous;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    previous = std::exchange(EnsureColdStateLocked().verified_authorization,
                             std::move(authorization));
  }
  return absl::OkStatus();
}

std::shared_ptr<const VerifiedAuthorization> Action::GetVerifiedAuthorization()
    const {
  thread::internal::SpinLockGuard lock(&mu_);
  return cold_ != nullptr ? cold_->verified_authorization : nullptr;
}

absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> Action::GetNode(
    std::string node_id) {
  std::shared_ptr<nodes::NodeMap> node_map;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    node_map = node_map_;
  }
  if (node_map == nullptr) {
    return absl::FailedPreconditionError("Action has no NodeMap");
  }
  return node_map->Get(std::move(node_id));
}

absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> Action::GetInput(
    std::string_view name, std::optional<bool> bind_stream) {
  std::string node_id;
  std::shared_ptr<nodes::NodeMap> node_map;
  bool bind = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (schema_->inputs.find(name) == schema_->inputs.end()) {
      ABSL_RETURN_IF_ERROR(data::ValidateName(name));
      return absl::NotFoundError(
          absl::StrCat("Action input '", name, "' is not mapped"));
    }
    if (mode_locked() == Mode::kNone && !flag_locked(kFlagMappedInputs)) {
      MarkInputSuppliedLocked(name);
    }
    node_id = InputIdLocked(name);
    node_map = node_map_;
    bind = bind_stream.value_or(
        bind_streams_on_inputs_locked().value_or(mode_locked() != Mode::kRun));
  }
  if (node_map == nullptr) {
    return absl::FailedPreconditionError("Action has no NodeMap");
  }
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> node,
                        node_map->GetValidated(std::move(node_id)));
  const bool sync_fast_path = node->GetChunkStore()->SupportsSyncFastPath();
  bool has_stream = false;
  bool defer_bind = false;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 1> dropped;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    AddPortBindingFlag(&port_bindings_, node, PortBinding::kInput);
    if (!bind) {
      ClearPortBindingFlag(&port_bindings_, node,
                           PortBinding::kDeferredInputBind, &dropped);
    } else if (mode_locked() == Mode::kNone && !bind_stream.has_value() &&
               sync_fast_path) {
      AddPortBindingFlag(&port_bindings_, node,
                         PortBinding::kDeferredInputBind);
      defer_bind = true;
    } else {
      has_stream = stream_ != nullptr;
    }
  }
  if (!defer_bind && has_stream) {
    ABSL_RETURN_IF_ERROR(AttachStreamIfRequested(node, true));
  }
  return node;
}

absl::StatusOr<bool> Action::InputWasSupplied(std::string_view name) const {
  thread::internal::SpinLockGuard lock(&mu_);
  const auto port = schema_->inputs.find(name);
  if (port == schema_->inputs.end()) {
    return absl::NotFoundError("Unknown Action input");
  }
  return IsInputSuppliedLocked(name) ||
         (!flag_locked(kFlagMappedInputs) && port->second.required);
}

std::shared_ptr<Action> Action::GetParent() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return cold_ != nullptr ? cold_->parent.lock() : nullptr;
}

absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> Action::GetOutput(
    std::string_view name, std::optional<bool> bind_stream) {
  std::string node_id;
  std::shared_ptr<nodes::NodeMap> node_map;
  bool bind = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (!IsOutputPortLocked(name)) {
      ABSL_RETURN_IF_ERROR(data::ValidateName(name));
      return absl::NotFoundError(
          absl::StrCat("Action output '", name, "' is not mapped"));
    }
    node_id = OutputIdLocked(name);
    node_map = node_map_;
    bind = bind_stream.value_or(
        bind_streams_on_outputs_locked().value_or(mode_locked() == Mode::kRun));
  }
  if (node_map == nullptr) {
    return absl::FailedPreconditionError("Action has no NodeMap");
  }
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> node,
                        node_map->GetValidated(std::move(node_id)));
  const bool sync_fast_path = node->GetChunkStore()->SupportsSyncFastPath();
  const bool is_status_port = (name == kActionStatusOutput);
  const bool is_dispatch_status_port = (name == kActionDispatchStatusOutput);
  bool finished = false;
  bool materialize_status = false;
  bool has_stream = false;
  bool defer_bind = false;
  absl::Status final_status;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    AddPortBindingFlag(&port_bindings_, node, PortBinding::kOutput);
    if (is_status_port) {
      set_flag_locked(kFlagStatusNodeRequested, true);
      if (flag_locked(kFlagHasCompletionStatus)) {
        materialize_status = true;
        final_status = completion_status_;
      }
    } else if (is_dispatch_status_port) {
      if (dispatch_ != nullptr && dispatch_->status.has_value()) {
        materialize_status = true;
        final_status = *dispatch_->status;
      }
    } else {
      finished = flag_locked(kFlagOutputsFinished);
      if (finished) {
        final_status = outputs_final_status_;
      }
    }
    if (bind && !finished && !materialize_status && stream_ != nullptr) {
      if (coalesce_ != nullptr && !bind_stream.has_value() &&
          std::this_thread::get_id() == coalesce_->thread_id &&
          thread::GetPerThreadFiberPtr() == coalesce_->fiber &&
          sync_fast_path) {
        InsertUniqueNode(&coalesce_->deferred_output_stream_binds, node);
        defer_bind = true;
      } else {
        has_stream = true;
      }
    }
  }
  if (defer_bind) {
    ABSL_RETURN_IF_ERROR(node->writer().status());
  } else if (has_stream) {
    ABSL_RETURN_IF_ERROR(AttachStreamIfRequested(node, true));
  }
  if (materialize_status) {
    ABSL_RETURN_IF_ERROR(MaterializeStatusNode(node, final_status));
    if (is_status_port) {
      thread::internal::SpinLockGuard lock(&mu_);
      set_flag_locked(kFlagStatusNodeWritten, true);
    }
  } else if (finished) {
    // The Action has already closed its outputs, so this one will never be
    // written.
    ABSL_RETURN_IF_ERROR(CloseUnwrittenOutput(node, final_status));
  }
  return node;
}

absl::Status Action::CloseUnwrittenOutput(
    const std::shared_ptr<nodes::AsyncNode>& node, const absl::Status& status) {
  const absl::StatusOr<bool> writable = node->IsWritable().Await();
  if (!writable.ok()) {
    return writable.status();
  }
  if (!*writable) {
    return absl::OkStatus();
  }
  if (status.ok()) {
    return node->Close().Await().status();
  }
  return node->AbortWithStatus(status).Await().status();
}

absl::Status Action::MaterializeStatusNode(
    const std::shared_ptr<nodes::AsyncNode>& node, const absl::Status& status) {
  const absl::StatusOr<bool> writable = node->IsWritable().Await();
  if (!writable.ok()) {
    return writable.status();
  }
  if (!*writable) {
    return absl::OkStatus();
  }
  ABSL_ASSIGN_OR_RETURN(data::Chunk chunk, StatusToChunk(status));
  const absl::Status finalized =
      node->Finalize(std::move(chunk), {.wait = true, .close = true, .seq = 0})
          .Await()
          .status();
  if (!finalized.ok() && absl::IsFailedPrecondition(finalized)) {
    const absl::StatusOr<bool> still_writable = node->IsWritable().Await();
    if (still_writable.ok() && !*still_writable) {
      return absl::OkStatus();
    }
  }
  return finalized;
}

absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> Action::GetPort(
    std::string_view name) {
  bool input = false;
  bool output = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    input = schema_->inputs.find(name) != schema_->inputs.end();
    output = IsOutputPortLocked(name);
  }
  if (input && output) {
    return absl::FailedPreconditionError(
        "Action port is both an input and output; select one explicitly");
  }
  if (input) {
    return GetInput(name);
  }
  if (output) {
    return GetOutput(name);
  }
  return absl::NotFoundError("Action port is not mapped");
}

bool Action::ContainsPort(std::string_view name) const {
  thread::internal::SpinLockGuard lock(&mu_);
  return schema_->inputs.find(name) != schema_->inputs.end() ||
         IsOutputPortLocked(name);
}

absl::Status Action::Log(data::Chunk chunk, const LogOptions& options) {
  if (!options.mimetype.empty()) {
    return absl::InvalidArgumentError(
        "Cannot give a log mimetype for a chunk that already has one");
  }
  return WriteLog(std::move(chunk), options);
}

absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> Action::GetLogNode() {
  {
    thread::internal::SpinLockGuard lock(&mu_);
    set_flag_locked(kFlagLogClaimed, true);
  }
  return GetOutput(std::string(kActionLogOutput), /*bind_stream=*/false);
}

absl::Status Action::WriteLog(data::Chunk chunk, const LogOptions& options) {
  ABSL_ASSIGN_OR_RETURN(const LogLevel level, ParseLogLevel(options.level));
  if (!chunk.metadata.has_value()) {
    chunk.metadata.emplace();
  }
  if (chunk.metadata->mimetype.empty()) {
    chunk.metadata->mimetype = std::string(data::kBytesMimetype);
  }
  // A status chunk would abort the log port instead of becoming a log value.
  if (data::IsStatusChunk(chunk)) {
    return absl::InvalidArgumentError(
        "Cannot log a status chunk; log its message instead");
  }
  chunk.metadata->timestamp = absl::Now();
  // Named options override matching entries in the metadata map.
  if (options.metadata != nullptr) {
    for (const auto& [key, value] : *options.metadata) {
      ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(key, value));
    }
  }
  ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(
      std::string(kLogLevelAttribute), std::string(LogLevelName(level))));
  ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(
      std::string(kLogInternalAttribute),
      std::string(options.internal ? kLogInternalTrue : kLogInternalFalse)));
  if (!options.channel.empty()) {
    ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(
        std::string(kLogChannelAttribute), std::string(options.channel)));
  }
  if (!options.file.empty()) {
    ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(
        std::string(kLogFileAttribute), std::string(options.file)));
  }
  if (options.lineno.has_value()) {
    ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(
        std::string(kLogLinenoAttribute), absl::StrCat(*options.lineno)));
  }

  std::string node_id;
  std::string action_name;
  std::string action_id;
  std::shared_ptr<Action> parent;
  bool claimed = false;
  bool finished = false;
  bool readable = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    // A log port belongs to the running handler, including for remote calls.
    if (mode_locked() != Mode::kRun) {
      return absl::FailedPreconditionError(
          "Only a running Action may log; a caller logs on its own action");
    }
    action_name = schema_->name;
    action_id = id_;
    parent = cold_ != nullptr ? cold_->parent.lock() : nullptr;
    claimed = flag_locked(kFlagLogClaimed);
    finished = flag_locked(kFlagOutputsFinished);
    // Avoid buffering an unclaimed local log port. Peers mirror the node and
    // therefore count as readers.
    readable = claimed || stream_ != nullptr || !session_.expired();
    node_id = OutputIdLocked(kActionLogOutput);
  }
  if (!claimed && parent != nullptr) {
    if (chunk.metadata->attributes.find(kLogChildActionAttribute) ==
        chunk.metadata->attributes.end()) {
      ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(
          std::string(kLogChildActionAttribute), action_name));
    }
    if (chunk.metadata->attributes.find(kLogChildCallIdAttribute) ==
        chunk.metadata->attributes.end()) {
      ABSL_RETURN_IF_ERROR(chunk.metadata->SetAttribute(
          std::string(kLogChildCallIdAttribute), action_id));
    }
    if (parent->WriteLog(chunk, options).ok()) {
      return absl::OkStatus();
    }
  }
  if (!claimed) {
    ReportLog(LogRecordFromChunk(chunk, action_name, action_id));
  }
  if (!readable || finished || node_id.empty()) {
    return absl::OkStatus();
  }

  // Log delivery failures are reported without changing the action outcome.
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node = GetNode(node_id);
  if (!node.ok()) {
    LOG(WARNING) << "Could not open the log port of action " << action_name
                 << ": " << node.status();
    return absl::OkStatus();
  }
  const absl::Status attached = AttachStreamIfRequested(*node, /*bind=*/true);
  if (!attached.ok()) {
    LOG(WARNING) << "Could not attach the log port of action " << action_name
                 << " to its peer: " << attached;
  }
  bool finished_now = false;
  absl::Status final_status;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    AddPortBindingFlag(&port_bindings_, *node, PortBinding::kOutput);
    finished_now = flag_locked(kFlagOutputsFinished);
    final_status = outputs_final_status_;
  }
  // Close a log node created after FinishOutputNodes published the outcome.
  if (finished_now) {
    (void)CloseUnwrittenOutput(*node, final_status);
    return absl::OkStatus();
  }
  const absl::StatusOr<std::uint32_t> written =
      (*node)->PutChunk(std::move(chunk)).Await();
  if (!written.ok()) {
    LOG(WARNING) << "Could not write to the log port of action " << action_name
                 << ": " << written.status();
  }
  return absl::OkStatus();
}

data::ActionMessage Action::GetActionMessage() const {
  thread::internal::SpinLockGuard lock(&mu_);
  data::ActionMessage result{.id = id_, .name = schema_->name};
  if (cold_ != nullptr && !cold_->headers.empty()) {
    result.headers = cold_->headers;
  }
  result.inputs.reserve(schema_->inputs.size());
  result.outputs.reserve(schema_->outputs.size());
  const bool mapped = flag_locked(kFlagMappedInputs);
  size_t ordinal = 0;
  for (const auto& [name, port] : schema_->inputs) {
    const bool supplied = IsInputSuppliedAtLocked(ordinal, name);
    ++ordinal;
    if (!supplied && (mapped || !port.required)) {
      continue;
    }
    result.inputs.push_back(
        data::Port{.name = name, .id = InputIdLocked(name)});
  }
  for (const auto& name : schema_->outputs | std::views::keys) {
    result.outputs.push_back(
        data::Port{.name = name, .id = OutputIdLocked(name)});
  }
  return result;
}

absl::Status Action::MapPortsFromMessage(const data::ActionMessage& message) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  return MapPortsFromValidatedMessage(message);
}

absl::Status Action::MapPortsFromValidatedMessage(
    const data::ActionMessage& message) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (mode_locked() != Mode::kNone) {
    return absl::FailedPreconditionError(
        "Cannot remap Action ports after it has started");
  }
  ABSL_RETURN_IF_ERROR(
      ValidateMessagePorts(message.inputs, schema_->inputs, "input"));
  ABSL_RETURN_IF_ERROR(
      ValidateMessagePorts(message.outputs, schema_->outputs, "output"));
  supplied_inputs_mask_ = 0u;
  if (cold_ != nullptr) {
    cold_->supplied_inputs_overflow.clear();
  }
  set_flag_locked(kFlagMappedInputs, true);
  for (const data::Port& port : message.inputs) {
    MarkInputSuppliedLocked(port.name);
    if (IsDefaultPortId(port.id, id_, port.name)) {
      if (port_overrides_ != nullptr) {
        port_overrides_->inputs.erase(port.name);
      }
    } else {
      EnsurePortOverridesLocked().inputs.insert_or_assign(port.name, port.id);
    }
  }
  for (const data::Port& port : message.outputs) {
    if (IsDefaultPortId(port.id, id_, port.name)) {
      if (port_overrides_ != nullptr) {
        port_overrides_->outputs.erase(port.name);
      }
    } else {
      EnsurePortOverridesLocked().outputs.insert_or_assign(port.name, port.id);
    }
  }
  return absl::OkStatus();
}

data::ByteMap Action::Headers() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return cold_ != nullptr ? cold_->headers : data::ByteMap{};
}

absl::StatusOr<std::optional<data::Bytes>> Action::GetHeader(
    std::string_view name) const {
  ABSL_RETURN_IF_ERROR(data::ValidateName(name));
  const std::string folded = absl::AsciiStrToLower(name);
  thread::internal::SpinLockGuard lock(&mu_);
  if (cold_ == nullptr) {
    return std::nullopt;
  }
  const auto found = cold_->headers.find(folded);
  if (found == cold_->headers.end()) {
    return std::nullopt;
  }
  return std::optional(found->second);
}

bool Action::HasHeader(std::string_view name) const {
  if (!data::ValidateName(name).ok()) {
    return false;
  }
  const std::string folded = absl::AsciiStrToLower(name);
  thread::internal::SpinLockGuard lock(&mu_);
  return cold_ != nullptr && cold_->headers.contains(folded);
}

absl::Status Action::SetHeader(std::string_view name, data::Bytes value) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(name));
  std::string folded = absl::AsciiStrToLower(name);
  thread::internal::SpinLockGuard lock(&mu_);
  EnsureColdStateLocked().headers.insert_or_assign(std::move(folded),
                                                   std::move(value));
  return absl::OkStatus();
}

absl::Status Action::RemoveHeader(std::string_view name) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(name));
  const std::string folded = absl::AsciiStrToLower(name);
  thread::internal::SpinLockGuard lock(&mu_);
  if (cold_ != nullptr) {
    cold_->headers.erase(folded);
  }
  return absl::OkStatus();
}

absl::Status Action::ForwardHeader(const std::shared_ptr<Action>& target,
                                   std::string_view name) const {
  if (target == nullptr) {
    return absl::InvalidArgumentError("target must not be null");
  }
  ABSL_ASSIGN_OR_RETURN(std::optional<data::Bytes> value, GetHeader(name));
  return value.has_value() ? target->SetHeader(name, std::move(*value))
                           : absl::OkStatus();
}

absl::Status Action::ForwardHeadersWithPrefix(
    const std::shared_ptr<Action>& target, std::string_view prefix) const {
  if (target == nullptr) {
    return absl::InvalidArgumentError("target must not be null");
  }
  data::ByteMap headers;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (cold_ == nullptr || cold_->headers.empty()) {
      return absl::OkStatus();
    }
    headers = cold_->headers;
  }
  const std::string folded = absl::AsciiStrToLower(prefix);
  for (const auto& [name, value] : headers) {
    if (name.starts_with(folded) && name != kAuthorizationReferenceHeader) {
      ABSL_RETURN_IF_ERROR(target->SetHeader(name, value));
    }
  }
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<Action>> Action::MakeNestedInternal(
    std::shared_ptr<const ActionSchema> schema,
    std::shared_ptr<const ActionHandler> handler, bool propagate_io,
    bool forward_headers) {
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<net::WireStream> stream;
  std::shared_ptr<service::Session> bound_session;
  std::shared_ptr<ActionRegistry> registry;
  std::shared_ptr<ActionLimiter> limiter;
  std::shared_ptr<const VerifiedAuthorization> verified_authorization;
  size_t max_nested = kDefaultMaxConcurrentNestedActions;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    bound_session = session_.lock();
    node_map = propagate_io ? node_map_ : nullptr;
    stream = propagate_io ? stream_ : nullptr;
    registry = registry_;
    if (cold_ != nullptr) {
      limiter = cold_->nested_limiter;
      max_nested = cold_->max_concurrent_nested_actions;
      verified_authorization =
          propagate_io ? cold_->verified_authorization : nullptr;
    }
  }
  if (bound_session != nullptr) {
    limiter = bound_session->GetActionLimiter(true);
  } else if (limiter == nullptr) {
    ABSL_ASSIGN_OR_RETURN(std::shared_ptr<ActionLimiter> created,
                          ActionLimiter::Create(max_nested));
    std::shared_ptr<ActionLimiter> extra;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      ColdState& cold = EnsureColdStateLocked();
      if (cold.nested_limiter == nullptr) {
        cold.nested_limiter = created;
        limiter = std::move(created);
      } else {
        limiter = cold.nested_limiter;
        extra = std::move(created);
      }
    }
  }
  std::shared_ptr<service::Session> session =
      propagate_io ? std::move(bound_session) : nullptr;
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<Action> child,
      Action::CreateValidated(std::move(schema), {}, std::move(handler),
                              std::move(node_map), std::move(stream),
                              std::move(session), std::move(registry)));
  {
    thread::internal::SpinLockGuard child_lock(&child->mu_);
    ColdState& child_cold = child->EnsureColdStateLocked();
    child_cold.nested_limiter = std::move(limiter);
    child_cold.parent = shared_from_this();
    child_cold.verified_authorization = std::move(verified_authorization);
  }
  if (forward_headers) {
    ABSL_RETURN_IF_ERROR(ForwardHeadersWithPrefix(child));
  }
  {
    thread::internal::SpinLockGuard lock(&mu_);
    EnsureColdStateLocked().children.insert(child);
  }
  return child;
}

absl::StatusOr<std::shared_ptr<Action>> Action::MakeNested(
    const ActionSchema& schema, bool propagate_io, bool forward_headers) {
  ABSL_RETURN_IF_ERROR(schema.Validate());
  std::shared_ptr<const ActionSchema> shared_schema =
      std::make_shared<const ActionSchema>(schema);
  return MakeNestedInternal(std::move(shared_schema), nullptr, propagate_io,
                            forward_headers);
}

absl::StatusOr<std::shared_ptr<Action>> Action::MakeNested(
    std::string_view action_name, bool propagate_io, bool forward_headers) {
  const std::shared_ptr<ActionRegistry> registry = GetRegistry();
  if (registry == nullptr) {
    return absl::FailedPreconditionError(
        "Cannot resolve a nested Action without a registry");
  }
  ABSL_ASSIGN_OR_RETURN(auto entry, registry->LookupShared(action_name));
  return MakeNestedInternal(std::move(entry.first), std::move(entry.second),
                            propagate_io, forward_headers);
}

absl::StatusOr<std::shared_ptr<Action>> Action::MakeNestedShared(
    std::shared_ptr<const ActionSchema> schema,
    std::shared_ptr<const ActionHandler> handler, bool propagate_io,
    bool forward_headers) {
  if (schema == nullptr) {
    return absl::InvalidArgumentError("Action schema must not be null");
  }
  ABSL_RETURN_IF_ERROR(schema->Validate());
  std::shared_ptr<const ActionHandler> guarded_handler;
  if (handler != nullptr && *handler) {
    guarded_handler = std::move(handler);
  }
  return MakeNestedInternal(std::move(schema), std::move(guarded_handler),
                            propagate_io, forward_headers);
}

absl::StatusOr<std::shared_ptr<Action>> Action::Run() {
  std::shared_ptr<service::Session> session;
  std::shared_ptr<ActionLimiter> nested_limiter;
  bool nested = false;
  bool has_autofills = false;
  bool needs_span = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (handler_ == nullptr) {
      return absl::FailedPreconditionError("Action handler has not been set");
    }
    ABSL_RETURN_IF_ERROR(BeginLocked(Mode::kRun));
    session = session_.lock();
    const bool has_parent = cold_ != nullptr && !cold_->parent.expired();
    nested = has_parent;
    nested_limiter = cold_ != nullptr ? cold_->nested_limiter : nullptr;
    has_autofills = flag_locked(kFlagHasInputAutofills);
    if (span_ == nullptr || !span_->IsRecording()) {
      needs_span = has_parent ? obs::IsConfigured() : HasTraceHeadersLocked();
    }
  }
  if (needs_span) {
    if (absl::Status span_status = StartActionSpan(Mode::kRun);
        !span_status.ok()) {
      thread::internal::SpinLockGuard lock(&mu_);
      set_mode_locked(Mode::kNone);
      return span_status;
    }
  }
  std::shared_ptr<ActionLimiter> limiter;
  if (session != nullptr) {
    if (absl::Status status = TrackInSession(session); !status.ok()) {
      thread::internal::SpinLockGuard lock(&mu_);
      set_mode_locked(Mode::kNone);
      return status;
    }
    limiter = session->GetActionLimiter(nested);
  } else if (nested) {
    limiter = std::move(nested_limiter);
  }
  std::shared_ptr<Action> self = shared_from_this();

  if (!has_autofills) {
    if (limiter == nullptr) {
      return RunHandlerWithoutFiber(self);
    }
    if (std::optional<a11::Semaphore::Permit> permit =
            limiter->TryAcquirePermit();
        permit.has_value()) {
      return RunHandlerWithoutFiber(self, std::move(limiter),
                                    std::move(*permit));
    }
  }

  const a11::Task task =
      a11::SubmitTask([self, limiter]() mutable -> absl::Status {
        self->RunHandler(limiter);
        return absl::OkStatus();
      });
  bool should_cancel = false;
  a11::Task old_task;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    old_task = std::exchange(task_, task);
    should_cancel = flag_locked(kFlagCancelRequested);
  }
  if (should_cancel) {
    task.Cancel().IgnoreError();
  }
  return self;
}

bool Action::HasInputAutofills() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return flag_locked(kFlagHasInputAutofills);
}

absl::StatusOr<std::shared_ptr<Action>> Action::RunHandlerWithoutFiber(
    const std::shared_ptr<Action>& self,
    std::shared_ptr<ActionLimiter> acquired_limiter,
    a11::Semaphore::Permit acquired_permit) {
  std::shared_ptr<const ActionHandler> handler;
  bool cancelled = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    handler = handler_;
    cancelled = flag_locked(kFlagCancelRequested);
    if (acquired_limiter != nullptr) {
      ColdState& cold = EnsureColdStateLocked();
      cold.acquired_limiter = std::move(acquired_limiter);
      cold.acquired_permit = std::move(acquired_permit);
    }
  }
  if (cancelled) {
    ReleaseAcquiredLimiter();
    StartFinish(CancelledStatus());
    return self;
  }
  if (handler == nullptr) {
    ReleaseAcquiredLimiter();
    StartFinish(
        absl::FailedPreconditionError("Action handler has not been set"));
    return self;
  }

  const a11::Task task = (*handler)(self);

  bool should_cancel = false;
  a11::Task old_task;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    old_task = std::exchange(task_, task);
    should_cancel = flag_locked(kFlagCancelRequested);
  }
  if (should_cancel) {
    task.Cancel().IgnoreError();
  }

  if (task.IsReady()) {
    ReleaseAcquiredLimiter();
    absl::Status status = task.Await().status();
    if (status.code() == absl::StatusCode::kCancelled) {
      status = CancelledStatus();
    }
    StartFinish(std::move(status));
    return self;
  }

  task.OnReady([self](const absl::StatusOr<a11::Unit>& result) {
    self->ReleaseAcquiredLimiter();
    absl::Status status = result.status();
    if (status.code() == absl::StatusCode::kCancelled) {
      status = CancelledStatus();
    }
    self->StartFinish(std::move(status));
  });
  return self;
}

void Action::ReleaseAcquiredLimiter() {
  std::shared_ptr<ActionLimiter> limiter;
  a11::Semaphore::Permit permit;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (cold_ != nullptr) {
      permit = std::move(cold_->acquired_permit);
      limiter = std::exchange(cold_->acquired_limiter, nullptr);
    }
  }
  permit.Release();
}

a11::Future<std::shared_ptr<Action>> Action::Call(data::ByteMap wire_headers) {
  std::shared_ptr<nodes::AsyncNode> dispatch_receipt;
  const auto fail_call = [this, &dispatch_receipt](absl::Status status) {
    std::unique_ptr<DispatchState> dispatch;
    absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 1> dropped;
    bool cancelled = false;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      cancelled = flag_locked(kFlagCancelRequested);
      if (!cancelled) {
        set_mode_locked(Mode::kNone);
        dispatch = std::exchange(dispatch_, nullptr);
        if (dispatch_receipt != nullptr) {
          ClearPortBindingFlag(&port_bindings_, dispatch_receipt,
                               PortBinding::kOutput, &dropped);
        }
      }
    }
    if (!cancelled && dispatch_receipt != nullptr) {
      const auto id = dispatch_receipt->GetId();
      if (const auto nodes = GetNodeMap(); nodes != nullptr && id.ok()) {
        nodes->Discard(*id, dispatch_receipt).IgnoreError();
      }
    }
    return a11::FailedFuture<std::shared_ptr<Action>>(std::move(status));
  };
  absl::StatusOr<data::ByteMap> headers =
      net::NormalizeWireHeaders(std::move(wire_headers));
  if (!headers.ok()) {
    return a11::FailedFuture<std::shared_ptr<Action>>(headers.status());
  }
  absl::Status status = Begin(Mode::kCall);
  if (!status.ok()) {
    return a11::FailedFuture<std::shared_ptr<Action>>(status);
  }
  if (const absl::Status span_status = StartActionSpan(Mode::kCall);
      !span_status.ok()) {
    return fail_call(span_status);
  }
  {
    // Propagate this call's span context to the callee through the action's
    // headers, which travel inside the ActionMessage built below.
    thread::internal::SpinLockGuard lock(&mu_);
    if (span_ != nullptr) {
      span_->InjectContext(EnsureColdStateLocked().headers).IgnoreError();
    }
  }
  if (const auto node_map = GetNodeMap(); node_map != nullptr) {
    const auto accessible = node_map->StorageIds();
    if (!accessible.empty()) {
      thread::internal::SpinLockGuard lock(&mu_);
      EnsureColdStateLocked().headers.try_emplace(
          std::string(kStreamStorageHeader), absl::StrJoin(accessible, ","));
    }
  }
  // Publish the receipt before dispatch so opted-in cleanup cannot race its
  // lazy creation after peer completion.
  {
    const auto nodes = GetNodeMap();
    if (nodes == nullptr) {
      return fail_call(absl::FailedPreconditionError("Action has no NodeMap"));
    }
    std::string receipt_id;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      receipt_id = OutputIdLocked(kActionDispatchStatusOutput);
    }
    const auto existing = nodes->GetIfExists(receipt_id);
    if (!existing.ok()) {
      return fail_call(existing.status());
    }
    const auto receipt =
        GetOutput(std::string(kActionDispatchStatusOutput), false);
    if (!receipt.ok()) {
      return fail_call(receipt.status());
    }
    if (*existing == nullptr) {
      dispatch_receipt = *receipt;
    }
  }
  std::shared_ptr<service::Session> session = GetSession();
  if (session != nullptr) {
    bool already_cancelled = false;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      already_cancelled = flag_locked(kFlagCancelRequested);
    }
    if (already_cancelled) {
      return fail_call(CancelledStatus());
    }
    status = TrackInSession(session);
    if (!status.ok()) {
      return fail_call(status);
    }
  }
  data::WireMessage primary{.node_fragments = CollectAutofillFragments(),
                            .actions = {GetActionMessage()},
                            .headers = std::move(*headers)};
  const std::shared_ptr<net::WireStream> stream = GetStream();

  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> deferred_inputs;
  bool bind_inputs_by_default = true;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    bind_inputs_by_default = bind_streams_on_inputs_locked().value_or(true);
    if (bind_inputs_by_default) {
      CollectPortBindingsWithFlag(
          port_bindings_, PortBinding::kDeferredInputBind, &deferred_inputs);
    }
  }

  std::vector<std::shared_ptr<nodes::AsyncNode>> newly_attached;
  std::vector<data::NodeFragment> piggybacked;
  const auto rollback_call = [&](absl::Status error,
                                 bool action_message_sent = false) {
    if (stream != nullptr) {
      for (const auto& attached : newly_attached) {
        attached->DetachStream(stream).IgnoreError();
      }
    }
    UntrackFromSession(/*expect_retired_status=*/action_message_sent);
    bool cancelled = false;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      cancelled = flag_locked(kFlagCancelRequested);
      if (dispatch_ != nullptr && !action_message_sent) {
        dispatch_->send_phase = DispatchState::SendPhase::kAborted;
      }
    }
    if (cancelled) {
      ReleaseNodesAfterRun().IgnoreError();
      FinishCallCleanup(/*peer_finished=*/true,
                        /*cancellation_finished=*/false);
    }
    return fail_call(std::move(error));
  };

  if (stream != nullptr && !deferred_inputs.empty()) {
    const bool preserves_objects = stream->PreservesObjects();
    std::shared_ptr<ReferenceMirrorRegistry> mirror_registry;
    auto ensure_mirrors = [&]() -> std::shared_ptr<ReferenceMirrorRegistry> {
      if (mirror_registry == nullptr) {
        mirror_registry = MirrorRegistry();
      }
      return mirror_registry;
    };
    auto prepare_fragment =
        [&](data::NodeFragment* absl_nonnull fragment,
            const std::shared_ptr<nodes::NodeMap>& source_map) -> absl::Status {
      if (auto* reference = std::get_if<data::NodeRef>(&fragment->data)) {
        ABSL_ASSIGN_OR_RETURN(
            data::NodeRef rewritten,
            ensure_mirrors()->Rewrite(*reference, source_map));
        fragment->data = std::move(rewritten);
        return absl::OkStatus();
      }
      if (!preserves_objects) {
        if (auto* chunk = std::get_if<data::Chunk>(&fragment->data)) {
          return chunk->Materialize();
        }
      }
      return absl::OkStatus();
    };
    auto is_autofilled = [&](std::string_view id) {
      for (const data::NodeFragment& autofill : primary.node_fragments) {
        if (autofill.id == id) {
          return true;
        }
      }
      return false;
    };

    for (const auto& node : deferred_inputs) {
      const absl::StatusOr<std::string> node_id = node->GetId();
      if (!node_id.ok()) {
        return rollback_call(node_id.status());
      }
      if (is_autofilled(*node_id)) {
        continue;
      }
      const std::shared_ptr<stores::ChunkStore> store = node->GetChunkStore();
      const std::optional<std::optional<absl::Status>> write_status =
          store->TryGetWriteStatusSync();
      if (write_status.has_value() && write_status->has_value() &&
          (*write_status)->ok()) {
        // Store is already cleanly closed: read all stored fragments directly
        // without allocating a ChunkStoreWriter or attaching the stream.
        const std::shared_ptr<nodes::NodeMap> source_map = node->Owner();
        for (std::uint64_t arrival = 0;; ++arrival) {
          std::optional<absl::StatusOr<data::NodeFragment>> fetched =
              store->TryGetByArrivalOrderSync(arrival);
          if (!fetched.has_value()) {
            break;
          }
          if (!fetched->ok()) {
            if (absl::IsNotFound(fetched->status())) {
              break;
            }
            return rollback_call(fetched->status());
          }
          data::NodeFragment fragment = *std::move(*fetched);
          if (const absl::Status prepared =
                  prepare_fragment(&fragment, source_map);
              !prepared.ok()) {
            return rollback_call(prepared);
          }
          piggybacked.push_back(std::move(fragment));
        }
        absl::StatusOr<data::Chunk> close_chunk =
            data::MakeStatusChunk(absl::OkStatus(), /*closing=*/true);
        if (!close_chunk.ok()) {
          return rollback_call(close_chunk.status());
        }
        piggybacked.push_back(data::NodeFragment{
            .id = *node_id,
            .data = *std::move(close_chunk),
            .seq = 0,
            .continued = false,
        });
      } else if (write_status.has_value() && !write_status->has_value()) {
        // Store is still open: atomically snapshot any pre-written fragments
        // and attach the stream so subsequent writes mirror without gaps.
        absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> writer =
            node->writer();
        if (!writer.ok()) {
          return rollback_call(writer.status());
        }
        const std::shared_ptr<ReferenceMirrorRegistry> registry =
            ensure_mirrors();
        std::weak_ptr<nodes::NodeMap> source_map_weak = node->Owner();
        absl::StatusOr<stores::ChunkStoreWriter::AttachedSnapshot> snapshot =
            (*writer)->AttachStreamAndSnapshotExisting(
                stream,
                [registry, source_map_weak](const data::NodeRef& reference)
                    -> absl::StatusOr<data::NodeRef> {
                  return registry->Rewrite(reference, source_map_weak.lock());
                });
        if (!snapshot.ok()) {
          return rollback_call(snapshot.status());
        }
        if (snapshot->stream_attached) {
          newly_attached.push_back(node);
        }
        const std::shared_ptr<nodes::NodeMap> source_map = node->Owner();
        for (data::NodeFragment& fragment : snapshot->fragments) {
          if (const absl::Status prepared =
                  prepare_fragment(&fragment, source_map);
              !prepared.ok()) {
            return rollback_call(prepared);
          }
          piggybacked.push_back(std::move(fragment));
        }
        if (snapshot->closed_status.has_value() &&
            snapshot->closed_status->ok()) {
          absl::StatusOr<data::Chunk> close_chunk =
              data::MakeStatusChunk(absl::OkStatus(), /*closing=*/true);
          if (!close_chunk.ok()) {
            return rollback_call(close_chunk.status());
          }
          piggybacked.push_back(data::NodeFragment{
              .id = *node_id,
              .data = *std::move(close_chunk),
              .seq = 0,
              .continued = false,
          });
        }
      } else {
        if (const absl::Status attached =
                AttachStreamIfRequested(node, /*bind=*/true);
            !attached.ok()) {
          return rollback_call(attached);
        }
        newly_attached.push_back(node);
      }
    }
  }

  const size_t max_single_message_size = session != nullptr
                                             ? session->MaxSingleMessageSize()
                                             : net::kMaxSingleMessageSize;
  absl::StatusOr<std::vector<data::WireMessage>> outgoing =
      PackFragmentsRespectingLimit(
          std::move(primary), std::move(piggybacked),
          stream != nullptr && stream->PreservesObjects(),
          max_single_message_size);
  if (!outgoing.ok()) {
    return rollback_call(outgoing.status());
  }

  bool cancelled_before_send = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (flag_locked(kFlagCancelRequested) || dispatch_ == nullptr ||
        dispatch_->send_phase != DispatchState::SendPhase::kPreparing) {
      cancelled_before_send = true;
    } else {
      dispatch_->send_phase = DispatchState::SendPhase::kSending;
    }
  }
  if (cancelled_before_send) {
    return rollback_call(CancelledStatus());
  }

  bool action_message_sent = false;
  if (stream != nullptr) {
    for (size_t index = 0; index < outgoing->size(); ++index) {
      status = stream->SendValidated(std::move((*outgoing)[index]));
      if (!status.ok()) {
        break;
      }
      if (index == 0) {
        action_message_sent = true;
      }
    }
  } else if (session != nullptr) {
    for (size_t index = 0; index < outgoing->size(); ++index) {
      status = session->Send(std::move((*outgoing)[index]));
      if (!status.ok()) {
        break;
      }
      if (index == 0) {
        action_message_sent = true;
      }
    }
  } else {
    status = absl::FailedPreconditionError(
        "Calling an Action requires an attached WireStream or Session");
  }

  bool send_deferred_cancel = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (dispatch_ != nullptr) {
      if (action_message_sent) {
        dispatch_->send_phase = DispatchState::SendPhase::kSent;
        send_deferred_cancel =
            std::exchange(dispatch_->deferred_remote_cancel, false);
      } else {
        dispatch_->send_phase = DispatchState::SendPhase::kAborted;
        dispatch_->deferred_remote_cancel = false;
      }
    }
  }
  if (action_message_sent && send_deferred_cancel) {
    SendRemoteCancel().IgnoreError();
  }

  if (!status.ok()) {
    if (action_message_sent && !send_deferred_cancel) {
      SendRemoteCancel().IgnoreError();
    }
    return rollback_call(status, action_message_sent);
  }

  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> dropped_nodes;
  bool detach_newly_attached = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    ClearAllPortBindingFlag(&port_bindings_, PortBinding::kDeferredInputBind,
                            &dropped_nodes);
    if (flag_locked(kFlagCancelRequested) ||
        flag_locked(kFlagHasCompletionStatus)) {
      detach_newly_attached = true;
    } else {
      for (const auto& attached : newly_attached) {
        AddPortBindingFlag(&port_bindings_, attached,
                           PortBinding::kStreamBound);
      }
    }
  }
  if (detach_newly_attached && stream != nullptr) {
    for (const auto& attached : newly_attached) {
      attached->DetachStream(stream).IgnoreError();
    }
  }

  return a11::ReadyFuture(shared_from_this());
}

a11::Future<absl::Status> Action::WaitForDispatch(absl::Duration timeout) {
  if (timeout < absl::ZeroDuration()) {
    return a11::FailedFuture<absl::Status>(
        absl::InvalidArgumentError("timeout must not be negative"));
  }
  a11::Task dispatched;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() != Mode::kCall) {
      return a11::FailedFuture<absl::Status>(absl::FailedPreconditionError(
          "Only a called Action has a dispatch status"));
    }
    if (dispatch_->status.has_value()) {
      if (!dispatch_->status->ok()) {
        return a11::FailedFuture<absl::Status>(*dispatch_->status);
      }
      return a11::ReadyFuture<absl::Status>(*dispatch_->status);
    }
    dispatched = dispatch_->future;
  }

  std::shared_ptr<Action> self = shared_from_this();
  auto extract = [self =
                      std::move(self)](const absl::StatusOr<a11::Unit>& ready)
      -> absl::StatusOr<absl::Status> {
    absl::StatusOr<absl::Status> result;
    if (!ready.ok()) {
      result.AssignStatus(ready.status());
      return result;
    }
    thread::internal::SpinLockGuard lock(&self->mu_);
    if (self->dispatch_ == nullptr || !self->dispatch_->status.has_value()) {
      result.AssignStatus(
          absl::InternalError("Dispatch completed without a status"));
      return result;
    }
    if (!self->dispatch_->status->ok()) {
      result.AssignStatus(*self->dispatch_->status);
      return result;
    }
    return absl::StatusOr<absl::Status>(std::in_place,
                                        *self->dispatch_->status);
  };
  if (timeout == absl::InfiniteDuration()) {
    return a11::Then(dispatched, std::move(extract));
  }
  return a11::ThenAfterWaiting(std::move(dispatched), TimeoutDeadline(timeout),
                               std::move(extract));
}

template <typename T>
a11::Future<T> MakeCancellableWaitFuture(a11::Future<T> source) {
  if (source.IsReady()) {
    return source;
  }
  a11::SharedPromise<T> waiter;
  waiter
      .SetCancellationCallback([waiter]() {
        waiter.SetStatus(absl::CancelledError("Action wait cancelled"))
            .IgnoreError();
      })
      .IgnoreError();
  source.OnReady([waiter](const absl::StatusOr<T>& result) {
    waiter.SetResult(result).IgnoreError();
  });
  return waiter.future();
}

a11::Future<std::shared_ptr<Action>> Action::Wait(absl::Duration timeout) {
  if (timeout < absl::ZeroDuration()) {
    return a11::FailedFuture<std::shared_ptr<Action>>(
        absl::InvalidArgumentError("timeout must not be negative"));
  }
  a11::Task done;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() == Mode::kNone) {
      return a11::FailedFuture<std::shared_ptr<Action>>(
          absl::FailedPreconditionError("Action has not been run or called"));
    }
    if (flag_locked(kFlagHasCompletionStatus)) {
      if (!completion_status_.ok()) {
        return a11::FailedFuture<std::shared_ptr<Action>>(completion_status_);
      }
      return a11::ReadyFuture(shared_from_this());
    }
    if (!done_promise_.has_value()) {
      done_promise_.emplace();
    }
    done = done_promise_->future();
  }
  std::shared_ptr<Action> self = shared_from_this();
  auto resolve =
      [self = std::move(self)](const absl::StatusOr<a11::Unit>& finished)
      -> absl::StatusOr<std::shared_ptr<Action>> {
    if (!finished.ok()) {
      return finished.status();
    }
    absl::Status status = self->GetStatus();
    if (!status.ok()) {
      return status;
    }
    return self;
  };
  if (done.IsReady()) {
    return a11::CompletedFuture(resolve(done.Await()));
  }
  a11::SharedPromise<std::shared_ptr<Action>> waiter;
  if (timeout == absl::InfiniteDuration()) {
    waiter
        .SetCancellationCallback([waiter]() {
          waiter.SetStatus(absl::CancelledError("Action wait cancelled"))
              .IgnoreError();
        })
        .IgnoreError();
    done.OnReady([waiter, resolve = std::move(resolve)](
                     const absl::StatusOr<a11::Unit>& finished) mutable {
      waiter.SetResult(resolve(finished)).IgnoreError();
    });
    return waiter.future();
  }
  if (timeout == absl::ZeroDuration()) {
    return a11::FailedFuture<std::shared_ptr<Action>>(
        absl::DeadlineExceededError("Timed out waiting for Action"));
  }

  struct WaitTimeoutState {
    thread::internal::SpinLock mu;
    bool settled = false;
    thread::Timer timer;
  };

  auto timer_state = std::make_shared<WaitTimeoutState>();
  waiter
      .SetCancellationCallback([waiter, timer_state]() {
        thread::Timer to_cancel;
        {
          thread::internal::SpinLockGuard lock(&timer_state->mu);
          if (timer_state->settled) {
            return;
          }
          timer_state->settled = true;
          to_cancel = std::move(timer_state->timer);
        }
        to_cancel.Cancel();
        waiter.SetStatus(absl::CancelledError("Action wait cancelled"))
            .IgnoreError();
      })
      .IgnoreError();
  done.OnReady([waiter, timer_state, resolve = std::move(resolve)](
                   const absl::StatusOr<a11::Unit>& finished) mutable {
    thread::Timer to_cancel;
    {
      thread::internal::SpinLockGuard lock(&timer_state->mu);
      if (timer_state->settled) {
        return;
      }
      timer_state->settled = true;
      to_cancel = std::move(timer_state->timer);
    }
    to_cancel.Cancel();
    waiter.SetResult(resolve(finished)).IgnoreError();
  });
  bool need_timer = false;
  {
    thread::internal::SpinLockGuard lock(&timer_state->mu);
    need_timer = !timer_state->settled;
  }
  if (need_timer) {
    thread::Timer timer = thread::ScheduleAfter(timeout, [waiter, timer_state] {
      {
        thread::internal::SpinLockGuard lock(&timer_state->mu);
        if (timer_state->settled) {
          return;
        }
        timer_state->settled = true;
      }
      waiter
          .SetStatus(
              absl::DeadlineExceededError("Timed out waiting for Action"))
          .IgnoreError();
    });
    thread::Timer excess;
    {
      thread::internal::SpinLockGuard lock(&timer_state->mu);
      if (timer_state->settled) {
        excess = std::move(timer);
      } else {
        timer_state->timer = std::move(timer);
      }
    }
    excess.Cancel();
  }
  return waiter.future();
}

a11::Task Action::WaitForCleanup(absl::Duration timeout) {
  if (timeout < absl::ZeroDuration()) {
    return a11::FailedTask(
        absl::InvalidArgumentError("timeout must not be negative"));
  }
  a11::Task cleanup;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() == Mode::kNone) {
      return a11::FailedTask(
          absl::FailedPreconditionError("Action has not been run or called"));
    }
    if (mode_locked() == Mode::kCall) {
      if (dispatch_->peer_finished && !dispatch_->cancellation_pending) {
        return a11::ReadyTask();
      }
      if (!dispatch_->cleanup.has_value()) {
        dispatch_->cleanup.emplace();
      }
      cleanup = dispatch_->cleanup->future();
    } else {
      if (flag_locked(kFlagHasCompletionStatus)) {
        return a11::ReadyTask();
      }
      if (!done_promise_.has_value()) {
        done_promise_.emplace();
      }
      cleanup = done_promise_->future();
    }
  }
  if (timeout == absl::InfiniteDuration()) {
    return MakeCancellableWaitFuture(std::move(cleanup));
  }
  return a11::ThenAfterWaiting(
      std::move(cleanup), TimeoutDeadline(timeout),
      [](const absl::StatusOr<a11::Unit>& done) { return done; });
}

void Action::FinishCallCleanup(bool peer_finished, bool cancellation_finished) {
  std::optional<a11::Promise<a11::Unit>> cleanup;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (dispatch_ == nullptr) {
      return;
    }
    dispatch_->peer_finished = dispatch_->peer_finished || peer_finished;
    if (cancellation_finished) {
      dispatch_->cancellation_pending = false;
    }
    if (dispatch_->peer_finished && !dispatch_->cancellation_pending &&
        dispatch_->cleanup.has_value()) {
      cleanup = std::exchange(dispatch_->cleanup, std::nullopt);
    }
  }
  if (cleanup.has_value()) {
    cleanup->SetValue(a11::Unit{}).IgnoreError();
  }
}

absl::Status Action::Cancel() {
  std::vector<OnActionCancelled> callbacks;
  std::vector<std::shared_ptr<Action>> children;
  Mode mode;
  a11::Task task;
  std::shared_ptr<ActionLimiter> acquired_limiter;
  a11::Semaphore::Permit acquired_permit;
  bool cancel_send_remote = false;
  bool cancel_remove_from_session = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (flag_locked(kFlagHasCompletionStatus) || flag_locked(kFlagFinishing) ||
        flag_locked(kFlagCancelRequested)) {
      return absl::OkStatus();
    }
    set_flag_locked(kFlagCancelRequested, true);
    if (cold_ != nullptr) {
      callbacks = cold_->cancel_callbacks;
      children.assign(cold_->children.begin(), cold_->children.end());
      acquired_permit = std::move(cold_->acquired_permit);
      acquired_limiter = std::exchange(cold_->acquired_limiter, nullptr);
    }
    mode = mode_locked();
    if (mode == Mode::kCall) {
      dispatch_->cancellation_pending = true;
      switch (dispatch_->send_phase) {
        case DispatchState::SendPhase::kPreparing:
          dispatch_->send_phase = DispatchState::SendPhase::kAborted;
          dispatch_->peer_finished = true;
          cancel_send_remote = false;
          cancel_remove_from_session = true;
          break;
        case DispatchState::SendPhase::kSending:
          dispatch_->deferred_remote_cancel = true;
          cancel_send_remote = false;
          cancel_remove_from_session = false;
          break;
        case DispatchState::SendPhase::kSent:
          cancel_send_remote = true;
          cancel_remove_from_session = false;
          break;
        case DispatchState::SendPhase::kAborted:
          dispatch_->peer_finished = true;
          cancel_send_remote = false;
          cancel_remove_from_session = true;
          break;
      }
    }
    task = task_;
  }
  acquired_permit.Release();
  absl::Status first;
  for (auto& callback : callbacks) {
    KeepFirstError(callback(shared_from_this()), &first);
  }
  for (const auto& child : children) {
    KeepFirstError(child->Cancel(), &first);
  }

  if (mode == Mode::kCall) {
    absl::Status cancelled = CancelledStatus();
    SetDispatchStatus(cancelled);
    if (cancel_send_remote) {
      KeepFirstError(SendRemoteCancel(), &first);
    }
    CompleteCall(cancelled, cancel_remove_from_session);
    std::shared_ptr<Action> self = shared_from_this();
    a11::Schedule([self, cancelled = std::move(cancelled)]() mutable {
      self->AbortLocalCallOutputs(cancelled);
      self->FinishCallCleanup(/*peer_finished=*/false,
                              /*cancellation_finished=*/true);
    });
  } else if (mode == Mode::kRun) {
    if (task.valid()) {
      KeepFirstError(task.Cancel(), &first);
    }
    StartFinish(CancelledStatus());
  } else if (mode == Mode::kNone) {
    std::optional<a11::Promise<a11::Unit>> done_promise;
    std::shared_ptr<Action> parent;
    std::shared_ptr<const ActionHandler> released_handler;
    a11::Task released_task;
    std::vector<OnActionCancelled> released_callbacks;
    const absl::Status cancelled = CancelledStatus();
    {
      thread::internal::SpinLockGuard lock(&mu_);
      set_mode_locked(Mode::kCancelled);
      completion_status_ = cancelled;
      set_flag_locked(kFlagHasCompletionStatus, true);
      done_promise = std::exchange(done_promise_, std::nullopt);
      released_handler = std::exchange(handler_, nullptr);
      released_task = std::exchange(task_, a11::Task{});
      if (cold_ != nullptr) {
        parent = cold_->parent.lock();
        released_callbacks.swap(cold_->cancel_callbacks);
      }
    }
    if (done_promise.has_value()) {
      done_promise->SetValue(a11::Unit{}).IgnoreError();
    }
    if (parent != nullptr) {
      std::shared_ptr<Action> self = shared_from_this();
      thread::internal::SpinLockGuard lock(&parent->mu_);
      if (parent->cold_ != nullptr) {
        parent->cold_->children.erase(self);
      }
    }
  }
  return first;
}

absl::Status Action::SetOnCancelled(OnActionCancelled callback) {
  if (!callback) {
    return absl::InvalidArgumentError("callback must be callable");
  }
  OnActionCancelled guarded = internal::GuardOnCancelled(std::move(callback));
  thread::internal::SpinLockGuard lock(&mu_);
  EnsureColdStateLocked().cancel_callbacks.push_back(std::move(guarded));
  return absl::OkStatus();
}

bool Action::IsDone() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return flag_locked(kFlagHasCompletionStatus);
}

bool Action::HasBeenRun() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return mode_locked() == Mode::kRun;
}

bool Action::HasBeenCalled() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return mode_locked() == Mode::kCall;
}

bool Action::Cancelled() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return flag_locked(kFlagCancelRequested) ||
         (flag_locked(kFlagHasCompletionStatus) &&
          completion_status_.code() == absl::StatusCode::kCancelled);
}

absl::Status Action::GetStatus() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return flag_locked(kFlagHasCompletionStatus) ? completion_status_
                                               : absl::OkStatus();
}

std::optional<absl::Status> Action::GetDispatchStatus() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return dispatch_ != nullptr ? dispatch_->status : std::nullopt;
}

absl::Status Action::Begin(Mode mode) {
  thread::internal::SpinLockGuard lock(&mu_);
  return BeginLocked(mode);
}

absl::Status Action::BeginLocked(Mode mode) {
  if (flag_locked(kFlagCancelRequested)) {
    return CancelledStatus();
  }
  if (mode_locked() != Mode::kNone) {
    return absl::FailedPreconditionError("Action has already started");
  }
  if (cold_ != nullptr && !cold_->headers.empty()) {
    const auto stream_scope = cold_->headers.find(kStreamScopeHeader);
    if (stream_scope != cold_->headers.end()) {
      ABSL_RETURN_IF_ERROR(data::ValidateName(stream_scope->second));
      set_flag_locked(kFlagStreamsEnabled, true);
      if (mode == Mode::kRun && cold_->parent.expired()) {
        EnsurePortOverridesLocked().outputs.insert_or_assign(
            std::string(kActionStreamsOutput), stream_scope->second);
      }
    }
  }
  if (mode == Mode::kCall) {
    dispatch_ = std::make_unique<DispatchState>();
  }
  set_mode_locked(mode);
  if (mode == Mode::kCall && (flag_locked(kFlagStreamsEnabled) ||
                              HasHeaderLocked(kStreamScopeHeader))) {
    set_flag_locked(kFlagStreamsEnabled, true);
    EnsureColdStateLocked().headers.insert_or_assign(
        std::string(kStreamScopeHeader), OutputIdLocked(kActionStreamsOutput));
  }
  return absl::OkStatus();
}

obs::Span Action::MakeChildSpan(std::string_view name, obs::SpanKind kind) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ == nullptr) {
    return obs::Span{};
  }
  return obs::Tracer::StartChildSpan(name, kind, *span_);
}

absl::Status Action::StartActionSpan(Mode mode) {
  std::shared_ptr<Action> parent;
  data::ByteMap headers;
  std::string name;
  std::string id;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (span_ != nullptr && span_->IsRecording()) {
      return absl::OkStatus();
    }
    parent = cold_ != nullptr ? cold_->parent.lock() : nullptr;
    if (parent != nullptr) {
      if (!obs::IsConfigured()) {
        return absl::OkStatus();
      }
    } else {
      if (!HasTraceHeadersLocked()) {
        return absl::OkStatus();
      }
      headers = cold_->headers;
    }
    name = schema_->name;
    id = id_;
  }
  // Calls are client spans, nested runs are internal spans, and root runs are
  // server spans.
  const obs::SpanKind kind = mode == Mode::kCall ? obs::SpanKind::kClient
                             : parent != nullptr ? obs::SpanKind::kInternal
                                                 : obs::SpanKind::kServer;

  obs::Span span;
  if (parent != nullptr) {
    // Continue an in-process parent's live span without consulting headers.
    span = parent->MakeChildSpan(name, kind);
  } else {
    absl::StatusOr<std::optional<obs::TraceContext>> context =
        obs::ExtractTraceContext(headers);
    if (!context.ok()) {
      // Reserved OTel headers are present but inconsistent -> fail the action.
      return context.status();
    }
    if (!context->has_value()) {
      // No trace context -> emit no telemetry.
      return absl::OkStatus();
    }
    span = obs::Tracer::StartSpan(name, kind, &context->value());
  }

  if (span.IsRecording()) {
    span.SetAttribute("a11.action.name", name);
    span.SetAttribute("a11.action.id", id);
    span.SetAttribute("a11.action.mode",
                      (mode == Mode::kCall) ? "call" : "run");
  }
  if (span.IsRecording() || !span.TraceIdHex().empty()) {
    std::unique_ptr<obs::Span> boxed =
        std::make_unique<obs::Span>(std::move(span));
    std::unique_ptr<obs::Span> previous;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      previous = std::exchange(span_, std::move(boxed));
    }
  }
  // A nested Call is a call the parent made: record it as an event on the
  // caller's span too (requirement: action calls are registered as events).
  if (mode == Mode::kCall && parent != nullptr) {
    parent->RecordActionCallEvent(name, id);
  }
  return absl::OkStatus();
}

void Action::RecordActionCallEvent(std::string_view name, std::string_view id) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ == nullptr || !span_->IsRecording()) {
    return;
  }
  span_->AddEvent("a11.action.call", {{"a11.action.name", std::string(name)},
                                      {"a11.action.id", std::string(id)}});
}

std::string Action::TraceId() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return span_ != nullptr ? span_->TraceIdHex() : std::string{};
}

std::string Action::SpanId() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return span_ != nullptr ? span_->SpanIdHex() : std::string{};
}

void Action::SetSpanAttribute(std::string_view key, std::string_view value) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ != nullptr) {
    span_->SetAttribute(key, value);
  }
}

void Action::SetSpanAttribute(std::string_view key, std::int64_t value) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ != nullptr) {
    span_->SetAttribute(key, value);
  }
}

void Action::SetSpanAttribute(std::string_view key, bool value) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ != nullptr) {
    span_->SetAttribute(key, value);
  }
}

void Action::SetSpanAttribute(std::string_view key, double value) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ != nullptr) {
    span_->SetAttribute(key, value);
  }
}

void Action::SetSpanName(std::string_view name) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ != nullptr) {
    span_->UpdateName(name);
  }
}

void Action::SetSpanStatus(obs::SpanStatus status,
                           std::string_view description) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (span_ != nullptr) {
    span_->SetStatus(status, description);
  }
  set_flag_locked(kFlagSpanStatusSetByUser, true);
}

void Action::EndActionSpan(const absl::Status& status) {
  std::unique_ptr<obs::Span> span;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    span = std::exchange(span_, nullptr);
  }
  if (span != nullptr && span->IsRecording()) {
    span->SetStatus(status);
    span->End();
  }
}

bool Action::IsOutputPortLocked(std::string_view name) const {
  if (schema_->outputs.find(name) != schema_->outputs.end()) {
    return true;
  }
  return name == kActionStatusOutput || name == kActionDispatchStatusOutput ||
         name == kActionLogOutput || name == kActionStreamsOutput;
}

std::string Action::InputIdLocked(std::string_view name) const {
  if (port_overrides_ != nullptr) {
    const auto found = port_overrides_->inputs.find(name);
    if (found != port_overrides_->inputs.end()) {
      return found->second;
    }
  }
  return absl::StrCat(id_, "#", name);
}

std::string Action::OutputIdLocked(std::string_view name) const {
  if (port_overrides_ != nullptr) {
    const auto found = port_overrides_->outputs.find(name);
    if (found != port_overrides_->outputs.end()) {
      return found->second;
    }
  }
  return absl::StrCat(id_, "#", name);
}

Action::PortOverrides& Action::EnsurePortOverridesLocked() {
  if (port_overrides_ == nullptr) {
    port_overrides_ = std::make_unique<PortOverrides>();
  }
  return *port_overrides_;
}

Action::StreamState& Action::EnsureStreamStateLocked() {
  if (stream_state_ == nullptr) {
    stream_state_ = std::make_unique<StreamState>();
  }
  return *stream_state_;
}

Action::ColdState& Action::EnsureColdStateLocked() {
  if (cold_ == nullptr) {
    cold_ = std::make_unique<ColdState>();
  }
  return *cold_;
}

bool Action::HasHeaderLocked(std::string_view folded_name) const {
  return cold_ != nullptr && cold_->headers.contains(folded_name);
}

bool Action::HasTraceHeadersLocked() const {
  return cold_ != nullptr && HasTraceHeaders(cold_->headers);
}

void Action::MarkInputSuppliedLocked(std::string_view name) {
  if (schema_->inputs.size() <= 64u) {
    if (const std::optional<size_t> ordinal = FindInputOrdinal(*schema_, name);
        ordinal.has_value()) {
      supplied_inputs_mask_ |= (std::uint64_t{1} << *ordinal);
      return;
    }
  }
  EnsureColdStateLocked().supplied_inputs_overflow.emplace(name);
}

bool Action::IsInputSuppliedLocked(std::string_view name) const {
  if (schema_->inputs.size() <= 64u) {
    if (const std::optional<size_t> ordinal = FindInputOrdinal(*schema_, name);
        ordinal.has_value()) {
      return (supplied_inputs_mask_ & (std::uint64_t{1} << *ordinal)) != 0u;
    }
  }
  return cold_ != nullptr && cold_->supplied_inputs_overflow.contains(name);
}

bool Action::IsInputSuppliedAtLocked(size_t ordinal,
                                     std::string_view name) const {
  if (schema_->inputs.size() <= 64u && ordinal < 64u) {
    return (supplied_inputs_mask_ & (std::uint64_t{1} << ordinal)) != 0u;
  }
  return cold_ != nullptr && cold_->supplied_inputs_overflow.contains(name);
}

std::shared_ptr<ReferenceMirrorRegistry> Action::MirrorRegistry() {
  std::shared_ptr<net::WireStream> stream;
  std::vector<std::string> direct;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (cold_ != nullptr && cold_->reference_mirrors != nullptr) {
      return cold_->reference_mirrors;
    }
    stream = stream_;
    if (mode_locked() == Mode::kRun && cold_ != nullptr &&
        cold_->parent.expired()) {
      const auto found = cold_->headers.find(kStreamStorageHeader);
      if (found != cold_->headers.end()) {
        for (const auto id : absl::StrSplit(found->second, ',')) {
          if (!id.empty()) {
            direct.emplace_back(id);
          }
        }
      }
    }
  }
  std::shared_ptr<ReferenceMirrorRegistry> created =
      std::make_shared<ReferenceMirrorRegistry>(std::move(stream),
                                                std::move(direct));
  std::shared_ptr<ReferenceMirrorRegistry> extra;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    ColdState& cold = EnsureColdStateLocked();
    if (cold.reference_mirrors == nullptr) {
      cold.reference_mirrors = created;
      return created;
    }
    extra = std::move(created);
    return cold.reference_mirrors;
  }
}

absl::Status Action::AttachStreamIfRequested(
    const std::shared_ptr<nodes::AsyncNode>& node, bool bind) {
  if (!bind) {
    return absl::OkStatus();
  }
  std::shared_ptr<net::WireStream> stream;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    stream = stream_;
  }
  if (stream == nullptr) {
    return absl::OkStatus();
  }
  const auto registry = MirrorRegistry();
  std::weak_ptr<nodes::NodeMap> source_map = node->Owner();
  ABSL_RETURN_IF_ERROR(node->AttachStream(
      stream,
      [registry, source_map](
          const data::NodeRef& reference) -> absl::StatusOr<data::NodeRef> {
        return registry->Rewrite(reference, source_map.lock());
      }));

  thread::internal::SpinLockGuard lock(&mu_);
  AddPortBindingFlag(&port_bindings_, node, PortBinding::kStreamBound);
  return absl::OkStatus();
}

absl::Status Action::ValidateMessagePorts(
    const std::vector<data::Port>& ports,
    const absl::flat_hash_map<std::string, ActionPortSchema>& schema_ports,
    std::string_view kind) const {
  absl::flat_hash_set<std::string> seen;
  for (const data::Port& port : ports) {
    ABSL_RETURN_IF_ERROR(port.Validate());
    if (schema_ports.find(port.name) == schema_ports.end()) {
      return absl::FailedPreconditionError(
          absl::StrCat("Unknown Action ", kind, " port '", port.name, "'"));
    }
    if (!seen.insert(port.name).second) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Action ", kind, " port '", port.name, "' is duplicated"));
    }
  }
  return absl::OkStatus();
}

void Action::RunHandler(const std::shared_ptr<ActionLimiter>& limiter) {
  absl::Status status;
  a11::Semaphore::Permit permit;
  if (limiter != nullptr) {
    absl::StatusOr<a11::Semaphore::Permit> acquired = limiter->AcquirePermit();
    if (acquired.ok()) {
      permit = *std::move(acquired);
    } else {
      status = acquired.status();
    }
  }
  if (status.ok()) {
    std::shared_ptr<const ActionHandler> handler;
    bool cancelled = false;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      handler = handler_;
      cancelled = flag_locked(kFlagCancelRequested);
    }
    if (cancelled || thread::Cancelled()) {
      status = CancelledStatus();
    } else if (handler == nullptr) {
      status = absl::FailedPreconditionError("Action handler has not been set");
    } else if (absl::Status autofill = ApplyInputAutofills(); !autofill.ok()) {
      status = std::move(autofill);
    } else {
      const a11::Task handler_task = (*handler)(shared_from_this());
      status = handler_task.Await().status();
      if (thread::Cancelled()) {
        // Await cancellation stops this fiber, but the awaited future may be
        // backed by an asyncio Task on another thread. Propagate explicitly
        // so Python handlers run their cancellation/finally cleanup too.
        handler_task.Cancel().IgnoreError();
        status = CancelledStatus();
      }
    }
  }
  permit.Release();
  if (status.code() == absl::StatusCode::kCancelled) {
    status = CancelledStatus();
  }
  StartFinish(std::move(status));
}

absl::Status Action::ApplyInputAutofills() {
  std::vector<
      std::pair<std::string, std::vector<std::optional<data::NodeFragment>>>>
      work;
  std::shared_ptr<nodes::NodeMap> node_map;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (flag_locked(kFlagInputAutofillsApplied)) {
      return absl::OkStatus();
    }
    if (!flag_locked(kFlagHasInputAutofills)) {
      set_flag_locked(kFlagInputAutofillsApplied, true);
      return absl::OkStatus();
    }
    node_map = node_map_;
    for (const auto& [name, port] : schema_->inputs) {
      if (port.autofills.empty()) {
        continue;
      }
      work.emplace_back(InputIdLocked(name), port.autofills);
    }
  }
  if (work.empty()) {
    thread::internal::SpinLockGuard lock(&mu_);
    set_flag_locked(kFlagInputAutofillsApplied, true);
    return absl::OkStatus();
  }
  if (node_map == nullptr) {
    return absl::FailedPreconditionError(
        "Action has no NodeMap to apply input autofills");
  }

  // First pass: every autofilled input must be empty and writable before it is
  // filled, so a peer cannot smuggle data into a receiver-autofilled input
  // ahead of (or racing) the ActionMessage that authorizes it.
  std::vector<std::shared_ptr<nodes::AsyncNode>> nodes;
  nodes.reserve(work.size());
  std::vector<a11::Future<bool>> checks;
  checks.reserve(work.size());
  std::vector<a11::Future<size_t>> sizes;
  sizes.reserve(work.size());
  for (const auto& node_id : work | std::views::keys) {
    ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> node,
                          node_map->Get(node_id));
    checks.push_back(node->IsWritable());
    sizes.push_back(node->GetChunkStore()->Size());
    nodes.push_back(std::move(node));
  }
  const std::vector<absl::StatusOr<bool>> writable = a11::AwaitAll(checks);
  const std::vector<absl::StatusOr<size_t>> sizes_now = a11::AwaitAll(sizes);
  for (size_t index = 0; index < work.size(); ++index) {
    const std::string& node_id = work[index].first;
    ABSL_RETURN_IF_ERROR(writable[index].status());
    if (!*writable[index]) {
      return absl::FailedPreconditionError(
          absl::StrCat("Autofilled input '", node_id, "' is not writable"));
    }
    ABSL_RETURN_IF_ERROR(sizes_now[index].status());
    if (*sizes_now[index] != 0) {
      return absl::FailedPreconditionError(absl::StrCat(
          "Autofilled input '", node_id, "' already contains data"));
    }
  }
  {
    thread::internal::SpinLockGuard lock(&mu_);
    for (const std::shared_ptr<nodes::AsyncNode>& node : nodes) {
      AddPortBindingFlag(&port_bindings_, node, PortBinding::kInput);
    }
  }

  // Second pass: write and close each autofilled input.
  std::vector<absl::AnyInvocable<absl::Status() &&>> fills;
  fills.reserve(work.size());
  for (size_t index = 0; index < work.size(); ++index) {
    fills.emplace_back([node = nodes[index],
                        entry = &work[index]]() -> absl::Status {
      for (const std::optional<data::NodeFragment>& autofill : entry->second) {
        // A missing fragment is a null final marker, mirroring Finalize().
        if (!autofill.has_value()) {
          ABSL_RETURN_IF_ERROR(
              node->Finalize({.wait = true, .close = false}).Await().status());
          continue;
        }
        data::NodeFragment fragment = *autofill;
        fragment.id = entry->first;
        ABSL_RETURN_IF_ERROR(
            node->PutFragment(std::move(fragment)).Await().status());
      }
      return node->Close().Await().status();
    });
  }
  ABSL_RETURN_IF_ERROR(a11::RunAllToCompletion(std::move(fills)));
  thread::internal::SpinLockGuard lock(&mu_);
  set_flag_locked(kFlagInputAutofillsApplied, true);
  return absl::OkStatus();
}

std::vector<data::NodeFragment> Action::CollectAutofillFragments() const {
  std::vector<data::NodeFragment> fragments;
  thread::internal::SpinLockGuard lock(&mu_);
  if (!flag_locked(kFlagHasInputAutofills)) {
    return fragments;
  }
  for (const auto& [name, port] : schema_->inputs) {
    if (port.autofills.empty()) {
      continue;
    }
    const std::string node_id = InputIdLocked(name);
    const size_t start = fragments.size();
    for (const std::optional<data::NodeFragment>& autofill : port.autofills) {
      data::NodeFragment fragment;
      if (autofill.has_value()) {
        fragment = *autofill;
      } else {
        // A missing fragment is a null final marker, mirroring Finalize().
        fragment.data = data::Chunk{
            .metadata = data::ChunkMetadata{
                .mimetype = std::string("application/octet-stream")}};
      }
      fragment.id = node_id;
      fragments.push_back(std::move(fragment));
    }
    // The last fragment must close the remote input node, since a called
    // Action cannot drain and close it over the wire.
    if (fragments.size() > start) {
      fragments.back().continued = false;
    }
  }
  return fragments;
}

void Action::BeginCoalescedDispatch(std::shared_ptr<net::WireStream> stream,
                                    size_t max_single_message_size) {
  std::unique_ptr<CoalesceState> next = std::make_unique<CoalesceState>();
  next->thread_id = std::this_thread::get_id();
  next->fiber = thread::GetPerThreadFiberPtr();
  next->stream = std::move(stream);
  next->max_message_size = max_single_message_size;
  std::unique_ptr<CoalesceState> previous;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    previous = std::exchange(coalesce_, std::move(next));
  }
}

void Action::AbortCoalescedDispatch() {
  std::unique_ptr<CoalesceState> previous;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    previous = std::exchange(coalesce_, nullptr);
  }
}

bool Action::TryCoalescedInlineFinish() {
  std::shared_ptr<net::WireStream> stream;
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<const ActionSchema> schema;
  StackId action_id;
  std::optional<PortOverrides> overrides;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> deferred_outputs;
  size_t max_single_message_size = net::kMaxSingleMessageSize;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (coalesce_ == nullptr ||
        std::this_thread::get_id() != coalesce_->thread_id ||
        thread::GetPerThreadFiberPtr() != coalesce_->fiber ||
        stream_ == nullptr || stream_ != coalesce_->stream ||
        node_map_ == nullptr || flag_locked(kFlagStreamsEnabled) ||
        stream_state_ != nullptr ||
        HasAnyPortBindingWithFlag(port_bindings_, PortBinding::kStreamBound) ||
        (cold_ != nullptr && !cold_->children.empty()) ||
        HasHeaderLocked(kStreamScopeHeader)) {
      return false;
    }
    stream = stream_;
    node_map = node_map_;
    schema = schema_;
    action_id.Assign(id_);
    if (port_overrides_ != nullptr) {
      overrides = *port_overrides_;
    }
    deferred_outputs = coalesce_->deferred_output_stream_binds;
    max_single_message_size = coalesce_->max_message_size;
  }

  const auto* output_overrides =
      overrides.has_value() ? &overrides->outputs : nullptr;
  char port_buf[256];
  std::string port_overflow;

  absl::StatusOr<data::Chunk> ok_status_chunk = StatusToChunk(absl::OkStatus());
  if (!ok_status_chunk.ok()) {
    return false;
  }
  absl::StatusOr<data::Chunk> ok_close_chunk =
      data::MakeStatusChunk(absl::OkStatus(), /*closing=*/true);
  if (!ok_close_chunk.ok()) {
    return false;
  }

  const std::string_view dispatch_id_view =
      ResolvePortId(output_overrides, action_id.view(),
                    kActionDispatchStatusOutput, port_buf, &port_overflow);
  data::WireMessage reply;
  reply.node_fragments.reserve(schema->outputs.size() * 2 + 4);
  reply.node_fragments.push_back(data::NodeFragment{
      .id = std::string(dispatch_id_view),
      .data = *ok_status_chunk,
      .seq = 0,
      .continued = false,
  });

  const bool preserves_objects = stream->PreservesObjects();
  size_t approx_bytes = reply.ApproxBytes();
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> nodes_to_close;

  auto add_approx = [&](size_t added) {
    if (added > std::numeric_limits<size_t>::max() - approx_bytes) {
      approx_bytes = std::numeric_limits<size_t>::max();
    } else {
      approx_bytes += added;
    }
    return approx_bytes <= max_single_message_size;
  };

  auto inspect_output_port = [&](std::string_view port_name) -> bool {
    const std::string_view id_view =
        ResolvePortId(output_overrides, action_id.view(), port_name, port_buf,
                      &port_overflow);
    const std::string id(id_view);
    absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> found =
        node_map->GetIfExistsValidated(id_view);
    if (!found.ok()) {
      return false;
    }
    if (*found != nullptr) {
      const std::shared_ptr<nodes::AsyncNode>& node = *found;
      const std::shared_ptr<stores::ChunkStore> store = node->GetChunkStore();
      if (!store->SupportsSyncFastPath()) {
        return false;
      }
      const std::optional<std::optional<absl::Status>> write_status =
          store->TryGetWriteStatusSync();
      if (!write_status.has_value()) {
        return false;
      }
      if (write_status->has_value() && !(*write_status)->ok()) {
        return false;
      }
      if (ContainsNode(deferred_outputs, node)) {
        absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> writer =
            node->writer();
        if (!writer.ok() || (*writer)->queue_size() != 0) {
          return false;
        }
        for (std::uint64_t arrival = 0;; ++arrival) {
          std::optional<absl::StatusOr<data::NodeFragment>> fetched =
              store->TryGetByArrivalOrderSync(arrival);
          if (!fetched.has_value()) {
            break;
          }
          if (!fetched->ok()) {
            if (absl::IsNotFound(fetched->status())) {
              break;
            }
            return false;
          }
          data::NodeFragment fragment = *std::move(*fetched);
          if (std::holds_alternative<data::NodeRef>(fragment.data)) {
            return false;
          }
          if (!preserves_objects) {
            auto* chunk = std::get_if<data::Chunk>(&fragment.data);
            if (chunk != nullptr && !chunk->Materialize().ok()) {
              return false;
            }
          }
          if (!add_approx(fragment.ApproxBytes())) {
            return false;
          }
          reply.node_fragments.push_back(std::move(fragment));
        }
      }
      if (!write_status->has_value()) {
        nodes_to_close.push_back(node);
      }
    }
    data::NodeFragment close_fragment{
        .id = id,
        .data = *ok_close_chunk,
        .seq = 0,
        .continued = false,
    };
    if (!add_approx(close_fragment.ApproxBytes())) {
      return false;
    }
    reply.node_fragments.push_back(std::move(close_fragment));
    return true;
  };

  for (const auto& name : schema->outputs | std::views::keys) {
    if (name == kActionStatusOutput || name == kActionDispatchStatusOutput ||
        name == kActionStreamsOutput || name == kActionLogOutput) {
      continue;
    }
    if (!inspect_output_port(name)) {
      return false;
    }
  }
  if (!inspect_output_port(kActionLogOutput)) {
    return false;
  }

  const std::string status_id(ResolvePortId(output_overrides, action_id.view(),
                                            kActionStatusOutput, port_buf,
                                            &port_overflow));
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> existing_status =
      node_map->GetIfExistsValidated(status_id);
  if (!existing_status.ok()) {
    return false;
  }
  if (*existing_status != nullptr) {
    if (!(*existing_status)->GetChunkStore()->SupportsSyncFastPath()) {
      return false;
    }
    a11::Future<bool> writable = (*existing_status)->IsWritable();
    if (!writable.IsReady()) {
      return false;
    }
    const absl::StatusOr<bool> is_writable = writable.Await();
    if (!is_writable.ok() || !*is_writable) {
      return false;
    }
  }

  data::NodeFragment status_fragment{
      .id = status_id,
      .data = *ok_status_chunk,
      .seq = 0,
      .continued = false,
  };
  data::NodeFragment status_close_fragment{
      .id = status_id,
      .data = *ok_close_chunk,
      .seq = 0,
      .continued = false,
  };
  if (!add_approx(status_fragment.ApproxBytes()) ||
      !add_approx(status_close_fragment.ApproxBytes())) {
    return false;
  }
  reply.node_fragments.push_back(std::move(status_fragment));
  reply.node_fragments.push_back(std::move(status_close_fragment));

  if (!preserves_objects) {
    const size_t conservative_overhead =
        kMsgpackFragmentOverheadBytes * (reply.node_fragments.size() + 1);
    if (conservative_overhead > max_single_message_size - approx_bytes) {
      absl::StatusOr<data::Bytes> encoded = reply.ToMsgpack();
      if (!encoded.ok() || encoded->size() > max_single_message_size) {
        return false;
      }
    }
  }

  // All checks succeeded: commit local node closures and publish reply.
  for (const auto& node : nodes_to_close) {
    a11::Task closed = node->Close();
    if (!closed.IsReady() || !closed.Await().ok()) {
      return false;
    }
  }
  bool status_written = false;
  if (*existing_status != nullptr) {
    a11::Task finalized =
        (*existing_status)
            ->Finalize(*ok_status_chunk,
                       {.wait = true, .close = true, .seq = 0});
    if (!finalized.IsReady() || !finalized.Await().ok()) {
      return false;
    }
    status_written = true;
  }

  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> cleared_deferred;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (coalesce_ == nullptr) {
      return false;
    }
    set_flag_locked(kFlagOutputsFinished, true);
    outputs_final_status_ = absl::OkStatus();
    if (status_written) {
      set_flag_locked(kFlagStatusNodeWritten, true);
    }
    cleared_deferred.swap(coalesce_->deferred_output_stream_binds);
    coalesce_->reply = std::move(reply);
    coalesce_->finish_ready = true;
  }
  return true;
}

absl::Status Action::FinishCoalescedDispatch(
    const std::shared_ptr<net::WireStream>& stream) {
  std::unique_ptr<CoalesceState> coalesce;
  std::string dispatch_id;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    coalesce = std::exchange(coalesce_, nullptr);
    if (coalesce == nullptr) {
      return absl::OkStatus();
    }
    if (!coalesce->finish_ready) {
      dispatch_id = OutputIdLocked(kActionDispatchStatusOutput);
    }
  }

  if (coalesce->finish_ready) {
    const absl::Status sent = stream->SendValidated(std::move(coalesce->reply));
    CompleteFinishRun(sent.ok() ? absl::OkStatus() : sent);
    return sent;
  }

  ABSL_ASSIGN_OR_RETURN(data::Chunk dispatch_chunk,
                        StatusToChunk(absl::OkStatus()));
  data::WireMessage report;
  report.node_fragments.push_back(data::NodeFragment{
      .id = std::move(dispatch_id),
      .data = std::move(dispatch_chunk),
      .seq = 0,
      .continued = false,
  });

  std::vector<data::NodeFragment> early_fragments;
  std::vector<std::shared_ptr<nodes::AsyncNode>> newly_bound;
  if (!coalesce->deferred_output_stream_binds.empty()) {
    const bool preserves_objects = stream->PreservesObjects();
    const std::shared_ptr<ReferenceMirrorRegistry> registry = MirrorRegistry();
    for (const auto& node : coalesce->deferred_output_stream_binds) {
      const absl::StatusOr<std::string> node_id = node->GetId();
      if (!node_id.ok()) {
        return node_id.status();
      }
      absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> writer =
          node->writer();
      if (!writer.ok()) {
        return writer.status();
      }
      std::weak_ptr<nodes::NodeMap> source_map_weak = node->Owner();
      absl::StatusOr<stores::ChunkStoreWriter::AttachedSnapshot> snapshot =
          (*writer)->AttachStreamAndSnapshotExisting(
              stream,
              [registry, source_map_weak](const data::NodeRef& reference)
                  -> absl::StatusOr<data::NodeRef> {
                return registry->Rewrite(reference, source_map_weak.lock());
              });
      if (!snapshot.ok()) {
        return snapshot.status();
      }
      if (snapshot->stream_attached) {
        newly_bound.push_back(node);
      }
      const std::shared_ptr<nodes::NodeMap> source_map = node->Owner();
      for (data::NodeFragment& fragment : snapshot->fragments) {
        if (auto* reference = std::get_if<data::NodeRef>(&fragment.data)) {
          ABSL_ASSIGN_OR_RETURN(data::NodeRef rewritten,
                                registry->Rewrite(*reference, source_map));
          fragment.data = std::move(rewritten);
        } else if (!preserves_objects) {
          if (auto* chunk = std::get_if<data::Chunk>(&fragment.data)) {
            ABSL_RETURN_IF_ERROR(chunk->Materialize());
          }
        }
        early_fragments.push_back(std::move(fragment));
      }
      if (snapshot->closed_status.has_value() &&
          snapshot->closed_status->ok()) {
        ABSL_ASSIGN_OR_RETURN(
            data::Chunk close_chunk,
            data::MakeStatusChunk(absl::OkStatus(), /*closing=*/true));
        early_fragments.push_back(data::NodeFragment{
            .id = *node_id,
            .data = std::move(close_chunk),
            .seq = 0,
            .continued = false,
        });
      }
    }
    if (!newly_bound.empty()) {
      thread::internal::SpinLockGuard lock(&mu_);
      for (const auto& node : newly_bound) {
        AddPortBindingFlag(&port_bindings_, node, PortBinding::kStreamBound);
      }
    }
  }

  ABSL_ASSIGN_OR_RETURN(
      std::vector<data::WireMessage> messages,
      PackFragmentsRespectingLimit(
          std::move(report), std::move(early_fragments),
          stream->PreservesObjects(), coalesce->max_message_size));
  absl::Status send_status;
  for (data::WireMessage& message : messages) {
    send_status = stream->Send(std::move(message));
    if (!send_status.ok()) {
      break;
    }
  }

  if (coalesce->deferred_finish_status.has_value()) {
    std::shared_ptr<Action> self = shared_from_this();
    a11::Schedule([self, status = std::move(
                             *coalesce->deferred_finish_status)]() mutable {
      self->FinishRun(std::move(status)).IgnoreError();
    });
  }
  return send_status;
}

bool Action::TryCoalescedFinishRun(absl::Status* absl_nonnull final_status) {
  if (!final_status->ok()) {
    return false;
  }
  std::shared_ptr<net::WireStream> stream;
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<const ActionSchema> schema;
  StackId action_id;
  std::optional<PortOverrides> overrides;
  std::vector<std::shared_ptr<nodes::AsyncNode>> bound_nodes;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (stream_ == nullptr || node_map_ == nullptr ||
        flag_locked(kFlagStreamsEnabled) || stream_state_ != nullptr ||
        (cold_ != nullptr && !cold_->children.empty()) ||
        HasHeaderLocked(kStreamScopeHeader)) {
      return false;
    }
    stream = stream_;
    node_map = node_map_;
    schema = schema_;
    action_id.Assign(id_);
    if (port_overrides_ != nullptr) {
      overrides = *port_overrides_;
    }
    CollectPortBindingsWithFlag(port_bindings_, PortBinding::kStreamBound,
                                &bound_nodes);
  }

  // Drain every already-stream-bound node so any in-flight data tees are
  // handed to the stream before close markers and __status__.
  for (const auto& node : bound_nodes) {
    const absl::Status drained = node->WaitForBufferToDrain().Await().status();
    if (!drained.ok()) {
      *final_status = drained;
      return false;
    }
  }

  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (stream_ != stream || flag_locked(kFlagStreamsEnabled) ||
        stream_state_ != nullptr ||
        (cold_ != nullptr && !cold_->children.empty())) {
      return false;
    }
    // Check if any new stream-bound node appeared while draining.
    if (CountPortBindingsWithFlag(port_bindings_, PortBinding::kStreamBound) !=
        bound_nodes.size()) {
      return false;
    }
    for (const auto& node : bound_nodes) {
      if (!HasPortBindingWithFlag(port_bindings_, node,
                                  PortBinding::kStreamBound)) {
        return false;
      }
    }
    set_flag_locked(kFlagOutputsFinished, true);
    outputs_final_status_ = absl::OkStatus();
  }

  // Detach the stream from already-drained output nodes synchronously so local
  // Close() does not emit individual 1-fragment close WireMessages and
  // DetachBoundStreamNodes() has no fibers to spawn.
  absl::flat_hash_set<std::string> already_closed_and_teed;
  for (const auto& node : bound_nodes) {
    const absl::StatusOr<std::string> id = node->GetId();
    const std::optional<std::optional<absl::Status>> write_status =
        node->GetChunkStore()->TryGetWriteStatusSync();
    if (id.ok() && write_status.has_value() && write_status->has_value() &&
        (*write_status)->ok()) {
      already_closed_and_teed.insert(*id);
    }
    node->DetachStream(stream).IgnoreError();
  }
  {
    absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> dropped;
    thread::internal::SpinLockGuard lock(&mu_);
    for (const auto& node : bound_nodes) {
      ClearPortBindingFlag(&port_bindings_, node, PortBinding::kStreamBound,
                           &dropped);
    }
  }

  absl::StatusOr<data::Chunk> ok_status_chunk = StatusToChunk(absl::OkStatus());
  if (!ok_status_chunk.ok()) {
    *final_status = ok_status_chunk.status();
    return false;
  }
  absl::StatusOr<data::Chunk> ok_close_chunk =
      data::MakeStatusChunk(absl::OkStatus(), /*closing=*/true);
  if (!ok_close_chunk.ok()) {
    *final_status = ok_close_chunk.status();
    return false;
  }

  const auto* output_overrides =
      overrides.has_value() ? &overrides->outputs : nullptr;
  char port_buf[256];
  std::string port_overflow;

  std::vector<data::NodeFragment> fragments;
  fragments.reserve(schema->outputs.size() + 3);

  auto finish_port = [&](std::string_view port_name) -> absl::Status {
    const std::string_view id_view =
        ResolvePortId(output_overrides, action_id.view(), port_name, port_buf,
                      &port_overflow);
    if (already_closed_and_teed.contains(id_view)) {
      return absl::OkStatus();
    }
    const std::string id(id_view);
    ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> node,
                          node_map->GetIfExists(id_view));
    if (node != nullptr) {
      ABSL_ASSIGN_OR_RETURN(const bool writable, node->IsWritable().Await());
      if (writable) {
        ABSL_RETURN_IF_ERROR(node->Close().Await().status());
      } else if (node->GetWriterStatus().ok() &&
                 !node->GetWriterAbortStatus().has_value()) {
        std::optional<absl::Status> write_status;
        if (const std::optional<std::optional<absl::Status>> sync_ws =
                node->GetChunkStore()->TryGetWriteStatusSync();
            sync_ws.has_value()) {
          write_status = *sync_ws;
        } else {
          absl::StatusOr<std::optional<absl::Status>> async_ws =
              node->GetChunkStore()->GetWriteStatus().Await();
          if (async_ws.ok()) {
            write_status = *std::move(async_ws);
          }
        }
        if (!write_status.has_value()) {
          // Finalized but not yet closed: close locally so NodeMap::Retire
          // observes write closure cleanly.
          ABSL_RETURN_IF_ERROR(node->Close().Await().status());
        }
      }
    }
    fragments.push_back(data::NodeFragment{
        .id = id,
        .data = *ok_close_chunk,
        .seq = 0,
        .continued = false,
    });
    return absl::OkStatus();
  };

  for (const auto& name : schema->outputs | std::views::keys) {
    if (name == kActionStatusOutput || name == kActionDispatchStatusOutput ||
        name == kActionStreamsOutput || name == kActionLogOutput) {
      continue;
    }
    if (const absl::Status status = finish_port(name); !status.ok()) {
      *final_status = status;
      return false;
    }
  }
  if (const absl::Status log_status = finish_port(kActionLogOutput);
      !log_status.ok()) {
    *final_status = log_status;
    return false;
  }

  const std::string status_id(ResolvePortId(output_overrides, action_id.view(),
                                            kActionStatusOutput, port_buf,
                                            &port_overflow));
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> existing_status =
      node_map->GetIfExistsValidated(status_id);
  if (!existing_status.ok()) {
    *final_status = existing_status.status();
    return false;
  }
  if (*existing_status != nullptr) {
    absl::StatusOr<bool> writable = (*existing_status)->IsWritable().Await();
    if (!writable.ok()) {
      *final_status = writable.status();
      return false;
    }
    if (!*writable) {
      *final_status = absl::FailedPreconditionError(
          "Action status node was already finalized");
      return false;
    }
    const absl::Status finalized =
        (*existing_status)
            ->Finalize(*ok_status_chunk,
                       {.wait = true, .close = true, .seq = 0})
            .Await()
            .status();
    if (!finalized.ok()) {
      *final_status = finalized;
      return false;
    }
    thread::internal::SpinLockGuard lock(&mu_);
    set_flag_locked(kFlagStatusNodeWritten, true);
  }

  fragments.push_back(data::NodeFragment{
      .id = status_id,
      .data = *ok_status_chunk,
      .seq = 0,
      .continued = false,
  });
  fragments.push_back(data::NodeFragment{
      .id = status_id,
      .data = *ok_close_chunk,
      .seq = 0,
      .continued = false,
  });

  const std::shared_ptr<service::Session> session = GetSession();
  const size_t max_single_message_size = session != nullptr
                                             ? session->MaxSingleMessageSize()
                                             : net::kMaxSingleMessageSize;
  absl::StatusOr<std::vector<data::WireMessage>> outgoing =
      PackFragmentsRespectingLimit(data::WireMessage{}, std::move(fragments),
                                   stream->PreservesObjects(),
                                   max_single_message_size);
  if (!outgoing.ok()) {
    *final_status = outgoing.status();
    return false;
  }
  for (data::WireMessage& message : *outgoing) {
    if (message.node_fragments.empty()) {
      continue;
    }
    const absl::Status sent = stream->Send(std::move(message));
    if (!sent.ok()) {
      *final_status = sent;
      return false;
    }
  }
  return true;
}

void Action::StartFinish(absl::Status status) {
  bool can_try_inline = false;
  bool coalescing_active = false;
  bool remote = false;
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<const ActionSchema> schema;
  StackId action_id;
  std::optional<PortOverrides> overrides;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> tracked_outputs;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 4> nodes;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (flag_locked(kFlagFinishing) || flag_locked(kFlagHasCompletionStatus)) {
      return;
    }
    set_flag_locked(kFlagFinishing, true);
    coalescing_active = (coalesce_ != nullptr);
    if (!coalescing_active) {
      can_try_inline = status.ok() && stream_ == nullptr &&
                       !flag_locked(kFlagStreamsEnabled) &&
                       stream_state_ == nullptr &&
                       !HasAnyPortBindingWithFlag(port_bindings_,
                                                  PortBinding::kStreamBound) &&
                       (cold_ == nullptr || cold_->children.empty()) &&
                       !HasHeaderLocked(kStreamScopeHeader);
      if (can_try_inline) {
        set_flag_locked(kFlagOutputsFinished, true);
        outputs_final_status_ = absl::OkStatus();
        node_map = node_map_;
        remote = !session_.expired();
        schema = schema_;
        action_id.Assign(id_);
        if (port_overrides_ != nullptr) {
          overrides = *port_overrides_;
        }
        CollectPortBindingsWithFlag(port_bindings_, PortBinding::kOutput,
                                    &tracked_outputs);
      }
    }
  }

  if (coalescing_active) {
    if (status.ok() && TryCoalescedInlineFinish()) {
      return;
    }
    bool deferred = false;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (coalesce_ != nullptr) {
        coalesce_->deferred_finish_status = status;
        deferred = true;
      }
    }
    if (deferred) {
      return;
    }
  }

  if (can_try_inline) {
    bool fell_back = false;
    absl::Status fallback_status;
    const auto* output_overrides =
        overrides.has_value() ? &overrides->outputs : nullptr;
    char port_buf[256];
    std::string port_overflow;

    const auto collect_port = [&](std::string_view port_name) {
      if (node_map == nullptr || fell_back) {
        return;
      }
      const std::string_view id =
          ResolvePortId(output_overrides, action_id.view(), port_name, port_buf,
                        &port_overflow);
      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node =
          remote ? node_map->Get(std::string(id)) : node_map->GetIfExists(id);
      if (!node.ok()) {
        fell_back = true;
        fallback_status = node.status();
        return;
      }
      if (*node != nullptr &&
          std::find(nodes.begin(), nodes.end(), *node) == nodes.end()) {
        nodes.push_back(*std::move(node));
      }
    };

    for (const auto& name : schema->outputs | std::views::keys) {
      if (name != kActionStatusOutput && name != kActionDispatchStatusOutput &&
          name != kActionStreamsOutput) {
        collect_port(name);
      }
    }
    collect_port(kActionLogOutput);

    if (!fell_back && !tracked_outputs.empty()) {
      for (const auto& node : tracked_outputs) {
        if (std::find(nodes.begin(), nodes.end(), node) != nodes.end()) {
          continue;
        }
        const absl::StatusOr<std::string> id = node->GetId();
        if (!id.ok()) {
          continue;
        }
        bool matched = false;
        for (const auto& name : schema->outputs | std::views::keys) {
          if (name == kActionStatusOutput ||
              name == kActionDispatchStatusOutput ||
              name == kActionStreamsOutput) {
            continue;
          }
          if (*id == ResolvePortId(output_overrides, action_id.view(), name,
                                   port_buf, &port_overflow)) {
            matched = true;
            break;
          }
        }
        if (!matched &&
            *id == ResolvePortId(output_overrides, action_id.view(),
                                 kActionLogOutput, port_buf, &port_overflow)) {
          matched = true;
        }
        if (matched) {
          nodes.push_back(node);
        }
      }
    }

    if (!fell_back) {
      for (const std::shared_ptr<nodes::AsyncNode>& node : nodes) {
        a11::Future<bool> writable = node->IsWritable();
        if (!writable.IsReady()) {
          fell_back = true;
          break;
        }
        absl::StatusOr<bool> is_writable = writable.Await();
        if (!is_writable.ok()) {
          fell_back = true;
          fallback_status = is_writable.status();
          break;
        }
        if (*is_writable) {
          a11::Task closed = node->Close();
          if (!closed.IsReady()) {
            fell_back = true;
            break;
          }
          absl::Status close_status = closed.Await().status();
          if (!close_status.ok()) {
            fell_back = true;
            fallback_status = std::move(close_status);
            break;
          }
        }
      }
    }
    if (!fell_back && node_map != nullptr) {
      const std::string_view status_id =
          ResolvePortId(output_overrides, action_id.view(), kActionStatusOutput,
                        port_buf, &port_overflow);
      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> status_node =
          node_map->GetIfExists(status_id);
      if (!status_node.ok()) {
        fell_back = true;
        fallback_status = status_node.status();
      } else if (*status_node != nullptr) {
        a11::Future<bool> writable = (*status_node)->IsWritable();
        if (!writable.IsReady()) {
          fell_back = true;
        } else {
          absl::StatusOr<bool> is_writable = writable.Await();
          if (!is_writable.ok()) {
            fell_back = true;
            fallback_status = is_writable.status();
          } else if (!*is_writable) {
            fell_back = true;
            fallback_status = absl::FailedPreconditionError(
                "Action status node was already finalized");
          } else {
            absl::StatusOr<data::Chunk> chunk = StatusToChunk(absl::OkStatus());
            if (!chunk.ok()) {
              fell_back = true;
              fallback_status = chunk.status();
            } else {
              a11::Task finalized =
                  (*status_node)
                      ->Finalize(std::move(*chunk),
                                 {.wait = true, .close = true, .seq = 0});
              if (!finalized.IsReady()) {
                std::shared_ptr<Action> self = shared_from_this();
                a11::Schedule(
                    [self, finalized = std::move(finalized)]() mutable {
                      absl::Status fin_status = finalized.Await().status();
                      if (fin_status.ok()) {
                        thread::internal::SpinLockGuard lock(&self->mu_);
                        self->set_flag_locked(kFlagStatusNodeWritten, true);
                      } else {
                        self->FinishOutputNodes(fin_status).IgnoreError();
                        self->CommunicateStatus(fin_status).IgnoreError();
                      }
                      self->CompleteFinishRun(std::move(fin_status));
                    });
                return;
              }
              absl::Status fin_status = finalized.Await().status();
              if (!fin_status.ok()) {
                fell_back = true;
                fallback_status = std::move(fin_status);
              } else {
                thread::internal::SpinLockGuard lock(&mu_);
                set_flag_locked(kFlagStatusNodeWritten, true);
              }
            }
          }
        }
      }
    }
    if (!fell_back) {
      CompleteFinishRun(absl::OkStatus());
      return;
    }
    if (!fallback_status.ok()) {
      status = std::move(fallback_status);
    }
  }

  std::shared_ptr<Action> self = shared_from_this();
  a11::Schedule([self, status = std::move(status)]() mutable {
    self->FinishRun(std::move(status)).IgnoreError();
  });
}

void Action::CompleteFinishRun(absl::Status final_status) {
  {
    std::shared_ptr<nodes::NodeMap> late_node_map;
    std::string late_status_id;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (!flag_locked(kFlagStatusNodeWritten) &&
          flag_locked(kFlagStatusNodeRequested) && node_map_ != nullptr) {
        late_node_map = node_map_;
        late_status_id = OutputIdLocked(kActionStatusOutput);
      }
    }
    if (late_node_map != nullptr) {
      if (auto found = late_node_map->GetIfExists(late_status_id);
          found.ok() && *found != nullptr) {
        MaterializeStatusNode(*found, final_status).IgnoreError();
      }
      thread::internal::SpinLockGuard lock(&mu_);
      set_flag_locked(kFlagStatusNodeWritten, true);
    }
  }

  ReleaseNodesAfterRun().IgnoreError();

  std::optional<a11::Promise<a11::Unit>> done_promise;
  std::shared_ptr<Action> parent;
  std::unique_ptr<obs::Span> span;
  std::shared_ptr<const ActionHandler> released_handler;
  a11::Task released_task;
  std::vector<OnActionCancelled> released_callbacks;
  std::shared_ptr<nodes::NodeMap> raced_node_map;
  std::string raced_status_id;
  bool user_status = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    completion_status_ = final_status;
    set_flag_locked(kFlagHasCompletionStatus, true);
    if (!flag_locked(kFlagStatusNodeWritten) &&
        flag_locked(kFlagStatusNodeRequested) && node_map_ != nullptr) {
      raced_node_map = node_map_;
      raced_status_id = OutputIdLocked(kActionStatusOutput);
    }
    done_promise = std::exchange(done_promise_, std::nullopt);
    span = std::exchange(span_, nullptr);
    user_status = flag_locked(kFlagSpanStatusSetByUser);
    released_handler = std::exchange(handler_, nullptr);
    released_task = std::exchange(task_, a11::Task{});
    if (cold_ != nullptr) {
      parent = cold_->parent.lock();
      released_callbacks.swap(cold_->cancel_callbacks);
    }
  }
  if (raced_node_map != nullptr) {
    if (auto found = raced_node_map->GetIfExists(raced_status_id);
        found.ok() && *found != nullptr) {
      MaterializeStatusNode(*found, final_status).IgnoreError();
    }
    thread::internal::SpinLockGuard lock(&mu_);
    set_flag_locked(kFlagStatusNodeWritten, true);
  }
  if (span != nullptr && span->IsRecording()) {
    if (!user_status) {
      RecordSpanOutcome(*span, final_status);
    }
    span->End();
  }
  if (done_promise.has_value()) {
    done_promise->SetValue(a11::Unit{}).IgnoreError();
  }
  if (parent != nullptr) {
    std::shared_ptr<Action> self = shared_from_this();
    thread::internal::SpinLockGuard lock(&parent->mu_);
    if (parent->cold_ != nullptr) {
      parent->cold_->children.erase(self);
    }
  }
  UntrackFromSession();
}

absl::Status Action::FinishRun(absl::Status status) {
  absl::Status final_status = std::move(status);
  if (!final_status.ok()) {
    std::vector<std::shared_ptr<Action>> children;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (cold_ != nullptr) {
        children.assign(cold_->children.begin(), cold_->children.end());
      }
    }
    if (!children.empty()) {
      std::vector<absl::AnyInvocable<absl::Status() &&>> aborts;
      aborts.reserve(children.size());
      const bool cancelled =
          final_status.code() == absl::StatusCode::kCancelled;
      for (const auto& child : children) {
        aborts.emplace_back([child, final_status, cancelled]() -> absl::Status {
          child->AbortInputs(final_status).IgnoreError();
          if (cancelled) {
            child->Cancel().IgnoreError();
          }
          return absl::OkStatus();
        });
      }
      a11::RunAllToCompletion(std::move(aborts)).IgnoreError();
    }
    if (final_status.code() == absl::StatusCode::kCancelled) {
      AbortInputs(final_status).IgnoreError();
    }
  }

  WaitForStreamChildren().IgnoreError();
  if (TryCoalescedFinishRun(&final_status)) {
    CompleteFinishRun(std::move(final_status));
    return absl::OkStatus();
  }
  if (const absl::Status output_error = FinishOutputNodes(final_status);
      final_status.ok() && !output_error.ok()) {
    final_status = output_error;
    FinishOutputNodes(final_status).IgnoreError();
  }
  {
    std::vector<std::shared_ptr<nodes::AsyncNode>> streams;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (flag_locked(kFlagStreamsEnabled)) {
        CollectPortBindingsWithFlag(port_bindings_, PortBinding::kStreamBound,
                                    &streams);
      }
    }
    for (const auto& node : streams) {
      const auto drained = node->WaitForBufferToDrain().Await();
      if (final_status.ok() && !drained.ok()) {
        final_status = drained.status();
      }
    }
  }
  if (const absl::Status communicate_error = CommunicateStatus(final_status);
      final_status.ok() && !communicate_error.ok()) {
    final_status = communicate_error;
    FinishOutputNodes(final_status).IgnoreError();
    CommunicateStatus(final_status).IgnoreError();
  }
  CompleteFinishRun(std::move(final_status));
  return absl::OkStatus();
}

absl::Status Action::FinishOutputNodes(const absl::Status& status) {
  absl::flat_hash_map<std::string, std::shared_ptr<nodes::AsyncNode>> nodes;
  absl::flat_hash_set<std::string> ids;
  std::shared_ptr<nodes::NodeMap> node_map;
  std::string log_id;
  bool remote = false;
  bool remote_stream_scope = false;
  absl::flat_hash_set<std::string> direct_stream_ids;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> tracked_outputs;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    node_map = node_map_;
    remote = stream_ != nullptr || !session_.expired();
    remote_stream_scope = mode_locked() == Mode::kRun &&
                          (cold_ == nullptr || cold_->parent.expired());
    if (stream_state_ != nullptr) {
      direct_stream_ids = stream_state_->direct_ids;
      ids.insert(stream_state_->owned_ids.begin(),
                 stream_state_->owned_ids.end());
    }
    // Publishing the terminal state and snapshotting the nodes to close under
    // one hold of mu_ is what makes the lazy path safe.
    set_flag_locked(kFlagOutputsFinished, true);
    outputs_final_status_ = status;
    const bool streams_enabled = flag_locked(kFlagStreamsEnabled);
    for (const auto& name : schema_->outputs | std::views::keys) {
      if (name == kActionStreamsOutput && !streams_enabled) {
        continue;
      }
      if (name != kActionStatusOutput && name != kActionDispatchStatusOutput) {
        ids.insert(OutputIdLocked(name));
      }
    }
    log_id = OutputIdLocked(kActionLogOutput);
    ids.insert(log_id);
    if (streams_enabled) {
      ids.insert(OutputIdLocked(kActionStreamsOutput));
    }
    CollectPortBindingsWithFlag(port_bindings_, PortBinding::kOutput,
                                &tracked_outputs);
  }
  for (const auto& node : tracked_outputs) {
    absl::StatusOr<std::string> id = node->GetId();
    if (id.ok() && ids.find(*id) != ids.end()) {
      nodes.emplace(*id, node);
    }
  }
  absl::Status first;
  if (node_map != nullptr) {
    for (const std::string& id : ids) {
      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node =
          remote ? node_map->Get(id) : node_map->GetIfExists(id);
      if (!node.ok()) {
        KeepFirstError(node.status(), &first);
      } else if (*node != nullptr) {
        nodes.insert_or_assign(id, *node);
      }
    }
  }
  // A graceful close only tees its end-of-stream marker to streams something
  // attached, and nothing attaches the log port unless the handler logged.
  if (remote && !log_id.empty()) {
    const auto found = nodes.find(log_id);
    if (found != nodes.end()) {
      KeepFirstError(AttachStreamIfRequested(found->second, /*bind=*/true),
                     &first);
    }
  }
  if (remote && remote_stream_scope) {
    for (const auto& [id, node] : nodes) {
      if (direct_stream_ids.find(id) == direct_stream_ids.end()) {
        KeepFirstError(AttachStreamIfRequested(node, true), &first);
      }
    }
  }
  if (!status.ok()) {
    KeepFirstError(SendNodeAbortStatuses(ids, status), &first);
  }
  // Two rounds rather than two handoffs per node.
  std::vector<std::shared_ptr<nodes::AsyncNode>> ordered;
  ordered.reserve(nodes.size());
  std::vector<a11::Future<bool>> checks;
  checks.reserve(nodes.size());
  for (const auto& node : nodes | std::views::values) {
    ordered.push_back(node);
    checks.push_back(node->IsWritable());
  }
  const std::vector<absl::StatusOr<bool>> writable = a11::AwaitAll(checks);

  std::vector<a11::Task> closes;
  closes.reserve(ordered.size());
  for (size_t index = 0; index < ordered.size(); ++index) {
    if (!writable[index].ok()) {
      KeepFirstError(writable[index].status(), &first);
      continue;
    }
    const std::shared_ptr<nodes::AsyncNode>& node = ordered[index];
    const absl::Status writer_status = node->GetWriterStatus();
    if (status.ok() && *writable[index]) {
      closes.push_back(node->Close());
    } else if (!status.ok() && (*writable[index] || !writer_status.ok())) {
      // A graceful close can fail while leaving the backing store open. The
      // failure pass must retry that writer with the Action's terminal status
      // even though it is no longer writable for ordinary puts.
      closes.push_back(node->AbortWithStatus(status));
    }
  }
  for (const absl::StatusOr<a11::Unit>& closed : a11::AwaitAll(closes)) {
    KeepFirstError(closed.status(), &first);
  }
  return first;
}

absl::Status Action::CommunicateStatus(const absl::Status& status) {
  absl::StatusOr<data::Chunk> chunk = StatusToChunk(status);
  if (!chunk.ok()) {
    return chunk.status();
  }
  std::string node_id;
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<net::WireStream> stream;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    node_id = OutputIdLocked(kActionStatusOutput);
    node_map = node_map_;
    stream = stream_;
  }
  data::NodeFragment fragment{
      .id = node_id, .data = std::move(*chunk), .seq = 0, .continued = false};
  if (node_map == nullptr) {
    return stream != nullptr ? stream->Send(data::WireMessage{
                                   .node_fragments = {std::move(fragment)}})
                             : absl::OkStatus();
  }
  // For local runs without a stream, keep __status__ lazy unless it was
  // already materialized in the NodeMap.
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node =
      stream != nullptr ? node_map->Get(node_id)
                        : node_map->GetIfExists(node_id);
  if (!node.ok()) {
    return node.status();
  }
  if (*node == nullptr) {
    return absl::OkStatus();
  }
  absl::StatusOr<bool> writable = (*node)->IsWritable().Await();
  if (!writable.ok()) {
    return writable.status();
  }
  if (!*writable) {
    return absl::FailedPreconditionError(
        "Action status node was already finalized");
  }
  if (stream != nullptr) {
    absl::Status attached = (*node)->AttachStream(stream);
    if (!attached.ok()) {
      return attached;
    }
    thread::internal::SpinLockGuard lock(&mu_);
    AddPortBindingFlag(&port_bindings_, *node, PortBinding::kStreamBound);
  }
  absl::StatusOr<std::uint32_t> stored =
      (*node)->PutFragment(std::move(fragment)).Await();
  if (!stored.ok()) {
    return stored.status();
  }
  absl::Status closed = (*node)->Close().Await().status();
  if (closed.ok()) {
    thread::internal::SpinLockGuard lock(&mu_);
    set_flag_locked(kFlagStatusNodeWritten, true);
  }
  return closed;
}

absl::Status Action::AbortInputs(const absl::Status& status) {
  absl::flat_hash_set<std::string> ids;
  absl::flat_hash_set<std::shared_ptr<nodes::AsyncNode>> nodes;
  std::shared_ptr<nodes::NodeMap> node_map;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> tracked_inputs;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    node_map = node_map_;
    for (const auto& name : schema_->inputs | std::views::keys) {
      ids.insert(InputIdLocked(name));
    }
    CollectPortBindingsWithFlag(port_bindings_, PortBinding::kInput,
                                &tracked_inputs);
  }
  nodes.insert(tracked_inputs.begin(), tracked_inputs.end());
  absl::Status first;
  if (node_map != nullptr) {
    for (const std::string& id : ids) {
      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node =
          node_map->Get(id);
      if (node.ok()) {
        nodes.insert(*node);
      } else {
        KeepFirstError(node.status(), &first);
      }
    }
  }
  KeepFirstError(SendNodeAbortStatuses(ids, status), &first);
  // Same two rounds as CloseUnwrittenOutputs, and for the same reason: the
  // input
  // nodes do not depend on each other.
  std::vector<std::shared_ptr<nodes::AsyncNode>> ordered(nodes.begin(),
                                                         nodes.end());
  std::vector<a11::Future<bool>> checks;
  checks.reserve(ordered.size());
  for (const auto& node : ordered) {
    checks.push_back(node->IsWritable());
  }
  const std::vector<absl::StatusOr<bool>> writable = a11::AwaitAll(checks);

  std::vector<a11::Task> aborts;
  aborts.reserve(ordered.size());
  for (size_t index = 0; index < ordered.size(); ++index) {
    if (!writable[index].ok()) {
      KeepFirstError(writable[index].status(), &first);
    } else if (*writable[index]) {
      aborts.push_back(ordered[index]->AbortWithStatus(status));
    }
  }
  for (const absl::StatusOr<a11::Unit>& aborted : a11::AwaitAll(aborts)) {
    KeepFirstError(aborted.status(), &first);
  }
  return first;
}

absl::Status Action::SendNodeAbortStatuses(
    const absl::flat_hash_set<std::string>& node_ids,
    const absl::Status& status) {
  const std::shared_ptr<net::WireStream> stream = GetStream();
  if (stream == nullptr || node_ids.empty()) {
    return absl::OkStatus();
  }

  absl::StatusOr<data::Chunk> chunk = StatusToChunk(status);
  if (!chunk.ok()) {
    return chunk.status();
  }
  data::WireMessage message;
  message.node_fragments.reserve(node_ids.size());
  for (const std::string& id : node_ids) {
    message.node_fragments.push_back(data::NodeFragment{
        .id = id, .data = *chunk, .seq = 0, .continued = false});
  }

  return stream->Send(std::move(message));
}

bool Action::ClearOutputsAfterRunEnabled() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return flag_locked(kFlagClearOutputsAfterRun);
}

void Action::MarkCoalescedLogClosed() {
  thread::internal::SpinLockGuard lock(&mu_);
  set_flag_locked(kFlagCoalescedLogClosed, true);
}

void Action::MarkCoalescedStatusClosed() {
  thread::internal::SpinLockGuard lock(&mu_);
  set_flag_locked(kFlagCoalescedStatusClosed, true);
}

absl::Status Action::ReleaseNodesAfterRun() {
  absl::Status first = DetachBoundStreamNodes();
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<const ActionSchema> schema;
  StackId action_id;
  std::optional<PortOverrides> overrides;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> dropped_nodes;
  bool clear_inputs = false;
  bool clear_outputs = false;
  bool receiving_outputs = false;
  bool streams_enabled = false;
  bool absent_log = false;
  bool coalesced_log_closed = false;
  bool coalesced_status_closed = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    node_map = node_map_;
    clear_inputs = flag_locked(kFlagClearInputsAfterRun);
    clear_outputs = flag_locked(kFlagClearOutputsAfterRun);
    ClearAllPortBindingFlag(&port_bindings_,
                            PortBinding::kInput | PortBinding::kOutput,
                            &dropped_nodes);
    if (node_map == nullptr || (!clear_inputs && !clear_outputs)) {
      return first;
    }
    schema = schema_;
    action_id.Assign(id_);
    if (port_overrides_ != nullptr) {
      overrides = *port_overrides_;
    }
    if (clear_outputs) {
      receiving_outputs = mode_locked() == Mode::kCall;
      streams_enabled = flag_locked(kFlagStreamsEnabled);
      coalesced_log_closed = flag_locked(kFlagCoalescedLogClosed);
      coalesced_status_closed = flag_locked(kFlagCoalescedStatusClosed);
      absent_log =
          dispatch_ != nullptr && dispatch_->status.has_value() &&
          !dispatch_->status->ok() && WasDispatchRejected(*dispatch_->status) &&
          schema_->outputs.find(kActionLogOutput) == schema_->outputs.end();
    }
  }
  dropped_nodes.clear();

  char port_buf[256];
  std::string port_overflow;

  if (clear_inputs) {
    const auto* input_overrides =
        overrides.has_value() ? &overrides->inputs : nullptr;
    for (const auto& name : schema->inputs | std::views::keys) {
      const std::string_view id = ResolvePortId(
          input_overrides, action_id.view(), name, port_buf, &port_overflow);
      (void)node_map->RetireValidated(id, absl::InfiniteFuture(),
                                      /*cancel_reader=*/true);
    }
  }
  if (clear_outputs) {
    const auto* output_overrides =
        overrides.has_value() ? &overrides->outputs : nullptr;
    const auto release_output = [&](std::string_view port_name) {
      const std::string_view id =
          ResolvePortId(output_overrides, action_id.view(), port_name, port_buf,
                        &port_overflow);
      if (port_name == kActionDispatchStatusOutput) {
        KeepFirstError(node_map->DiscardValidated(id).status(), &first);
        return;
      }
      if ((coalesced_status_closed && port_name == kActionStatusOutput) ||
          (coalesced_log_closed && port_name == kActionLogOutput)) {
        // Closed in the same coalesced reply before any node was created.
        // Only retire if the caller materialized it explicitly.
        (void)node_map->RetireValidated(id);
        return;
      }
      const bool skip_mirror_create =
          (!streams_enabled && port_name == kActionStreamsOutput) ||
          (absent_log && port_name == kActionLogOutput);
      if (receiving_outputs && !skip_mirror_create) {
        // Completion and output closure travel independently. Even an
        // unread/empty output needs its mirror retained until peer closure;
        // otherwise a later close marker recreates an unowned node.
        if (!node_map->Contains(id)) {
          const auto mirror = node_map->GetValidated(std::string(id));
          if (!mirror.ok()) {
            KeepFirstError(mirror.status(), &first);
            return;
          }
        }
      }
      (void)node_map->RetireValidated(id);
    };

    for (const std::string_view reserved :
         {kActionStatusOutput, kActionDispatchStatusOutput, kActionLogOutput,
          kActionStreamsOutput}) {
      release_output(reserved);
    }
    for (const auto& name : schema->outputs | std::views::keys) {
      if (name == kActionStatusOutput || name == kActionDispatchStatusOutput ||
          name == kActionLogOutput || name == kActionStreamsOutput) {
        continue;
      }
      release_output(name);
    }
  }
  return first;
}

absl::Status Action::DetachBoundStreamNodes() {
  std::shared_ptr<net::WireStream> stream;
  std::vector<std::shared_ptr<nodes::AsyncNode>> nodes;
  absl::InlinedVector<std::shared_ptr<nodes::AsyncNode>, 2> dropped_nodes;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    CollectPortBindingsWithFlag(port_bindings_, PortBinding::kStreamBound,
                                &nodes);
    ClearAllPortBindingFlag(&port_bindings_, PortBinding::kStreamBound,
                            &dropped_nodes);
    if (stream_ == nullptr || nodes.empty()) {
      return absl::OkStatus();
    }
    stream = stream_;
  }
  // Writers mirror admitted data in later batches. Each node drains on its own
  // fiber before its stream detaches.
  for (const std::shared_ptr<nodes::AsyncNode>& node : nodes) {
    a11::Schedule([node, stream]() {
      (void)node->WaitForBufferToDrain().Await(absl::Now() + kDetachDrainWait);
      node->DetachStream(stream).IgnoreError();
    });
  }
  return absl::OkStatus();
}

absl::Status Action::SendRemoteCancel() {
  data::ActionMessage cancel{.id = NewActionId(),
                             .name = std::string(kCancelActionName)};
  cancel.headers.emplace(std::string(kCancelActionHeader), GetId());
  data::WireMessage message{.actions = {std::move(cancel)}};
  std::shared_ptr<net::WireStream> stream = GetStream();
  if (stream != nullptr) {
    return stream->Send(std::move(message));
  }
  std::shared_ptr<service::Session> session = GetSession();
  if (session != nullptr) {
    return session->Send(std::move(message));
  }
  return absl::FailedPreconditionError(
      "Cancelling a called Action requires a WireStream or Session");
}

void Action::CompleteCall(const absl::Status& status,
                          bool remove_from_session) {
  std::optional<a11::Promise<a11::Unit>> done_promise;
  std::shared_ptr<Action> parent;
  std::unique_ptr<obs::Span> span;
  std::shared_ptr<const ActionHandler> released_handler;
  a11::Task released_task;
  std::vector<OnActionCancelled> released_callbacks;
  bool completed = false;
  bool user_status = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (!flag_locked(kFlagHasCompletionStatus)) {
      completion_status_ = status;
      set_flag_locked(kFlagHasCompletionStatus, true);
      done_promise = std::exchange(done_promise_, std::nullopt);
      completed = true;
      span = std::exchange(span_, nullptr);
      user_status = flag_locked(kFlagSpanStatusSetByUser);
      released_handler = std::exchange(handler_, nullptr);
      released_task = std::exchange(task_, a11::Task{});
      if (cold_ != nullptr) {
        parent = cold_->parent.lock();
        released_callbacks.swap(cold_->cancel_callbacks);
      }
    }
  }
  if (completed) {
    if (span != nullptr && span->IsRecording()) {
      if (!user_status) {
        RecordSpanOutcome(*span, status);
      }
      span->End();
    }
    if (remove_from_session) {
      ReleaseNodesAfterRun().IgnoreError();
    } else {
      DetachBoundStreamNodes().IgnoreError();
    }
    if (done_promise.has_value()) {
      done_promise->SetValue(a11::Unit{}).IgnoreError();
    }
    if (parent != nullptr) {
      std::shared_ptr<Action> self = shared_from_this();
      thread::internal::SpinLockGuard lock(&parent->mu_);
      if (parent->cold_ != nullptr) {
        parent->cold_->children.erase(self);
      }
    }
  }
  if (remove_from_session) {
    UntrackFromSession();
    FinishCallCleanup(/*peer_finished=*/true,
                      /*cancellation_finished=*/false);
  }
}

void Action::AbortLocalCallOutputs(const absl::Status& status) {
  absl::flat_hash_set<std::string> ids;
  std::shared_ptr<nodes::NodeMap> node_map;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    node_map = node_map_;
    if (!flag_locked(kFlagOutputsFinished)) {
      set_flag_locked(kFlagOutputsFinished, true);
      outputs_final_status_ = status;
    }
    if (stream_state_ != nullptr) {
      for (const auto& reference :
           stream_state_->references | std::views::values) {
        ids.insert(reference->node.id);
      }
    }
    for (const auto& name : schema_->outputs | std::views::keys) {
      if (name != kActionStatusOutput && name != kActionDispatchStatusOutput) {
        ids.insert(OutputIdLocked(name));
      }
    }
    ids.insert(OutputIdLocked(kActionLogOutput));
    ids.insert(OutputIdLocked(kActionStreamsOutput));
  }
  if (node_map == nullptr) {
    return;
  }
  std::vector<std::shared_ptr<nodes::AsyncNode>> ordered;
  ordered.reserve(ids.size());
  std::vector<a11::Future<bool>> checks;
  checks.reserve(ids.size());
  for (const std::string& id : ids) {
    absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node = node_map->Get(id);
    if (!node.ok() || *node == nullptr) {
      continue;
    }
    ordered.push_back(*node);
    checks.push_back((*node)->IsWritable());
  }
  const std::vector<absl::StatusOr<bool>> writable = a11::AwaitAll(checks);

  std::vector<a11::Task> aborts;
  aborts.reserve(ordered.size());
  for (size_t index = 0; index < ordered.size(); ++index) {
    if (writable[index].ok() && *writable[index]) {
      // A copy per node, not a move:
      aborts.push_back(ordered[index]->AbortWithStatus(status));
    }
  }
  for (const absl::StatusOr<a11::Unit>& aborted : a11::AwaitAll(aborts)) {
    aborted.status().IgnoreError();
  }
}

absl::Status Action::TrackInSession(
    const std::shared_ptr<service::Session>& session) {
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (flag_locked(kFlagTrackedInSession) && session_.lock() == session) {
      return absl::OkStatus();
    }
  }
  absl::Status status = session->TrackAction(shared_from_this());
  if (!status.ok()) {
    return status;
  }
  std::shared_ptr<service::Session> untrack;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (session_.lock() == session) {
      set_flag_locked(kFlagTrackedInSession, true);
    } else {
      untrack = session;
    }
  }
  if (untrack != nullptr) {
    untrack->UntrackAction(shared_from_this());
  }
  return absl::OkStatus();
}

void Action::UntrackFromSession(bool expect_retired_status) {
  std::shared_ptr<service::Session> session;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (!flag_locked(kFlagTrackedInSession)) {
      return;
    }
    set_flag_locked(kFlagTrackedInSession, false);
    session = session_.lock();
  }
  if (session != nullptr) {
    if (expect_retired_status) {
      session->UntrackActionAndExpectRetiredStatus(shared_from_this());
    } else {
      session->UntrackAction(shared_from_this());
    }
  }
}

void Action::SetDispatchStatus(absl::Status status) {
  std::optional<a11::Promise<a11::Unit>> promise;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() != Mode::kCall || dispatch_ == nullptr ||
        dispatch_->status.has_value()) {
      return;
    }
    dispatch_->status = std::move(status);
    promise.emplace(std::move(dispatch_->promise));
  }
  promise->SetValue(a11::Unit{}).IgnoreError();
}

void Action::SetCompletionStatus(const absl::Status& status) {
  std::optional<a11::Promise<a11::Unit>> dispatch;
  bool late_after_cancellation = false;
  bool should_complete = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (mode_locked() != Mode::kCall) {
      return;
    }
    if (dispatch_ != nullptr && !dispatch_->status.has_value()) {
      // A completion that arrives with nothing yet said about the dispatch
      // answers for the dispatch too, and it must not answer OK for a failure.
      dispatch_->status = status.ok() ? absl::OkStatus() : status;
      dispatch.emplace(std::move(dispatch_->promise));
    }
    if (flag_locked(kFlagHasCompletionStatus)) {
      late_after_cancellation = flag_locked(kFlagCancelRequested);
      if (!late_after_cancellation) {
        return;
      }
    } else {
      should_complete = true;
    }
  }
  if (dispatch.has_value()) {
    dispatch->SetValue(a11::Unit{}).IgnoreError();
  }
  if (late_after_cancellation) {
    ReleaseNodesAfterRun().IgnoreError();
    UntrackFromSession();
    FinishCallCleanup(/*peer_finished=*/true,
                      /*cancellation_finished=*/false);
  } else if (should_complete) {
    CompleteCall(status, true);
  }
}
}  // namespace a11::actions
