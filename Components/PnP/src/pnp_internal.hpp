#pragma once

#include "stdkrn.hpp"

#include <kernel/KDispatcherHeader.hpp>
#include <kernel/mutex.hpp>
#include <kernel/pnp/pnp_manager.hpp>
#include <kernel/resource.hpp>
#include <list.hpp>
#include <vector.hpp>

namespace kernel::pnp::detail {

struct PnpWorkItem {
  // Ids, not pointers: a queued item for a removed device fails to acquire.
  KDeviceId parent{};
  KDeviceId pdo{};
  // Cached CriticalDeviceDatabase service for a parked device.
  kstd::string service;
  // Class triggers already ran on the bare PDO.
  bool triggersRun = false;
  // Non-empty: a removal job. The stack (bottom first) was gated and marked
  // Removed by BeginStackRemoval; the worker finishes it (CompleteStackRemoval).
  // Holding the pointers keeps the zombie stack reachable until it drains.
  kstd::list<KDevicePtr<KDevice>> removal;
  // Re-queued after a grant release while StoppedConflicting.
  bool conflictRetry = false;
};

// Lock order: s_bindLock, then s_registryLock or s_queueLock.
extern Mutex s_bindLock;
extern Mutex s_queueLock;
extern kstd::list<PnpWorkItem> s_workQueue;
extern kstd::list<PnpWorkItem> s_unboundDevices;
extern KDispatcherHeader s_workAvailable;

void RequestDriverLoad(const kstd::string &service);
void ProcessDevice(const PnpWorkItem &item);

// StoppedConflicting retry (pnp_binding.cpp). ProcessDevice opens a
// ConflictWatch before it assigns resources and parks the device with its
// requirement windows on a conflict. The resource manager calls
// RetryConflictingDevices after it drops a grant; a parked device that is
// still present and StoppedConflicting is queued once, only when a released
// range collides with one of its windows. A device that conflicts again parks
// again.

// Every value one requirement descriptor can take: [start, end].
struct ConflictWindow {
  ResourceType type = ResourceType::Null;
  ResourceShare share = ResourceShare::DeviceExclusive;
  uint16_t flags = 0;
  uint32_t start = 0;
  uint32_t end = 0;
};

struct ConflictingDevice {
  PnpWorkItem item;
  kstd::vector<ConflictWindow> windows;
};

extern kstd::list<ConflictingDevice> s_conflictingDevices;

// The windows of every alternative (resource_manager.cpp).
kstd::vector<ConflictWindow> RequirementWindows(const IoResourceRequirementsList *requirements);

// Open from before an assignment until the park decision. Releases made while
// a watch is open are kept, so a release between a failed assignment and the
// park is not lost.
struct ConflictWatch {
  ConflictWatch();
  ~ConflictWatch();
  ConflictWatch(const ConflictWatch &) = delete;
  ConflictWatch &operator=(const ConflictWatch &) = delete;
  uint64_t sequence = 0;
};

void ParkConflictingDevice(const PnpWorkItem &item, kstd::vector<ConflictWindow> windows, const ConflictWatch &watch);
void RetryConflictingDevices(const CmResourceList &released);

// Removal phases (pnp_device_removal.cpp). Begin returns the stack to finish.
// `outcome` (optional) reports why nothing was claimed (see KE_IO_BeginStackRemoval).
kstd::list<KDevicePtr<KDevice>> BeginStackRemoval(const KDevicePtr<KDevice> &device, StackClaim *outcome = nullptr);
kstd::error_code CompleteStackRemoval(const kstd::list<KDevicePtr<KDevice>> &stack);
// True while a claimed removal of id has not completed.
bool IsRemovalInProgress(KDeviceId id);
// One bounded wait (100 ms) for any removal to complete; callers re-check.
void WaitForAnyRemovalCompletion();
// Monotonic count of completed removal jobs; snapshot it before starting.
uint64_t RemovalSequence();
// RemoveDevice error of id from a removal completed after `seq` (success if
// none). Lets KE_PNP_RemoveDeviceAndWait report another job's failure.
kstd::error_code RemovalFailureSince(KDeviceId id, uint64_t seq);

// Shared hive helpers (pnp_binding.cpp) used by both per-instance lookup and
// unified /Enum/Root enumeration.
kstd::error_code ReadHiveString(const KConfigurationKeyPtr &parent, const kstd::string_view &name, kstd::string &out);
bool IsEnumKeyDisabled(const KConfigurationKeyPtr &enumKey);
kstd::error_code ParseHiveUInt32(const kstd::string_view &text, uint32_t &out);
kstd::error_code ParseHiveRange(const kstd::string_view &text, uint32_t &start, uint32_t &end);

// Boot phase of an /Enum/Root/<entry> key (pnp_root_probe.cpp). An explicit
// Start (Boot, BootFallback, Automatic, LastResort) wins; otherwise entries
// with fixed resources are Automatic and the others Boot.
RootStartPhase ResolveRootPhase(const KConfigurationKeyPtr &entryKey);

// Root presence probe (pnp_root_probe.cpp). ProcessDevice resolves the plan
// from the Enum/Root entry, reserves the entry's LogConf grant, and only then
// runs the probe; the probe reads only a port inside that grant.
struct RootProbePlan {
  enum class Kind : uint8_t {
    None,   // no probe: ProbePort=none/false, or no ProbePort and no IoPorts
    Port,   // read `port`; 0xFF means absent
    Invalid,// malformed ProbePort: treated as not detected, no access
  };
  Kind kind = Kind::None;
  uint16_t port = 0;
};
RootProbePlan ResolveRootProbe(const KConfigurationKeyPtr &enumKey);
// True when the device is present. False (with no hardware access) when the
// plan is Invalid or the port is not inside a granted Port descriptor of pdo.
bool RunRootProbe(const KDevicePtr<KDevice> &pdo, const RootProbePlan &plan);
// The port reader used by RunRootProbe (HAL_IO_In8; hosted tests replace it).
extern uint8_t (*g_rootProbeRead)(uint16_t port);

}
