#include <kernel/mm/vmm.hpp>
#include "stdkrn.hpp"

#include <kernel/hal_interface.hpp>

#include "vmm_owner_lifecycle.hpp"
#include "vmm_internal.hpp"

extern uint32_t g_page_size;

//#define KALLOC_DEBUG 1

namespace {

kernel::vmm::AddressSpace g_kernel_address_space{};
}// namespace

namespace kernel::detail {
void rw_mutex_relax() noexcept { KE_SCHED_Yield(); }
uint32_t rw_load(const uint32_t *word) noexcept {
  return HAL_ATOMIC_Load32(VirtualAddress::from_ptr(word), PlatformMemoryOrder::Acquire);
}
void rw_store(uint32_t *word, uint32_t value) noexcept {
  HAL_ATOMIC_Store32(VirtualAddress::from_ptr(word), value, PlatformMemoryOrder::Release);
}
bool rw_cas(uint32_t *word, uint32_t &expected, uint32_t desired) noexcept {
  return HAL_ATOMIC_CompareExchange32(VirtualAddress::from_ptr(word), expected, desired, PlatformMemoryOrder::AcquireRelease);
}
void rw_add(uint32_t *word, uint32_t delta) noexcept {
  HAL_ATOMIC_FetchAdd32(VirtualAddress::from_ptr(word), delta, PlatformMemoryOrder::Release);
}
}// namespace kernel::detail

// User address spaces are guarded by their own RwMutex; the kernel one by the
// arena mutex (its VAD tree backs the heap, which must not re-enter).
bool kernel::vmm::detail::is_user_as(const kernel::vmm::AddressSpace &as) noexcept {
  return &as != &g_kernel_address_space;
}

