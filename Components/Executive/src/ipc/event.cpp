#include "stdkrn.hpp"

#include <Kernel.hpp>
#include <kernel/ipc.hpp>

namespace kernel {

UNDOS_KERNEL_PUBLIC_V1API(EventCreateResult, KE_EVT_Create, bool manualReset, bool initialState);
UNDOS_KERNEL_PUBLIC_V1API(void, KE_EVT_Set, KEventObject &event);
UNDOS_KERNEL_PUBLIC_V1API(void, KE_EVT_Reset, KEventObject &event);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_EVT_Wait,
                          KEventObject &event, kstd::chrono::milliseconds timeout);

UNDOS_KERNEL_API_DEF EventCreateResult KE_EVT_Create(bool manualReset, bool initialState) noexcept {
  return KE_EVENT_Create(manualReset, initialState);
}

UNDOS_KERNEL_API_DEF void KE_EVT_Set(KEventObject &event) noexcept {
  KE_EVENT_Signal(event.header, false);
}

UNDOS_KERNEL_API_DEF void KE_EVT_Reset(KEventObject &event) noexcept {
  KE_EVENT_Reset(event.header);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_EVT_Wait(
    KEventObject &event, kstd::chrono::milliseconds timeout) noexcept {
  return KE_SCHED_WaitForObject(KObjectPtr<KObject>(&event), timeout);
}

} // namespace kernel