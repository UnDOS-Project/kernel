#include "stdkrn.hpp"
#include <kernel/io/flights.hpp>
#include <kernel/ob/event_broadcaster.hpp>
#include <kernel/resource.hpp>
#include <mutex.hpp>

#include "pnp_internal.hpp"

namespace kernel::pnp::detail {
namespace {
// Ids whose removal was claimed but not yet completed, and the signal raised
// whenever one completes. Lets callers that don't own a removal wait for it.
constinit Mutex s_removalLock;
kstd::list<KDeviceId> s_removalsInProgress;
KDispatcherHeader s_removalDone{};

// Failed removals, never evicted. A device's removal is claimed at most once
// (the gate is sticky) and a failed device is leaked with its resources, so
// this grows by at most one entry per leaked device. `seq` orders entries
// against RemovalSequence() so waiters see only failures after they began.
struct RemovalFailure {
  KDeviceId id;
  kstd::error_code error;
  uint64_t seq;
};
kstd::list<RemovalFailure> s_removalFailures;
uint64_t s_removalSeq = 0;

}// namespace

uint64_t RemovalSequence() {
  kstd::unique_lock guard(s_removalLock);
  return s_removalSeq;
}

kstd::error_code RemovalFailureSince(const KDeviceId id, const uint64_t seq) {
  kstd::unique_lock guard(s_removalLock);
  for (const auto& entry: s_removalFailures)
    if (entry.id == id && entry.seq > seq) return entry.error;
  return {};
}

bool IsRemovalInProgress(const KDeviceId id) {
  kstd::unique_lock guard(s_removalLock);
  for (const auto& pending: s_removalsInProgress)
    if (pending == id) return true;
  return false;
}

void WaitForAnyRemovalCompletion() {
  (void) KE_SCHED_WaitForHeader(s_removalDone, kstd::chrono::milliseconds{100});
}

kstd::list<KDevicePtr<KDevice>> BeginStackRemoval(const KDevicePtr<KDevice>& device, StackClaim* outcome) {
  if (!device) {
    if (outcome) *outcome = StackClaim::Unknown;
    return {};
  }
  kstd::list<KDevicePtr<KDevice>> toRemove;
  {
    // Claim the whole stack and record it in one step: a waiter checking
    // under s_removalLock sees either an open gate or the in-progress record,
    // never a closed gate without a record. Lock order: removal -> topology.
    kstd::unique_lock guard(s_removalLock);
    toRemove = KE_IO_BeginStackRemoval(device->id, outcome);
    for (const auto& current: toRemove)
      s_removalsInProgress.push_back(current->id);
  }

  // Broadcast only once this job owns the stack, so a subscriber reporting
  // the removal again finds it claimed instead of recursing. The gate is
  // already closed: subscribers identify the device by source.kdevice.
  const auto removingEvent = kernel::event::make_event_code(KE_PNP_EventCategory(), DeviceEvent::Removing);
  for (const auto& current: toRemove) {
    kernel::event::broadcast_sync(current, removingEvent);
  }
  return toRemove;
}

kstd::error_code CompleteStackRemoval(const kstd::list<KDevicePtr<KDevice>>& toRemove) {
  // The gates are closed (BeginStackRemoval). Top to bottom: cancel and
  // quiesce each device's flights and wait for their notifications, then
  // wait for the remaining holders, before any remove routine runs or
  // resources go back to the arbiter. A driver without CancelIo lets its
  // flights complete naturally.
  for (auto it = toRemove.rbegin(); it != toRemove.rend(); ++it) {
    if (const auto status = kernel::io::QuiesceForRemoval(*it); status)
      KE_Print("PnP: quiescing {} failed: {}", (*it)->Name(), status.message());
  }
  for (const auto& current: toRemove) {
    KE_IO_WaitForDeviceRundown(*current, 0);
  }

  kstd::error_code result{};
  struct Outcome {
    KDeviceId id;
    kstd::error_code error;
  };
  kstd::list<Outcome> failures;
  for (auto it = toRemove.rbegin(); it != toRemove.rend(); ++it) {
    const auto& current = *it;
    kstd::error_code error{};
    if (current->driverObject && current->driverObject->RemoveDevice)
      error = current->driverObject->RemoveDevice(current);
    if (error) {
      KE_Print("PnP: RemoveDevice failed for {}: {}", current->Name(), error.message());
      if (!result)
        result = error;
      failures.push_back(Outcome{.id = current->id, .error = error});
    }
  }
  // Also record the stack's failure under its bottom id (the PDO): a parent
  // that only knows its child PDO then sees a failure from any filter above
  // it, even one that attached after the parent looked at the stack.
  if (!failures.empty() && !toRemove.empty() && !(failures.front().id == toRemove.front()->id)) {
    bool bottomFailed = false;
    for (const auto& failure: failures)
      if (failure.id == toRemove.front()->id) bottomFailed = true;
    if (!bottomFailed) failures.push_back(Outcome{.id = toRemove.front()->id, .error = result});
  }
  // One decision for the whole stack: grants usually sit on the PDO while
  // the FDO above drives the hardware, so any failure keeps every grant of
  // the stack reserved (leaked on purpose; the gate stays closed).
  if (failures.empty()) {
    // RemoveDevice stopped the hardware. Stop what the drivers left running
    // (registered producers, connected interrupts) before the resources go.
    // This runs after RemoveDevice because a bus driver removes its children
    // inside its own RemoveDevice, and their I/O still needs its workers.
    for (auto it = toRemove.rbegin(); it != toRemove.rend(); ++it) (void) io::RundownProducers(*it);
    for (const auto& current: toRemove) KE_RES_ReleaseResources(current);
  } else {
    KE_Print("PnP: keeping the resources of the whole stack after a failed removal");
  }

  const auto stoppedEvent = kernel::event::make_event_code(KE_PNP_EventCategory(), DeviceEvent::Stopped);
  for (const auto& current: toRemove) {
    // Notification only: the removal already succeeded or failed above.
    if (const auto error = kernel::event::broadcast(current, stoppedEvent))
      KE_Print("PnP: cannot broadcast Stopped for {}: {}", current->Name(), error.message());
  }

  {
    kstd::unique_lock guard(s_removalLock);
    // Publish failures before dropping the in-progress records, so a waiter
    // that sees completion also sees the error.
    ++s_removalSeq;
    for (const auto& failure: failures) {
      s_removalFailures.push_back(RemovalFailure{.id = failure.id, .error = failure.error, .seq = s_removalSeq});
    }

    for (const auto& current: toRemove) {
      for (auto it = s_removalsInProgress.begin(); it != s_removalsInProgress.end(); ++it) {
        if (*it == current->id) {
          s_removalsInProgress.erase(it);
          break;
        }
      }
    }
  }
  KE_EVENT_Signal(s_removalDone, true);

  return result;
}
}// namespace kernel::pnp::detail


UNDOS_KERNEL_API_DEF bool KE_PNP_IsRemovalInProgress(const kernel::KDeviceId device) noexcept {
  return kernel::pnp::detail::IsRemovalInProgress(device);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_GetRemovalFailure(const kernel::KDeviceId device) noexcept {
  return kernel::pnp::detail::RemovalFailureSince(device, 0);
}