namespace kernel::vmm {
void late_init() noexcept {
}

kstd::error_code create_user_address_space(AddressSpace &out_as, uint32_t owner_pid) noexcept {
  return detail::create_owned_address_space_root(
      out_as, owner_pid,
      [](uint32_t pid) noexcept { return HAL_PMM_RegisterOwner(pid); },
      []() noexcept { return HAL_VMM_CreateAddressSpace(); },
      [](PhysicalAddress root, uint32_t pid) noexcept {
        return HAL_VMM_SetAddressSpaceOwner(root, pid);
      },
      [](PhysicalAddress root) noexcept { HAL_VMM_DestroyAddressSpace(root); },
      [](uint32_t pid) noexcept { HAL_PMM_UnregisterOwner(pid); });
}

void destroy_user_address_space(AddressSpace &as) noexcept {
  if (!as.translation_root || as.translation_root == PhysicalAddress::Invalid) {
    return;
  }

  // Reclaim the physical frames backing each mapped region while the target
  // address space is active, since HAL_VMM_GetPhysicalAddress walks whatever
  // page directory CR3 currently points at.
  ExclusiveGuard guard(as.lock, detail::is_user_as(as));
  const uintptr_t irq_state = HAL_CPU_SaveAndDisableInterrupts();
  const PhysicalAddress caller_root = HAL_VMM_GetCurrentTranslationRoot();

  HAL_VMM_SwitchAddressSpace(as.translation_root);

  as.vads.clear([&as](VirtualAddressDescriptor *vad) noexcept {
    if (vad->kind != kernel::vmm::VadKind::Ordinary) {
      HAL_PLATFORM_Panic("Nonordinary VAD in user address-space teardown", __FILE__, __LINE__);
    }
    const bool shared = vad->backing &&
                        vad->backing->kind == KMemoryBackingObject::Kind::Shared;
    for (VirtualAddress page = vad->start; page < vad->end; page += g_page_size) {
      if (const PhysicalAddress phys = HAL_VMM_GetPhysicalAddress(page)) {
        HAL_VMM_UnmapPage(page);
        HAL_SMP_ShootdownTlb(page);
        if (!shared) {
          if (as.owner_pid) HAL_PMM_FreeOwnedFrames(as.owner_pid, phys, 1);
          else HAL_PMM_FreeFrames(phys, 1);
        }
      }
    }
    if (shared) vad->backing->mappings.fetch_sub(1, kstd::memory_order_relaxed);
    // Explicitly run the destructor to release the VAD's KObjectPtr<KMemoryBackingObject>
    // reference before returning the raw storage to the allocator.
    vad->~VirtualAddressDescriptor();
    KE_Free(vad);
  });

  if (caller_root == as.translation_root) {
    const PhysicalAddress kernel_root = g_kernel_address_space.translation_root;
    if (!kernel_root || kernel_root == PhysicalAddress::Invalid ||
        kernel_root == as.translation_root) {
      HAL_PLATFORM_Panic("Cannot retire the active address space", __FILE__, __LINE__);
    }
    if (const auto thread = KE_SCHED_GetCurrentThread())
      thread->translation_root = kernel_root;
    HAL_VMM_SwitchAddressSpace(kernel_root);
  } else {
    HAL_VMM_SwitchAddressSpace(caller_root);
  }
  HAL_VMM_DestroyAddressSpace(as.translation_root);
  as.translation_root = PhysicalAddress(0);
  as.owner_pid = 0;
  HAL_CPU_RestoreInterrupts(irq_state);
}

kernel::VmmRegionResult allocate_memory(AddressSpace &as, size_t size, ProtectFlags flags) noexcept {
  if (g_page_size == 0) return kstd::unexpected(KernelError::NotInitialized);
  if (!size) return kstd::unexpected(KernelError::InvalidSize);
  if (size > SIZE_MAX - (g_page_size - 1)) return kstd::unexpected(KernelError::ArithmeticOverflow);
  const size_t count = (size + g_page_size - 1) / g_page_size;
  if (count > SIZE_MAX / g_page_size) return kstd::unexpected(KernelError::ArithmeticOverflow);
  const PhysicalAddress phys = HAL_PMM_AllocateFrames(count);
  if (!phys) return kstd::unexpected(KernelError::OutOfMemory);

  // Use the AddressSpace's VAD tree to find a free region
  const ProtectFlags map_flags = (&as != &g_kernel_address_space) ? (flags | ProtectFlags::USER) : flags;
  auto region = KE_VMM_AllocateRegion(as, count * g_page_size, map_flags);
  if (!region) {
    HAL_PMM_FreeFrames(phys, count);
    return kstd::unexpected(region.error());
  }
  const VirtualAddress virt = *region;

  // HAL_VMM_MapPage always writes into whichever page directory is
  // currently active (CR3), not into an arbitrary AddressSpace, so the
  // target address space must be made active while the pages are mapped --
  // mirrors the pattern used by destroy_user_address_space. Without this,
  // callers that haven't already switched to `as` (e.g. the process's user
  // stack, mapped before its address space is switched in) would silently
  // map the pages into the caller's (kernel) address space instead.
  const PhysicalAddress caller_root = HAL_VMM_GetCurrentTranslationRoot();
  const bool switch_as = as.translation_root && as.translation_root != caller_root;
  uintptr_t irq_state = 0;
  if (switch_as) {
    irq_state = HAL_CPU_SaveAndDisableInterrupts();
    HAL_VMM_SwitchAddressSpace(as.translation_root);
  }

  bool ok = true;
  const VirtualAddress v_addr = virt;
  size_t mapped = 0;
  for (; mapped < count; ++mapped) {
    const auto page = v_addr + mapped * g_page_size;
    if (!HAL_VMM_MapPage(page, phys + mapped * g_page_size, map_flags | ProtectFlags::WRITE)) {
      ok = false;
      break;
    }
    HAL_SMP_ShootdownTlb(page);
    __builtin_memset(page.as_ptr(), 0, g_page_size);
    if (!has_flag(map_flags, ProtectFlags::WRITE)) {
      HAL_VMM_UnmapPage(page);
      HAL_SMP_ShootdownTlb(page);
      if (!HAL_VMM_MapPage(page, phys + mapped * g_page_size, map_flags)) {
        ok = false;
        break;
      }
    }
    HAL_SMP_ShootdownTlb(page);
  }
  if (!ok) {
    for (size_t i = 0; i < mapped; ++i) {
      HAL_VMM_UnmapPage(v_addr + i * g_page_size);
      HAL_SMP_ShootdownTlb(v_addr + i * g_page_size);
    }
    const auto cleanupStatus = KE_VMM_FreeRegion(as, virt);
    if (cleanupStatus) {
      KE_Print("vmm::allocate_memory: failed to release reserved region: {}",
               cleanupStatus.message());
    }
  }

  if (switch_as) {
    HAL_VMM_SwitchAddressSpace(caller_root);
    HAL_CPU_RestoreInterrupts(irq_state);
  }

  if (!ok) {
    HAL_PMM_FreeFrames(phys, count);
    return kstd::unexpected(KernelError::DeviceError);
  }

  return virt;
}

kstd::error_code map_fixed_memory(AddressSpace &as, uintptr_t address, size_t size, ProtectFlags flags) noexcept {
  if (g_page_size == 0) return KernelError::NotInitialized;
  if (!size) return KernelError::InvalidSize;
  if ((address & (g_page_size - 1)) || address < 0x10000 ||
      address >= static_cast<uintptr_t>(as.limit) ||
      size > static_cast<uintptr_t>(as.limit) - address) return KernelError::InvalidAddress;
  if (size > SIZE_MAX - (g_page_size - 1)) return KernelError::ArithmeticOverflow;
  const size_t aligned = (size + g_page_size - 1) & ~(g_page_size - 1);
  if (aligned > static_cast<uintptr_t>(as.limit) - address) return KernelError::OutOfRange;
  ExclusiveGuard guard(as.lock, detail::is_user_as(as));
  bool overlap = false;
  as.vads.each([&](VirtualAddressDescriptor *existing) {
    if (address < static_cast<uintptr_t>(existing->end) &&
        address + aligned > static_cast<uintptr_t>(existing->start)) overlap = true;
  });
  if (overlap) return KernelError::ResourceConflict;

  auto vad = KE_CreateObject<VirtualAddressDescriptor>();
  if (!vad) return vad.error();
  const auto caller = HAL_VMM_GetCurrentTranslationRoot();
  const bool switch_as = as.translation_root != caller;
  uintptr_t irq_state = 0;
  if (switch_as) {
    irq_state = HAL_CPU_SaveAndDisableInterrupts();
    HAL_VMM_SwitchAddressSpace(as.translation_root);
  }
  const ProtectFlags map_flags = flags | ProtectFlags::USER;
  const ProtectFlags initialize_flags = map_flags | ProtectFlags::WRITE;
  size_t mapped = 0;
  kstd::error_code map_error = KernelError::OutOfMemory;
  for (; mapped < aligned; mapped += g_page_size) {
    const VirtualAddress page(address + mapped);
    if (HAL_VMM_GetPhysicalAddress(page)) {
      map_error = KernelError::ResourceConflict;
      break;
    }
    const auto phys = HAL_PMM_AllocateFrames(1);
    if (!phys) break;
    if (!HAL_VMM_MapPage(page, phys, initialize_flags)) {
      HAL_PMM_FreeFrames(phys, 1);
      map_error = KernelError::DeviceError;
      break;
    }
    HAL_SMP_ShootdownTlb(page);
    __builtin_memset(page.as_ptr(), 0, g_page_size);
    if (!has_flag(map_flags, ProtectFlags::WRITE)) {
      HAL_VMM_UnmapPage(page);
      HAL_SMP_ShootdownTlb(page);
      if (!HAL_VMM_MapPage(page, phys, map_flags)) {
        HAL_PMM_FreeFrames(phys, 1);
        map_error = KernelError::DeviceError;
        break;
      }
      HAL_SMP_ShootdownTlb(page);
    }
  }
  if (mapped != aligned) {
    for (size_t offset = 0; offset < mapped; offset += g_page_size) {
      const auto page = VirtualAddress(address + offset);
      const auto phys = HAL_VMM_GetPhysicalAddress(page);
      HAL_VMM_UnmapPage(page);
      HAL_SMP_ShootdownTlb(page);
      HAL_PMM_FreeFrames(phys, 1);
    }
  }
  if (switch_as) {
    HAL_VMM_SwitchAddressSpace(caller);
    HAL_CPU_RestoreInterrupts(irq_state);
  }
  if (mapped != aligned) return map_error;
  vad.value()->start = VirtualAddress(address);
  vad.value()->end = VirtualAddress(address + aligned);
  vad.value()->flags = map_flags;
  as.vads.insert(*vad->release());
  return {};
}
}// namespace kernel::vmm

