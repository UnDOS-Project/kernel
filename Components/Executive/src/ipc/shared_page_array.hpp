#pragma once

#include <mutex.hpp>
#include <expected.hpp>

#include <kernel/kerror.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::ipc {

template<typename Backing, typename Allocate, typename Initialize, typename Free>
kstd::expected<PhysicalAddress, kstd::error_code> get_or_allocate_shared_page(
    Backing &backing, size_t index, Allocate &&allocate,
    Initialize &&initialize, Free &&free) noexcept {
  if (!backing.pages || index >= backing.pageCount)
    return kstd::unexpected(KernelError::InvalidArgument);

  PhysicalAddress page;
  {
    kstd::unique_lock lock(backing.pagesLock);
    page = backing.pages[index];
  }
  if (page) return page;

  const PhysicalAddress candidate = allocate();
  if (!candidate) return kstd::unexpected(KernelError::OutOfMemory);
  if (!initialize(candidate)) {
    free(candidate);
    return kstd::unexpected(KernelError::DeviceError);
  }

  bool installed = false;
  {
    kstd::unique_lock lock(backing.pagesLock);
    if (!backing.pages[index]) {
      backing.pages[index] = candidate;
      page = candidate;
      installed = true;
    } else {
      page = backing.pages[index];
    }
  }
  if (!installed) free(candidate);
  return page;
}

} // namespace kernel::ipc