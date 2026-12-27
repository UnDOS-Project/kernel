#pragma once

#include <stddef.h>

#include <kernel/fwd/KDevicePtr.hpp>
#include <kernel/kerror.hpp>

namespace kernel::io {
// Starts the async completion worker and opens the flight table. Until this
// succeeds, every KE_IO_*Async submission fails with NotInitialized.
kstd::error_code InitFlights() noexcept;

// Removal only, after the device gate closed: cancels the device's flights,
// runs the driver's QuiesceIo, and waits until every earlier flight has been
// notified. Thread context; never from a completion callback.
kstd::error_code QuiesceForRemoval(const KDevicePtr<KDevice>& device) noexcept;

// Removal only, after RemoveDevice succeeded and before the device resources
// are released: stops every producer still registered against the device and
// disconnects its tracked interrupts. Each one is a driver defect (RemoveDevice
// should have stopped it) and is logged. Returns their count.
size_t RundownProducers(const KDevicePtr<KDevice>& device) noexcept;

// Flight table size. Boot starts with kBootFlightSlots built-in slots.
inline constexpr uint32_t kBootFlightSlots = 64;
inline constexpr uint32_t kMinFlightSlots  = 16;
inline constexpr uint32_t kMaxFlightSlots  = 2048;

// Replaces the flight table with `count` slots. Only for a controlled point
// of boot: fails with Retry while any flight exists, and with InvalidArgument
// outside [kMinFlightSlots, kMaxFlightSlots]. Handles issued before stay stale.
kstd::error_code ResizeFlightTable(uint32_t count) noexcept;
// Reads LocalMachine/CurrentControlSet/System/IO/FlightSlots (UInt32) and
// resizes the table. A missing value keeps the current size. Call once, after
// the configuration manager has the LocalMachine hive and before boot drivers load.
void ConfigureFlightTable() noexcept;
// Current slot count.
uint32_t FlightSlotCount() noexcept;

namespace detail {
// Hosted tests only: opens the flight table without a worker thread. The test
// runs notifications itself with DrainCompletions().
void AcceptFlightsWithoutWorker() noexcept;
// Runs every ready notification on the calling thread. Returns the count.
size_t DrainCompletions() noexcept;
}// namespace detail
}// namespace kernel::io
