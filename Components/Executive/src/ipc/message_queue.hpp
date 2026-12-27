#pragma once

#include <kernel/kobject/KPort.hpp>

namespace kernel {

inline bool KPortMessageQueue::Push(KPortMessagePtr &&message, KDispatcherHeader &header) noexcept {
  if (!message || count >= PORT_QUEUE_DEPTH) return false;
  KPortMessage *entry = message.release();
  entry->next = nullptr;
  if (tail) tail->next = entry;
  else head = entry;
  tail = entry;
  ++count;
  header.signalled = true;
  return true;
}

inline bool KPortMessageQueue::PushFront(KPortMessagePtr &&message,
                                         KDispatcherHeader &header) noexcept {
  if (!message || count >= PORT_QUEUE_DEPTH) return false;
  KPortMessage *entry = message.release();
  entry->next = head;
  head = entry;
  if (!tail) tail = entry;
  ++count;
  header.signalled = true;
  return true;
}

inline KPortMessagePtr KPortMessageQueue::Pop(KDispatcherHeader &header) noexcept {
  if (!head) return {};
  KPortMessage *entry = head;
  head = entry->next;
  if (!head) tail = nullptr;
  entry->next = nullptr;
  --count;
  header.signalled = head != nullptr;
  return KPortMessagePtr(entry);
}

inline KPortMessagePtr KPortMessageQueue::TakeAll(KDispatcherHeader &header) noexcept {
  KPortMessagePtr messages(head);
  head = nullptr;
  tail = nullptr;
  count = 0;
  header.signalled = false;
  return messages;
}

inline KPortMessage *KPortMessageQueue::Front() const noexcept {
  return head;
}

} // namespace kernel