#pragma once

#include "CpuContext.hpp"

namespace kernel::sched::detail {

inline constexpr uint32_t DefaultQuantum = 5;

template <typename GetTranslationRoot, typename GetKernelRoot,
          typename SwitchAddressSpace, typename GetKernelStack,
          typename SetKernelStack, typename SwitchContext>
void schedule_next(cpu::CpuContext &context,
                   GetTranslationRoot &&get_translation_root,
                   GetKernelRoot &&get_kernel_root,
                   SwitchAddressSpace &&switch_address_space,
                   GetKernelStack &&get_kernel_stack,
                   SetKernelStack &&set_kernel_stack,
                   SwitchContext &&switch_context) noexcept {
  KThreadObject *previous = context.current.get();

  const uintptr_t state = context.ready_lock.lock_irqsave();
  KThreadObject *next = context.ready.pop_next();
  if (next && previous &&
      previous->state == KThreadObject::State::Running) {
    previous->state = KThreadObject::State::Ready;
    context.ready.enqueue(previous);
  }
  context.ready_lock.unlock_irqrestore(state);

  if (!next) {
    if (previous) previous->quantum_ticks = DefaultQuantum;
    return;
  }

  next->state = KThreadObject::State::Running;
  next->quantum_ticks = DefaultQuantum;
  if (previous != next) context.switch_outgoing = context.current;
  context.current = KObjectPtr(next);

  // Root 0 means the kernel address space; load it so kernel threads never
  // run under the previous thread's root.
  const PhysicalAddress root = next->translation_root != PhysicalAddress(0)
                                   ? next->translation_root
                                   : get_kernel_root();
  if (get_translation_root() != root) switch_address_space(root);

  if (previous && previous != next)
    previous->kernel_stack_esp0 = get_kernel_stack();
  set_kernel_stack(next->kernel_stack_esp0);

  if (previous != next) {
    VirtualAddress empty_save_sp{};
    VirtualAddress &save_sp =
        previous ? previous->kernel_stack_top : empty_save_sp;
    switch_context(save_sp, next->kernel_stack_top);
  }
}

}  // namespace kernel::sched::detail
