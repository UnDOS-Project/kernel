#include "stdkrn.hpp"
#include "syscalls.hpp"

#include "ipc_common.hpp"
#include "handle_transfer.hpp"
#include "message_queue.hpp"

#include <kernel/ipc.hpp>
#include <kernel/object_manager.hpp>
#include <undos/abi.h>

#include "wait.hpp"

using namespace kernel;

namespace {

kstd::expected<KPortMessagePtr, kstd::error_code> make_message(
    const kernel::borrowed_ptr<uint8_t> &payload, size_t payloadSize) {
  if (payloadSize > PORT_MAX_PAYLOAD) return kstd::unexpected(KernelError::InvalidSize);
  if (payloadSize && !payload) return kstd::unexpected(KernelError::InvalidAddress);
  KPortMessagePtr message(new KPortMessage{});
  message->payloadSize = static_cast<uint32_t>(payloadSize);
  if (payloadSize) __builtin_memcpy(message->payload, payload.get(), payloadSize);
  return kstd::move(message);
}

kstd::expected<KPortMessagePtr, kstd::error_code> make_message(
    KProcessObject &sender, const PortMessageHeaderV1 &header,
    const kernel::borrowed_ptr<uint8_t> &payload,
    size_t payloadSize) {
  if (header.payloadSize != payloadSize) return kstd::unexpected(KernelError::InvalidSize);
  if (header.handleCount > PORT_MAX_HANDLES) return kstd::unexpected(KernelError::InvalidArgument);
  auto message = make_message(payload, payloadSize);
  if (!message) return message;
  (*message)->status = header.status;
  ProcessHandleTable::HandleAccess access[PORT_MAX_HANDLES]{};
  for (size_t i = 0; i < header.handleCount; ++i)
    access[i] = static_cast<ProcessHandleTable::HandleAccess>(header.handleAccess[i]);
  if (const auto status = ipc::capture_handles(
          sender.handles, **message, header.handles, access, header.handleCount))
    return kstd::unexpected(status);
  return kstd::move(*message);
}

void fill_header(const KPortMessage &message, PortMessageHeaderV1 &header,
                 uint32_t connectionHandle, const KHandle *handles) noexcept {
  header = {};
  header.type = static_cast<PortMessageTypeV1>(message.type);
  header.messageId = message.messageId;
  header.requestId = message.requestId;
  header.status = message.status;
  header.connectionHandle = connectionHandle;
  header.payloadSize = message.payloadSize;
  header.handleCount = message.handleCount;
  for (size_t i = 0; i < message.handleCount; ++i) {
    header.handles[i] = static_cast<uint32_t>(handles[i]);
    header.handleAccess[i] = static_cast<HandleAccess>(message.handles[i].access);
  }
}

void copy_payload(const KPortMessage &message, const kernel::borrowed_ptr<uint8_t> &output,
                  size_t capacity, size_t &written) noexcept {
  written = message.payloadSize;
  if (written) __builtin_memcpy(output.get(), message.payload, written);
  (void) capacity;
}

kstd::error_code require_output_buffer(const kernel::borrowed_ptr<uint8_t> &output,
                                       size_t capacity) noexcept {
  if (!output || capacity < PORT_MAX_PAYLOAD) return KernelError::InvalidSize;
  return {};
}

void requeue_message(KPort &port, KPortMessagePtr &message) noexcept {
  const uintptr_t state = kernel::wait::lock().lock_irqsave();
  if (port.queue.PushFront(kstd::move(message), port.header))
    kernel::wait::signal_locked(port.header, true);
  kernel::wait::lock().unlock_irqrestore(state);
}

void requeue_message(KPortConnection &connection, KPortMessagePtr &message) noexcept {
  const uintptr_t state = kernel::wait::lock().lock_irqsave();
  if (connection.queue.PushFront(kstd::move(message), connection.header))
    kernel::wait::signal_locked(connection.header, true);
  kernel::wait::lock().unlock_irqrestore(state);
}

} // namespace

kstd::error_code handle_CreatePort_V1(__KRN_IPC_CREATEPORT_V1 &&args) {
  args.handle = UINT32_MAX;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto created = KE_PORT_Create(kstd::string_view(args.name));
  if (!created) return created.error();
  const auto allocated = proc->handles.Allocate(
      KObjectPtr<KObject>(created->get()), ProcessHandleTable::HandleAccess::Duplicate,
      ProcessHandleTable::HandleFlags::None);
  if (!allocated) {
    (*created)->OnLastHandleClosed();
    return allocated.error();
  }
  args.handle = static_cast<uintptr_t>(*allocated);
  return {};
}

kstd::error_code handle_ConnectPort_V1(__KRN_IPC_CONNECTPORT_V1 &&args) {
  args.replyHeader = {};
  args.replyPayload_len = 0;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  if (const auto status = require_output_buffer(args.replyPayload, args.replyPayload_capacity))
    return status;
  auto request = make_message(args.payload, args.payload_len);
  if (!request) return request.error();
  const auto connected = KE_PORT_Connect(
      kstd::string_view(args.name), kstd::move(*request), ipc::to_timeout(args.timeoutMs));
  if (!connected) return connected.error();

  if (!connected->reply) return KernelError::DeviceNotReady;
  const KObjectPtr<KObject> connectionObject = connected->connection
      ? KObjectPtr<KObject>(connected->connection.get()) : KObjectPtr<KObject>{};
  KHandle connectionHandle{};
  KHandle transferred[PORT_MAX_HANDLES]{};
  if (const auto status = ipc::bind_message_handles(
          proc->handles, *connected->reply, connectionObject, connectionHandle, transferred))
    return status;
  fill_header(*connected->reply, args.replyHeader, static_cast<uint32_t>(connectionHandle), transferred);
  copy_payload(*connected->reply, args.replyPayload, args.replyPayload_capacity,
               args.replyPayload_len);
  return {};
}

