#include "stdkrn.hpp"
#include <kernel/mutex.hpp>
#include <mutex.hpp>

namespace kernel::io {
// Defined in io.cpp; takes one acquisition that KE_IO_ReleaseDevice drops.
bool RetainDevice(KDevice& device) noexcept;
bool BeginDeviceRundown(KDevice& device) noexcept;
bool IsDeviceRundownStarted(const KDevice& device) noexcept;
void RegisterDevice(const KDevicePtr<KDevice>& device) noexcept;
void SignalRundown() noexcept;
void UnregisterDevice(KDeviceId id) noexcept;
}// namespace kernel::io

namespace {
// IO-private topology. KDevice holds no links to other devices; every
// parent/child and filter (vertical stack) relation lives here, guarded by
// s_deviceTopologyLock.
struct TopologyNode {
  kernel::KDevicePtr<kernel::KDevice> device{nullptr};
  TopologyNode* parent{nullptr};//< Near parent bus (optional)
  TopologyNode* lower{nullptr}; //< Device below this one (optional)
  TopologyNode* upper{nullptr}; //< Device above this one (optional)
  kstd::list<TopologyNode*> children{};
};

constinit kernel::Mutex s_deviceTopologyLock;
// Raised when a device under removal drops its last acquisition.
kernel::KDispatcherHeader s_rundownSignal{};
kstd::list<TopologyNode> s_nodes;

TopologyNode* FindNodeLocked(const kernel::KDeviceId id) {
  if (!id) return nullptr;

  for (auto& node: s_nodes)
    if (node.device->id == id) return &node;

  return nullptr;
}

TopologyNode* FindNodeLocked(const kernel::KDevicePtr<kernel::KDevice>& device) {
  return device
             ? FindNodeLocked(device->id)
             : nullptr;
}

TopologyNode* BottomOf(TopologyNode* node) {
  while (node && node->lower) node = node->lower;
  return node;
}

TopologyNode* TopOf(TopologyNode* node) {
  while (node && node->upper) node = node->upper;
  return node;
}

// True if any device of node's vertical stack has begun removal; such a
// stack must not gain filters or children that would escape its snapshot.
bool StackRemovingLocked(TopologyNode* node) {
  for (const auto* current = BottomOf(node); current; current = current->upper)
    if (kernel::io::IsDeviceRundownStarted(*current->device))
      return true;
  return false;
}

// True if any device of node's vertical stack is permanent (APM, i8042, ...).
bool StackHasPermanentLocked(TopologyNode* node) {
  for (const auto* current = BottomOf(node); current; current = current->upper) {
    if (current->device->permanent) {
      KE_Print("IO: refusing to remove permanent device {}", current->device->Name());
      return true;
    }
  }

  return false;
}

kernel::AcquiredDevice AcquireLocked(const TopologyNode* node) {
  // The removing bit lives in the device's run-down word; the CAS refuses
  // entry atomically once KE_IO_BeginDeviceRemoval has set it.
  if (!node || !kernel::io::RetainDevice(*node->device))
    return {};

  return kernel::AcquiredDevice::Adopt(node->device);
}

bool WouldCreateParentCycle(const TopologyNode* bus, const TopologyNode* child) {
  for (auto* current = bus; current; current = current->parent)
    if (current == child)
      return true;
  return false;
}

void CollectDeviceTreeOrderLocked(TopologyNode* bottom,
                                  kstd::list<kernel::KDevicePtr<kernel::KDevice>>& order) {
  for (auto* node = bottom; node; node = node->upper)
    for (auto* child: node->children) CollectDeviceTreeOrderLocked(BottomOf(child), order);

  for (const auto* node = TopOf(bottom); node; node = node->lower) {
    order.push_back(node->device);
    if (node == bottom)
      break;
  }
}

template<typename Select>
kernel::AcquiredDevice AcquireRelated(const kernel::KDeviceId id, Select select) {
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  return AcquireLocked(select(FindNodeLocked(id)));
}
}// namespace

