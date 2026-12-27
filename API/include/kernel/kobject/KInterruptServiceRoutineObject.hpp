#pragma once

#include <kernel/__core.hpp>
#include <kernel/cfunc.hpp>
#include <kernel/fwd/KDeviceId.hpp>
#include <kernel/fwd/KObjectPtr.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/ObjectType.hpp>

namespace kernel {

// Our KINTERRUPT equivalent, extending the root kobject_t
struct KInterruptServiceRoutineObject : KObjectT<KInterruptServiceRoutineObject, 1, TYPE_INTERRUPT> {
  using KObjectT::KObjectT;
  cfunc<void(const KObjectPtr<KInterruptServiceRoutineObject>& interrupt_object, void* context)> service_routine;
  void* service_context;
  uint32_t vector;
  uint32_t irql;// Interrupt Request Level for priority management

  // IO manager-owned: the device registration of KE_IO_ConnectInterrupt.
  KDeviceId ownerDevice{};
  uint32_t ownerLine{0};
  KInterruptServiceRoutineObject* nextOfDevice{nullptr};
  bool trackedByDevice{false};
};

DEFINE_KOBJECT_TRAITS(TYPE_INTERRUPT, KInterruptServiceRoutineObject);
}// namespace kernel
