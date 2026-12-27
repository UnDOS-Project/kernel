#include <kernel/ob/event_broadcaster.hpp>
#include <kernel/pnp/pnp_manager.hpp>

#include <mutex.hpp>

#include "pnp_internal.hpp"

namespace kernel::pnp::detail {
Mutex s_queueLock;
kstd::list<PnpWorkItem> s_workQueue;
// Devices processed while no driver matched them (guarded by s_queueLock).
// A driver that registers later re-queues the ones it matches, as Windows
// 2000 re-examines unbound devices when a new driver arrives.
kstd::list<PnpWorkItem> s_unboundDevices;
// Serialises "match a device or park it as unbound" (ProcessDevice) against
// "register a driver and re-examine parked devices" (KE_PNP_RegisterDriver),
// so a driver arriving between a failed match and the park is never missed.
// Lock order: s_bindLock, then s_registryLock / s_queueLock.
Mutex s_bindLock;
// Auto-reset dispatcher header used to park the worker. The signal is sticky
// (KDispatcherHeader::TryAcquire consumes it), so a KE_PNP_ReportNewDevice
// that lands between the worker observing an empty queue and actually going to
// sleep cannot be lost - which the old KE_SCHED_Block/Unblock pair could not
// guarantee.
KDispatcherHeader s_workAvailable{};

}// namespace kernel::pnp::detail

using namespace kernel::pnp::detail;

namespace {
kernel::KDevicePtr<kernel::KDeviceBus> s_rootDevice;
bool s_workerBusy = false;
kernel::KObjectPtr<kernel::KThreadObject> s_pnpThread;

// Driver services PnP wants loaded (DeviceEvent::DriverRequested). Taken by
// the loader; leaf lock, never held while broadcasting.
kernel::Mutex s_demandRequestLock;
kstd::list<kstd::string> s_demandRequests;

}// namespace

void kernel::pnp::detail::RequestDriverLoad(const kstd::string &service) {
  {
    kstd::unique_lock guard(s_demandRequestLock);
    s_demandRequests.push_back(service);
  }
  const auto status = kernel::event::broadcast(
      s_rootDevice, kernel::event::make_event_code(KE_PNP_EventCategory(), DeviceEvent::DriverRequested));
  if (status)
    KE_Print("PnP: driver-request event not queued ({}); the loader drains it later", status.message());
}

namespace kernel::pnp {
static void PnPThread(void *) {
  while (true) {
    PnpWorkItem item;
    bool hasItem = false;

    {
      kstd::unique_lock guard(s_queueLock);
      if (s_workQueue.empty()) {
        s_workerBusy = false;
      } else {
        item = s_workQueue.front();
        s_workQueue.pop_front();
        s_workerBusy = true;
        hasItem = true;
      }
    }

    if (hasItem) {
      if (!item.removal.empty()) {
        if (const auto status = CompleteStackRemoval(item.removal))
          KE_Print("PnP: removal completed with error: {}", status.message());
      } else {
        ProcessDevice(item);
      }

      kstd::unique_lock guard(s_queueLock);
      if (s_workQueue.empty()) {
        s_workerBusy = false;
      }
    } else {
      if (const auto waitStatus = KE_SCHED_WaitForHeader(s_workAvailable, WAIT_INFINITE)) {
        KE_Print("PnP worker wait failed: {}", waitStatus.message());
        KE_SCHED_Yield();
      }
    }
  }
}

void init() {
  // Create the kernel-owned root enumerator (\Device\Root). It has no driver
  // object; its child PDOs are tracked in the PnpRootContext extension.
  auto root = KE_IO_CreateBus(nullptr, 0, "ROOT");
  if (!root) {
    KE_Print("Failed to initialize PnP: {}", root.error().message());
    HAL_PLATFORM_Panic("Failed to initialize PnP", __FILE__, __LINE__);
  }
  s_rootDevice = *root;
  s_workAvailable.manualReset = false;
  s_workAvailable.signalled = false;
  // Driver binding is part of the boot critical path. An Idle worker can be
  // starved by a Normal-priority quiescence loop waiting for its own work.
  auto worker = KE_SCHED_CreateThread(&PnPThread, nullptr, ThreadPriority::Normal);
  if (!worker) {
    KE_Print("Failed to initialize PnP: {}", worker.error().message());
    HAL_PLATFORM_Panic("Failed to initialize PnP", __FILE__, __LINE__);
  }
  s_pnpThread = *worker;
}

event::Source DemandLoadEventSource() {
  return kernel::event::make_source(s_rootDevice); // TODO: Check if rootDevice->id is valid
}

bool TakeDemandRequest(kstd::string &service) {
  kstd::unique_lock guard(s_demandRequestLock);
  if (s_demandRequests.empty())
    return false;
  service = s_demandRequests.front();
  s_demandRequests.pop_front();
  return true;
}

}// namespace kernel::pnp

