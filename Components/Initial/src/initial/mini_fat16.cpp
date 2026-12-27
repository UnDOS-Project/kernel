#include "mini_fat16.hpp"

#include <kernel/hal/x86/bootdev.hpp>

#include <kernel/storage/partition.hpp>

namespace kernel::initial::minifat {
namespace {

constexpr uint32_t kSectorSize = 512;
constexpr uint8_t kAttrLongName = 0x0F;
constexpr uint8_t kAttrDirectory = 0x10;
constexpr uint8_t kAttrVolumeId = 0x08;
constexpr uint8_t kEntryDeleted = 0xE5;
constexpr uint8_t kEntryEnd = 0x00;

struct [[gnu::packed]] FatDirEntry {
  char name[11];
  uint8_t attr;
  uint8_t ntReserved;
  uint8_t createTimeTenth;
  uint16_t createTime;
  uint16_t createDate;
  uint16_t lastAccessDate;
  uint16_t firstClusterHigh;
  uint16_t writeTime;
  uint16_t writeDate;
  uint16_t firstClusterLow;
  uint32_t fileSize;
};

static_assert(sizeof(FatDirEntry) == 32);

enum class FatType { Fat12, Fat16, Fat32 };

struct Volume {
  uint8_t drive = 0;
  uint32_t partitionLba = 0;
  uint64_t partitionSectors = 0;
  FatType type = FatType::Fat16;
  uint16_t bytesPerSector = kSectorSize;
  uint8_t sectorsPerCluster = 0;
  uint32_t fatStartSector = 0;
  uint32_t fatSizeSectors = 0;
  uint32_t rootDirSector = 0; // partition-relative
  uint32_t rootDirSectors = 0;
  uint32_t rootCluster = 0;
  uint32_t dataStartSector = 0;// partition-relative
  uint32_t bytesPerCluster = 0;
  uint32_t totalSectors = 0;
  uint32_t totalClusters = 0;
};

Volume selectedVolume{};
bool volumeSelected = false;
uint8_t gptEntries[128 * 128];

inline uint16_t read_le16(const uint8_t *p) {
  return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

bool fat_volume_id(const uint8_t *sector, uint32_t &serial, bool &supported, Volume &vol) {
  const volmgr::ByteView view(sector, kSectorSize);
  if (!volmgr::HasMbrSignature(view)) return false;
  const uint32_t bytes = read_le16(sector + 11);
  const uint32_t clusterSize = sector[13];
  const uint32_t reserved = read_le16(sector + 14);
  const uint32_t fats = sector[16];
  const uint32_t rootEntries = read_le16(sector + 17);
  uint32_t total = read_le16(sector + 19);
  if (!total) total = volmgr::ReadLe32(view.subspan(32));
  uint32_t fatSize = read_le16(sector + 22);
  if (!fatSize) fatSize = volmgr::ReadLe32(view.subspan(36));
  if (bytes < 512 || bytes > 4096 || (bytes & (bytes - 1)) ||
      !clusterSize || (clusterSize & (clusterSize - 1)) || clusterSize > 128 ||
      !reserved || !fats || !total || !fatSize)
    return false;
  const uint64_t rootSectors = (static_cast<uint64_t>(rootEntries) * 32 + bytes - 1) / bytes;
  const uint64_t metadata = static_cast<uint64_t>(reserved) + static_cast<uint64_t>(fats) * fatSize + rootSectors;
  if (metadata >= total) return false;
  const uint32_t clusters = static_cast<uint32_t>((total - metadata) / clusterSize);
  if (clusters >= 0x0ffffff0u) return false;
  const bool fat32 = clusters >= 65525;
  const uint64_t fatBytes = clusters < 4085
      ? (static_cast<uint64_t>(clusters + 2) * 3 + 1) / 2
      : static_cast<uint64_t>(clusters + 2) * (fat32 ? 4 : 2);
  if (fatBytes > static_cast<uint64_t>(fatSize) * bytes) return false;
  if (fat32) {
    const uint32_t root = volmgr::ReadLe32(view.subspan(44));
    if (root < 2 || root >= clusters + 2) return false;
  }
  const size_t signatureOffset = fat32 ? 66 : 38;
  if (sector[signatureOffset] != 0x28 && sector[signatureOffset] != 0x29)
    return false;
  serial = volmgr::ReadLe32(view.subspan(signatureOffset + 1));
  vol.type = fat32 ? FatType::Fat32 : clusters < 4085 ? FatType::Fat12 : FatType::Fat16;
  vol.bytesPerSector = static_cast<uint16_t>(bytes);
  vol.sectorsPerCluster = static_cast<uint8_t>(clusterSize);
  vol.fatStartSector = reserved;
  vol.fatSizeSectors = fatSize;
  vol.rootDirSector = static_cast<uint32_t>(static_cast<uint64_t>(reserved) + static_cast<uint64_t>(fats) * fatSize);
  vol.rootDirSectors = static_cast<uint32_t>(rootSectors);
  vol.rootCluster = fat32 ? volmgr::ReadLe32(view.subspan(44)) : 0;
  vol.dataStartSector = static_cast<uint32_t>(metadata);
  vol.bytesPerCluster = bytes * clusterSize;
  vol.totalSectors = total;
  vol.totalClusters = clusters;
  supported = bytes == kSectorSize;
  if (fat32) {
    const uint16_t flags = read_le16(sector + 40);
    const uint32_t activeFat = (flags & 0x80) ? flags & 0x0f : 0;
    if (read_le16(sector + 22) != 0 || rootEntries != 0 ||
        read_le16(sector + 42) != 0 || activeFat >= fats) {
      supported = false;
    } else {
      vol.fatStartSector += activeFat * fatSize;
    }
  } else if (read_le16(sector + 22) == 0 || rootEntries == 0) {
    supported = false;
  }
  return true;
}

kstd::error_code read_abs_sectors(uint8_t drive, uint32_t lba, uint32_t count, kstd::span<uint8_t> buffer) {
  return HAL_BOOTDEV_ReadSectors(drive, lba, count, buffer) ? KernelError::Success : KernelError::IoError;
}

kstd::error_code read_part_sectors(const Volume &vol, uint32_t rel_lba, uint32_t count, kstd::span<uint8_t> buffer) {
  if (rel_lba > vol.partitionSectors || count > vol.partitionSectors - rel_lba) return KernelError::OutOfRange;
  const uint64_t absoluteLba = static_cast<uint64_t>(vol.partitionLba) + rel_lba;
  if (absoluteLba > UINT32_MAX || (count && static_cast<uint64_t>(count - 1) > UINT32_MAX - absoluteLba)) {
    return KernelError::ArithmeticOverflow;
  }
  return read_abs_sectors(vol.drive, static_cast<uint32_t>(absoluteLba), count, buffer);
}

char to_upper_ascii(char c) {
  return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

kstd::error_code to_short_name(kstd::string_view name, char out[11]) {
  for (size_t i = 0; i < 11; ++i) {
    out[i] = ' ';
  }

  // Skip empty components.
  if (name.empty() || name == "." || name == "..") {
    return KernelError::InvalidArgument;
  }

  // Match tools/make-initial-disk.py's 8.3 truncation exactly:
  //   base, ext = os.path.splitext(name)
  //   ext = ext.lstrip('.').upper()[:3]
  //   base = base.upper()[:8]
  // so long names like "LocalMachine" become "LOCALMAC   " on disk and
  // must still resolve when the kernel asks for the full long name.
  size_t dot = kstd::string_view::npos;
  for (size_t i = 0; i < name.size(); ++i) {
    if (name[i] == '.') {
      // splitext keeps only the final extension separator.
      dot = i;
    }
  }

  const kstd::string_view base = (dot == kstd::string_view::npos) ? name : name.substr(0, dot);
  const kstd::string_view ext =
      (dot == kstd::string_view::npos) ? kstd::string_view{} : name.substr(dot + 1);

  if (base.empty()) {
    return KernelError::InvalidArgument;
  }

  const size_t base_len = base.size() > 8 ? 8 : base.size();
  const size_t ext_len = ext.size() > 3 ? 3 : ext.size();

  for (size_t i = 0; i < base_len; ++i) {
    out[i] = to_upper_ascii(base[i]);
  }
  for (size_t i = 0; i < ext_len; ++i) {
    out[8 + i] = to_upper_ascii(ext[i]);
  }
  return {};
}

bool names_equal(const char entry[11], const char want[11]) {
  for (size_t i = 0; i < 11; ++i) {
    if (entry[i] != want[i]) {
      return false;
    }
  }
  return true;
}

kstd::error_code open_volume(Volume &vol) {
  if (!volumeSelected) {
    return KernelError::DeviceNotReady;
  }
  vol = selectedVolume;

  uint8_t bpb_sector[kSectorSize];
  if (const auto error = read_part_sectors(vol, 0, 1, kstd::span<uint8_t>(bpb_sector, kSectorSize));
      error) {
    return error;
  }
  uint32_t serial = 0;
  bool supported = false;
  if (!fat_volume_id(bpb_sector, serial, supported, vol)) return KernelError::InvalidData;
  if (!supported) return KernelError::Unsupported;
  if (vol.totalSectors > vol.partitionSectors) return KernelError::InvalidData;
  return {};
}

bool is_end_of_chain(const Volume &vol, uint32_t cluster) {
  switch (vol.type) {
    case FatType::Fat12: return cluster >= 0x0ff8;
    case FatType::Fat16: return cluster >= 0xfff8;
    case FatType::Fat32: return cluster >= 0x0ffffff8;
  }
  return false;
}

uint32_t entry_cluster(const Volume &vol, const FatDirEntry &entry) {
  return vol.type == FatType::Fat32
      ? ((static_cast<uint32_t>(entry.firstClusterHigh) << 16) | entry.firstClusterLow) & 0x0fffffff
      : entry.firstClusterLow;
}

kstd::error_code read_fat_entry(const Volume &vol, uint32_t cluster, uint32_t &next_out) {
  const uint32_t offset_bytes = vol.type == FatType::Fat12 ? cluster + cluster / 2 :
      cluster * (vol.type == FatType::Fat16 ? 2u : 4u);
  const uint32_t width = vol.type == FatType::Fat32 ? 4 : 2;
  if (static_cast<uint64_t>(offset_bytes) + width >
      static_cast<uint64_t>(vol.fatSizeSectors) * kSectorSize)
    return KernelError::OutOfRange;
  const uint32_t sector = vol.fatStartSector + (offset_bytes / vol.bytesPerSector);
  const uint32_t entry_off = offset_bytes % vol.bytesPerSector;

  uint8_t sector_buf[2 * kSectorSize];
  const uint32_t count = entry_off + width > kSectorSize ? 2 : 1;
  if (const auto error = read_part_sectors(vol, sector, count, {sector_buf, count * kSectorSize});
      error) {
    return error;
  }
  uint32_t value = read_le16(sector_buf + entry_off);
  if (vol.type == FatType::Fat12)
    value = cluster & 1u ? value >> 4 : value & 0x0fff;
  else if (vol.type == FatType::Fat32)
    value = volmgr::ReadLe32({sector_buf + entry_off, 4}) & 0x0fffffff;
  next_out = value;
  return {};
}

kstd::error_code cluster_to_lba(const Volume &vol, uint32_t cluster, uint32_t &rel_lba_out) {
  if (cluster < 2) {
    return KernelError::InvalidData;
  }
  if (cluster - 2 >= vol.totalClusters) return KernelError::OutOfRange;
  const uint32_t reserved = vol.type == FatType::Fat12 ? 0x0ff0 :
      vol.type == FatType::Fat16 ? 0xfff0 : 0x0ffffff0;
  if (cluster >= reserved) return KernelError::InvalidData;
  const uint64_t lba = static_cast<uint64_t>(vol.dataStartSector) +
      static_cast<uint64_t>(cluster - 2) * vol.sectorsPerCluster;
  if (lba > UINT32_MAX || lba + vol.sectorsPerCluster > vol.totalSectors)
    return KernelError::OutOfRange;
  rel_lba_out = static_cast<uint32_t>(lba);
  return {};
}

kstd::error_code read_cluster(const Volume &vol, uint32_t cluster, kstd::span<uint8_t> buffer) {
  if (buffer.size() < vol.bytesPerCluster) {
    return KernelError::BufferTooSmall;
  }
  uint32_t rel_lba = 0;
  if (const auto error = cluster_to_lba(vol, cluster, rel_lba); error) {
    return error;
  }
  return read_part_sectors(vol, rel_lba, vol.sectorsPerCluster, buffer.first(vol.bytesPerCluster));
}

// Scans a contiguous directory image (`dir_bytes`) for an 8.3 name. On hit,
// writes the entry fields.
kstd::error_code find_in_dir_bytes(kstd::span<const uint8_t> dir_bytes,
                       const char want[11],
                       bool want_dir,
                       FatDirEntry &entry_out) {
  const size_t count = dir_bytes.size() / sizeof(FatDirEntry);
  for (size_t i = 0; i < count; ++i) {
    FatDirEntry e{};
    __builtin_memcpy(&e, dir_bytes.data() + i * sizeof(FatDirEntry), sizeof(e));

    if (static_cast<uint8_t>(e.name[0]) == kEntryEnd) {
      break;
    }
    if (static_cast<uint8_t>(e.name[0]) == kEntryDeleted) {
      continue;
    }
    if (e.attr == kAttrLongName) {
      continue;
    }
    if ((e.attr & kAttrVolumeId) != 0 && (e.attr & kAttrDirectory) == 0) {
      continue;
    }

    const bool is_dir = (e.attr & kAttrDirectory) != 0;
    if (is_dir != want_dir) {
      continue;
    }
    if (!names_equal(e.name, want)) {
      continue;
    }

    entry_out = e;
    return {};
  }
  return KernelError::NotFound;
}

kstd::error_code load_root_dir(const Volume &vol, kstd::vector<uint8_t> &out) {
  const uint32_t bytes = vol.rootDirSectors * vol.bytesPerSector;
  out.resize(bytes);
  if (out.size() != bytes) return KernelError::OutOfMemory;
  return read_part_sectors(vol, vol.rootDirSector, vol.rootDirSectors,
                           kstd::span<uint8_t>(out.data(), out.size()));
}

kstd::error_code load_cluster_chain_dir(const Volume &vol, uint32_t start_cluster, kstd::vector<uint8_t> &out) {
  out.clear();
  uint32_t cluster = start_cluster;
  // Hard cap to avoid infinite loops on a corrupt FAT.
  for (uint32_t guard = 0; guard < 4096; ++guard) {
    if (cluster < 2 || is_end_of_chain(vol, cluster)) return KernelError::InvalidData;
    const size_t old = out.size();
    if (old > static_cast<size_t>(-1) - vol.bytesPerCluster) return KernelError::OutOfRange;
    out.resize(old + vol.bytesPerCluster);
    if (out.size() != old + vol.bytesPerCluster) return KernelError::OutOfMemory;
    if (const auto error = read_cluster(vol, cluster, kstd::span<uint8_t>(out.data() + old, vol.bytesPerCluster));
        error) {
      return error;
    }
    uint32_t next = 0;
    if (const auto error = read_fat_entry(vol, cluster, next); error) {
      return error;
    }
    if (is_end_of_chain(vol, next)) {
      return {};
    }
    cluster = next;
  }
  return KernelError::InvalidData;
}

kstd::error_code read_file_clusters(const Volume &vol, uint32_t start_cluster, uint32_t file_size,
                        kstd::vector<uint8_t> &out) {
  out.clear();
  if (file_size == 0) return {};
  if (start_cluster == 0) return KernelError::InvalidData;

  out.reserve(file_size);
  if (out.capacity() < file_size) return KernelError::OutOfMemory;
  uint32_t cluster = start_cluster;
  uint32_t remaining = file_size;

  kstd::vector<uint8_t> cluster_buf;
  cluster_buf.resize(vol.bytesPerCluster);
  if (cluster_buf.size() != vol.bytesPerCluster) return KernelError::OutOfMemory;

  for (uint32_t guard = 0; guard < vol.totalClusters && remaining > 0; ++guard) {
    if (cluster < 2 || is_end_of_chain(vol, cluster)) {
      return KernelError::UnexpectedEndOfFile;
    }
    if (const auto error = read_cluster(vol, cluster, kstd::span<uint8_t>(cluster_buf.data(), cluster_buf.size()));
        error) {
      return error;
    }

    const uint32_t take = remaining < vol.bytesPerCluster ? remaining : vol.bytesPerCluster;
    const size_t old = out.size();
    out.resize(old + take);
    if (out.size() != old + take) return KernelError::OutOfMemory;
    __builtin_memcpy(out.data() + old, cluster_buf.data(), take);
    remaining -= take;

    if (remaining == 0) {
      break;
    }

    uint32_t next = 0;
    if (const auto error = read_fat_entry(vol, cluster, next); error) {
      return error;
    }
    if (is_end_of_chain(vol, next)) {
      return KernelError::UnexpectedEndOfFile;
    }
    cluster = next;
  }

  return remaining == 0 ? KernelError::Success : KernelError::InvalidData;
}

// Advances one path component. Leading/trailing slashes are ignored.
bool next_component(kstd::string_view &path, kstd::string_view &component) {
  while (!path.empty() && path[0] == '/') {
    path = path.substr(1);
  }
  if (path.empty()) {
    component = {};
    return false;
  }
  size_t slash = kstd::string_view::npos;
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i] == '/') {
      slash = i;
      break;
    }
  }
  if (slash == kstd::string_view::npos) {
    component = path;
    path = {};
  } else {
    component = path.substr(0, slash);
    path = path.substr(slash + 1);
  }
  return !component.empty();
}

}// namespace

