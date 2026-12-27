#include "stdkrn.hpp"

#include "ipc/shared_page_array.hpp"

#include <Kernel.hpp>
#include <kernel/ipc.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/hal_interface.hpp>
#include <kernel/mm/vmm.hpp>

extern uint32_t g_page_size;

namespace kernel {

UNDOS_KERNEL_PUBLIC_V1API(SectionResult, KE_MM_CreateSection,
                          kstd::string_view name, size_t size);
UNDOS_KERNEL_PUBLIC_V1API(SectionResult, KE_MM_OpenSection, kstd::string_view name);
UNDOS_KERNEL_PUBLIC_V1API(SectionMapResult, KE_MM_MapSection,
                          KProcessObject &process,
                          const KObjectPtr<KMemoryBackingObject> &section,
                          vmm::ProtectFlags protect);
UNDOS_KERNEL_PUBLIC_V1API(kstd::error_code, KE_MM_UnmapSection,
                          KProcessObject &process, VirtualAddress base);

KMemoryBackingObject::~KMemoryBackingObject() {
  if (kind == Kind::Shared && pages) {
    for (size_t i = 0; i < pageCount; ++i) {
      if (pages[i]) HAL_PMM_FreeFrames(pages[i], 1);
    }
  }
  if (pages) KE_Free(pages);
}

UNDOS_KERNEL_API_DEF SectionResult KE_MM_CreateSection(kstd::string_view name, size_t size) noexcept {
  if (size == 0 || g_page_size == 0) return kstd::unexpected(KernelError::InvalidArgument);
  if (size > SIZE_MAX - (g_page_size - 1)) return kstd::unexpected(KernelError::ArithmeticOverflow);
  const size_t pageCount = (size + g_page_size - 1) / g_page_size;
  if (pageCount > SIZE_MAX / sizeof(PhysicalAddress))
    return kstd::unexpected(KernelError::ArithmeticOverflow);
  const size_t roundedSize = pageCount * g_page_size;

  KObjectPtr<KDirectoryObject> directory;
  kstd::static_string<64> objectName;
  if (name.empty()) {
    directory = KE_OB_GetMemoryDirectory();
    const auto unique = KE_OB_MakeUniqueName(directory, "Section");
    if (!unique) return kstd::unexpected(unique.error());
    kstd::format(objectName, "Section{}", *unique);
  } else {
    if (name.size() >= objectName.capacity()) return kstd::unexpected(KernelError::NameTooLong);
    for (const char character : name) {
      if (character == '/' || character == '\\')
        return kstd::unexpected(KernelError::InvalidArgument);
    }
    directory = KE_OB_GetSectionDirectory();
    objectName = name;
  }
  if (!directory) return kstd::unexpected(KernelError::NotInitialized);

  auto created = CreateKObject<KMemoryBackingObject>(objectName);
  if (!created) return kstd::unexpected(created.error());
  auto &section = **created;
  section.kind = KMemoryBackingObject::Kind::Shared;
  section.size = roundedSize;
  section.pageCount = pageCount;
  section.pages = static_cast<PhysicalAddress *>(KE_Malloc(pageCount * sizeof(PhysicalAddress)));
  if (!section.pages) return kstd::unexpected(KernelError::OutOfMemory);
  for (size_t i = 0; i < pageCount; ++i) section.pages[i] = PhysicalAddress{};

  if (const auto status = KE_OB_InsertObject(directory, *created))
    return kstd::unexpected(status);
  return kstd::move(*created);
}

UNDOS_KERNEL_API_DEF SectionResult KE_MM_OpenSection(kstd::string_view name) noexcept {
  if (name.empty()) return kstd::unexpected(KernelError::InvalidArgument);
  const auto section = KE_OB_FindDirectChildOfType<KMemoryBackingObject>(
      KE_OB_GetSectionDirectory(), name);
  if (!section) return kstd::unexpected(KernelError::NotFound);
  return section;
}

UNDOS_KERNEL_API_DEF SectionMapResult KE_MM_MapSection(
    KProcessObject &process, const KObjectPtr<KMemoryBackingObject> &section,
    vmm::ProtectFlags protect) noexcept {
  if (!section || section->kind != KMemoryBackingObject::Kind::Shared)
    return kstd::unexpected(KernelError::WrongObjectType);
  constexpr auto allowed = vmm::ProtectFlags::READ | vmm::ProtectFlags::WRITE;
  if (!vmm::has_flag(protect, vmm::ProtectFlags::READ) ||
      (static_cast<uint32_t>(protect) & ~static_cast<uint32_t>(allowed)) != 0)
    return kstd::unexpected(KernelError::InvalidArgument);

  const auto mappingProtect = protect | vmm::ProtectFlags::USER;
  const auto mapped = KE_VMM_MapBackingObject(
      process.address_space, section, section->size, mappingProtect);
  if (!mapped) return kstd::unexpected(mapped.error());
  return (*mapped)->start;
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_MM_UnmapSection(
    KProcessObject &process, VirtualAddress address) noexcept {
  if (!address) return KernelError::InvalidAddress;
  auto &as = process.address_space;
  {
    SharedGuard guard(as.lock, true);
    const auto *vad = as.vads.find(address);
    if (!vad || vad->start != address || !vad->backing ||
        vad->backing->kind != KMemoryBackingObject::Kind::Shared)
      return KernelError::InvalidAddress;
  }
  return KE_VMM_FreeRegion(as, address);
}

} // namespace kernel