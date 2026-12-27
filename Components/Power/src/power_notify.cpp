#include "power_notify.hpp"
#include "stdkrn.hpp"

#include <kernel/mutex.hpp>
#include <kernel/scheduler.hpp>

namespace {
void YieldCpu() {
  KE_SCHED_Yield();
}

kernel::power::NotificationList<kernel::Mutex, YieldCpu> s_notifications;
}// namespace

namespace kernel::power {
kstd::error_code NotifyQuerySuspend() {
  return s_notifications.QuerySuspend();
}

void Notify(kernel::PowerEvent event, kernel::ShutdownAction action) {
  s_notifications.Broadcast(event, action, [event](const kstd::error_code &status) {
    KE_Print("POWER: listener failed event {}: {}", static_cast<uint32_t>(event), status.message());
  });
}
}// namespace kernel::power

UNDOS_KERNEL_API_DEF kernel::KPowerNotificationResult KE_POWER_RegisterNotification(kernel::KPowerNotifyRoutine routine, void *context) noexcept {
  return s_notifications.Register(routine, context);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_POWER_UnregisterNotification(kernel::KPowerNotification *handle) noexcept {
  return s_notifications.Unregister(handle);
}
