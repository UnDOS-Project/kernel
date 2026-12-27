#pragma once

#include <kernel/__core.hpp>
#include <kernel/cfunc.hpp>
#include <kernel/fwd/KConfigurationKey.hpp>
#include <kernel/fwd/KDevicePtr.hpp>
#include <kernel/fwd/KObjectPtr.hpp>
#include <kernel/io/cancel_result.hpp>
#include <kernel/io/request.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/ObjectType.hpp>


#include <expected.hpp>
#include <span.hpp>

namespace kernel {
struct KDeviceObject;
struct DmaOperation;
struct DmaDescription;
struct IoResourceRequirementsList;
struct KDiskMediaInfo;
struct KDriverObject;

// region Callback aliases
using DriverEntryFn = cfunc<void(KObjectPtr<KDriverObject>&, const KConfigurationKeyPtr&)>;

// PnP aliases
using GetChildCountFn             = cfunc<size_t(const KDevicePtr<KDevice>&)>;
using EnumerateDevicesFn          = cfunc<void(const KDevicePtr<KDevice>&)>;
using AddDeviceFn                 = cfunc<kstd::error_code(const KObjectPtr<KDriverObject>&, const KDevicePtr<KDevice>&)>;
using StartDeviceFn               = cfunc<kstd::error_code(const KDevicePtr<KDevice>&)>;
using StopDeviceFn                = cfunc<kstd::error_code(const KDevicePtr<KDevice>&)>;
using RemoveDeviceFn              = cfunc<kstd::error_code(const KDevicePtr<KDevice>&)>;
using GetChildFn                  = cfunc<KDevicePtr<KDevice>(const KDevicePtr<KDevice>&, size_t)>;
using GetHardwareIdFn             = cfunc<kstd::string_view(const KDevicePtr<KDevice>&)>;
using GetInstanceIdFn             = cfunc<kstd::string_view(const KDevicePtr<KDevice>&)>;
using GetDmaAdapterFn             = cfunc<kstd::expected<DmaOperation*, kstd::error_code>(const KDevicePtr<KDevice>&, const DmaDescription&)>;
using QueryResourceRequirementsFn = cfunc<kstd::expected<IoResourceRequirementsList*, kstd::error_code>(const KDevicePtr<KDevice>&)>;
using ApplyChildResourcesFn       = cfunc<kstd::error_code(const KDevicePtr<KDevice>&)>;
using ReleaseChildResourcesFn     = cfunc<kstd::error_code(const KDevicePtr<KDevice>&)>;

// Power aliases
using SuspendFn = cfunc<kstd::error_code(const KDevicePtr<KDevice>&)>;
using ResumeFn  = cfunc<kstd::error_code(const KDevicePtr<KDevice>&)>;

// Bus interface alias: a bus driver's service to the drivers of its child PDOs.
using BusControlFn = cfunc<kstd::error_code(const KDevicePtr<KDevice>&, uint32_t, kstd::span<const uint8_t>, kstd::span<uint8_t>, size_t&)>;

// Block I/O async aliases
using ReadAsyncFn         = cfunc<void(const KDevicePtr<KDevice>&, IORead&)>;
using WriteAsyncFn        = cfunc<void(const KDevicePtr<KDevice>&, IOWrite&)>;
using GetMediaInfoAsyncFn = cfunc<void(const KDevicePtr<KDevice>&, IOGetMediaInfo&)>;
using FlushAsyncFn        = cfunc<void(const KDevicePtr<KDevice>&, IOFlush&)>;
using DeviceControlAsyncFn = cfunc<void(const KDevicePtr<KDevice>&, IODeviceControl&)>;
// The request stays valid for the duration of the call, even if the driver
// completes it concurrently; it must not be used after the call returns.
using CancelIoFn          = cfunc<IoCancelResult(const KDevicePtr<KDevice>&, BaseAsyncIoRequest&)>;
using QuiesceIoFn         = cfunc<void(const KDevicePtr<KDevice>&, IOQuiesce&)>;
// endregion

struct KDriverObject : KObjectT<KDriverObject, 1, TYPE_DRIVER> {
  using KObjectT::KObjectT;

  VirtualAddress load_base{0};
  size_t total_size{0};
  cfunc<void(KObjectPtr<KDriverObject>&, const KConfigurationKeyPtr&)> entry_point;

  // NOTE: The generic KEvent EventHandler was removed for now; drivers are
  // driven through the explicit PnP method pointers below (raw method calls).
  // Events may return if a richer event/IRP-style model is needed later.

