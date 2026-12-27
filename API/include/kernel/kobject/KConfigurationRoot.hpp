
#pragma once

#include <kernel/__core.hpp>
#include <kernel/configuration_manager/configuration_value_type.hpp>
#include <kernel/fwd/KDeviceId.hpp>
#include <kernel/fwd/KDevicePtr.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/mutex.hpp>

#include <list.hpp>
#include <static_string.hpp>

namespace kernel {
struct KIOObject;

struct KConfigurationRoot : KObjectT<KConfigurationRoot, 1, TYPE_CONFIGROOT_SECTION> {
  using KObjectT::KObjectT;
  // A single INDEX TABLE entry, kept resident in memory while the hive is
  // open. `keyHash` uniquely identifies this entry (it is derived from both
  // the entry's own short `name` and its `parentHash`, so it doubles as a
  // path hash without needing to store the full path). `parentHash` is the
  // `keyHash` of the entry's immediate parent (0 for a top-level entry,
  // directly under the hive root) and is what lets EnumKey/EnumValue find
  // an entry's children.
  struct Root {
    uint64_t keyHash{0};
    uint64_t parentHash{0};
    ConfigurationValueType valueType{ConfigurationValueType::Invalid};
    uint32_t offset{0};
    uint32_t length{0};
    kstd::static_string<32> name;

    // Bookkeeping needed to navigate the chained INDEX BLOCK/NAME BLOCK
    // pairs on-disk layout: not part of the 24-byte on-disk index entry
    // itself.
    // `indexEntryOffset` is the absolute file offset of this entry's own
    // 24-byte slot (so it can be persisted back in place), and
    // `indexBlockOffset` is the absolute file offset of the start of the
    // INDEX BLOCK this entry belongs to (its paired NAME BLOCK and DATA
    // REGION - right after both fixed-size blocks - can be derived from it).
    uint32_t indexEntryOffset{0};
    uint32_t indexBlockOffset{0};
    // Slot index of this entry's `name` within its paired NAME BLOCK (so it
    // can be persisted back in place), or 0xFFFF if this entry has no
    // associated name entry on disk yet.
    uint16_t nameEntryIndex{0xFFFF};
  };

  // Runtime-only symlink kept in memory (never written to the hive file and
  // preserved across PromoteBootHive volume switches), e.g. CurrentControlSet.
  struct VolatileSymlink {
    uint64_t keyHash{0};
    uint64_t parentHash{0};
    kstd::static_string<32> name;
    kstd::static_string<256> target;
  };

  kstd::static_string<MAX_PATH + 1> filePath;//< The path to the configroot file
  KObjectPtr<KIOObject> file;
  uint32_t configptr_references = 0;
  KDeviceId loadedVolume{};
  bool indexLoaded{false};

  Mutex mtx;
  kstd::list<Root> roots;
  size_t numRoots{0};
  kstd::list<VolatileSymlink> volatileSymlinks;
};

DEFINE_KOBJECT_TRAITS(TYPE_CONFIGROOT_SECTION, KConfigurationRoot);

}// namespace kernel
