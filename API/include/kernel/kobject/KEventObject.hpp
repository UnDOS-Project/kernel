#pragma once

#include <kernel/KDispatcherHeader.hpp>
#include <kernel/__core.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/ObjectType.hpp>

namespace kernel {

struct KEventObject : KObjectT<KEventObject, 1, TYPE_EVENT> {
  using KObjectT::KObjectT;

  KDispatcherHeader header;
};

DEFINE_KOBJECT_TRAITS(TYPE_EVENT, KEventObject);
}// namespace kernel
