#include "vfs_internal.hpp"

#include <kernel/event_broadcast.hpp>
#include <kernel/kobject/KFilesystemObject.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/power.hpp>
#include <kernel/vfs.hpp>

#include "stdkrn.hpp"
#include <mutex.hpp>

kernel::KVolumeMountObject::~KVolumeMountObject() = default;

namespace kernel::vfs {
namespace {
// Unwritten data keeps the machine on (QuerySuspend refuses); shutdown syncs
// and the power manager only logs a failure.
kstd::error_code VfsPowerNotify(PowerEvent event, ShutdownAction, void*) {
  if (event == PowerEvent::QuerySuspend || event == PowerEvent::ShuttingDown)
    return KE_VFS_SyncAll();
  return {};
}
}// namespace

void init() {
  if (const auto registered = KE_POWER_RegisterNotification(VfsPowerNotify, nullptr); !registered)
    KE_Print("VFS: power notification registration failed, no sync before power changes: {}", registered.error().message());
}
}// namespace kernel::vfs

namespace kernel::vfs::detail {
// Guards every walk, insert and remove of the VFS directory's mount list.
// Order: mount->fileMutex may be held when taking it; never the reverse.
Mutex s_vfsDirLock;

KObjectPtr<KVolumeMountObject> findMountPoint(const kstd::string_view& path) {
  kstd::unique_lock dirLock(s_vfsDirLock);
  const auto vfs_root = KE_OB_GetVFSDirectory();
  if (!vfs_root) [[unlikely]]
    return nullptr;
  if (path.empty()) return nullptr;

  // Match each component-boundary prefix, keeping the longest mounted one.
  // The visitor preserves empty components, so repeated separators retain
  // the same raw-prefix candidates as the previous scan.
  KObjectPtr<KVolumeMountObject> bestMount;
  visitPathComponents(path, [&](const auto, const size_t, const size_t end) {
    const auto candidateEnd = end == 0 ? 1 : end;
    if (auto mount = KE_OB_FindDirectChildOfType<KVolumeMountObject>(vfs_root, path.substr(0, candidateEnd)))
      bestMount = kstd::move(mount);
    return true;
  });

  return bestMount;
}

}// namespace kernel::vfs::detail

using kernel::vfs::detail::findMountPoint;
using kernel::vfs::detail::s_vfsDirLock;

