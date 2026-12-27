#include "power_tree.hpp"

#include <kernel/acquired_device.hpp>
#include <kernel/io.hpp>
#include <kernel/kobject/KDriverObject.hpp>

namespace kernel::power {
namespace {
bool Participates(const KDevicePtr<KDevice> &d) {
  return d->driverObject && d->pnpState == KPnpState::Started && d->powerState == DevicePowerState::D0;
}

bool HasCallbacks(const KDevicePtr<KDevice> &d) {
  return d->driverObject->Suspend && d->driverObject->Resume;
}
}// namespace

void CollectSuspendOrder(const KDevicePtr<KDevice> &root, DeviceList &out) {
  if (!root) return;
  auto order = KE_IO_GetDeviceTreeOrder(root);
  for (const auto &device: order) out.push_back(device);
}

kstd::error_code SuspendTree(const KDevicePtr<KDevice> &root, TreeMode mode, DeviceList &suspended) {
  DeviceList order;
  CollectSuspendOrder(root, order);

  if (mode == TreeMode::Suspend) {
    for (const auto &d: order) {
      if (Participates(d) && !HasCallbacks(d)) return KernelError::Unsupported;
    }
  }

  for (const auto &d: order) {
    if (!Participates(d) || !HasCallbacks(d)) continue;
    // Through the rundown gate: a device whose removal began is skipped.
    // The acquisition is held until resume, so removal of a suspended
    // device waits for it to be resumed rather than racing the hardware.
    auto acquired = KE_IO_AcquireDevice(d->id);
    if (!acquired) continue;
    if (const auto status = d->driverObject->Suspend(d); status) {
      ResumeDevices(suspended);
      return status;
    }
    d->powerState = DevicePowerState::D3;
    suspended.push_back(acquired.Detach());
  }
  return {};
}

size_t ResumeDevices(DeviceList &suspended) {
  size_t failures = 0;
  for (auto it = suspended.rbegin(); it != suspended.rend(); ++it) {
    const auto &d = *it;
    // Takes back the acquisition SuspendTree kept; released after Resume.
    const auto held = AcquiredDevice::Adopt(d);
    if (d->driverObject->Resume(d)) {
      ++failures;
      continue;
    }
    d->powerState = DevicePowerState::D0;
  }
  suspended.clear();
  return failures;
}
}// namespace kernel::power
