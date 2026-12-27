#pragma once

#include <kernel/power.hpp>

// Synchronous power-event listener table. Pure: the lock type and the yield
// routine are template parameters so the host tests can drive it. The lock is
// never held while a listener runs. No delivery order is promised.
struct kernel::KPowerNotification {
  kernel::KPowerNotifyRoutine routine = nullptr;
  void *context = nullptr;
  uint32_t inFlight = 0;
  bool used = false;
};

namespace kernel::power {
template<typename Lock, void (*Yield)(), size_t Capacity = 16>
class NotificationList {
public:
  using Slot = kernel::KPowerNotification;

  kernel::KPowerNotificationResult Register(kernel::KPowerNotifyRoutine routine, void *context) {
    if (!routine) return kstd::unexpected(kstd::error_code(kernel::KernelError::InvalidArgument));
    lock_.lock();
    for (auto &slot: slots_) {
      if (slot.used || __atomic_load_n(&slot.inFlight, __ATOMIC_ACQUIRE)) continue;
      slot.routine = routine;
      slot.context = context;
      slot.used = true;
      lock_.unlock();
      return &slot;
    }
    lock_.unlock();
    return kstd::unexpected(kstd::error_code(kernel::KernelError::OutOfMemory));
  }

  kstd::error_code Unregister(Slot *handle) {
    if (!Owns(handle)) return kernel::KernelError::InvalidArgument;
    // Deliveries are serialised by the transition guard, so the slot being
    // called right now is unique: unregistering it from its own callback
    // would wait forever.
    if (__atomic_load_n(&delivering_, __ATOMIC_ACQUIRE) == handle) return kernel::KernelError::Retry;
    lock_.lock();
    if (!handle->used) {
      lock_.unlock();
      return kernel::KernelError::InvalidArgument;
    }
    handle->used = false;
    lock_.unlock();
    while (__atomic_load_n(&handle->inFlight, __ATOMIC_ACQUIRE)) Yield();
    return {};
  }

  // Calls every listener; returns how many failed (each failure goes to
  // `onError` when given).
  template<typename OnError>
  size_t Broadcast(kernel::PowerEvent event, kernel::ShutdownAction action, OnError &&onError) {
    Slot *snapshot[Capacity];
    const auto count = Snapshot(snapshot);
    size_t failures = 0;
    for (size_t i = 0; i < count; ++i) {
      if (const auto status = Call(snapshot[i], event, action); status) {
        ++failures;
        onError(status);
      }
    }
    for (size_t i = 0; i < count; ++i) Release(snapshot[i]);
    return failures;
  }

  size_t Broadcast(kernel::PowerEvent event, kernel::ShutdownAction action) {
    return Broadcast(event, action, [](const kstd::error_code &) {});
  }

  // QuerySuspend: stops at the first refusal, sends Resumed to the listeners
  // that already agreed (not to the refuser) and returns the refusal.
  kstd::error_code QuerySuspend() {
    Slot *snapshot[Capacity];
    const auto count = Snapshot(snapshot);
    kstd::error_code refusal{};
    size_t i = 0;
    for (; i < count; ++i) {
      refusal = Call(snapshot[i], kernel::PowerEvent::QuerySuspend, kernel::ShutdownAction::PowerOff);
      if (refusal) break;
    }
    if (refusal) {
      for (size_t j = 0; j < i; ++j)
        Call(snapshot[j], kernel::PowerEvent::Resumed, kernel::ShutdownAction::PowerOff);
    }
    for (size_t j = 0; j < count; ++j) Release(snapshot[j]);
    return refusal;
  }

private:
  bool Owns(const Slot *handle) const {
    return handle >= &slots_[0] && handle < &slots_[Capacity];
  }

  // Snapshot of the live listeners, each pinned by an in-flight reference.
  // Released once the whole pass (including a cancel pass) is done.
  size_t Snapshot(Slot **out) {
    size_t count = 0;
    lock_.lock();
    for (auto &slot: slots_) {
      if (!slot.used) continue;
      __atomic_add_fetch(&slot.inFlight, 1, __ATOMIC_ACQ_REL);
      out[count++] = &slot;
    }
    lock_.unlock();
    return count;
  }

  kstd::error_code Call(Slot *slot, kernel::PowerEvent event, kernel::ShutdownAction action) {
    __atomic_store_n(&delivering_, slot, __ATOMIC_RELEASE);
    const auto status = slot->routine(event, action, slot->context);
    __atomic_store_n(&delivering_, static_cast<Slot *>(nullptr), __ATOMIC_RELEASE);
    return status;
  }

  void Release(Slot *slot) {
    __atomic_sub_fetch(&slot->inFlight, 1, __ATOMIC_ACQ_REL);
  }

  Lock lock_{};
  Slot slots_[Capacity]{};
  Slot *delivering_ = nullptr;
};

// Kernel instance (power_notify.cpp). Notify logs listener errors.
kstd::error_code NotifyQuerySuspend();
void Notify(kernel::PowerEvent event, kernel::ShutdownAction action);
}// namespace kernel::power
