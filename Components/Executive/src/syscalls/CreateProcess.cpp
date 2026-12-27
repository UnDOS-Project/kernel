#include "stdkrn.hpp"
#include "syscalls.hpp"
#include <kernel/mm/vmm.hpp>
#include <kernel/time.hpp>
#include "vmm_internal.hpp"
#include "process.hpp"
#include "task_stats.hpp"
#include "ipc/ipc_common.hpp"

#include <kernel/kobject/KEventObject.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <undos/abi.h>

namespace {
using kernel::ipc::current_process;
using kernel::ipc::wait_handle;

constexpr uint32_t kDefaultThreadStack = 64 * 1024;
constexpr uint32_t kMaxThreadStack = 4 * 1024 * 1024;
} // namespace

namespace {
template<typename Arguments>
kstd::error_code create(Arguments &args, kstd::span<const kernel::ProcessHandleTable::EntryView> handles) {
  args.handle = UINT32_MAX;
  const auto proc = current_process();
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  if (args.flags != 0) return kernel::KernelError::InvalidArgument;
  // Reserve a handle before the loader can start a child.
  const auto reserved = proc->handles.Reserve(
      kernel::ProcessHandleTable::HandleAccess::Read,
      kernel::ProcessHandleTable::HandleFlags::None);
  if (!reserved) return reserved.error();
  const auto created = KE_USER_CreateProcessWithHandles(
      kstd::string_view(args.path), kstd::string_view(args.argument), handles);
  if (!created) {
    (void) proc->handles.Cancel(*reserved);
    return created.error();
  }
  const auto &child = *created;
  // Wait for bounded loader work only, never constructors or application exit.
  // There is no safe remote-thread cancellation API: returning a timeout here
  // could leave a running, untracked child, so readiness/failure must complete.
  const auto status = KE_SCHED_WaitForObject(
      kernel::KObjectPtr<kernel::KObject>(child->startupEvent.get()), kernel::WAIT_INFINITE);
  if (status || !child->startupReady) {
    (void) proc->handles.Cancel(*reserved);
    return status ? status : kernel::KernelError::ProcessStartupFailed;
  }
  const auto bound = proc->handles.Bind(*reserved, kernel::KObjectPtr<kernel::KObject>(child.get()));
  if (!bound) return bound.error();
  args.handle = static_cast<uint32_t>(*bound);
  return {};
}
}

kstd::error_code handle_CreateProcess_V1(__KRN_PROC_CREATEPROCESS_V1 &&args) {
  args.handle = UINT32_MAX;
  const auto proc = current_process();
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  if (args.flags != 0) return kernel::KernelError::InvalidArgument;
  if (args.launchHandles_len > UNDOS_MAX_LAUNCH_HANDLES)
    return kernel::KernelError::ResourceLimitExceeded;
  if (args.launchHandles_len && !args.launchHandles) return kernel::KernelError::InvalidAddress;
  kernel::ProcessHandleTable::EntryView handles[UNDOS_MAX_LAUNCH_HANDLES]{};
  for (size_t i = 0; i < args.launchHandles_len; ++i) {
    const auto handle = static_cast<kernel::KHandle>(args.launchHandles.get()[i]);
    const auto entry = proc->handles.Lookup(handle);
    if (!entry) return kernel::KernelError::InvalidHandle;
    handles[i] = *entry.operator->();
  }
  return create(args, {handles, args.launchHandles_len});
}

/** Blocks until a process exits and returns its exit code. */
kstd::error_code handle_WaitProcess_V1(__KRN_PROC_WAITPROCESS_V1 &&args) {
  const auto proc = current_process();
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<kernel::KHandle>(args.handle));
  if (!entry) return kernel::KernelError::InvalidHandle;
  const auto child = entry->object.As<kernel::KProcessObject>();
  if (!child) return kernel::KernelError::WrongObjectType;

  const auto ret = wait_handle(entry->object, args.timeoutMs);
  if (!ret) {
    args.exitCode = static_cast<uint32_t>(child->exit_code);
  }
  return ret;
}

