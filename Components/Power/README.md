# Power

`Power` implements kernel system suspend and shutdown/reboot coordination:
platform firmware callbacks, synchronous power-event listeners, and ordered
device suspend/resume. Its public API is declared in
`kernel/API/include/kernel/power.hpp`.

## Initialization and behavior

The component has no separate `init()` function or constructor. It keeps a
static transition guard and a static `KPowerPlatform` pointer in
`src/power_manager.cpp`, plus a 16-slot synchronous notification table in
`src/power_notify.cpp`/`src/power_notify.hpp`.

`KE_POWER_RegisterPlatform()` installs the external suspend/power-off backend;
the APM driver supplies `KPowerPlatform` and registers it in
`drivers/apm/apm.cpp`. A separate notification listener may be
registered with `KE_POWER_RegisterNotification()`. For example, the VFS
registers to reject suspend or flush on shutdown in
`kernel/Components/IO/src/vfs_mount.cpp`.

`KE_POWER_SetSystemState(Suspend)`:

- rejects concurrent transitions with `Retry`, supports only `Suspend`
  (or no-op `Working`), and requires a platform with `EnterSuspend`;
- queries listeners with `QuerySuspend`; if a listener refuses, listeners
  that already agreed receive `Resumed`, and no device or platform action
  occurs;
- broadcasts `Suspending`, suspends eligible devices children-first, calls
  `EnterSuspend`, resumes successfully suspended devices parent-first,
  and broadcasts `Resumed` after success or cancellation.

System suspend requires every started, D0 device to have both `Suspend` and
`Resume` callbacks; this is prechecked before any suspend callback runs.
`SuspendTree()` obtains topology order through
`KE_IO_GetDeviceTreeOrder()`, changes participating devices to D3, and rolls
back already-suspended devices if a callback fails. Resume failures are
logged and remain D3 while the remaining devices are resumed.

`KE_POWER_Shutdown(PowerOff)` notifies listeners with
`QueryShutdown`/`ShuttingDown`, suspends callback-capable devices in shutdown
mode (missing callbacks are skipped), calls the platform's `PowerOff`, and
attempts to resume them and broadcast `Resumed` only on failure. Reboot is
handled locally by a keyboard-controller reset pulse and, on i386, an empty-IDT
triple-fault fallback; it never calls `PowerOff` on success. Without a
power-off platform, power-off is rejected before device traversal.

`src/syscalls/POWER.cpp` only adapts the generated POWER syscall arguments to
`KE_POWER_Shutdown()` and `KE_POWER_SetSystemState()`; it has no privilege
check.

## Build and dependencies

`CMakeLists.txt` builds `kernel_power` as an object library and applies
`undos_kernel_component(kernel_power Power)` from
`kernel/Source/CMakeLists.txt`. The helper publishes `Power_Interface`,
propagates `libkcpp`, `KernelHeaders`, `KernelUserlandShared`, and
`KernelSyscallDispatch`, and private-compiles sources from `src/`.
`kernel/Source/CMakeLists.txt` includes `kernel_power` in the kernel executable
object-library link list.

There is no `kernel/Components/Power/include/` directory. Thus the helper's
`Power_Interface` include directory does not currently exist; public power
declarations are in `kernel/API/include/kernel/power.hpp`, while private
headers remain beside or under `src/`.

The component CMake file has one explicit component-interface dependency:
`target_link_libraries(kernel_power PRIVATE PnP_Interface)`. That supplies the
PnP interface target and its transitive/common dependencies; it is not a
full description of every implementation dependency.

The implementation also directly uses non-component API/HAL interfaces:

- PnP root lookup: `KE_PNP_GetRootDevice()` from `kernel/API/include/kernel/pnp.hpp`;
- I/O topology order and device/driver state: `KE_IO_GetDeviceTreeOrder()` and
  declarations in `kernel/io.hpp`, `kernel/device.hpp`, and
  `kernel/kobject/KDriverObject.hpp`;
- scheduler yielding for notification unregister waits:
  `KE_SCHED_Yield()` from `kernel/scheduler.hpp`;
- HAL port I/O and CPU halt/reset fallback through `HAL_IO_*` and
  `HAL_CPU_Halt` in `kernel/hal_interface.hpp`.

These are API/HAL/runtime dependencies, not extra CMake interface targets in
this component. Their implementation symbols come from the kernel, PnP/IO,
Executive/scheduler, and selected HAL portions linked into the kernel
executable. The VFS listener and APM platform backend are separate components/
drivers that call this component's public API.

## Files

- `CMakeLists.txt` — object-library sources and component setup.
- `src/power_manager.cpp` — platform registration, transition guard, suspend,
  shutdown/reboot orchestration, and public power entry points.
- `src/power_tree.hpp`, `src/power_tree.cpp` — ordered device suspension and
  reverse-order resume/rollback logic.
- `src/power_notify.hpp`, `src/power_notify.cpp` — templated in-flight,
  synchronous listener table and the kernel notification wrapper/API.
- `src/syscalls/POWER.cpp` — V1 POWER syscall handlers.

Hosted power tests in `Tests/Hosted/tests/power_tree_test.cpp` and
`Tests/Hosted/tests/power_notify_test.cpp` exercise the private tree and
notification implementations; they are not installed below this component.
