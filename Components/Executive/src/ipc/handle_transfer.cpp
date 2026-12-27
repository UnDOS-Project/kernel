#include "stdkrn.hpp"

#include "handle_transfer.hpp"
#include "ipc_common.hpp"

#include <Kernel.hpp>
#include <kernel/ipc.hpp>

namespace kernel::ipc {
namespace {

bool access_subset(ProcessHandleTable::HandleAccess requested,
                   ProcessHandleTable::HandleAccess available) noexcept {
  const auto requestedBits = static_cast<uint32_t>(requested);
  const auto availableBits = static_cast<uint32_t>(available);
  return (requestedBits & ~availableBits) == 0;
}

} // namespace

kstd::error_code capture_handles(
    ProcessHandleTable &sender, KPortMessage &message,
    const uint32_t *sourceHandles,
    const ProcessHandleTable::HandleAccess *access,
    size_t handleCount) noexcept {
  if (handleCount > PORT_MAX_HANDLES || (handleCount && (!sourceHandles || !access)))
    return KernelError::InvalidArgument;
  if (message.handleCount != 0) return KernelError::InvalidState;

  for (uint32_t i = 0; i < handleCount; ++i) {
    const auto entry = sender.Lookup(static_cast<KHandle>(sourceHandles[i]));
    if (!entry) {
      for (size_t j = 0; j < i; ++j) message.handles[j] = {};
      message.handleCount = 0;
      return KernelError::InvalidHandle;
    }
    if (!has_access(entry->access, ProcessHandleTable::HandleAccess::Duplicate) ||
        !access_subset(access[i], entry->access)) {
      for (size_t j = 0; j < i; ++j) message.handles[j] = {};
      message.handleCount = 0;
      return KernelError::AccessDenied;
    }
    message.handles[i].object = entry->object;
    message.handles[i].access = access[i];
    message.handleCount = i + 1;
  }
  return {};
}

kstd::error_code bind_message_handles(
    ProcessHandleTable &receiver, const KPortMessage &message,
    const KObjectPtr<KObject> &connection,
    KHandle &connectionHandle, KHandle *handles,
    const ObjectType *expectedTypes) noexcept {
  if (message.handleCount > PORT_MAX_HANDLES ||
      (message.handleCount && !handles)) return KernelError::InvalidArgument;
  const size_t connectionCount = connection ? 1 : 0;
  const size_t total = connectionCount + message.handleCount;
  ProcessHandleTable::Reservation reservations[PORT_MAX_HANDLES + 1]{};
  KObjectPtr<KObject> objects[PORT_MAX_HANDLES + 1]{};
  ProcessHandleTable::HandleAccess access[PORT_MAX_HANDLES + 1]{};

  size_t index = 0;
  if (connection) {
    objects[index] = connection;
    access[index++] = ProcessHandleTable::HandleAccess::Duplicate;
  }
  for (size_t i = 0; i < message.handleCount; ++i) {
    if (!message.handles[i].object) return KernelError::InvalidState;
    if (expectedTypes && message.handles[i].object->type != expectedTypes[i])
      return KernelError::WrongObjectType;
    objects[index] = message.handles[i].object;
    access[index++] = message.handles[i].access;
  }

  size_t reserved = 0;
  for (; reserved < total; ++reserved) {
    const auto slot = receiver.Reserve(access[reserved], ProcessHandleTable::HandleFlags::None);
    if (!slot) {
      while (reserved) (void) receiver.Cancel(reservations[--reserved]);
      return KernelError::ResourceLimitExceeded;
    }
    reservations[reserved] = *slot;
  }

  KHandle boundHandles[PORT_MAX_HANDLES + 1]{};
  size_t bound = 0;
  for (; bound < total; ++bound) {
    const auto handle = receiver.Bind(reservations[bound], objects[bound]);
    if (!handle) {
      for (size_t i = 0; i < bound; ++i) (void) receiver.Close(boundHandles[i]);
      for (size_t i = bound; i < total; ++i) (void) receiver.Cancel(reservations[i]);
      return handle.error();
    }
    boundHandles[bound] = *handle;
  }

  connectionHandle = KHandle{};
  if (connectionCount) connectionHandle = boundHandles[0];
  for (size_t i = 0; i < message.handleCount; ++i)
    handles[i] = boundHandles[connectionCount + i];
  return {};
}

kstd::expected<KHandle, kstd::error_code> duplicate_handle(
    ProcessHandleTable &source, KHandle sourceHandle,
    ProcessHandleTable &target, ProcessHandleTable::HandleAccess access) noexcept {
  const auto entry = source.Lookup(sourceHandle);
  if (!entry) return kstd::unexpected(KernelError::InvalidHandle);
  if (!has_access(entry->access, ProcessHandleTable::HandleAccess::Duplicate) ||
      !access_subset(access, entry->access))
    return kstd::unexpected(KernelError::AccessDenied);
  return target.Allocate(entry->object, access, ProcessHandleTable::HandleFlags::None);
}

} // namespace kernel::ipc

namespace kernel {

UNDOS_KERNEL_PUBLIC_V1API(DuplicateHandleResult, KE_OM_DuplicateHandle,
                          KProcessObject &sourceProcess, KHandle sourceHandle,
                          KProcessObject &targetProcess,
                          ProcessHandleTable::HandleAccess access);

UNDOS_KERNEL_API_DEF DuplicateHandleResult KE_OM_DuplicateHandle(
    KProcessObject &sourceProcess, KHandle sourceHandle,
    KProcessObject &targetProcess,
    ProcessHandleTable::HandleAccess access) noexcept {
  return ipc::duplicate_handle(sourceProcess.handles, sourceHandle,
                               targetProcess.handles, access);
}

} // namespace kernel