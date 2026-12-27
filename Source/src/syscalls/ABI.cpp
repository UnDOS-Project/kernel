#include "stdkrn.hpp"
#include "syscalls.hpp"

kstd::error_code handle_QueryFpu_V1(__KRN_ABI_QUERYFPU_V1 &&args) {
  args.capability = HAL_CPU_HasNativeFpu() ? FpuCapability_Native
                                           : FpuCapability_Unavailable;
  return {};
}
