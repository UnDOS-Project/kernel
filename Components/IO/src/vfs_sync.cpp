#include "vfs_internal.hpp"

#include <kernel/object_manager.hpp>

#include "stdkrn.hpp"
#include <mutex.hpp>

using kernel::vfs::detail::s_vfsDirLock;

namespace kernel::vfs::detail {
kstd::error_code verifyMountMediaLocked(const KObjectPtr<KVolumeMountObject>& mount) {
  if (mount->mediaGone || mount->mediaInvalid || !mount->isMounted)
    return KernelError::MediaChanged;
  if (!mount->volume) return {};
  KDiskMediaInfo information{};
  const auto status = KE_IO_GetMediaInfo(mount->volume, information);
  if (status == KernelError::MediaChanged) mount->mediaInvalid = true;
  return status;
}
}// namespace kernel::vfs::detail

namespace {
// Caller holds mount->fileMutex.
kstd::error_code SyncMountLocked(const kernel::KObjectPtr<kernel::KVolumeMountObject>& mount) {
  if (mount->mediaGone || mount->mediaInvalid) return kernel::KernelError::MediaChanged;
  if (!mount->isMounted || !mount->fileSystem) return kernel::KernelError::DeviceNotReady;
  if (mount->fileSystem->SyncVolume) return mount->fileSystem->SyncVolume(mount);
  if (!mount->volume) return {};

  return KE_IO_FlushMedia(mount->volume);
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_Sync(const kernel::KObjectPtr<kernel::KVolumeMountObject>& mount) noexcept {
  if (!mount) return kernel::KernelError::InvalidArgument;

  kstd::unique_lock lock(mount->fileMutex);
  return SyncMountLocked(mount);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_SyncFile(const kernel::KObjectPtr<kernel::KIOObject>& file) noexcept {
  if (!file) [[unlikely]]
    return kernel::KernelError::InvalidHandle;
  if (file->ops != &kernel::io::FileOps) [[unlikely]]
    return kernel::KernelError::WrongObjectType;
  if (!file->mountPoint) [[unlikely]]
    return kernel::KernelError::InvalidState;

  kstd::unique_lock lock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid) [[unlikely]]
    return kernel::KernelError::MediaChanged;
  if (file->mode & kernel::KIOObject::OpenMode::Mount) {
    if (file->isClosed) return kernel::KernelError::InvalidState;
    if (const auto status = kernel::vfs::detail::verifyMountMediaLocked(file->mountPoint); status)
      return status;
    return SyncMountLocked(file->mountPoint);
  }
  if (file->isClosed || file->isDeleted || !file->vfsNode || !file->FileSystem()) [[unlikely]]
    return kernel::KernelError::InvalidState;

  if (file->FileSystem()->SyncFile)
    return file->FileSystem()->SyncFile(file->mountPoint, *file->vfsNode);

  return SyncMountLocked(file->mountPoint);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_SyncAll() noexcept {
  const auto vfsRoot = KE_OB_GetVFSDirectory();
  if (!vfsRoot) [[unlikely]]
    return kernel::KernelError::NotInitialized;

  // Snapshot first: syncing does disk I/O, which must not run under the directory lock.
  kstd::list<kernel::KObjectPtr<kernel::KVolumeMountObject>> mounts;
  kstd::unique_lock dirLock(s_vfsDirLock);

  vfsRoot->Each<kernel::KVolumeMountObject>([&](const kernel::KObjectPtr<kernel::KVolumeMountObject>& mount) {
    mounts.push_back(mount);
  });

  dirLock.unlock();
  kstd::error_code first{};

  for (const auto& mount: mounts) {
    kstd::unique_lock lock(mount->fileMutex);
    if (mount->mediaGone || mount->mediaInvalid || !mount->isMounted) continue;

    if (const auto status = SyncMountLocked(mount); status) {
      KE_Print("VFS: Sync of '{}' failed: {}", kstd::string_view(mount->name), status.message());
      if (!first) first = status;
    }
  }

  return first;
}
