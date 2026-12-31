
#include "stdkrn.hpp"

#include <algorithm.hpp>

#include <kernel/KDispatcherHeader.hpp>
#include <kernel/io/flights.hpp>
#include <kernel/scheduler.hpp>
#include <kernel/spinlock.hpp>

// Async flight engine. Each accepted request lives in one slot of a fixed
// table from publication until its caller notification returns:
//
//   Free -> Reserved -> Active -> Completing -> Notifying -> Free
//
// s_flightLock guards every slot's metadata. It is an IRQ-saving spinlock
// because KE_IO_Complete can run in ISR/DPC context. Code that holds it never
// calls drivers or callbacks, allocates, or releases device acquisitions.
//
// This is the only device dispatch path. The blocking KE_IO_* entry points at
// the end of this file submit a flight and wait for its notification.

namespace kernel::io {
// Defined in io.cpp.
bool RetainDevice(KDevice& device) noexcept;
void RetainDeviceForRemoval(KDevice& device) noexcept;
bool IsDeviceRundownStarted(const KDevice& device) noexcept;
}// namespace kernel::io

namespace {
inline constexpr size_t kMaxAsyncRequestBytes = kstd::max({
    sizeof(kernel::IORead),
    sizeof(kernel::IOWrite),
    sizeof(kernel::IOFlush),
    sizeof(kernel::IOGetMediaInfo),
    sizeof(kernel::IODeviceControl),
    sizeof(kernel::IOQuiesce),
});
inline constexpr size_t kMaxAsyncRequestAlign = kstd::max({
    alignof(kernel::IORead),
    alignof(kernel::IOWrite),
    alignof(kernel::IOFlush),
    alignof(kernel::IOGetMediaInfo),
    alignof(kernel::IODeviceControl),
    alignof(kernel::IOQuiesce),
});

// Preallocated so that completion never allocates. requestId is index + 1.
// Boot uses the built-in table; ResizeFlightTable may replace it once.
using kernel::io::kBootFlightSlots;
// Scopes closed by KE_IO_QuiesceDeviceAsync. Removal of the device frees them.
inline constexpr uint32_t kClosedScopeCount = 32;

inline constexpr uint32_t kKnownCompletionFlags = static_cast<uint32_t>(kernel::IoCompletionFlags::FromIsrOrDpc)
                                                  | static_cast<uint32_t>(kernel::IoCompletionFlags::Cancelled)
                                                  | static_cast<uint32_t>(kernel::IoCompletionFlags::Partial)
                                                  | static_cast<uint32_t>(kernel::IoCompletionFlags::EndOfStream);

enum class FlightState : uint8_t {
  Free,      // Can be reserved
  Reserved,  // The submitter builds the request; completion and cancel ignore the slot
  Active,    // Published; the driver owns the request until KE_IO_Complete
  Completing,// Result recorded; waits for dispatch and cancel calls to return
  Notifying, // The completion worker owns the slot until it returns to Free
};

struct FlightSlot {
  using DestroyFn = void (*)(void*) noexcept;

  // Guarded by s_flightLock.
  FlightState state{FlightState::Free};
  uint32_t generation{0};
  kernel::IoFlightHandle handle{};
  kernel::KDeviceId deviceId{};
  // Publication order. A quiesce drains only flights published before it.
  uint64_t publishSeq{0};
  uint16_t dispatchRefs{0};
  uint16_t cancelRefs{0};
  // A cancel arrived while dispatch ran; it is sent when dispatch returns.
  bool cancelPending{false};
  FlightSlot* nextReady{nullptr};
  size_t maxTransfer{0};
  kstd::error_code status{};
  size_t transferred{0};
  kernel::IoCompletionFlags completionFlags{kernel::IoCompletionFlags::None};
  bool contractViolation{false};
  // Quiesce flights only: the slot stays Active until the driver completed
  // QuiesceIo and every earlier in-scope flight has been notified.
  bool isQuiesce{false};
  bool quiesceDriverDone{false};
  kernel::IoContextId quiesceScope{};
  uint32_t quiesceRemaining{0};

  // Written by the submitter while Reserved and by the worker while
  // Notifying. Between those states they do not change, so dispatch and
  // cancel calls that hold a reference can read them without the lock.
  kernel::AcquiredDevice device{};
  kernel::IoCompletionFn onComplete{};
  void* cookie{nullptr};
  kernel::BaseAsyncIoRequest* request{nullptr};
  DestroyFn destroyRequest{nullptr};
  alignas(kMaxAsyncRequestAlign) unsigned char storage[kMaxAsyncRequestBytes]{};

  template<typename ReqT>
  ReqT* EmplaceRequest() noexcept {
    static_assert(sizeof(ReqT) <= kMaxAsyncRequestBytes);
    static_assert(alignof(ReqT) <= kMaxAsyncRequestAlign);
    auto* req      = ::new (static_cast<void*>(storage)) ReqT{};
    request        = req;
    destroyRequest = [](void* ptr) noexcept {
      kstd::destroy_at(static_cast<ReqT*>(ptr));
    };
    return req;
  }

  void DestroyRequest() noexcept {
    if (destroyRequest) destroyRequest(storage);
    destroyRequest = nullptr;
    request        = nullptr;
  }

