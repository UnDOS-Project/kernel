
#pragma once

#include <stdint.h>

namespace kernel {

// Cheap, trivially copyable identifier for a device owned by the IO component.
// Hold this (not a KDevicePtr) when a device must be referenced beyond the
// current callback. The generation makes a stale id distinguishable from a
// device that later reuses the same slot. {0, 0} is the invalid id.
struct KDeviceId {
  uint32_t index{0};
  uint32_t generation{0};

  [[nodiscard]] constexpr bool IsValid() const noexcept { return generation != 0; }
  constexpr explicit operator bool() const noexcept { return IsValid(); }

  friend constexpr bool operator==(const KDeviceId &, const KDeviceId &) noexcept = default;
};

inline constexpr KDeviceId InvalidDeviceId{};

}// namespace kernel
