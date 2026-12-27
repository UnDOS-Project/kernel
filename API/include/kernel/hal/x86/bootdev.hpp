#pragma once

// x86-only public HAL contract. Deliberately kept OUTSIDE of
// kernel/hal_interface.hpp: no other HAL port is required to implement this.
// Built on top of HAL_x86_ExecBiosInt (INT 13h disk services).

#include <kernel/__core.hpp>
#include <span.hpp>

/**
 * @ingroup BOOTDEV
 * @brief Method HAL_BOOTDEV_GetHardDiskCount
 *
 * Returns the BIOS hard disk count from INT 13h AH=08h. On failure, returns
 * false and leaves count unchanged. BIOS disk numbers begin at 0x80.
 */
UNDOS_HAL_PUBLIC_V1API(bool, HAL_BOOTDEV_GetHardDiskCount, uint16_t &count);

/**
 * @ingroup BOOTDEV
 * @brief Method HAL_BOOTDEV_ReadSectors
 *
 * Reads `count` 512-byte sectors starting at absolute LBA `lba` from the
 * BIOS disk `drive` into `buffer`. Uses INT 13h extended read
 * (AH=0x42) when EDD is available; otherwise it converts LBA to BIOS CHS
 * geometry and uses track-limited AH=0x02 reads. Transfers use a supervisor
 * alias of the conventional-memory scratch buffer and are copied into `buffer`
 * only after a successful BIOS call. `buffer` must be large enough
 * for `count * 512` bytes, and the final LBA must not overflow. A zero count
 * succeeds without a BIOS call. Returns false on BIOS error (CF set), invalid
 * arguments, unavailable scratch, BIOS transaction contention, or unsupported
 * geometry. Disk operations wait for each other when scheduling is possible;
 * non-schedulable callers fail rather than wait. A failure after successful chunks can
 * leave that completed prefix in `buffer`. An EDD read error is returned
 * directly and does not trigger a CHS retry.
 */
UNDOS_HAL_PUBLIC_V1API(bool, HAL_BOOTDEV_ReadSectors, uint8_t drive, uint32_t lba, uint32_t count, kstd::span<uint8_t> buffer);