  template<typename ReqT>
  [[nodiscard]] ReqT* RequestAs() const noexcept {
    if (!request || request->kind != kernel::AsyncIoRequestTraitsOf<ReqT>::Kind) return nullptr;
    return static_cast<ReqT*>(request);
  }
};

struct ClosedScope {
  kernel::KDeviceId device{};
  kernel::IoContextId context{};// Invalid closes every context on the device
  bool used{false};
};

kernel::SpinLock s_flightLock;
FlightSlot s_bootSlots[kBootFlightSlots];
// Changed only by ResizeFlightTable, while every slot is Free.
FlightSlot* s_slots  = s_bootSlots;
uint32_t s_slotCount = kBootFlightSlots;
ClosedScope s_closedScopes[kClosedScopeCount];
uint32_t s_nextSlot     = 0;
uint64_t s_publishSeq   = 0;
bool s_acceptFlights    = false;
FlightSlot* s_readyHead = nullptr;
FlightSlot* s_readyTail = nullptr;
// KE_IO_Complete cannot log from ISR context; the worker reports these.
uint32_t s_staleCompletions     = 0;
uint32_t s_duplicateCompletions = 0;

// Auto-reset and sticky, as for the PnP worker: a signal sent while the
// worker drains is kept for its next wait.
kernel::KDispatcherHeader s_completionReady{.signalled = false, .manualReset = false};
// Set once before flights are accepted, then read without the lock.
kernel::KObjectPtr<kernel::KThreadObject> s_completionThread;

void WakeCompletionWorker() noexcept { KE_EVENT_Signal(s_completionReady, false); }

bool IsPublished(FlightState state) noexcept {
  return state == FlightState::Active || state == FlightState::Completing || state == FlightState::Notifying;
}

// An invalid scope matches every context.
bool ScopeMatches(kernel::IoContextId scope, kernel::IoContextId context) noexcept {
  return !scope.IsValid() || scope == context;
}

// Matches the full handle of a published flight. A Free slot keeps its last
// handle, and a Reserved slot is not yet visible, so neither can match.
FlightSlot* FindSlotLocked(const kernel::IoFlightHandle& handle) noexcept {
  if (!handle.IsValid() || handle.requestId > s_slotCount) return nullptr;
  auto& slot = s_slots[handle.requestId - 1];
  if (!IsPublished(slot.state)) return nullptr;
  if (slot.handle.generation != handle.generation || !(slot.handle.context == handle.context)) return nullptr;
  return &slot;
}

bool AdmissionClosedLocked(const FlightSlot& slot) noexcept {
  for (const auto& closed: s_closedScopes)
    if (closed.used && closed.device == slot.deviceId && ScopeMatches(closed.context, slot.handle.context))
      return true;
  return false;
}

bool CloseScopeLocked(kernel::KDeviceId device, kernel::IoContextId scope) noexcept {
  ClosedScope* unused = nullptr;
  for (auto& closed: s_closedScopes) {
    if (closed.used && closed.device == device && closed.context == scope) return true;
    if (!closed.used && !unused) unused = &closed;
  }
  if (!unused) return false;
  *unused = {.device = device, .context = scope, .used = true};
  return true;
}

// True when the quiesce flight counted `flight` at its publication.
bool CountedByQuiesceLocked(const FlightSlot& flight, const FlightSlot& quiesce) noexcept {
  return !flight.isQuiesce && flight.deviceId == quiesce.deviceId
         && ScopeMatches(quiesce.quiesceScope, flight.handle.context)
         && flight.publishSeq < quiesce.publishSeq;
}

// Gives the slot to the worker once the result is recorded and no dispatch or
// cancel call can still use the request.
bool QueueIfReadyLocked(FlightSlot& slot) noexcept {
  if (slot.state != FlightState::Completing || slot.dispatchRefs != 0 || slot.cancelRefs != 0)
    return false;
  slot.state     = FlightState::Notifying;
  slot.nextReady = nullptr;
  if (s_readyTail)
    s_readyTail->nextReady = &slot;
  else
    s_readyHead = &slot;
  s_readyTail = &slot;
  return true;
}

// A quiesce completes when its driver part is done and its drain is empty.
bool FinishQuiesceIfDrainedLocked(FlightSlot& quiesce) noexcept {
  if (!quiesce.isQuiesce || quiesce.state != FlightState::Active || !quiesce.quiesceDriverDone
      || quiesce.quiesceRemaining != 0)
    return false;
  quiesce.state = FlightState::Completing;
  return QueueIfReadyLocked(quiesce);
}

kstd::expected<FlightSlot*, kstd::error_code> ReserveSlot(kernel::IoContextId context) noexcept {
  kernel::IrqSpinLockGuard guard(s_flightLock);
  if (!s_acceptFlights) return kstd::unexpected(kernel::KernelError::NotInitialized);
  for (uint32_t probe = 0; probe < s_slotCount; ++probe) {
    const uint32_t index = (s_nextSlot + probe) % s_slotCount;
    auto& slot           = s_slots[index];
    // Retire a slot before its generation wraps so an old handle can never match it again.
    if (slot.state != FlightState::Free || slot.generation == UINT32_MAX) continue;
    ++slot.generation;
    slot.state             = FlightState::Reserved;
    slot.handle            = {.context = context, .requestId = index + 1, .generation = slot.generation};
    slot.deviceId          = {};
    slot.publishSeq        = 0;
    slot.dispatchRefs      = 0;
    slot.cancelRefs        = 0;
    slot.cancelPending     = false;
    slot.nextReady         = nullptr;
    slot.maxTransfer       = 0;
    slot.status            = {};
    slot.transferred       = 0;
    slot.completionFlags   = kernel::IoCompletionFlags::None;
    slot.contractViolation = false;
    slot.isQuiesce         = false;
    slot.quiesceDriverDone = false;
    slot.quiesceScope      = {};
    slot.quiesceRemaining  = 0;
    s_nextSlot             = (index + 1) % s_slotCount;
    return &slot;
  }
  return kstd::unexpected(kernel::KernelError::ResourceLimitExceeded);
}

// Undoes a reservation that was never published. No other code saw the slot.
void AbandonReservedSlot(FlightSlot& slot) noexcept {
  slot.DestroyRequest();
  slot.device.Reset();
  slot.onComplete = {};
  slot.cookie     = nullptr;
  kernel::IrqSpinLockGuard guard(s_flightLock);
  slot.state = FlightState::Free;
}

// Publication and the admission check are one step under the lock, so a
// quiesce either counts this flight or this flight is rejected.
bool PublishSlot(FlightSlot& slot) noexcept {
  kernel::IrqSpinLockGuard guard(s_flightLock);
  if (AdmissionClosedLocked(slot) || kernel::io::IsDeviceRundownStarted(*slot.device)) return false;
  slot.publishSeq   = ++s_publishSeq;
  slot.dispatchRefs = 1;
  slot.state        = FlightState::Active;
  return true;
}

void ReleaseCall(FlightSlot& slot, uint16_t FlightSlot::* refs) noexcept {
  bool ready;
  {
    kernel::IrqSpinLockGuard guard(s_flightLock);
    --(slot.*refs);
    ready = QueueIfReadyLocked(slot);
  }
  if (ready) WakeCompletionWorker();
}

kernel::CancelIoFn DriverCancel(const FlightSlot& slot) noexcept {
  const auto& driver = slot.device->driverObject;
  return driver ? driver->CancelIo : kernel::CancelIoFn{};
}

// Drops the dispatch reference. A cancel deferred during dispatch is sent
// now: the driver has seen the request, so CancelIo can find it.
void DispatchReturned(FlightSlot& slot) noexcept {
  kernel::CancelIoFn cancel{};
  bool ready = false;
  {
    kernel::IrqSpinLockGuard guard(s_flightLock);
    --slot.dispatchRefs;
    if (slot.cancelPending && slot.state == FlightState::Active) {
      cancel = DriverCancel(slot);
      ++slot.cancelRefs;
    }
    slot.cancelPending = false;
    if (!cancel)
      ready = slot.isQuiesce && slot.state == FlightState::Active ? FinishQuiesceIfDrainedLocked(slot)
                                                                  : QueueIfReadyLocked(slot);
  }
  if (cancel) {
    (void) cancel(slot.device.Ptr(), *slot.request);
    ReleaseCall(slot, &FlightSlot::cancelRefs);
    return;
  }
  if (ready) WakeCompletionWorker();
}

// Runs in thread context with no IO lock held. A Notifying slot belongs to
// the worker, so its fields are read and reset without the lock.
void NotifyAndRecycle(FlightSlot& slot) noexcept {
  if (slot.contractViolation)
    KE_Print("IO: request {} (generation {}) completed with an invalid byte count or flags",
             slot.handle.requestId, slot.handle.generation);

  if (auto* control = slot.RequestAs<kernel::IODeviceControl>(); control && control->outTransferred)
    *control->outTransferred = slot.transferred;

  const auto onComplete = slot.onComplete;
  const auto cookie     = slot.cookie;
  slot.onComplete       = {};
  slot.cookie           = nullptr;
  if (onComplete) onComplete(cookie, slot.handle, slot.status, slot.transferred, slot.completionFlags);

  slot.DestroyRequest();
  // Releasing the acquisition can wake a rundown waiter; do it before the slot is reusable.
  slot.device.Reset();

  bool wake = false;
  {
    kernel::IrqSpinLockGuard guard(s_flightLock);
    if (!slot.isQuiesce) {
      for (uint32_t i = 0; i < s_slotCount; ++i) {
        auto& quiesce = s_slots[i];
        if (!quiesce.isQuiesce || quiesce.state != FlightState::Active || !CountedByQuiesceLocked(slot, quiesce))
          continue;
        --quiesce.quiesceRemaining;
        wake |= FinishQuiesceIfDrainedLocked(quiesce);
      }
    }
    slot.isQuiesce = false;
    slot.state     = FlightState::Free;
  }
  if (wake) WakeCompletionWorker();
}

void CompletionWorker(void*) {
  for (;;) {
    kernel::io::detail::DrainCompletions();
    if (const auto status = KE_SCHED_WaitForHeader(s_completionReady, kernel::WAIT_INFINITE)) {
      KE_Print("IO completion worker wait failed: {}", status.message());
      KE_SCHED_Yield();
    }
  }
}

// Accept a generation-bearing grouping key or the canonical ungrouped context.
bool ValidAsyncContext(kernel::IoContextId context) noexcept {
  return context.IsValid() || context == kernel::InvalidIoContextId;
}

// Reject flag bits that the async request contract does not define.
bool ValidAsyncFlags(kernel::AsyncRequestFlags flags) noexcept {
  constexpr auto supported = kernel::AsyncRequestFlags::HighPriority | kernel::AsyncRequestFlags::NoBounce;
  return (static_cast<uint32_t>(flags) & ~static_cast<uint32_t>(supported)) == 0;
}

template<typename T>
// Allow empty spans; otherwise require storage and a non-wrapping address range.
kstd::error_code ValidateAsyncBuffer(kstd::span<T> buffer) noexcept {
  if (buffer.empty()) return {};
  if (!buffer.data()) return kernel::KernelError::InvalidArgument;
  const auto address = reinterpret_cast<uintptr_t>(buffer.data());
  if (buffer.size() > UINTPTR_MAX - address)
    return kernel::KernelError::ArithmeticOverflow;
  return {};
}

template<typename Handler>
// Validate admission inputs and return a scoped device acquisition, not a published flight.
kstd::expected<kernel::AcquiredDevice, kstd::error_code> PrepareAsyncSubmission(
    kernel::KDeviceId deviceId, kernel::IoContextId context,
    kernel::AsyncRequestFlags flags, Handler kernel::KDriverObject::* handler,
    bool needsHandler = true) noexcept {
  // Reject malformed identity, grouping, or flags before consulting the topology.
  if (!deviceId.IsValid() || !ValidAsyncContext(context) || !ValidAsyncFlags(flags))
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  // Acquire enters device rundown under the topology mutex; no topology lock remains held.
  auto acquired = KE_IO_AcquireDevice(deviceId);
  if (!acquired) return kstd::unexpected(kernel::KernelError::DeviceNotReady);
  // Manager-handled requests can omit a handler; other requests need both driver and callback.
  if (needsHandler && (!acquired->driverObject || !(acquired->driverObject.get()->*handler)))
    return kstd::unexpected(kernel::KernelError::Unsupported);
  return kstd::move(acquired);
}

// The driver handler of an acquired device, or empty when the IO manager
// completes the request itself.
template<typename Handler>
Handler DriverHandler(const kernel::AcquiredDevice& device, Handler kernel::KDriverObject::* handler, bool use) noexcept {
  if (!use || !device->driverObject) return {};
  return device->driverObject.get()->*handler;
}

// Common submission path. After PublishSlot the flight is accepted: this
// returns its handle even when the request completes inline with an error.
template<typename ReqT, typename Fill>
kernel::IoSubmitResult SubmitFlight(
    kernel::AcquiredDevice acquired, kernel::IoContextId context, kernel::AsyncRequestFlags flags,
    kernel::cfunc<void(const kernel::KDevicePtr<kernel::KDevice>&, ReqT&)> dispatch,
    size_t maxTransfer, kernel::IoCompletionFn onComplete, void* cookie, Fill&& fill) noexcept {
  auto reserved = ReserveSlot(context);
  if (!reserved) return kstd::unexpected(reserved.error());
  FlightSlot& slot = **reserved;

  auto* req         = slot.EmplaceRequest<ReqT>();
  req->handle       = slot.handle;
  req->device       = acquired.Id();
  req->requestFlags = flags;

  fill(*req);

  slot.deviceId    = acquired.Id();
  slot.maxTransfer = maxTransfer;
  slot.device      = kstd::move(acquired);
  slot.onComplete  = onComplete;
  slot.cookie      = cookie;

  // Inline completion can recycle the slot after the dispatch reference drops.
  const auto handle = slot.handle;
  if (!PublishSlot(slot)) {
    AbandonReservedSlot(slot);
    return kstd::unexpected(kernel::KernelError::DeviceNotReady);
  }

  if (dispatch) {
    dispatch(slot.device.Ptr(), *req);
  } else {
    KE_IO_Complete(handle, {}, 0, kernel::IoCompletionFlags::None);
  }

  DispatchReturned(slot);
  return handle;
}

// Publishes a quiesce flight for `scope` on the acquired device. When
// `closeScope` is set, admission for the scope stays closed afterwards.
// Removal passes false: the closed device gate already rejects new flights.
kernel::IoSubmitResult SubmitQuiesce(kernel::AcquiredDevice acquired, kernel::IoContextId context,
                                     kernel::IoContextId scope, bool closeScope,
                                     kernel::IoCompletionFn onComplete, void* cookie) noexcept {
  const auto quiesceIo = acquired->driverObject ? acquired->driverObject->QuiesceIo : kernel::QuiesceIoFn{};
  auto reserved        = ReserveSlot(context);
  if (!reserved) return kstd::unexpected(reserved.error());
  FlightSlot& slot = **reserved;

  auto* req              = slot.EmplaceRequest<kernel::IOQuiesce>();
  req->handle            = slot.handle;
  req->device            = acquired.Id();
  req->scope             = scope;
  slot.deviceId          = acquired.Id();
  slot.isQuiesce         = true;
  slot.quiesceScope      = scope;
  slot.quiesceDriverDone = !quiesceIo;
  slot.device            = kstd::move(acquired);
  slot.onComplete        = onComplete;
  slot.cookie            = cookie;
  const auto handle      = slot.handle;

  bool published = false;
  {
    kernel::IrqSpinLockGuard guard(s_flightLock);
    if (!closeScope || CloseScopeLocked(slot.deviceId, scope)) {
      slot.publishSeq = ++s_publishSeq;
      for (uint32_t i = 0; i < s_slotCount; ++i) {
        const auto& flight = s_slots[i];
        if (IsPublished(flight.state) && CountedByQuiesceLocked(flight, slot)) ++slot.quiesceRemaining;
      }
      slot.dispatchRefs = 1;
      slot.state        = FlightState::Active;
      published         = true;
    }
  }
  if (!published) {
    AbandonReservedSlot(slot);
    return kstd::unexpected(kernel::KernelError::ResourceLimitExceeded);
  }

  // The live quiesce flight pins the table. Cancel each counted flight with
  // no lock held; one that completes meanwhile makes its handle stale.
  for (uint32_t i = 0; i < s_slotCount; ++i) {
    kernel::IoFlightHandle target{};
    {
      kernel::IrqSpinLockGuard guard(s_flightLock);
      const auto& flight = s_slots[i];
      if (flight.state == FlightState::Active && CountedByQuiesceLocked(flight, slot)) target = flight.handle;
    }
    if (target.IsValid()) (void) KE_IO_CancelAsync(target);
  }

  if (quiesceIo) quiesceIo(slot.device.Ptr(), *req);
  DispatchReturned(slot);
  return handle;
}

// Blocking adapter state. Lives on the waiting thread's stack; the callback
// must not touch it after the signal.
struct SyncWaiter {
  kernel::KDispatcherHeader done{.signalled = false, .manualReset = true};
  kstd::error_code status{};
  size_t transferred{0};
};

void SyncWaiterCallback(void* cookie, kernel::IoFlightHandle, kstd::error_code status, size_t transferred,
                        kernel::IoCompletionFlags) {
  auto& waiter       = *static_cast<SyncWaiter*>(cookie);
  waiter.status      = status;
  waiter.transferred = transferred;
  KE_EVENT_Signal(waiter.done, true);
}

// The worker delivers every notification; a wait on it can never end.
kstd::error_code CheckCanWait() noexcept {
  if (s_completionThread && KE_SCHED_GetCurrentThread().get() == s_completionThread.get()) {
    KE_Print("IO: blocking I/O from a completion callback is refused (it would deadlock)");
    return kernel::KernelError::InvalidState;
  }
  return {};
}

void WaitForSync(SyncWaiter& waiter) noexcept {
  if (!s_completionThread) {
    // Hosted tests have no worker: run notifications on this thread.
    for (;;) {
      kernel::io::detail::DrainCompletions();
      if (waiter.done.signalled) return;
      KE_SCHED_Yield();
    }
  }
  while (KE_SCHED_WaitForHeader(waiter.done, kernel::WAIT_INFINITE)) {}
}

// Blocking form of a flight on a borrowed device pointer. Takes the same
// rundown admission as before (no topology lock), then submits and waits.
template<typename ReqT, typename Handler, typename Fill>
kstd::error_code SubmitAndWait(const kernel::KDevicePtr<kernel::KDevice>& device,
                               Handler kernel::KDriverObject::* handler, bool needsHandler,
                               size_t maxTransfer, size_t* transferred, Fill&& fill) noexcept {
  if (!device->driverObject || !(device->driverObject.get()->*handler)) {
    if (needsHandler) return kernel::KernelError::Unsupported;
  }
  if (const auto status = CheckCanWait(); status) return status;
  if (!kernel::io::RetainDevice(*device)) return kernel::KernelError::DeviceNotReady;
  auto acquired       = kernel::AcquiredDevice::Adopt(device);
  const auto dispatch = DriverHandler(acquired, handler, true);

  SyncWaiter waiter;
  const auto submitted = SubmitFlight<ReqT>(kstd::move(acquired), kernel::InvalidIoContextId,
                                            kernel::AsyncRequestFlags::None, dispatch, maxTransfer,
                                            &SyncWaiterCallback, &waiter, fill);
  if (!submitted) return submitted.error();
  WaitForSync(waiter);
  if (transferred) *transferred = waiter.transferred;
  return waiter.status;
}
}// namespace

