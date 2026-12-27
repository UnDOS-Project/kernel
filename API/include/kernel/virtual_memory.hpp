#pragma once

#include <kernel/__core.hpp>
#include <kernel/kerror.hpp>
#include <kernel/fwd/KObjectPtr.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/memory/page_fault.hpp>
#include <kernel/memory/protect.hpp>
#include <kernel/memory/vad.hpp>
#include <kernel/rw_mutex.hpp>
#include <utility.hpp>
#include <expected.hpp>

namespace kernel {
struct KMemoryBackingObject;
}// namespace kernel

namespace kernel::vmm {
/**
 * @brief Platform-agnostic representation of a virtual address space.
 *
 * This structure is designed to be cross-platform (i386, ARM, MIPS, RISC-V, PPC):
 * - i386: translation_root = CR3 physical address, asid = unused (or PCID).
 * - ARM: translation_root = TTBR0 physical address, asid = ASID from CONTEXTIDR or TTBR.
 * - MIPS: translation_root = Page Table base, asid = ASID.
 * - RISC-V: translation_root = PPN from satp, asid = ASID from satp.
 * - PPC: translation_root = SDR1 or Segment Table base, asid = LPID/ASID.
 */
struct AddressSpace {
  VadTree vads;
  PhysicalAddress translation_root = PhysicalAddress::Invalid;// Architecture-specific root (e.g., CR3, TTBR, satp)
  uint32_t asid = 0;                                          // Address Space Identifier (if supported by arch)
  uint32_t owner_pid = 0;                                     // Nonzero for process-owned user address spaces
  VirtualAddress current_base = VirtualAddress::Invalid;
  VirtualAddress limit = VirtualAddress::Invalid;
  // Guards `vads` and the page tables of a user address space: exclusive to
  // change them, shared to rely on them (user copies, page faults). Order:
  // lock, then the arena mutex, then spinlocks. Never fault while holding it
  // exclusively. The kernel address space uses the arena mutex instead.
  RwMutex lock;
};

/** Access a kernel path needs to a user range. Other values are rejected. */
enum class UserAccess : uint8_t {
  Read = 0,
  Write = 1,
};
}// namespace kernel::vmm

namespace kernel {
using VmmRegionResult = kstd::expected<VirtualAddress, kstd::error_code>;
using VmmBackingObjectMapResult = kstd::expected<vmm::VirtualAddressDescriptor *, kstd::error_code>;
using VmmDirectBackingResult = kstd::expected<KObjectPtr<KMemoryBackingObject>, kstd::error_code>;
}// namespace kernel

/**
 * @ingroup VMM
 * @brief Method KE_Malloc
 *
 */
UNDOS_KERNEL_PUBLIC_V1API([[nodiscard]] void *, KE_Malloc, size_t size);

