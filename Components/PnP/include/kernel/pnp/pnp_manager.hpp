
#pragma once
#include <kernel/kerror.hpp>
#include <kernel/kobject/KDriverObject.hpp>
#include <kernel/event_broadcast.hpp>
#include <string.hpp>

namespace kernel::pnp {
enum class RootStartPhase : uint8_t {
  Boot,
  // Boot-time legacy fallbacks (Root ATA channels). Enumerated only after the
  // Boot pass is quiescent, so bus-enumerated devices (a PCI IDE function)
  // arbitrate first and the fallback binds only to ranges nothing owns.
  BootFallback,
  Automatic,
  LastResort,
};

void init();
// Reports ROOT children from LocalMachine/Enum/Root matching `phase`.
void EnumerateRootFromHive(RootStartPhase phase = RootStartPhase::Boot);

// Event source for DeviceEvent::DriverRequested (the ROOT device). Valid
// after init().
kernel::event::Source DemandLoadEventSource();

// Pops the next driver service name PnP wants loaded. Returns false when
// none is pending. Names stay queued until taken, so a dropped event loses
// nothing: the next drain picks them up.
bool TakeDemandRequest(kstd::string &service);
}

kstd::error_code KE_PNP_RegisterDriver(const kernel::KObjectPtr<kernel::KDriverObject> &driver) noexcept;
