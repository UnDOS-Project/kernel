#include "vfs_internal.hpp"

#include <kernel/object_manager.hpp>

#include "stdkrn.hpp"
#include <mutex.hpp>

using kernel::vfs::detail::findMountPoint;
using kernel::vfs::detail::visitPathComponents;

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KObjectPtr<kernel::KIOObject>, kstd::error_code> KE_VFS_OpenFile(const kstd::string_view& path, kernel::KIOObject::OpenMode mode) noexcept {
  using Mode = kernel::KIOObject::OpenMode;
  if (path.size() > kernel::MAX_PATH)
    return kstd::unexpected(kernel::KernelError::NameTooLong);
  const bool createDirectory = mode & Mode::CreateDirectory;
  const bool mountHandle = mode & Mode::Mount;
  if (mountHandle && (!(mode & Mode::Read) ||
      (mode & (Mode::Create | Mode::CreateDirectory | Mode::Append | Mode::Truncate |
               Mode::Exclusive | Mode::SetBasicInformation | Mode::Rename | Mode::Delete))))
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  if (((mode & Mode::Create) || createDirectory) && !(mode & Mode::Write))
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  if (((mode & Mode::Create) || createDirectory) && (mode & (Mode::Truncate | Mode::Append)))
    return kstd::unexpected(kernel::KernelError::Unsupported);
  if (createDirectory) {
    if (path.size() < 2 || path[0] != '/' || path.back() == '/')
      return kstd::unexpected(kernel::KernelError::InvalidArgument);
    bool valid = true;
    visitPathComponents(path, [&](const auto name, size_t start, size_t) {
      if (start == 0 && name.empty()) return true;
      if (name.empty() || name == "." || name == "..") valid = false;
      for (const char c : name)
        if (static_cast<uint8_t>(c) < 32 || c == '\\') valid = false;
      return valid;
    });
    if (!valid) return kstd::unexpected(kernel::KernelError::InvalidArgument);
  }
  // Create a uniquely-named file object. Name is const on KObject, so it must
  // be chosen before construction: allocate, format the storage address as
  // hex (the previous intent of the unused fileObjectName local), then
  // placement-new. An empty name collides on the second open under FileRoot.
  void* storage = KE_Malloc(sizeof(kernel::KIOObject));
  if (!storage) {
    KE_Print("KE_VFS_OpenFile: Failed to allocate file object for '{}'", path);
    return kstd::unexpected(kernel::KernelError::OutOfMemory);
  }

  kstd::static_string<64> fileObjectName;
  kstd::format(fileObjectName, "{:x}", storage);
  auto file = kernel::KObjectPtr(new (storage) kernel::KIOObject(fileObjectName));

  file->ops = &kernel::io::FileOps;

  file->mode   = mode;
  file->offset = 0;
  file->flags  = 0;

  file->mountPoint = findMountPoint(path);
  if (!file->mountPoint) {
    KE_Print("KE_VFS_OpenFile: Failed to find mount point for file: {}", path);
    return kstd::unexpected(kernel::KernelError::NotFound);
  }

  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid)
    return kstd::unexpected(kernel::KernelError::MediaChanged);
  if (!file->mountPoint->isMounted) {
    return kstd::unexpected(kernel::KernelError::DeviceNotReady);
  }
  if (mountHandle) {
    if (path.starts_with("//") || file->mountPoint->name != path)
      return kstd::unexpected(kernel::KernelError::NotFound);
    if (!file->mountPoint->fileSystem)
      return kstd::unexpected(kernel::KernelError::DeviceNotReady);
    if (const auto status = KE_OB_InsertObject(KE_OB_GetFileDirectory(), file); status)
      return kstd::unexpected(status);
    return file;
  }

  // Strip mount point prefix
  auto rel = path.substr(file->mountPoint->name.size());
  if (!rel.empty() && (rel[0] == '/')) {
    rel = rel.substr(1);
  }
  if (createDirectory && rel.empty())
    return kstd::unexpected(kernel::KernelError::AlreadyExists);

  // Filesystem pointer convenience
  const auto& fsObj = file->FileSystem();
  if (!fsObj) {
    KE_Print("KE_VFS_OpenFile: mount {} has no filesystem", file->mountPoint->name);
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }

  // Ensure required FS callbacks exist
  if (!fsObj->Lookup || !fsObj->CreateHandle || !fsObj->GetRootNode) {
    KE_Print("KE_VFS_OpenFile: Filesystem missing Lookup/CreateHandle/GetRootNode");
    return kstd::unexpected(kernel::KernelError::Unsupported);
  }

  // Allocate owned node for the file; populate with root node
  file->vfsNode = kstd::make_unique<kernel::KVFSNode>();
  if (!file->vfsNode) {
    return kstd::unexpected(kernel::KernelError::OutOfMemory);
  }

  if (const auto status = file->FileSystem()->GetRootNode(file->mountPoint, *file->vfsNode); status) {
    KE_Print("KE_VFS_OpenFile: Failed to get root node for mount {}", file->mountPoint->name);
    return kstd::unexpected(status);
  }

  // Temporary node reused each iteration; swap pattern avoids extra allocations
  auto tmpnode = kstd::make_unique<kernel::KVFSNode>();
  if (!tmpnode) return kstd::unexpected(kernel::KernelError::OutOfMemory);

  // ----------------------------------------------------------------------
  // Path traversal (allocation-free, string_view slicing)
  // ----------------------------------------------------------------------
  kstd::error_code traversalStatus;
  visitPathComponents(rel, [&](const auto name, const size_t, const size_t end) {
    if (name.empty() || name == ".") {
      return true;
    }

    if (name == "..") {
      KE_Print("KE_VFS_OpenFile: '..' component in path '{}'", path);
      traversalStatus = kernel::KernelError::InvalidArgument;
      return false;
    }

    if (!file->actualPath.empty()) file->actualPath.push_back('/');
    file->actualPath.append(name);

    // --------------------------------------------------------------
    // CACHING HOOK:
    //   Check lookup/dentry cache for (parentId, name)
    //   If found, set file->vfsNode = cached and continue.
    // --------------------------------------------------------------
    // Example placeholder:
    // auto cached = KE_VFS_LookupCache(parentId, name);
    // if (cached) { file->vfsNode = std::move(cached); continue; }

    // --------------------------------------------------------------
    // Perform lookup
    // --------------------------------------------------------------
    // swap so tmpnode holds the parent (initially root), file->vfsNode becomes empty
    kstd::swap(file->vfsNode, tmpnode);

    // tmpnode now contains the parent node (borrowed copy we own)
    // file->vfsNode is the output storage for the child
    const bool finalComponent = end >= rel.size();
    const auto lookup = fsObj->Lookup(file->mountPoint, *tmpnode, name, *file->vfsNode);
    if (lookup) {
      if (lookup != kernel::KernelError::NotFound || !finalComponent ||
          (!(mode & Mode::Create) && !createDirectory)) {
        traversalStatus = lookup;
        return false;
      }
      const auto create = createDirectory ? fsObj->CreateDirectory : fsObj->CreateFile;
      if (!create) {
        traversalStatus = kernel::KernelError::Unsupported;
        return false;
      }
      traversalStatus = create(file->mountPoint, *tmpnode, name, *file->vfsNode);
      if (traversalStatus) return false;
      // Creation and existence checks are serialized by the volume lock.
      mode = static_cast<Mode>(static_cast<uint32_t>(mode) &
                               ~static_cast<uint32_t>(Mode::Exclusive));
    } else if (finalComponent && (createDirectory || ((mode & Mode::Create) && (mode & Mode::Exclusive)))) {
      traversalStatus = kernel::KernelError::AlreadyExists;
      return false;
    }

    // --------------------------------------------------------------
    // PERMISSION CHECK HOOK:
    //   - For intermediate components: search/execute permission
    //   - For last component: read/write/execute based on mode
    // --------------------------------------------------------------
    // if (!KE_VFS_CheckPermissions(*file->vfsNode, mode, isLast)) return {};

    // --------------------------------------------------------------
    // CACHING HOOK:
    //   Insert (parentId, name) -> file->vfsNode into cache
    // --------------------------------------------------------------
    // KE_VFS_InsertCache(parentId, name, *file->vfsNode);

    // Validate directory for intermediate components
    const auto isLast = end >= rel.size() || end + 1 >= rel.size();
    if (!isLast && file->vfsNode->type != kernel::VFSNodeType::Directory) {
      KE_Print("KE_VFS_OpenFile: '{}' is not a directory in path '{}'",
               name, path);
      traversalStatus = kernel::KernelError::NotDirectory;
      return false;
    }

    // loop continues; next iteration will swap again so current child becomes parent
    return true;
  });
  if (traversalStatus) return kstd::unexpected(traversalStatus);

  // ------------------------------------------------------------------
  // Create low-level filesystem handle for this vnode
  // ------------------------------------------------------------------
  if (const auto status = fsObj->CreateHandle(file->mountPoint, *file->vfsNode, mode); status) {
    KE_Print("KE_VFS_OpenFile: Filesystem CreateHandle failed for '{}'", path);
    return kstd::unexpected(status);
  }
  file->fileHandleCreated = true;

  // ------------------------------------------------------------------
  // Insert into Object Manager
  // ------------------------------------------------------------------
  if (const auto status = KE_OB_InsertObject(KE_OB_GetFileDirectory(), file); status) {
    KE_Print("KE_VFS_OpenFile: Failed to insert file object for '{}'", path);
    if (fsObj->CloseHandle)
      fsObj->CloseHandle(file);
    file->fileHandleCreated = false;
    return kstd::unexpected(status);
  }

  ++file->mountPoint->openFileCount;
  file->vfsOpenCounted = true;
  file->vfsNext        = file->mountPoint->openFiles;
  if (file->vfsNext)
    file->vfsNext->vfsPrevious = file.get();
  file->mountPoint->openFiles = file.get();
  return file;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_CloseFile(const kernel::KObjectPtr<kernel::KIOObject>& file) noexcept {
  if (!file) [[unlikely]]
    return kernel::KernelError::InvalidHandle;
  if (!file->mountPoint) return kernel::KernelError::WrongObjectType;

  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (file->isClosed) [[unlikely]]
    return {};

  if (file->ops != &kernel::io::FileOps) return kernel::KernelError::WrongObjectType;

  file->isClosed = true;

  if (file->fileHandleCreated
      && file->mountPoint
      && file->FileSystem()
      && file->FileSystem()->CloseHandle) {
    file->FileSystem()->CloseHandle(file);
  }

  file->fileHandleCreated = false;

  if (file->vfsOpenCounted) {
    --file->mountPoint->openFileCount;

    if (file->vfsPrevious) {
      file->vfsPrevious->vfsNext = file->vfsNext;
    } else {
      file->mountPoint->openFiles = file->vfsNext;
    }

    if (file->vfsNext) file->vfsNext->vfsPrevious = file->vfsPrevious;
  }

  file->vfsOpenCounted = false;
  file->vfsNext = file->vfsPrevious = nullptr;
  file->vfsNode                     = nullptr;

  // Remove file from the OB
  if (file->parent) return KE_OB_RemoveObject(KE_OB_GetFileDirectory(), file);

  return {};
}

