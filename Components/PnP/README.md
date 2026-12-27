# PnP

This component provides the kernel device-and-driver PnP manager, the
configuration-hive service, and global resource assignment. Its implementation
is compiled into the kernel as the `kernel_pnp` object library.

## Initialization and device processing

Boot calls `kernel::pnp::init()`, `kernel::resource::init()`, and
`kernel::configuration_manager::init()` in `kernel/Source/src/main.cpp`.
PnP creates the kernel-owned `ROOT` bus and its worker thread;
the resource manager initializes its grant registry; the configuration manager
registers the `LocalMachine` hive at `/System/Config/MACHI`.
After boot drivers load, `kernel::pnp::EnumerateRootFromHive(RootStartPhase)`
reads `LocalMachine/CurrentControlSet/Enum/Root`: each enabled subkey matching the active phase
(`Boot`, `BootFallback`, `Automatic`, or `LastResort`) with a non-empty `HardwareId` value
becomes a ROOT PDO. The I/O port presence probe (`ProbePort`, or the first
`IoPorts` start) runs later on the worker, only after PnP reserves the entry's
`LogConf` resources and only on a granted port (see `Docs/PnP.md`, Legacy
probe contract). Boot waits for the `Boot` pass to quiesce, then reports the
`BootFallback` entries (legacy ATA channels) and waits again before looking up
the root filesystem, so bus-enumerated devices arbitrate before those
fallbacks.

`KE_PNP_ReportNewDevice()` attaches a child to its parent bus immediately, then
queues the remaining work for the single PnP worker. For each PDO, the worker
first checks an optional per-instance key under `LocalMachine/CurrentControlSet/Enum/<instanceId>`
for `Disabled` (marks the PDO `Stopped` and skips binding), `Service` (overrides
matching), and fixed resource overrides (`LogConf` with `IoPorts`, `Memory`,
`Irq`, `Dma`). Drivers can open the instance's `Device Parameters` subkey via
`KE_PNP_OpenDeviceParametersKey()`. Otherwise, the worker uses the PDO's
hardware-ID list to find a registered driver by name, then consults
`LocalMachine/CriticalDeviceDatabase` for a service mapping. If that service
is not loaded, PnP parks the device and requests a load; registering a driver
rechecks parked devices. Once matched, PnP uses the per-instance resource
overrides (when present) or queries the enumerator's resource requirements,
reserves resources, calls the function driver's `AddDevice` (attach only),
applies the granted child resources through the enumerator when provided, and
calls `StartDevice`. A conflict stops the device before `AddDevice`. If a
later step fails, PnP reverts the bus routing (`ReleaseChildResources`) and
releases the grant. A started bus is enumerated recursively. PnP also
broadcasts start notifications and runs registered device-type interests as
upper filters. A resource conflict or failure by the enumerator to apply the
granted resources prevents the function driver from starting.

The loader handles the non-header runtime handoff for demand loading:
`kernel/Components/Loader/src/driver_loader.cpp` subscribes to PnP's
`DriverRequested` event, drains the service queue, loads the driver, and
registers it; PnP then retries the parked devices. Bus enumeration and device
lifecycle operations are invoked through driver callbacks and the IO APIs,
not through a separate PnP dispatch/IRP layer.

## Interfaces and build dependencies

`kernel/Components/PnP/CMakeLists.txt` lists the seven implementation files
below. `undos_kernel_component(kernel_pnp PnP)` creates `PnP_Interface`, which
publishes this component's `include/` directory plus the shared
`libkcpp`, `KernelHeaders`, `KernelUserlandShared`, and
`KernelSyscallDispatch` interfaces. The only explicit component-to-component
link on `kernel_pnp` is `Executive_Interface`. The kernel links the object
library directly (`kernel/Source/CMakeLists.txt`); the Loader separately links
`PnP_Interface` (`kernel/Components/Loader/CMakeLists.txt`) for its PnP
interface.

At the API boundary, PnP uses device and topology operations from
`kernel/API/include/kernel/io.hpp`, PnP event and reporting declarations from
`kernel/API/include/kernel/pnp.hpp`, configuration-hive operations from
`kernel/API/include/kernel/configuration_manager.hpp`, and resource descriptors
and assignment APIs from `kernel/API/include/kernel/resource.hpp`. Its own
public entry points are in `include/kernel/pnp/`. The configuration API marks
`KE_CM_OpenRoot` as a HAL-public API; PnP also calls `HAL_PLATFORM_Panic` if
creation of its root bus or worker fails. These API/HAL relationships are
distinct from the explicit CMake dependency above.

## File organization

- `include/kernel/pnp/pnp_manager.hpp` exposes PnP initialization, ROOT-hive
  enumeration, demand-load queue/event access, and driver registration.
- `include/kernel/pnp/configuration_manager.hpp` exposes configuration-manager
  initialization and the boot-hive volume-switch operations.
- `include/kernel/pnp/resource_manager.hpp` declares resource-manager
  initialization. The broader resource API is in the Kernel API header above.
- `src/pnp_manager.cpp` owns the ROOT bus, work queues and worker, device
  reporting, and PnP event category.
- `src/pnp_binding.cpp` performs driver matching, CriticalDeviceDatabase
  lookup, demand-load requests, binding/start, resource handoff, and
  device-interest triggers. `src/pnp_internal.hpp` holds its private work-item
  and queue declarations.
- `src/pnp_enumeration.cpp` handles ROOT-hive and driver-provided bus
  enumeration; `src/pnp_device_state.cpp` reports media changes and removal.
- `src/resource_manager.cpp` builds requirements and tracks global resource
  grants. Per-bus arbiters are not consulted yet.
- `src/configuration_manager.cpp` implements the hive/key API and
  `src/configuration_manager_io.cpp` performs raw hive-file I/O. Their private
  format and I/O declarations are in `src/configuration_manager_io.hpp`.
  The manager loads the hive index from an existing backing file; the raw I/O
  module also provides empty-hive formatting for tooling.
