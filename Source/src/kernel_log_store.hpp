#pragma once

#include <kernel/kerror.hpp>
#include <span.hpp>
#include <string_view.hpp>

#include <stddef.h>
#include <stdint.h>

namespace kernel::log {

inline constexpr size_t kPayloadCapacity = 65'536;
inline constexpr size_t kDescriptorCapacity = 256;
inline constexpr size_t kRecordCapacity = 256;
inline constexpr size_t kSnapshotBufferMaximum = 73'472;
inline constexpr size_t kSnapshotReadMaximum = 256;

bool Append(kstd::string_view record) noexcept;
kstd::error_code GetSnapshot(kstd::span<uint8_t> data, uint32_t startByte,
                             size_t &dataLength, uint32_t &requiredBytes) noexcept;

}
