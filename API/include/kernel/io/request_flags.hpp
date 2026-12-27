
#pragma once

#include <stdint.h>

namespace kernel {
enum class AsyncRequestFlags : uint32_t {
  None         = 0,
  HighPriority = 1u << 1,// Prefer front-of-queue / urgent dispatch
  NoBounce     = 1u << 2,// Caller guarantees DMA-eligible buffer
};

inline constexpr AsyncRequestFlags operator|(AsyncRequestFlags a, AsyncRequestFlags b) noexcept {
  return static_cast<AsyncRequestFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
}// namespace kernel