kstd::error_code SelectVolume(uint32_t serial) {
  volumeSelected = false;
  uint16_t diskCount = 0;
  if (!HAL_BOOTDEV_GetHardDiskCount(diskCount) || diskCount == 0 || diskCount > 128)
    return KernelError::DeviceNotReady;

  Volume match{};
  uint32_t matches = 0;
  bool supportedMatch = false;
  for (uint16_t index = 0; index < diskCount; ++index) {
    const uint8_t drive = static_cast<uint8_t>(0x80u + index);
    uint8_t sector[kSectorSize];
    if (const auto error = read_abs_sectors(drive, 0, 1, {sector, kSectorSize}); error)
      return error;
    uint8_t header[kSectorSize];
    if (const auto error = read_abs_sectors(drive, 1, 1, {header, kSectorSize}); error)
      return error;
    const volmgr::ByteView view(sector, kSectorSize);
    const volmgr::ByteView headerView(header, kSectorSize);
    const auto scheme = volmgr::DetectScheme(view, headerView);
    volmgr::PartitionInfo parts[128]{};
    size_t count = 0;
    if (scheme == volmgr::PartitionScheme::SuperFloppy) {
      parts[0] = volmgr::SuperFloppyVolume(view, 0);
      count = parts[0].lengthBytes ? 1 : 0;
    } else if (scheme == volmgr::PartitionScheme::Mbr) {
      for (size_t i = 0; i < 4; ++i) {
        const uint8_t type = sector[446 + i * 16 + 4];
        if (type == 0x05 || type == 0x0f || type == 0x85)
          return KernelError::Unsupported;
      }
      const auto parsed = volmgr::ParseMbr(view, {parts, 128});
      if (!parsed) return parsed.error();
      count = *parsed;
    } else if (scheme == volmgr::PartitionScheme::Gpt) {
      if (!volmgr::HasGptSignature(headerView)) return KernelError::InvalidData;
      const uint64_t entriesLba = volmgr::ReadLe64(headerView.subspan(72));
      const uint32_t entryCount = volmgr::ReadLe32(headerView.subspan(80));
      const uint32_t entrySize = volmgr::ReadLe32(headerView.subspan(84));
      const uint64_t bytes = static_cast<uint64_t>(entryCount) * entrySize;
      if (entrySize < 128 || bytes == 0 || bytes > sizeof(gptEntries))
        return KernelError::Unsupported;
      const uint32_t sectors = static_cast<uint32_t>((bytes + kSectorSize - 1) / kSectorSize);
      if (entriesLba > UINT32_MAX || sectors - 1 > UINT32_MAX - entriesLba)
        return KernelError::OutOfRange;
      if (const auto error = read_abs_sectors(drive, static_cast<uint32_t>(entriesLba),
                                               sectors, {gptEntries, sectors * kSectorSize}); error)
        return error;
      for (uint32_t i = 0; i < entryCount; ++i) {
        const volmgr::ByteView entry(gptEntries + static_cast<size_t>(i) * entrySize, entrySize);
        bool used = false;
        for (size_t byte = 0; byte < 16; ++byte) used = used || entry[byte] != 0;
        if (used && (volmgr::ReadLe64(entry.subspan(32)) > UINT32_MAX ||
                     volmgr::ReadLe64(entry.subspan(40)) > UINT32_MAX))
          return KernelError::OutOfRange;
      }
      const auto parsed = volmgr::ParseGptEntries(
          headerView, {gptEntries, static_cast<size_t>(bytes)}, {parts, 128});
      if (!parsed) return parsed.error();
      count = *parsed;
    } else {
      continue;
    }

    for (size_t i = 0; i < count; ++i) {
      const uint64_t start = parts[i].baseOffsetBytes / kSectorSize;
      const uint64_t length = parts[i].lengthBytes / kSectorSize;
      if (start > UINT32_MAX || length == 0 || length - 1 > UINT32_MAX - start)
        return KernelError::OutOfRange;
      if (const auto error = read_abs_sectors(drive, static_cast<uint32_t>(start),
                                               1, {sector, kSectorSize}); error)
        return error;
      uint32_t candidate = 0;
      bool supported = false;
      Volume candidateVolume{};
      if (!fat_volume_id(sector, candidate, supported, candidateVolume) || candidate != serial)
        continue;
      ++matches;
      if (matches > 1) return KernelError::AlreadyExists;
      supportedMatch = supported;
      match.drive = drive;
      match.partitionLba = static_cast<uint32_t>(start);
      match.partitionSectors = length;
    }
  }
  if (matches == 0) return KernelError::NotFound;
  if (!supportedMatch) return KernelError::Unsupported;
  selectedVolume = match;
  volumeSelected = true;
  Volume checked{};
  if (const auto error = open_volume(checked); error) {
    volumeSelected = false;
    return error;
  }
  return {};
}