UNDOS_KERNEL_API_DEF kstd::expected<uint64_t, kstd::error_code> KE_VFS_ReadFile(const kernel::KObjectPtr<kernel::KIOObject>& file, const kstd::span<uint8_t>& readInto) noexcept {
  if (!file) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidHandle);
  }
  if (file->ops != &kernel::io::FileOps) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::WrongObjectType);
  }
  if (!file->mountPoint) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }
  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::MediaChanged);
  }
  if (file->isClosed || file->isDeleted || !file->vfsNode) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }
  if (!file->FileSystem()) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }
  if (!file->FileSystem()->ReadHandle) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::Unsupported);
  }

  // Make sure the mode includes read
  if (!(file->mode & kernel::KIOObject::OpenMode::Read)) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::AccessDenied);
  }
  if (file->vfsNode->type != kernel::VFSNodeType::File)
    return kstd::unexpected(kernel::KernelError::WrongObjectType);

  const auto read = file->FileSystem()->ReadHandle(file->mountPoint, *file->vfsNode, file->offset, readInto);
  if (!read) return read;
  if (*read > readInto.size()) return kstd::unexpected(kernel::KernelError::IoError);
  if (file->offset > UINT64_MAX - *read)
    return kstd::unexpected(kernel::KernelError::ArithmeticOverflow);
  file->offset += *read;

  return read;
}

