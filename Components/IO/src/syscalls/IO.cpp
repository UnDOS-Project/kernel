#include "stdkrn.hpp"
#include "syscalls.hpp"
#include <expected.hpp>
#include <kernel/io/adapters.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/vfs.hpp>
#include <mutex.hpp>

namespace {
struct ActiveIo {
  kernel::ProcessHandleTable::Pin pin;
  kernel::KObjectPtr<kernel::KIOObject> object;
  kernel::KIOObject *operator->() const noexcept { return object.get(); }
  operator const kernel::KObjectPtr<kernel::KIOObject> &() const noexcept {
    return object;
  }
};
kstd::expected<ActiveIo, kstd::error_code>
resolve_io(uint32_t value, kernel::ProcessHandleTable::HandleAccess access) {
  const auto thread = KE_SCHED_GetCurrentThread();
  if (!thread)
    return kstd::unexpected(kernel::KernelError::NoCurrentThread);
  if (!thread->owner_process)
    return kstd::unexpected(kernel::KernelError::NoCurrentProcess);
  auto &handles = thread->owner_process->handles;
  const auto handle = static_cast<kernel::KHandle>(value);
  auto entry = handles.Lookup(handle);
  if (!entry)
    return kstd::unexpected(kernel::KernelError::InvalidHandle);
  if ((static_cast<uint32_t>(entry->access) & static_cast<uint32_t>(access)) !=
      static_cast<uint32_t>(access))
    return kstd::unexpected(kernel::KernelError::AccessDenied);

  auto object = entry->object.As<kernel::KIOObject>();
  if (!object)
    return kstd::unexpected(kernel::KernelError::WrongObjectType);
  return ActiveIo{kstd::move(entry), kstd::move(object)};
}
bool has_file_cursor_access(const ActiveIo &active) {
  const auto access = static_cast<uint32_t>(active.pin->access);
  return (access & static_cast<uint32_t>(kernel::ProcessHandleTable::HandleAccess::Read)) ||
         (access & static_cast<uint32_t>(kernel::ProcessHandleTable::HandleAccess::Write));
}
}// namespace