  // region PnP
  GetChildCountFn GetChildCount;
  EnumerateDevicesFn EnumerateDevices;
  // Called after PnP granted the PDO's resources. Must only create and attach
  // the device object: no hardware access (I/O ports, memory mapping, IRQ,
  // DMA) and no detection. Queries of cached bus data through the parent bus
  // interface (e.g. kernel::pci::GetDeviceInfo) are allowed.
  // Success once the driver has attached its device; any other status makes
  // PnP release the grant and abandon the device.
  AddDeviceFn AddDevice;
  // Called with the device object created and attached by this driver, after
  // ApplyChildResources. Detection belongs here: access only ranges granted to
  // the stack PDO (kernel::resource::IsAssignedRange). On an error, PnP reverts
  // the bus routing (ReleaseChildResources) and releases the grant.
  StartDeviceFn StartDevice;
  // Placeholder for future PnP stop dispatch.
  StopDeviceFn StopDevice;
  // Called during removal with this driver's device, including after failed startup.
  // The callback must not detach or destroy device objects in the retained stack.
  RemoveDeviceFn RemoveDevice;
  GetChildFn GetChild;
  GetHardwareIdFn GetHardwareId;
  // Optional, on the enumerating bus driver: returns the device's stable
  // path under LocalMachine/Enum (e.g. "ISAPNP/CTL0025/12345678_00" or
  // "PCI/VEN_1013#DEV_00B8/00_02_0") for Disabled, Service, LogConf, and
  // Device Parameters lookups.
  GetInstanceIdFn GetInstanceId;
  // NotFound/Unsupported lets KE_DMA_GetAdapter continue down the stack and to the parent bus.
  GetDmaAdapterFn GetDmaAdapter;
  // Queried by the PnP manager against a child PDO to learn the fixed resources
  // its enumerator assigned to it. A successful nullptr means "no resources"; failure is reported as an error.
  QueryResourceRequirementsFn QueryResourceRequirements;
  // Optional, on the enumerating driver: called with the child PDO after the
  // arbiter granted its resources (KE_RES_FindAssigned), after the function
  // driver's AddDevice and before its StartDevice, so the bus can route them
  // (PCMCIA windows, IRQ steering). An error releases the grant and leaves the
  // child stopped.
  ApplyChildResourcesFn ApplyChildResources;
  // Optional, on the enumerating driver: undoes ApplyChildResources (disable
  // the windows, deactivate the logical device) when the function driver's
  // StartDevice fails. PnP releases the grant only after this succeeds; an
  // enumerator that applies resources without this callback keeps the grant
  // reserved after a failed start, because the hardware may still decode it.
  ReleaseChildResourcesFn ReleaseChildResources;
  // endregion

  // region Power
  // Optional. Suspend moves the device to D3 after saving the state Resume
  // needs to bring it back to D0. A Started device whose driver lacks either
  // callback makes a system suspend fail before anything is suspended; an
  // error from Suspend makes the power manager resume what it already
  // suspended. See KE_POWER_SetSystemState.
  SuspendFn Suspend;
  ResumeFn Resume;
  // endregion

  // region Async Block I/O
  // Every dispatched request completes once through KE_IO_Complete(req.handle,
  // status, bytes, flags), inline or later. Dispatch has no error return:
  // validation and queue failures also use KE_IO_Complete. Caller callbacks
  // belong to the IO manager, not the driver. See Docs/WritingADriver.md.
  ReadAsyncFn ReadAsync;
  WriteAsyncFn WriteAsync;
  // Optional: geometry of the medium currently in the device (see KE_IO_GetMediaInfoAsync).
  GetMediaInfoAsyncFn GetMediaInfoAsync;
  // Optional: write the device's volatile cache to the medium (see KE_IO_FlushMediaAsync).
  FlushAsyncFn FlushAsync;
  DeviceControlAsyncFn DeviceControlAsync;
  // Optional: absent cancellation support leaves the flight to complete naturally.
  CancelIoFn CancelIo;
  // Optional: completes when driver-owned producers in req.scope are stopped.
  // IO manager draining follows separately; this request must not wait on itself.
  QuiesceIoFn QuiesceIo;
  // endregion
  
  // region Bus interface
  // Optional, on a bus driver: synchronous service for the driver of a child
  // PDO this bus owns (for example PCI configuration space access). This is
  // not device I/O: it does not pass through the IO manager or the PDO's
  // removal gate, so a child can still call it from its RemoveDevice. Callers
  // must be the PDO's own function driver. See kernel/pci.hpp.
  BusControlFn BusControl;
  // endregion
};

DEFINE_KOBJECT_TRAITS(TYPE_DRIVER, KDriverObject);

// Suspend/Resume for drivers whose devices hold no hardware state that is
// lost in D3 (buses, volume and filesystem layers). Lets them take part in a
// system suspend instead of refusing it.
inline kstd::error_code PowerStatelessCallback(const KDevicePtr<KDevice>&) { return {}; }

}// namespace kernel
