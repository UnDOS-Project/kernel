#include "vfs_internal.hpp"

#include <kernel/object_manager.hpp>

#include "stdkrn.hpp"
#include <mutex.hpp>

using kernel::vfs::detail::findMountPoint;
using kernel::vfs::detail::s_vfsDirLock;
using kernel::vfs::detail::visitPathComponents;

namespace {
bool same_path(kstd::string_view a, kstd::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    const auto upper = [](char c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; };
    if (upper(a[i]) != upper(b[i])) return false;
  }
  return true;
}
bool path_contains(kstd::string_view parent, kstd::string_view path) {
  return path.size() >= parent.size() && same_path(parent, path.substr(0, parent.size())) &&
         (path.size() == parent.size() || parent == "/" || path[parent.size()] == '/');
}
kstd::error_code has_ancestor(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount,
                              const kernel::KObjectPtr<kernel::KFilesystemObject> &fs,
                              const kernel::KVFSNode &ancestor, kstd::string_view path,
                              bool &found) {
  found = false;
  kernel::KVFSNode current{};
  auto status = fs->GetRootNode(mount, current);
  if (status) return status;
  visitPathComponents(path, [&](const auto component, size_t, size_t) {
    kernel::KVFSNode next{};
    status = fs->Lookup(mount, current, component, next);
    if (status) return false;
    if (fs->SameEntry(ancestor, next)) {
      found = true;
      return false;
    }
    current = kstd::move(next);
    return true;
  });
  return status;
}
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_SetBasicInformation(
    const kernel::KObjectPtr<kernel::KIOObject> &file, uint32_t fields,
    const kernel::KVFSBasicInformation &information) noexcept {
  using kernel::KernelError;
  using Mode = kernel::KIOObject::OpenMode;
  if (!file) return KernelError::InvalidHandle;
  if (file->ops != &kernel::io::FileOps || !file->mountPoint) return KernelError::WrongObjectType;
  if (!(file->mode & Mode::SetBasicInformation)) return KernelError::AccessDenied;
  if (!fields || (fields & ~15u) || ((fields & 1u) && (information.attributes & ~0x27u)))
    return KernelError::InvalidArgument;
  kstd::unique_lock lock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid) return KernelError::MediaChanged;
  if (!file->mountPoint->isMounted) return KernelError::DeviceNotReady;
  if (file->isClosed || file->isDeleted || !file->vfsNode) return KernelError::InvalidState;
  const auto &fs = file->FileSystem();
  if (!fs || !fs->SetBasicInformation || !fs->SameEntry) return KernelError::Unsupported;
  if (const auto status = fs->SetBasicInformation(file->mountPoint, *file->vfsNode, fields, information); status)
    return status;
  for (auto *open = file->mountPoint->openFiles; open; open = open->vfsNext) {
    if (open->isDeleted || !open->vfsNode || !fs->SameEntry(*file->vfsNode, *open->vfsNode)) continue;
    if (fields & 1u) open->vfsNode->attributes = (open->vfsNode->attributes & ~0x27u) | information.attributes;
    if (fields & 2u) open->vfsNode->creationTime = file->vfsNode->creationTime;
    if (fields & 4u) open->vfsNode->lastAccessTime = file->vfsNode->lastAccessTime;
    if (fields & 8u) open->vfsNode->lastWriteTime = file->vfsNode->lastWriteTime;
  }
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_SetEndOfFile(
    const kernel::KObjectPtr<kernel::KIOObject> &file, uint64_t endOfFile) noexcept {
  using kernel::KernelError;
  if (!file) return KernelError::InvalidHandle;
  if (file->ops != &kernel::io::FileOps || !file->mountPoint ||
      (file->mode & kernel::KIOObject::OpenMode::Mount))
    return KernelError::WrongObjectType;
  if (!(file->mode & kernel::KIOObject::OpenMode::Write))
    return KernelError::AccessDenied;
  kstd::unique_lock lock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid)
    return KernelError::MediaChanged;
  if (!file->mountPoint->isMounted) return KernelError::DeviceNotReady;
  if (file->isClosed || file->isDeleted || !file->vfsNode)
    return KernelError::InvalidState;
  if (file->vfsNode->type != kernel::VFSNodeType::File)
    return KernelError::WrongObjectType;
  const auto &fs = file->FileSystem();
  if (!fs || !fs->SetEndOfFile || !fs->SameEntry)
    return KernelError::Unsupported;
  const auto oldSize = file->vfsNode->size;
  const auto status = fs->SetEndOfFile(file->mountPoint, *file->vfsNode, endOfFile);
  if (!status) file->vfsNode->size = endOfFile;
  for (auto *open = file->mountPoint->openFiles; open; open = open->vfsNext) {
    if (open == file.get() || open->isDeleted || !open->vfsNode ||
        !fs->SameEntry(*file->vfsNode, *open->vfsNode))
      continue;
    if (!status || file->vfsNode->size != oldSize) {
      if (fs->RefreshFileState)
        fs->RefreshFileState(*file->vfsNode, *open->vfsNode);
      open->vfsNode->size = file->vfsNode->size;
    }
  }
  return status;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_MoveHandle(
    const kernel::KObjectPtr<kernel::KIOObject> &source,
    const kernel::KObjectPtr<kernel::KIOObject> &destination,
    const kstd::string_view &name, uint32_t flags) noexcept {
  using kernel::KernelError;
  using Mode = kernel::KIOObject::OpenMode;
  if (!source || !destination) return KernelError::InvalidHandle;
  if (source->ops != &kernel::io::FileOps || destination->ops != &kernel::io::FileOps ||
      !source->mountPoint || !destination->mountPoint) return KernelError::WrongObjectType;
  if (!(source->mode & Mode::Rename) || !(destination->mode & Mode::Rename)) return KernelError::AccessDenied;
  if (flags & ~1u || name.empty() || name.size() > kernel::MAX_PATH || name == "." || name == "..")
    return KernelError::InvalidArgument;
  for (char c : name)
    if (c == '/' || c == '\\' || static_cast<uint8_t>(c) < 32) return KernelError::InvalidArgument;
  if (source->mountPoint != destination->mountPoint) return KernelError::Unsupported;
  kstd::unique_lock lock(source->mountPoint->fileMutex);
  if (source->mountPoint->mediaGone || source->mountPoint->mediaInvalid) return KernelError::MediaChanged;
  if (!source->mountPoint->isMounted) return KernelError::DeviceNotReady;
  if (source->isClosed || destination->isClosed || source->isDeleted || destination->isDeleted ||
      !source->vfsNode || !destination->vfsNode)
    return KernelError::InvalidState;
  if (destination->vfsNode->type != kernel::VFSNodeType::Directory) return KernelError::NotDirectory;
  if (source->actualPath.empty()) return KernelError::AccessDenied;
  const auto &fs = source->FileSystem();
  if (!fs || !fs->MoveHandle || !fs->SameEntry || !fs->Lookup || !fs->GetRootNode)
    return KernelError::Unsupported;
  if (source->vfsNode->type == kernel::VFSNodeType::Directory &&
      fs->SameEntry(*source->vfsNode, *destination->vfsNode)) return KernelError::InvalidArgument;

  kstd::static_string<kernel::MAX_PATH + 1> target;
  target.append(destination->actualPath);
  if (!target.empty()) target.push_back('/');
  if (target.size() + name.size() > kernel::MAX_PATH) return KernelError::NameTooLong;
  target.append(name);
  const size_t mountLength = source->mountPoint->name.size();
  const size_t separator = mountLength && source->mountPoint->name.back() != '/' ? 1 : 0;
  if (mountLength + separator + target.size() > kernel::MAX_PATH)
    return KernelError::NameTooLong;
  kstd::static_string<kernel::MAX_PATH + 1> absolute;
  absolute.append(source->mountPoint->name);
  if (!absolute.empty() && absolute[absolute.size() - 1] != '/') absolute.push_back('/');
  absolute.append(target);
  if (findMountPoint(absolute) != source->mountPoint) return KernelError::Unsupported;
  kstd::static_string<kernel::MAX_PATH + 1> sourceAbsolute;
  sourceAbsolute.append(source->mountPoint->name);
  if (!sourceAbsolute.empty() && sourceAbsolute[sourceAbsolute.size() - 1] != '/') sourceAbsolute.push_back('/');
  sourceAbsolute.append(source->actualPath);

  kernel::KVFSNode targetNode{};
  const auto lookup = fs->Lookup(source->mountPoint, *destination->vfsNode, name, targetNode);
  if (lookup && lookup != KernelError::NotFound) return lookup;
  for (const auto *open = source->mountPoint->openFiles; open; open = open->vfsNext) {
    if (open == source.get() || open == destination.get() || open->isDeleted || !open->vfsNode) continue;
    if (fs->SameEntry(*source->vfsNode, *open->vfsNode) ||
        (!lookup && fs->SameEntry(targetNode, *open->vfsNode)) ||
        same_path(open->actualPath, target))
      return KernelError::ResourceConflict;
    if (source->vfsNode->type == kernel::VFSNodeType::Directory) {
      bool descendant = false;
      const auto status = has_ancestor(source->mountPoint, fs, *source->vfsNode,
                                       open->actualPath, descendant);
      if (status) return status;
      if (descendant) return KernelError::ResourceConflict;
    }
  }
  const auto root = KE_OB_GetVFSDirectory();
  if (!root) return KernelError::NotInitialized;
  kstd::unique_lock mountLock(s_vfsDirLock);
  bool mountConflict = false;
  root->Each<kernel::KVolumeMountObject>([&](const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount) {
    if (!mount->isMounted || mount == source->mountPoint) return;
    if (path_contains(mount->name, absolute) ||
        (source->vfsNode->type == kernel::VFSNodeType::Directory && path_contains(sourceAbsolute, mount->name)))
      mountConflict = true;
  });
  if (mountConflict) return KernelError::Unsupported;
  if (const auto status = fs->MoveHandle(source->mountPoint, *source->vfsNode,
                                         *destination->vfsNode, name, flags); status)
    return status;
  source->actualPath = target;
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_DeleteHandle(
    const kernel::KObjectPtr<kernel::KIOObject> &file) noexcept {
  using kernel::KernelError;
  if (!file) return KernelError::InvalidHandle;
  if (file->ops != &kernel::io::FileOps || !file->mountPoint) return KernelError::WrongObjectType;
  if (!(file->mode & kernel::KIOObject::OpenMode::Delete)) return KernelError::AccessDenied;
  kstd::unique_lock lock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid) return KernelError::MediaChanged;
  if (!file->mountPoint->isMounted) return KernelError::DeviceNotReady;
  if (file->isClosed || file->isDeleted || !file->vfsNode) return KernelError::InvalidState;
  if (file->actualPath.empty()) return KernelError::AccessDenied;
  const auto &fs = file->FileSystem();
  if (!fs || !fs->DeleteHandle || !fs->SameEntry || !fs->Lookup || !fs->GetRootNode)
    return KernelError::Unsupported;

  for (const auto *open = file->mountPoint->openFiles; open; open = open->vfsNext) {
    if (open == file.get() || open->isDeleted || !open->vfsNode) continue;
    if (fs->SameEntry(*file->vfsNode, *open->vfsNode)) return KernelError::ResourceConflict;
    if (file->vfsNode->type == kernel::VFSNodeType::Directory) {
      bool descendant = false;
      const auto status = has_ancestor(file->mountPoint, fs, *file->vfsNode,
                                       open->actualPath, descendant);
      if (status) return status;
      if (descendant) return KernelError::ResourceConflict;
    }
  }

  kstd::static_string<kernel::MAX_PATH + 1> absolute;
  absolute.append(file->mountPoint->name);
  if (!absolute.empty() && absolute[absolute.size() - 1] != '/') absolute.push_back('/');
  absolute.append(file->actualPath);
  const auto root = KE_OB_GetVFSDirectory();
  if (!root) return KernelError::NotInitialized;
  kstd::unique_lock mountLock(s_vfsDirLock);
  bool mountConflict = false;
  root->Each<kernel::KVolumeMountObject>([&](const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount) {
    if (mount->isMounted && mount != file->mountPoint &&
        (path_contains(absolute, mount->name) || path_contains(mount->name, absolute)))
      mountConflict = true;
  });
  if (mountConflict) return KernelError::Unsupported;

  kernel::KVFSNode parent{};
  auto status = fs->GetRootNode(file->mountPoint, parent);
  if (status) return status;
  const kstd::string_view path = file->actualPath;
  const auto cut = path.rfind('/');
  if (cut != kstd::string_view::npos) {
    visitPathComponents(path.substr(0, cut), [&](const auto component, size_t, size_t) {
      kernel::KVFSNode next{};
      status = fs->Lookup(file->mountPoint, parent, component, next);
      if (status) return false;
      parent = kstd::move(next);
      return true;
    });
    if (status) return status;
  }
  bool invalidated = false;
  status = fs->DeleteHandle(file->mountPoint, parent, *file->vfsNode, invalidated);
  if (invalidated) file->isDeleted = true;
  return status;
}

