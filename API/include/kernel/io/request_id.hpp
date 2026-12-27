
#pragma once

#include <stdint.h>

namespace kernel {
using IoRequestId = uint32_t;
inline constexpr IoRequestId InvalidIoRequestId{0};
}// namespace kernel
