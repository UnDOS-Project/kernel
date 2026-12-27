#pragma once

#include <chrono.hpp>

#include <kernel/kobject/KTimerObject.hpp>

namespace kernel::timer {
// Called from the timer interrupt with interrupts disabled, after wait::tick.
void tick(kstd::chrono::nanoseconds now) noexcept;

// Disarm; returns true if the timer was queued.
bool cancel(KTimerObject &timer) noexcept;
}// namespace kernel::timer