UNDOS_KERNEL_API_DEF kernel::KBoolResult KE_VFS_ReadDirectory(const kernel::KObjectPtr<kernel::KIOObject>& file, uint32_t index,
                                                              kernel::KVFSDirectoryEntry& entry) noexcept {
  if (!file) return kstd::unexpected(kernel::KernelError::InvalidHandle);
  if (file->ops != &kernel::io::FileOps) return kstd::unexpected(kernel::KernelError::WrongObjectType);
  if (!file->mountPoint) return kstd::unexpected(kernel::KernelError::InvalidState);

  kstd::unique_lock volumeLock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid)
    return kstd::unexpected(kernel::KernelError::MediaChanged);
  if (file->isClosed || file->isDeleted || !file->vfsNode) return kstd::unexpected(kernel::KernelError::InvalidState);
  if (!(file->mode & kernel::KIOObject::OpenMode::Read)) return kstd::unexpected(kernel::KernelError::AccessDenied);
  if (file->vfsNode->type != kernel::VFSNodeType::Directory) return kstd::unexpected(kernel::KernelError::NotDirectory);
  if (!file->FileSystem()->ReadDirectory) return kstd::unexpected(kernel::KernelError::Unsupported);

  return file->FileSystem()->ReadDirectory(file->mountPoint, *file->vfsNode, index, entry);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_OperateFile(kernel::VFSFileOperation operation,
                                                         const kstd::string_view& source, const kstd::string_view& destination) noexcept {
  using kernel::KernelError;
  using kernel::VFSFileOperation;

  if (operation < VFSFileOperation::Move || operation > VFSFileOperation::CreateDirectory)
    return KernelError::InvalidArgument;

  const bool hasDestination = operation == VFSFileOperation::Move;

  const auto valid = [](kstd::string_view path) {
    if (path.size() < 2 || path.size() > kernel::MAX_PATH || path[0] != '/' || path.back() == '/')
      return false;
    bool validComponents = true;
    visitPathComponents(path, [&](const auto part, const size_t start, const size_t) {
      if (start == 0 && part.empty())
        return true;
      if (part.empty() || part == "." || part == "..")
        validComponents = false;
      for (const char c: part)
        if (static_cast<uint8_t>(c) < 32 || c == '\\')
          validComponents = false;
      return validComponents;
    });
    return validComponents;
  };

  if (!valid(source) || (hasDestination ? !valid(destination) : !destination.empty())) return KernelError::InvalidArgument;

  const auto sourceCut    = source.rfind('/');
  const auto sourceParent = source.substr(0, sourceCut ? sourceCut : 1);

  auto opened = KE_VFS_OpenFile(sourceParent, kernel::KIOObject::OpenMode::Read);
  if (!opened)
    return opened.error();
  const auto parent = *opened;
  kernel::KObjectPtr<kernel::KIOObject> target;

  // These temporary opens keep the parent nodes stable while acquiring the volume lock.
  if (hasDestination) {
    const auto cut = destination.rfind('/');

    if (auto result = KE_VFS_OpenFile(destination.substr(0, cut ? cut : 1), kernel::KIOObject::OpenMode::Read); !result) {
      KE_VFS_CloseFile(parent);
      return result.error();
    } else {
      target = *result;
    }
  }

  kstd::error_code status;
  {
    kstd::unique_lock lock(parent->mountPoint->fileMutex);
    auto relativeSource = source.substr(parent->mountPoint->name.size());
    if (relativeSource.starts_with("/")) relativeSource = relativeSource.substr(1);

    bool busy = false;
    for (const auto* file = parent->mountPoint->openFiles; file; file = file->vfsNext) {
      if (file == parent.get() || file == target.get() || file->isDeleted)
        continue;
      if (file->vfsNode->type == kernel::VFSNodeType::Directory) {
        busy = true;
        break;
      }

      const kstd::string_view actual = file->actualPath;

      size_t i = 0;
      for (; i < actual.size() && i < relativeSource.size(); ++i) {
        const auto upper = [](const char c) {
          return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        };

        if (upper(actual[i]) != upper(relativeSource[i]))
          break;
      }

      if (i == relativeSource.size() && (i == actual.size() || actual[i] == '/')) {
        busy = true;
        break;
      }
    }

    if (findMountPoint(source) != parent->mountPoint || (target && findMountPoint(destination) != target->mountPoint))
      status = KernelError::Unsupported;
    else if (parent->vfsNode->type != kernel::VFSNodeType::Directory || (target && target->vfsNode->type != kernel::VFSNodeType::Directory))
      status = KernelError::NotDirectory;
    else if (target && target->mountPoint != parent->mountPoint)
      status = KernelError::Unsupported;
    else if (busy)
      status = KernelError::ResourceConflict;
    else if (!parent->FileSystem()->OperateFile)
      status = KernelError::Unsupported;
    else
      status = parent->FileSystem()->OperateFile(parent->mountPoint, operation, *parent->vfsNode,
                                                 source.substr(sourceCut + 1), target ? target->vfsNode.get() : nullptr,
                                                 target ? destination.substr(destination.rfind('/') + 1) : kstd::string_view{});
  }

  if (target) {
    const auto closed = KE_VFS_CloseFile(target);
    if (!status) status = closed;
  }

  const auto closed = KE_VFS_CloseFile(parent);

  return status
             ? status
             : closed;
}

