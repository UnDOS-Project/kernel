#pragma once

#include <stddef.h>
#include <stdint.h>

#include <kernel/__api.hpp>

#include <kernel/fwd/KConfigurationKey.hpp>

#define UNDOS_DRIVER_ENTRY                                                       \
  extern "C" void DriverEntry(kernel::KObjectPtr<kernel::KDriverObject>& driver, \
                              const kernel::KConfigurationKeyPtr& driverConfig)

namespace kernel {

struct AbiHeader {
  uint8_t major{1};
  uint8_t minor{0};
  uint16_t flags{0};// 4 bytes total; pairs cleanly with 32-bit fields
};

template<uint8_t Major, uint8_t Minor = 0>
struct VersionedBoundary {
  static constexpr uint8_t kMajorVersion = Major;
  static constexpr uint8_t kMinorVersion = Minor;
  AbiHeader abi{.major = Major, .minor = Minor, .flags = 0};

  [[nodiscard]] constexpr bool IsCompatible() const noexcept { return abi.major == Major; }
  [[nodiscard]] constexpr bool operator==(const VersionedBoundary& rhs) const { return abi.major == rhs.abi.major
                                                                                       && abi.minor == rhs.abi.minor
                                                                                       && abi.flags == rhs.abi.flags; }
};

// Maximum path length in bytes, excluding the terminating NUL.
constexpr size_t MAX_PATH = 255;
}// namespace kernel
