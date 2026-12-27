#include <kernel/initial/boot_device_vfs.hpp>

#include "mini_fat16.hpp"
#include <expected.hpp>

namespace {
// Per-vnode state: the relative path accumulated across Lookup calls, and
// (after CreateHandle) the full file contents read from the early FAT volume.
struct FS_NodeExtension {
  kstd::static_string<kernel::MAX_PATH + 1> path;
  kstd::vector<uint8_t> data;
  bool loaded = false;
};

kstd::error_code BootDeviceVFS_MountVolume(const kernel::KObjectPtr<kernel::KVolumeMountObject> &volume, const kstd::string_view &options) {
  // We can only support BootDeviceVolume volumes
  const auto device = KE_IO_AcquireDevice(volume->volume);
  if (!device || device->Name() != "BootDeviceVolume") {
    KE_Print("Invalid volume type for BootDeviceVolume file handle");
    return kernel::KernelError::Unsupported;
  }

  (void) options;
  return {};
}

kstd::error_code BootDeviceVFS_UnmountVolume(const kernel::KObjectPtr<kernel::KVolumeMountObject> &) {
  return {};
}

kstd::error_code BootDeviceVFS_GetRootNode(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mountPoint, kernel::KVFSNode &rootOut) {
  (void) mountPoint;

  rootOut.type = kernel::VFSNodeType::Directory;
  rootOut.fsPrivate = kernel::DataBuffer::Create<FS_NodeExtension>();
  if (!rootOut.fsPrivate.as<FS_NodeExtension>()) return kernel::KernelError::OutOfMemory;
  rootOut.size = 0;

  return {};
}

kstd::error_code BootDeviceVFS_Lookup(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mountPoint,
                          const kernel::KVFSNode &parent,
                          kstd::string_view name,
                          kernel::KVFSNode &out) {
  (void) mountPoint;

  // Optimistic Lookup: VFS walks one path component at a time and does not
  // tell the driver whether `name` is intermediate or final. Intermediate
  // components must report Directory or path traversal fails, so every
  // Lookup succeeds as a Directory and only accumulates the relative path.
  // Real existence/type validation happens once in CreateHandle via
  // minifat::ReadFile on the fully built path.
  out.fsPrivate = kernel::DataBuffer::Create<FS_NodeExtension>();
  auto *ctx = out.fsPrivate.as<FS_NodeExtension>();
  if (!ctx) return kernel::KernelError::OutOfMemory;

  const auto *parentCtx = parent.fsPrivate.as<FS_NodeExtension>();
  if (!parentCtx) return kernel::KernelError::InvalidState;
  if (name.size() > ctx->path.capacity() ||
      parentCtx->path.size() + (parentCtx->path.empty() ? 0 : 1) > ctx->path.capacity() - name.size())
    return kernel::KernelError::NameTooLong;
  if (!parentCtx->path.empty()) {
    ctx->path = parentCtx->path;
    ctx->path.append('/');
  }
  ctx->path.append(name);

  out.type = kernel::VFSNodeType::Directory;
  out.size = 0;
  return {};
}

kstd::error_code BootDeviceVFS_CreateHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mountPoint, kernel::KVFSNode &vnode, kernel::KIOObject::OpenMode mode) {
  (void) mountPoint;

  auto *ctx = vnode.fsPrivate.as<FS_NodeExtension>();
  if (!ctx) {
    KE_Print("Invalid node for BootDeviceVolume file handle");
    return kernel::KernelError::InvalidState;
  }

  // BootDeviceVolume is physically read-only (no WriteHandle), but the
  // configuration manager opens hives with ReadWrite so that the same
  // path works once rebound onto the real writable root. Accept any mode that
  // includes Read; writes simply fail later via the missing WriteHandle.
  if (!(mode & kernel::KIOObject::OpenMode::Read)) {
    KE_Print("Invalid open mode for BootDeviceVolume file handle");
    return kernel::KernelError::AccessDenied;
  }

  if (!ctx->loaded) {
    if (const auto error = kernel::initial::minifat::ReadFile(ctx->path, ctx->data);
        error) {
      KE_Print("BootDeviceVolume: failed to read '{}'", static_cast<kstd::string_view>(ctx->path));
      return error;
    }
    ctx->loaded = true;
  }

  vnode.type = kernel::VFSNodeType::File;
  vnode.size = ctx->data.size();
  return {};
}

kstd::expected<uint64_t, kstd::error_code> BootDeviceVFS_ReadHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, const kernel::KVFSNode &vnode, uint64_t offset, const kstd::span<uint8_t> &buffer) {
  const auto *ctx = vnode.fsPrivate.as<FS_NodeExtension>();
  if (!ctx || !ctx->loaded) {
    return kstd::unexpected(kernel::KernelError::InvalidState);
  }

  if (offset >= ctx->data.size()) {
    return 0ull;
  }

  size_t to_read = buffer.size();
  if (to_read > ctx->data.size() - offset) {
    to_read = static_cast<size_t>(ctx->data.size() - offset);
  }

  __builtin_memcpy(buffer.data(), ctx->data.data() + static_cast<size_t>(offset), to_read);
  return to_read;
}

}// namespace

namespace kernel::initial {
void init_boot_device_volume(uint32_t volume_id) {
  if (const auto error = minifat::SelectVolume(volume_id); error) {
    KE_Print("Failed to select BIOS root UUID {:04x}-{:04x}: {}",
             volume_id >> 16, volume_id & 0xffff, error.message());
    HAL_PLATFORM_Panic("Failed to select BIOS root volume", __FILE__, __LINE__);
  }
  const auto created = KE_IO_CreateDevice(
      nullptr, 0,
      "BootDeviceVolume", device_type::Volume);
  if (!created) {
    KE_Print("Failed to create BootDeviceVolume: {}", created.error().message());
    HAL_PLATFORM_Panic("Failed to initialize boot volume", __FILE__, __LINE__);
  }
  const auto &volume = *created;

  {
    const auto registered = KE_VFS_RegisterFilesystemDriver(nullptr, "BootDeviceVolume");

    if (!registered) {
      KE_Print("Failed to register BootDeviceVolume filesystem: {}", registered.error().message());
      HAL_PLATFORM_Panic("Failed to initialize boot volume", __FILE__, __LINE__);
    }
    const auto &filesystem = *registered;

    filesystem->MountVolume = BootDeviceVFS_MountVolume;
    filesystem->UnmountVolume = BootDeviceVFS_UnmountVolume;
    filesystem->GetRootNode = BootDeviceVFS_GetRootNode;
    filesystem->Lookup = BootDeviceVFS_Lookup;
    filesystem->CreateHandle = BootDeviceVFS_CreateHandle;
    filesystem->ReadHandle = BootDeviceVFS_ReadHandle;
  }


  if (const auto mounted = KE_VFS_Mount(volume, "BootDeviceVolume", "/", {})) {
    KE_Print("Failed to mount BootDeviceVolume: {}", mounted.message());
    HAL_PLATFORM_Panic("Failed to initialize boot volume", __FILE__, __LINE__);
  }
}

}// namespace kernel::initial