kstd::error_code handle_SendPortMessage_V1(__KRN_IPC_SENDPORTMESSAGE_V1 &&args) {
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.connection));
  if (!entry) return KernelError::InvalidHandle;
  const auto connection = entry->object.As<KPortConnection>();
  if (!connection) return KernelError::WrongObjectType;
  auto message = make_message(*proc, args.header, args.payload, args.payload_len);
  if (!message) return message.error();
  return KE_PORT_Send(*connection, kstd::move(*message));
}

kstd::error_code handle_ReceivePortMessage_V1(__KRN_IPC_RECEIVEPORTMESSAGE_V1 &&args) {
  args.header = {};
  args.payload_len = 0;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  if (const auto status = require_output_buffer(args.payload, args.payload_capacity)) return status;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.handle));
  if (!entry) return KernelError::InvalidHandle;

  const auto timeout = ipc::to_timeout(args.timeoutMs);
  const auto port = entry->object.As<KPort>();
  const auto connection = entry->object.As<KPortConnection>();
  if (!port && !connection) return KernelError::WrongObjectType;
  auto received = port ? KE_PORT_Receive(*port, timeout)
                       : KE_PORT_Receive(*connection, timeout);
  if (!received) return received.error();
  auto message = kstd::move(*received);

  const KObjectPtr<KObject> connectionObject = message->from
      ? KObjectPtr<KObject>(message->from.get()) : KObjectPtr<KObject>{};
  KHandle connectionHandle{};
  KHandle transferred[PORT_MAX_HANDLES]{};
  if (const auto status = ipc::bind_message_handles(
          proc->handles, *message, connectionObject, connectionHandle, transferred)) {
    if (port) requeue_message(*port, message);
    else requeue_message(*connection, message);
    return status;
  }
  if (!connectionObject && connection) connectionHandle = static_cast<KHandle>(args.handle);
  fill_header(*message, args.header, static_cast<uint32_t>(connectionHandle), transferred);
  copy_payload(*message, args.payload, args.payload_capacity, args.payload_len);
  return {};
}

kstd::error_code handle_CallPort_V1(__KRN_IPC_CALLPORT_V1 &&args) {
  args.replyHeader = {};
  args.replyPayload_len = 0;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  if (const auto status = require_output_buffer(args.replyPayload, args.replyPayload_capacity))
    return status;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.connection));
  if (!entry) return KernelError::InvalidHandle;
  const auto connection = entry->object.As<KPortConnection>();
  if (!connection) return KernelError::WrongObjectType;
  auto request = make_message(*proc, args.header, args.payload, args.payload_len);
  if (!request) return request.error();
  const auto reply = KE_PORT_Call(*connection, kstd::move(*request),
                                  ipc::to_timeout(args.timeoutMs));
  if (!reply) return reply.error();
  KHandle unusedConnection{};
  KHandle transferred[PORT_MAX_HANDLES]{};
  if (const auto status = ipc::bind_message_handles(
          proc->handles, **reply, {}, unusedConnection, transferred))
    return status;
  fill_header(**reply, args.replyHeader, static_cast<uint32_t>(args.connection), transferred);
  copy_payload(**reply, args.replyPayload, args.replyPayload_capacity,
               args.replyPayload_len);
  return {};
}

kstd::error_code handle_ReplyPort_V1(__KRN_IPC_REPLYPORT_V1 &&args) {
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.connection));
  if (!entry) return KernelError::InvalidHandle;
  const auto connection = entry->object.As<KPortConnection>();
  if (!connection) return KernelError::WrongObjectType;
  auto reply = make_message(*proc, args.header, args.payload, args.payload_len);
  if (!reply) return reply.error();
  return KE_PORT_Reply(*connection, args.messageId, kstd::move(*reply));
}

kstd::error_code handle_AcceptPortConnection_V1(__KRN_IPC_ACCEPTPORTCONNECTION_V1 &&args) {
  args.connection = UINT32_MAX;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.port));
  if (!entry) return KernelError::InvalidHandle;
  const auto port = entry->object.As<KPort>();
  if (!port) return KernelError::WrongObjectType;
  auto reply = make_message(*proc, args.replyHeader, args.payload, args.payload_len);
  if (!reply) return reply.error();
  const auto reservation = proc->handles.Reserve(
      ProcessHandleTable::HandleAccess::Duplicate,
      ProcessHandleTable::HandleFlags::None);
  if (!reservation) return reservation.error();
  const auto accepted = KE_PORT_Accept(*port, args.requestId, kstd::move(*reply));
  if (!accepted) {
    (void) proc->handles.Cancel(*reservation);
    return accepted.error();
  }
  const auto bound = proc->handles.Bind(
      *reservation, KObjectPtr<KObject>(accepted->get()));
  if (!bound) {
    (void) proc->handles.Cancel(*reservation);
    return bound.error();
  }
  args.connection = static_cast<uintptr_t>(*bound);
  return {};
}

kstd::error_code handle_RejectPortConnection_V1(__KRN_IPC_REJECTPORTCONNECTION_V1 &&args) {
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.port));
  if (!entry) return KernelError::InvalidHandle;
  const auto port = entry->object.As<KPort>();
  if (!port) return KernelError::WrongObjectType;
  auto reply = make_message(args.payload, args.payload_len);
  if (!reply) return reply.error();
  return KE_PORT_Reject(*port, args.requestId, args.status, kstd::move(*reply));
}