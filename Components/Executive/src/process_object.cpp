#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KSubsystemObject.hpp>

namespace kernel {

KProcessObject::~KProcessObject() = default;

void ProcessHandleTable::Retain(Lifetime *life) noexcept {
  (void)HAL_ATOMIC_FetchAdd32(VirtualAddress::from_ptr(&life->references), 1,
                              PlatformMemoryOrder::AcquireRelease);
}

void ProcessHandleTable::Release(Lifetime *life) noexcept {
  if (!life) return;
  if (HAL_ATOMIC_FetchAdd32(VirtualAddress::from_ptr(&life->references),
                            UINT32_MAX, PlatformMemoryOrder::AcquireRelease) == 1) {
    const KObjectPtr<KObject> object = life->view.object;
    if (object) {
      const auto previous = object->handle_count.fetch_add(UINT32_MAX, kstd::memory_order_acq_rel);
      if (previous == 1) object->OnLastHandleClosed();
    }
    life->~Lifetime();
    ::operator delete(life);
  }
}

void *ProcessHandleTable::AllocateNode(size_t size) noexcept {
#if __STDC_HOSTED__
  return ::operator new(size, std::nothrow);
#else
  return KE_Malloc(size);
#endif
}

ProcessHandleTable::ProcessHandleTable(NodeAllocator allocator, NodeAllocator lifetimeAllocator) noexcept
    : allocator_(allocator ? allocator : &AllocateNode),
      lifetimeAllocator_(lifetimeAllocator ? lifetimeAllocator : &AllocateNode) {}

ProcessHandleTable::~ProcessHandleTable() { CloseAllForExit(); }

kstd::expected<KHandle, kstd::error_code> ProcessHandleTable::Allocate(const KObjectPtr<KObject> &obj,
                                                                       HandleAccess access,
                                                                       HandleFlags flags) {
  if (!obj) return kstd::unexpected(KernelError::InvalidArgument);
  const auto reservation = Reserve(access, flags);
  if (!reservation) return kstd::unexpected(reservation.error());
  auto handle = Bind(*reservation, obj);
  if (!handle) (void)Cancel(*reservation);
  return handle;
}

kstd::expected<ProcessHandleTable::Reservation, kstd::error_code>
ProcessHandleTable::Reserve(HandleAccess access, HandleFlags flags) {
  uint64_t identity = 0;
  const auto handle = AllocateEntry(access, flags, identity);
  if (!handle) return kstd::unexpected(handle.error());
  return Reservation{*handle, identity};
}

kstd::expected<KHandle, kstd::error_code> ProcessHandleTable::Bind(const Reservation &token,
                                                                   const KObjectPtr<KObject> &obj) {
  if (!obj) return kstd::unexpected(KernelError::InvalidArgument);
  kstd::unique_lock lock(mutex_);
  for (auto &entry : entries) {
    if (token.identity_ && entry.reservation == token.identity_ &&
        entry.handle == token.handle_) {
      entry.life->view.object = obj;
      obj->handle_count.fetch_add(1, kstd::memory_order_relaxed);
      entry.reservation = 0;
      return entry.handle;
    }
  }
  return kstd::unexpected(KernelError::InvalidHandle);
}

kstd::error_code ProcessHandleTable::Cancel(const Reservation &token) {
  Lifetime *removed = nullptr;
  {
    kstd::unique_lock lock(mutex_);
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      if (token.identity_ && it->reservation == token.identity_ && it->handle == token.handle_) {
        removed = it->life;
        it->life = nullptr;
        it->reservation = 0;
        free_list.splice_back(entries, it);
        break;
      }
    }
  }
  if (!removed) return KernelError::InvalidHandle;
  Release(removed);
  return {};
}

ProcessHandleTable::Pin ProcessHandleTable::Lookup(KHandle h) const {
  kstd::unique_lock lock(mutex_);
  for (const auto &entry: entries) {
    if (entry.handle == h && !entry.reservation) {
      Retain(entry.life);
      return Pin(entry.life);
    }
  }
  return {};
}

bool ProcessHandleTable::HasAccess(KHandle h, HandleAccess required) const {
  const auto entry = Lookup(h);
  return entry && (static_cast<uint32_t>(entry->access) & static_cast<uint32_t>(required)) == static_cast<uint32_t>(required);
}

