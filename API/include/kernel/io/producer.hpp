#pragma once

#include <kernel/cfunc.hpp>
#include <kernel/fwd/KDeviceId.hpp>

namespace kernel {

// A driver-owned source of work that runs outside device I/O admission: a
// worker thread, a timer or a generic DPC. Register it against the device it
// serves (KE_IO_RegisterProducer). When removal of that device succeeded,
// the IO manager calls `stop` for each producer that is still registered,
// before it releases the device resources.
//
// `stop` runs in thread context. It must stop the producer and wait until no
// code of the producer runs. The storage stays owned by the driver and must
// stay valid while it is registered.
struct KDeviceProducer {
  cfunc<void(void*)> stop{};
  void* context{nullptr};
  const char* name{nullptr};// For diagnostics

  // IO manager-owned.
  KDeviceId device{};
  KDeviceProducer* next{nullptr};
  bool registered{false};
};

}// namespace kernel
