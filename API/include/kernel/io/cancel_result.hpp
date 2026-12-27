
#pragma once

#include <stdint.h>

namespace kernel {
enum class IoCancelResult : uint8_t {
  CancelledNow,    // Driver claimed and completed the request synchronously
  CancellationSent,// Driver will invoke completion with IoCompletionFlags::Cancelled
  NotFound,        // Already completed or unknown request id
  Uncancellable,   // Committed to hardware DMA; wait for natural completion
  Deferred,        // Dispatch still running; the IO manager sends the cancel when it returns
};
}
