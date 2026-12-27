
#include "stdkrn.hpp"

#include <kernel/time.hpp>
#include <kernel/memory/address.hpp>

#include "scheduler/Scheduler.hpp"
#include "timer.hpp"
#include "wait.hpp"
#include "time_snapshot.hpp"

namespace {
// Until the HAL reports its rate, assume the PIT power-on default
// (1193182 Hz / 65536 ~= 18.2 Hz).
uint64_t g_increment_ns = 54925439;
alignas(4) volatile uint32_t g_time_sequence = 0;
alignas(4) volatile uint32_t g_time_low = 0;
alignas(4) volatile uint32_t g_time_high = 0;
alignas(4) volatile uint32_t g_time_writer = 0;

uint32_t Load32(volatile uint32_t &value, PlatformMemoryOrder order) noexcept {
  return HAL_ATOMIC_Load32(kernel::VirtualAddress::from_ptr(
                               const_cast<uint32_t *>(&value)),
                           order);
}

void Store32(volatile uint32_t &target, uint32_t value,
             PlatformMemoryOrder order) noexcept {
  HAL_ATOMIC_Store32(kernel::VirtualAddress::from_ptr(
                         const_cast<uint32_t *>(&target)),
                     value, order);
}

uint32_t LoadSnapshotWord(void *,
                          const volatile uint32_t &value,
                          PlatformMemoryOrder order) noexcept {
  return HAL_ATOMIC_Load32(
      kernel::VirtualAddress::from_ptr(
          const_cast<uint32_t *>(&value)),
      order);
}

uintptr_t LockTimeWriter() noexcept {
  const uintptr_t irqState = HAL_CPU_SaveAndDisableInterrupts();
  while (HAL_ATOMIC_Exchange32(
             kernel::VirtualAddress::from_ptr(
                 const_cast<uint32_t *>(&g_time_writer)),
             1, PlatformMemoryOrder::AcquireRelease) != 0) {
  }
  return irqState;
}

void UnlockTimeWriter(const uintptr_t irqState) noexcept {
  (void)HAL_ATOMIC_Exchange32(
      kernel::VirtualAddress::from_ptr(
          const_cast<uint32_t *>(&g_time_writer)), 0,
      PlatformMemoryOrder::Release);
  HAL_CPU_RestoreInterrupts(irqState);
}

void PublishTime(uint64_t nanoseconds) noexcept {
  const uint32_t sequence = Load32(g_time_sequence,
                                   PlatformMemoryOrder::Relaxed);
  Store32(g_time_sequence, sequence + 1, PlatformMemoryOrder::Release);
  HAL_ATOMIC_ThreadFence(PlatformMemoryOrder::SequentiallyConsistent);
  Store32(g_time_low, static_cast<uint32_t>(nanoseconds),
          PlatformMemoryOrder::Relaxed);
  Store32(g_time_high, static_cast<uint32_t>(nanoseconds >> 32),
          PlatformMemoryOrder::Relaxed);
  Store32(g_time_sequence, sequence + 2, PlatformMemoryOrder::Release);
}
}// namespace

// Called by the HAL to tell the Executive how much time passes per tick
UNDOS_KERNEL_API_DEF void KE_TIME_SetIncrement(kstd::chrono::nanoseconds nanoseconds) noexcept {
  const uintptr_t irqState = LockTimeWriter();
  g_increment_ns = static_cast<uint64_t>(nanoseconds.count());
  UnlockTimeWriter(irqState);
}

// The core interrupt callback
UNDOS_KERNEL_API_DEF void KE_TIME_UpdateSystemTime() noexcept {
  const uintptr_t irqState = LockTimeWriter();
  // Increment by the actual physical duration of the interval
  const uint64_t current =
      (static_cast<uint64_t>(Load32(g_time_high, PlatformMemoryOrder::Relaxed))
       << 32) |
      Load32(g_time_low, PlatformMemoryOrder::Relaxed);
  const uint64_t next = current + g_increment_ns;
  PublishTime(next);
  UnlockTimeWriter(irqState);

  // Release timed waits whose deadline passed (interrupts are off here).
  kernel::wait::tick(KE_TIME_GetSystemTime());

  // Fire expired kernel timers (signal or queue their deferred callback).
  kernel::timer::tick(KE_TIME_GetSystemTime());

  // Drive preemption: decrement the running thread's quantum and rotate when it
  // expires. The scheduler is a no-op until it has been armed.
  kernel::sched::tick();
}

// Public API for drivers/kernel to get the true elapsed time in milliseconds
UNDOS_KERNEL_API_DEF kstd::chrono::nanoseconds KE_TIME_GetSystemTime() noexcept {
  uint64_t nanoseconds = 0;
  if (!KE_TIME_TrySnapshotSystemTime(nanoseconds)) {
    nanoseconds =
        (static_cast<uint64_t>(Load32(g_time_high, PlatformMemoryOrder::Acquire))
         << 32) |
        Load32(g_time_low, PlatformMemoryOrder::Acquire);
  }
  return kstd::chrono::nanoseconds(static_cast<long long>(nanoseconds));
}

UNDOS_KERNEL_API_DEF bool KE_TIME_TrySnapshotSystemTime(
    uint64_t &nanoseconds) noexcept {
  return kernel::time::detail::TrySnapshotSystemTime(
      g_time_sequence, g_time_low, g_time_high, nanoseconds,
      &LoadSnapshotWord, nullptr);
}
