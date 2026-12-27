#include "stdkrn.hpp"

#include <Kernel.hpp>
#include <kernel/scheduler.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/time.hpp>
#include <kernel/timer.hpp>

#include "timer.hpp"
#include "timer_queue.hpp"

namespace kernel::timer {
namespace {
TimerQueue g_queue;

// Protects g_queue and every TimerEntry. Lock order: timer -> wait (the tick
// calls KE_EVENT_Signal while holding it).
SpinLock g_lock;

// The callback timer currently running on the dispatch worker (single
// consumer, so one slot is enough). Used to reject Destroy from inside it.
KTimerObject *g_running = nullptr;

KTimerObject *owner_of(TimerEntry &e) noexcept {
  return static_cast<KTimerObject *>(e.owner);
}

void dpc_trampoline(KDpc &, void *context, const HalInterruptRecord &) {
  auto *timer = static_cast<KTimerObject *>(context);
  // g_running is read by Destroy on other threads: publish it under g_lock.
  uintptr_t state = g_lock.lock_irqsave();
  g_running = timer;
  g_lock.unlock_irqrestore(state);
  timer->routine(*timer, timer->context);
  state = g_lock.lock_irqsave();
  g_running = nullptr;
  g_lock.unlock_irqrestore(state);
}

void fire(TimerEntry &e) noexcept {
  KTimerObject *timer = owner_of(e);
  if (timer->isCallback) {
    (void) KE_DPC_Queue(timer->dpc, {});
  } else {
    KE_EVENT_Signal(timer->header, timer->header.manualReset);
  }
}
}// namespace

void tick(kstd::chrono::nanoseconds now) noexcept {
  const uintptr_t state = g_lock.lock_irqsave();
  g_queue.Expire(now.count(), fire);
  g_lock.unlock_irqrestore(state);
}

bool cancel(KTimerObject &timer) noexcept {
  const uintptr_t state = g_lock.lock_irqsave();
  const bool was = g_queue.Remove(timer.entry);
  g_lock.unlock_irqrestore(state);
  return was;
}
}// namespace kernel::timer

namespace kernel {
// The queue holds no reference: a timer that is still armed when its last
// reference goes away is disarmed here. Callback timers must be destroyed
// with KE_TIMER_Destroy (success) before their last reference is dropped.
KTimerObject::~KTimerObject() noexcept {
  timer::cancel(*this);
  if (isCallback && !destroyed) {
    (void) KE_DPC_Cancel(dpc);
    (void) KE_DPC_Unregister(dpc);
  }
}
}// namespace kernel

using namespace kernel;

UNDOS_KERNEL_API_DEF CreateTimerResult KE_TIMER_CreateCallback(KTimerRoutine routine, void *context) noexcept {
  if (!routine) return kstd::unexpected(KernelError::InvalidArgument);
  auto timer = CreateKObject<KTimerObject>("timer");
  if (!timer) return kstd::unexpected(timer.error());
  KTimerObject &t = *timer.value();
  t.entry.owner = &t;
  t.isCallback = true;
  t.routine = routine;
  t.context = context;
  t.dpc.routine = timer::dpc_trampoline;
  t.dpc.context = &t;
  if (const auto err = KE_DPC_Register(t.dpc)) {
    t.destroyed = true;// nothing registered to release
    return kstd::unexpected(err);
  }
  return *timer;
}

UNDOS_KERNEL_API_DEF CreateTimerResult KE_TIMER_CreateSignal(bool manualReset) noexcept {
  auto timer = CreateKObject<KTimerObject>("timer");
  if (!timer) return kstd::unexpected(timer.error());
  timer.value()->entry.owner = timer.value().get();
  timer.value()->header.manualReset = manualReset;
  timer.value()->header.signalled = false;
  return *timer;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_TIMER_Set(const KObjectPtr<KTimerObject> &timer,
                                              kstd::chrono::milliseconds due, bool periodic) noexcept {
  if (!timer || due.count() < 0) return KernelError::InvalidArgument;
  if (periodic && due.count() == 0) return KernelError::InvalidArgument;

  const int64_t due_ns = due.count() * 1000000;
  if (!timer->isCallback) KE_EVENT_Reset(timer->header);

  const uintptr_t state = timer::g_lock.lock_irqsave();
  // Checked under the lock Destroy closes the gate with, so a Set racing a
  // Destroy can never leave the entry queued.
  if (timer->destroyed || timer->rearmClosed) {
    timer::g_lock.unlock_irqrestore(state);
    return KernelError::InvalidState;
  }
  timer->entry.deadline_ns = KE_TIME_GetSystemTime().count() + due_ns;
  timer->entry.period_ns = periodic ? due_ns : 0;
  timer::g_queue.Insert(timer->entry);// re-arms if already queued
  timer::g_lock.unlock_irqrestore(state);
  return {};
}

UNDOS_KERNEL_API_DEF bool KE_TIMER_Cancel(const KObjectPtr<KTimerObject> &timer) noexcept {
  if (!timer) return false;
  return timer::cancel(*timer);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_TIMER_Destroy(const KObjectPtr<KTimerObject> &timer) noexcept {
  if (!timer) return KernelError::InvalidArgument;
  // destroyed, g_running and rearmClosed are all read and written under
  // g_lock. Close the gate first: from here Set refuses, and the entry is
  // off the queue, so no new expiry can queue the DPC.
  {
    const uintptr_t state = timer::g_lock.lock_irqsave();
    if (timer->destroyed) {
      timer::g_lock.unlock_irqrestore(state);
      return {};
    }
    if (timer::g_running == timer.get()) {
      timer::g_lock.unlock_irqrestore(state);
      return KernelError::ResourceConflict;
    }
    timer->rearmClosed = true;
    (void) timer::g_queue.Remove(timer->entry);
    timer::g_lock.unlock_irqrestore(state);
  }
  if (timer->isCallback) {
    (void) KE_DPC_Cancel(timer->dpc);
    // Queued or in flight: the caller retries (human decision: no blocking).
    // Nothing can re-queue it now, so retries always converge.
    if (KE_DPC_Unregister(timer->dpc)) return KernelError::Retry;
  }
  const uintptr_t state = timer::g_lock.lock_irqsave();
  timer->destroyed = true;
  timer::g_lock.unlock_irqrestore(state);
  return {};
}