void kernel::io::InitFlights() noexcept {
  auto worker = KE_SCHED_CreateThread(&CompletionWorker, nullptr, ThreadPriority::Normal);
  if (!worker) {
    KE_Print("Failed to create IO completion thread: {}", worker.error().message());
    HAL_PLATFORM_Panic("Failed to create IO completion thread", __FILE__, __LINE__);
  }

  s_completionThread = kstd::move(*worker);
  IrqSpinLockGuard guard(s_flightLock);
  s_acceptFlights = true;
}

uint32_t kernel::io::FlightSlotCount() noexcept {
  IrqSpinLockGuard guard(s_flightLock);
  return s_slotCount;
}

kstd::error_code kernel::io::ResizeFlightTable(const uint32_t count) noexcept {
  if (count < kMinFlightSlots || count > kMaxFlightSlots) return KernelError::InvalidArgument;

  auto* memory = static_cast<FlightSlot*>(KE_Malloc(sizeof(FlightSlot) * count));
  if (!memory) return KernelError::OutOfMemory;
  for (uint32_t i = 0; i < count; ++i) ::new (static_cast<void*>(&memory[i])) FlightSlot{};

  FlightSlot* old   = nullptr;
  uint32_t oldCount = 0;
  bool swapped      = false;
  {
    IrqSpinLockGuard guard(s_flightLock);
    bool idle              = s_readyHead == nullptr;
    uint32_t maxGeneration = 0;
    for (uint32_t i = 0; idle && i < s_slotCount; ++i) {
      idle          = s_slots[i].state == FlightState::Free;
      maxGeneration = kstd::max(maxGeneration, s_slots[i].generation);
    }
    if (idle) {
      // Every new slot starts past every generation issued so far, so no old
      // handle can match a new flight.
      for (uint32_t i = 0; i < count; ++i) memory[i].generation = maxGeneration;
      old         = s_slots;
      oldCount    = s_slotCount;
      s_slots     = memory;
      s_slotCount = count;
      s_nextSlot  = 0;
      swapped     = true;
    }
  }

  FlightSlot* toFree       = swapped ? old : memory;
  const uint32_t freeCount = swapped ? oldCount : count;
  if (toFree != s_bootSlots) {
    for (uint32_t i = 0; i < freeCount; ++i) kstd::destroy_at(&toFree[i]);
    KE_Free(toFree);
  }
  return swapped ? kstd::error_code{} : kstd::error_code{KernelError::Retry};
}

