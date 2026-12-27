#pragma once

#include <chrono.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/scheduler.hpp>

namespace kernel::ipc {

inline KProcessObject *current_process() noexcept {
  const auto thread = KE_SCHED_GetCurrentThread();
  return thread ? thread->owner_process : nullptr;
}

inline kstd::chrono::milliseconds to_timeout(uint32_t timeoutMs) noexcept {
  return timeoutMs == UINT32_MAX ? WAIT_INFINITE : kstd::chrono::milliseconds(timeoutMs);
}

inline kstd::error_code wait_handle(const KObjectPtr<KObject> &object, uint32_t timeoutMs) noexcept {
  const auto self = KE_SCHED_GetCurrentThread();
  if (!self) return KernelError::NoCurrentThread;
  const bool wasAlertable = self->alertable;
  self->alertable = true;
  const auto status = KE_SCHED_WaitForObject(object, to_timeout(timeoutMs));
  self->alertable = wasAlertable;
  return status;
}

inline kstd::error_code wait_header(KDispatcherHeader &header,
                                    kstd::chrono::milliseconds timeout) noexcept {
  const auto self = KE_SCHED_GetCurrentThread();
  if (!self) return KernelError::NoCurrentThread;
  const bool wasAlertable = self->alertable;
  self->alertable = true;
  const auto status = KE_SCHED_WaitForHeader(header, timeout);
  self->alertable = wasAlertable;
  return status;
}

inline bool has_access(ProcessHandleTable::HandleAccess available,
                       ProcessHandleTable::HandleAccess required) noexcept {
  const auto availableBits = static_cast<uint32_t>(available);
  const auto requiredBits = static_cast<uint32_t>(required);
  return (availableBits & requiredBits) == requiredBits;
}

} // namespace kernel::ipc