kstd::error_code handle_Open_V1(__KRN_IO_OPEN_V1 &&args) {
  args.handle = UINT32_MAX;
  const auto currentThread = KE_SCHED_GetCurrentThread();
  if (currentThread == nullptr)
    return kernel::KernelError::NoCurrentThread;
  const auto proc = currentThread->owner_process;
  if (!proc)
    return kernel::KernelError::NoCurrentProcess;

  kernel::KIOObject::OpenMode mode = {};
  kernel::ProcessHandleTable::HandleAccess access = {};
  constexpr uint32_t supported = FileOpenMode_Read | FileOpenMode_Write | FileOpenMode_Append |
                                 FileOpenMode_Create | FileOpenMode_Truncate | FileOpenMode_Exclusive |
                                 FileOpenMode_SetBasicInformation | FileOpenMode_Rename | FileOpenMode_Duplicate |
                                 FileOpenMode_Delete | FileOpenMode_CreateDirectory | FileOpenMode_Mount;
  if ((static_cast<uint32_t>(args.mode) & ~supported) != 0)
    return kernel::KernelError::InvalidArgument;
  const auto allocate = [&](const kernel::KObjectPtr<kernel::KIOObject> &object,
                            kernel::ProcessHandleTable::HandleFlags flags) -> kstd::error_code {
    const auto result = proc->handles.Allocate(object, access, flags);
    if (!result)
      return result.error();
    args.handle = static_cast<uint32_t>(*result);
    return {};
  };

  if ((args.mode & FileOpenMode_Read) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Read;
    access = access | kernel::ProcessHandleTable::HandleAccess::Read;
  }
  if ((args.mode & FileOpenMode_Write) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Write;
    access = access | kernel::ProcessHandleTable::HandleAccess::Write;
  }
  if ((args.mode & FileOpenMode_Append) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Append;
  }
  if ((args.mode & FileOpenMode_Create) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Create;
  }
  if ((args.mode & FileOpenMode_Truncate) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Truncate;
  }
  if ((args.mode & FileOpenMode_Exclusive) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Exclusive;
  }
  if ((args.mode & FileOpenMode_SetBasicInformation) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::SetBasicInformation;
    access = access | kernel::ProcessHandleTable::HandleAccess::SetBasicInformation;
  }
  if ((args.mode & FileOpenMode_Rename) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Rename;
    access = access | kernel::ProcessHandleTable::HandleAccess::Rename;
  }
  if ((args.mode & FileOpenMode_Duplicate) != 0) {
    access = access | kernel::ProcessHandleTable::HandleAccess::Duplicate;
  }
  if ((args.mode & FileOpenMode_Delete) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Delete;
    access = access | kernel::ProcessHandleTable::HandleAccess::Delete;
  }
  if ((args.mode & FileOpenMode_CreateDirectory) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::CreateDirectory;
  }
  if ((args.mode & FileOpenMode_Mount) != 0) {
    mode = mode | kernel::KIOObject::OpenMode::Mount;
  }

  // Object Manager device/stream lookup
  kstd::string_view pathView = args.path;
  if (!(mode & (kernel::KIOObject::OpenMode::CreateDirectory | kernel::KIOObject::OpenMode::Mount)) &&
      (pathView.starts_with("\\") || pathView.starts_with("/"))) {
    kstd::string normalized;
    normalized.reserve(pathView.size());
    if (normalized.capacity() < pathView.size())
      return kernel::KernelError::OutOfMemory;
    for (const char c: pathView) {
      if (c == '\\') {
        if (normalized.empty() || normalized[normalized.size() - 1] != '/') {
          normalized.push_back('/');
        }
      } else {
        normalized.push_back(c);
      }
    }

    if (const auto obj = KE_OB_LookupObject(normalized)) {
      if (const auto devObj = obj.As<kernel::KDeviceObject>()) {
        if (const auto device = KE_IO_AcquireDevice(KE_IO_GetObjectDeviceId(*devObj))) {
          const auto ioObj = KE_IO_CreateDeviceStream(device.Ptr(), mode, devObj->name);
          if (!ioObj)
            return ioObj.error();
          return allocate(*ioObj, kernel::ProcessHandleTable::HandleFlags::None);
        }
      }
      if (const auto ioObj = KE_IO_FromObject(obj)) {
        return allocate(*ioObj, kernel::ProcessHandleTable::HandleFlags::None);
      } else if (ioObj.error() != kernel::KernelError::WrongObjectType) {
        return ioObj.error();
      }
    }
  }

  // \Device\<Name> never falls through to the VFS: a missing device is NotFound.
  if (!(mode & kernel::KIOObject::OpenMode::Mount) &&
      (pathView.starts_with("\\Device\\") || pathView.starts_with("/Device/")))
    return kernel::KernelError::NotFound;

  // A VFS file ?
  const auto ioObj = KE_VFS_OpenFile(args.path, mode);
  if (!ioObj)
    return ioObj.error();
  const auto status = allocate(*ioObj, kernel::ProcessHandleTable::HandleFlags::None);
  if (status) (void) KE_VFS_CloseFile(*ioObj);
  return status;
}

kstd::error_code handle_Close_V1(__KRN_IO_CLOSE_V1 &&args) {
  const auto currentThread = KE_SCHED_GetCurrentThread();
  if (currentThread == nullptr)
    return kernel::KernelError::NoCurrentThread;
  const auto proc = currentThread->owner_process;
  if (!proc)
    return kernel::KernelError::NoCurrentProcess;

  const auto h = static_cast<kernel::KHandle>(args.handle);
  return proc->handles.Close(h);
}

kstd::error_code handle_Seek_V1(__KRN_IO_SEEK_V1 &&args) {
  args.position = 0;
  const auto resolved = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::None);
  if (!resolved) return resolved.error();
  if (!has_file_cursor_access(*resolved)) return kernel::KernelError::AccessDenied;
  kernel::VFSSeekOrigin origin;
  switch (args.origin) {
    case FileSeekOrigin_Start: origin = kernel::VFSSeekOrigin::Start; break;
    case FileSeekOrigin_Current: origin = kernel::VFSSeekOrigin::Current; break;
    case FileSeekOrigin_End: origin = kernel::VFSSeekOrigin::End; break;
    default: return kernel::KernelError::InvalidArgument;
  }
  const auto result = KE_VFS_SeekFileRelative(*resolved, args.offset, origin);
  if (!result) return result.error();
  args.position = *result;
  return {};
}

kstd::error_code handle_Tell_V1(__KRN_IO_TELL_V1 &&args) {
  args.position = 0;
  const auto resolved = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::None);
  if (!resolved) return resolved.error();
  if (!has_file_cursor_access(*resolved)) return kernel::KernelError::AccessDenied;
  const auto result = KE_VFS_TellFile(*resolved);
  if (!result) return result.error();
  args.position = *result;
  return {};
}

