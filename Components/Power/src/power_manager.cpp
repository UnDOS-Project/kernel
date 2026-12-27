#include "power_notify.hpp"
#include "power_tree.hpp"
#include "stdkrn.hpp"

#include <kernel/hal_interface.hpp>
#include <kernel/pnp.hpp>
#include <kernel/power.hpp>

namespace {
const kernel::KPowerPlatform *s_platform = nullptr;
bool s_transitionActive = false;

bool BeginTransition() {
  return !__atomic_exchange_n(&s_transitionActive, true, __ATOMIC_ACQUIRE);
}

void EndTransition() {
  __atomic_store_n(&s_transitionActive, false, __ATOMIC_RELEASE);
}

const kernel::KPowerPlatform *Platform() {
  return __atomic_load_n(&s_platform, __ATOMIC_ACQUIRE);
}

kernel::KDevicePtr<kernel::KDevice> Root() {
  return kernel::KDevicePtr<kernel::KDevice>(KE_PNP_GetRootDevice());
}

[[noreturn]] void ResetMachine() {
  // Keyboard controller: wait for the input buffer to drain, then pulse the
  // CPU reset line.
  for (int i = 0; i < 100000 && (HAL_IO_In8(0x64) & 0x02); ++i) {}
  HAL_IO_Out8(0x64, 0xFE);
  for (int i = 0; i < 1000000; ++i) HAL_IO_In8(0x80);

  // Fallback: an empty IDT turns the next interrupt into a triple fault.
#if defined(__i386__)
  struct [[gnu::packed]] {
    uint16_t limit;
    uint32_t base;
  } emptyIdt{0, 0};
  __asm__ volatile("lidt %0\n\tint3" ::"m"(emptyIdt));
#endif
  for (;;) HAL_CPU_Halt();
}
}// namespace

UNDOS_KERNEL_API_DEF void KE_POWER_RegisterPlatform(const kernel::KPowerPlatform *platform) noexcept {
  __atomic_store_n(&s_platform, platform, __ATOMIC_RELEASE);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_POWER_SetSystemState(kernel::SystemPowerState state) noexcept {
  using namespace kernel::power;
  if (state == kernel::SystemPowerState::Working) return {};
  if (state != kernel::SystemPowerState::Suspend) return kernel::KernelError::InvalidArgument;

  const auto platform = Platform();
  if (!platform || !platform->EnterSuspend) return kernel::KernelError::Unsupported;
  if (!BeginTransition()) return kernel::KernelError::Retry;

  // A listener (e.g. the VFS failing to sync) refuses before any device is
  // touched; listeners that agreed have already been sent Resumed.
  if (const auto refused = NotifyQuerySuspend(); refused) {
    KE_Print("POWER: suspend refused by a listener: {}", refused.message());
    EndTransition();
    return refused;
  }
  Notify(kernel::PowerEvent::Suspending, kernel::ShutdownAction::PowerOff);

  DeviceList suspended;
  auto status = SuspendTree(Root(), TreeMode::Suspend, suspended);
  if (status) {
    KE_Print("POWER: suspend refused: {}", status.message());
    Notify(kernel::PowerEvent::Resumed, kernel::ShutdownAction::PowerOff);
  } else {
    status = platform->EnterSuspend();
    if (status) KE_Print("POWER: firmware suspend failed: {}", status.message());
    if (const auto failures = ResumeDevices(suspended); failures)
      KE_Print("POWER: {} device(s) failed to resume", failures);
    Notify(kernel::PowerEvent::Resumed, kernel::ShutdownAction::PowerOff);
  }
  EndTransition();
  return status;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_POWER_Shutdown(kernel::ShutdownAction action) noexcept {
  using namespace kernel::power;
  const auto platform = Platform();
  if (action == kernel::ShutdownAction::PowerOff) {
    if (!platform || !platform->PowerOff) return kernel::KernelError::Unsupported;
  } else if (action != kernel::ShutdownAction::Reboot) {
    return kernel::KernelError::InvalidArgument;
  }
  if (!BeginTransition()) return kernel::KernelError::Retry;

  Notify(kernel::PowerEvent::QueryShutdown, action);
  Notify(kernel::PowerEvent::ShuttingDown, action);

  DeviceList suspended;
  if (const auto status = SuspendTree(Root(), TreeMode::Shutdown, suspended); status)
    KE_Print("POWER: a device failed to suspend before shutdown: {}", status.message());

  if (action == kernel::ShutdownAction::Reboot) ResetMachine();

  const auto status = platform->PowerOff();
  KE_Print("POWER: power-off failed: {}", status.message());
  ResumeDevices(suspended);
  Notify(kernel::PowerEvent::Resumed, action);
  EndTransition();
  return status ? status : kernel::KernelError::Unsupported;
}