UNDOS_KERNEL_API_DEF kernel::KBoolResult KE_VFS_QueryMount(uint32_t index, kstd::static_string<kernel::MAX_PATH + 1>& name) noexcept {
  name.clear();
  const auto vfsRoot = KE_OB_GetVFSDirectory();
  if (!vfsRoot)
    return kstd::unexpected(kernel::KernelError::NotInitialized);
  uint32_t seen = 0;
  bool found    = false;
  kstd::unique_lock dirLock(s_vfsDirLock);
  vfsRoot->Each<kernel::KVolumeMountObject>([&](const kernel::KObjectPtr<kernel::KVolumeMountObject>& mount) {
    if (found || !mount->isMounted)
      return;
    const kstd::string_view mountName = mount->name;
    if (mountName.starts_with("//"))
      return;
    if (seen++ != index)
      return;
    name.append(mountName);
    found = true;
  });
  return found;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_VFS_GetVolumeInformation(const kernel::KObjectPtr<kernel::KIOObject>& handle,
                                                                  kernel::KVFSVolumeInformation& information) noexcept {
  information        = {};
  if (!handle) return kernel::KernelError::InvalidHandle;
  if (handle->ops != &kernel::io::FileOps || !handle->mountPoint ||
      !(handle->mode & kernel::KIOObject::OpenMode::Mount))
    return kernel::KernelError::WrongObjectType;
  const auto mount = handle->mountPoint;
  kstd::unique_lock lock(mount->fileMutex);
  if (const auto status = kernel::vfs::detail::verifyMountMediaLocked(mount); status)
    return status;
  if (handle->isClosed) return kernel::KernelError::InvalidState;
  if (!mount->fileSystem)
    return kernel::KernelError::DeviceNotReady;
  const auto copy = [](char* out, size_t capacity, kstd::string_view text) {
    size_t i = 0;
    for (; i + 1 < capacity && i < text.size(); ++i) out[i] = text[i];
    out[i] = 0;
  };
  copy(information.path, sizeof(information.path), mount->name);
  copy(information.fileSystem, sizeof(information.fileSystem), mount->fileSystem->name);
  copy(information.label, sizeof(information.label), mount->volumeLabel);
  information.serialNumber       = mount->serialNumber;
  information.maxComponentLength = 255;
  if (mount->fileSystem->GetVolumeInformation)
    return mount->fileSystem->GetVolumeInformation(mount, information);
  return {};
}