/** Retrieves information about a running or exited process. */
kstd::error_code handle_GetInfo_V1(__KRN_PROC_GETINFO_V1 &&args) {
  (void) args;
  return kernel::KernelError::NotImplemented;
}
kstd::error_code handle_GetTaskSnapshot_V1(__KRN_PROC_GETTASKSNAPSHOT_V1 &&args) {
  return kernel::task_stats::capture(args);
}
/** Terminates the current process with the given return code. */
kstd::error_code handle_Exit_V1(__KRN_PROC_EXIT_V1 &&args) {
  if (const auto proc = current_process(); proc && proc->startupEvent && !proc->startupReady)
    KE_EVENT_Signal(proc->startupEvent->header, true);
  kernel::process::terminate_current(static_cast<int32_t>(args.exitCode));
}
/** Starts a user thread in the current process. */
kstd::error_code handle_CreateThread_V1(__KRN_PROC_CREATETHREAD_V1 &&args) {
  args.handle = UINT32_MAX;
  args.threadId = 0;
  const auto proc = current_process();
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  if (!args.entry || args.stackSize > kMaxThreadStack) return kernel::KernelError::InvalidArgument;
  const uint32_t size = ((args.stackSize ? args.stackSize : kDefaultThreadStack) + 4095u) & ~4095u;

  const auto reserved = proc->handles.Reserve(
      kernel::ProcessHandleTable::HandleAccess::Read,
      kernel::ProcessHandleTable::HandleFlags::None);
  if (!reserved) return reserved.error();

  // The stack lives until the process exits, like the main thread's.
  const auto stack = kernel::vmm::allocate_memory(
      proc->address_space, size, kernel::vmm::ProtectFlags::READ | kernel::vmm::ProtectFlags::WRITE);
  if (!stack) {
    (void) proc->handles.Cancel(*reserved);
    return stack.error();
  }
  // The caller's address space is current: frame a cdecl call with a zero
  // return address and the parameter as the first argument.
  auto *top = reinterpret_cast<uint32_t *>(stack->as_ptr<uint8_t>() + size);
  top[-1] = 0;
  top[-2] = args.parameter;
  top[-3] = 0;

  const auto thread = KE_SCHED_CreateUserThread(
      proc->address_space, kernel::VirtualAddress(args.entry),
      kernel::VirtualAddress::from_ptr(top - 3), proc);
  if (!thread) {
    (void) proc->handles.Cancel(*reserved);
    return thread.error();
  }
  const auto bound = proc->handles.Bind(*reserved, kernel::KObjectPtr<kernel::KObject>(thread->get()));
  if (!bound) return bound.error();
  args.handle = static_cast<uint32_t>(*bound);
  args.threadId = (*thread)->tid;
  return {};
}

/** Ends the calling thread; the last one out ends the process. */
kstd::error_code handle_ExitThread_V1(__KRN_PROC_EXITTHREAD_V1 &&args) {
  kernel::process::exit_current_thread(args.exitCode);
}

kstd::error_code handle_GetCurrentThreadId_V1(__KRN_PROC_GETCURRENTTHREADID_V1 &&args) {
  const auto self = KE_SCHED_GetCurrentThread();
  if (!self) return kernel::KernelError::NoCurrentThread;
  args.threadId = self->tid;
  return {};
}

/** Reads no process data, so any caller may use it. */
kstd::error_code handle_GetTickCount_V1(__KRN_PROC_GETTICKCOUNT_V1 &&args) {
  args.milliseconds = static_cast<uint32_t>(static_cast<uint64_t>(KE_TIME_GetSystemTime().count()) / 1000000u);
  return {};
}

/** Reads the exit code of an exited thread. */
kstd::error_code handle_GetExitCodeThread_V1(__KRN_PROC_GETEXITCODETHREAD_V1 &&args) {
  args.exitCode = 0;
  const auto proc = current_process();
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<kernel::KHandle>(args.handle));
  if (!entry) return kernel::KernelError::InvalidHandle;
  const auto thread = entry->object.As<kernel::KThreadObject>();
  if (!thread) return kernel::KernelError::WrongObjectType;
  if (!thread->exitHeader.signalled) return kernel::KernelError::WouldBlock;
  args.exitCode = thread->exit_code;
  return {};
}

