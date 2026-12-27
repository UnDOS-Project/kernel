#pragma once

#include <expected.hpp>

#include <kernel/__core.hpp>
#include <kernel/device.hpp>
#include <kernel/kobject/KDriverObject.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/KVolumeMountObject.hpp>
#include <kernel/kobject/KVttyObject.hpp>
#include <kernel/kobject/ObjectType.hpp>
#include <kernel/tty/tty.hpp>
#include <memory.hpp>
#include <span.hpp>

namespace kernel {
struct KVFSNode;
struct KFilesystemObject;
struct KIOObject;
struct KDispatcherHeader;

struct KIOOps {
  cfunc<kstd::error_code(KIOObject&, kstd::span<uint8_t>, size_t&)> Read;
  cfunc<kstd::error_code(KIOObject&, kstd::span<const uint8_t>, size_t&)> Write;
  cfunc<kstd::error_code(KIOObject&, uint32_t, kstd::span<const uint8_t>, kstd::span<uint8_t>, size_t&)> Control;
  cfunc<kstd::error_code(KIOObject&)> Close;
};

namespace io {
extern const KIOOps FileOps;
extern const KIOOps TtySinkOps;
extern const KIOOps TtySourceOps;
extern const KIOOps DeviceOps;
}// namespace io


// TODO: Rewrite this; I'd these not have methods
struct KIOObject : KObjectT<KIOObject, 1, TYPE_IO> {
  using KObjectT::KObjectT;

  enum class OpenMode : uint32_t {
    Read                = 0x01,
    Write               = 0x02,
    ReadWrite           = Read | Write,
    Append              = 0x04,
    Truncate            = 0x08,
    Create              = 0x10,
    Exclusive           = 0x20,
    Directory           = 0x40,
    SetBasicInformation = 0x80,
    Rename              = 0x100,
    Delete              = 0x200,
    CreateDirectory     = 0x400,
    Mount               = 0x800,
  };

  const KIOOps* ops{nullptr};
  // Optional waitable state (WaitForObject); owned by the stream provider.
  KDispatcherHeader* waitable{nullptr};
  KDeviceId device{};//< Backing device, if any; acquire with KE_IO_AcquireDevice
  tty::VttyPtr vtty{nullptr};
  // Keep the terminating NUL in addition to the maximum path length.
  kstd::static_string<MAX_PATH + 1> actualPath;
  KObjectPtr<KVolumeMountObject> mountPoint;
  kstd::unique_ptr<KVFSNode> vfsNode;
  uint32_t flags{0};
  bool fileHandleCreated{false};
  bool vfsOpenCounted{false};
  KIOObject* vfsNext{nullptr};
  KIOObject* vfsPrevious{nullptr};

  const KObjectPtr<KFilesystemObject>& FileSystem() const noexcept { return mountPoint->fileSystem; }

  uint64_t offset{0};
  OpenMode mode{OpenMode::ReadWrite};
  bool isClosed{false};
  bool isDeleted{false};
  bool blockingRead{false};
  bool ownsTtyEndpoint{true};
  bool ownsTtyAttachment{false};
  void* context{nullptr};

  ~KIOObject() override;

  kstd::error_code Read(kstd::span<uint8_t> buffer, size_t& transferred);
  kstd::error_code Write(kstd::span<const uint8_t> buffer, size_t& transferred);
  kstd::error_code Control(uint32_t code, kstd::span<const uint8_t> input, kstd::span<uint8_t> output, size_t& transferred);
  kstd::error_code Close();
};

inline KIOObject::OpenMode operator|(KIOObject::OpenMode a, KIOObject::OpenMode b) {
  return static_cast<KIOObject::OpenMode>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline bool operator&(KIOObject::OpenMode a, KIOObject::OpenMode b) {
  return (static_cast<uint32_t>(a) & static_cast<uint32_t>(b)) != 0;
}

DEFINE_KOBJECT_TRAITS(TYPE_IO, KIOObject);
}// namespace kernel