void kernel::io::ConfigureFlightTable() noexcept {
  const auto localMachine = KE_CM_OpenRoot("LocalMachine");
  if (!localMachine) return;
  const auto key = KE_CM_OpenKey(*localMachine, "CurrentControlSet/System/IO/FlightSlots");
  if (!key) return;// Not configured: keep the boot table.
  const auto value = KE_CM_GetKeyValueUInt32(*key);
  
  if (!value) {
    KE_Print("IO: System\\IO\\FlightSlots is not a UInt32: {}", value.error().message());
    return;
  }
  
  if (*value == FlightSlotCount()) return;

  // Boot I/O can still be finishing on the completion worker. Give it time.
  constexpr int kAttempts = 1000;
  kstd::error_code status{KernelError::Retry};
  for (int attempt = 0; attempt < kAttempts && status == KernelError::Retry; ++attempt) {
    status = ResizeFlightTable(*value);
    if (status == KernelError::Retry) KE_SCHED_Yield();
  }
  
  if (status)
    KE_Print("IO: cannot use {} flight slots: {}; keeping {}", *value, status.message(), FlightSlotCount());
  else
    KE_Print("IO: flight table has {} slots", *value);
}

kstd::error_code kernel::io::QuiesceForRemoval(const KDevicePtr<KDevice>& device) noexcept {
  if (!device) return KernelError::InvalidArgument;
  if (!IsDeviceRundownStarted(*device)) return KernelError::InvalidState;
  if (const auto status = CheckCanWait(); status) return status;
  {
    IrqSpinLockGuard guard(s_flightLock);
    // Before the table opens no flight can exist, so there is nothing to drain.
    if (!s_acceptFlights) return {};
    for (auto& closed: s_closedScopes)
      if (closed.used && closed.device == device->id) closed = {};
  }

  // The removal transaction owns the device; this retain ignores the closed gate.
  RetainDeviceForRemoval(*device);
  SyncWaiter waiter;
  const auto submitted = SubmitQuiesce(AcquiredDevice::Adopt(device), InvalidIoContextId, InvalidIoContextId,
                                       false, &SyncWaiterCallback, &waiter);
  if (!submitted) return submitted.error();
  WaitForSync(waiter);
  return waiter.status;
}

