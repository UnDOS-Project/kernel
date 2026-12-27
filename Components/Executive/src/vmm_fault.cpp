#include <kernel/mm/vmm.hpp>
#include "stdkrn.hpp"

#include <kernel/hal_interface.hpp>

#include "ipc/shared_page_array.hpp"
#include "vmm_owner_lifecycle.hpp"

extern uint32_t g_page_size;

UNDOS_KERNEL_API_DEF void KE_VMM_HandleUserFault(const char *exception, uint32_t errorCode,
                                                kernel::VirtualAddress ip, kernel::VirtualAddress sp) noexcept {
  const auto thread = KE_SCHED_GetCurrentThread();
  if (!thread || !thread->owner_process) {
    HAL_CPU_DisableInterrupts();
    KE_Print("{}: user-mode fault with no owning process ip={} error={x}", exception, ip.as_ptr<>(), errorCode);
    HAL_PLATFORM_Panic("User-mode fault with no owning process", __FILE__, __LINE__);
  }
  auto &process = *thread->owner_process;
  KE_Print("{} in process '{}' (pid {}): ip={} sp={} error={x}; terminating process", exception,
           kstd::string_view(process.name), process.pid, ip.as_ptr<>(), sp.as_ptr<>(), errorCode);
  uint32_t words[8] = {};
  if (!KE_VMM_CopyFromUser(process.address_space, words, sp.as_ptr<>(), sizeof words))
    KE_Print("{}: stack {} {} {} {} {} {} {} {}", exception,
             reinterpret_cast<void *>(words[0]), reinterpret_cast<void *>(words[1]),
             reinterpret_cast<void *>(words[2]), reinterpret_cast<void *>(words[3]),
             reinterpret_cast<void *>(words[4]), reinterpret_cast<void *>(words[5]),
             reinterpret_cast<void *>(words[6]), reinterpret_cast<void *>(words[7]));
  kernel::vmm::terminate_faulting_owner(-1);
}

