#pragma once

#include <kernel/__core.hpp>
#include <kernel/kobject/KObject.hpp>
#include <kernel/kobject/ObjectType.hpp>

namespace kernel {

template<typename T, size_t Version, ObjectType ObjectTypeId>
struct KObjectT : KObject {
  static constexpr ObjectType Type = ObjectTypeId;
  static constexpr size_t version  = Version;

  constexpr KObjectT() noexcept : KObject(Type) {}
  constexpr KObjectT(const kstd::static_string<64>& name_) noexcept : KObject(Type, name_) {}

  static constexpr size_t Size() noexcept { return sizeof(T); }
};

}// namespace kernel
