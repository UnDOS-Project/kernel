#pragma once

#include <atomic.hpp>
#include <kernel/__core.hpp>
#include <kernel/data_buffer.hpp>
#include <kernel/event_broadcast.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/mutex.hpp>

namespace kernel {
struct KVFSNode;
struct KFilesystemObject;
struct KIOObject;

struct KVolumeMountObject : KObjectT<KVolumeMountObject, 1, TYPE_VOLUME_MOUNT> {
  using KObjectT::KObjectT;
  ~KVolumeMountObject() override;
  KDeviceId volume{};                      //< Partition; acquire with KE_IO_AcquireDevice
  KObjectPtr<KFilesystemObject> fileSystem;//< Filesystem driver used

  DataBuffer driverExtension;

  uint32_t serialNumber;
  kstd::static_string<32> volumeLabel;

  // Atomic so the directory scan may read them unlocked; writes and the
  // check-and-clear that decides who unmounts happen under fileMutex.
  kstd::atomic<bool> isMounted{false};
  bool isLocked;
  bool isExclusive;
  Mutex fileMutex;
  uint32_t openFileCount{0};
  KIOObject* openFiles{nullptr};
  // Set when the volume device was removed under the mount (e.g. a floppy
  // swap): the mount was force-unmounted and every open file returns
  // MediaChanged until it is closed.
  kstd::atomic<bool> mediaGone{false};
  // Protected by fileMutex; set as soon as a media verification detects a swap.
  bool mediaInvalid{false};
  event::EventInterestToken volumeInterest;
};

DEFINE_KOBJECT_TRAITS(TYPE_VOLUME_MOUNT, KVolumeMountObject);
}// namespace kernel
