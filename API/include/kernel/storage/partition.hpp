#pragma once

#include <stddef.h>
#include <stdint.h>

#include <span.hpp>
#include <expected.hpp>
#include <kernel/kerror.hpp>

namespace volmgr {

constexpr uint32_t kSectorSize = 512;

// A discovered partition expressed in absolute byte offset + length on the disk.
struct PartitionInfo {
  uint64_t baseOffsetBytes;
  uint64_t lengthBytes;
};

enum class PartitionScheme {
  None,
  Mbr,
  Gpt,
  // No partition table: sector 0 is a FAT boot sector covering the whole disk.
  SuperFloppy,
};

using ByteView = kstd::span<const uint8_t>;

inline uint16_t ReadLe16(ByteView p) {
  return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(p[1] << 8);
}

inline uint32_t ReadLe32(ByteView p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t ReadLe64(ByteView p) {
  return static_cast<uint64_t>(ReadLe32(p)) |
         (static_cast<uint64_t>(ReadLe32(p.subspan(4))) << 32);
}

// A classic MBR ends with the 0x55 0xAA boot signature at bytes 510/511.
inline bool HasMbrSignature(ByteView sector0) {
  return sector0.size() >= 512 && sector0[510] == 0x55 && sector0[511] == 0xAA;
}

// A protective MBR (present in front of a GPT disk) carries a single partition
// entry whose type byte is 0xEE.
inline bool IsGptProtectiveMbr(ByteView sector0) {
  for (size_t i = 0; i < 4; i++) {
    if (sector0[446 + i * 16 + 4] == 0xEE) return true;
  }
  return false;
}

// The GPT header (LBA 1) begins with the ASCII signature "EFI PART".
inline bool HasGptSignature(ByteView lba1) {
  static const char sig[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
  if (lba1.size() < 8) return false;
  for (size_t i = 0; i < 8; i++) {
    if (static_cast<char>(lba1[i]) != sig[i]) return false;
  }
  return true;
}

// A FAT (DOS 2.0+) boot sector: x86 jump, then a plausible BIOS Parameter Block.
inline bool IsFatBootSector(ByteView sector0) {
  if (sector0.size() < 512) return false;
  const bool jump = (sector0[0] == 0xEB && sector0[2] == 0x90) || sector0[0] == 0xE9;
  if (!jump) return false;
  const uint16_t bytesPerSector = ReadLe16(sector0.subspan(11));
  if (bytesPerSector != 512 && bytesPerSector != 1024 && bytesPerSector != 2048 && bytesPerSector != 4096) return false;
  const uint8_t sectorsPerCluster = sector0[13];
  if (sectorsPerCluster == 0 || (sectorsPerCluster & (sectorsPerCluster - 1)) != 0) return false;
  if (ReadLe16(sector0.subspan(14)) == 0) return false;// reserved sectors
  if (sector0[16] != 1 && sector0[16] != 2) return false;// FAT count
  return sector0[21] >= 0xF0;// media descriptor
}

// Total sectors of a FAT volume in 512-byte units (0 when the BPB has none).
inline uint64_t FatTotalSectors(ByteView sector0) {
  const uint64_t bytesPerSector = ReadLe16(sector0.subspan(11));
  uint64_t total = ReadLe16(sector0.subspan(19));
  if (total == 0) total = ReadLe32(sector0.subspan(32));
  return total * bytesPerSector / kSectorSize;
}

// True when the four MBR entries form a believable partition table: at least
// one used entry, every boot flag 0x00/0x80, used entries start past LBA 0,
// do not overlap and (when `diskSectors` is known) lie inside the disk.
inline bool MbrEntriesLookValid(ByteView sector0, uint64_t diskSectors) {
  uint64_t starts[4]{};
  uint64_t ends[4]{};
  size_t used = 0;
  for (size_t i = 0; i < 4; i++) {
    const ByteView e = sector0.subspan(446 + i * 16);
    if (e[0] != 0x00 && e[0] != 0x80) return false;
    if (e[4] == 0x00) continue;
    const uint64_t start = ReadLe32(e.subspan(8));
    const uint64_t sectors = ReadLe32(e.subspan(12));
    if (start == 0 || sectors == 0) return false;
    if (diskSectors && start + sectors > diskSectors) return false;
    for (size_t j = 0; j < used; j++) {
      if (start < ends[j] && starts[j] < start + sectors) return false;
    }
    starts[used] = start;
    ends[used] = start + sectors;
    used++;
  }
  return used != 0;
}

// Detects the partition scheme. `lba1` may be an empty span when the second
// sector was not read (in which case only MBR can be reported). Order: GPT,
// superfloppy, MBR. `diskSectors` (0 = unknown) refines the MBR plausibility
// check used to tell a FAT boot sector from a real MBR.
inline PartitionScheme DetectScheme(ByteView sector0, ByteView lba1, uint64_t diskSectors = 0) {
  if (!lba1.empty() && HasGptSignature(lba1)) return PartitionScheme::Gpt;
  if (IsFatBootSector(sector0) && !MbrEntriesLookValid(sector0, diskSectors)) return PartitionScheme::SuperFloppy;
  if (HasMbrSignature(sector0)) {
    // A protective MBR without a readable GPT header still means GPT.
    if (IsGptProtectiveMbr(sector0)) return PartitionScheme::Gpt;
    return PartitionScheme::Mbr;
  }
  return PartitionScheme::None;
}

// The single whole-disk volume of a superfloppy: the BPB size, bounded by the
// disk size when it is known.
inline PartitionInfo SuperFloppyVolume(ByteView sector0, uint64_t diskSectors) {
  uint64_t sectors = FatTotalSectors(sector0);
  if (diskSectors && (sectors == 0 || sectors > diskSectors)) sectors = diskSectors;
  return PartitionInfo{0, sectors * kSectorSize};
}

// A partition that starts or ends past the end of the disk is an error (it is
// not clipped). `diskSectors` == 0 means the size is unknown: nothing to check.
inline kstd::error_code ValidatePartition(const PartitionInfo &part, uint64_t diskSectors) {
  if (diskSectors == 0) return {};
  const uint64_t diskBytes = diskSectors * kSectorSize;
  if (part.baseOffsetBytes >= diskBytes || part.lengthBytes > diskBytes - part.baseOffsetBytes)
    return kernel::KernelError::OutOfRange;
  return {};
}

// Parses the 4 primary MBR partition entries (offset 446). Empty (type 0x00),
// GPT-protective (type 0xEE) and zero-length entries are skipped. Returns the
// number of entries written to `out` (bounded by `out.size()`).
inline kstd::expected<size_t, kstd::error_code> ParseMbr(ByteView sector0, kstd::span<PartitionInfo> out) {
  if (!HasMbrSignature(sector0)) return kstd::unexpected(kernel::KernelError::InvalidFormat);
  size_t count = 0;
  for (size_t i = 0; i < 4 && count < out.size(); i++) {
    const ByteView e = sector0.subspan(446 + i * 16);
    const uint8_t type = e[4];
    if (type == 0x00 || type == 0xEE) continue;
    const uint32_t startLba = ReadLe32(e.subspan(8));
    const uint32_t sectors = ReadLe32(e.subspan(12));
    if (sectors == 0) continue;
    out[count].baseOffsetBytes = static_cast<uint64_t>(startLba) * kSectorSize;
    out[count].lengthBytes = static_cast<uint64_t>(sectors) * kSectorSize;
    count++;
  }
  return count;
}

// Parses GPT partition entries from a contiguous `entries` buffer. `header` is
// the GPT header (LBA 1). Unused entries (all-zero type GUID) and reversed
// ranges are skipped. Returns the number of entries written to `out`.
inline kstd::expected<size_t, kstd::error_code> ParseGptEntries(ByteView header, ByteView entries, kstd::span<PartitionInfo> out) {
  if (header.size() < 88 || !HasGptSignature(header)) return kstd::unexpected(kernel::KernelError::InvalidFormat);
  const uint32_t numEntries = ReadLe32(header.subspan(80));
  const uint32_t entrySize = ReadLe32(header.subspan(84));
  if (entrySize < 128) return kstd::unexpected(kernel::KernelError::InvalidFormat);
  size_t count = 0;
  for (uint32_t i = 0; i < numEntries && count < out.size(); i++) {
    const size_t off = static_cast<size_t>(i) * entrySize;
    if (off + entrySize > entries.size()) break;
    const ByteView e = entries.subspan(off, entrySize);
    bool used = false;
    for (size_t b = 0; b < 16; b++) {
      if (e[b] != 0) {
        used = true;
        break;
      }
    }
    if (!used) continue;
    const uint64_t firstLba = ReadLe64(e.subspan(32));
    const uint64_t lastLba = ReadLe64(e.subspan(40));
    if (lastLba < firstLba) continue;
    out[count].baseOffsetBytes = firstLba * kSectorSize;
    out[count].lengthBytes = (lastLba - firstLba + 1) * kSectorSize;
    count++;
  }
  return count;
}

// Range-checks a volume-relative request and converts it to an absolute disk
// byte offset, rejecting requests outside the partition or overflowing the disk offset.
inline kstd::expected<uint64_t, kstd::error_code> ComputeAbsoluteOffset(uint64_t baseOffsetBytes, uint64_t lengthBytes, uint64_t reqOffset, uint64_t reqLength) {
  if (reqOffset > lengthBytes || reqLength > lengthBytes - reqOffset ||
      reqOffset > UINT64_MAX - baseOffsetBytes ||
      reqLength > UINT64_MAX - baseOffsetBytes - reqOffset) {
    return kstd::unexpected(kernel::KernelError::OutOfRange);
  }
  return baseOffsetBytes + reqOffset;
}

} // namespace volmgr
