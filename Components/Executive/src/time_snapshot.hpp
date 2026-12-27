#pragma once

#include <kernel/hal_interface.hpp>

namespace kernel::time::detail {

using LoadWord = uint32_t (*)(void *, const volatile uint32_t &,
                              PlatformMemoryOrder) noexcept;

inline bool TrySnapshotSystemTime(
    const volatile uint32_t &sequence, const volatile uint32_t &low,
    const volatile uint32_t &high, uint64_t &nanoseconds, LoadWord load,
    void *context) noexcept {
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    const uint32_t before =
        load(context, sequence, PlatformMemoryOrder::Acquire);
    if (before & 1u) continue;
    const uint32_t lowWord =
        load(context, low, PlatformMemoryOrder::Relaxed);
    const uint32_t highWord =
        load(context, high, PlatformMemoryOrder::Relaxed);
    HAL_ATOMIC_ThreadFence(PlatformMemoryOrder::Acquire);
    const uint32_t after =
        load(context, sequence, PlatformMemoryOrder::Relaxed);
    if (before == after && (after & 1u) == 0) {
      nanoseconds = (static_cast<uint64_t>(highWord) << 32) | lowWord;
      return true;
    }
  }
  return false;
}

}