kstd::error_code ProcessHandleTable::Close(KHandle h, const Pin *expected) {
  Lifetime *removed = nullptr;
  {
    kstd::unique_lock lock(mutex_);
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      if (it->handle == h && !it->reservation) {
        if (expected && expected->life_ != it->life) return KernelError::InvalidHandle;
        if ((static_cast<uint32_t>(it->life->view.flags) & static_cast<uint32_t>(HandleFlags::ProtectFromClose)) != 0)
          return KernelError::AccessDenied;
        removed = it->life;
        it->life = nullptr;
        free_list.splice_back(entries, it);
        break;
      }
    }
  }
  if (!removed) return KernelError::InvalidHandle;
  Release(removed);
  return {};
}

void ProcessHandleTable::CloseAllForExit() noexcept {
  kstd::list<Entry> removed, free;
  {
    kstd::unique_lock lock(mutex_);
    exiting_ = true;
    removed.swap(entries);
    free.swap(free_list);
  }
  for (auto &entry : removed) Release(entry.life);
}

bool ProcessHandleTable::Empty() const noexcept {
  kstd::unique_lock lock(mutex_);
  return entries.empty();
}

size_t ProcessHandleTable::Size() const noexcept {
  kstd::unique_lock lock(mutex_);
  return entries.size();
}

ProcessHandleTable::Pin ProcessHandleTable::NextInherited(uint64_t &cursor) const {
  kstd::unique_lock lock(mutex_);
  Entry const *selected = nullptr;
  for (const auto &entry : entries) {
    const auto raw = static_cast<uint32_t>(entry.handle);
    if (!entry.reservation && raw >= cursor &&
        (static_cast<uint32_t>(entry.life->view.flags) &
         static_cast<uint32_t>(HandleFlags::Inheritable)) &&
        (!selected || raw < static_cast<uint32_t>(selected->handle)))
      selected = &entry;
  }
  if (!selected) return {};
  cursor = static_cast<uint64_t>(static_cast<uint32_t>(selected->handle)) + 1;
  Retain(selected->life);
  return Pin(selected->life);
}

kstd::expected<KHandle, kstd::error_code> ProcessHandleTable::AllocateEntry(
    HandleAccess access, HandleFlags flags, uint64_t &identity) {
  void *storage = lifetimeAllocator_(sizeof(Lifetime));
  if (!storage) return kstd::unexpected(KernelError::OutOfMemory);
  auto *life = ::new (storage) Lifetime{.view = {.handle = {}, .object = nullptr,
                                                  .access = access, .flags = flags}};
  kstd::list<Entry> staged;
  const bool stagedNode = staged.try_push_back(Entry{}, allocator_);
  kstd::error_code status{};
  KHandle handle{};
  {
    kstd::unique_lock lock(mutex_);
    if (exiting_) status = KernelError::InvalidState;
    else if (next_reservation == UINT64_MAX)
      status = KernelError::ResourceLimitExceeded;
    else if (free_list.empty() && next_raw_handle == UINT32_MAX)
      status = KernelError::ResourceLimitExceeded;
    else if (free_list.empty() && !stagedNode)
      status = KernelError::OutOfMemory;
    else {
      if (!free_list.empty())
        entries.splice_back(free_list, free_list.begin());
      else {
        staged.front().handle = static_cast<KHandle>(next_raw_handle++);
        entries.splice_back(staged, staged.begin());
      }
      auto &entry = entries.back();
      entry.life = life;
      entry.reservation = ++next_reservation;
      identity = entry.reservation;
      handle = entry.handle;
      life->view.handle = handle;
    }
  }
  if (status) {
    Release(life);
    return kstd::unexpected(status);
  }
  return handle;
}

kstd::error_code KProcessObject::InheritHandlesFrom(ProcessHandleTable &parentHandles) {
  uint64_t cursor = 0;
  for (;;) {
    auto entry = parentHandles.NextInherited(cursor);
    if (!entry) break;
    auto inheritedHandle = handles.Allocate(entry->object, entry->access, entry->flags);
    if (!inheritedHandle) {
      handles.CloseAllForExit();
      return inheritedHandle.error();
    }
  }
  return KernelError::Success;
}

} // namespace kernel
