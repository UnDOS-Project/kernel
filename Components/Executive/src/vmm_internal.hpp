#pragma once

#include "stdkrn.hpp"

#include <kernel/mm/vmm.hpp>

namespace kernel::vmm::detail {

using BorrowedFreeTree =
    adt::AvlTree<VirtualAddressDescriptor, &VirtualAddressDescriptor::free_node>;

bool is_user_as(const AddressSpace &as) noexcept;
BorrowedFreeTree &borrowed_free_tree() noexcept;

kstd::expected<VirtualAddressDescriptor *, kstd::error_code>
reserve_vad(AddressSpace &as, size_t size, ProtectFlags flags,
            bool borrowed = false) noexcept;

void destroy_vads(VirtualAddressDescriptor *retired) noexcept;

// Rejects a null, empty or wrapping user range, and a range that ends above
// as.limit. A limit of 0 or Invalid means "no user range" and fails.
kstd::error_code check_user_range(const AddressSpace &as, VirtualAddress user, size_t size) noexcept;

// Checks one user page for `access`: a covering VAD, if any, must be Ordinary
// with USER and READ/WRITE; the page entry must be present with USER, and
// with WRITE for a write. Precondition: as.lock held (shared or exclusive)
// and `as` is the active address space.
kstd::error_code check_user_page(AddressSpace &as, VirtualAddress page, UserAccess access) noexcept;

// Unmaps the pages of a Shared `vad` and removes `vad` from `as`.
// Precondition: as.lock held exclusively (and the arena mutex for the kernel
// address space). The caller destroys `vad` after it drops the locks.
void free_region_locked(AddressSpace &as, VirtualAddressDescriptor *vad) noexcept;

} // namespace kernel::vmm::detail