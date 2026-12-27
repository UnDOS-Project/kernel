#pragma once

#include <kernel/__core.hpp>
#include <kernel/fwd/KDeviceId.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/ObjectType.hpp>

namespace kernel {

/**
 * @brief Represents a device object (PDO, FDO, etc.)
 */
struct KDeviceObject : KObjectT<KDeviceObject, 1, TYPE_DEVICE> {
  using KObjectT::KObjectT;
  KDeviceId device{};// backing device (acquire before use)
};

DEFINE_KOBJECT_TRAITS(TYPE_DEVICE, KDeviceObject);
}// namespace kernel