/**
 * @ingroup VMM
 * @brief Method KE_Free
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(void, KE_Free, void *ptr);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_AllocateRegion
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::VmmRegionResult,
    KE_VMM_AllocateRegion,
    kernel::vmm::AddressSpace &as, size_t size, kernel::vmm::ProtectFlags flags);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_FreeRegion
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_VMM_FreeRegion,
    kernel::vmm::AddressSpace &as, kernel::VirtualAddress addr);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_MapBackingObject
 *
 * Reserves a range of address space in `as` and creates a VAD mapping the
 * given backing object into it. Returns the created VAD or the reason the
 * mapping could not be reserved.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::VmmBackingObjectMapResult,
    KE_VMM_MapBackingObject,
    kernel::vmm::AddressSpace &as, const kernel::KObjectPtr<kernel::KMemoryBackingObject> &backing,
    size_t size, kernel::vmm::ProtectFlags flags);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_AllocateUserData
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::VmmRegionResult,
    KE_VMM_AllocateUserData,
    kernel::vmm::AddressSpace &as, size_t size);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_AllocateUserProcess
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::VmmRegionResult,
    KE_VMM_AllocateUserProcess,
    kernel::vmm::AddressSpace &as, size_t size);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_MapPhysical
 * @note If @p as is not the active address space, the call switches to its
 *       root with interrupts off, maps the page, and switches back. An address
 *       space without a root returns InvalidState.
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_VMM_MapPhysical,
    kernel::vmm::AddressSpace &as, kernel::VirtualAddress virt, kernel::PhysicalAddress phys, kernel::vmm::ProtectFlags flags);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_GetKernelAddressSpace
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::vmm::AddressSpace &,
    KE_VMM_GetKernelAddressSpace);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_CreateDirectBacking
 *
 * Creates a KMemoryBackingObject for memory that is already mapped and
 * resident at a fixed virtual address (e.g. a hardware MMIO window mapped
 * via KE_VMM_MapPhysical), rather than demand-paged. Used by drivers (e.g.
 * gfx_vga) that need to expose such memory through a KSurface.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::VmmDirectBackingResult,
    KE_VMM_CreateDirectBacking,
    kernel::VirtualAddress directAddress, size_t size);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_MapBorrowed
 *
 * Maps `size` bytes starting at user address `addr` (as seen from the user
 * address space `as`) into the kernel's address space, so kernel code can read
 * (UserAccess::Read) or write (UserAccess::Write) that user memory. Returns the
 * kernel-mapped virtual address or the reason mapping failed. Callers must
 * release the mapping with KE_VMM_UnmapBorrowed once done.
 *
 * Checks, all done before the alias exists, in one walk with `as.lock` held
 * shared and `as` active:
 * - `as` is not the kernel address space and `access` is Read or Write
 *   (else InvalidArgument);
 * - the range does not wrap (ArithmeticOverflow) and ends at or below
 *   `as.limit`; a limit of 0 or Invalid fails (InvalidAddress);
 * - for each page: a covering VAD, if any, is Ordinary with USER and READ
 *   (Read) or WRITE (Write); the page entry is present with USER, and with
 *   WRITE for Write (InvalidAddress);
 * - each source frame is pinned with HAL_PMM_PinFrame. A frame that the PMM
 *   cannot pin (unmanaged, permanent, free, retiring) fails with
 *   InvalidAddress.
 * The pin keeps every frame allocated until KE_VMM_UnmapBorrowed, also if the
 * user frees the range meanwhile; the user then sees no later writes. The
 * alias is READ for Read and READ|WRITE for Write. User data stays shared:
 * IN data can change while the kernel reads it.
 *
 * The caller owns exactly one synchronous release with the exact returned
 * virtual address, requested byte length, and original AddressSpace identity.
 * The source address space must stay alive through release. Do not retain or
 * release the address after successful unmap. Stale raw releases after
 * same-address reuse are unsupported caller misuse. Do not call from hardware
 * IRQ context; contended arena work requires a schedulable current thread.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::VmmRegionResult,
    KE_VMM_MapBorrowed,
    kernel::VirtualAddress addr, size_t size, kernel::vmm::AddressSpace &as, kernel::vmm::UserAccess access);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_UnmapBorrowed
 *
 * Reverses KE_VMM_MapBorrowed: unmaps the kernel-side pages backing `addr`,
 * shoots down their TLB entries, then unpins the source frames, and returns
 * the reserved extent to borrowed-alias reuse only after every translation is
 * absent. Failed cleanup is diagnosed and quarantined; a quarantined extent
 * keeps its pins (the frames leak, but are never reused). An unpin failure is
 * logged and returns DeviceError.
 * Validates the exact live alias before changing PTEs and claims its release
 * exclusively. The address becomes invalid after success. No generation-token
 * protection is provided against a duplicate after successful release/reuse.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_VMM_UnmapBorrowed,
    kernel::VirtualAddress addr, size_t size, kernel::vmm::AddressSpace &as);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_CopyFromUser
 *
 * Copies `size` bytes from `userSrc` (as seen from `as`) into kernel memory at
 * `dst`. The range must end at or below `as.limit` (0 or Invalid fails).
 * When `as` is the active address space the copy is direct: every page is
 * checked against its VAD (Ordinary, USER + READ) and must be present with
 * USER, so the copy never faults. Otherwise it uses KE_VMM_MapBorrowed with
 * UserAccess::Read, which applies the same checks. Not for IRQ context.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_VMM_CopyFromUser,
    kernel::vmm::AddressSpace &as, void *dst, const void *userSrc, size_t size);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_CopyToUser
 *
 * Copies `size` bytes from kernel memory at `src` to `userDst` in `as`. The
 * direct path requires USER + WRITE in the VAD and in the page entry; the
 * kernel checks this itself because ring 0 may ignore write protection
 * (i386). Each page goes through one preparation hook first, the single place
 * where copy-on-write / demand paging will make it private and writable.
 * The range must end at or below `as.limit`. When `as` is not active, it uses
 * KE_VMM_MapBorrowed with UserAccess::Write, which applies the same checks.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_VMM_CopyToUser,
    kernel::vmm::AddressSpace &as, void *userDst, const void *src, size_t size);

UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_VMM_HandlePagefault,
    const kernel::PageFaultInfo &info);

/**
 * @ingroup VMM
 * @brief Method KE_VMM_HandleUserFault
 *
 * Called by the HAL for a non-paging CPU exception (e.g. a protection fault)
 * raised in user mode. Logs the fault with the owning process and ends that
 * process; does not return. Without an owning process it panics.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_VMM_HandleUserFault,
    const char *exception, uint32_t errorCode, kernel::VirtualAddress ip, kernel::VirtualAddress sp);