void kernel::io::detail::AcceptFlightsWithoutWorker() noexcept {
  IrqSpinLockGuard guard(s_flightLock);
  s_acceptFlights = true;
}

size_t kernel::io::detail::DrainCompletions() noexcept {
  size_t count = 0;
  for (;;) {
    FlightSlot* slot;
    uint32_t stale;
    uint32_t duplicate;

    {
      IrqSpinLockGuard guard(s_flightLock);
      slot = s_readyHead;
      if (slot) {
        s_readyHead = slot->nextReady;
        if (!s_readyHead) s_readyTail = nullptr;
        slot->nextReady = nullptr;
      }
      stale                  = s_staleCompletions;
      duplicate              = s_duplicateCompletions;
      s_staleCompletions     = 0;
      s_duplicateCompletions = 0;
    }

    if (stale || duplicate) {
      KE_Print("IO: rejected KE_IO_Complete calls: {} stale, {} duplicate", stale, duplicate);
    }

    if (!slot) {
      return count;
    }

    NotifyAndRecycle(*slot);
    ++count;
  }
}

UNDOS_KERNEL_API_DEF void KE_IO_Complete(
    kernel::IoFlightHandle handle, kstd::error_code status, size_t transferred,
    kernel::IoCompletionFlags flags) noexcept {
  bool wake;

  {
    kernel::IrqSpinLockGuard guard(s_flightLock);
    // Wake only for the first rejected call so the worker logs it soon; a
    // storm of bad completions then adds no scheduler work until it drains.
    if (auto* slot = FindSlotLocked(handle); !slot) {
      wake = s_staleCompletions++ == 0 && s_duplicateCompletions == 0;
    } else if (slot->state != FlightState::Active || (slot->isQuiesce && slot->quiesceDriverDone)) {
      wake = s_duplicateCompletions++ == 0 && s_staleCompletions == 0;
    } else {
      const auto rawFlags = static_cast<uint32_t>(flags);

      slot->status          = status;
      slot->transferred     = transferred;
      slot->completionFlags = static_cast<kernel::IoCompletionFlags>(rawFlags & kKnownCompletionFlags);

      if (rawFlags & ~kKnownCompletionFlags) {
        slot->contractViolation = true;
      }

      // A count past the caller's buffer is a driver bug: never report bytes
      // the buffer cannot hold, and never report such a result as success.
      if (transferred > slot->maxTransfer) {
        slot->contractViolation = true;
        slot->transferred       = slot->maxTransfer;
        if (!status) slot->status = kernel::KernelError::DeviceError;
      }

      if (slot->isQuiesce) {
        slot->quiesceDriverDone = true;
        wake                    = FinishQuiesceIfDrainedLocked(*slot);
      } else {
        slot->state = FlightState::Completing;
        wake        = QueueIfReadyLocked(*slot);
      }
    }
  }

  if (wake) {
    WakeCompletionWorker();
  }
}

