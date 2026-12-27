#pragma once

#include <expected.hpp>
#include <memory.hpp>

#include <kernel/__core.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KDriverObject.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/kobject/KObjectT.hpp>

namespace kernel {
struct KVolumeMountObject;
struct KVFSNode;
struct KVFSDirectoryEntry;
struct KVFSVolumeInformation;
struct KVFSBasicInformation;
enum class VFSFileOperation : uint32_t;

using KVolumeIdProbeResult = kstd::expected<bool, kstd::error_code>;
using KVolumeIdProbe       = cfunc<KVolumeIdProbeResult(const KDevicePtr<KDevice>&, uint32_t&)>;

struct KFilesystemObject : KObjectT<KFilesystemObject, 1, TYPE_FILE_SYSTEM> {
  using KObjectT::KObjectT;
  KObjectPtr<KDriverObject> driver;

  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>& partial, const kstd::string_view& options)> MountVolume;// < Populates the volume mount object with opaque options
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&)> UnmountVolume;
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&)> VerifyVolume;

  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, KVFSNode& rootOut)> GetRootNode;

  // Lookup and OperateFile receive borrowed name views that
  // callbacks must not retain beyond their synchronous invocation. Lookup
  // returns NotFound when the name does not exist.
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&,
                         const KVFSNode& parent,
                         kstd::string_view name,
                         KVFSNode& out)>
      Lookup;

  // Creates a new regular file, never replaces an entry. Called under fileMutex.
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&,
                         const KVFSNode& parent, kstd::string_view name, KVFSNode& out)>
      CreateFile;

  // Creates a new directory and returns its node. Called under fileMutex.
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&,
                         const KVFSNode& parent, kstd::string_view name, KVFSNode& out)>
      CreateDirectory;

  cfunc<kstd::expected<bool, kstd::error_code>(const KObjectPtr<KVolumeMountObject>&,
                                               const KVFSNode&, uint32_t index, KVFSDirectoryEntry&)>
      ReadDirectory;
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, VFSFileOperation,
                         const KVFSNode& parent, kstd::string_view name,
                         const KVFSNode* destinationParent, kstd::string_view destinationName)>
      OperateFile;
  // These callbacks run under fileMutex and operate on already-open nodes.
  cfunc<bool(const KVFSNode&, const KVFSNode&)> SameEntry;
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, KVFSNode&,
                         uint32_t fields, const KVFSBasicInformation&)>
      SetBasicInformation;
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, KVFSNode&,
                         const KVFSNode& destinationDirectory, kstd::string_view newName, uint32_t flags)>
      MoveHandle;
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, const KVFSNode& parent,
                         KVFSNode& entry, bool& invalidated)>
      DeleteHandle;

  // Fills in label, serial and limits. Can be null; the VFS then reports the
  // mount's serialNumber/volumeLabel and the filesystem name.
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, KVFSVolumeInformation&)> GetVolumeInformation;

  // Create a handle and finalize node metadata before VFS uses it.
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, KVFSNode&, KIOObject::OpenMode)> CreateHandle;
  cfunc<void(const KObjectPtr<KIOObject>&)> CloseHandle;//< Can be null, in that case the kernel will use the default implementation
  cfunc<void(const KObjectPtr<KIOObject>&)> SeekHandle;
  // Mutates a regular file's logical size. Called with the mount's fileMutex
  // held. The implementation updates node and media state before returning.
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, KVFSNode&, uint64_t)> SetEndOfFile;
  // Updates driver-private state after SetEndOfFile commits a size change.
  cfunc<void(const KVFSNode&, KVFSNode&)> RefreshFileState;
  // VFS calls this with the mount's fileMutex held. Read out.size bytes at offset into out.
  // Success with 0 bytes means end of file.
  cfunc<kstd::expected<uint64_t, kstd::error_code>(const KObjectPtr<KVolumeMountObject>&, const KVFSNode&, uint64_t offset, const kstd::span<uint8_t>& out)> ReadHandle;
  // Write data at offset, return the number of bytes written (may be short).
  cfunc<kstd::expected<uint64_t, kstd::error_code>(const KObjectPtr<KVolumeMountObject>&, const KVFSNode&, uint64_t offset, const kstd::span<const uint8_t>& data)> WriteHandle;

  // Both optional, called with the mount's fileMutex held. Write dirty data of
  // the volume (or of one file) and flush the medium. Null: the VFS flushes
  // the volume device itself (SyncFile falls back to SyncVolume).
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&)> SyncVolume;
  cfunc<kstd::error_code(const KObjectPtr<KVolumeMountObject>&, const KVFSNode&)> SyncFile;

  // Returns true and writes the recognized volume ID. Returns false for a
  // non-candidate, or an error when the probe cannot complete.
  KVolumeIdProbe ProbeVolumeId;
};

DEFINE_KOBJECT_TRAITS(TYPE_FILE_SYSTEM, KFilesystemObject);

}// namespace kernel