kstd::error_code ReadFile(kstd::string_view path, kstd::vector<uint8_t> &out) {
  out.clear();

  Volume vol{};
  if (const auto error = open_volume(vol); error) {
    return error;
  }

  kstd::vector<uint8_t> dir_bytes;
  const auto rootError = vol.type == FatType::Fat32
      ? load_cluster_chain_dir(vol, vol.rootCluster, dir_bytes)
      : load_root_dir(vol, dir_bytes);
  if (rootError) {
    return rootError;
  }

  kstd::string_view remaining = path;
  kstd::string_view component{};

  // Single-pass: look ahead one component so intermediate names are dirs
  // and the final name is the file.
  if (!next_component(remaining, component)) {
    return KernelError::InvalidArgument;
  }

  while (true) {
    kstd::string_view rest = remaining;
    kstd::string_view look{};
    const bool has_more = next_component(rest, look);

    char short_name[11];
    if (const auto error = to_short_name(component, short_name); error) {
      return error;
    }

    FatDirEntry entry{};
    if (has_more) {
      // Intermediate directory.
      if (const auto error = find_in_dir_bytes(kstd::span<const uint8_t>(dir_bytes.data(), dir_bytes.size()),
                                               short_name, true, entry);
          error) {
        return error;
      }
      if (const auto error = load_cluster_chain_dir(vol, entry_cluster(vol, entry), dir_bytes);
          error) {
        return error;
      }
      remaining = rest;
      component = look;
      continue;
    }

    // Final component: the file itself.
    if (const auto error = find_in_dir_bytes(kstd::span<const uint8_t>(dir_bytes.data(), dir_bytes.size()),
                                             short_name, false, entry);
        error) {
      return error;
    }
    const auto error = read_file_clusters(vol, entry_cluster(vol, entry), entry.fileSize, out);
    if (error) out.clear();
    return error;
  }
}

}// namespace kernel::initial::minifat
