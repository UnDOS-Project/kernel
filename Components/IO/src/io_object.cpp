#include "stdkrn.hpp"
#include <kernel/io/adapters.hpp>
#include <kernel/kobject/KIOObject.hpp>

namespace {
// Registered from global constructors (Docs/Development.md#kernel-and-module-global-constructors):
// constant-initialised, so registration order does not matter.
constexpr size_t kMaxObjectAdapters = 8;
constinit kernel::io::ObjectAdapter s_objectAdapters[kMaxObjectAdapters]{};
constinit size_t s_objectAdapterCount = 0;
}

namespace kernel {

KIOObject::~KIOObject() {
  if (!isClosed) {
    // Close ops may wrap `this` in a temporary KObjectPtr; keep it from re-freeing.
    KE_OB_Retain(this);
    (void) Close();
  }
}

kstd::error_code KIOObject::Read(kstd::span<uint8_t> buffer, size_t &transferred) {
  transferred = 0;
  if (isClosed) return KernelError::DeviceError;
  if (!ops || !ops->Read) return KernelError::Unsupported;
  return ops->Read(*this, buffer, transferred);
}

kstd::error_code KIOObject::Write(kstd::span<const uint8_t> buffer, size_t &transferred) {
  transferred = 0;
  if (isClosed) return KernelError::DeviceError;
  if (!ops || !ops->Write) return KernelError::Unsupported;
  return ops->Write(*this, buffer, transferred);
}

kstd::error_code KIOObject::Control(uint32_t code, kstd::span<const uint8_t> input, kstd::span<uint8_t> output, size_t &transferred) {
  transferred = 0;
  if (isClosed) return KernelError::DeviceError;
  if (!ops || !ops->Control) return KernelError::Unsupported;
  return ops->Control(*this, code, input, output, transferred);
}

kstd::error_code KIOObject::Close() {
  if (isClosed) return {};
  if (!ops || !ops->Close) {
    isClosed = true;
    return {};
  }
  return ops->Close(*this);
}

namespace {
kstd::error_code DeviceRead(KIOObject &io, kstd::span<uint8_t> buffer, size_t &transferred) {
  if (!io.device) return KernelError::InvalidArgument;
  if (!(io.mode & KIOObject::OpenMode::Read)) return KernelError::AccessDenied;
  const auto status = KE_IO_ReadDevice(io.device, io.offset, buffer, transferred);
  if (!status) io.offset += transferred;
  return status;
}

kstd::error_code DeviceWrite(KIOObject &io, kstd::span<const uint8_t> buffer, size_t &transferred) {
  if (!io.device) return KernelError::InvalidArgument;
  if (!(io.mode & KIOObject::OpenMode::Write)) return KernelError::AccessDenied;
  const auto status = KE_IO_WriteDevice(io.device, io.offset, buffer, transferred);
  if (!status) io.offset += transferred;
  return status;
}

kstd::error_code DeviceControl(KIOObject &io, uint32_t code, kstd::span<const uint8_t> input, kstd::span<uint8_t> output, size_t &transferred) {
  if (!io.device) return KernelError::InvalidArgument;
  return KE_IO_ControlDevice(io.device, code, input, output, transferred);
}

kstd::error_code DeviceClose(KIOObject &io) {
  io.isClosed = true;
  return {};
}
}// namespace

namespace io {
const KIOOps DeviceOps{.Read = DeviceRead, .Write = DeviceWrite, .Control = DeviceControl, .Close = DeviceClose};
}// namespace io

}// namespace kernel

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KObjectPtr<kernel::KIOObject>, kstd::error_code> KE_IO_CreateDeviceStream(
    const kernel::KDevicePtr<kernel::KDevice> &device,
    kernel::KIOObject::OpenMode mode,
    const kstd::string_view &name) noexcept {
  if (!device) return kstd::unexpected(kernel::KernelError::InvalidArgument);
  auto created = name.empty()
                     ? kernel::CreateAnonymousKObject<kernel::KIOObject>()
                     : kernel::CreateKObject<kernel::KIOObject>(name);
  if (!created) return kstd::unexpected(created.error());
  auto ioObj = kstd::move(*created);

  ioObj->ops = &kernel::io::DeviceOps;
  ioObj->device = device->id;
  ioObj->mode = mode;
  return ioObj;
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::KObjectPtr<kernel::KIOObject>, kstd::error_code> KE_IO_FromObject(
    const kernel::KObjectPtr<kernel::KObject> &obj) noexcept {
  if (!obj) return kstd::unexpected(kernel::KernelError::InvalidHandle);

  if (auto ioObj = obj.As<kernel::KIOObject>()) {
    return ioObj;
  }


  if (const auto devObj = obj.As<kernel::KDeviceObject>()) {
    if (const auto device = KE_IO_AcquireDevice(KE_IO_GetObjectDeviceId(*devObj))) {
      return KE_IO_CreateDeviceStream(device.Ptr(), kernel::KIOObject::OpenMode::ReadWrite, devObj->name);
    }
  }

  for (size_t i = 0; i < s_objectAdapterCount; ++i) {
    auto adapted = s_objectAdapters[i](obj);
    if (adapted || adapted.error() != kernel::KernelError::WrongObjectType) return adapted;
  }

  return kstd::unexpected(kernel::KernelError::WrongObjectType);
}

kstd::error_code kernel::io::RegisterObjectAdapter(ObjectAdapter adapter) noexcept {
  if (!adapter) return KernelError::InvalidArgument;
  for (size_t i = 0; i < s_objectAdapterCount; ++i) {
    if (s_objectAdapters[i] == adapter) return {};
  }
  if (s_objectAdapterCount >= kMaxObjectAdapters) return KernelError::OutOfRange;
  s_objectAdapters[s_objectAdapterCount++] = adapter;
  return {};
}
