
#pragma once

#include <expected.hpp>
#include <kernel/__core.hpp>
#include <kernel/kerror.hpp>
#include <kernel/common/DoubleList.hpp>
#include <kernel/device.hpp>
#include <kernel/fwd/KDevicePtr.hpp>

namespace kernel {
// The kind of hardware resource a descriptor refers to. Mirrors the classic
// NT CM_RESOURCE_TYPE set (Port / Memory / Interrupt / Dma).
enum class ResourceType : uint8_t {
  Null = 0,
  Port,     // I/O port range
  Memory,   // memory-mapped range
  Interrupt,// IRQ line / vector
  Dma,      // DMA channel
};

// Sharing disposition of a resource. Two descriptors of the same type that
// overlap only conflict when at least one is not Shared.
enum class ResourceShare : uint8_t {
  DeviceExclusive = 0,
  Shared,
};

// Whether a descriptor is a hard requirement or one of several acceptable
// choices. Fixed reserves exactly `start`. Preferred (or Fixed) starts a new
// requirement; the Alternative descriptors following it are other ways to
// satisfy the same requirement. Non-Fixed descriptors are searched over
// [start,end] at `alignment` by the arbiter.
enum class ResourceOption : uint8_t {
  Preferred = 0,
  Alternative,
  Fixed,
};

// Port decode flags (IoResourceDescriptor::flags, copied to
// CmPartialResourceDescriptor::flags). No flag means the device decodes the
// full address and conflicts only with exact overlaps.
namespace resource_flags {
// The device decodes only address bits 9:0 (ISA 10-bit decode). It also
// responds at every alias start + n * 0x400.
constexpr uint16_t kPortDecode10Bit = 0x0001;
// The device positively decodes the range (PCI BAR). It claims the cycle
// before the ISA bridge, so ISA 10-bit aliases do not reach it.
constexpr uint16_t kPortPositiveDecode = 0x0002;
}// namespace resource_flags

// A single resource requirement (IO_RESOURCE_DESCRIPTOR). The range is kept as
// a flat [start,end] window so the fixed-reservation math is trivial while a
// future arbiter can still treat it as a [min,max] allocation window.
struct IoResourceDescriptor : common::Link<IoResourceDescriptor> {
  ResourceType type = ResourceType::Null;
  ResourceShare share = ResourceShare::DeviceExclusive;
  ResourceOption option = ResourceOption::Fixed;
  uint16_t flags = 0; // resource_flags
  uint32_t start = 0; // io/irq/dma base for Fixed; range min otherwise
  uint32_t end = 0;   // range max (== start for Fixed)
  uint32_t length = 0;// ports/bytes (1 for irq/dma)
  uint32_t alignment = 1;
};

// One acceptable configuration (IO_RESOURCE_LIST): a set of descriptors that
// must all be satisfied together.
struct IoResourceList : common::Link<IoResourceList> {
  common::DoubleList<IoResourceDescriptor> descriptors;
};

// All alternative configurations for a device, in priority order
// (IO_RESOURCE_REQUIREMENTS_LIST).
struct IoResourceRequirementsList {
  DeviceType interfaceType{device_type::Unknown};
  common::DoubleList<IoResourceList> alternatives;
};

using KResourceListResult = kstd::expected<IoResourceList *, kstd::error_code>;
using KResourceRequirementsResult = kstd::expected<IoResourceRequirementsList *, kstd::error_code>;

// A single granted resource (CM_PARTIAL_RESOURCE_DESCRIPTOR).
struct CmPartialResourceDescriptor : common::Link<CmPartialResourceDescriptor> {
  ResourceType type = ResourceType::Null;
  ResourceShare share = ResourceShare::DeviceExclusive;
  uint16_t flags = 0;
  uint32_t start = 0;          // granted io/irq/dma value (bus-relative, raw)
  uint32_t length = 0;         // span (1 for irq/dma)
  uint32_t translatedStart = 0;// CPU-visible value (== start for the global arbiter)
};

// The full grant handed back to a device (CM_RESOURCE_LIST).
struct CmResourceList {
  common::DoubleList<CmPartialResourceDescriptor> descriptors;
};

// Per-bus arbiter interface. A bus driver may supply one (KDeviceBus::arbiter)
// for its own address domain and translation rules (CardBus, PCI bridges, SGI
// GIO/EISA, VAX UNIBUS/Q-bus...). Not consulted yet: the global arbiter is used.
struct KResourceArbiter {
  kstd::error_code (*Assign)(const KDevicePtr<KDevice> &device, const IoResourceList &alt,
                             const common::DoubleList<CmPartialResourceDescriptor> &reserved, CmResourceList &out);
};

}// namespace kernel

