
#pragma once

#include <kernel/__api.hpp>
#include <kernel/device.hpp>
#include <utility.hpp>

namespace kernel {
struct KDevice;
}

/**
 * @ingroup IO
 * @brief Method KE_IO_ReleaseDevice
 *
 * Drops one acquisition taken by a KE_IO_Acquire* call. Use AcquiredDevice
 * instead of calling this directly.
 */
UNDOS_KERNEL_PUBLIC_V1API(void, KE_IO_ReleaseDevice, kernel::KDevice &device);

namespace kernel {

// Scoped access to a device obtained from a KE_IO_Acquire* call. Not copyable:
// hold a KDeviceId, not this, when a device must be referenced beyond the
// current scope. Empty when the requested device does not exist.
class [[nodiscard]] AcquiredDevice {
  public:
  AcquiredDevice() noexcept = default;
  // Adopts an acquisition already taken by IO.
  static AcquiredDevice Adopt(KDevicePtr<KDevice> device) noexcept {
    AcquiredDevice acquired;
    acquired.device_ = kstd::move(device);
    return acquired;
  }

  AcquiredDevice(const AcquiredDevice &) = delete;
  AcquiredDevice &operator=(const AcquiredDevice &) = delete;
  AcquiredDevice(AcquiredDevice &&other) noexcept : device_(kstd::move(other.device_)) { other.device_ = nullptr; }
  AcquiredDevice &operator=(AcquiredDevice &&other) noexcept {
    if (this != &other) {
      Reset();
      device_ = kstd::move(other.device_);
      other.device_ = nullptr;
    }
    return *this;
  }
  ~AcquiredDevice() { Reset(); }

  // Gives up ownership without releasing; the caller must later Adopt() the
  // result (or call KE_IO_ReleaseDevice) exactly once. For acquisitions that
  // span two calls, e.g. suspend -> resume.
  [[nodiscard]] KDevicePtr<KDevice> Detach() noexcept {
    auto device = kstd::move(device_);
    device_ = nullptr;
    return device;
  }

  void Reset() noexcept {
    if (device_) {
      KE_IO_ReleaseDevice(*device_);
      device_ = nullptr;
    }
  }

  explicit operator bool() const noexcept { return static_cast<bool>(device_); }
  KDevice *operator->() const noexcept { return device_.get(); }
  KDevice &operator*() const noexcept { return *device_; }
  [[nodiscard]] KDevice *get() const noexcept { return device_.get(); }
  [[nodiscard]] KDeviceId Id() const noexcept { return device_ ? device_->id : InvalidDeviceId; }

  // For passing to KE_IO_* calls during the scope; do not retain the result.
  [[nodiscard]] const KDevicePtr<KDevice> &Ptr() const noexcept { return device_; }
  template<typename T>
  [[nodiscard]] KDevicePtr<T> As() const noexcept { return device_.template As<T>(); }

  private:
  KDevicePtr<KDevice> device_{nullptr};
};

}// namespace kernel
