
#pragma once

#include <kernel/__core.hpp>
#include <expected.hpp>
#include <kernel/cfunc.hpp>
#include <kernel/kerror.hpp>
#include <kernel/common/DoubleList.hpp>
#include <kernel/fwd/KObjectPtr.hpp>
#include <kernel/io.hpp>

namespace kernel {
using KDmaAdapterResult = kstd::expected<kernel::DmaOperation *, kstd::error_code>;
using KPhysicalAddressResult = kstd::expected<kernel::PhysicalAddress, kstd::error_code>;
}// namespace kernel


namespace kernel {
struct KDeviceObject;

enum class DmaDirection {
  Read, // From device to memory
  Write,// From memory to device
  SystemToDevice = Write,
  DeviceToSystem = Read,
};

enum class DmaWidth {
  Width8Bit,
  Width16Bit,
  Width32Bit,
  Width64Bit,
};

enum class DmaSpeed {
  Compatible,
  TypeA,
  TypeB,
  TypeC,
};

enum class DmaMode {
  Single,
  Block,
  Demand,
  Cascade,
};

enum class DmaAllocationFlags {
  None = 0,
  CacheEnabled = 1 << 0,
};

enum class DmaAction {
  KeepObject,
  DeallocateObject,
  DeallocateObjectKeepRegisters,
};

struct DmaDescription {
  // Address width supported by the device's DMA engine. PCI bus masters use
  // Width32Bit; this is not the width of an ISA channel.
  DmaWidth width;
  DmaMode mode;
  // True when the device owns its DMA engine (for example PCI IDE). Such
  // requests must be handled by the device's bus and never fall back to ISA.
  bool isMaster;
  bool autoInitialize;
  uint32_t channel;// For bus types that use channels (ISA/EISA/MCA)
  uint32_t port;   // For bus types that use ports
  // Largest single mapping accepted by the device.
  uint32_t maximumLength;
};

struct ScatterGatherElement : common::Link<ScatterGatherElement> {
  PhysicalAddress address;
  uint32_t length;
  uintptr_t reserved;
};

struct ScatterGatherList {
  uintptr_t reserved;
  common::DoubleList<ScatterGatherElement> elements;
};

struct DmaOperation {
  cfunc<kstd::expected<VirtualAddress, kstd::error_code>(DmaOperation *self, size_t size, PhysicalAddress *physicalAddress, DmaAllocationFlags flags)> AllocateCommonBuffer;
  cfunc<void(DmaOperation *self, size_t size, PhysicalAddress physicalAddress, VirtualAddress virtualAddress)> FreeCommonBuffer;
  cfunc<kstd::error_code(DmaOperation *self, const KDevicePtr<KDevice> &deviceObject, uint32_t numberOfMapRegisters, cfunc<DmaAction(const KDevicePtr<KDevice> &deviceObject, VirtualAddress context, VirtualAddress mapRegisterBase, VirtualAddress reserved)> executionRoutine, VirtualAddress context)> AllocateAdapterChannel;
  cfunc<void(DmaOperation *self, VirtualAddress mapRegisterBase)> FreeAdapterChannel;
  cfunc<void(DmaOperation *self, VirtualAddress mapRegisterBase, uint32_t numberOfMapRegisters)> FreeMapRegisters;
  cfunc<kstd::expected<PhysicalAddress, kstd::error_code>(DmaOperation *self, VirtualAddress mapRegisterBase, VirtualAddress virtualAddress, size_t *length, DmaDirection direction)> MapTransfer;
  cfunc<kstd::error_code(DmaOperation *self, const KDevicePtr<KDevice> &deviceObject, VirtualAddress virtualAddress, size_t length, DmaDirection direction, cfunc<void(const KDevicePtr<KDevice> &deviceObject, VirtualAddress context, ScatterGatherList *sgList)> executionRoutine, VirtualAddress context)> GetScatterGatherList;
  cfunc<void(DmaOperation *self, ScatterGatherList *sgList, DmaDirection direction)> PutScatterGatherList;
  cfunc<size_t(DmaOperation *self)> GetDmaAlignment;
  cfunc<void(DmaOperation *self, PhysicalAddress address, size_t count, DmaDirection direction)> SetupTransfer;
  cfunc<void(DmaOperation *self)> StopTransfer;
  cfunc<size_t(DmaOperation *self)> ReadCounter;