UNDOS_KERNEL_API_DEF kernel::KDevicePtr<kernel::KDeviceBus> KE_PNP_GetRootDevice() noexcept {
  return s_rootDevice;
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KDevicePtr<kernel::KDevice>, kstd::error_code>
KE_PNP_ReportRootDevice(const kstd::string_view &hardwareId) noexcept {
  // Create a PDO named after (and advertising) the given hardware id.
  auto pdo = KE_IO_CreateDevice(
      nullptr,
      0,
      hardwareId,
      kernel::device_type::Unknown);
  if (!pdo)
    return kstd::unexpected(pdo.error());
  pdo.value()->hardwareId = hardwareId;

  if (const auto status = KE_PNP_ReportNewDevice(s_rootDevice, *pdo))
    return kstd::unexpected(status);

  return *pdo;
}

UNDOS_KERNEL_API_DEF const kernel::event::Category &KE_PNP_EventCategory() noexcept {
  struct PnpEventCategory final : kernel::event::Category {
    [[nodiscard]] const char *name() const noexcept override { return "PnP"; }
    [[nodiscard]] kstd::string_view message(int) const noexcept override { return ""; }
    [[nodiscard]] bool equivalent(const kernel::event::Code &code) const noexcept override { return &code.category() == this; }
  };
  static PnpEventCategory category;

  return category;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_ReportNewDevice(
    const kernel::KDevicePtr<kernel::KDeviceBus> &parent,
    const kernel::KDevicePtr<kernel::KDevice> &pdo) noexcept {
  if (!pdo) [[unlikely]] {
    KE_Print("KE_PNP_ReportNewDevice: PDO is null.");
    return kernel::KernelError::InvalidArgument;
  }

  KE_Print("KE_PNP_ReportNewDevice: PDO {} (type hash 0x{x})", pdo->Name(), pdo->deviceType.value);

  // Parent tracking: the tree shape must be visible immediately, so this part
  // stays synchronous. Everything else (identify, bind, resources, start,
  // recursive enumerate, class-trigger) is deferred to the PnP worker thread.
  if (parent) {
    if (const auto status = KE_IO_AttachChildDevice(parent, pdo)) {
      return status;
    }
  }

  {
    kstd::unique_lock guard(s_queueLock);
    s_workQueue.emplace_back(PnpWorkItem{.parent = parent ? parent->id : kernel::InvalidDeviceId, .pdo = pdo->id, .service = {}, .triggersRun = false, .removal = {}});
  }

  // Sticky signal: safe even if the worker has not reached its wait yet, and
  // safe before init() created the thread at all.
  KE_EVENT_Signal(s_workAvailable, false);
  return {};
}

UNDOS_KERNEL_API_DEF void KE_PNP_WaitForQuiescence() noexcept {
  while (true) {
    {
      kstd::unique_lock guard(s_queueLock);
      if (s_workQueue.empty() && !s_workerBusy) {
        return;
      }
    }

    KE_SCHED_Yield();
  }
}