UNDOS_KERNEL_API_DEF void KE_VMM_HandlePagefault(const kernel::PageFaultInfo &info) noexcept {
  // Generic, architecture-agnostic page-fault dispatcher. The HAL has
  // already decoded the fault registers (faulting address, error code,
  // privilege level, faulting IP) into `info`; this is the single place
  // where all platforms funnel into for demand paging / copy-on-write /
  // pagefile handling.
  const auto fatal = [&](const char *message) {
    HAL_CPU_DisableInterrupts();
    KE_Print(
        "Page Fault: addr={} ip={} present={} write={} user={} exec={}",
        info.fault_addr.as_ptr<>(), info.ip.as_ptr<>(),
        info.present, info.write, info.user, info.exec);
    HAL_PLATFORM_Panic(message, __FILE__, __LINE__);
  };

  // 1. Identify the address space the fault occurred in: a user-mode fault
  // belongs to the currently running thread's owning process, while a
  // kernel-mode fault (or a user fault with no owning process, which should
  // never happen) is resolved against the kernel address space.
  kernel::vmm::AddressSpace *as = &KE_VMM_GetKernelAddressSpace();
  if (info.user) {
    if (const auto current_thread = KE_SCHED_GetCurrentThread(); current_thread && current_thread->owner_process) {
      as = &current_thread->owner_process->address_space;
    } else {
      fatal("Page Fault: user-mode fault with no owning process");
    }
  }

  // Shared for the user address space: its VADs must stay put while the
  // fault is resolved. Safe because no code faults while holding the lock
  // exclusively. Kernel-mode faults on the kernel space take no lock.
  // TODO(SMP): two CPUs faulting on one page may both map it; re-check the
  // PTE under an exclusive lock once demand paging is used for user memory.
  // A bad access from user mode is the program's bug, not the kernel's: end
  // that process instead of halting the system. The VAD lock is released
  // first, because terminating tears down the address space.
  if (info.user) {
    const char *invalid = nullptr;
    {
      kernel::SharedGuard check(as->lock, true);
      const auto *v = as->vads.find(info.fault_addr);
      if (!v) invalid = "access to unmapped/invalid address";
      else if (v->kind != kernel::vmm::VadKind::Ordinary) invalid = "access to reserved borrowed alias";
      else if (info.write && !kernel::vmm::has_flag(v->flags, kernel::vmm::ProtectFlags::WRITE)) invalid = "write to non-writable region";
      else if (info.exec && !kernel::vmm::has_flag(v->flags, kernel::vmm::ProtectFlags::EXECUTE)) invalid = "exec of non-executable region";
      else if (!kernel::vmm::has_flag(v->flags, kernel::vmm::ProtectFlags::USER)) invalid = "access to kernel-only region";
    }
    if (invalid) {
      KE_Print("Page Fault: {} addr={} ip={} write={} exec={}; terminating process", invalid,
               info.fault_addr.as_ptr<>(), info.ip.as_ptr<>(), info.write, info.exec);
      // The top stack words usually hold the caller's return address, which
      // names the code that passed the bad pointer to a leaf like strcat.
      uint32_t words[8] = {};
      if (!KE_VMM_CopyFromUser(*as, words, info.sp.as_ptr<>(), sizeof words))
        KE_Print("Page Fault: sp={} stack {} {} {} {} {} {} {} {}", info.sp.as_ptr<>(),
                 reinterpret_cast<void *>(words[0]), reinterpret_cast<void *>(words[1]),
                 reinterpret_cast<void *>(words[2]), reinterpret_cast<void *>(words[3]),
                 reinterpret_cast<void *>(words[4]), reinterpret_cast<void *>(words[5]),
                 reinterpret_cast<void *>(words[6]), reinterpret_cast<void *>(words[7]));
      kernel::vmm::terminate_faulting_owner(-1);
    }
  }

  kernel::SharedGuard guard(as->lock, info.user);

  // 2. Look up the VAD covering the faulting address in that address space.
  // No VAD means the access targets memory that was never reserved for this
  // address space -- an invalid access that must be fatal.
  const auto *vad = as->vads.find(info.fault_addr);
  if (!vad) {
    fatal("Page Fault: access to unmapped/invalid address");
  }
  if (vad->kind != kernel::vmm::VadKind::Ordinary) {
    fatal("Page Fault: access to reserved borrowed alias");
  }

  // 3. Protection checks: reject accesses that violate the VAD's declared
  // permissions before doing any mapping work. These are fatal, since they
  // indicate either a user-mode bug (illegal access) or a kernel bug
  // (accessing user memory incorrectly).
  if (info.write && !kernel::vmm::has_flag(vad->flags, kernel::vmm::ProtectFlags::WRITE)) {
    fatal("Page Fault: write fault on non-writable region");
  }
  if (info.exec && !kernel::vmm::has_flag(vad->flags, kernel::vmm::ProtectFlags::EXECUTE)) {
    fatal("Page Fault: exec fault on non-executable region");
  }
  if (info.user && !kernel::vmm::has_flag(vad->flags, kernel::vmm::ProtectFlags::USER)) {
    fatal("Page Fault: user-mode fault on kernel-only region");
  }

  // 4. A VAD exists for the faulting address and the access is permitted by
  // its protection flags; decide how to satisfy the fault based on what
  // backs the region. VADs without a distinct BackingObject (e.g.
  // lightweight kernel-internal scratch mappings created via the thin
  // KE_VMM_AllocateRegion wrapper) are treated as anonymous.
  const kernel::KMemoryBackingObject::Kind kind =
      vad->backing ? vad->backing->kind : kernel::KMemoryBackingObject::Kind::Anonymous;
  switch (kind) {
    case kernel::KMemoryBackingObject::Kind::Anonymous: {
      // Demand-paged memory: allocate a fresh physical frame to back the
      // faulting page.
      const kernel::PhysicalAddress phys = HAL_PMM_AllocateFrames(1);
      if (!phys) {
        fatal("Page Fault: out of physical memory");
      }
      if (const auto page_base = info.fault_addr.align_down(g_page_size);
          !HAL_VMM_MapPage(page_base, phys, vad->flags)) {
        fatal("Page Fault: HAL_VMM_MapPage failed");
      }
      break;
    }
    case kernel::KMemoryBackingObject::Kind::File:
      // TODO: read the page's contents from backing->file at
      // backing->file_offset + page_index * PAGE_SIZE once VFS read
      // integration is wired up here. For now, this is just a stub.
      fatal("Page Fault: file-backed read not implemented");
      break;
    case kernel::KMemoryBackingObject::Kind::Shared:
      if (!vad->backing || g_page_size == 0) {
        fatal("Page Fault: shared-memory backing is invalid");
      }
      {
        auto &backing = *vad->backing;
        const auto page_base = info.fault_addr.align_down(g_page_size);
        const size_t page_index = (page_base.value - vad->start.value) / g_page_size;
        if (page_index >= backing.pageCount) {
          fatal("Page Fault: shared-memory page index is invalid");
        }
        const auto physical = kernel::ipc::get_or_allocate_shared_page(
            backing, page_index,
            []() noexcept { return HAL_PMM_AllocateFrames(1); },
            [&](kernel::PhysicalAddress candidate) noexcept {
              const auto initialize_flags = vad->flags | kernel::vmm::ProtectFlags::WRITE;
              if (!HAL_VMM_MapPage(page_base, candidate, initialize_flags)) return false;
              HAL_SMP_ShootdownTlb(page_base);
              __builtin_memset(page_base.as_ptr(), 0, g_page_size);
              HAL_VMM_UnmapPage(page_base);
              HAL_SMP_ShootdownTlb(page_base);
              return true;
            },
            [](kernel::PhysicalAddress candidate) noexcept {
              HAL_PMM_FreeFrames(candidate, 1);
            });
        if (!physical) fatal("Page Fault: shared-memory frame allocation failed");
        if (!HAL_VMM_MapPage(page_base, *physical, vad->flags)) {
          fatal("Page Fault: shared-memory page mapping failed");
        }
        HAL_SMP_ShootdownTlb(page_base);
      }
      break;
    case kernel::KMemoryBackingObject::Kind::KernelModule:
      // TODO: file-backed kernel module page-in not implemented yet.
      fatal("Page Fault: kernel-module-backed fault not implemented");
      break;
  }
}