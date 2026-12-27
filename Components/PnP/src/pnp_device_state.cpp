#include "stdkrn.hpp"
#include <kernel/ob/event_broadcaster.hpp>
#include <kernel/resource.hpp>
#include <mutex.hpp>

#include "pnp_internal.hpp"

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_ReportMediaChanged(const kernel::KDevicePtr<kernel::KDevice> &device) noexcept {
  if (!device) {
    return kernel::KernelError::InvalidArgument;
  }

  return kernel::event::broadcast(
      device, kernel::event::make_event_code(
                  KE_PNP_EventCategory(), kernel::pnp::DeviceEvent::MediaChanged));
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_ReportRemovedDevice(const kernel::KDevicePtr<kernel::KDevice> &device) noexcept {
  using namespace kernel::pnp::detail;
  if (!device) {
    return kernel::KernelError::InvalidArgument;
  }

  // A permanent stack is refused outright (not "already removed"), so a
  // parent fails its own removal and keeps its grants instead of detaching a
  // live child. Decided by the claim itself, under one lock.
  auto claim = kernel::StackClaim::Unknown;
  auto toRemove = BeginStackRemoval(device, &claim);
  if (claim == kernel::StackClaim::Permanent)
    return kernel::KernelError::InvalidState;
  if (toRemove.empty())
    return {};

  // The drain and teardown run on the PnP worker, so a caller holding an
  // acquisition (e.g. from inside the device's own callback) never waits on
  // itself.
  {
    kstd::unique_lock guard(s_queueLock);
    s_workQueue.emplace_back(PnpWorkItem{
      .parent = kernel::InvalidDeviceId,
      .pdo = kernel::InvalidDeviceId,
      .service = {},
      .triggersRun = false,
      .removal = kstd::move(toRemove),
    });
  }
  KE_EVENT_Signal(s_workAvailable, false);
  return {};
}

namespace {
// Takes every queued removal job that owns a device of `stack` off the work
// queue so the caller can finish it inline. Without this, a caller running on
// the PnP worker (e.g. a bus RemoveDevice) would wait for a job only it could run.
template<typename Stack>
kstd::list<kstd::list<kernel::KDevicePtr<kernel::KDevice>>> TakeQueuedRemovals(const Stack &stack) {
  using namespace kernel::pnp::detail;
  kstd::list<kstd::list<kernel::KDevicePtr<kernel::KDevice>>> taken;
  kstd::unique_lock guard(s_queueLock);
  for (auto it = s_workQueue.begin(); it != s_workQueue.end();) {
    bool overlaps = false;
    for (const auto &queued: it->removal) {
      for (const auto &mine: stack)
        if (queued->id == mine->id) overlaps = true;
    }
    if (overlaps) {
      taken.push_back(kstd::move(it->removal));
      it = s_workQueue.erase(it);
    } else {
      ++it;
    }
  }
  return taken;
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_RemoveDeviceAndWait(const kernel::KDevicePtr<kernel::KDevice> &device) noexcept {
  using namespace kernel::pnp::detail;
  if (!device) {
    return kernel::KernelError::InvalidArgument;
  }
  // Snapshot first: any removal of the stack completing from here on is
  // reported, even if it finishes before we observe it.
  const auto startSeq = RemovalSequence();
  auto claim = kernel::StackClaim::Unknown;
  auto claimed = BeginStackRemoval(device, &claim);
  if (claim == kernel::StackClaim::Permanent)
    return kernel::KernelError::InvalidState;
  // Read after the claim: once any device of it is removing, attach is
  // refused, so this is the complete stack.
  const auto stack = KE_IO_GetDeviceStack(device);
  auto result = CompleteStackRemoval(claimed);
  // Devices another job claimed first: wait for that job to finish too, so
  // the stack is fully torn down when this returns. On every wake-up, jobs
  // queued for this stack since the last pass are finished inline: another
  // thread may claim a device and queue its job only after we started
  // waiting, and if we are the PnP worker nobody else would ever run it.
  // Rule: never call this from a synchronous Removing subscriber for the
  // stack being notified; it would wait for its own notification. Use
  // KE_PNP_ReportRemovedDevice there instead.
  for (;;) {
    for (const auto &job: TakeQueuedRemovals(stack)) {
      if (const auto error = CompleteStackRemoval(job); error && !result)
        result = error;
    }
    bool pending = false;
    for (const auto &current: stack) {
      if (!IsRemovalInProgress(current->id)) continue;
      pending = true;
    }
    if (!pending) break;
    WaitForAnyRemovalCompletion();
  }
  // Jobs run elsewhere (worker or another caller) since this call began:
  // surface their failure too. Removals finished before this call aren't
  // reported again, so a repeated remove of a dead stack still succeeds.
  for (const auto &current: stack) {
    if (result) break;
    result = RemovalFailureSince(current->id, startSeq);
  }
  return result;
}