  // Synchronizes the mapping for the requested direction. Providers without
  // cache maintenance may use a memory/compiler fence when their buffers are
  // uncached.
  cfunc<void(DmaOperation *self, VirtualAddress virtualAddress, size_t size, DmaDirection direction)> FlushAdapterBuffers;

  // Releases the adapter obtained from KE_DMA_GetAdapter (channel ownership).
  cfunc<void(DmaOperation *self)> PutAdapter;
};

// System DMA controller provider registered with KE_DMA_RegisterController.
// `requester` is the device that asked for the adapter (owner tracking).
using DmaControllerProvider = cfunc<kstd::expected<DmaOperation *, kstd::error_code>(const KDevicePtr<KDevice> &requester, const DmaDescription &description)>;

}// namespace kernel

// NotFound when no driver in the device stack or parent bus provides an adapter.
/**
 * @ingroup DMA
 * @brief Method KE_DMA_GetAdapter
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDmaAdapterResult,
    KE_DMA_GetAdapter,
    const kernel::KDevicePtr<kernel::KDevice> &device, const kernel::DmaDescription &description);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_AllocateAdapterChannel
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_DMA_AllocateAdapterChannel,
    kernel::DmaOperation *self, const kernel::KDevicePtr<kernel::KDevice> &deviceObject, uint32_t numberOfMapRegisters, kernel::cfunc<kernel::DmaAction(const kernel::KDevicePtr<kernel::KDevice> &deviceObject, kernel::VirtualAddress context, kernel::VirtualAddress mapRegisterBase, kernel::VirtualAddress reserved)> executionRoutine, kernel::VirtualAddress context);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_FreeAdapterChannel
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_DMA_FreeAdapterChannel,
    kernel::DmaOperation *self, kernel::VirtualAddress mapRegisterBase);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_FreeMapRegisters
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_DMA_FreeMapRegisters,
    kernel::DmaOperation *self, kernel::VirtualAddress mapRegisterBase, uint32_t numberOfMapRegisters);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_MapTransfer
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KPhysicalAddressResult,
    KE_DMA_MapTransfer,
    kernel::DmaOperation *self, kernel::VirtualAddress mapRegisterBase, kernel::VirtualAddress virtualAddress, size_t *length, kernel::DmaDirection direction);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_GetScatterGatherList
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_DMA_GetScatterGatherList,
    kernel::DmaOperation *self, const kernel::KDevicePtr<kernel::KDevice> &deviceObject, kernel::VirtualAddress virtualAddress, size_t length, kernel::DmaDirection direction, kernel::cfunc<void(const kernel::KDevicePtr<kernel::KDevice> &deviceObject, kernel::VirtualAddress context, kernel::ScatterGatherList *sgList)> executionRoutine, kernel::VirtualAddress context);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_PutScatterGatherList
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_DMA_PutScatterGatherList,
    kernel::DmaOperation *self, kernel::ScatterGatherList *sgList, kernel::DmaDirection direction);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_PutAdapter
 *
 * Release an adapter returned by KE_DMA_GetAdapter (frees its channel).
 */
UNDOS_KERNEL_PUBLIC_V1API(void, KE_DMA_PutAdapter, kernel::DmaOperation *self);

/**
 * @ingroup DMA
 * @brief Method KE_DMA_RegisterController
 *
 * Register the system (ISA 8237) DMA controller. KE_DMA_GetAdapter falls back
 * to it when no driver in the device stack or parent buses provides an
 * adapter. A null provider unregisters `controller`. Only one controller can
 * be registered: ResourceConflict otherwise.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_DMA_RegisterController,
    const kernel::KDevicePtr<kernel::KDevice> &controller, kernel::DmaControllerProvider provider);
