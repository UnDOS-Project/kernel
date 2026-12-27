#include "stdkrn.hpp"
#include <kernel/io/flights.hpp>
#include <kernel/mutex.hpp>
#include <mutex.hpp>

// Producer rundown: work sources that run outside device I/O admission
// (interrupts, worker threads, timers) are recorded against their device so
// that removal can stop the ones a driver forgot. Both lists are intrusive:
// recording never allocates and so cannot fail.

namespace kernel::io {
bool IsDeviceRundownStarted(const KDevice& device) noexcept;
}// namespace kernel::io

namespace {
constinit kernel::Mutex s_producerLock;
kernel::KDeviceProducer* s_producers{nullptr};
// Each tracked ISR holds one reference, dropped when it is untracked.
kernel::KInterruptServiceRoutineObject* s_interrupts{nullptr};

void UnlinkInterruptLocked(kernel::KInterruptServiceRoutineObject& isr) noexcept {
  for (auto** link = &s_interrupts; *link; link = &(*link)->nextOfDevice) {
    if (*link != &isr) continue;
    *link               = isr.nextOfDevice;
    isr.nextOfDevice    = nullptr;
    isr.trackedByDevice = false;
    return;
  }
}
}// namespace

namespace kernel::io {

void TrackInterrupt(const KDeviceId device, const uint32_t irq, const KObjectPtr<KInterruptServiceRoutineObject>& isr) noexcept {
  if (!device || !isr) return;
  kstd::unique_lock guard(s_producerLock);
  if (isr->trackedByDevice) return;
  KE_OB_Retain(isr.get());
  isr->ownerDevice     = device;
  isr->ownerLine       = irq;
  isr->trackedByDevice = true;
  isr->nextOfDevice    = s_interrupts;
  s_interrupts         = isr.get();
}

void UntrackInterrupt(KInterruptServiceRoutineObject& isr) noexcept {
  {
    kstd::unique_lock guard(s_producerLock);
    if (!isr.trackedByDevice) return;
    UnlinkInterruptLocked(isr);
  }
  // The caller still holds its own reference, so this never frees `isr`.
  KE_OB_Release(&isr);
}

size_t RundownProducers(const KDevicePtr<KDevice>& device) noexcept {
  if (!device) return 0;
  const KDeviceId id = device->id;

  KDeviceProducer* producers                 = nullptr;
  KInterruptServiceRoutineObject* interrupts = nullptr;
  {
    kstd::unique_lock guard(s_producerLock);

    for (auto** link = &s_producers; *link;) {
      auto* producer = *link;
      if (producer->device != id) {
        link = &producer->next;
        continue;
      }
      
      *link                = producer->next;
      producer->registered = false;
      producer->next       = producers;
      producers            = producer;
    }

    for (auto** link = &s_interrupts; *link;) {
      auto* isr = *link;
      
      if (isr->ownerDevice != id) {
        link = &isr->nextOfDevice;
        continue;
      }
      
      // The tracking reference moves to the local chain.
      *link                = isr->nextOfDevice;
      isr->trackedByDevice = false;
      isr->nextOfDevice    = interrupts;
      interrupts           = isr;
    }
  }

  size_t count = 0;

  // Stop routines and disconnects wait, so they run without the lock.
  while (producers) {
    auto* producer = producers;
    producers      = producer->next;
    producer->next = nullptr;
    KE_Print("IO: device {}: producer '{}' still registered after RemoveDevice; stopping it",
             device->Name(), producer->name ? producer->name : "?");
    producer->stop(producer->context);
    ++count;
  }

  while (interrupts) {
    auto* isr         = interrupts;
    interrupts        = isr->nextOfDevice;
    isr->nextOfDevice = nullptr;
    KE_Print("IO: device {}: IRQ {} still connected after RemoveDevice; disconnecting it", device->Name(), isr->ownerLine);
    const KObjectPtr held{isr};
    KE_OB_Release(isr);
    KE_IO_DisconnectInterrupt(isr->ownerLine, held);
    ++count;
  }

  return count;
}

}// namespace kernel::io

UNDOS_KERNEL_API_DEF kstd::error_code KE_IO_RegisterProducer(const kernel::KDevicePtr<kernel::KDevice>& device,
                                                             kernel::KDeviceProducer& producer) noexcept {
  if (!device) return kernel::KernelError::InvalidArgument;
  if (!producer.stop) return kernel::KernelError::InvalidState;

  kstd::unique_lock guard(s_producerLock);

  if (producer.registered) {
    return kernel::KernelError::InvalidState;
  }

  // Removal closes admission before it runs producers down, so a producer
  // admitted here is always seen by that rundown.
  if (kernel::io::IsDeviceRundownStarted(*device)) {
    return kernel::KernelError::DeviceNotReady;
  }

  producer.device     = device->id;
  producer.registered = true;
  producer.next       = s_producers;
  s_producers         = &producer;

  return {};
}

UNDOS_KERNEL_API_DEF void KE_IO_UnregisterProducer(kernel::KDeviceProducer& producer) noexcept {
  kstd::unique_lock guard(s_producerLock);
  if (!producer.registered) return;

  for (auto** link = &s_producers; *link; link = &(*link)->next) {
    if (*link != &producer) continue;
    *link = producer.next;
    break;
  }

  producer.next       = nullptr;
  producer.registered = false;
}
