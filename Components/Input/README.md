# Input

`Input` is the kernel-side, hardware-neutral input manager. It accepts normalized
keyboard, pointer, and gamepad reports from device drivers, makes keyboard and
pointer events available to kernel consumers, and publishes the `\Device\Input`
read stream. Hardware decoding and report framing remain in drivers; this
component does not interpret device protocols or own screen-coordinate mapping.

## Initialization and behavior

`kernel::input::init()` in `src/input/input_manager.cpp` clears its event ring,
device/unit assignments, gamepad snapshots, modifier state, and dispatcher
header, then registers the read-only `\Device\Input` object. The kernel calls it
from `kernel/Source/src/main.cpp` after resource initialization and before boot
drivers are loaded. Failure to publish the stream panics.

Drivers submit `KInputReport`s using `KE_INPUT_PushEvent` (declared in
`kernel/API/include/kernel/input.hpp`). This is a passive-level API, not an ISR
entry point: a driver must defer reporting from its interrupt handler. Under an
IRQ-safe spinlock, the manager assigns each keyboard/pointer device a unit ID
(up to 16 devices). Key and pointer reports are timestamped and added to a
128-record FIFO; pointer button transitions are derived from prior button
state, while coordinates are passed through. When full, pure motion can
coalesce only with the newest queued record when that record is also pure
motion; otherwise the oldest event is displaced. Gamepad reports instead
replace that device's latest snapshot (up to eight pads), with a
manager-incremented sequence number; they do not enter the event FIFO.

Consumers can dequeue or wait for keyboard/pointer events, read the modifier
state, and query a gamepad snapshot through the APIs in `kernel/input.hpp`.
Reads from `\Device\Input` return whole `AnyInputEvent` records and wait until
one is available. `kernel/Components/User/src/user/rawinput.cpp` is a kernel
consumer; the stream is also available to readers through the device-object
interface.

## Build and dependencies

`CMakeLists.txt` builds `kernel_input` as an object library from
`src/input/input_manager.cpp` and applies `undos_kernel_component(kernel_input
Input)` (`kernel/Source/CMakeLists.txt`). The helper publishes `Input_Interface`,
which adds this component's `include/` directory and propagates the common
`libkcpp`, `KernelHeaders`, `KernelUserlandShared`, and `KernelSyscallDispatch`
targets. The helper also applies the kernel's standard compile settings and
private warning/options/font-resource targets. The component CMake file
declares no additional component-interface links. `kernel_input` is included
in the kernel executable's object-library link list in
`kernel/Source/CMakeLists.txt`.

The implementation calls kernel APIs declared under `kernel/API/include`:
input report/event APIs in `kernel/input.hpp`; device identity via
`kernel/device.hpp`; object-directory and insertion operations via
`kernel/object_manager.hpp`; dispatcher signaling/waiting via
`kernel/scheduler.hpp`; and timestamps via `kernel/time.hpp`. It uses
`kernel/kobject/KIOObject.hpp` for the stream object and
`kernel/spinlock.hpp` for synchronization. These are API-level dependencies,
not extra component CMake links: the object-manager, dispatcher, and time
services are implemented by Executive, and I/O-object support by IO. On
registration failure it calls `HAL_PLATFORM_Panic`, declared in
`kernel/hal_interface.hpp` and supplied by the selected HAL. Those runtime
symbols resolve as part of the kernel/HAL link; they are not extra targets in
this component's CMake file.

## Files

- `CMakeLists.txt` — object-library source and component setup.
- `include/kernel/input/input_manager.hpp` — component initialization
  declaration, exposed through `Input_Interface`.
- `src/input/input_manager.cpp` — initialization, stream registration,
  report routing, event APIs, and gamepad/modifier state.
- `src/input/event_ring.hpp` — private, header-only bounded event FIFO.
