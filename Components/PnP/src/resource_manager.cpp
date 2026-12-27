
#include <kernel/pnp/resource_manager.hpp>

#include <Kernel.hpp>
#include <mutex.hpp>
#include <new.hpp>

#include "pnp_internal.hpp"

namespace {

using kernel::CmPartialResourceDescriptor;
using kernel::CmResourceList;
using kernel::IoResourceList;
using kernel::IoResourceRequirementsList;
using kernel::ResourceOption;
using kernel::ResourceShare;
using kernel::ResourceType;

// A device's grant: the resources it was reserved. The registry doubles as the
// global "already reserved" state the reservation core checks against.
struct ResourceAssignment : kernel::common::Link<ResourceAssignment> {
  kernel::KDeviceId device{};// owner; compared by id, never dereferenced
  CmResourceList granted;
};

kernel::common::DoubleList<ResourceAssignment> s_assignments;
// Guards s_assignments: synchronous removal (KE_PNP_RemoveDeviceAndWait)
// releases grants on arbitrary threads while the PnP worker assigns.
constinit kernel::Mutex s_assignmentsLock;

// The device's grant, unlinked from s_assignments, or nullptr.
ResourceAssignment *ReleaseLocked(const kernel::KDevicePtr<kernel::KDevice> &device);

ResourceAssignment *FindAssignment(const kernel::KDevicePtr<kernel::KDevice> &device) {
  if (!device || !device->id) return nullptr;
  for (const auto s_assignment: s_assignments) {
    if (s_assignment->device == device->id) return s_assignment;
  }
  return nullptr;
}

void FreeCmDescriptors(kernel::common::DoubleList<CmPartialResourceDescriptor> &list) {
  while (!list.empty()) {
    auto *d = &list.front();
    list.pop_front();
    KE_Free(d);
  }
}

void DestroyAssignment(ResourceAssignment *node) {
  FreeCmDescriptors(node->granted.descriptors);
  node->~ResourceAssignment();
  KE_Free(node);
}

// Declared before the lock guard, so PnP sees the released ranges after
// s_assignmentsLock is dropped; the grant is freed after that.
struct RetryConflictsAfterUnlock {
  ResourceAssignment *released = nullptr;
  ~RetryConflictsAfterUnlock() {
    if (!released) return;
    kernel::pnp::detail::RetryConflictingDevices(released->granted);
    DestroyAssignment(released);
  }
};

kstd::error_code AddDescriptor(IoResourceList *alt, ResourceType type, uint32_t start, uint32_t length, ResourceOption option, ResourceShare share) {
  if (!alt) return kernel::KernelError::InvalidArgument;
  auto *d = static_cast<kernel::IoResourceDescriptor *>(KE_Malloc(sizeof(kernel::IoResourceDescriptor)));
  if (!d) return kernel::KernelError::OutOfMemory;
  new (d) kernel::IoResourceDescriptor();
  d->type = type;
  d->share = share;
  d->option = option;
  d->start = start;
  d->end = start + (length ? length - 1 : 0);
  d->length = length;
  d->alignment = 1;
  alt->descriptors.push_back(d);
  return {};
}

kstd::error_code AddRangeDescriptor(IoResourceList *alt, ResourceType type, uint32_t min, uint32_t max, uint32_t length, uint32_t alignment, ResourceOption option, ResourceShare share) {
  if (!alt || min > max || length == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0) return kernel::KernelError::InvalidArgument;
  if (max - min < length - 1) return kernel::KernelError::InvalidArgument;
  auto *d = static_cast<kernel::IoResourceDescriptor *>(KE_Malloc(sizeof(kernel::IoResourceDescriptor)));
  if (!d) return kernel::KernelError::OutOfMemory;
  new (d) kernel::IoResourceDescriptor();
  d->type = type;
  d->share = share;
  d->option = option;
  d->start = min;
  d->end = max;
  d->length = length;
  d->alignment = alignment;
  alt->descriptors.push_back(d);
  return {};
}

CmPartialResourceDescriptor *AllocCm() {
  auto *n = static_cast<CmPartialResourceDescriptor *>(KE_Malloc(sizeof(CmPartialResourceDescriptor)));
  if (n) new (n) CmPartialResourceDescriptor();
  return n;
}

}// namespace

namespace kernel::resource {
void init() {
  while (!s_assignments.empty()) {
    auto *node = &s_assignments.front();
    s_assignments.pop_front();
    DestroyAssignment(node);
  }
}
}// namespace kernel::resource

