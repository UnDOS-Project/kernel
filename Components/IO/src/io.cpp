
#include "stdkrn.hpp"

#include <kernel/dispatch.hpp>

namespace kernel::io {
// Defined in device_topology.cpp; wakes KE_IO_WaitForDeviceRundown.
void SignalRundown() noexcept;
// Defined in device_producers.cpp.
void TrackInterrupt(KDeviceId device, uint32_t irq, const KObjectPtr<KInterruptServiceRoutineObject>& isr) noexcept;
void UntrackInterrupt(KInterruptServiceRoutineObject& isr) noexcept;

// Run-down word: the top bit means "removing", the low bits count in-flight
// acquisitions and dispatched I/O. Entering is one CAS that fails once the
// bit is set, so the check and the increment can never be split.
class DeviceIoOperationGuard {
  public:
  static constexpr uint32_t kRemovingBit = 0x80000000u;
  static constexpr uint32_t kCountMask   = ~kRemovingBit;

  // Attempt rundown admission for this scope; this does not serialize device I/O.
  explicit DeviceIoOperationGuard(KDevice& device) noexcept
      : device_(device), entered_(TryEnter(device)) {}

  // Release only an admission that this guard successfully acquired.
  ~DeviceIoOperationGuard() {
    if (entered_) Leave(device_);
  }

  DeviceIoOperationGuard(const DeviceIoOperationGuard&)            = delete;
  DeviceIoOperationGuard& operator=(const DeviceIoOperationGuard&) = delete;

  // Report whether removal allowed this scope to enter.
  [[nodiscard]] bool Entered() const noexcept { return entered_; }

  // Atomically enter the protected lifetime scope unless removal has closed admission.
  static bool TryEnter(KDevice& device) noexcept {
    const auto addr   = VirtualAddress::from_ptr(&device.inFlightIoOperations_);
    uint32_t expected = HAL_ATOMIC_Load32(addr, PlatformMemoryOrder::Relaxed);
    for (;;) {
      if (expected & kRemovingBit)
        return false;
      // Successful CAS enters rundown protection without taking an exclusive lock.
      if (HAL_ATOMIC_CompareExchange32(addr, expected, expected + 1, PlatformMemoryOrder::Acquire))
        return true;
    }
  }

  // Removal transaction only: enter although the gate is closed.
  static void EnterForRemoval(KDevice& device) noexcept {
    HAL_ATOMIC_FetchAdd32(VirtualAddress::from_ptr(&device.inFlightIoOperations_), 1, PlatformMemoryOrder::Acquire);
  }

  // Drop one admission and signal removal when its last holder leaves.
  static void Leave(KDevice& device) noexcept {
    const uint32_t previous = HAL_ATOMIC_FetchAdd32(VirtualAddress::from_ptr(&device.inFlightIoOperations_),
                                                    ~uint32_t{0}, PlatformMemoryOrder::AcquireRelease);
    // Last holder out of a device being removed: wake the drain.
    if ((previous & kRemovingBit) && (previous & kCountMask) == 1)
      SignalRundown();
  }

  // Sets the removing bit; true only for the single caller that set it.
  static bool BeginRemoval(KDevice& device) noexcept {
    const auto addr   = VirtualAddress::from_ptr(&device.inFlightIoOperations_);
    uint32_t expected = HAL_ATOMIC_Load32(addr, PlatformMemoryOrder::Relaxed);
    for (;;) {
      if (expected & kRemovingBit)
        return false;
      if (HAL_ATOMIC_CompareExchange32(addr, expected, expected | kRemovingBit, PlatformMemoryOrder::AcquireRelease))
        return true;
    }
  }

  // Read the admission gate without changing the in-flight count.
  static bool IsRemoving(const KDevice& device) noexcept {
    return HAL_ATOMIC_Load32(VirtualAddress::from_ptr(&device.inFlightIoOperations_),
                             PlatformMemoryOrder::Acquire)
           & kRemovingBit;
  }