UNDOS_KERNEL_API_DEF kernel::IoSubmitResult KE_IO_ReadDeviceAsync(
    kernel::KDeviceId device, kernel::IoContextId context, uint64_t offset,
    kstd::span<uint8_t> buffer, kernel::AsyncRequestFlags flags,
    kernel::IoCompletionFn onComplete, void* cookie) noexcept {
  if (const auto status = ValidateAsyncBuffer(buffer); status)
    return kstd::unexpected(status);
  if (buffer.size() > UINT64_MAX - offset)
    return kstd::unexpected(kernel::KernelError::ArithmeticOverflow);
  auto acquired = PrepareAsyncSubmission(device, context, flags,
                                         &kernel::KDriverObject::ReadAsync, !buffer.empty());
  if (!acquired) return kstd::unexpected(acquired.error());
  // An empty read completes through the flight machinery without the driver.
  const auto dispatch = DriverHandler(*acquired, &kernel::KDriverObject::ReadAsync, !buffer.empty());

  return SubmitFlight<kernel::IORead>(kstd::move(*acquired), context, flags, dispatch, buffer.size(), onComplete,
                                      cookie, [&](kernel::IORead& req) {
                                        req.offset = offset;
                                        req.buffer = buffer;
                                      });
}

UNDOS_KERNEL_API_DEF kernel::IoSubmitResult KE_IO_WriteDeviceAsync(
    kernel::KDeviceId device, kernel::IoContextId context, uint64_t offset,
    kstd::span<const uint8_t> buffer, kernel::AsyncRequestFlags flags,
    kernel::IoCompletionFn onComplete, void* cookie) noexcept {
  if (const auto status = ValidateAsyncBuffer(buffer); status) {
    return kstd::unexpected(status);
  }

  if (buffer.size() > UINT64_MAX - offset) {
    return kstd::unexpected(kernel::KernelError::ArithmeticOverflow);
  }

  auto acquired = PrepareAsyncSubmission(device, context, flags,
                                         &kernel::KDriverObject::WriteAsync, !buffer.empty());

  if (!acquired) {
    return kstd::unexpected(acquired.error());
  }

  const auto dispatch = DriverHandler(*acquired, &kernel::KDriverObject::WriteAsync, !buffer.empty());

  return SubmitFlight<kernel::IOWrite>(kstd::move(*acquired), context, flags, dispatch, buffer.size(), onComplete,
                                       cookie, [&](kernel::IOWrite& req) {
                                         req.offset = offset;
                                         req.buffer = buffer;
                                       });
}

