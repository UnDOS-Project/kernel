#include "stdkrn.hpp"
#include "syscalls.hpp"

#include "ipc_common.hpp"

#include <kernel/ipc.hpp>
#include <undos/abi.h>

using namespace kernel;

kstd::error_code handle_DuplicateHandle_V1(__KRN_IPC_DUPLICATEHANDLE_V1 &&args) {
  args.handle = UINT32_MAX;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;

  const auto sourceEntry = proc->handles.Lookup(static_cast<KHandle>(args.sourceProcess));
  if (!sourceEntry) return KernelError::InvalidHandle;
  const auto source = sourceEntry->object.As<KProcessObject>();
  if (!source) return KernelError::WrongObjectType;

  const auto targetEntry = proc->handles.Lookup(static_cast<KHandle>(args.targetProcess));
  if (!targetEntry) return KernelError::InvalidHandle;
  const auto target = targetEntry->object.As<KProcessObject>();
  if (!target) return KernelError::WrongObjectType;

  const auto duplicated = KE_OM_DuplicateHandle(
      *source, static_cast<KHandle>(args.sourceHandle), *target,
      static_cast<ProcessHandleTable::HandleAccess>(args.access));
  if (!duplicated) return duplicated.error();
  args.handle = static_cast<uintptr_t>(*duplicated);
  return {};
}