UNDOS_KERNEL_API_DEF kstd::expected<uint64_t, kstd::error_code> KE_VFS_WriteFile(const kernel::KObjectPtr<kernel::KIOObject>& file, const kstd::span<const uint8_t>& buffer) noexcept {
  if (!file) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidHandle);
  }
  if (file->ops != &kernel::io::FileOps) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::WrongObjectType);
  }
  if (!file->mountPoint) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }

  // Same lock as reads: a forced unmount cannot close handles mid-write.
  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::MediaChanged);
  }
  if (file->isClosed || file->isDeleted || !file->vfsNode) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }
  if (!file->FileSystem()) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }
  if (!file->FileSystem()->WriteHandle) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::Unsupported);
  }

  if (!(file->mode & kernel::KIOObject::OpenMode::Write)) [[unlikely]] {
    return kstd::unexpected(kernel::KernelError::AccessDenied);
  }
  if (file->vfsNode->type != kernel::VFSNodeType::File)
    return kstd::unexpected(kernel::KernelError::WrongObjectType);

  const auto written = file->FileSystem()->WriteHandle(file->mountPoint, *file->vfsNode, file->offset, buffer);
  if (!written) return written;
  if (*written > buffer.size()) return kstd::unexpected(kernel::KernelError::IoError);
  if (file->offset > UINT64_MAX - *written)
    return kstd::unexpected(kernel::KernelError::ArithmeticOverflow);
  const auto oldSize = file->vfsNode->size;
  file->offset += *written;
  if (file->offset > file->vfsNode->size) file->vfsNode->size = file->offset;
  if (file->vfsNode->size != oldSize) {
    const auto &fs = file->FileSystem();
    if (fs && fs->SameEntry) {
      for (auto *open = file->mountPoint->openFiles; open; open = open->vfsNext) {
        if (open == file.get() || open->isDeleted || !open->vfsNode ||
            !fs->SameEntry(*file->vfsNode, *open->vfsNode))
          continue;
        if (fs->RefreshFileState)
          fs->RefreshFileState(*file->vfsNode, *open->vfsNode);
        open->vfsNode->size = file->vfsNode->size;
      }
    }
  }

  return written;
}

