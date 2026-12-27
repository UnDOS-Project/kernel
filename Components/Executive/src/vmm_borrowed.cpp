#include <kernel/mm/vmm.hpp>
#include "stdkrn.hpp"

#include <kernel/hal_interface.hpp>

#include "memory/Allocator.hpp"
#include "vmm_internal.hpp"

extern uint32_t g_page_size;

#if __STDC_HOSTED__
namespace kernel::vmm::test_hooks {
void (*after_borrowed_claim)() = nullptr;
void (*before_borrowed_reserve)() = nullptr;
void (*before_borrowed_map)(VirtualAddressDescriptor *) = nullptr;
} // namespace kernel::vmm::test_hooks
#endif

namespace {

using kernel::vmm::VadKind;
using kernel::vmm::VirtualAddressDescriptor;

// BorrowedFree alias ranges of the kernel address space (the only one that
// holds borrowed aliases), ordered by start. Guarded by the arena mutex, like
// the VAD tree; reserve and release search it instead of walking every VAD.
kernel::vmm::detail::BorrowedFreeTree g_borrowed_free;

kstd::error_code release_borrowed_region(VirtualAddressDescriptor *vad) noexcept {
  auto &as = KE_VMM_GetKernelAddressSpace();
  bool empty = true;
  for (auto page = vad->start; page < vad->end; page += g_page_size) {
    if (HAL_VMM_GetPhysicalAddress(page)) empty = false;
  }
  VirtualAddressDescriptor *retired = nullptr;
  bool valid = false;
  {
    kstd::unique_lock arena(kernel::memory::arena_mutex());
    valid = as.vads.find(vad->start) == vad &&
            (vad->kind == VadKind::BorrowedUnmapping ||
             vad->kind == VadKind::BorrowedPreparing);
    if (!empty || !valid) {
      if (as.vads.find(vad->start) == vad) vad->kind = VadKind::BorrowedQuarantined;
    } else {
      vad->kind = VadKind::BorrowedFree;
      vad->borrowed_pointer = kernel::VirtualAddress(0);
      vad->borrowed_size = 0;
      vad->borrowed_source = nullptr;
      vad->borrowed_root = kernel::PhysicalAddress(0);
      vad->borrowed_asid = 0;
      // VADs never overlap, so the free neighbours are the descriptors that
      // contain end and start-1: two ordered lookups instead of a full walk.
      const auto free_at = [&](kernel::VirtualAddress addr) -> VirtualAddressDescriptor * {
        auto *other = as.vads.find(addr);
        return other && other != vad && other->kind == VadKind::BorrowedFree ? other : nullptr;
      };
      auto *right = free_at(vad->end);
      if (right && right->start != vad->end) right = nullptr;
      auto *left = vad->start.value ? free_at(kernel::VirtualAddress(vad->start.value - 1)) : nullptr;
      if (left && left->end != vad->start) left = nullptr;
      if (left || right) as.vads.remove(vad);
      VirtualAddressDescriptor *const neighbors[] = {left, right};
      for (auto *neighbor: neighbors) {
        if (!neighbor) continue;
        as.vads.remove(neighbor);
        g_borrowed_free.remove(neighbor);
        if (neighbor->start < vad->start) vad->start = neighbor->start;
        if (neighbor->end > vad->end) vad->end = neighbor->end;
        neighbor->retired_next = retired;
        retired = neighbor;
      }
      if (left || right) as.vads.insert(*vad);
      g_borrowed_free.insert(*vad);
    }
  }
  kernel::vmm::detail::destroy_vads(retired);
  if (!empty || !valid) {
    KE_Print("VMM borrowed cleanup invariant: extent quarantined; live PTE={} claim={}",
             !empty, valid);
    return empty ? kernel::KernelError::InvalidState : kernel::KernelError::DeviceError;
  }
  return {};
}

} // namespace

namespace kernel::vmm::detail {

BorrowedFreeTree &borrowed_free_tree() noexcept { return g_borrowed_free; }

void destroy_vads(VirtualAddressDescriptor *retired) noexcept {
  while (retired) {
    auto *next = retired->retired_next;
    retired->~VirtualAddressDescriptor();
    KE_Free(retired);
    retired = next;
  }
}

} // namespace kernel::vmm::detail

