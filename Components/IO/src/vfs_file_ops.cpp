#include <kernel/vfs.hpp>

#include "stdkrn.hpp"

namespace kernel {
namespace {
kstd::error_code FileRead(KIOObject& io, kstd::span<uint8_t> buffer, size_t& transferred) {
  if (!(io.mode & KIOObject::OpenMode::Read)) return KernelError::AccessDenied;

  transferred = 0;

  const auto read = KE_VFS_ReadFile(&io, buffer);

  if (!read) return read.error();

  transferred = static_cast<size_t>(*read);

  return {};
}

kstd::error_code FileWrite(KIOObject& io, kstd::span<const uint8_t> buffer, size_t& transferred) {
  if (!(io.mode & KIOObject::OpenMode::Write)) return KernelError::AccessDenied;

  transferred = 0;

  const auto written = KE_VFS_WriteFile(&io, buffer);

  if (!written) return written.error();

  transferred = static_cast<size_t>(*written);

  return {};
}

kstd::error_code FileClose(KIOObject& io) {
  return KE_VFS_CloseFile(&io);
}
}// namespace

namespace io {
const KIOOps FileOps{.Read = FileRead, .Write = FileWrite, .Control = {}, .Close = FileClose};
}// namespace io
}// namespace kernel
