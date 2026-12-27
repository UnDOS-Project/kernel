#include <kernel/mm/vmm.hpp>
#include "stdkrn.hpp"

#include <kernel/hal_interface.hpp>
#include <kernel/object_manager.hpp>

#include "memory/Allocator.hpp"
#include "vmm_internal.hpp"

extern uint32_t g_page_size;

namespace kernel::vmm::detail {

// Reserve a bare VAD; borrowed aliases first reuse unmapped alias ranges.
// Other reservations, or cache misses, advance the page-aligned bump pointer.
// Callers are responsible for setting vad->backing (if any).
kstd::expected<VirtualAddressDescriptor *, kstd::error_code>
reserve_vad(AddressSpace &as, size_t size, ProtectFlags flags,
            bool borrowed) noexcept {
  if (as.current_base == 0) {
    return kstd::unexpected(KernelError::NotInitialized);
  }
  if (size == 0) return kstd::unexpected(KernelError::InvalidSize);
  if (size > SIZE_MAX - (g_page_size - 1)) return kstd::unexpected(KernelError::ArithmeticOverflow);

  const size_t aligned_size = (size + g_page_size - 1) & ~(g_page_size - 1);

  if (!borrowed &&
      (as.current_base > as.limit || aligned_size > as.limit.value - as.current_base.value)) {
    return kstd::unexpected(KernelError::AddressSpaceExhausted);
  }

  if (auto vad = KE_CreateObject<VirtualAddressDescriptor>()) {
    ExclusiveGuard guard(as.lock, is_user_as(as));
    kstd::unique_lock arena(memory::arena_mutex(), kstd::defer_lock);
    if (&as == &KE_VMM_GetKernelAddressSpace()) arena.lock();
    VirtualAddress addr{};
    if (borrowed) {
      VirtualAddressDescriptor *free = nullptr;
      borrowed_free_tree().each([&](VirtualAddressDescriptor *range) {
        if (!free &&
            range->end.value - range->start.value >= aligned_size &&
            range->start <= as.limit &&
            aligned_size <= as.limit.value - range->start.value)
          free = range;
      });
      if (free) {
        addr = free->start;
        borrowed_free_tree().remove(free);
        if (free->end.value - addr.value == aligned_size) {
          free->kind = VadKind::BorrowedPreparing;
          free->flags = flags;
          // Return the unused preallocated descriptor outside the arena.
          arena.unlock();
          return free;
        }
        as.vads.remove(free);
        free->start += aligned_size;
        as.vads.insert(*free);
        borrowed_free_tree().insert(*free);
      }
    }
    if (!addr) {
      // Metadata allocation can grow the slab heap and advance this address space.
      if (as.current_base > as.limit || aligned_size > as.limit.value - as.current_base.value) {
        return kstd::unexpected(KernelError::AddressSpaceExhausted);
      }
      addr = as.current_base;
      as.current_base += aligned_size;
    }
    vad.value()->start = addr;
    vad.value()->end = addr + size;
    vad.value()->flags = flags;
    vad.value()->kind = borrowed ? VadKind::BorrowedPreparing : VadKind::Ordinary;

    auto *rawvad = vad->release();
    as.vads.insert(*rawvad);
    return rawvad;
  } else {
    return kstd::unexpected(vad.error());
  }
}

} // namespace kernel::vmm::detail