kstd::error_code handle_SetEndOfFileByHandle_V1(
    __KRN_IO_SETENDOFFILEBYHANDLE_V1 &&args) {
  const auto resolved = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::Write);
  if (!resolved) return resolved.error();
  return KE_VFS_SetEndOfFile(*resolved, args.endOfFile);
}

kstd::error_code handle_ReadDirectory_V1(__KRN_IO_READDIRECTORY_V1 &&args) {
  args.found = 0;
  args.information = {};
  const size_t capacity = args.name_len;
  args.name_len = 0;
  const auto file = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::Read);
  if (!file)
    return file.error();
  kernel::KVFSDirectoryEntry entry{};
  const auto result = KE_VFS_ReadDirectory(*file, args.index, entry);
  if (!result)
    return result.error();
  if (!*result)
    return {};
  size_t length = 0;
  while (length < sizeof(entry.name) && entry.name[length]) ++length;
  if (length == sizeof(entry.name))
    return kernel::KernelError::InvalidData;
  const size_t required = length + 1;
  args.name_len = required;
  args.found = 1;
  args.information = {.size = entry.size, .attributes = entry.attributes, .creationTime = entry.creationTime, .lastAccessTime = entry.lastAccessTime, .lastWriteTime = entry.lastWriteTime};
  if (!args.name || capacity == 0)
    return {};
  if (capacity < required)
    return kernel::KernelError::BufferTooSmall;
  for (size_t i = 0; i < required; ++i) args.name.get()[i] = entry.name[i];
  return {};
}

kstd::error_code handle_GetFileInformation_V1(__KRN_IO_GETFILEINFORMATION_V1 &&args) {
  args.information = {};
  const auto resolved = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::Read);
  if (!resolved)
    return resolved.error();
  const auto &file = *resolved;
  if (file->ops != &kernel::io::FileOps)
    return kernel::KernelError::WrongObjectType;
  if (!file->mountPoint) return kernel::KernelError::InvalidState;
  kstd::unique_lock lock(file->mountPoint->fileMutex);
  if (file->mountPoint->mediaGone || file->mountPoint->mediaInvalid)
    return kernel::KernelError::MediaChanged;
  if (file->isClosed || file->isDeleted || !file->vfsNode)
    return kernel::KernelError::InvalidState;
  const auto &node = *file->vfsNode;
  args.information = {.size = node.size, .attributes = node.attributes, .creationTime = node.creationTime, .lastAccessTime = node.lastAccessTime, .lastWriteTime = node.lastWriteTime};
  return {};
}

kstd::error_code handle_Sync_V1(__KRN_IO_SYNC_V1 &&args) {
  const auto file = resolve_io(args.handle, {});
  if (!file)
    return file.error();
  const auto required = ((*file)->mode & kernel::KIOObject::OpenMode::Mount)
      ? kernel::ProcessHandleTable::HandleAccess::Read
      : kernel::ProcessHandleTable::HandleAccess::Write;
  if ((static_cast<uint32_t>(file->pin->access) & static_cast<uint32_t>(required)) != static_cast<uint32_t>(required))
    return kernel::KernelError::AccessDenied;
  return KE_VFS_SyncFile(*file);
}

kstd::error_code handle_QueryMount_V1(__KRN_IO_QUERYMOUNT_V1 &&args) {
  args.found = 0;
  const size_t capacity = args.mountPoint_len;
  args.mountPoint_len = 0;
  kstd::static_string<kernel::MAX_PATH + 1> name;
  const auto result = KE_VFS_QueryMount(args.index, name);
  if (!result)
    return result.error();
  if (!*result)
    return {};
  const size_t required = name.size() + 1;
  args.mountPoint_len = required;
  args.found = 1;
  if (!args.mountPoint || capacity == 0)
    return {};
  if (capacity < required)
    return kernel::KernelError::BufferTooSmall;
  for (size_t i = 0; i < name.size(); ++i) args.mountPoint.get()[i] = name[i];
  args.mountPoint.get()[name.size()] = 0;
  return {};
}

namespace {
// Query-length-then-fill for a NUL-terminated kernel string.
kstd::error_code fill_string(kernel::borrowed_ptr<char> &out, size_t &length, const char *text) {
  const size_t capacity = length;
  size_t size = 0;
  while (text[size]) ++size;
  length = size + 1;
  if (!out || capacity == 0)
    return {};
  if (capacity < length)
    return kernel::KernelError::BufferTooSmall;
  for (size_t i = 0; i < length; ++i) out.get()[i] = text[i];
  return {};
}
}// namespace

