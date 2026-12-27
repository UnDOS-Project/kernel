#pragma once

// Device-tree walk for system power transitions. Depends on the device model
// only, so the hosted tests compile power_tree.cpp directly.

#include <kernel/device.hpp>
#include <kernel/kerror.hpp>
#include <list.hpp>

namespace kernel::power {
using DeviceList = kstd::list<KDevicePtr<KDevice>>;

enum class TreeMode : uint8_t {
  // Every Started device must have Suspend and Resume; otherwise nothing is
  // suspended and Unsupported is returned.
  Suspend,
  // Devices without callbacks are skipped (the machine is going off anyway).
  Shutdown,
};

// Appends every device in suspend order: for each device stack, the
// children of every bus in it come first, then the stack from top to bottom.
// Resume order is the reverse.
void CollectSuspendOrder(const KDevicePtr<KDevice> &root, DeviceList &out);

// Suspends the tree under `root`. On success `suspended` holds the devices
// now in D3, in suspend order. If a Suspend callback fails, the devices
// already suspended are resumed, `suspended` is left empty and the driver's
// error is returned.
kstd::error_code SuspendTree(const KDevicePtr<KDevice> &root, TreeMode mode, DeviceList &suspended);

// Resumes `suspended` in reverse order (parents first) and clears it. A
// Resume failure is not fatal: the device is left in D3 and the walk goes on.
// Returns the number of devices that failed to resume.
size_t ResumeDevices(DeviceList &suspended);
}// namespace kernel::power
