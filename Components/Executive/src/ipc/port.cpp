#include "stdkrn.hpp"

#include "ipc_common.hpp"
#include "message_queue.hpp"

#include <Kernel.hpp>
#include <kernel/ipc.hpp>
#include <kernel/object_manager.hpp>

#include "wait.hpp"

namespace kernel {
namespace {

struct WaitGuard {
  uintptr_t state{wait::lock().lock_irqsave()};
  ~WaitGuard() { wait::lock().unlock_irqrestore(state); }
};

bool transition(KPortConnectionShared &shared, PortConnectionState from,
                PortConnectionState to) noexcept {
  if (shared.state != from) return false;
  shared.state = to;
  return true;
}

KPortConnectionShared *create_shared_state() noexcept {
  void *storage = KE_Malloc(sizeof(KPortConnectionShared));
  if (!storage) return nullptr;
  return new (storage) KPortConnectionShared{};
}

void retain_shared_state(KPortConnectionShared *shared) noexcept {
  if (shared) shared->references.fetch_add(1, kstd::memory_order_relaxed);
}

void release_shared_state(KPortConnectionShared *shared) noexcept {
  if (!shared) return;
  if (shared->references.fetch_add(UINT32_MAX, kstd::memory_order_acq_rel) == 1) {
    shared->~KPortConnectionShared();
    KE_Free(shared);
  }
}

PendingConnect *create_pending_connect() noexcept {
  void *storage = KE_Malloc(sizeof(PendingConnect));
  if (!storage) return nullptr;
  return new (storage) PendingConnect{};
}

void destroy_pending_connect(PendingConnect *pending) noexcept {
  if (!pending) return;
  pending->~PendingConnect();
  KE_Free(pending);
}

PendingConnect *remove_pending_connect(KPort &port, uint32_t requestId) noexcept {
  for (PendingConnect **link = &port.pending; *link; link = &(*link)->next) {
    if ((*link)->requestId == requestId) {
      PendingConnect *removed = *link;
      *link = removed->next;
      removed->next = nullptr;
      return removed;
    }
  }
  return nullptr;
}

uint32_t allocate_request_id(KPort &port) noexcept {
  for (size_t attempts = 0; attempts <= PORT_QUEUE_DEPTH; ++attempts) {
    uint32_t candidate = port.nextRequestId++;
    if (candidate == 0) candidate = port.nextRequestId++;
    bool used = false;
    for (auto *pending = port.pending; pending; pending = pending->next) {
      if (pending->requestId == candidate) {
        used = true;
        break;
      }
    }
    if (!used) return candidate;
  }
  return 0;
}

bool has_open_request(const KPortConnection &serverEnd, uint32_t messageId) noexcept {
  for (size_t i = 0; i < serverEnd.openRequestCount; ++i)
    if (serverEnd.openRequests[i] == messageId) return true;
  return false;
}

bool add_open_request(KPortConnection &serverEnd, uint32_t messageId) noexcept {
  if (serverEnd.openRequestCount >= PORT_QUEUE_DEPTH || has_open_request(serverEnd, messageId)) return false;
  serverEnd.openRequests[serverEnd.openRequestCount++] = messageId;
  return true;
}

void remove_open_request(KPortConnection &serverEnd, uint32_t messageId) noexcept {
  for (size_t i = 0; i < serverEnd.openRequestCount; ++i) {
    if (serverEnd.openRequests[i] != messageId) continue;
    serverEnd.openRequests[i] = serverEnd.openRequests[--serverEnd.openRequestCount];
    return;
  }
}

PendingCall *remove_pending_call(KPortConnection &clientEnd, uint32_t messageId) noexcept {
  for (PendingCall **link = &clientEnd.pending; *link; link = &(*link)->next) {
    if ((*link)->messageId == messageId) {
      PendingCall *removed = *link;
      *link = removed->next;
      removed->next = nullptr;
      return removed;
    }
  }
  return nullptr;
}

uint32_t allocate_message_id(KPortConnection &clientEnd) noexcept {
  for (size_t attempts = 0; attempts <= PORT_QUEUE_DEPTH; ++attempts) {
    uint32_t candidate = clientEnd.nextMessageId++;
    if (candidate == 0) candidate = clientEnd.nextMessageId++;
    bool used = false;
    for (auto *pending = clientEnd.pending; pending; pending = pending->next) {
      if (pending->messageId == candidate) {
        used = true;
        break;
      }
    }
    if (!used) return candidate;
  }
  return 0;
}

void fail_pending_calls(KPortConnection &clientEnd) noexcept {
  for (PendingCall *pending = clientEnd.pending; pending; pending = pending->next) {
    if (pending->status) continue;
    pending->status = KernelError::DeviceNotReady;
    wait::signal_locked(pending->done, true);
  }
}

bool has_port_close_notice(const KPort &port) noexcept {
  for (const KPortConnection *connection = port.connections; connection;
       connection = connection->nextPort) {
    if (connection->closeNoticePending) return true;
  }
  return false;
}

void destroy_message_chain(KPortMessagePtr messages) noexcept {
  while (messages) {
    KPortMessage *next = messages->next;
    messages->next = nullptr;
    messages.reset();
    messages = KPortMessagePtr(next);
  }
}

void signal_peer_closed(KPortConnection &closingEnd) noexcept {
  KPortConnection *peer = closingEnd.peer;
  if (!peer) return;
  peer->closeNoticePending = true;
  if (peer->end == KPortConnection::End::Client) {
    wait::signal_locked(peer->header, true);
  } else if (peer->port) {
    peer->port->header.signalled = true;
    wait::signal_locked(peer->port->header, true);
  }
}

void remove_server_connection(KPortConnection &serverEnd) noexcept {
  if (!serverEnd.port) return;
  for (KPortConnection **link = &serverEnd.port->connections; *link;
       link = &(*link)->nextPort) {
    if (*link == &serverEnd) {
      *link = serverEnd.nextPort;
      serverEnd.nextPort = nullptr;
      return;
    }
  }
}

void rundown_connection(KPortConnection &connection) noexcept {
  PendingConnect *removedPending = nullptr;
  KPortMessagePtr drained;
  {
    WaitGuard guard;
    auto *shared = connection.shared;
    if (shared) {
      if (shared->state == PortConnectionState::Pending) {
        if (transition(*shared, PortConnectionState::Pending, PortConnectionState::Abandoned)) {
          shared->connectError = KernelError::DeviceNotReady;
          wait::signal_locked(shared->connectDone, true);
          if (connection.port) {
            removedPending = remove_pending_connect(*connection.port, shared->requestId);
          }
        }
      } else if (shared->state == PortConnectionState::Connected) {
        if (transition(*shared, PortConnectionState::Connected, PortConnectionState::Closed)) {
          KPortConnection *clientEnd = connection.end == KPortConnection::End::Client
                                           ? &connection
                                           : shared->clientEnd;
          if (clientEnd) fail_pending_calls(*clientEnd);
          signal_peer_closed(connection);
        }
      }
    }
    if (connection.end == KPortConnection::End::Server) remove_server_connection(connection);
    if (connection.peer) connection.peer->peer = nullptr;
    connection.peer = nullptr;
    drained = connection.queue.TakeAll(connection.header);
  }
  destroy_pending_connect(removedPending);
  destroy_message_chain(kstd::move(drained));
}

bool valid_message(const KPortMessage &message) noexcept {
  return message.payloadSize <= PORT_MAX_PAYLOAD && message.handleCount <= PORT_MAX_HANDLES;
}

KPortMessagePtr make_message() {
  return KPortMessagePtr(new KPortMessage{});
}

} // namespace

KPortMessage::KPortMessage() = default;
KPortMessage::~KPortMessage() = default;

KPort::~KPort() {
  // Named ports are drained when their last process handle closes.
}

KPortConnection::~KPortConnection() {
  rundown_connection(*this);
  release_shared_state(shared);
}

void KPort::OnLastHandleClosed() noexcept {
  PendingConnect *pendingList = nullptr;
  KPortConnection *connectionList = nullptr;
  KPortMessagePtr drained;
  {
    WaitGuard guard;
    if (closed) return;
    closed = true;
    pendingList = pending;
    pending = nullptr;
    for (auto *item = pendingList; item; item = item->next) {
      if (item->clientEnd && item->clientEnd->shared) {
        auto &shared = *item->clientEnd->shared;
        if (transition(shared, PortConnectionState::Pending, PortConnectionState::Rejected)) {
          shared.connectError = KernelError::DeviceNotReady;
          wait::signal_locked(shared.connectDone, true);
        }
      }
    }
    connectionList = connections;
    connections = nullptr;
    for (auto *serverEnd = connectionList; serverEnd;) {
      auto *nextConnection = serverEnd->nextPort;
      serverEnd->nextPort = nullptr;
      if (serverEnd->shared &&
          transition(*serverEnd->shared, PortConnectionState::Connected, PortConnectionState::Closed)) {
        auto *clientEnd = serverEnd->peer;
        if (clientEnd) {
          fail_pending_calls(*clientEnd);
          clientEnd->closeNoticePending = true;
          wait::signal_locked(clientEnd->header, true);
          clientEnd->peer = nullptr;
        }
        serverEnd->peer = nullptr;
      }
      serverEnd = nextConnection;
    }
    header.signalled = true;
    wait::signal_locked(header, true);
    drained = queue.TakeAll(header);
    pendingCount = 0;
  }

  const auto self = KObjectPtr<KObject>(this);
  const auto directory = KE_OB_GetPortDirectory();
  if (directory) (void) KE_OB_RemoveObject(directory, self);

  while (pendingList) {
    PendingConnect *nextPending = pendingList->next;
    pendingList->next = nullptr;
    destroy_pending_connect(pendingList);
    pendingList = nextPending;
  }
  destroy_message_chain(kstd::move(drained));
}

void KPortConnection::OnLastHandleClosed() noexcept {
  rundown_connection(*this);
}

UNDOS_KERNEL_PUBLIC_V1API(PortCreateResult, KE_PORT_Create, kstd::string_view name);
UNDOS_KERNEL_PUBLIC_V1API(PortConnectExpected, KE_PORT_Connect,
                          kstd::string_view name, KPortMessagePtr request,
                          kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(PortAcceptResult, KE_PORT_Accept,
                          KPort &port, uint32_t requestId, KPortMessagePtr reply);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_PORT_Reject,
                          KPort &port, uint32_t requestId, uint32_t status,
                          KPortMessagePtr reply);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_PORT_Send,
                          KPortConnection &connection, KPortMessagePtr message);
