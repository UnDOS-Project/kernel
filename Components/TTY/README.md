# Kernel TTY component

The TTY component implements virtual terminals, exposes source/sink KObject endpoints, adapts them to `KIOObject` streams, attaches virtual terminals to kernel I/O devices, and provides TTY/debug-print syscall handlers. Its public API is in `kernel/API/include/kernel/tty/`; component-local declarations are in `include/kernel/tty/`.

## Responsibilities and behavior

- `kernel::tty::KVtty` owns two 4096-byte ring buffers: `sinkInRing` carries input to the sink and `sourceOutRing` carries output to the source. Its termios-style configuration includes input, output, control and local flags, input/output speed, control characters and window dimensions (`kernel/API/include/kernel/tty/tty.hpp`). The default is 115200 8N1 with canonical input, echo, CR-to-NL input mapping and NL-to-CRLF output mapping. Raw mode forwards bytes directly; canonical mode uses configurable erase, kill, EOF and EOL characters. `flush()` clears both buffers and line-edit/EOF state.
- TTY endpoint objects (`KVttySourceObject` and `KVttySinkObject`) bind a named source or sink to a `VttyPtr`; closing or destroying an endpoint closes that side (`kernel/API/include/kernel/kobject/KVttyObject.hpp`). `KE_TTY_CreatePair()` creates both endpoint objects and the shared `KVtty` (`src/tty/tty_device.cpp`).
- `tty_stream.cpp` installs `TtySinkOps` and `TtySourceOps` for `KIOObject`, adapts source/sink KObjects into streams, and registers the adapter with the IO component. Sink reads may block via the TTY's dispatcher header. Stream offsets are advanced for successful transfers. Closing a sink or source closes the owning TTY endpoint as appropriate.
- `tty_device.cpp` maintains at most 16 attached VTTY/device pairs. Attach/detach operations drain pending output, report or retain pending I/O errors, and mark attachment rundown/detachment state. `KE_TTY_PumpDevice()` drains source output to the attached device and polls attached-device input back into the VTTY; `KE_TTY_PumpAllAttachedDevices()` runs the same operation across active pairs.
- `src/syscalls/TTY.cpp` handles TTY creation, blocking sink-reader creation, device attachment, and termios-style configuration get/set. Set-config supports now/drain/flush actions and applies baud, data bits, parity and stop bits to an attached serial device. `src/syscalls/DEBUG_Print.cpp` forwards the DEBUG_PRINT request to `KE_PrintBuffer`.

## Initialization and runtime loop

TTY stream adaptation is registered by the `TtyAdapterRegistrar` global constructor in `src/tty/tty_stream.cpp`; this is intended to touch only IO's constant-initialized adapter table.

The pump worker is started explicitly from kernel startup after init process loading via `kernel::tty::detail::StartPumpThread()` (`kernel/Source/src/main.cpp`). The declaration is in `include/kernel/tty/tty_pump.hpp`. The worker calls `KE_TTY_PumpAllAttachedDevices()` and waits on `s_pumpWake` with a 10 ms timeout; pump wakeups are also signalled by attachment and stream write paths.

## Build and dependencies

`CMakeLists.txt` creates the `kernel_tty` OBJECT library from the five files listed there, calls `undos_kernel_component(kernel_tty TTY)`, and links `IO_Interface` privately. `undos_kernel_component` also creates the `TTY_Interface` INTERFACE target, publishes `include/`, and adds the component interface dependencies `libkcpp`, `KernelHeaders`, `KernelUserlandShared`, and `KernelSyscallDispatch`; shared kernel compile settings also add `undos_font_resource` privately. These CMake relationships should be distinguished from runtime/API use: linking `IO_Interface` supplies IO declarations and is not evidence that TTY owns the IO implementation.

Runtime and API dependencies visible in the implementation include:

- IO: `KE_IO_CreateTty*Stream`, `KE_IO_ReadDevice`, `KE_IO_WriteDevice`, and object-adapter registration in `kernel/Components/IO/include/kernel/io/adapters.hpp`.
- Scheduler/object/process APIs: thread creation and waiting, process handle tables/object lookup, and `KIOObject`/`KVttyObject` objects.
- HAL: interrupt-save/restore around waiting-state reset and `HAL_PLATFORM_Panic` for pump wait failure.
- Console/logging: `KE_Print`/`KE_PrintBuffer` for diagnostics and DEBUG_PRINT handling.
- Kernel mutex, dispatcher-header, device, object-manager, error, and pointer APIs used directly by the implementation.

## File organization

- `CMakeLists.txt` — defines the `kernel_tty` OBJECT target and direct CMake links.
- `include/kernel/tty/tty_pump.hpp` — pump-thread startup declaration.
- `src/tty/tty.cpp` — `KVtty` line discipline, rings, blocking input wait, closure, attachment, configuration, and flush behavior.
- `src/tty/tty_device.cpp` — pair creation, device attachment/detachment, device/TTY pumping, pending-output handling, and pump-thread startup.
- `src/tty/tty_stream.cpp` — TTY `KIOOps`, stream factories, KObject adaptation, and adapter registration.
- `src/syscalls/TTY.cpp` — TTY syscall handlers.
- `src/syscalls/DEBUG_Print.cpp` — DEBUG_PRINT syscall handler.
