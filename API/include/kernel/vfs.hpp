
#pragma once
#include <expected.hpp>
#include <kernel/KObject.hpp>
#include <kernel/kerror.hpp>
#include <kernel/vfs/vfs_node.hpp>

namespace kernel {
enum class VFSSeekOrigin : uint32_t {
  Start = 0,
  Current = 1,
  End = 2,
};
using KFilesystemResult = kstd::expected<kernel::KObjectPtr<kernel::KFilesystemObject>, kstd::error_code>;
using KIOObjectResult = kstd::expected<kernel::KObjectPtr<kernel::KIOObject>, kstd::error_code>;
using KUInt64Result = kstd::expected<uint64_t, kstd::error_code>;
using KBoolResult = kstd::expected<bool, kstd::error_code>;
}// namespace kernel


/**
 * @ingroup VFS
 * @brief Method KE_VFS_RegisterFilesystemDriver
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KFilesystemResult,
    KE_VFS_RegisterFilesystemDriver,
    kernel::KObjectPtr<kernel::KDriverObject> driver, const kstd::string_view &name);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_UnregisterFilesystemDriver
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_VFS_UnregisterFilesystemDriver,
    kernel::KObjectPtr<kernel::KFilesystemObject> filesystem);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_Mount
 * 
 * @param volume the volume to mount
 * @param filesystem the filesystem to mount with
 * @param mountPoint where to mount the filesystem
 * @param options options to pass to the filesystem
 * @return Success, or the reason the mount failed (InvalidArgument for a null volume,
 *         AlreadyExists, NotFound, DeviceNotReady if the volume's removal has started,
 *         event registration or filesystem error...). On any failure nothing is mounted
 *         or published, and the caller has nothing to clean up.
 */
UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_Mount,
  const kernel::KDevicePtr<kernel::KDevice> &volume,
  const kstd::string_view &filesystem,
  const kstd::string_view &mountPoint,
  const kstd::string_view &options);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_Unmount
 *
 * @param mountPoint the exact mount point to unmount
 * @return Success if a mount existed at that exact path and was unmounted, NotFound otherwise
 */
UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_Unmount,
  const kstd::string_view &mountPoint);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_OpenFile
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KIOObjectResult,
    KE_VFS_OpenFile,
    const kstd::string_view &path, kernel::KIOObject::OpenMode mode);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_CloseFile
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_VFS_CloseFile,
    const kernel::KObjectPtr<kernel::KIOObject> &file);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_ReadFile
 *
 * Returns the bytes read; success with 0 bytes means end of file.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KUInt64Result,
    KE_VFS_ReadFile,
    const kernel::KObjectPtr<kernel::KIOObject> &file, const kstd::span<uint8_t> &readInto);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_WriteFile
 *
 * Returns the bytes written, which may be fewer than requested.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KUInt64Result,
    KE_VFS_WriteFile,
    const kernel::KObjectPtr<kernel::KIOObject> &file, const kstd::span<const uint8_t> &buffer);

/**
 * @ingroup VFS
 * @brief Method KE_VFS_SeekFile
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KUInt64Result,
    KE_VFS_SeekFile,
    const kernel::KObjectPtr<kernel::KIOObject> &file, uint64_t absolute_offset);

UNDOS_KERNEL_PUBLIC_V1API(
  kernel::KUInt64Result,
  KE_VFS_TellFile,
  const kernel::KObjectPtr<kernel::KIOObject>& file);

UNDOS_KERNEL_PUBLIC_V1API(
  kernel::KUInt64Result,
  KE_VFS_SeekFileRelative,
  const kernel::KObjectPtr<kernel::KIOObject>& file,
  int64_t offset, kernel::VFSSeekOrigin origin);

/**
 * Writes the mount's dirty data and flushes its volume. MediaChanged when the
 * medium is gone, DeviceNotReady when the volume is not mounted.
 */
UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_Sync,
  const kernel::KObjectPtr<kernel::KVolumeMountObject>& mount);

/** Syncs one open file (falls back to its whole volume). */
UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_SyncFile,
  const kernel::KObjectPtr<kernel::KIOObject>& file);

/**
 * Syncs every mounted volume. Mounts whose medium is gone are skipped. Every
 * mount is visited; the first error is returned.
 */
UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_SyncAll);

/** Reads one entry, excluding dot entries. False is end of directory. */
UNDOS_KERNEL_PUBLIC_V1API(
  kernel::KBoolResult,
  KE_VFS_ReadDirectory,
  const kernel::KObjectPtr<kernel::KIOObject> &file, uint32_t index, kernel::KVFSDirectoryEntry &entry);

/** Mutates short-name entries without replacing existing destinations.
 * Open directories and source entries block mutations. See the file-management
 * contracts in Docs/ApplicationABI.md. */
UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_OperateFile,
  kernel::VFSFileOperation operation, const kstd::string_view &source, const kstd::string_view &destination);

UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_SetBasicInformation,
  const kernel::KObjectPtr<kernel::KIOObject> &file, uint32_t fields,
  const kernel::KVFSBasicInformation &information);

UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_SetEndOfFile,
  const kernel::KObjectPtr<kernel::KIOObject> &file, uint64_t endOfFile);

UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_MoveHandle,
  const kernel::KObjectPtr<kernel::KIOObject> &source,
  const kernel::KObjectPtr<kernel::KIOObject> &destinationDirectory,
  const kstd::string_view &newName, uint32_t flags);

UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_DeleteHandle,
  const kernel::KObjectPtr<kernel::KIOObject> &file);

/** Copies the name of the index-th public mount (internal "//" mounts are
 * skipped) into `name`. False is end of the mount list. */
UNDOS_KERNEL_PUBLIC_V1API(
  kernel::KBoolResult,
  KE_VFS_QueryMount,
  uint32_t index, kstd::static_string<kernel::MAX_PATH + 1> &name);

/** Reports the volume referenced by an open mount handle. */
UNDOS_KERNEL_PUBLIC_V1API(
  kstd::error_code,
  KE_VFS_GetVolumeInformation,
  const kernel::KObjectPtr<kernel::KIOObject> &handle, kernel::KVFSVolumeInformation &information);