kstd::error_code handle_GetVolumeInformation_V1(__KRN_IO_GETVOLUMEINFORMATION_V1 &&args) {
  const size_t pathCapacity = args.path_len, labelCapacity = args.label_len, fileSystemCapacity = args.fileSystem_len;
  args.path_len = args.label_len = args.fileSystem_len = 0;
  args.serialNumber = 0;
  args.maxComponentLength = 0;
  args.flags = static_cast<VolumeFlags>(0);
  const auto handle = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::Read);
  if (!handle) return handle.error();
  kernel::KVFSVolumeInformation information{};
  if (const auto status = KE_VFS_GetVolumeInformation(*handle, information); status)
    return status;
  information.label[sizeof(information.label) - 1] = 0;
  information.fileSystem[sizeof(information.fileSystem) - 1] = 0;
  args.serialNumber = information.serialNumber;
  args.maxComponentLength = information.maxComponentLength;
  uint32_t flags = 0;
  if (information.readOnly)
    flags |= VolumeFlags_ReadOnly;
  if (information.casePreserved)
    flags |= VolumeFlags_CasePreserved;
  args.flags = static_cast<VolumeFlags>(flags);
  args.path_len = pathCapacity;
  args.label_len = labelCapacity;
  args.fileSystem_len = fileSystemCapacity;
  if (const auto status = fill_string(args.path, args.path_len, information.path); status)
    return status;
  if (const auto status = fill_string(args.label, args.label_len, information.label); status)
    return status;
  return fill_string(args.fileSystem, args.fileSystem_len, information.fileSystem);
}

kstd::error_code handle_MoveFile_V1(__KRN_IO_MOVEFILE_V1 &&args) {
  const auto source = resolve_io(args.sourceFile, kernel::ProcessHandleTable::HandleAccess::Rename);
  if (!source) return source.error();
  const auto destination = resolve_io(args.destinationDirectory, kernel::ProcessHandleTable::HandleAccess::Rename);
  if (!destination) return destination.error();
  return KE_VFS_MoveHandle(*source, *destination, args.newName, static_cast<uint32_t>(args.flags));
}

kstd::error_code handle_SetBasicFileInformationByHandle_V1(__KRN_IO_SETBASICFILEINFORMATIONBYHANDLE_V1 &&args) {
  const auto file = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::SetBasicInformation);
  if (!file) return file.error();
  const kernel::KVFSBasicInformation information{
      args.information.attributes, args.information.creationTime,
      args.information.lastAccessTime, args.information.lastWriteTime};
  return KE_VFS_SetBasicInformation(*file, static_cast<uint32_t>(args.fields), information);
}

kstd::error_code handle_DeleteFileByHandle_V1(__KRN_IO_DELETEFILEBYHANDLE_V1 &&args) {
  const auto file = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::Delete);
  if (!file) return file.error();
  return KE_VFS_DeleteHandle(*file);
}

/** Reads data from an open handle into `data`. */
kstd::error_code handle_Read_V1(__KRN_IO_READ_V1 &&args) {
  const auto resolved = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::Read);
  if (!resolved)
    return resolved.error();

  size_t transferred = 0;
  const auto status = (*resolved)->Read(args.data, transferred);
  if (status)
    return status;
  if (transferred > args.data.size())
    return kernel::KernelError::IoError;

  args.data_len = static_cast<decltype(args.data_len)>(transferred);
  return {};
}

/** Writes data from `data` to an open handle and reports the bytes accepted. */
kstd::error_code handle_Write_V1(__KRN_IO_WRITE_V1 &&args) {
  args.transferred = 0;
  const auto resolved = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::Write);
  if (!resolved)
    return resolved.error();
  size_t transferred = 0;
  const auto status = (*resolved)->Write({args.data.get(), args.data.size()}, transferred);
  if (status)
    return status;
  if (transferred > args.data.size())
    return kernel::KernelError::IoError;
  args.transferred = static_cast<uint32_t>(transferred);
  return {};
}

/** Sends a control code to the device behind an open handle. */
kstd::error_code handle_Control_V1(__KRN_IO_CONTROL_V1 &&args) {
  const auto resolved = resolve_io(args.handle, kernel::ProcessHandleTable::HandleAccess::None);
  if (!resolved)
    return resolved.error();

  size_t transferred = 0;
  const auto status = (*resolved)->Control(
      args.code,
      kstd::span<const uint8_t>(args.input.get(), args.input.size()),
      kstd::span<uint8_t>(args.output.get(), args.output_len),
      transferred);
  if (status)
    return status;
  if (transferred > args.output.size())
    return kernel::KernelError::IoError;

  args.output_len = static_cast<decltype(args.output_len)>(transferred);
  return {};
}
