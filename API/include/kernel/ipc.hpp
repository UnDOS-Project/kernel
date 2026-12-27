#pragma once

#include <expected.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KEventObject.hpp>
#include <kernel/kobject/KMemoryBackingObject.hpp>
#include <kernel/kobject/KPort.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/scheduler.hpp>

namespace kernel {
using EventCreateResult = kstd::expected<KObjectPtr<KEventObject>, kstd::error_code>;
using SectionResult = kstd::expected<KObjectPtr<KMemoryBackingObject>, kstd::error_code>;
using SectionMapResult = kstd::expected<VirtualAddress, kstd::error_code>;
using PortCreateResult = kstd::expected<KObjectPtr<KPort>, kstd::error_code>;
using PortAcceptResult = kstd::expected<KObjectPtr<KPortConnection>, kstd::error_code>;
using DuplicateHandleResult = kstd::expected<KHandle, kstd::error_code>;
struct PortConnectResult {
  KObjectPtr<KPortConnection> connection;
  KPortMessagePtr reply;
};
using PortConnectExpected = kstd::expected<PortConnectResult, kstd::error_code>;
using PortReceiveResult = kstd::expected<KPortMessagePtr, kstd::error_code>;
}

UNDOS_KERNEL_PUBLIC_V1API(kernel::EventCreateResult, KE_EVT_Create, bool manualReset, bool initialState);
UNDOS_KERNEL_PUBLIC_V1API(void, KE_EVT_Set, kernel::KEventObject &event);
UNDOS_KERNEL_PUBLIC_V1API(void, KE_EVT_Reset, kernel::KEventObject &event);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_EVT_Wait,
                          kernel::KEventObject &event, kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(kernel::SectionResult, KE_MM_CreateSection,
                          kstd::string_view name, size_t size);
UNDOS_KERNEL_PUBLIC_V1API(kernel::SectionResult, KE_MM_OpenSection,
                          kstd::string_view name);
UNDOS_KERNEL_PUBLIC_V1API(kernel::SectionMapResult, KE_MM_MapSection,
                          kernel::KProcessObject &process,
                          const kernel::KObjectPtr<kernel::KMemoryBackingObject> &section,
                          kernel::vmm::ProtectFlags protect);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_MM_UnmapSection,
                          kernel::KProcessObject &process, kernel::VirtualAddress base);
UNDOS_KERNEL_PUBLIC_V1API(kernel::PortCreateResult, KE_PORT_Create, kstd::string_view name);
UNDOS_KERNEL_PUBLIC_V1API(kernel::PortConnectExpected, KE_PORT_Connect,
                          kstd::string_view name, kernel::KPortMessagePtr request,
                          kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(kernel::PortAcceptResult, KE_PORT_Accept,
                          kernel::KPort &port, uint32_t requestId,
                          kernel::KPortMessagePtr reply);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_PORT_Reject,
                          kernel::KPort &port, uint32_t requestId, uint32_t status,
                          kernel::KPortMessagePtr reply);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_PORT_Send,
                          kernel::KPortConnection &connection, kernel::KPortMessagePtr message);
UNDOS_KERNEL_PUBLIC_V1API(kernel::PortReceiveResult, KE_PORT_ReceivePort,
                          kernel::KPort &port, kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(kernel::PortReceiveResult, KE_PORT_ReceiveConnection,
                          kernel::KPortConnection &connection, kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(kernel::PortReceiveResult, KE_PORT_Call,
                          kernel::KPortConnection &connection, kernel::KPortMessagePtr request,
                          kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_PORT_Reply,
                          kernel::KPortConnection &serverEnd, uint32_t messageId,
                          kernel::KPortMessagePtr reply);
UNDOS_KERNEL_PUBLIC_V1API(kernel::DuplicateHandleResult, KE_OM_DuplicateHandle,
                          kernel::KProcessObject &sourceProcess, kernel::KHandle sourceHandle,
                          kernel::KProcessObject &targetProcess,
                          kernel::ProcessHandleTable::HandleAccess access);

inline kernel::PortReceiveResult KE_PORT_Receive(
    kernel::KPort &port, kstd::chrono::milliseconds timeout) noexcept {
  return KE_PORT_ReceivePort(port, timeout);
}

inline kernel::PortReceiveResult KE_PORT_Receive(
    kernel::KPortConnection &connection, kstd::chrono::milliseconds timeout) noexcept {
  return KE_PORT_ReceiveConnection(connection, timeout);
}