UNDOS_KERNEL_API_DEF kernel::VmmRegionResult KE_VMM_MapBorrowed(kernel::VirtualAddress addr, size_t size, kernel::vmm::AddressSpace &as,
                                                                kernel::vmm::UserAccess access) noexcept {
  if (!addr || size == 0) {
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  }
  // Fail closed on an unknown access value (for example from a stale caller).
  if (access != kernel::vmm::UserAccess::Read && access != kernel::vmm::UserAccess::Write) {
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  }
  if (!kernel::vmm::detail::is_user_as(as)) {
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  }
  const kernel::VirtualAddress user_addr = addr;
  if (g_page_size == 0) return kstd::unexpected(kernel::KernelError::NotInitialized);
  if (size > UINTPTR_MAX - user_addr.value ||
      user_addr.value + size > UINTPTR_MAX - (g_page_size - 1) ||
      size > SIZE_MAX - (g_page_size - 1)) {
    return kstd::unexpected(kernel::KernelError::ArithmeticOverflow);
  }
  if (const auto status = kernel::vmm::detail::check_user_range(as, user_addr, size)) {
    return kstd::unexpected(status);
  }

  const kernel::VirtualAddress page_start = user_addr.align_down(g_page_size);
  const kernel::VirtualAddress page_end = (user_addr + size).align_up(g_page_size);
  const size_t page_count = (page_end.value - page_start.value) / g_page_size;
  const size_t offset = user_addr.value - page_start.value;
  if (page_count > SIZE_MAX / sizeof(kernel::PhysicalAddress)) {
    return kstd::unexpected(kernel::KernelError::ArithmeticOverflow);
  }

  auto *phys_pages = static_cast<kernel::PhysicalAddress *>(KE_Malloc(page_count * sizeof(kernel::PhysicalAddress)));
  if (!phys_pages) {
    return kstd::unexpected(kernel::KernelError::OutOfMemory);
  }
  const auto unpin = [&](size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
      if (!HAL_PMM_UnpinFrame(phys_pages[i])) {
        KE_Print("KE_VMM_MapBorrowed: unpin failed for frame {}", phys_pages[i].value);
      }
    }
  };

  // Walk the source address space's page tables while it is active: check
  // each page for the access and pin its frame. The shared lock serializes
  // this lookup with every removal of a user page (FreePages, FreeRegion,
  // teardown hold it exclusively), as the PMM pin contract requires. The pin
  // then keeps each frame allocated until KE_VMM_UnmapBorrowed, even if the
  // source page is unmapped and freed meanwhile.
  kstd::error_code walk_status{};
  {
    kernel::SharedGuard guard(as.lock, true);
    const kernel::PhysicalAddress caller_root = HAL_VMM_GetCurrentTranslationRoot();
    const bool switch_to_source = as.translation_root && as.translation_root != caller_root;
    uintptr_t irq_state = 0;
    if (switch_to_source) {
      irq_state = HAL_CPU_SaveAndDisableInterrupts();
      HAL_VMM_SwitchAddressSpace(as.translation_root);
    }

    size_t pinned = 0;
    for (; pinned < page_count; ++pinned) {
      const auto page = page_start + pinned * g_page_size;
      if ((walk_status = kernel::vmm::detail::check_user_page(as, page, access))) break;
      const kernel::PhysicalAddress phys = HAL_VMM_GetPhysicalAddress(page).align_down(g_page_size);
      if (!phys || !HAL_PMM_PinFrame(phys)) {
        walk_status = kernel::KernelError::InvalidAddress;
        break;
      }
      phys_pages[pinned] = phys;
    }
    if (walk_status) unpin(pinned);

    if (switch_to_source) {
      HAL_VMM_SwitchAddressSpace(caller_root);
      HAL_CPU_RestoreInterrupts(irq_state);
    }
  }

  if (walk_status) {
    KE_Free(phys_pages);
    return kstd::unexpected(walk_status);
  }

  // Read access gets a read-only alias. On i386 without CR0.WP the kernel can
  // still write through it; the checks above are the real protection.
  const auto alias_flags = access == kernel::vmm::UserAccess::Write
                               ? kernel::vmm::ProtectFlags::READ | kernel::vmm::ProtectFlags::WRITE
                               : kernel::vmm::ProtectFlags::READ;
  kernel::vmm::AddressSpace &kernel_as = KE_VMM_GetKernelAddressSpace();
#if __STDC_HOSTED__
  if (kernel::vmm::test_hooks::before_borrowed_reserve)
    kernel::vmm::test_hooks::before_borrowed_reserve();
#endif
  auto kernel_region_result = kernel::vmm::detail::reserve_vad(kernel_as, page_count * g_page_size, alias_flags, true);
  if (!kernel_region_result) {
    unpin(page_count);
    KE_Free(phys_pages);
    return kstd::unexpected(kernel_region_result.error());
  }
  const kernel::VirtualAddress kernel_start = (*kernel_region_result)->start;
  auto *borrowed_vad = *kernel_region_result;
  borrowed_vad->borrowed_pointer = kernel_start + offset;
  borrowed_vad->borrowed_size = size;
  borrowed_vad->borrowed_source = &as;
  borrowed_vad->borrowed_root = as.translation_root;
  borrowed_vad->borrowed_asid = as.asid;
#if __STDC_HOSTED__
  if (kernel::vmm::test_hooks::before_borrowed_map)
    kernel::vmm::test_hooks::before_borrowed_map(borrowed_vad);
