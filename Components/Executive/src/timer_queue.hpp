#pragma once

#include <stdint.h>

#include <kernel/kobject/KTimerObject.hpp>

namespace kernel::timer {

// HAL-free so the hosted tests can exercise the queue. Callers hold the
// timer lock with interrupts disabled.

// Intrusive singly linked list sorted by deadline; equal deadlines keep
// insertion order. Insert is O(n), the tick only inspects the head.
struct TimerQueue {
  TimerEntry *head{nullptr};

  void Insert(TimerEntry &e) noexcept {
    if (e.armed) Remove(e);
    TimerEntry **it = &head;
    while (*it && (*it)->deadline_ns <= e.deadline_ns) it = &(*it)->next;
    e.next = *it;
    *it = &e;
    e.armed = true;
  }

  // Returns true if the entry was queued.
  bool Remove(TimerEntry &e) noexcept {
    if (!e.armed) return false;
    for (TimerEntry **it = &head; *it; it = &(*it)->next) {
      if (*it == &e) {
        *it = e.next;
        e.next = nullptr;
        e.armed = false;
        return true;
      }
    }
    e.armed = false;
    return false;
  }

  // Pops every entry with deadline <= now and calls fire(TimerEntry&).
  // Periodic entries are re-armed at the next deadline strictly after now:
  // missed periods fire once and skip ahead (no catch-up burst).
  template<typename Fire>
  void Expire(int64_t now, Fire &&fire) noexcept {
    TimerEntry *rearm = nullptr;
    while (head && head->deadline_ns <= now) {
      TimerEntry *e = head;
      head = e->next;
      e->next = nullptr;
      e->armed = false;
      if (e->period_ns > 0) {
        const int64_t missed = (now - e->deadline_ns) / e->period_ns + 1;
        e->deadline_ns += missed * e->period_ns;
        e->next = rearm;
        rearm = e;
      }
      fire(*e);
    }
    while (rearm) {
      TimerEntry *e = rearm;
      rearm = e->next;
      e->next = nullptr;
      // fire() may have re-armed or cancelled it explicitly; only re-insert
      // if it is still unqueued and still periodic.
      if (!e->armed && e->period_ns > 0) Insert(*e);
    }
  }
};

}// namespace kernel::timer
