#pragma once

#include <kernel/mutex.hpp>
#include <kernel/vfs.hpp>

namespace kernel::vfs::detail {
kstd::error_code verifyMountMediaLocked(const KObjectPtr<KVolumeMountObject>& mount);
extern Mutex s_vfsDirLock;
KObjectPtr<KVolumeMountObject> findMountPoint(const kstd::string_view& path);

// Each component is borrowed from path and is valid only while its backing
// storage remains alive and unchanged. Offsets are relative to path and end is
// exclusive. Empty components, including leading and trailing ones, are kept.
template<typename Visitor>
bool visitPathComponents(kstd::string_view path, Visitor visitor) {
  size_t start = 0;
  while (true) {
    const auto separator = path.find('/', start);
    const auto end       = separator == kstd::string_view::npos ? path.size() : separator;

    if (!visitor(path.substr(start, end - start), start, end)) return false;
    if (separator == kstd::string_view::npos) return true;
    start = separator + 1;
  }
}
}// namespace kernel::vfs::detail
