
#include <kernel/dma.hpp>
#include <kernel/io.hpp>
#include <kernel/kobject/KDeviceObject.hpp>
#include <kernel/kobject/KDriverObject.hpp>
#include <kernel/spinlock.hpp>

namespace {
// The registered system DMA controller (ISA 8237), used when no bus in the
// requester's chain provides or keeps an adapter.
kernel::SpinLock g_controller_lock;
kernel::KDeviceId g_controller{};// identity only; never dereferenced
kernel::DmaControllerProvider g_provider{};

kernel::KDmaAdapterResult WalkChain(const kernel::KDevicePtr<kernel::KDevice> &device, const kernel::DmaDescription &description) noexcept {

  // In Windows-style PnP, the request for a DMA adapter is typically handled by the bus driver.
  // We check the driver object associated with this device
  if (device->driverObject && device->driverObject->GetDmaAdapter) {
    auto adapter = device->driverObject->GetDmaAdapter(device, description);
    if (adapter) return adapter;
    if (adapter.error() != kernel::KernelError::NotFound && adapter.error() != kernel::KernelError::Unsupported) return adapter;
  }

  // If the current device/driver doesn't provide it, we recurse to the lower device (the stack).
  if (const auto lower = KE_IO_AcquireLowerDevice(device->id)) {
    return WalkChain(lower.Ptr(), description);
  }

  // If we reached the bottom of the stack, recurse to the parent bus.
  if (const auto parent = KE_IO_AcquireParentBus(device->id)) {
    return WalkChain(parent.Ptr(), description);
  }

  return kstd::unexpected(kernel::KernelError::NotFound);
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::expected<kernel::DmaOperation *, kstd::error_code> KE_DMA_GetAdapter(const kernel::KDevicePtr<kernel::KDevice> &device, const kernel::DmaDescription &description) noexcept {
  if (!device) return kstd::unexpected(kernel::KernelError::InvalidArgument);

  auto adapter = WalkChain(device, description);
  if (adapter) return adapter;
  if (adapter.error() != kernel::KernelError::NotFound && adapter.error() != kernel::KernelError::Unsupported) return adapter;

  // A bus-master device owns its transfer engine. The system provider is the
  // ISA 8237 controller and cannot service such a request.
  if (description.isMaster) return kstd::unexpected(kernel::KernelError::NotFound);

  // No bus answered (or every bus forwarded): fall back to the system controller.
  const uintptr_t state = g_controller_lock.lock_irqsave();
  const auto provider = g_provider;
  g_controller_lock.unlock_irqrestore(state);
  if (!provider) return kstd::unexpected(kernel::KernelError::NotFound);
  return provider(device, description);
}

UNDOS_KERNEL_API_DEF void KE_DMA_PutAdapter(kernel::DmaOperation *self) noexcept {
  if (self && self->PutAdapter) self->PutAdapter(self);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_DMA_RegisterController(const kernel::KDevicePtr<kernel::KDevice> &controller, kernel::DmaControllerProvider provider) noexcept {
  if (!controller) return kernel::KernelError::InvalidArgument;
  kstd::error_code status{};
  const uintptr_t state = g_controller_lock.lock_irqsave();
  
  if (!provider) {
    if (g_controller == controller->id) {
      g_provider = {};
      g_controller = kernel::InvalidDeviceId;
    }
  } else if (g_provider && g_controller != controller->id) {
    status = kernel::KernelError::ResourceConflict;
  } else {
    g_controller = controller->id;
    g_provider = provider;
  }
  
  g_controller_lock.unlock_irqrestore(state);
  return status;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_DMA_AllocateAdapterChannel(kernel::DmaOperation *self, const kernel::KDevicePtr<kernel::KDevice> &deviceObject, uint32_t numberOfMapRegisters, kernel::cfunc<kernel::DmaAction(const kernel::KDevicePtr<kernel::KDevice> &deviceObject, kernel::VirtualAddress context, kernel::VirtualAddress mapRegisterBase, kernel::VirtualAddress reserved)> executionRoutine, kernel::VirtualAddress context) noexcept {
  if (!self) return kernel::KernelError::InvalidArgument;
  if (!self->AllocateAdapterChannel) return kernel::KernelError::Unsupported;
  
  return self->AllocateAdapterChannel(self, deviceObject, numberOfMapRegisters, executionRoutine, context);
}

UNDOS_KERNEL_API_DEF void KE_DMA_FreeAdapterChannel(kernel::DmaOperation *self, kernel::VirtualAddress mapRegisterBase) noexcept {
  if (self && self->FreeAdapterChannel) self->FreeAdapterChannel(self, mapRegisterBase);
}

UNDOS_KERNEL_API_DEF void KE_DMA_FreeMapRegisters(kernel::DmaOperation *self, kernel::VirtualAddress mapRegisterBase, uint32_t numberOfMapRegisters) noexcept {
  if (self && self->FreeMapRegisters) self->FreeMapRegisters(self, mapRegisterBase, numberOfMapRegisters);
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::PhysicalAddress, kstd::error_code> KE_DMA_MapTransfer(kernel::DmaOperation *self, kernel::VirtualAddress mapRegisterBase, kernel::VirtualAddress virtualAddress, size_t *length, kernel::DmaDirection direction) noexcept {
  if (!self) return kstd::unexpected(kernel::KernelError::InvalidArgument);
  if (!self->MapTransfer) return kstd::unexpected(kernel::KernelError::Unsupported);
  return self->MapTransfer(self, mapRegisterBase, virtualAddress, length, direction);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_DMA_GetScatterGatherList(kernel::DmaOperation *self, const kernel::KDevicePtr<kernel::KDevice> &deviceObject, kernel::VirtualAddress virtualAddress, size_t length, kernel::DmaDirection direction, kernel::cfunc<void(const kernel::KDevicePtr<kernel::KDevice> &deviceObject, kernel::VirtualAddress context, kernel::ScatterGatherList *sgList)> executionRoutine, kernel::VirtualAddress context) noexcept {
  if (!self) return kernel::KernelError::InvalidArgument;
  if (!self->GetScatterGatherList) return kernel::KernelError::Unsupported;
  return self->GetScatterGatherList(self, deviceObject, virtualAddress, length, direction, executionRoutine, context);
}

UNDOS_KERNEL_API_DEF void KE_DMA_PutScatterGatherList(kernel::DmaOperation *self, kernel::ScatterGatherList *sgList, kernel::DmaDirection direction) noexcept {
  if (self && self->PutScatterGatherList) self->PutScatterGatherList(self, sgList, direction);
}
