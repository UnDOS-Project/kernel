
#pragma once

#include <stdint.h>

namespace kernel {
enum class IoCompletionFlags : uint32_t {
  None         = 0,
  FromIsrOrDpc = 1u << 0,// Safe to re-enter non-blocking submit; NO blocking/alloc
  Cancelled    = 1u << 1,// Completed due to cancellation or surprise removal
  Partial      = 1u << 2,// `transferred` < requested length
  EndOfStream  = 1u << 3,
};
}
