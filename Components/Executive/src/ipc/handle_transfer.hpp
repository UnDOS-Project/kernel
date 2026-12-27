#pragma once

#include <kernel/kobject/KPort.hpp>

namespace kernel::ipc {

kstd::error_code capture_handles(
    ProcessHandleTable &sender, KPortMessage &message,
    const uint32_t *sourceHandles,
    const ProcessHandleTable::HandleAccess *access,
    size_t handleCount) noexcept;

kstd::error_code bind_message_handles(
    ProcessHandleTable &receiver, const KPortMessage &message,
    const KObjectPtr<KObject> &connection,
    KHandle &connectionHandle, KHandle *handles,
    const ObjectType *expectedTypes = nullptr) noexcept;

kstd::expected<KHandle, kstd::error_code> duplicate_handle(
    ProcessHandleTable &source, KHandle sourceHandle,
    ProcessHandleTable &target, ProcessHandleTable::HandleAccess access) noexcept;

} // namespace kernel::ipc