UNDOS_KERNEL_API_DEF kernel::vmm::AddressSpace &KE_VMM_GetKernelAddressSpace() noexcept {
  return g_kernel_address_space;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VMM_MapPhysical(kernel::vmm::AddressSpace &as, kernel::VirtualAddress virt, kernel::PhysicalAddress phys, kernel::vmm::ProtectFlags flags) noexcept {
  // Physical page 0 is a valid frame (real-mode IVT/BDA; needed by APM/BIOS windows).
  if (!virt) return kernel::KernelError::InvalidAddress;
  if (!as.translation_root || as.translation_root == kernel::PhysicalAddress::Invalid) return kernel::KernelError::InvalidState;
  // HAL_VMM_MapPage writes into the active root; switch when `as` is not the caller's root.
  const uintptr_t irq_state = HAL_CPU_SaveAndDisableInterrupts();
  const auto caller = HAL_VMM_GetCurrentTranslationRoot();
  const bool switch_as = as.translation_root != caller;
  if (switch_as) HAL_VMM_SwitchAddressSpace(as.translation_root);
  const bool mapped = HAL_VMM_MapPage(virt, phys, flags);
  if (switch_as) HAL_VMM_SwitchAddressSpace(caller);
  HAL_CPU_RestoreInterrupts(irq_state);
  return mapped ? kernel::KernelError::Success : kernel::KernelError::DeviceError;
}

// Address-space lifecycle and low-level mapping entry points stay in this unit.