// region Builders
/**
 * @ingroup RES
 * @brief Method KE_RES_CreateRequirementsList
 * 
 * Allocate an empty requirements list, or return an allocation error.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KResourceRequirementsResult,
    KE_RES_CreateRequirementsList,
    kernel::DeviceType interfaceType);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddAlternative
 * 
 * Append a new (empty) alternative configuration to a requirements list.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KResourceListResult,
    KE_RES_AddAlternative,
    kernel::IoResourceRequirementsList *list);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddPort
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddPort,
    kernel::IoResourceList *alt, uint32_t start, uint32_t length, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddInterrupt
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddInterrupt,
    kernel::IoResourceList *alt, uint32_t vector, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddMemory
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddMemory,
    kernel::IoResourceList *alt, uint32_t start, uint32_t length, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddDma
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddDma,
    kernel::IoResourceList *alt, uint32_t channel, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddPortRange
 *
 * Request `length` ports anywhere in [min,max], aligned to `alignment`.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddPortRange,
    kernel::IoResourceList *alt, uint32_t min, uint32_t max, uint32_t length, uint32_t alignment, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddMemoryRange
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddMemoryRange,
    kernel::IoResourceList *alt, uint32_t min, uint32_t max, uint32_t length, uint32_t alignment, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddInterruptRange
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddInterruptRange,
    kernel::IoResourceList *alt, uint32_t minIrq, uint32_t maxIrq, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_AddDmaRange
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AddDmaRange,
    kernel::IoResourceList *alt, uint32_t minChannel, uint32_t maxChannel, kernel::ResourceOption option, kernel::ResourceShare share);

/**
 * @ingroup RES
 * @brief Method KE_RES_SetLastDescriptorFlags
 *
 * OR `flags` (kernel::resource_flags) into the descriptor that the last
 * KE_RES_Add* call appended to `alt`. Returns InvalidArgument if `alt` is
 * null or empty.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_SetLastDescriptorFlags,
    kernel::IoResourceList *alt, uint16_t flags);

/**
 * @ingroup RES
 * @brief Method KE_RES_FreeRequirementsList
 *
 * Free a requirements list and every node it owns. Safe to call with null.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_RES_FreeRequirementsList,
    kernel::IoResourceRequirementsList *list);
// endregion

// region Assignment / lookup
/**
 * @ingroup RES
 * @brief Method KE_RES_AssignResources
 * 
 * Reserve the device's resources. A null requirements list succeeds with an
 * empty grant. Returns ResourceConflict (reserving nothing) if any fixed
 * range conflicts with an already-reserved range.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_RES_AssignResources,
    const kernel::KDevicePtr<kernel::KDevice> &device, kernel::IoResourceRequirementsList *requirements);

/**
 * @ingroup RES
 * @brief Method KE_RES_GetAssignedResources
 * 
 */
UNDOS_KERNEL_PUBLIC_V1API(
    const kernel::CmResourceList *,
    KE_RES_GetAssignedResources,
    const kernel::KDevicePtr<kernel::KDevice> &device);

/**
 * @ingroup RES
 * @brief Method KE_RES_FindAssigned
 * 
 * Return the index-th granted descriptor of the given type, or null.
 * Lifetime: the pointer (like KE_RES_GetAssignedResources') points into the
 * registry and stays valid only while the grant can't be released, i.e. from
 * inside that device's own PnP callbacks (StartDevice/ApplyChildResources)
 * or while holding an acquisition of it; removal releases grants only after
 * the drain. Anywhere else, use KE_RES_CopyAssigned.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    const kernel::CmPartialResourceDescriptor *,
    KE_RES_FindAssigned,
    const kernel::KDevicePtr<kernel::KDevice> &device, kernel::ResourceType type, size_t index);

/**
 * @ingroup RES
 * @brief Method KE_RES_CopyAssigned
 *
 * Copies the index-th granted descriptor of the given type into out, under
 * the registry lock. Returns false if there is none. Safe on any thread.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    bool,
    KE_RES_CopyAssigned,
    const kernel::KDevicePtr<kernel::KDevice> &device, kernel::ResourceType type, size_t index, kernel::CmPartialResourceDescriptor &out);

/**
 * @ingroup RES
 * @brief Method KE_RES_ReleaseResources
 * 
 * Release a device's grant, freeing its reserved ranges.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_RES_ReleaseResources,
    const kernel::KDevicePtr<kernel::KDevice> &device);
// endregion

namespace kernel::resource {
// True when [start, start + length) is inside one granted descriptor of
// `type` on `device`. Use it before a legacy probe: a driver may only access
// ranges that PnP granted to its PDO. Safe on any thread (KE_RES_CopyAssigned).
inline bool IsAssignedRange(const KDevicePtr<KDevice> &device, ResourceType type, uint32_t start, uint32_t length) {
  if (!device || length == 0) return false;
  const uint64_t end = uint64_t{start} + length;
  CmPartialResourceDescriptor granted{};
  for (size_t index = 0; KE_RES_CopyAssigned(device, type, index, granted); ++index) {
    if (start >= granted.start && end <= uint64_t{granted.start} + granted.length) return true;
  }
  return false;
}
}// namespace kernel::resource