void kernel::io::RegisterDevice(const KDevicePtr<KDevice>& device) noexcept {
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  s_nodes.emplace_back().device = device;
}

// Undoes RegisterDevice for a device whose creation failed before it was
// linked anywhere (no parent, stack or children yet).
void kernel::io::UnregisterDevice(const KDeviceId id) noexcept {
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  for (auto it = s_nodes.begin(); it != s_nodes.end(); ++it) {
    if (it->device->id == id) {
      s_nodes.erase(it);
      return;
    }
  }
}

void kernel::io::SignalRundown() noexcept { KE_EVENT_Signal(s_rundownSignal, true); }

// Detach clears the two-word id under this lock, so readers take it too and
// never observe a torn id.
UNDOS_KERNEL_API_DEF kernel::KDeviceId KE_IO_GetObjectDeviceId(const kernel::KDeviceObject& object) noexcept {
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  return object.device;
}

UNDOS_KERNEL_API_DEF void KE_IO_ClearObjectDeviceId(kernel::KDeviceObject& object) noexcept {
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  object.device = kernel::InvalidDeviceId;
}

UNDOS_KERNEL_API_DEF bool KE_IO_IsStackPermanent(const kernel::KDeviceId device) noexcept {
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  auto* node = FindNodeLocked(device);
  return node && StackHasPermanentLocked(node);
}

UNDOS_KERNEL_API_DEF bool KE_IO_SetPnpState(const kernel::KDevicePtr<kernel::KDevice>& device, const kernel::KPnpState state) noexcept {
  if (!device) return false;
  // Same lock as the removal claim, so the check and the write cannot
  // straddle BeginStackRemoval's "set bit + mark Removed".
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  if (kernel::io::IsDeviceRundownStarted(*device)) return false;
  device->pnpState = state;
  return true;
}

UNDOS_KERNEL_API_DEF bool KE_IO_BeginDeviceRemoval(const kernel::KDeviceId device) noexcept {
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  auto* node = FindNodeLocked(device);
  // Exactly one caller sets the run-down word's removing bit and owns the
  // removal; pnpState is updated under the topology lock for consistency.
  if (!node || StackHasPermanentLocked(node) || !kernel::io::BeginDeviceRundown(*node->device))
    return false;

  node->device->pnpState = kernel::KPnpState::Removed;
  return true;
}

UNDOS_KERNEL_API_DEF kstd::list<kernel::KDevicePtr<kernel::KDevice>> KE_IO_BeginStackRemoval(const kernel::KDeviceId device, kernel::StackClaim* outcome) noexcept {
  kstd::list<kernel::KDevicePtr<kernel::KDevice>> claimed;
  kernel::StackClaim ignored{};

  auto& why = outcome ? *outcome : ignored;
  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  auto* node = FindNodeLocked(device);

  if (!node) {
    why = kernel::StackClaim::Unknown;
    return claimed;
  }

  // Permanent devices (APM, i8042, ...) can't be torn down: refuse the whole stack.
  if (StackHasPermanentLocked(node)) {
    why = kernel::StackClaim::Permanent;
    return claimed;
  }

  // All or nothing: a stack partly owned by another removal is left to it, so
  // two callers can never split one stack's top-down teardown.
  if (StackRemovingLocked(node)) {
    why = kernel::StackClaim::AlreadyRemoving;
    return claimed;
  }

  why = kernel::StackClaim::Claimed;
  for (const auto* current = BottomOf(node); current; current = current->upper) {
    // Cannot fail: every bit was clear and setters hold this lock.
    (void) kernel::io::BeginDeviceRundown(*current->device);
    current->device->pnpState = kernel::KPnpState::Removed;
    claimed.push_back(current->device);
  }

  return claimed;
}

