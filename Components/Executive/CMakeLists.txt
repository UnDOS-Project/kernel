# Executive: object manager, events, interrupt dispatch, scheduler, processes
# and memory. Split as one unit for now; see Docs/Architecture.md#component-dependency-history.
add_library(kernel_executive OBJECT
        src/object_manager.cpp
        src/event_broadcaster.cpp
        src/dispatch.cpp
        src/wait.cpp
        src/wait_interface.cpp
        src/time.cpp
        src/timer.cpp
        src/percpu.cpp
        src/smp.cpp
        src/scheduler/CpuContext.cpp
        src/scheduler/Scheduler.cpp
        src/scheduler/SchedulerSwitch.cpp
        src/process.cpp
        src/process_object.cpp
        src/process_notify.cpp
        src/user_process.cpp
        src/task_stats.cpp
        src/ipc/event.cpp
        src/ipc/syscalls_event.cpp
        src/ipc/section.cpp
        src/ipc/syscalls_section.cpp
        src/ipc/port.cpp
        src/ipc/syscalls_port.cpp
        src/ipc/handle_transfer.cpp
        src/ipc/syscalls_handle.cpp
        src/syscalls/CreateProcess.cpp
        src/vmm.cpp
        src/vmm_heap.cpp
        src/vmm_region.cpp
        src/vmm_borrowed.cpp
        src/vmm_user_copy.cpp
        src/vmm_fault.cpp
        src/memory/Layout.cpp
        src/memory/Storage.cpp
        src/memory/Slab.cpp
        src/memory/Allocator.cpp
        src/memory/Cache.cpp
)
undos_kernel_component(kernel_executive Executive)
