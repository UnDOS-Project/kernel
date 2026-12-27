
#pragma once

#include <stdint.h>

namespace kernel {

// Cheap, trivially copyable identifier for a kernel object owned by the
// object manager; the counterpart of KDeviceId. Intended to back syscall
// HANDLEs later. The generation makes a stale id distinguishable from an
// object that later reuses the same slot. {0, 0} is the invalid id.
// Not assigned or looked up anywhere yet.
struct KObjectId {
  uint32_t index{0};
  uint32_t generation{0};

  [[nodiscard]] constexpr bool IsValid() const noexcept { return generation != 0; }
  constexpr explicit operator bool() const noexcept { return IsValid(); }

  friend constexpr bool operator==(const KObjectId &, const KObjectId &) noexcept = default;
};

inline constexpr KObjectId InvalidObjectId{};

}// namespace kernel