#endif
  bool ok = true;
  size_t mapped = 0;
  for (; mapped < page_count; ++mapped) {
    if (!HAL_VMM_MapPage(kernel_start + mapped * g_page_size, phys_pages[mapped], alias_flags)) {
      ok = false;
      break;
    }
    HAL_SMP_ShootdownTlb(kernel_start + mapped * g_page_size);
  }

  if (!ok) {
    for (size_t i = 0; i < page_count; ++i) {
      const auto page = kernel_start + i * g_page_size;
      if (i < mapped) {
        HAL_VMM_UnmapPage(page);
        HAL_SMP_ShootdownTlb(page);
      }
      // A frame stays pinned while an alias PTE to it may still exist.
      if (!HAL_VMM_GetPhysicalAddress(page) && !HAL_PMM_UnpinFrame(phys_pages[i])) {
        KE_Print("KE_VMM_MapBorrowed: unpin failed for frame {}", phys_pages[i].value);
      }
    }
    KE_Free(phys_pages);
    const auto cleanupStatus = release_borrowed_region(borrowed_vad);
    if (cleanupStatus) {
      KE_Print("KE_VMM_MapBorrowed: failed to release reserved region: {}",
               cleanupStatus.message());
    }
    return kstd::unexpected(cleanupStatus ? cleanupStatus : kstd::error_code(kernel::KernelError::DeviceError));
  }

  KE_Free(phys_pages);
  {
    kstd::unique_lock arena(kernel::memory::arena_mutex());
    borrowed_vad->kind = VadKind::BorrowedActive;
  }
  return kernel_start + offset;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VMM_UnmapBorrowed(kernel::VirtualAddress addr, size_t size, kernel::vmm::AddressSpace &as) noexcept {
  if (!addr || size == 0) {
    return kernel::KernelError::InvalidArgument;
  }
  const auto input = addr;
  if (g_page_size == 0) return kernel::KernelError::NotInitialized;
  if (size > UINTPTR_MAX - input.value || input.value + size > UINTPTR_MAX - (g_page_size - 1) ||
      size > SIZE_MAX - (g_page_size - 1)) {
    return kernel::KernelError::ArithmeticOverflow;
  }

  VirtualAddressDescriptor *vad;
  {
    kstd::unique_lock arena(kernel::memory::arena_mutex());
    vad = KE_VMM_GetKernelAddressSpace().vads.find(input);
    if (!vad || vad->kind == VadKind::Ordinary ||
        vad->kind == VadKind::BorrowedFree) return kernel::KernelError::NotFound;
    if (vad->kind != VadKind::BorrowedActive) return kernel::KernelError::InvalidState;
    if (vad->borrowed_pointer != input || vad->borrowed_source != &as ||
        vad->borrowed_root != as.translation_root ||
        vad->borrowed_asid != as.asid) return kernel::KernelError::InvalidAddress;
    if (vad->borrowed_size != size) return kernel::KernelError::InvalidSize;
    if (vad->start != input.align_down(g_page_size) ||
        vad->end != (input + size).align_up(g_page_size) ||
        !vad->start.is_aligned(g_page_size) || !vad->end.is_aligned(g_page_size)) {
      vad->kind = VadKind::BorrowedQuarantined;
    } else {
      vad->kind = VadKind::BorrowedUnmapping;
    }
  }
  if (vad->kind == VadKind::BorrowedQuarantined) {
    KE_Print("VMM borrowed release invariant: invalid recorded extent; quarantined");
    return kernel::KernelError::InvalidState;
  }
#if __STDC_HOSTED__
  if (kernel::vmm::test_hooks::after_borrowed_claim)
    kernel::vmm::test_hooks::after_borrowed_claim();
#endif
  bool unpin_failed = false;
  for (auto page = vad->start; page < vad->end; page += g_page_size) {
    // Alias PTEs live in the kernel half that every root shares.
    const kernel::PhysicalAddress frame = HAL_VMM_GetPhysicalAddress(page).align_down(g_page_size);
    HAL_VMM_UnmapPage(page);
    // Unmapping removes a translation other CPUs may still have cached, so
    // this one has to go out to all of them, not just the local TLB.
    HAL_SMP_ShootdownTlb(page);
    // Unpin only after the shootdown, so no CPU still translates to a frame
    // that the PMM may free. A PTE that did not go away keeps its pin.
    if (frame && !HAL_VMM_GetPhysicalAddress(page) && !HAL_PMM_UnpinFrame(frame)) {
      KE_Print("KE_VMM_UnmapBorrowed: unpin failed for frame {}", frame.value);
      unpin_failed = true;
    }
  }

  const auto status = release_borrowed_region(vad);
  if (status) return status;
  return unpin_failed ? kstd::error_code(kernel::KernelError::DeviceError) : kstd::error_code{};
}