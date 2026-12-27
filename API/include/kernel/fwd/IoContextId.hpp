#pragma once

#include <stdint.h>

namespace kernel {

// Weak, generation-checked handle for IoContext (mirrors KDeviceId).
struct IoContextId {
  uint32_t index{0};
  uint32_t generation{0};

  [[nodiscard]] constexpr bool IsValid() const noexcept { return generation != 0; }
  constexpr explicit operator bool() const noexcept { return IsValid(); }

  friend constexpr bool operator==(const IoContextId&, const IoContextId&) noexcept = default;
};

inline constexpr IoContextId InvalidIoContextId{};

}