UNDOS_KERNEL_PUBLIC_V1API(PortReceiveResult, KE_PORT_ReceivePort,
                          KPort &port, kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(PortReceiveResult, KE_PORT_ReceiveConnection,
                          KPortConnection &connection, kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(PortReceiveResult, KE_PORT_Call,
                          KPortConnection &connection, KPortMessagePtr request,
                          kstd::chrono::milliseconds timeout);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_PORT_Reply,
                          KPortConnection &serverEnd, uint32_t messageId,
                          KPortMessagePtr reply);

UNDOS_KERNEL_API_DEF PortCreateResult KE_PORT_Create(kstd::string_view name) noexcept {
  if (name.empty()) return kstd::unexpected(KernelError::InvalidArgument);
  if (name.size() >= 64) return kstd::unexpected(KernelError::NameTooLong);
  for (const char character : name) {
    if (character == '/' || character == '\\')
      return kstd::unexpected(KernelError::InvalidArgument);
  }
  const auto directory = KE_OB_GetPortDirectory();
  if (!directory) return kstd::unexpected(KernelError::NotInitialized);
  auto created = CreateKObject<KPort>(name);
  if (!created) return kstd::unexpected(created.error());
  if (const auto status = KE_OB_InsertObject(directory, *created))
    return kstd::unexpected(status);
  return kstd::move(*created);
}

UNDOS_KERNEL_API_DEF PortConnectExpected KE_PORT_Connect(
    kstd::string_view name, KPortMessagePtr request,
    kstd::chrono::milliseconds timeout) noexcept {
  if (name.empty() || !request || !valid_message(*request))
    return kstd::unexpected(KernelError::InvalidArgument);
  if (request->handleCount != 0) return kstd::unexpected(KernelError::Unsupported);
  const auto port = KE_OB_FindDirectChildOfType<KPort>(KE_OB_GetPortDirectory(), name);
  if (!port) return kstd::unexpected(KernelError::NotFound);

  auto clientResult = CreateAnonymousKObject<KPortConnection>();
  if (!clientResult) return kstd::unexpected(clientResult.error());
  KObjectPtr<KPortConnection> clientEnd = *clientResult;
  auto *shared = create_shared_state();
  if (!shared) return kstd::unexpected(KernelError::OutOfMemory);
  clientEnd->port = port;
  clientEnd->shared = shared;
  shared->clientEnd = clientEnd.get();
  auto *pending = create_pending_connect();
  if (!pending) return kstd::unexpected(KernelError::OutOfMemory);
  pending->clientEnd = clientEnd;

  request->type = PortMessageType::ConnectionRequest;
  request->handleCount = 0;
  KPortMessagePtr queuedRequest = kstd::move(request);
  kstd::error_code enqueueError{};
  {
    WaitGuard guard;
    if (port->closed) enqueueError = KernelError::DeviceNotReady;
    else if (port->pendingCount >= PORT_QUEUE_DEPTH) enqueueError = KernelError::Retry;
    else {
      const uint32_t requestId = allocate_request_id(*port);
      if (requestId == 0) enqueueError = KernelError::Retry;
      else {
        pending->requestId = requestId;
        shared->requestId = requestId;
        queuedRequest->requestId = requestId;
        if (!port->queue.Push(kstd::move(queuedRequest), port->header)) {
          enqueueError = KernelError::Retry;
        } else {
          pending->next = port->pending;
          port->pending = pending;
          ++port->pendingCount;
          wait::signal_locked(port->header, true);
        }
      }
    }
  }
  if (enqueueError) {
    destroy_pending_connect(pending);
    return kstd::unexpected(enqueueError);
  }

  kstd::error_code waitStatus{};
  for (;;) {
    waitStatus = ipc::wait_header(shared->connectDone, timeout);
    PendingConnect *removed = nullptr;
    PortConnectionState state;
    kstd::error_code connectError{};
    KPortMessagePtr response;
    {
      WaitGuard guard;
      state = shared->state;
      if (state == PortConnectionState::Pending && waitStatus) {
        if (transition(*shared, PortConnectionState::Pending, PortConnectionState::Abandoned)) {
          shared->connectError = waitStatus;
          removed = remove_pending_connect(*port, shared->requestId);
          if (removed && port->pendingCount) --port->pendingCount;
        }
        state = shared->state;
      }
      if (state != PortConnectionState::Pending) {
        connectError = shared->connectError;
        response = kstd::move(shared->connectReply);
      }
    }
    destroy_pending_connect(removed);
    if (state == PortConnectionState::Pending) continue;
    if (connectError) return kstd::unexpected(connectError);
    if (state == PortConnectionState::Connected) {
      PortConnectResult result;
      result.connection = kstd::move(clientEnd);
      result.reply = kstd::move(response);
      return kstd::move(result);
    }
    if (state == PortConnectionState::Rejected) {
      PortConnectResult result;
      result.reply = kstd::move(response);
      return kstd::move(result);
    }
    return kstd::unexpected(waitStatus ? waitStatus : KernelError::DeviceNotReady);
  }
}

UNDOS_KERNEL_API_DEF PortAcceptResult KE_PORT_Accept(
    KPort &port, uint32_t requestId, KPortMessagePtr reply) noexcept {
  if (requestId == 0 || !reply || !valid_message(*reply))
    return kstd::unexpected(KernelError::InvalidArgument);
  auto serverResult = CreateAnonymousKObject<KPortConnection>();
  if (!serverResult) return kstd::unexpected(serverResult.error());
  KObjectPtr<KPortConnection> serverEnd = *serverResult;
  serverEnd->port = KObjectPtr<KPort>(&port);
  serverEnd->end = KPortConnection::End::Server;
  reply->type = PortMessageType::Reply;
  reply->status = 0;
  reply->requestId = requestId;

  PendingConnect *pending = nullptr;
  kstd::error_code status{};
  {
    WaitGuard guard;
    if (port.closed) status = KernelError::DeviceNotReady;
    else {
      for (auto *item = port.pending; item; item = item->next) {
        if (item->requestId == requestId) {
          pending = item;
          break;
        }
      }
      if (!pending || !pending->clientEnd || !pending->clientEnd->shared) {
        status = KernelError::NotFound;
      } else {
        auto *shared = pending->clientEnd->shared;
        if (!transition(*shared, PortConnectionState::Pending, PortConnectionState::Connected)) {
          status = KernelError::NotFound;
        } else {
          serverEnd->shared = shared;
          retain_shared_state(shared);
          serverEnd->peer = pending->clientEnd.get();
          pending->clientEnd->peer = serverEnd.get();
          serverEnd->nextPort = port.connections;
          port.connections = serverEnd.get();
          shared->connectReply = kstd::move(reply);
          pending = remove_pending_connect(port, requestId);
          if (port.pendingCount) --port.pendingCount;
          wait::signal_locked(shared->connectDone, true);
        }
      }
    }
  }
  destroy_pending_connect(pending);
  if (status) return kstd::unexpected(status);
  return serverEnd;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_PORT_Reject(
    KPort &port, uint32_t requestId, uint32_t statusCode,
    KPortMessagePtr reply) noexcept {
  if (requestId == 0) return KernelError::InvalidArgument;
  if (!reply) reply = make_message();
  if (!valid_message(*reply)) return KernelError::InvalidArgument;
  if (reply->handleCount != 0) return KernelError::Unsupported;
  reply->type = PortMessageType::Reply;
  reply->requestId = requestId;
  reply->status = statusCode;

  PendingConnect *pending = nullptr;
  kstd::error_code result{};
  {
    WaitGuard guard;
    if (port.closed) result = KernelError::DeviceNotReady;
    else {
      for (auto *item = port.pending; item; item = item->next) {
        if (item->requestId == requestId) {
          pending = item;
          break;
        }
      }
      if (!pending || !pending->clientEnd || !pending->clientEnd->shared) {
        result = KernelError::NotFound;
      } else {
        auto *shared = pending->clientEnd->shared;
        if (!transition(*shared, PortConnectionState::Pending, PortConnectionState::Rejected)) {
          result = KernelError::NotFound;
        } else {
          shared->connectReply = kstd::move(reply);
          pending = remove_pending_connect(port, requestId);
          if (port.pendingCount) --port.pendingCount;
          wait::signal_locked(shared->connectDone, true);
        }
      }
    }
  }
  destroy_pending_connect(pending);
  return result;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_PORT_Send(
    KPortConnection &connection, KPortMessagePtr message) noexcept {
  if (!message || !valid_message(*message)) return KernelError::InvalidArgument;
  WaitGuard guard;
  if (!connection.shared || connection.shared->state != PortConnectionState::Connected)
    return KernelError::DeviceNotReady;
  auto *peer = connection.peer;
  if (!peer) return KernelError::DeviceNotReady;
  message->type = PortMessageType::Datagram;
  if (connection.end == KPortConnection::End::Client) {
    if (!connection.port || connection.port->closed) return KernelError::DeviceNotReady;
    message->messageId = connection.nextMessageId++;
    message->from = KObjectPtr<KPortConnection>(peer);
    if (!connection.port->queue.Push(kstd::move(message), connection.port->header))
      return KernelError::Retry;
    wait::signal_locked(connection.port->header, true);
    return {};
  }
  message->messageId = connection.nextMessageId++;
  message->from = KObjectPtr<KPortConnection>(&connection);
  if (!peer->queue.Push(kstd::move(message), peer->header)) return KernelError::Retry;
  wait::signal_locked(peer->header, true);
  return {};
}

UNDOS_KERNEL_API_DEF PortReceiveResult KE_PORT_ReceivePort(
    KPort &port, kstd::chrono::milliseconds timeout) noexcept {
  for (;;) {
    KPortMessagePtr closedMessage = make_message();
    {
      WaitGuard guard;
      if (!port.queue.empty()) {
        KPortMessage *front = port.queue.Front();
        if (front && front->type == PortMessageType::Request && front->from &&
            (front->from->openRequestCount >= PORT_QUEUE_DEPTH ||
             has_open_request(*front->from, front->messageId)))
          return kstd::unexpected(KernelError::ResourceLimitExceeded);
        auto message = port.queue.Pop(port.header);
        if (message && message->type == PortMessageType::Request) {
          if (!message->from || !add_open_request(*message->from, message->messageId))
            return kstd::unexpected(KernelError::ResourceLimitExceeded);
        }
        port.header.signalled = !port.queue.empty() || has_port_close_notice(port);
        return kstd::move(message);
      }
      for (auto *serverEnd = port.connections; serverEnd; serverEnd = serverEnd->nextPort) {
        if (!serverEnd->closeNoticePending) continue;
        serverEnd->closeNoticePending = false;
        closedMessage->type = PortMessageType::ConnectionClosed;
        closedMessage->from = KObjectPtr<KPortConnection>(serverEnd);
        port.header.signalled = has_port_close_notice(port);
        return closedMessage;
      }
      if (port.closed) return kstd::unexpected(KernelError::DeviceNotReady);
      port.header.signalled = false;
    }
    const auto status = ipc::wait_header(port.header, timeout);
    if (status) return kstd::unexpected(status);
  }
}

UNDOS_KERNEL_API_DEF PortReceiveResult KE_PORT_ReceiveConnection(
    KPortConnection &connection, kstd::chrono::milliseconds timeout) noexcept {
  if (connection.end != KPortConnection::End::Client)
    return kstd::unexpected(KernelError::InvalidArgument);
  for (;;) {
    KPortMessagePtr closedMessage = make_message();
    {
      WaitGuard guard;
      if (!connection.queue.empty()) {
        auto message = connection.queue.Pop(connection.header);
        connection.header.signalled = !connection.queue.empty() || connection.closeNoticePending;
        return kstd::move(message);
      }
      if (connection.closeNoticePending) {
        connection.closeNoticePending = false;
        closedMessage->type = PortMessageType::ConnectionClosed;
        connection.header.signalled = false;
        return closedMessage;
      }
      if (!connection.shared || connection.shared->state != PortConnectionState::Connected)
        return kstd::unexpected(KernelError::DeviceNotReady);
      connection.header.signalled = false;
    }
    const auto status = ipc::wait_header(connection.header, timeout);
    if (status) return kstd::unexpected(status);
  }
}

UNDOS_KERNEL_API_DEF PortReceiveResult KE_PORT_Call(
    KPortConnection &connection, KPortMessagePtr request,
    kstd::chrono::milliseconds timeout) noexcept {
  if (!request || !valid_message(*request)) return kstd::unexpected(KernelError::InvalidArgument);
  if (connection.end != KPortConnection::End::Client)
    return kstd::unexpected(KernelError::InvalidArgument);

  PendingCall pending;
  request->type = PortMessageType::Request;
  KPort *port = nullptr;
  {
    WaitGuard guard;
    if (!connection.shared || connection.shared->state != PortConnectionState::Connected ||
        !connection.peer || !connection.port || connection.port->closed)
      return kstd::unexpected(KernelError::DeviceNotReady);
    pending.messageId = allocate_message_id(connection);
    if (pending.messageId == 0) return kstd::unexpected(KernelError::Retry);
    request->messageId = pending.messageId;
    request->from = KObjectPtr<KPortConnection>(connection.peer);
    pending.next = connection.pending;
    connection.pending = &pending;
    port = connection.port.get();
    if (!port->queue.Push(kstd::move(request), port->header)) {
      (void) remove_pending_call(connection, pending.messageId);
      return kstd::unexpected(KernelError::Retry);
    }
    wait::signal_locked(port->header, true);
  }

  const auto waitStatus = ipc::wait_header(pending.done, timeout);
  KPortMessagePtr response;
  kstd::error_code result{};
  {
    WaitGuard guard;
    (void) remove_pending_call(connection, pending.messageId);
    if (pending.reply) response = kstd::move(pending.reply);
    else if (pending.status) result = pending.status;
    else result = waitStatus;
  }
  if (result) return kstd::unexpected(result);
  if (!response) return kstd::unexpected(KernelError::DeviceNotReady);
  return kstd::move(response);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_PORT_Reply(
    KPortConnection &serverEnd, uint32_t messageId,
    KPortMessagePtr reply) noexcept {
  if (messageId == 0 || !reply || !valid_message(*reply)) return KernelError::InvalidArgument;
  if (serverEnd.end != KPortConnection::End::Server) return KernelError::InvalidArgument;

  WaitGuard guard;
  if (!serverEnd.shared || serverEnd.shared->state != PortConnectionState::Connected ||
      !serverEnd.peer)
    return KernelError::DeviceNotReady;
  if (!has_open_request(serverEnd, messageId)) return KernelError::NotFound;
  auto *pending = remove_pending_call(*serverEnd.peer, messageId);
  remove_open_request(serverEnd, messageId);
  if (!pending) return KernelError::NotFound;
  reply->type = PortMessageType::Reply;
  reply->messageId = messageId;
  pending->reply = kstd::move(reply);
  pending->status = {};
  wait::signal_locked(pending->done, true);
  return {};
}

} // namespace kernel