UNDOS_KERNEL_API_DEF kernel::VmmRegionResult
KE_VMM_AllocateRegion(kernel::vmm::AddressSpace &as, size_t size, kernel::vmm::ProtectFlags flags) noexcept {
  auto vad = kernel::vmm::detail::reserve_vad(as, size, flags);
  if (!vad) return kstd::unexpected(vad.error());
  return (*vad)->start;
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::vmm::VirtualAddressDescriptor *, kstd::error_code>
KE_VMM_MapBackingObject(kernel::vmm::AddressSpace &as, const kernel::KObjectPtr<kernel::KMemoryBackingObject> &backing, size_t size, kernel::vmm::ProtectFlags flags) noexcept {
  if (!backing) return kstd::unexpected(kernel::KernelError::InvalidArgument);
  auto vad = kernel::vmm::detail::reserve_vad(as, size, flags);
  if (!vad) return kstd::unexpected(vad.error());
  (*vad)->backing = backing;
  if (backing->kind == kernel::KMemoryBackingObject::Kind::Shared)
    backing->mappings.fetch_add(1, kstd::memory_order_relaxed);
  return *vad;
}

void kernel::vmm::detail::free_region_locked(kernel::vmm::AddressSpace &as,
                                             kernel::vmm::VirtualAddressDescriptor *vad) noexcept {
  const bool shared = vad->backing &&
                      vad->backing->kind == kernel::KMemoryBackingObject::Kind::Shared;
  if (shared) {
    const kernel::PhysicalAddress caller_root = HAL_VMM_GetCurrentTranslationRoot();
    const bool switch_as = as.translation_root != caller_root;
    uintptr_t irq_state = 0;
    if (switch_as) {
      irq_state = HAL_CPU_SaveAndDisableInterrupts();
      HAL_VMM_SwitchAddressSpace(as.translation_root);
    }
    for (auto page = vad->start; page < vad->end; page += g_page_size) {
      if (HAL_VMM_GetPhysicalAddress(page)) {
        HAL_VMM_UnmapPage(page);
        HAL_SMP_ShootdownTlb(page);
      }
    }
    if (switch_as) {
      HAL_VMM_SwitchAddressSpace(caller_root);
      HAL_CPU_RestoreInterrupts(irq_state);
    }
    vad->backing->mappings.fetch_sub(1, kstd::memory_order_relaxed);
  }
  as.vads.remove(vad);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VMM_FreeRegion(kernel::vmm::AddressSpace &as, kernel::VirtualAddress addr) noexcept {
  kernel::vmm::VirtualAddressDescriptor *vad = nullptr;
  {
    kernel::ExclusiveGuard guard(as.lock, kernel::vmm::detail::is_user_as(as));
    kstd::unique_lock arena(kernel::memory::arena_mutex(), kstd::defer_lock);
    if (&as == &KE_VMM_GetKernelAddressSpace()) arena.lock();
    vad = as.vads.find(addr);
    if (vad && vad->kind != kernel::vmm::VadKind::Ordinary) return kernel::KernelError::InvalidState;
    if (vad) kernel::vmm::detail::free_region_locked(as, vad);
  }
  if (vad) {
    // Explicitly run the destructor to release the VAD's KObjectPtr<KMemoryBackingObject>
    // reference before returning the raw storage to the allocator.
    vad->~VirtualAddressDescriptor();
    KE_Free(vad);
    return {};
  }
  return kernel::KernelError::NotFound;
}

namespace {

// Creates and registers a fresh anonymous BackingObject sized to `size`
// under \\Memory, giving each segment a uniquely named, inspectable object.
kstd::expected<kernel::KObjectPtr<kernel::KMemoryBackingObject>, kstd::error_code>
create_anonymous_backing(size_t size, const char *prefix) noexcept {
  static uint32_t next_id = 0;
  kstd::static_string<64> name;
  kstd::format(name, "{}{}", prefix, next_id++);

  auto backing = kernel::CreateKObject<kernel::KMemoryBackingObject>(name);
  if (!backing) return kstd::unexpected(backing.error());

  backing.value()->kind = kernel::KMemoryBackingObject::Kind::Anonymous;
  backing.value()->size = size;
  const auto status = KE_OB_InsertObject(KE_OB_GetMemoryDirectory(), *backing);
  if (status) return kstd::unexpected(status);
  return *backing;
}

kstd::expected<kernel::VirtualAddress, kstd::error_code> allocate_user_backed_region(
    kernel::vmm::AddressSpace &as, size_t size, const char *name,
    kernel::vmm::ProtectFlags flags, const char *operation) noexcept {
  const auto backing = create_anonymous_backing(size, name);
  if (!backing) return kstd::unexpected(backing.error());

  auto vad = KE_VMM_MapBackingObject(as, *backing, size, flags);
  if (!vad) {
    if (const auto cleanupStatus = KE_OB_RemoveObject(KE_OB_GetMemoryDirectory(), *backing)) {
      KE_Print("{}: failed to remove backing object: {}", operation, cleanupStatus.message());
    }
    return kstd::unexpected(vad.error());
  }
  return (*vad)->start;
}

} // namespace

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KObjectPtr<kernel::KMemoryBackingObject>, kstd::error_code>
KE_VMM_CreateDirectBacking(kernel::VirtualAddress directAddress, size_t size) noexcept {
  static uint32_t next_id = 0;
  kstd::static_string<64> name;
  kstd::format(name, "DirectBacking{}", next_id++);

  auto backing = kernel::CreateKObject<kernel::KMemoryBackingObject>(name);
  if (!backing) return kstd::unexpected(backing.error());

  backing.value()->kind = kernel::KMemoryBackingObject::Kind::Anonymous;
  backing.value()->size = size;
  backing.value()->directAddress = directAddress;
  if (const auto status = KE_OB_InsertObject(KE_OB_GetMemoryDirectory(), *backing))
    return kstd::unexpected(status);
  return *backing;
}

UNDOS_KERNEL_API_DEF kernel::VmmRegionResult KE_VMM_AllocateUserData(kernel::vmm::AddressSpace &as, size_t size) noexcept {
  return allocate_user_backed_region(as, size, "UserData",
                                     kernel::vmm::ProtectFlags::READ | kernel::vmm::ProtectFlags::WRITE | kernel::vmm::ProtectFlags::USER,
                                     "KE_VMM_AllocateUserData");
}

UNDOS_KERNEL_API_DEF kernel::VmmRegionResult KE_VMM_AllocateUserProcess(kernel::vmm::AddressSpace &as, size_t size) noexcept {
  return allocate_user_backed_region(as, size, "UserProcess",
                                     kernel::vmm::ProtectFlags::READ | kernel::vmm::ProtectFlags::EXECUTE | kernel::vmm::ProtectFlags::USER,
                                     "KE_VMM_AllocateUserProcess");
}