// region Builders
UNDOS_KERNEL_API_DEF kstd::expected<IoResourceRequirementsList *, kstd::error_code> KE_RES_CreateRequirementsList(kernel::DeviceType interfaceType) noexcept {
  auto *list = static_cast<IoResourceRequirementsList *>(KE_Malloc(sizeof(IoResourceRequirementsList)));
  if (!list) return kstd::unexpected(kernel::KernelError::OutOfMemory);
  new (list) IoResourceRequirementsList();
  list->interfaceType = interfaceType;
  return list;
}

UNDOS_KERNEL_API_DEF kstd::expected<IoResourceList *, kstd::error_code> KE_RES_AddAlternative(IoResourceRequirementsList *list) noexcept {
  if (!list) return kstd::unexpected(kernel::KernelError::InvalidArgument);
  auto *alt = static_cast<IoResourceList *>(KE_Malloc(sizeof(IoResourceList)));
  if (!alt) return kstd::unexpected(kernel::KernelError::OutOfMemory);
  new (alt) IoResourceList();
  list->alternatives.push_back(alt);
  return alt;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddPort(IoResourceList *alt, uint32_t start, uint32_t length, ResourceOption option, ResourceShare share) noexcept {
  return AddDescriptor(alt, ResourceType::Port, start, length, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddInterrupt(IoResourceList *alt, uint32_t vector, ResourceOption option, ResourceShare share) noexcept {
  return AddDescriptor(alt, ResourceType::Interrupt, vector, 1, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddMemory(IoResourceList *alt, uint32_t start, uint32_t length, ResourceOption option, ResourceShare share) noexcept {
  return AddDescriptor(alt, ResourceType::Memory, start, length, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddDma(IoResourceList *alt, uint32_t channel, ResourceOption option, ResourceShare share) noexcept {
  return AddDescriptor(alt, ResourceType::Dma, channel, 1, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddPortRange(IoResourceList *alt, uint32_t min, uint32_t max, uint32_t length, uint32_t alignment, ResourceOption option, ResourceShare share) noexcept {
  return AddRangeDescriptor(alt, ResourceType::Port, min, max, length, alignment, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddMemoryRange(IoResourceList *alt, uint32_t min, uint32_t max, uint32_t length, uint32_t alignment, ResourceOption option, ResourceShare share) noexcept {
  return AddRangeDescriptor(alt, ResourceType::Memory, min, max, length, alignment, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddInterruptRange(IoResourceList *alt, uint32_t minIrq, uint32_t maxIrq, ResourceOption option, ResourceShare share) noexcept {
  return AddRangeDescriptor(alt, ResourceType::Interrupt, minIrq, maxIrq, 1, 1, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddDmaRange(IoResourceList *alt, uint32_t minChannel, uint32_t maxChannel, ResourceOption option, ResourceShare share) noexcept {
  return AddRangeDescriptor(alt, ResourceType::Dma, minChannel, maxChannel, 1, 1, option, share);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_SetLastDescriptorFlags(IoResourceList *alt, uint16_t flags) noexcept {
  if (!alt || alt->descriptors.empty()) return kernel::KernelError::InvalidArgument;
  alt->descriptors.back().flags |= flags;
  return {};
}

UNDOS_KERNEL_API_DEF void KE_RES_FreeRequirementsList(IoResourceRequirementsList *list) noexcept {
  if (!list) return;
  while (!list->alternatives.empty()) {
    auto *alt = &list->alternatives.front();
    list->alternatives.pop_front();
    while (!alt->descriptors.empty()) {
      auto *d = &alt->descriptors.front();
      alt->descriptors.pop_front();
      KE_Free(d);
    }
    alt->descriptors.~DoubleList();
    KE_Free(alt);
  }
  list->alternatives.~DoubleList();
  KE_Free(list);
}

// endregion

// region Assignment / lookup
UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AssignResources(const kernel::KDevicePtr<kernel::KDevice> &device, IoResourceRequirementsList *requirements) noexcept {
  if (!device || !device->id) return kernel::KernelError::InvalidArgument;

  RetryConflictsAfterUnlock retry;
  kstd::unique_lock guard(s_assignmentsLock);
  // Re-assignment: drop any previous grant so it does not conflict with itself
  // and is not double-counted in the reserved set.
  retry.released = ReleaseLocked(device);

  auto *assignment = static_cast<ResourceAssignment *>(KE_Malloc(sizeof(ResourceAssignment)));
  if (!assignment) return kernel::KernelError::OutOfMemory;
  new (assignment) ResourceAssignment();
  assignment->device = device->id;

  // No requirements -> success with an empty grant.
  if (!requirements || requirements->alternatives.empty()) {
    s_assignments.push_back(assignment);
    return {};
  }

  // Flatten every existing grant into a temporary reserved set (copies, so the
  // originals keep their list linkage).
  kernel::common::DoubleList<CmPartialResourceDescriptor> reserved;
  bool oom = false;
  for (auto it = s_assignments.begin(); it != s_assignments.end() && !oom; ++it) {
    for (const auto &descriptor: it->granted.descriptors) {
      auto *copy = static_cast<CmPartialResourceDescriptor *>(KE_Malloc(sizeof(CmPartialResourceDescriptor)));
      if (!copy) {
        oom = true;
        break;
      }
      new (copy) CmPartialResourceDescriptor();
      copy->type = descriptor->type;
      copy->share = descriptor->share;
      copy->flags = descriptor->flags;
      copy->start = descriptor->start;
      copy->length = descriptor->length;
      copy->translatedStart = descriptor->translatedStart;
      reserved.push_back(copy);
    }
  }

  // Global arbiter: try every alternative in order, keep the first that fits
  // completely. KDeviceBus::arbiter is not consulted yet.
  kstd::error_code status = kernel::KernelError::OutOfMemory;
  if (!oom) {
    bool anyOom = false;
    status = kernel::KernelError::ResourceConflict;
    for (const auto alt: requirements->alternatives) {
      const kstd::error_code result = kernel::resource::TryAssignAlternative(
          *alt, reserved, assignment->granted, AllocCm,
          [](CmPartialResourceDescriptor *n) { KE_Free(n); });
      if (!result) {
        status = {};
        break;
      }
      if (result == kernel::KernelError::OutOfMemory) anyOom = true;
    }
    if (status && anyOom) status = kernel::KernelError::OutOfMemory;
  }

  FreeCmDescriptors(reserved);

  if (status) {
    DestroyAssignment(assignment);
    return status;
  }

  s_assignments.push_back(assignment);
  return {};
}

UNDOS_KERNEL_API_DEF const CmResourceList *KE_RES_GetAssignedResources(const kernel::KDevicePtr<kernel::KDevice> &device) noexcept {
  kstd::unique_lock guard(s_assignmentsLock);
  const auto *a = FindAssignment(device);
  return a ? &a->granted : nullptr;
}

UNDOS_KERNEL_API_DEF const CmPartialResourceDescriptor *KE_RES_FindAssigned(const kernel::KDevicePtr<kernel::KDevice> &device, ResourceType type, size_t index) noexcept {
  kstd::unique_lock guard(s_assignmentsLock);
  auto *a = FindAssignment(device);
  if (!a) return nullptr;
  size_t seen = 0;
  for (const auto descriptor: a->granted.descriptors) {
    if (descriptor->type != type) continue;
    if (seen == index) return descriptor;
    ++seen;
  }
  return nullptr;
}

UNDOS_KERNEL_API_DEF bool KE_RES_CopyAssigned(const kernel::KDevicePtr<kernel::KDevice> &device, ResourceType type, size_t index, CmPartialResourceDescriptor &out) noexcept {
  kstd::unique_lock guard(s_assignmentsLock);
  auto *a = FindAssignment(device);
  if (!a) return false;
  size_t seen = 0;
  for (const auto descriptor: a->granted.descriptors) {
    if (descriptor->type != type) continue;
    if (seen++ != index) continue;
    out.type = descriptor->type;
    out.share = descriptor->share;
    out.flags = descriptor->flags;
    out.start = descriptor->start;
    out.length = descriptor->length;
    out.translatedStart = descriptor->translatedStart;
    return true;
  }
  return false;
}

UNDOS_KERNEL_API_DEF void KE_RES_ReleaseResources(const kernel::KDevicePtr<kernel::KDevice> &device) noexcept {
  RetryConflictsAfterUnlock retry;
  kstd::unique_lock guard(s_assignmentsLock);
  retry.released = ReleaseLocked(device);
}

namespace {
ResourceAssignment *ReleaseLocked(const kernel::KDevicePtr<kernel::KDevice> &device) {
  if (!device) return nullptr;
  auto *node = FindAssignment(device);
  if (!node) return nullptr;
  s_assignments.remove(node);
  return node;
}
}// namespace

kstd::vector<kernel::pnp::detail::ConflictWindow> kernel::pnp::detail::RequirementWindows(
    const IoResourceRequirementsList *requirements) {
  kstd::vector<ConflictWindow> windows;
  if (!requirements) return windows;
  for (const auto alt: requirements->alternatives) {
    for (const auto d: alt->descriptors) {
      // A Fixed descriptor (or a window narrower than its length) has one
      // candidate, as in kernel::resource::FindFree.
      const uint32_t length = d->length ? d->length : 1;
      const bool single = d->option == ResourceOption::Fixed || d->end < d->start || d->end - d->start < length - 1;
      windows.push_back({.type = d->type,
                         .share = d->share,
                         .flags = d->flags,
                         .start = d->start,
                         .end = single ? kernel::resource::SpanEnd(d->start, length) : d->end});
    }
  }
  return windows;
}

// endregion
