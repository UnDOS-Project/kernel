#pragma once

#include <kernel/KDispatcherHeader.hpp>
#include <kernel/__core.hpp>
#include <kernel/dispatch.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/ObjectType.hpp>

#include <stdint.h>

namespace kernel {
namespace timer {
// One armed timer, queued by the Executive timer queue (timer_queue.hpp).
// Protected by the timer lock.
struct TimerEntry {
  int64_t deadline_ns{0};
  int64_t period_ns{0};// 0 = one-shot
  TimerEntry* next{nullptr};
  void* owner{nullptr};// the KTimerObject embedding this entry
  bool armed{false};
};
}// namespace timer

struct KTimerObject;

// Callback timer routine: runs on the dispatch worker thread, must not block
// for long.
using KTimerRoutine = cfunc<void(KTimerObject& timer, void* context)>;

struct KTimerObject : KObjectT<KTimerObject, 1, TYPE_TIMER> {
  using KObjectT::KObjectT;
  ~KTimerObject() override;

  timer::TimerEntry entry;

  bool isCallback{false};
  bool destroyed{false};
  bool rearmClosed{false}; // set (under the queue lock) by the first Destroy attempt; Set refuses afterwards
  KDispatcherHeader header;// signal timers only
  KDpc dpc;                // callback timers only
  KTimerRoutine routine{};
  void* context{nullptr};
};

DEFINE_KOBJECT_TRAITS(TYPE_TIMER, KTimerObject);
}// namespace kernel
