#include "stdkrn.hpp"
#include "syscalls.hpp"

#include "ipc_common.hpp"

#include <kernel/ipc.hpp>
#include <kernel/object_manager.hpp>
#include <undos/abi.h>

using namespace kernel;

namespace {
constexpr uint32_t kAllowedSectionAccess =
    static_cast<uint32_t>(ProcessHandleTable::HandleAccess::Read) |
    static_cast<uint32_t>(ProcessHandleTable::HandleAccess::Write) |
    static_cast<uint32_t>(ProcessHandleTable::HandleAccess::Duplicate);

kstd::expected<ProcessHandleTable::HandleAccess, kstd::error_code> section_access(uint32_t bits) {
  if ((bits & ~kAllowedSectionAccess) != 0 ||
      (bits & static_cast<uint32_t>(ProcessHandleTable::HandleAccess::Read)) == 0)
    return kstd::unexpected(KernelError::InvalidArgument);
  return static_cast<ProcessHandleTable::HandleAccess>(bits);
}

kstd::error_code bind_section_handle(KProcessObject &process,
                                     const KObjectPtr<KMemoryBackingObject> &section,
                                     ProcessHandleTable::HandleAccess access,
                                     uintptr_t &outHandle) {
  const auto allocated = process.handles.Allocate(
      KObjectPtr<KObject>(section.get()), access, ProcessHandleTable::HandleFlags::None);
  if (!allocated) return allocated.error();
  outHandle = static_cast<uintptr_t>(*allocated);
  return {};
}
} // namespace

kstd::error_code handle_CreateSection_V1(__KRN_IPC_CREATESECTION_V1 &&args) {
  args.handle = UINT32_MAX;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto access = section_access(static_cast<uint32_t>(args.access));
  if (!access) return access.error();
  const auto section = KE_MM_CreateSection(kstd::string_view(args.name), args.size);
  if (!section) return section.error();
  return bind_section_handle(*proc, *section, *access, args.handle);
}

kstd::error_code handle_OpenSection_V1(__KRN_IPC_OPENSECTION_V1 &&args) {
  args.handle = UINT32_MAX;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto access = section_access(static_cast<uint32_t>(args.access));
  if (!access) return access.error();
  const auto section = KE_MM_OpenSection(kstd::string_view(args.name));
  if (!section) return section.error();
  return bind_section_handle(*proc, *section, *access, args.handle);
}

kstd::error_code handle_MapSection_V1(__KRN_IPC_MAPSECTION_V1 &&args) {
  args.address = 0;
  args.size = 0;
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<KHandle>(args.handle));
  if (!entry) return KernelError::InvalidHandle;
  const auto section = entry->object.As<KMemoryBackingObject>();
  if (!section) return KernelError::WrongObjectType;
  if (!ipc::has_access(entry->access, ProcessHandleTable::HandleAccess::Read))
    return KernelError::AccessDenied;

  const uint32_t protectBits = static_cast<uint32_t>(args.protect);
  if (protectBits & static_cast<uint32_t>(MemoryProtectFlags_Execute))
    return KernelError::InvalidArgument;
  const auto protect = static_cast<vmm::ProtectFlags>(protectBits);
  if (vmm::has_flag(protect, vmm::ProtectFlags::WRITE) &&
      !ipc::has_access(entry->access, ProcessHandleTable::HandleAccess::Write))
    return KernelError::AccessDenied;

  const auto mapped = KE_MM_MapSection(*proc, section, protect);
  if (!mapped) return mapped.error();
  args.address = mapped->value;
  args.size = static_cast<uint32_t>(section->size);
  return {};
}

kstd::error_code handle_UnmapSection_V1(__KRN_IPC_UNMAPSECTION_V1 &&args) {
  const auto proc = ipc::current_process();
  if (!proc) return KernelError::NoCurrentProcess;
  return KE_MM_UnmapSection(*proc, VirtualAddress(args.address));
}