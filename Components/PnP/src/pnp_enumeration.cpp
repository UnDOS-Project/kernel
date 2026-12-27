#include "stdkrn.hpp"
#include <kernel/pnp/pnp_manager.hpp>

#include <kernel/configuration_manager.hpp>

#include "pnp_internal.hpp"

namespace {

bool IsAllDigits(const kstd::string_view text) {
  if (text.empty()) return false;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] < '0' || text[i] > '9') return false;
  }
  return true;
}

}// namespace

namespace kernel::pnp {

void EnumerateRootFromHive(RootStartPhase phase) {
  // Unified Windows 2000-style Enum\Root: every subkey of LocalMachine/Enum/Root
  // is a ROOT child (boot buses, fixed legacy ISA devices with LogConf, and
  // last-resort fallbacks). Subkeys are reported in index order for `phase`.
  const auto localMachine = KE_CM_OpenRoot("LocalMachine");
  if (!localMachine) {
    KE_Print("PnP: ROOT enumeration: failed to open LocalMachine: {}", localMachine.error().message());
    return;
  }

  const auto enumKey = KE_CM_OpenKey(*localMachine, "CurrentControlSet/Enum");
  if (!enumKey) {
    KE_Print("PnP: ROOT enumeration: no CurrentControlSet/Enum key: {}", enumKey.error().message());
    return;
  }

  const auto rootKey = KE_CM_OpenKey(*enumKey, "Root");
  if (!rootKey) {
    KE_Print("PnP: ROOT enumeration: no CurrentControlSet/Enum/Root key: {}", rootKey.error().message());
    return;
  }

  for (uint32_t index = 0;; ++index) {
    const auto childEntry = KE_CM_EnumKey(*rootKey, index);
    if (!childEntry) {
      KE_Print("PnP: ROOT enumeration failed: {}", childEntry.error().message());
      break;
    }

    if (!childEntry->available)
      break;
    const auto childName = childEntry->name;

    const auto childKey = KE_CM_OpenKey(*rootKey, childName);
    if (!childKey) {
      KE_Print("PnP: ROOT entry '{}' cannot be opened: {}", childName, childKey.error().message());
      continue;
    }

    if (detail::ResolveRootPhase(*childKey) != phase) {
      continue;
    }

    if (detail::IsEnumKeyDisabled(*childKey)) {
      KE_Print("PnP: ROOT\\{} is disabled, skipping", childName);
      continue;
    }

    kstd::string hwid;
    if (const auto err = detail::ReadHiveString(*childKey, "HardwareId", hwid); err) {
      if (const auto fallback = detail::ReadHiveString(*childKey, "HwID", hwid); fallback) {
        KE_Print("PnP: ROOT entry '{}' has no HardwareId, skipping", childName);
        continue;
      }
    }
    if (hwid.empty()) {
      KE_Print("PnP: ROOT entry '{}' has an empty HardwareId, skipping", childName);
      continue;
    }

    // No hardware access here: the presence probe (ProbePort, or the first
    // LogConf/IoPorts start) runs in ProcessDevice after PnP reserved the
    // entry's grant. An absent device keeps a Stopped PDO.
    const kstd::string_view id(hwid.data(), hwid.size());
    const bool numericEntry = IsAllDigits(childName);
    const kstd::string_view pdoName = numericEntry ? id : childName;
    auto pdo = KE_IO_CreateDevice(
        nullptr, 0, pdoName, kernel::device_type::Unknown,
        numericEntry ? CreateDeviceFlags::MultipleAllowed : CreateDeviceFlags::None);
    if (!pdo) {
      KE_Print("PnP: failed to create ROOT PDO '{}': {}", childName, pdo.error().message());
      continue;
    }
    (*pdo)->hardwareId = id;
    kstd::format((*pdo)->instanceId, "Root/{}", childName);

    KE_Print("PnP: ROOT\\{} -> {}", childName, id);
    if (const auto status = KE_PNP_ReportNewDevice(KE_PNP_GetRootDevice(), *pdo); status) {
      KE_Print("PnP: failed to report ROOT entry '{}': {}", childName, status.message());
    }
  }
}
}// namespace kernel::pnp

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_EnumerateBus(const kernel::KDevicePtr<kernel::KDeviceBus> &busDevice) noexcept {
  if (!busDevice)
    return kernel::KernelError::InvalidArgument;
  if (!busDevice->driverObject)
    return kernel::KernelError::DeviceNotReady;

  // 1. Trigger hardware enumeration
  if (busDevice->driverObject->EnumerateDevices) {
    busDevice->driverObject->EnumerateDevices(busDevice);
  }

  // 2. Query discovered children
  if (busDevice->driverObject->GetChildCount && busDevice->driverObject->GetChild) {
    const size_t num_children = busDevice->driverObject->GetChildCount(busDevice);
    for (size_t i = 0; i < num_children; i++) {
      if (const auto child = busDevice->driverObject->GetChild(busDevice, i)) {
        // A rescan returns children reported earlier; only new ones are reported.
        if (KE_IO_GetParentBus(child).get() != busDevice.get()) {
          if (const auto status = KE_PNP_ReportNewDevice(busDevice, child)) {
            return status;
          }
        }
      }
    }
  }

  return {};
}
