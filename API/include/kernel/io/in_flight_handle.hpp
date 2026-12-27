
#pragma once

#include <kernel/fwd/IoContextId.hpp>
#include <kernel/io/request_id.hpp>

namespace kernel {
struct IoFlightHandle {
  IoContextId context{};// Optional grouping key, not required for flight validity
  IoRequestId requestId{InvalidIoRequestId};
  uint32_t generation{0};

  [[nodiscard]] constexpr bool IsValid() const noexcept {
    return requestId != InvalidIoRequestId && generation != 0;
  }
};
}// namespace kernel
