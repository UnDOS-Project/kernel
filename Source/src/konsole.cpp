#include <Kernel.hpp>
#include <__fwd/panic.hpp>
#include <atomic.hpp>

#include "kernel_log_store.hpp"
#include "konsole.hpp"

extern "C" UNDOS_KERNEL_API_DEF [[noreturn]] void KE_RUNTIME_Panic(const char* message) noexcept {
  HAL_PLATFORM_Panic(message, __FILE__, __LINE__);
}

namespace {
bool isPreUserland = true;
// Non-zero while a line is going out on the firmware serial port. A print
// that re-enters (from an interrupt, or from the HAL's serial path itself)
// skips the serial output instead of recursing; it still reaches the log.
kstd::atomic<uint32_t> serialPrintDepth{0};

bool IsLineBreak(char c) noexcept {
  return c == '\r' || c == '\n';
}

// Formats "[sssss.uuuuuu] " (dmesg style) into `out`; returns the length.
size_t FormatTimestamp(char* out) noexcept {
  uint64_t ns = 0;

  if (!KE_TIME_TrySnapshotSystemTime(ns)) {
    constexpr char kUnavailable[] = "[time unavailable] ";
    __builtin_memcpy(out, kUnavailable, sizeof(kUnavailable) - 1);
    return sizeof(kUnavailable) - 1;
  }

  uint64_t seconds = ns / 1000000000ull;
  auto micros      = static_cast<uint32_t>((ns / 1000ull) % 1000000ull);

  char digits[20];
  size_t n = 0;
  do {
    digits[n++] = static_cast<char>('0' + seconds % 10);
    seconds /= 10;
  } while (seconds != 0 && n < sizeof(digits));

  size_t len = 0;
  out[len++] = '[';

  for (size_t pad = n; pad < 5; ++pad) out[len++] = ' ';
  while (n > 0 && len < 12) out[len++] = digits[--n];
  out[len++] = '.';

  for (size_t d = 6; d > 0; --d) {
    out[len + d - 1] = static_cast<char>('0' + micros % 10);
    micros /= 10;
  }
  len += 6;
  out[len++] = ']';
  out[len++] = ' ';
  return len;
}

bool PrintLine(const char* str, size_t len) noexcept {
  if (len == 0) return false;
  constexpr size_t kEndingLength = 2;

  char record[kernel::log::kRecordCapacity - kEndingLength];
  const size_t prefixLength    = FormatTimestamp(record);
  constexpr char kTruncation[] = "[...truncated]";
  const size_t regularCapacity = kernel::log::kRecordCapacity - prefixLength - kEndingLength;
  const bool truncated         = len > regularCapacity;
  const size_t bodyCapacity    = truncated
                                     ? regularCapacity - (sizeof(kTruncation) - 1)
                                     : regularCapacity;

  const size_t bodyLength = len < bodyCapacity ? len : bodyCapacity;

  __builtin_memcpy(record + prefixLength, str, bodyLength);
  size_t recordLength = prefixLength + bodyLength;

  if (truncated) {
    __builtin_memcpy(record + recordLength, kTruncation, sizeof(kTruncation) - 1);
    recordLength += sizeof(kTruncation) - 1;
  }

  // If we're pre-userland, we can output to a SERIAL PORT
  if (isPreUserland && serialPrintDepth.fetch_add(1, kstd::memory_order_acquire) == 0) {
    HAL_Debug_FirmwarePrint(record, recordLength);
    HAL_Debug_FirmwarePrint("\r\n", 2);
    serialPrintDepth.fetch_sub(1, kstd::memory_order_release);
  } else if (isPreUserland) {
    serialPrintDepth.fetch_sub(1, kstd::memory_order_release);
  }

  return kernel::log::Append({record, recordLength});
}
}// namespace

namespace kernel::console {
void UsermodeWillStart() {
  isPreUserland = false;
}
}// namespace kernel::console

void KE_PrintBuffer(const char* str, size_t len) noexcept {
  if (!str) return;

  while (len > 0 && IsLineBreak(str[len - 1])) --len;

  // Embedded line breaks ("\r\n", "\n\r", "\n", "\r") each start a new line.
  size_t start = 0;
  for (size_t i = 0; i < len; ++i) {
    if (!IsLineBreak(str[i]))
      continue;
    PrintLine(str + start, i - start);
    if (i + 1 < len && IsLineBreak(str[i + 1]) && str[i + 1] != str[i])
      ++i;
    start = i + 1;
  }

  if (len != start) {
    PrintLine(str + start, len - start);
  }
}