  private:
  KDevice& device_;
  bool entered_;
};

// Device acquisitions share the run-down word with dispatched I/O so removal
// waits for both. Fails once removal has begun.
bool RetainDevice(KDevice& device) noexcept { return DeviceIoOperationGuard::TryEnter(device); }
// Removal transaction only: holds the device through its own quiesce flight
// although the gate is closed. The drain still waits for this hold.
void RetainDeviceForRemoval(KDevice& device) noexcept { DeviceIoOperationGuard::EnterForRemoval(device); }
// Close device admission while existing holders retain their protection.
bool BeginDeviceRundown(KDevice& device) noexcept { return DeviceIoOperationGuard::BeginRemoval(device); }
// Query whether removal has closed the device admission gate.
bool IsDeviceRundownStarted(const KDevice& device) noexcept { return DeviceIoOperationGuard::IsRemoving(device); }

// Defined in device_topology.cpp.
void RegisterDevice(const KDevicePtr<KDevice>& device) noexcept;
void UnregisterDevice(KDeviceId id) noexcept;
}// namespace kernel::io

UNDOS_KERNEL_API_DEF void KE_IO_ReleaseDevice(kernel::KDevice& device) noexcept {
  kernel::io::DeviceIoOperationGuard::Leave(device);
}

uint32_t kernel::KDevice::InFlightIoOperations() const noexcept {
  // Acquire pairs with Leave's release: a drain that reads 0 sees every write
  // departing holders made to the device before releasing it.
  return HAL_ATOMIC_Load32(VirtualAddress::from_ptr(&inFlightIoOperations_),
                           PlatformMemoryOrder::Acquire)
         & kernel::io::DeviceIoOperationGuard::kCountMask;
}

