#pragma once

#include <memory.hpp>

#include <kernel/KDispatcherHeader.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/ObjectType.hpp>

namespace kernel {

constexpr size_t PORT_MAX_PAYLOAD = 256;
constexpr size_t PORT_MAX_HANDLES = 4;
constexpr size_t PORT_QUEUE_DEPTH = 32;

enum class PortMessageType : uint32_t {
  ConnectionRequest,
  Request,
  Datagram,
  Reply,
  ConnectionClosed,
};

enum class PortConnectionState : uint32_t {
  Pending,
  Connected,
  Rejected,
  Abandoned,
  Closed,
};

struct KPort;
struct KPortConnection;
struct KPortConnectionShared;

struct PortTransferredHandle {
  KObjectPtr<KObject> object;
  ProcessHandleTable::HandleAccess access{ProcessHandleTable::HandleAccess::None};
};

struct KPortMessage {
  KPortMessage* next{nullptr};
  PortMessageType type{PortMessageType::Datagram};
  uint32_t messageId{0};
  uint32_t requestId{0};
  uint32_t status{0};
  uint32_t payloadSize{0};
  uint8_t payload[PORT_MAX_PAYLOAD]{};
  uint32_t handleCount{0};
  PortTransferredHandle handles[PORT_MAX_HANDLES]{};
  KObjectPtr<KPortConnection> from;

  KPortMessage();
  ~KPortMessage();
};

using KPortMessagePtr = kstd::unique_ptr<KPortMessage>;

struct KPortMessageQueue {
  bool Push(KPortMessagePtr&& message, KDispatcherHeader& header) noexcept;
  bool PushFront(KPortMessagePtr&& message, KDispatcherHeader& header) noexcept;
  KPortMessagePtr Pop(KDispatcherHeader& header) noexcept;
  KPortMessagePtr TakeAll(KDispatcherHeader& header) noexcept;
  KPortMessage* Front() const noexcept;
  bool empty() const noexcept { return head == nullptr; }
  size_t size() const noexcept { return count; }

  private:
  KPortMessage* head{nullptr};
  KPortMessage* tail{nullptr};
  size_t count{0};
};

struct PendingConnect {
  PendingConnect* next{nullptr};
  uint32_t requestId{0};
  KObjectPtr<KPortConnection> clientEnd;
};

struct PendingCall {
  PendingCall* next{nullptr};
  uint32_t messageId{0};
  KDispatcherHeader done;
  KPortMessagePtr reply;
  kstd::error_code status{};
};

struct KPortConnectionShared {
  kstd::atomic<uint32_t> references{1};
  PortConnectionState state{PortConnectionState::Pending};
  KDispatcherHeader connectDone;
  KPortMessagePtr connectReply;
  kstd::error_code connectError{};
  uint32_t requestId{0};
  KPortConnection* clientEnd{nullptr};
};

struct KPort : KObjectT<KPort, 1, TYPE_PORT> {
  using KObjectT::KObjectT;

  KDispatcherHeader header;
  KPortMessageQueue queue;
  PendingConnect* pending{nullptr};
  size_t pendingCount{0};
  KPortConnection* connections{nullptr};
  uint32_t nextRequestId{1};
  bool closed{false};

  void OnLastHandleClosed() noexcept override;
  ~KPort() override;
};

struct KPortConnection : KObjectT<KPortConnection, 1, TYPE_PORT_CONNECTION> {
  using KObjectT::KObjectT;

  enum class End : uint8_t { Client,
                             Server };
  End end{End::Client};
  KDispatcherHeader header;
  KPortMessageQueue queue;
  KObjectPtr<KPort> port;
  KPortConnection* peer{nullptr};
  KPortConnectionShared* shared{nullptr};
  KPortConnection* nextPort{nullptr};
  PendingCall* pending{nullptr};
  uint32_t nextMessageId{1};
  uint32_t openRequests[PORT_QUEUE_DEPTH]{};
  size_t openRequestCount{0};
  bool closeNoticePending{false};

  void OnLastHandleClosed() noexcept override;
  ~KPortConnection() override;
};

DEFINE_KOBJECT_TRAITS(TYPE_PORT, KPort);
DEFINE_KOBJECT_TRAITS(TYPE_PORT_CONNECTION, KPortConnection);
}// namespace kernel
