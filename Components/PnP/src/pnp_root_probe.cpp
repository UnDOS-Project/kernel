#include "stdkrn.hpp"

#include <kernel/configuration_manager.hpp>
#include <kernel/hal_interface.hpp>
#include <kernel/resource.hpp>

#include "pnp_internal.hpp"

namespace kernel::pnp::detail {

uint8_t (*g_rootProbeRead)(uint16_t port) = HAL_IO_In8;

namespace {
bool HasFixedResources(const KConfigurationKeyPtr &entryKey) {
  KConfigurationKeyPtr resKey = entryKey;
  if (const auto logConf = KE_CM_OpenKey(entryKey, "LogConf")) {
    resKey = *logConf;
  }
  return static_cast<bool>(KE_CM_OpenKey(resKey, "IoPorts")) ||
         static_cast<bool>(KE_CM_OpenKey(resKey, "Memory")) ||
         static_cast<bool>(KE_CM_OpenKey(resKey, "Irq")) ||
         static_cast<bool>(KE_CM_OpenKey(resKey, "Dma"));
}
}// namespace

// Entries with fixed resources and no Start default to Automatic (legacy ISA
// hardware that waits for PnP buses); entries without them default to Boot
// (root buses).
RootStartPhase ResolveRootPhase(const KConfigurationKeyPtr &entryKey) {
  kstd::string start;
  if (!ReadHiveString(entryKey, "Start", start)) {
    const kstd::string_view sv(start.data(), start.size());
    if (sv == "Boot") return RootStartPhase::Boot;
    if (sv == "BootFallback") return RootStartPhase::BootFallback;
    if (sv == "Automatic") return RootStartPhase::Automatic;
    if (sv == "LastResort") return RootStartPhase::LastResort;
  }
  return HasFixedResources(entryKey) ? RootStartPhase::Automatic : RootStartPhase::Boot;
}

// ProbePort wins; without it, the first LogConf/IoPorts start is sampled
// (the entry's LogConf, or values directly on the entry when it has none).
RootProbePlan ResolveRootProbe(const KConfigurationKeyPtr &enumKey) {
  if (!enumKey) return {};

  kstd::string probeStr;
  if (!ReadHiveString(enumKey, "ProbePort", probeStr)) {
    const kstd::string_view sv(probeStr.data(), probeStr.size());
    if (sv == "none" || sv == "false") return {};
    uint32_t port = 0;
    if (ParseHiveUInt32(sv, port) || port > UINT16_MAX) return {.kind = RootProbePlan::Kind::Invalid};
    return {.kind = RootProbePlan::Kind::Port, .port = static_cast<uint16_t>(port)};
  }

  KConfigurationKeyPtr resKey = enumKey;
  if (const auto logConf = KE_CM_OpenKey(enumKey, "LogConf")) resKey = *logConf;

  kstd::string ioPorts;
  if (ReadHiveString(resKey, "IoPorts", ioPorts)) return {};

  const kstd::string_view list(ioPorts.data(), ioPorts.size());
  size_t end = 0;
  while (end < list.size() && list[end] != ',') ++end;
  uint32_t start = 0, rangeEnd = 0;
  // Malformed IoPorts: PnP reports it when it builds the requirements.
  if (ParseHiveRange(list.substr(0, end), start, rangeEnd) || start > UINT16_MAX) return {};
  return {.kind = RootProbePlan::Kind::Port, .port = static_cast<uint16_t>(start)};
}

bool RunRootProbe(const KDevicePtr<KDevice> &pdo, const RootProbePlan &plan) {
  switch (plan.kind) {
    case RootProbePlan::Kind::None:
      return true;
    case RootProbePlan::Kind::Invalid:
      KE_Print("PnP: {} has an invalid ProbePort; not probed", pdo->instanceId);
      return false;
    case RootProbePlan::Kind::Port:
      break;
  }
  if (!resource::IsAssignedRange(pdo, ResourceType::Port, plan.port, 1)) {
    KE_Print("PnP: {} probe port 0x{x} is not in its granted IoPorts; not probed", pdo->instanceId, plan.port);
    return false;
  }
  return g_rootProbeRead(plan.port) != 0xFF;
}

}// namespace kernel::pnp::detail
