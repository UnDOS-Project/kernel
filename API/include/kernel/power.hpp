#pragma once

#include <kernel/__core.hpp>
#include <kernel/kerror.hpp>

#include <expected.hpp>

namespace kernel {
// Values match the IDL enums SystemPowerState / ShutdownAction.
enum class SystemPowerState : uint32_t {
  Working = 0,
  Suspend = 1,
};

enum class ShutdownAction : uint32_t {
  PowerOff = 0,
  Reboot = 1,
};

// Firmware back end (the `apm` driver). Both calls run after every device is
// suspended, with interrupts enabled.
struct KPowerPlatform {
  // Returns once the machine has resumed. An error means it never slept.
  kstd::error_code (*EnterSuspend)() = nullptr;
  // Does not return on success.
  kstd::error_code (*PowerOff)() = nullptr;
};

// Delivered synchronously to every registered listener, in no promised
// order, before any device is touched (Resumed: after devices resumed).
enum class PowerEvent : uint32_t {
  QuerySuspend = 0,// an error refuses the suspend
  Suspending = 1,
  Resumed = 2,// also sent when a suspend/power-off is cancelled
  QueryShutdown = 3,
  ShuttingDown = 4,
};

// `action` is meaningful for QueryShutdown/ShuttingDown only. The return value
// counts for QuerySuspend; for other events it is only logged. A listener
// must not start a power transition (it would get Retry).
using KPowerNotifyRoutine = kstd::error_code (*)(PowerEvent event, ShutdownAction action, void *context);

struct KPowerNotification;// opaque registration handle
using KPowerNotificationResult = kstd::expected<KPowerNotification *, kstd::error_code>;
}// namespace kernel

/**
 * @ingroup POWER
 * @brief Method KE_POWER_RegisterNotification
 *
 * Registers a synchronous power-event listener. InvalidArgument for a null
 * routine, OutOfMemory when the listener table is full.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KPowerNotificationResult,
    KE_POWER_RegisterNotification,
    kernel::KPowerNotifyRoutine routine,
    void *context);

/**
 * @ingroup POWER
 * @brief Method KE_POWER_UnregisterNotification
 *
 * Removes a listener and waits until no call to it is running. Retry when
 * called from inside that listener; InvalidArgument for an unknown handle.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_POWER_UnregisterNotification,
    kernel::KPowerNotification *handle);

/**
 * @ingroup POWER
 * @brief Method KE_POWER_RegisterPlatform
 *
 * Installs the firmware back end used for suspend and power-off. Passing
 * nullptr removes it. The pointer must stay valid until it is replaced.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_POWER_RegisterPlatform,
    const kernel::KPowerPlatform *platform);

/**
 * @ingroup POWER
 * @brief Method KE_POWER_SetSystemState
 *
 * Suspend: suspends every device children-first, calls the platform's
 * EnterSuspend, then resumes parent-first. Fails with Unsupported, touching
 * nothing, when there is no platform or a Started device's driver lacks
 * Suspend/Resume; a driver's Suspend error rolls back and is returned.
 * Working is a no-op. Retry when another transition is in progress.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_POWER_SetSystemState,
    kernel::SystemPowerState state);

/**
 * @ingroup POWER
 * @brief Method KE_POWER_Shutdown
 *
 * Suspends every device that supports it, then powers off through the
 * platform (Unsupported, touching nothing, without one) or resets the
 * machine (keyboard controller pulse, then triple fault). Returns only on
 * failure, after resuming the devices.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_POWER_Shutdown,
    kernel::ShutdownAction action);
