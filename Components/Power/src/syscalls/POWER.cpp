#include "stdkrn.hpp"
#include "syscalls.hpp"

#include <kernel/power.hpp>

// No privilege check: UnDOS has no security model yet (see the IDL comment).

kstd::error_code handle_ShutdownSystem_V1(__KRN_POWER_SHUTDOWNSYSTEM_V1 &&args) {
  return KE_POWER_Shutdown(static_cast<kernel::ShutdownAction>(static_cast<uint32_t>(args.action)));
}

kstd::error_code handle_SetSystemPowerState_V1(__KRN_POWER_SETSYSTEMPOWERSTATE_V1 &&args) {
  return KE_POWER_SetSystemState(static_cast<kernel::SystemPowerState>(static_cast<uint32_t>(args.state)));
}