UNDOS_KERNEL_API_DEF void KE_IO_WaitForDeviceRundown(const kernel::KDevice& device, const uint32_t heldByCaller) noexcept {
  // Never called with s_deviceTopologyLock held: releases don't need it, but
  // a holder may be blocked on it while about to release.
  // Blocks on the run-down signal raised by the last release; the timeout
  // only bounds a missed wake-up and paces the diagnostic.
  uint32_t waits = 0;
  while (device.InFlightIoOperations() > heldByCaller) {
    (void) KE_SCHED_WaitForHeader(s_rundownSignal, kstd::chrono::milliseconds{100});
    if (++waits % 50 == 0)
      KE_Print("IO: removal of {} waiting on {} in-flight acquisition(s)", device.Name(),
               device.InFlightIoOperations() - heldByCaller);
  }
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KDevicePtr<kernel::KDevice>, kstd::error_code> KE_IO_AttachFilterDevice(
    const kernel::KDevicePtr<kernel::KDevice>& sourceDevice,
    const kernel::KDevicePtr<kernel::KDevice>& targetDevice) noexcept {
  if (!sourceDevice || !targetDevice)
    return kstd::unexpected(kernel::KernelError::InvalidArgument);

  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  auto* source = FindNodeLocked(sourceDevice);
  auto* target = FindNodeLocked(targetDevice);

  if (!source || !target || source == target) return kstd::unexpected(kernel::KernelError::InvalidArgument);
  if (source->lower || source->upper) return kstd::unexpected(kernel::KernelError::AlreadyAttached);

  if (StackRemovingLocked(target) || kernel::io::IsDeviceRundownStarted(*source->device))
    return kstd::unexpected(kernel::KernelError::DeviceNotReady);

  auto* top     = TopOf(target);
  top->upper    = source;
  source->lower = top;

  return top->device;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_AttachChildDevice(const kernel::KDevicePtr<kernel::KDeviceBus>& bus,
                                                              kernel::KDevicePtr<kernel::KDevice> child) noexcept {

  if (!bus || !child) return kernel::KernelError::InvalidArgument;

  {
    kstd::unique_lock topologyGuard(s_deviceTopologyLock);
    auto* busNode   = FindNodeLocked(bus->id);
    auto* childNode = FindNodeLocked(child);

    if (!busNode || !childNode) return kernel::KernelError::InvalidArgument;

    if (childNode->parent) [[unlikely]]
      return kernel::KernelError::AlreadyAttached;

    if (WouldCreateParentCycle(busNode, childNode))
      return kernel::KernelError::InvalidArgument;
    if (StackRemovingLocked(busNode) || StackRemovingLocked(childNode))
      return kernel::KernelError::DeviceNotReady;

    busNode->children.push_back(childNode);
    childNode->parent = busNode;
  }
  KE_Print("KE_IO_AttachChildDevice: Bus = {} Child = {}", bus->Name(), child->Name());

  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_DetachChildDevice(const kernel::KDevicePtr<kernel::KDeviceBus>& bus,
                                                              const kernel::KDevicePtr<kernel::KDevice>& child) noexcept {
  if (!bus || !child)
    return kernel::KernelError::InvalidArgument;

  {
    kstd::unique_lock topologyGuard(s_deviceTopologyLock);
    auto* busNode   = FindNodeLocked(bus->id);
    auto* childNode = FindNodeLocked(child);

    if (!busNode || !childNode || childNode->parent != busNode)
      return kernel::KernelError::InvalidArgument;

    bool found = false;

    for (auto it = busNode->children.begin(); it != busNode->children.end(); ++it) {
      if (*it == childNode) {
        busNode->children.erase(it);
        found = true;
        break;
      }
    }

    if (!found) return kernel::KernelError::InvalidArgument;

    childNode->parent = nullptr;
  }

  // Free the \Device name and clear its non-owning device pointer.
  // deviceObject stays for Name().
  if (child->deviceObject) {
    if (const auto removed = KE_OB_RemoveObject(KE_OB_GetDeviceDirectory(), child->deviceObject); removed) {
      KE_Print("KE_IO_DetachChildDevice: cannot remove name of {}: {}", child->Name(), removed.message());
    }

    kstd::unique_lock topologyGuard(s_deviceTopologyLock);// pairs with KE_IO_GetObjectDeviceId
    child->deviceObject->device = kernel::InvalidDeviceId;
  }

  return {};
}

UNDOS_KERNEL_API_DEF kernel::KDevicePtr<kernel::KDeviceBus> KE_IO_GetParentBus(
    const kernel::KDevicePtr<kernel::KDevice>& device) noexcept {
  if (!device) return nullptr;

  kstd::unique_lock topologyGuard(s_deviceTopologyLock);
  const auto* node = FindNodeLocked(device);

  if (!node || !node->parent) return nullptr;

  return node->parent->device.As<kernel::KDeviceBus>();
}

UNDOS_KERNEL_API_DEF kstd::list<kernel::KDevicePtr<kernel::KDevice>> KE_IO_GetDeviceStack(const kernel::KDevicePtr<kernel::KDevice>& device) noexcept {
  kstd::list<kernel::KDevicePtr<kernel::KDevice>> stack;
  if (!device) return stack;

  kstd::unique_lock topologyGuard(s_deviceTopologyLock);

  auto* node = FindNodeLocked(device);

  if (!node) {
    stack.push_back(device);
    return stack;
  }

  for (const auto* current = BottomOf(node); current; current = current->upper)
    stack.push_back(current->device);

  return stack;
}

UNDOS_KERNEL_API_DEF kstd::list<kernel::KDevicePtr<kernel::KDevice>> KE_IO_GetDeviceTreeOrder(
    const kernel::KDevicePtr<kernel::KDevice>& root) noexcept {
  kstd::list<kernel::KDevicePtr<kernel::KDevice>> order;
  if (!root) return order;

  kstd::unique_lock topologyGuard(s_deviceTopologyLock);

  auto* node = FindNodeLocked(root);
  if (!node) {
    order.push_back(root);
    return order;
  }

  CollectDeviceTreeOrderLocked(BottomOf(node), order);

  return order;
}

UNDOS_KERNEL_API_DEF kernel::AcquiredDevice KE_IO_AcquireDevice(kernel::KDeviceId device) noexcept {
  return AcquireRelated(device, [](TopologyNode* node) { return node; });
}

UNDOS_KERNEL_API_DEF kernel::AcquiredDevice KE_IO_AcquireParentBus(kernel::KDeviceId device) noexcept {
  return AcquireRelated(device, [](TopologyNode* node) -> TopologyNode* {
    const auto* bottom = BottomOf(node);
    return bottom ? bottom->parent : nullptr;
  });
}

UNDOS_KERNEL_API_DEF kernel::AcquiredDevice KE_IO_AcquireLowerDevice(kernel::KDeviceId device) noexcept {
  return AcquireRelated(device, [](TopologyNode* node) { return node ? node->lower : nullptr; });
}

UNDOS_KERNEL_API_DEF kernel::AcquiredDevice KE_IO_AcquireUpperDevice(kernel::KDeviceId device) noexcept {
  return AcquireRelated(device, [](TopologyNode* node) { return node ? node->upper : nullptr; });
}

UNDOS_KERNEL_API_DEF kernel::AcquiredDevice KE_IO_AcquireStackBottom(kernel::KDeviceId device) noexcept {
  return AcquireRelated(device, [](TopologyNode* node) { return BottomOf(node); });
}

UNDOS_KERNEL_API_DEF kernel::AcquiredDevice KE_IO_AcquireStackTop(kernel::KDeviceId device) noexcept {
  return AcquireRelated(device, [](TopologyNode* node) { return TopOf(node); });
}