UNDOS_KERNEL_API_DEF kernel::IoSubmitResult KE_IO_GetMediaInfoAsync(
    kernel::KDeviceId device, kernel::IoContextId context, kernel::KDiskMediaInfo* outInfo,
    kernel::AsyncRequestFlags flags, kernel::IoCompletionFn onComplete, void* cookie) noexcept {
  if (!outInfo) {
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  }

  *outInfo      = {};
  auto acquired = PrepareAsyncSubmission(device, context, flags, &kernel::KDriverObject::GetMediaInfoAsync);

  if (!acquired) {
    return kstd::unexpected(acquired.error());
  }

  const auto dispatch = DriverHandler(*acquired, &kernel::KDriverObject::GetMediaInfoAsync, true);
  return SubmitFlight<kernel::IOGetMediaInfo>(kstd::move(*acquired), context, flags, dispatch,
                                              sizeof(kernel::KDiskMediaInfo), onComplete, cookie,
                                              [&](kernel::IOGetMediaInfo& req) { req.outInfo = outInfo; });
}

UNDOS_KERNEL_API_DEF kernel::IoSubmitResult KE_IO_FlushMediaAsync(
    kernel::KDeviceId device, kernel::IoContextId context,
    kernel::AsyncRequestFlags flags, kernel::IoCompletionFn onComplete, void* cookie) noexcept {
  auto acquired = PrepareAsyncSubmission(device, context, flags, &kernel::KDriverObject::FlushAsync, false);
  if (!acquired) return kstd::unexpected(acquired.error());
  // Without a flush handler there is no cache to flush; the IO manager completes with success.
  const auto dispatch = DriverHandler(*acquired, &kernel::KDriverObject::FlushAsync, true);
  return SubmitFlight<kernel::IOFlush>(kstd::move(*acquired), context, flags, dispatch, 0, onComplete, cookie,
                                       [](kernel::IOFlush&) {});
}

UNDOS_KERNEL_API_DEF kernel::IoSubmitResult KE_IO_ControlDeviceAsync(
    kernel::KDeviceId device, kernel::IoContextId context, uint32_t code,
    kstd::span<const uint8_t> input, kstd::span<uint8_t> output, size_t* outTransferred,
    kernel::AsyncRequestFlags flags, kernel::IoCompletionFn onComplete, void* cookie) noexcept {
  if (outTransferred) *outTransferred = 0;
  if (const auto status = ValidateAsyncBuffer(input); status)
    return kstd::unexpected(status);
  if (const auto status = ValidateAsyncBuffer(output); status)
    return kstd::unexpected(status);
  auto acquired = PrepareAsyncSubmission(device, context, flags, &kernel::KDriverObject::DeviceControlAsync);
  if (!acquired) return kstd::unexpected(acquired.error());
  const auto dispatch = DriverHandler(*acquired, &kernel::KDriverObject::DeviceControlAsync, true);
  return SubmitFlight<kernel::IODeviceControl>(kstd::move(*acquired), context, flags, dispatch, output.size(),
                                               onComplete, cookie, [&](kernel::IODeviceControl& req) {
                                                 req.code           = code;
                                                 req.input          = input;
                                                 req.output         = output;
                                                 req.outTransferred = outTransferred;
                                               });
}

