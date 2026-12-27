#include "stdkrn.hpp"
#include "syscalls.hpp"

#include "ipc_common.hpp"

#include <kernel/ipc.hpp>
#include <kernel/kobject/KEventObject.hpp>
#include <undos/abi.h>

using namespace kernel;

kstd::error_code handle_CreateEvent_V1(__KRN_IPC_CREATEEVENT_V1 &&args) {
  args.handle = UINT32_MAX;
  if ((static_cast<uint32_t>(args.flags) & ~3u) != 0) return KernelError::InvalidArgument;

  const auto created = KE_EVT_Create((args.flags & EventFlags_ManualReset) != 0,
                                     (args.flags & EventFlags_InitialState) != 0);
  if (!created) return created.error();

  const auto access = ProcessHandleTable::HandleAccess::Read |
                      ProcessHandleTable::HandleAccess::Write |
                      ProcessHandleTable::HandleAccess::Duplicate;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto allocated = proc->handles.Allocate(
      KObjectPtr<KObject>(created->get()), access, ProcessHandleTable::HandleFlags::None);
  if (!allocated) return allocated.error();
  args.handle = static_cast<uint32_t>(*allocated);
  return {};
}

kstd::error_code handle_SetEvent_V1(__KRN_IPC_SETEVENT_V1 &&args) {
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.handle));
  if (!entry) return KernelError::InvalidHandle;
  const auto event = entry->object.As<KEventObject>();
  if (!event) return KernelError::WrongObjectType;
  if (!ipc::has_access(entry->access, ProcessHandleTable::HandleAccess::Write))
    return KernelError::AccessDenied;
  if (event == proc->startupEvent) proc->startupReady = true;
  KE_EVT_Set(*event);
  return {};
}

kstd::error_code handle_ResetEvent_V1(__KRN_IPC_RESETEVENT_V1 &&args) {
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.handle));
  if (!entry) return KernelError::InvalidHandle;
  const auto event = entry->object.As<KEventObject>();
  if (!event) return KernelError::WrongObjectType;
  if (!ipc::has_access(entry->access, ProcessHandleTable::HandleAccess::Write))
    return KernelError::AccessDenied;
  KE_EVT_Reset(*event);
  return {};
}

kstd::error_code handle_WaitForObject_V1(__KRN_IPC_WAITFOROBJECT_V1 &&args) {
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.handle));
  if (!entry) return KernelError::InvalidHandle;
  if (!ipc::has_access(entry->access, ProcessHandleTable::HandleAccess::Read))
    return KernelError::AccessDenied;
  return ipc::wait_handle(entry->object, args.timeoutMs);
}