/** Allocates `size` bytes of pages with the given protection. */
kstd::error_code handle_AllocatePages_V1(__KRN_MEM_ALLOCATEPAGES_V1 &&args) {
  args.address = 0;
  const auto proc = current_process();
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  // i386 cannot implement write-only or no-access present pages.
  const auto flags = static_cast<uint32_t>(args.flags);
  if (!args.size || args.size > UINT32_MAX - 4095 ||
      (flags & ~7u) || !(flags & 1u)) return kernel::KernelError::InvalidArgument;
  const auto memory = kernel::vmm::allocate_memory(proc->address_space, args.size,
                                             static_cast<kernel::vmm::ProtectFlags>(flags));
  if (!memory) return memory.error();
  args.address = memory->value;
  return {};
}
kstd::error_code handle_MapFixedPages_V1(__KRN_MEM_MAPFIXEDPAGES_V1 &&args) {
  const auto thread = KE_SCHED_GetCurrentThread();
  if (!thread) return kernel::KernelError::NoCurrentThread;
  if (!thread->owner_process) return kernel::KernelError::NoCurrentProcess;
  const auto raw_flags = static_cast<uint32_t>(args.flags);
  // i386 cannot implement write-only or no-access present pages.
  if ((raw_flags & ~7u) || !(raw_flags & 1u))
    return kernel::KernelError::InvalidArgument;
  const auto flags = static_cast<kernel::vmm::ProtectFlags>(args.flags);
  return kernel::vmm::map_fixed_memory(thread->owner_process->address_space, args.address, args.size, flags);
}
/** Frees a previously allocated page range. */
kstd::error_code handle_FreePages_V1(__KRN_MEM_FREEPAGES_V1 &&args) {
  const auto proc = current_process();
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  if (!args.size || args.size > UINT32_MAX - 4095 || (args.address & 4095))
    return kernel::KernelError::InvalidArgument;
  auto &as = proc->address_space;
  const auto address = kernel::VirtualAddress(args.address);
  const size_t size = (static_cast<size_t>(args.size) + 4095) & ~size_t(4095);
  kernel::vmm::VirtualAddressDescriptor *vad = nullptr;
  {
    // Exclusive for the lookup, the unmap, the frame free and the VAD removal:
    // a concurrent borrowed map then sees either the whole region or none of
    // it, and a frame it pinned is only retired by the PMM, never reused.
    kernel::ExclusiveGuard guard(as.lock, kernel::vmm::detail::is_user_as(as));
    vad = as.vads.find(address);
    // Whole eager anonymous regions only; never release aliases/backing objects.
    if (!vad || vad->kind != kernel::vmm::VadKind::Ordinary ||
        vad->start != address || vad->end.value - vad->start.value != size ||
        vad->backing || vad->lock_count) return kernel::KernelError::InvalidAddress;
    for (size_t offset = 0; offset < size; offset += 4096) {
      if (!HAL_VMM_GetPhysicalAddress(address + offset)) return kernel::KernelError::InvalidAddress;
    }
    for (size_t offset = 0; offset < size; offset += 4096) {
      const auto page = address + offset;
      const auto physical = HAL_VMM_GetPhysicalAddress(page);
      HAL_VMM_UnmapPage(page);
      HAL_SMP_ShootdownTlb(page);
      (void) HAL_PMM_FreeOwnedFrames(proc->pid, physical, 1);
    }
    kernel::vmm::detail::free_region_locked(as, vad);
  }
  vad->~VirtualAddressDescriptor();
  KE_Free(vad);
  return {};
}
/** Changes the protection of an existing page range (e.g. mark executable). */
kstd::error_code handle_Protect_V1(__KRN_MEM_PROTECT_V1 &&args) {
  (void) args;
  // No partial VAD splitting/protection updates in this milestone.
  return kernel::KernelError::NotImplemented;
}
