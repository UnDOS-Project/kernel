#include <kernel/mm/vmm.hpp>
#include "stdkrn.hpp"

#include <kernel/hal_interface.hpp>

#include "vmm_internal.hpp"

extern uint32_t g_page_size;

namespace {

using kernel::vmm::UserAccess;
using kernel::vmm::VadKind;

// The single per-page preparation step of a user access, called with as.lock
// held. Today it only requires the page to be present and to grant the access
// in hardware, so the copy can never fault. Copy-on-write (make a shared page
// private and writable) and demand paging belong here later; changing the
// page tables needs the lock exclusively, so that code must report "retry
// exclusive" and the caller re-takes the lock, re-checks the page and fixes
// it. Callers do not change.
kstd::error_code prepare_user_page(kernel::vmm::AddressSpace &as, kernel::VirtualAddress page, bool write) noexcept {
  (void) as;
  auto present = kernel::vmm::ProtectFlags::NONE;
  if (!HAL_VMM_QueryPage(page, &present)) return kernel::KernelError::InvalidAddress;
  if (!kernel::vmm::has_flag(present, kernel::vmm::ProtectFlags::USER)) return kernel::KernelError::InvalidAddress;
  if (write && !kernel::vmm::has_flag(present, kernel::vmm::ProtectFlags::WRITE)) return kernel::KernelError::InvalidAddress;
  return {};
}

kstd::error_code copy_user(kernel::vmm::AddressSpace &as, uintptr_t user, uint8_t *kernel_ptr,
                           size_t size, bool write) noexcept {
  if (size == 0) return {};
  if (g_page_size == 0) return kernel::KernelError::NotInitialized;
  if (const auto status = kernel::vmm::detail::check_user_range(as, kernel::VirtualAddress(user), size))
    return status;
  const auto access = write ? UserAccess::Write : UserAccess::Read;

  if (!as.translation_root || as.translation_root != HAL_VMM_GetCurrentTranslationRoot()) {
    // Not the active address space: its pages are not visible here, so go
    // through a temporary borrowed alias. KE_VMM_MapBorrowed applies the
    // same checks as the direct path below.
    const auto mapped = KE_VMM_MapBorrowed(kernel::VirtualAddress(user), size, as, access);
    if (!mapped) return mapped.error();
    if (write) __builtin_memcpy(mapped->as_ptr(), kernel_ptr, size);
    else __builtin_memcpy(kernel_ptr, mapped->as_ptr(), size);
    return KE_VMM_UnmapBorrowed(*mapped, size, as);
  }

  // The shared lock keeps every VAD and page entry of `as` in place for the
  // whole copy, on any CPU, so a checked page cannot be unmapped before it is
  // copied. Interrupts stay enabled.
  kernel::SharedGuard guard(as.lock, kernel::vmm::detail::is_user_as(as));
  while (size) {
    const kernel::VirtualAddress page = kernel::VirtualAddress(user).align_down(g_page_size);
    const size_t room = page.value + g_page_size - user;
    const size_t chunk = size < room ? size : room;
    if (const auto status = kernel::vmm::detail::check_user_page(as, page, access)) return status;
    if (write) __builtin_memcpy(reinterpret_cast<void *>(user), kernel_ptr, chunk);
    else __builtin_memcpy(kernel_ptr, reinterpret_cast<const void *>(user), chunk);
    user += chunk;
    kernel_ptr += chunk;
    size -= chunk;
  }
  return {};
}

} // namespace

namespace kernel::vmm::detail {

kstd::error_code check_user_range(const AddressSpace &as, VirtualAddress user, size_t size) noexcept {
  if (!user) return KernelError::InvalidAddress;
  if (size == 0) return KernelError::InvalidArgument;
  if (size > UINTPTR_MAX - user.value) return KernelError::ArithmeticOverflow;
  if (!as.limit || as.limit.value == VirtualAddress::Invalid ||
      user.value + size > as.limit.value) return KernelError::InvalidAddress;
  return {};
}

// Portable permission check against the kernel's own record of the range.
// Pages no VAD describes are judged by their page entry alone.
kstd::error_code check_user_page(AddressSpace &as, VirtualAddress page, UserAccess access) noexcept {
  const bool write = access == UserAccess::Write;
  if (const auto *vad = as.vads.find(page)) {
    if (vad->kind != VadKind::Ordinary) return KernelError::InvalidAddress;
    const auto need = ProtectFlags::USER | (write ? ProtectFlags::WRITE : ProtectFlags::READ);
    if (!has_flag(vad->flags, need)) return KernelError::InvalidAddress;
  }
  return prepare_user_page(as, page, write);
}

} // namespace kernel::vmm::detail

UNDOS_KERNEL_API_DEF kstd::error_code KE_VMM_CopyFromUser(kernel::vmm::AddressSpace &as, void *dst, const void *userSrc, size_t size) noexcept {
  if (!dst && size) return kernel::KernelError::InvalidArgument;
  return copy_user(as, reinterpret_cast<uintptr_t>(userSrc), static_cast<uint8_t *>(dst), size, false);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VMM_CopyToUser(kernel::vmm::AddressSpace &as, void *userDst, const void *src, size_t size) noexcept {
  if (!src && size) return kernel::KernelError::InvalidArgument;
  return copy_user(as, reinterpret_cast<uintptr_t>(userDst), const_cast<uint8_t *>(static_cast<const uint8_t *>(src)), size, true);
}