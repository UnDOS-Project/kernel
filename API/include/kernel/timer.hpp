#pragma once

#include <kernel/__core.hpp>
#include <kernel/fwd/KObjectPtr.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KTimerObject.hpp>

#include <chrono.hpp>
#include <expected.hpp>

namespace kernel {
using CreateTimerResult = kstd::expected<KObjectPtr<KTimerObject>, kstd::error_code>;
}

/**
 * @ingroup TIMER
 * @brief Method KE_TIMER_CreateCallback
 *
 * Create a callback timer. On expiry `routine(timer, context)` runs on the
 * dispatch worker thread (never in the tick interrupt). A null routine is
 * InvalidArgument. Waiting on a callback timer returns NotWaitable.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::CreateTimerResult,
    KE_TIMER_CreateCallback,
    kernel::KTimerRoutine routine, void *context);

/**
 * @ingroup TIMER
 * @brief Method KE_TIMER_CreateSignal
 *
 * Create a signal timer: a waitable object usable with KE_SCHED_WaitForObject,
 * signalled on expiry with event semantics (`manualReset`).
 */
UNDOS_KERNEL_PUBLIC_V1API(kernel::CreateTimerResult, KE_TIMER_CreateSignal, bool manualReset);

/**
 * @ingroup TIMER
 * @brief Method KE_TIMER_Set
 *
 * Arm (or re-arm) the timer `due` from now; periodic timers use `due` as the
 * period. A late periodic timer fires once and skips ahead. Resolution is one
 * system tick. Resets a signal timer to non-signalled.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_TIMER_Set,
    const kernel::KObjectPtr<kernel::KTimerObject> &timer, kstd::chrono::milliseconds due, bool periodic);

/**
 * @ingroup TIMER
 * @brief Method KE_TIMER_Cancel
 *
 * Disarm the timer. Returns true if it was armed. Does NOT wait: a callback
 * already queued or running on the dispatch worker still runs (and may re-arm
 * the timer). To be sure no callback runs any more, use KE_TIMER_Destroy and
 * retry while it returns Retry.
 */
UNDOS_KERNEL_PUBLIC_V1API(bool, KE_TIMER_Cancel, const kernel::KObjectPtr<kernel::KTimerObject> &timer);

/**
 * @ingroup TIMER
 * @brief Method KE_TIMER_Destroy
 *
 * Disarm the timer and release its deferred-call reservation. For a callback
 * timer whose callback is queued or running this returns Retry; call again
 * later. While this timer's callback is executing (on any thread, including
 * from the callback itself) it returns ResourceConflict; callers on another
 * thread should treat that like Retry. From the callback itself it never
 * succeeds.
 * Never blocks; success means no callback is queued or running, and a
 * destroyed timer can no longer be armed (KE_TIMER_Set returns InvalidState).
 */
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_TIMER_Destroy, const kernel::KObjectPtr<kernel::KTimerObject> &timer);