namespace {
uint32_t nextIndex = 0;

// Initialize identity and extension state before publishing the device by ID and name.
kstd::error_code setupCommonKDevice(const kernel::KDevicePtr<kernel::KDevice>& device,
                                    const kernel::KObjectPtr<kernel::KDriverObject>& driver,
                                    size_t deviceExtensionSize,
                                    const kstd::string_view& deviceName, CreateDeviceFlags flags,
                                    DeviceContextConstructor construct,
                                    kernel::DataBuffer::Destructor destroy) {

  device->driverObject = driver;
  {
    const uint32_t index = HAL_ATOMIC_FetchAdd32(kernel::VirtualAddress::from_ptr(&nextIndex),
                                                 1, PlatformMemoryOrder::Relaxed)
                           + 1;
    device->id           = kernel::KDeviceId{.index = index, .generation = 1};
  }

  if (deviceExtensionSize > 0) {
    device->deviceExtension = kernel::DataBuffer::Alloc(deviceExtensionSize);
    if (!device->deviceExtension) {
      return kernel::KernelError::OutOfMemory;
    }

    // Build the typed context before the device becomes reachable by name
    // or through the topology table.
    if (construct) construct(device->deviceExtension.ptr.as_ptr<void>());
    device->deviceExtension.destroy = destroy;
  } else {
    device->deviceExtension = nullptr;
  }

  // Register in the topology table before the name becomes visible, so a
  // lookup that finds the name can always acquire the id.
  kernel::io::RegisterDevice(device);

  // Only named devices are inserted into the \Device directory. Unnamed
  // devices (empty deviceName) live purely in the device stack / devnode
  // tree, exactly like Windows PDOs/FDOs, and cannot collide with siblings.
  if (!deviceName.empty()) {
    kstd::static_string<64> deviceNameStr;

    if (flags & CreateDeviceFlags::MultipleAllowed) {
      const auto num = KE_OB_MakeUniqueName(KE_OB_GetDeviceDirectory(), deviceName);
      if (!num) {
        kernel::io::UnregisterDevice(device->id);
        return num.error();
      }

      kstd::format(deviceNameStr, "{}{}", deviceName, *num);
    } else {
      kstd::format(deviceNameStr, "{}", deviceName);
    }

    auto deviceObj = kernel::CreateKObject<kernel::KDeviceObject>(deviceNameStr);
    if (!deviceObj) {
      kernel::io::UnregisterDevice(device->id);
      return deviceObj.error();
    }

    (*deviceObj)->device = device->id;
    device->deviceObject = *deviceObj;

    if (const auto status = KE_OB_InsertObject(KE_OB_GetDeviceDirectory(), *deviceObj); status) {
      KE_Print("KE_OB_InsertObject failed for device {}", deviceName);
      // Collision ?
      kernel::io::UnregisterDevice(device->id);
      return status;
    }
  }

  return {};
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KDevicePtr<kernel::KDevice>, kstd::error_code> KE_IO_CreateDevice(
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    size_t deviceExtensionSize,
    const kstd::string_view& baseDeviceName,
    kernel::DeviceType deviceType, CreateDeviceFlags flags) noexcept {
  return KE_IO_CreateDeviceEx(kstd::move(driver), deviceExtensionSize, baseDeviceName, deviceType, flags, nullptr, nullptr);
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KDevicePtr<kernel::KDevice>, kstd::error_code> KE_IO_CreateDeviceEx(
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    size_t deviceExtensionSize,
    const kstd::string_view& baseDeviceName,
    kernel::DeviceType deviceType, CreateDeviceFlags flags,
    DeviceContextConstructor construct, kernel::DataBuffer::Destructor destroy) noexcept {

  auto device = KE_CreateKPtrObject<kernel::KDevice>(driver);
  if (!device) {
    return kstd::unexpected(device.error());
  }

  (*device)->deviceType = deviceType;
  if (const auto status = setupCommonKDevice(*device, driver, deviceExtensionSize, baseDeviceName, flags, construct, destroy); status) {
    (*device)->deviceObject = nullptr;
    auto* raw               = device->release();
    raw->~KDevice();
    KE_Free(raw);
    return kstd::unexpected(status);
  }

  return kstd::move(*device);
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KDevicePtr<kernel::KDeviceBus>, kstd::error_code> KE_IO_CreateBus(
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    size_t deviceExtensionSize,
    const kstd::string_view& busName, CreateDeviceFlags flags) noexcept {
  return KE_IO_CreateBusEx(kstd::move(driver), deviceExtensionSize, busName, flags, nullptr, nullptr);
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KDevicePtr<kernel::KDeviceBus>, kstd::error_code> KE_IO_CreateBusEx(
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    size_t deviceExtensionSize,
    const kstd::string_view& busName, CreateDeviceFlags flags,
    DeviceContextConstructor construct, kernel::DataBuffer::Destructor destroy) noexcept {

  auto device = KE_CreateKPtrObject<kernel::KDeviceBus>(driver);
  if (!device) {
    return kstd::unexpected(device.error());
  }

  (*device)->deviceType = kernel::device_type::Bus;
  if (const auto status = setupCommonKDevice(*device, driver, deviceExtensionSize, busName, flags, construct, destroy); status) {
    (*device)->deviceObject = nullptr;
    auto* raw               = device->release();
    raw->~KDeviceBus();
    KE_Free(raw);
    return kstd::unexpected(status);
  }

  return kstd::move(*device);
}


UNDOS_KERNEL_API_DEF kstd::expected<kernel::KObjectPtr<kernel::KInterruptServiceRoutineObject>, kstd::error_code> KE_IO_ConnectInterrupt(
    const kernel::KDevicePtr<kernel::KDevice>& device,
    uint32_t irq,
    kernel::cfunc<void(const kernel::KObjectPtr<kernel::KInterruptServiceRoutineObject>&, void*)> routine,
    void* context) noexcept {
  if (!routine) {
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  }

  auto created = kernel::CreateAnonymousKObject<kernel::KInterruptServiceRoutineObject>();
  if (!created) {
    return kstd::unexpected(created.error());
  }

  auto isr = kstd::move(*created);

  isr->service_routine = routine;
  isr->service_context = context;
  isr->irql            = 0;

  // The dispatch registry makes the first/last-registration decision and the
  // HAL source connect atomically under its own lock: the first registration
  // for a line connects the HAL source (failing with ResourceConflict and no
  // side effects), later compatible registrations share it.
  if (const auto status = KE_DISPATCH_RegisterHandler(irq, isr); status) {
    return kstd::unexpected(status);
  }
  if (device) kernel::io::TrackInterrupt(device->id, irq, isr);

  return isr;
}

UNDOS_KERNEL_API_DEF void KE_IO_DisconnectInterrupt(
    uint32_t irq,
    const kernel::KObjectPtr<kernel::KInterruptServiceRoutineObject>& isr) noexcept {
  if (isr) kernel::io::UntrackInterrupt(*isr);
  // The dispatch registry removes exactly this (irq, isr) registration,
  // disconnects the HAL source atomically with the last-handler decision, and
  // waits for the handler's in-flight callbacks before returning, so the
  // caller may free its service_context afterwards. A disconnect issued from
  // the handler's own dispatch callback is rejected (it would self-deadlock
  // on that rundown wait); diagnose it so the defective driver is visible.
  if (const auto status = KE_DISPATCH_UnregisterHandler(irq, isr); status) {
    KE_Print("KE_IO_DisconnectInterrupt(irq={}): rejected: {}", irq, status.message());
  }
}
