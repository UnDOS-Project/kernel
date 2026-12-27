#pragma once

#include <expected.hpp>
#include <list.hpp>
#include <mutex.hpp>

#include <kernel/KDispatcherHeader.hpp>
#include <kernel/__core.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KEventObject.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/KThreadObject.hpp>
#include <kernel/kobject/ObjectType.hpp>
#include <kernel/mutex.hpp>
#include <kernel/virtual_memory.hpp>

#if __STDC_HOSTED__
#include <new>
#endif

namespace kernel {
struct KSubsystemObject;

enum class KHandle : uint32_t {};

struct ProcessHandleTable {
  enum class HandleAccess : uint32_t {
    None                = 0,
    Read                = 1 << 0,
    Write               = 1 << 1,
    Execute             = 1 << 2,
    Duplicate           = 1 << 3,
    Close               = 1 << 4,
    SetBasicInformation = 1 << 5,
    Rename              = 1 << 6,
    Delete              = 1 << 7,
    All                 = 0xFFFFFFFF
  };
  enum class HandleFlags : uint32_t {
    None             = 0,
    Inheritable      = 1 << 0,
    ProtectFromClose = 1 << 1,
  };
  struct EntryView {
    KHandle handle;
    KObjectPtr<KObject> object;
    HandleAccess access;
    HandleFlags flags;
  };

  private:
  struct Lifetime {
    EntryView view;
    alignas(4) uint32_t references{1};
  };
  static void Retain(Lifetime* life) noexcept;
  static void Release(Lifetime* life) noexcept;

  public:
  class Pin {
public:
    Pin()                      = default;
    Pin(const Pin&)            = delete;
    Pin& operator=(const Pin&) = delete;
    Pin(Pin&& other) noexcept : life_(other.life_) { other.life_ = nullptr; }
    Pin& operator=(Pin&& other) noexcept {
      if (this != &other) {
        Release(life_);
        life_       = other.life_;
        other.life_ = nullptr;
      }
      return *this;
    }
    ~Pin() { Release(life_); }
    explicit operator bool() const noexcept { return life_ != nullptr; }
    bool operator==(decltype(nullptr)) const noexcept { return !life_; }
    bool operator!=(decltype(nullptr)) const noexcept { return life_ != nullptr; }
    const EntryView* operator->() const noexcept { return &life_->view; }

private:
    friend struct ProcessHandleTable;
    explicit Pin(Lifetime* life) noexcept : life_(life) {}
    Lifetime* life_{nullptr};
  };

  private:
  struct Entry {
    KHandle handle{};
    Lifetime* life{nullptr};
    uint64_t reservation{0};
  };

  public:
  // Opaque proof of one Reserve() call: the slot number plus a per-table
  // identity, so a stale token cannot name a later entry that reuses the slot.
  class Reservation {
public:
    Reservation() = default;

private:
    friend struct ProcessHandleTable;
    Reservation(KHandle handle, uint64_t identity) : handle_(handle), identity_(identity) {}
    KHandle handle_{};
    uint64_t identity_{0};
  };

  using NodeAllocator = void* (*)(size_t) noexcept;
  static void* AllocateNode(size_t size) noexcept;

  explicit ProcessHandleTable(NodeAllocator allocator         = &AllocateNode,
                              NodeAllocator lifetimeAllocator = &AllocateNode) noexcept;
  ~ProcessHandleTable();

  kstd::expected<KHandle, kstd::error_code> Allocate(const KObjectPtr<KObject>& obj,
                                                     HandleAccess access,
                                                     HandleFlags flags);

  kstd::expected<Reservation, kstd::error_code> Reserve(HandleAccess access, HandleFlags flags);

  // Publishes an object in a reservation. Never allocates. Fails only for a
  // token that no longer names its own unbound reservation, or a null object.
  kstd::expected<KHandle, kstd::error_code> Bind(const Reservation& token,
                                                 const KObjectPtr<KObject>& obj);

  // Releases an unbound reservation; a stale token changes nothing.
  kstd::error_code Cancel(const Reservation& token);
  Pin Lookup(KHandle h) const;
  bool HasAccess(KHandle h, HandleAccess required) const;
  kstd::error_code Close(KHandle h, const Pin* expected = nullptr);
  void CloseAllForExit() noexcept;
  bool Empty() const noexcept;
  size_t Size() const noexcept;
  Pin NextInherited(uint64_t& cursor) const;

  private:
  kstd::expected<KHandle, kstd::error_code> AllocateEntry(
      HandleAccess access, HandleFlags flags, uint64_t& identity);
  mutable kernel::Mutex mutex_{};
  kstd::list<Entry> entries;
  kstd::list<Entry> free_list;
  uint32_t next_raw_handle{0};
  uint64_t next_reservation{0};
  bool exiting_{false};
  NodeAllocator allocator_;
  NodeAllocator lifetimeAllocator_;
};

// Process Control Block (EPROCESS-style). Owns the isolated address space and
// the thread(s) running inside it. Platform-agnostic: all HAL-specific state
// lives inside vmm::AddressSpace / KThreadObject.
struct KProcessObject : KObjectT<KProcessObject, 1, TYPE_PROCESS> {
  using KObjectT::KObjectT;
  ~KProcessObject() override;
  // Exiting: teardown in progress, reject new work. Terminated: fully torn down.
  enum class State : uint8_t { Running,
                               Exiting,
                               Terminated };

  vmm::AddressSpace address_space{};
  uint32_t pid{0};
  uint64_t incarnation{0};
  uint64_t cpuTicks{0};
  uint64_t userTicks{0};
  uint64_t kernelTicks{0};
  KObjectPtr<KThreadObject> main_thread;
  // Live user threads (guarded by the process-directory lock). On exit the
  // process is marked Exiting; every thread retires itself the next time it
  // enters or leaves the kernel, and the last one out tears the process down.
  static constexpr uint32_t MaxThreads = 32;
  KThreadObject* threads[MaxThreads]{};
  uint32_t live_threads{0};
  KObjectPtr<KSubsystemObject> subsystem;
  int32_t exit_code{0};
  State state{State::Running};
  // Signalled (manual-reset) when the process exits.
  KDispatcherHeader exitHeader;
  // Loader completion, not process exit. Exit before completion signals failure.
  KObjectPtr<KEventObject> startupEvent;
  bool startupReady{false};

  ProcessHandleTable handles;
  // Component-owned per-process state (GFX: device contexts, font resources).

  kstd::error_code InheritHandlesFrom(ProcessHandleTable& parentHandles);
};

DEFINE_KOBJECT_TRAITS(TYPE_PROCESS, KProcessObject);

inline ProcessHandleTable::HandleAccess operator|(ProcessHandleTable::HandleAccess a, ProcessHandleTable::HandleAccess b) {
  return static_cast<ProcessHandleTable::HandleAccess>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline bool operator&(ProcessHandleTable::HandleAccess a, ProcessHandleTable::HandleAccess b) {
  return (static_cast<uint32_t>(a) & static_cast<uint32_t>(b)) != 0;
}


}// namespace kernel
