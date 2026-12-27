
#pragma once

#include <atomic.hpp>
#include <list.hpp>

#include <kernel/__core.hpp>
#include <kernel/data_buffer.hpp>
#include <kernel/fwd/KDeviceId.hpp>
#include <kernel/kobject/KDeviceObject.hpp>
#include <kernel/kobject/KDriverObject.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/static_identifier.hpp>

namespace kernel {
namespace io {
class DeviceIoOperationGuard;
}// namespace io

struct DeviceTypeTag {
  // Unique seed for DeviceType to minimize collisions
  static constexpr uint64_t seed = 0x5a1e7b1d9c2f4a3bull;
};

using DeviceType = StaticIdentifier<DeviceTypeTag>;

consteval DeviceType operator""_dev(const char *s, size_t n) {
  return DeviceType::from_string(kstd::string_view{s, n});
}

namespace device_type {
constexpr auto Unknown = DeviceType{0};
constexpr auto Bus = "bus"_dev;
constexpr auto DiskController = "disk_controller"_dev;
constexpr auto Disk = "disk"_dev;
constexpr auto Optical = "optical"_dev;
constexpr auto Keyboard = "keyboard"_dev;
constexpr auto Mouse = "mouse"_dev;
constexpr auto Gamepad = "gamepad"_dev;
constexpr auto Battery = "battery"_dev;
constexpr auto AcAdapter = "acpower"_dev;
constexpr auto Video = "video"_dev;
constexpr auto Serial = "serial"_dev;
constexpr auto Parallel = "parallel"_dev;
constexpr auto Volume = "volume"_dev;
constexpr auto Audio = "audio"_dev;
}// namespace device_type


enum class KPnpState : uint8_t {
  NotStarted,
  Starting,
  Started,
  Stopped,
  StoppedConflicting,
  Removed,
  StoppedStartFailed,
};

// D1/D2 are not modelled: APM suspend only needs on and off.
enum class DevicePowerState : uint8_t {
  D0,//< Fully on
  D3,//< Off; state saved by the driver's Suspend callback
};

struct KDeviceBus;

struct KDevice {
  KDeviceId id;                                     //< Assigned by IO at creation; invalid for devices not created through KE_IO_Create*.
  KObjectPtr<KDriverObject> driverObject{nullptr};  //< Driver that owns this device object
  KObjectPtr<KDeviceObject> deviceObject{nullptr};  //< If this device is registered in the object manager, a pointer to it
  kstd::atomic<KPnpState> pnpState{KPnpState::NotStarted};//< Current PnP state (atomic: read without the topology lock)
  kstd::static_string<32> hardwareId{};             //< Hardware Identifier for lazy lookup (Devices created by the HAL)
  kstd::static_string<64> instanceId{};             //< Optional Enum path relative to LocalMachine/Enum (e.g. "Root/COM1")
  DeviceType deviceType = device_type::Unknown;     //< RTTIless type id
  DataBuffer deviceExtension{};                     //< Driver owned data
  DevicePowerState powerState{DevicePowerState::D0};//< Set by the power manager
  bool permanent{false};                            //< Set by the driver before publishing; PnP never removes a stack containing it

  // A KDevice holds no links to other devices. The parent bus, children and
  // the vertical (filter) stack live in IO's private topology table; reach
  // them with KE_IO_AcquireParentBus / KE_IO_AcquireLowerDevice / etc.

  KDevice() = default;
  KDevice(const KObjectPtr<KDriverObject> &driver) : driverObject(driver) {}

  [[nodiscard]] kstd::string_view Name() const noexcept {
    return deviceObject
               ? kstd::string_view{deviceObject->name}
               : kstd::string_view{};
  }

  // Diagnostic snapshot only: it neither retains the device nor prevents new I/O.
  [[nodiscard]] uint32_t InFlightIoOperations() const noexcept;

  private:
  friend class io::DeviceIoOperationGuard;
  uint32_t inFlightIoOperations_{0};
};

struct KDeviceBus : KDevice {
  // TODO: per-bus resource arbiter (CardBus, PCI bridges, SGI, VAX). Always null for
  // now; KE_RES_AssignResources ignores it and uses the global arbiter.
  const struct KResourceArbiter *arbiter = nullptr;
};

}// namespace kernel
