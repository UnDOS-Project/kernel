
#pragma once

#include <kernel/static_identifier.hpp>

namespace kernel {
struct AsyncRequestKindTag {
  // Unique seed for ObjectType to minimize collisions with other potential StaticIdentifiers
  static constexpr uint64_t seed = 0x93124325abf9342bull;
};

using AsyncRequestKind = StaticIdentifier<AsyncRequestKindTag>;

consteval AsyncRequestKind operator""_request_type(const char* s, size_t n) {
  return AsyncRequestKind::from_string(kstd::string_view{s, n});
}
}