namespace {
bool mountPointIsSpecial(const kstd::string_view& mount_point) {
  return mount_point == "/" || mount_point.starts_with("//!/") || mount_point.starts_with("//./");
}

// The volume under `mount` is gone: close every file system handle, unmount
// regardless of open files and unpublish the mount. Open file objects stay
// alive (they reference the mount) but every call on them returns
// MediaChanged; userland cannot recover them.
void ForceUnmount(const kernel::KObjectPtr<kernel::KVolumeMountObject>& mount) {
  {
    kstd::unique_lock volumeLock(mount->fileMutex);
    if (mount->mediaGone)
      return;
    mount->mediaGone = true;
    const auto& fs   = mount->fileSystem;
    for (auto* file = mount->openFiles; file; file = file->vfsNext) {
      if (file->fileHandleCreated && fs && fs->CloseHandle)
        fs->CloseHandle(kernel::KObjectPtr<kernel::KIOObject>(file));
      file->fileHandleCreated = false;
    }
    if (mount->isMounted && fs && fs->UnmountVolume) {
      if (const auto status = fs->UnmountVolume(mount); status)
        KE_Print("VFS: Filesystem failed to unmount '{}' after volume removal: {}", mount->name, status.message());
    }
    mount->isMounted = false;
    KE_Print("VFS: Volume under '{}' was removed; force-unmounted ({} open files invalidated)", mount->name, mount->openFileCount);
  }
  kstd::unique_lock dirLock(s_vfsDirLock);
  if (const auto vfsRoot = KE_OB_GetVFSDirectory(); vfsRoot && mount->parent)
    (void) KE_OB_RemoveObject(vfsRoot, mount);
}

// PnP Removing on a volume device: force-unmount every mount sitting on it.
void OnVolumeEvent(const kernel::event::Source& source, const kernel::event::Code& code, const kernel::DataBuffer&) {
  if (!code.is(KE_PNP_EventCategory(), kernel::pnp::DeviceEvent::Removing))
    return;
  // The gate is already closed when Removing is sent; match by id only.
  const auto volumeId = source.kdevice;
  const auto vfsRoot  = KE_OB_GetVFSDirectory();
  if (!volumeId || !vfsRoot)
    return;
  for (;;) {
    kernel::KObjectPtr<kernel::KVolumeMountObject> victim;
    kstd::unique_lock dirLock(s_vfsDirLock);
    vfsRoot->Each<kernel::KVolumeMountObject>([&](const kernel::KObjectPtr<kernel::KVolumeMountObject>& mount) {
      if (!victim && !mount->mediaGone && mount->volume == volumeId)
        victim = mount;
    });
    dirLock.unlock();
    if (!victim)
      return;
    ForceUnmount(victim);
  }
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_Mount(const kernel::KDevicePtr<kernel::KDevice>& volume,
                                                   const kstd::string_view& filesystem,
                                                   const kstd::string_view& mountPoint,
                                                   const kstd::string_view& options) noexcept {
  if (!volume) {
    return kernel::KernelError::InvalidArgument;
  }
  if (mountPoint.size() > kernel::MAX_PATH)
    return kernel::KernelError::NameTooLong;

  // Can we mount at `mountPoint`?
  const auto existing = findMountPoint(mountPoint);

  if (existing && existing->name == mountPoint) {
    KE_Print("KE_VFS_Mount: Mount point '{}' already in use", mountPoint);
    return kernel::KernelError::AlreadyExists;
  }

  // Only "/" can be mounted if no parent mount exists
  if (!existing && !mountPointIsSpecial(mountPoint)) {
    KE_Print("KE_VFS_Mount: Mount point '{}' is not valid", mountPoint);
    return kernel::KernelError::InvalidArgument;
  }

  // Find file system
  if (auto fs = KE_OB_FindDirectChildOfType<kernel::KFilesystemObject>(KE_OB_GetFilesystemDirectory(), filesystem)) {
    KE_Print("KE_VFS_Mount: Found filesystem driver with name '{}'", filesystem);
    auto created = kernel::CreateKObject<kernel::KVolumeMountObject>(mountPoint);
    if (!created)
      return created.error();
    const auto volumemount  = kstd::move(*created);
    if (mountPoint.size() > volumemount->name.capacity())
      return kernel::KernelError::NameTooLong;
    volumemount->fileSystem = kstd::move(fs);
    volumemount->volume     = volume->id;
    volumemount->isMounted  = false;

    KE_Print("KE_VFS_Mount: Attempting to mount volume '{}' on mount point '{}' with file system '{}'", volume->Name(), mountPoint, volumemount->fileSystem->name);
    if (!volumemount->fileSystem->MountVolume) {
      KE_Print("KE_VFS_Mount: Filesystem '{}' has no MountVolume handler", filesystem);
      return kernel::KernelError::Unsupported;
    }
    if (const auto status = volumemount->fileSystem->MountVolume(volumemount, options); status) {
      KE_Print("KE_VFS_Mount: Failed to mount volume");
      return status;
    }
    // Undoes MountVolume; the mount was never published.
    const auto fail = [&](const kstd::error_code status) {
      if (volumemount->fileSystem->UnmountVolume)
        (void) volumemount->fileSystem->UnmountVolume(volumemount);
      return status;
    };

    // Subscribe, then check the gate, then publish: a removal claimed before
    // the check fails the mount; one claimed after it sends Removing to us.
    auto interest = KE_EVENT_RegisterInterest(
        kernel::event::make_source(volume),
        kernel::event::RegistrationContext{.fn = &OnVolumeEvent, .user_buffer = {}});

    if (!interest) {
      KE_Print("KE_VFS_Mount: Cannot watch volume '{}' for removal: {}", volume->Name(), interest.error().message());
      return fail(interest.error());
    }

    volumemount->volumeInterest = kstd::move(*interest);
    if (!KE_IO_AcquireDevice(volumemount->volume)) {
      KE_Print("KE_VFS_Mount: Volume '{}' is being removed", volume->Name());
      return fail(kernel::KernelError::DeviceNotReady);
    }

    volumemount->isMounted = true;
    kstd::unique_lock dirLock(s_vfsDirLock);
    const auto published = KE_OB_InsertObject(KE_OB_GetVFSDirectory(), volumemount);
    dirLock.unlock();
    if (const auto status = published; status) {
      volumemount->isMounted = false;
      KE_Print("KE_VFS_Mount: Failed to publish mount point '{}'", mountPoint);
      return fail(status);
    }

    // Removal claimed between the check and the publish: its Removing could not
    // find the mount yet, so undo here (no-op if the handler already did).
    if (!KE_IO_AcquireDevice(volumemount->volume)) {
      ForceUnmount(volumemount);
      return kernel::KernelError::DeviceNotReady;
    }

    KE_Print("KE_VFS_Mount: Mounted volume '{}' on mount point '{}' with file system '{}'", volume->Name(), mountPoint, volumemount->fileSystem->name);
    return {};
  }

  KE_Print("KE_VFS_Mount: Filesystem driver with name '{}' not found", filesystem);
  return kernel::KernelError::NotFound;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_Unmount(const kstd::string_view& mountPoint) noexcept {
  const auto vfsRoot = KE_OB_GetVFSDirectory();
  if (!vfsRoot) return kernel::KernelError::NotInitialized;

  kstd::unique_lock dirLock(s_vfsDirLock);
  const auto mount = KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(vfsRoot, mountPoint);
  dirLock.unlock();

  if (!mount || mount->name != mountPoint) {
    KE_Print("KE_VFS_Unmount: Mount point '{}' not found", mountPoint);
    return kernel::KernelError::NotFound;
  }

  kstd::unique_lock volumeLock(mount->fileMutex);
  // Whoever clears isMounted under fileMutex unmounts; a forced unmount may have won.
  if (mount->mediaGone || !mount->isMounted) return kernel::KernelError::DeviceNotReady;
  if (mount->openFileCount) return kernel::KernelError::ResourceConflict;

  if (mount->fileSystem && mount->fileSystem->UnmountVolume) {
    if (const auto status = mount->fileSystem->UnmountVolume(mount); status) {
      KE_Print("KE_VFS_Unmount: Filesystem refused to unmount '{}'", mountPoint);
      return status;
    }
  }

  mount->isMounted = false;
  volumeLock.unlock();
  // Drop the subscription with no lock held: it waits for a running
  // OnVolumeEvent, which takes s_vfsDirLock and fileMutex.
  mount->volumeInterest = {};

  dirLock.lock();
  const auto status = KE_OB_RemoveObject(vfsRoot, mount);
  dirLock.unlock();
  if (status) return status;

  KE_Print("KE_VFS_Unmount: Unmounted '{}'", mountPoint);
  return {};
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KObjectPtr<kernel::KFilesystemObject>, kstd::error_code> KE_VFS_RegisterFilesystemDriver(
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    const kstd::string_view& name) noexcept {

  // Make sure the name is unique
  if (auto fsko = KE_OB_FindDirectChildOfType<kernel::KFilesystemObject>(KE_OB_GetFilesystemDirectory(), name)) {
    KE_Print("KE_VFS_RegisterFilesystemDriver: Filesystem driver with name '{}' already exists", name);
    return kstd::unexpected(kernel::KernelError::AlreadyExists);
  }

  auto created = kernel::CreateKObject<kernel::KFilesystemObject>(name);
  if (!created)
    return kstd::unexpected(created.error());
  auto fsko    = kstd::move(*created);
  fsko->driver = kstd::move(driver);
  if (const auto status = KE_OB_InsertObject(KE_OB_GetFilesystemDirectory(), fsko); status) {
    return kstd::unexpected(status);
  }
  KE_Print("KE_VFS_RegisterFilesystemDriver: Registered filesystem driver '{}'", name);
  return fsko;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_UnregisterFilesystemDriver(kernel::KObjectPtr<kernel::KFilesystemObject> filesystem) noexcept {
  (void) filesystem;
  return kernel::KernelError::NotImplemented;
}
