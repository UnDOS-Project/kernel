#pragma once

#include <kernel/__core.hpp>
#include <kernel/hal/x86/bios.hpp>

struct HAL_x86_GdtDescriptor {
  uint32_t base = 0;
  uint32_t limit = 0;
  uint8_t access = 0;
  uint8_t granularity = 0;
};

enum class HAL_x86_FirmwareCallStatus : uint8_t {
  Completed,
  Busy,
  Unavailable,
  MonitorFailure
};

using HAL_x86_BiosIntPolicy = bool (*)(uint8_t interrupt_number,
                                      const HAL_x86_BiosRegsEx &regs) noexcept;

// Firmware descriptors are restricted to caller-owned GDT slots 6..9.
UNDOS_HAL_PUBLIC_V1API(bool, HAL_x86_SetFirmwareDescriptor,
                       uint8_t slot, const HAL_x86_GdtDescriptor &descriptor);

// Registers one kernel BIOS-call filter. INT 15h calls are unavailable until
// a filter is installed. The filter runs before arbitration and firmware entry.
UNDOS_HAL_PUBLIC_V1API(bool, HAL_x86_RegisterBiosIntPolicy,
                       HAL_x86_BiosIntPolicy policy);

// Protected-mode far calls and v86 interrupts share the same nonblocking
// firmware-call arbitration.
UNDOS_HAL_PUBLIC_V1API(HAL_x86_FirmwareCallStatus, HAL_x86_ProtectedFarCall,
                       uint16_t code_selector, uint32_t entry_offset,
                       uint16_t data_selector, HAL_x86_BiosRegsEx &regs);