namespace {
kstd::error_code validate_cursor_file(const kernel::KObjectPtr<kernel::KIOObject> &file) {
  using Mode = kernel::KIOObject::OpenMode;
  if (!file) return kernel::KernelError::InvalidHandle;
  if (file->ops != &kernel::io::FileOps || !file->mountPoint ||
      (file->mode & Mode::Mount))
    return kernel::KernelError::WrongObjectType;
  if (file->isClosed || file->isDeleted || !file->vfsNode)
    return kernel::KernelError::InvalidState;
  if (file->vfsNode->type != kernel::VFSNodeType::File)
    return kernel::KernelError::WrongObjectType;
  if (!(file->mode & Mode::Read) && !(file->mode & Mode::Write))
    return kernel::KernelError::AccessDenied;
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid)
    return kernel::KernelError::MediaChanged;
  return {};
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::expected<uint64_t, kstd::error_code> KE_VFS_SeekFile(
    const kernel::KObjectPtr<kernel::KIOObject>& file, uint64_t absolute_offset) noexcept {
  if (!file) return kstd::unexpected(kernel::KernelError::InvalidHandle);
  if (file->ops != &kernel::io::FileOps || !file->mountPoint)
    return kstd::unexpected(kernel::KernelError::WrongObjectType);
  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (const auto status = validate_cursor_file(file); status)
    return kstd::unexpected(status);

  file->offset = absolute_offset;
  if (file->FileSystem() && file->FileSystem()->SeekHandle)
    file->FileSystem()->SeekHandle(file);
  return file->offset;
}

UNDOS_KERNEL_API_DEF kstd::expected<uint64_t, kstd::error_code> KE_VFS_SeekFileRelative(
    const kernel::KObjectPtr<kernel::KIOObject>& file,
    int64_t offset, kernel::VFSSeekOrigin origin) noexcept {
  if (!file) return kstd::unexpected(kernel::KernelError::InvalidHandle);
  if (file->ops != &kernel::io::FileOps || !file->mountPoint)
    return kstd::unexpected(kernel::KernelError::WrongObjectType);
  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (const auto status = validate_cursor_file(file); status)
    return kstd::unexpected(status);

  uint64_t base = 0;
  switch (origin) {
    case kernel::VFSSeekOrigin::Start: break;
    case kernel::VFSSeekOrigin::Current: base = file->offset; break;
    case kernel::VFSSeekOrigin::End: base = file->vfsNode->size; break;
    default: return kstd::unexpected(kernel::KernelError::InvalidArgument);
  }

  uint64_t position = 0;
  if (offset >= 0) {
    const auto magnitude = static_cast<uint64_t>(offset);
    if (base > UINT64_MAX - magnitude)
      return kstd::unexpected(kernel::KernelError::ArithmeticOverflow);
    position = base + magnitude;
  } else {
    const auto magnitude = static_cast<uint64_t>(-(offset + 1)) + 1;
    if (base < magnitude)
      return kstd::unexpected(kernel::KernelError::OutOfRange);
    position = base - magnitude;
  }

  file->offset = position;
  if (file->FileSystem() && file->FileSystem()->SeekHandle)
    file->FileSystem()->SeekHandle(file);
  return position;
}

UNDOS_KERNEL_API_DEF kstd::expected<uint64_t, kstd::error_code> KE_VFS_TellFile(
    const kernel::KObjectPtr<kernel::KIOObject>& file) noexcept {
  if (!file) return kstd::unexpected(kernel::KernelError::InvalidHandle);
  if (file->ops != &kernel::io::FileOps || !file->mountPoint)
    return kstd::unexpected(kernel::KernelError::WrongObjectType);
  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (const auto status = validate_cursor_file(file); status)
    return kstd::unexpected(status);
  return file->offset;
}
