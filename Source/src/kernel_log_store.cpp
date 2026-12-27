#include "kernel_log_store.hpp"

#include <kernel/hal_interface.hpp>
#include <kernel/memory/address.hpp>

namespace kernel::log {
namespace {

constexpr char kRecordEnding[]    = "\r\n";
constexpr size_t kMaximumCpuSlots = 32;

struct Descriptor {
  uint64_t absoluteStart;
  uint16_t length;
};

struct Store {
  uint8_t payload[kPayloadCapacity]{};
  Descriptor descriptors[kDescriptorCapacity]{};
  volatile uint32_t gate{0};
  size_t head{0};
  size_t count{0};
  size_t retainedBytes{0};
  uint64_t nextAbsolute{0};
};

constinit Store s_store{};
constinit volatile uint32_t s_producerActive[kMaximumCpuSlots]{};

uint32_t Exchange(volatile uint32_t& word, uint32_t value) noexcept {
  return HAL_ATOMIC_Exchange32(
      VirtualAddress::from_ptr(const_cast<uint32_t*>(&word)), value,
      PlatformMemoryOrder::AcquireRelease);
}

void CopyFromRing(uint64_t start, uint8_t* destination, size_t length) noexcept {
  const size_t offset = static_cast<size_t>(start % kPayloadCapacity);
  const size_t first  = length < kPayloadCapacity - offset
                            ? length
                            : kPayloadCapacity - offset;

  __builtin_memcpy(destination, s_store.payload + offset, first);

  if (first != length) {
    __builtin_memcpy(destination + first, s_store.payload, length - first);
  }
}

void CopyToRing(uint64_t start, const uint8_t* source, size_t length) noexcept {
  const size_t offset = static_cast<size_t>(start % kPayloadCapacity);
  const size_t first  = length < kPayloadCapacity - offset
                            ? length
                            : kPayloadCapacity - offset;

  __builtin_memcpy(s_store.payload + offset, source, first);

  if (first != length) {
    __builtin_memcpy(s_store.payload, source + first, length - first);
  }
}

bool LockStore(uintptr_t& irqState) noexcept {
  irqState = HAL_CPU_SaveAndDisableInterrupts();
  if (Exchange(s_store.gate, 1) == 0) return true;
  HAL_CPU_RestoreInterrupts(irqState);

  return false;
}

void UnlockStore(uintptr_t irqState) noexcept {
  (void) Exchange(s_store.gate, 0);
  HAL_CPU_RestoreInterrupts(irqState);
}

}// namespace

bool Append(const kstd::string_view record) noexcept {
  if (!record.data() && record.size()) return false;
  constexpr size_t endingLength = sizeof(kRecordEnding) - 1;
  if (record.size() > kRecordCapacity - endingLength) return false;
  const size_t length = record.size() + endingLength;

  const uintptr_t irqState = HAL_CPU_SaveAndDisableInterrupts();
  const uint32_t cpuId     = HAL_CPU_GetCurrentId();
  if (cpuId >= kMaximumCpuSlots) {
    HAL_CPU_RestoreInterrupts(irqState);
    return false;
  }

  if (Exchange(s_producerActive[cpuId], 1) != 0) {
    HAL_CPU_RestoreInterrupts(irqState);
    return false;
  }

  if (Exchange(s_store.gate, 1) != 0) {
    (void) Exchange(s_producerActive[cpuId], 0);
    HAL_CPU_RestoreInterrupts(irqState);
    return false;
  }

  while (s_store.count == kDescriptorCapacity || s_store.retainedBytes + length > kPayloadCapacity) {
    const Descriptor& oldest = s_store.descriptors[s_store.head];
    s_store.retainedBytes -= oldest.length;
    s_store.head = (s_store.head + 1) % kDescriptorCapacity;
    --s_store.count;
  }

  const size_t index   = (s_store.head + s_store.count) % kDescriptorCapacity;
  const uint64_t start = s_store.nextAbsolute;
  uint64_t writeAt     = start;
  if (!record.empty()) {
    CopyToRing(writeAt, reinterpret_cast<const uint8_t*>(record.data()), record.size());
    writeAt += record.size();
  }

  CopyToRing(writeAt, reinterpret_cast<const uint8_t*>(kRecordEnding),
             sizeof(kRecordEnding) - 1);
  s_store.descriptors[index] = {
      .absoluteStart = start,
      .length        = static_cast<uint16_t>(length),
  };

  s_store.nextAbsolute += length;
  s_store.retainedBytes += length;
  ++s_store.count;

  (void) Exchange(s_store.gate, 0);
  (void) Exchange(s_producerActive[cpuId], 0);
  HAL_CPU_RestoreInterrupts(irqState);

  return true;
}

kstd::error_code GetSnapshot(const kstd::span<uint8_t> data,
                             const uint32_t startByte, size_t& dataLength,
                             uint32_t& requiredBytes) noexcept {
  dataLength    = 0;
  requiredBytes = 0;
  if (!data.data() && !data.empty()) return KernelError::InvalidArgument;
  if (data.size() > kSnapshotBufferMaximum) return KernelError::InvalidSize;

  uint8_t staging[kSnapshotReadMaximum];
  const size_t capacity = data.size() < sizeof(staging) ? data.size() : sizeof(staging);
  uintptr_t irqState    = 0;
  if (!LockStore(irqState)) return KernelError::Retry;

  size_t skip   = startByte;
  size_t copied = 0;
  
  for (size_t i = 0; i < s_store.count && copied < capacity; ++i) {
    const Descriptor& record = s_store.descriptors[(s_store.head + i) % kDescriptorCapacity];
    const size_t skipped     = skip < record.length ? skip : record.length;
    skip -= skipped;
    const size_t remaining = record.length - skipped;
    const size_t available = capacity - copied;
    const size_t count     = remaining < available ? remaining : available;
    if (count) {
      CopyFromRing(record.absoluteStart + skipped, staging + copied, count);
      copied += count;
    }
  }

  requiredBytes = static_cast<uint32_t>(s_store.retainedBytes);
  UnlockStore(irqState);
  if (copied) __builtin_memcpy(data.data(), staging, copied);
  dataLength = copied;
  return {};
}

}// namespace kernel::log