UNDOS_KERNEL_API_DEF kernel::IoSubmitResult KE_IO_QuiesceDeviceAsync(
    kernel::KDeviceId device, kernel::IoContextId context, kernel::IoCompletionFn onComplete,
    void* cookie) noexcept {
  auto acquired = PrepareAsyncSubmission(device, context, kernel::AsyncRequestFlags::None,
                                         &kernel::KDriverObject::QuiesceIo, false);
  if (!acquired) return kstd::unexpected(acquired.error());
  return SubmitQuiesce(kstd::move(*acquired), context, context, true, onComplete, cookie);
}

UNDOS_KERNEL_API_DEF kernel::IoCancelResult KE_IO_CancelAsync(kernel::IoFlightHandle handle) noexcept {
  // Neither an invalid flight identity nor a malformed grouping key can identify a flight.
  if (!handle.IsValid() || !ValidAsyncContext(handle.context))
    return kernel::IoCancelResult::NotFound;

  FlightSlot* slot;
  kernel::CancelIoFn cancel{};
  {
    kernel::IrqSpinLockGuard guard(s_flightLock);
    slot = FindSlotLocked(handle);
    if (!slot || slot->state != FlightState::Active) {
      return kernel::IoCancelResult::NotFound;
    }

    // A quiesce ends through its drain, not through the driver's cancel.
    if (slot->isQuiesce) {
      return kernel::IoCancelResult::Uncancellable;
    }

    cancel = DriverCancel(*slot);
    if (!cancel) {
      return kernel::IoCancelResult::Uncancellable;
    }

    // The driver may not have queued the request yet; send the cancel when dispatch returns.
    if (slot->dispatchRefs != 0) {
      slot->cancelPending = true;
      return kernel::IoCancelResult::Deferred;
    }

    // Completion can be recorded while CancelIo runs, but notification waits for this reference.
    ++slot->cancelRefs;
  }

  const auto result = cancel(slot->device.Ptr(), *slot->request);
  ReleaseCall(*slot, &FlightSlot::cancelRefs);
  return result;
}

// region Blocking adapters

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_ReadDevice(
    const kernel::KDevicePtr<kernel::KDevice>& device, uint64_t offset, kstd::span<uint8_t> buffer,
    size_t& transferred) noexcept {
  transferred = 0;
  if (!device || !buffer.data()) return kernel::KernelError::InvalidArgument;
  if (buffer.empty()) return {};
  if (buffer.size() > UINT64_MAX - offset) return kernel::KernelError::ArithmeticOverflow;
  return SubmitAndWait<kernel::IORead>(device, &kernel::KDriverObject::ReadAsync, true, buffer.size(), &transferred,
                                       [&](kernel::IORead& req) {
                                         req.offset = offset;
                                         req.buffer = buffer;
                                       });
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_WriteDevice(
    const kernel::KDevicePtr<kernel::KDevice>& device, uint64_t offset, kstd::span<const uint8_t> buffer,
    size_t& transferred) noexcept {
  transferred = 0;
  if (!device || !buffer.data()) return kernel::KernelError::InvalidArgument;
  if (buffer.empty()) return {};
  if (buffer.size() > UINT64_MAX - offset) return kernel::KernelError::ArithmeticOverflow;
  return SubmitAndWait<kernel::IOWrite>(device, &kernel::KDriverObject::WriteAsync, true, buffer.size(),
                                        &transferred, [&](kernel::IOWrite& req) {
                                          req.offset = offset;
                                          req.buffer = buffer;
                                        });
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_GetMediaInfo(
    const kernel::KDevicePtr<kernel::KDevice>& device, kernel::KDiskMediaInfo& info) noexcept {
  info = {};
  if (!device) return kernel::KernelError::InvalidArgument;
  return SubmitAndWait<kernel::IOGetMediaInfo>(device, &kernel::KDriverObject::GetMediaInfoAsync, true,
                                               sizeof(kernel::KDiskMediaInfo), nullptr,
                                               [&](kernel::IOGetMediaInfo& req) { req.outInfo = &info; });
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_FlushMedia(const kernel::KDevicePtr<kernel::KDevice>& device) noexcept {
  if (!device) return kernel::KernelError::InvalidArgument;
  return SubmitAndWait<kernel::IOFlush>(device, &kernel::KDriverObject::FlushAsync, false, 0, nullptr,
                                        [](kernel::IOFlush&) {});
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_ControlDevice(
    const kernel::KDevicePtr<kernel::KDevice>& device, uint32_t code, kstd::span<const uint8_t> input,
    kstd::span<uint8_t> output, size_t& transferred) noexcept {
  transferred = 0;
  if (!device) return kernel::KernelError::InvalidArgument;
  if (ValidateAsyncBuffer(input) || ValidateAsyncBuffer(output)) return kernel::KernelError::InvalidArgument;
  return SubmitAndWait<kernel::IODeviceControl>(device, &kernel::KDriverObject::DeviceControlAsync, true,
                                                output.size(), &transferred, [&](kernel::IODeviceControl& req) {
                                                  req.code   = code;
                                                  req.input  = input;
                                                  req.output = output;
                                                });
}

// endregion
