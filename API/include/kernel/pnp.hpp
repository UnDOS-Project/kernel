#pragma once

#include <kernel/event_broadcast.hpp>
#include <kernel/fwd/KConfigurationKey.hpp>
#include <kernel/io.hpp>
#include <kernel/kerror.hpp>
#include <expected.hpp>

namespace kernel {
using ReportRootDeviceResult = kstd::expected<KDevicePtr<KDevice>, kstd::error_code>;
using OpenDeviceParametersResult = kstd::expected<KConfigurationKeyPtr, kstd::error_code>;
}

// NOTE: The KEvent/KPnpEvent dispatch layer was removed for now in favour of
// raw method calls (e.g. the PnP manager calls driver->StartDevice directly).
// If a richer event/IRP-style model is needed later, events can be reintroduced.

namespace kernel::pnp {
// Broadcast on the started function device after its PnP state is updated.
// Subscribers register interest in event::make_source(fdo).
enum class DeviceEvent : uint32_t {
  Started = 1,
  Stopped = 2,
  Changed = 3,
  // Delivered synchronously by KE_PNP_ReportRemovedDevice, on the caller's
  // thread, to every member of the stack before it is marked Removed.
  Removing = 4,
  // Raised (queued) on the PnP ROOT device when PnP parks a device whose
  // driver service is not loaded yet; the loader drains the pending names.
  DriverRequested = 5,
  // Queued on a removable-media disk device by KE_PNP_ReportMediaChanged when
  // its driver sees that the medium was swapped or removed.
  MediaChanged = 6,
};
}// namespace kernel::pnp
namespace kernel::event {
template<>
struct is_code_enum<pnp::DeviceEvent> : kstd::true_type {};
}

// Asynchronous removal. On the caller's thread: broadcasts Removing to the
// stack, closes the acquire gate (every KE_IO_Acquire* on it fails) and marks
// it Removed, then returns. The PnP worker then waits for in-flight
// acquisitions/I/O to drain, runs RemoveDevice top to bottom, releases the
// resources and broadcasts Stopped. Safe to call while holding an acquisition
// of the device (the drain happens elsewhere). Callbacks must not detach or
// destroy device objects in the stack; the caller must keep the stack alive.
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_PNP_ReportRemovedDevice,
    const kernel::KDevicePtr<kernel::KDevice> &device);

// Same as KE_PNP_ReportRemovedDevice, but drains and tears down on the
// caller's thread and returns the first RemoveDevice error. The caller must
// not hold an acquisition of any device in the stack (it would wait forever).
// Never call it from a synchronous Removing subscriber for the stack being
// notified: the removal it would wait for is the one delivering the event.
// Use KE_PNP_ReportRemovedDevice there. Removal jobs queued for the stack
// meanwhile are completed inline, so it is safe on the PnP worker (e.g. from
// a bus RemoveDevice removing its children).
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_PNP_RemoveDeviceAndWait,
    const kernel::KDevicePtr<kernel::KDevice> &device);

// RemoveDevice error recorded for device's (completed) removal, success if it
// succeeded or hasn't completed. Failures are never evicted, so a parent can
// collect the outcome of a child removal it only queued earlier.
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_PNP_GetRemovalFailure, kernel::KDeviceId device);
// True while device's claimed removal has not completed yet.
UNDOS_KERNEL_PUBLIC_V1API(bool, KE_PNP_IsRemovalInProgress, kernel::KDeviceId device);

UNDOS_KERNEL_PUBLIC_V1API(
    const kernel::event::Category &,
    KE_PNP_EventCategory);

// Queues DeviceEvent::MediaChanged on @p device (asynchronous, ISR-safe).
// Subscribers (volmgr) drop and rescan the volumes on that disk.
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_PNP_ReportMediaChanged,
    const kernel::KDevicePtr<kernel::KDevice> &device);

/**
 * @ingroup PNP
 * @brief Method KE_PNP_ReportNewDevice
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_PNP_ReportNewDevice,
    const kernel::KDevicePtr<kernel::KDeviceBus> &parent, const kernel::KDevicePtr<kernel::KDevice> &pdo);

/**
 * @ingroup PNP
 * @brief Method KE_PNP_EnumerateBus
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_PNP_EnumerateBus,
    const kernel::KDevicePtr<kernel::KDeviceBus> &busDevice);

/**
 * @ingroup PNP
 * @brief Method KE_PNP_RegisterDeviceInterest
 *
 * Registers a driver's interest in a device type (class). When a function
 * driver later starts a device whose FDO has the given deviceType, the PnP
 * manager attaches the interested driver as an upper filter (AddDevice) and
 * starts it. This is the "detecting a device type triggers another driver"
 * (Windows-style filter loading) mechanism.
 * 
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_PNP_RegisterDeviceInterest,
    kernel::DeviceType type, const kernel::KObjectPtr<kernel::KDriverObject> &driver);

/**
 * @ingroup PNP
 * @brief Method KE_PNP_ReportRootDevice
 * 
 * Creates an unnamed root PDO carrying the given hardware id, records it as a
 * child of the kernel-owned \Device\Root enumerator, and reports it so a
 * matching driver can bind (used by the HAL to spawn legacy bus PDOs).
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::ReportRootDeviceResult,
    KE_PNP_ReportRootDevice,
    const kstd::string_view &hardwareId);

/**
 * @ingroup PNP
 * @brief Method KE_PNP_GetRootDevice
 *
 * Returns the kernel-owned root enumerator device (\Device\Root).
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDevicePtr<kernel::KDeviceBus>,
    KE_PNP_GetRootDevice);

/**
 * @ingroup PNP
 * @brief Method KE_PNP_WaitForQuiescence
 *
 * Blocks the calling thread until the PnP work queue is empty and the PnP
 * worker thread is not mid-processing an item. Used at boot, right after the
 * device tree enumeration is kicked off, to preserve the guarantee that the
 * root device tree is fully started before the root filesystem is looked up.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_PNP_WaitForQuiescence);

/**
 * @ingroup PNP
 * @brief Opens LocalMachine/Enum/<instanceId>/Device Parameters for a device.
 *
 * Accepts either a PDO or an FDO/filter in the stack. Returns NotFound when
 * the device has no instance path or no Device Parameters key in the hive.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::OpenDeviceParametersResult,
    KE_PNP_OpenDeviceParametersKey,
    const kernel::KDevicePtr<kernel::KDevice> &device);
