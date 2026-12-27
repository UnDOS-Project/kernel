#pragma once

#include <kernel/kobject/KThreadObject.hpp>
#include <percpu.hpp>
#include <kernel/spinlock.hpp>

#include "ReadyQueue.hpp"
#include "ExecutionAccounting.hpp"

namespace kernel::cpu {

/**
 * @ingroup SCHED
 * @brief All scheduling state owned by one logical CPU.
 *
 * Every field except `ready` is only ever written by the CPU that owns the
 * slot, so it needs no lock. `ready` is the exception: any CPU may make a
 * thread runnable on any other CPU, so it is protected by `ready_lock`, which
 * must always be taken with SpinLock::lock_irqsave() because the timer ISR
 * reaches the queue too.
 */
struct CpuContext {
  uint32_t id = 0;
  bool online = false;

  // Owner-CPU only.
  KObjectPtr<KThreadObject> current;
  KObjectPtr<KThreadObject> idle;
  // Keeps a switched-out thread alive until the HAL has saved its state and
  // the incoming thread has started on a safe stack.
  KObjectPtr<KThreadObject> switch_outgoing;
  uint64_t ticks = 0;
  sched::ExecutionAccounting accounting;

  // Guarded by ready_lock.
  sched::ReadyQueue ready;
  SpinLock ready_lock;
};

/// Every slot, including CPUs that were never brought online.
PerCpu<CpuContext> &contexts() noexcept;

/// The calling CPU's slot (== contexts()[current_id()]).
CpuContext &current_context() noexcept;

/// Release the prior thread after the HAL has switched to the current thread.
void complete_context_switch() noexcept;

/// Number of slots whose `online` flag is set.
uint32_t online_count() noexcept;

/// Stamp each slot with its own id. Called once, very early on the BSP.
void init_contexts() noexcept;

}// namespace kernel::cpu
