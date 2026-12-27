# Executive

The Executive provides kernel object management, scheduling and waits, process
and thread lifecycle, virtual memory, timers/timekeeping, deferred interrupt
dispatch, event broadcasting, and per-CPU startup. Its build unit is
`kernel_executive` (`CMakeLists.txt`).

## Startup

`kernel/Source/src/main.cpp` drives initialization. After HAL platform setup,
it initializes virtual-memory allocator caches (`kernel::vmm::init`), creates
the object-manager root and directories (`kernel::objectmanager::init`), and
calls `kernel::vmm::late_init`. After registering boot regions/modules and
finalizing HAL paging, it initializes the bootstrap CPU scheduler and the
interrupt/DPC worker (`kernel::sched::init_bsp`, then
`kernel::dispatch::init`). The system timer is initialized and interrupts
enabled before the event-pump thread starts (`kernel::event::init`). Secondary
CPUs are started later, after PnP has settled; each started CPU establishes
its scheduler context before publishing itself online
(`src/smp.cpp`, `src/scheduler/Scheduler.cpp`).

## Responsibilities

- `src/object_manager.cpp` builds the root object namespace and provides
  directory lookup, insertion, lifetime, and process-directory synchronization.
- `src/scheduler/` implements per-CPU run queues, thread contexts, preemption,
  accounting, and stack cleanup. `src/wait.cpp` and `src/wait_interface.cpp`
  implement dispatcher-header/object waits and wakeups.
- `src/process.cpp`, `src/process_object.cpp`, `src/user_process.cpp`, and
  `src/syscalls/CreateProcess.cpp` manage process/thread creation, user startup,
  exit/teardown, and process-related syscalls. `src/process_notify.*` handles
  lifecycle notifications. Image-format loading is an injected callback:
  `kernel::ps::SetImageLoader`/`LoadImage` (`include/kernel/ps/process_image.hpp`);
  boot wires it to the loader in `kernel/Source/src/main.cpp`.
- `src/vmm.cpp` manages address-space lifecycle and core mapping helpers.
  `src/vmm_region.cpp`, `src/vmm_borrowed.cpp`, `src/vmm_user_copy.cpp`, and
  `src/vmm_fault.cpp` provide virtual regions, borrowed mappings, user copies,
  and fault handling; `src/vmm_heap.cpp` owns the `KE_Malloc`/`KE_Free` caches.
  `src/memory/` contains the allocator, cache, slab, storage, and layout
  machinery.
- `src/ipc/` implements user events, shared sections, server ports and
  per-client connections, and handle transfer. Port queues use scheduler
  waits and run down when the last process handle closes.
- `src/time.cpp` maintains system time and drives wait deadlines, timer expiry,
  and scheduler ticks. `src/timer.cpp` implements signal and callback timers.
  `src/dispatch.*` queues interrupt records/DPCs for a worker thread;
  `src/event_broadcaster.cpp` queues broadcasts for asynchronous subscriber
  delivery (or supports synchronous delivery).
- `src/percpu.*`, `src/smp.*`, `src/task_stats.*`, and the scheduler sampling
  API provide CPU state/startup and task statistics/profiling views.

The public component headers are under `include/kernel/`: `executive/init.hpp`
declares core bring-up calls, `mm/vmm.hpp` exposes VMM operations,
`ob/event_broadcaster.hpp` exposes event broadcasting,
`ps/process_image.hpp` defines the image-loader hook, and
`sched/sampling.hpp` exposes scheduler sampling. `ps/process_stdio.hpp` is
currently a minimal header.

## Build and dependencies

`CMakeLists.txt` builds an OBJECT library from the implementation files and
applies `undos_kernel_component(kernel_executive Executive)`. That helper in
`kernel/Source/CMakeLists.txt` creates `Executive_Interface`, publishing this
component's `include/` directory, and its common interface dependencies:
`libkcpp`, `KernelHeaders`, `KernelUserlandShared`, and
`KernelSyscallDispatch`. `KernelHeaders` itself also carries
`KernelUserlandShared`. The shared compile setup adds private warnings/options
and the `undos_font_resource` object library; these are not public
component-interface dependencies. The Executive CMake file declares no
additional component-interface link.

At source/API level the implementation uses kernel object, scheduler,
dispatcher, memory, process, time, and syscall interfaces from
`kernel/API/include/` (notably `Kernel.hpp`, `kernel/scheduler.hpp`,
`kernel/object_manager.hpp`, and `kernel/hal_interface.hpp`). It directly calls
HAL CPU, atomic, PMM, VMM, SMP, timer, and platform services. These HAL calls
are declared through the HAL interface, not expressed as a CMake dependency
of `kernel_executive`: the HAL is a separate artifact (`hal_x86_old`), and
`kernel/Source/CMakeLists.txt` permits unresolved HAL symbols in the kernel
image.

`KE_USER_CreateProcessWithHandles` is declared in
`kernel/API/include/kernel/user_process.hpp` and implemented inside this
component (`src/user_process.cpp`), despite its API name. The final `kernel`
target combines `kernel_executive` with `kernel_user` and the other kernel
components (`kernel/Source/CMakeLists.txt`); Executive has no extra
component-interface link in its own CMake file. The loader interaction is
through the registered image-loader callback, not a direct
Executive-to-loader CMake link.
