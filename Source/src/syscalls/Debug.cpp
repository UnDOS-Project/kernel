#include "stdkrn.hpp"
#include "syscalls.hpp"

#include "kernel_log_store.hpp"

kstd::error_code handle_GetKernelLogSnapshot_V1(
    __KRN_DEBUG_GETKERNELLOGSNAPSHOT_V1 &&args) {
  args.data_len = 0;
  args.requiredBytes = 0;

  size_t dataLength = 0;
  uint32_t requiredBytes = 0;
  const auto status = kernel::log::GetSnapshot(
      {args.data.get(), args.data_capacity}, args.startByte,
      dataLength, requiredBytes);
  args.data_len = dataLength;
  args.requiredBytes = requiredBytes;
  return status;
}
