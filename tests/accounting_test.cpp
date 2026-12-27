#include <catch2/catch_test_macros.hpp>

#include "../../kernel-hal-x86-old/pmm_accounting.hpp"
#include "../Components/Executive/src/scheduler/ExecutionAccounting.hpp"

TEST_CASE("PMM owner ledger counts same-owner aliases once and rejects cross-owner aliases",
          "[task-manager][pmm]") {
  hal::x86::FrameOwnerLedger<8, 3> ledger;
  ledger.reset();
  REQUIRE(ledger.register_owner(7));
  REQUIRE(ledger.register_owner(8));
  REQUIRE_FALSE(ledger.register_owner(7));
  REQUIRE_FALSE(ledger.register_owner(9));

  REQUIRE(ledger.assign(7, 3, true, true) ==
          hal::x86::FrameOwnerAssignment::Assigned);
  REQUIRE(ledger.assign(7, 3, true, true) ==
          hal::x86::FrameOwnerAssignment::AlreadyOwned);
  REQUIRE(ledger.assign(8, 3, true, true) ==
          hal::x86::FrameOwnerAssignment::Shared);
  uint64_t frames = 0;
  REQUIRE(ledger.query(7, frames));
  REQUIRE(frames == 1);
  REQUIRE(ledger.query(8, frames));
  REQUIRE(frames == 0);

  REQUIRE(ledger.assign(7, 1, false, true) ==
          hal::x86::FrameOwnerAssignment::Invalid);
  REQUIRE(ledger.assign(7, 1, true, false) ==
          hal::x86::FrameOwnerAssignment::Invalid);
  REQUIRE_FALSE(ledger.unregister_owner(7));
  REQUIRE(ledger.release(3));
  REQUIRE(ledger.query(7, frames));
  REQUIRE(frames == 0);
  REQUIRE(ledger.unregister_owner(7));
  REQUIRE_FALSE(ledger.query(7, frames));
}

TEST_CASE("PMM allocation eligibility and owned multi-frame free are atomic",
          "[task-manager][pmm]") {
  uint32_t eligible[1]{};
  uint32_t allocated[1]{};
  uint32_t permanent[1]{};
  const auto mark = [](uint32_t *bitmap, size_t frame) {
    bitmap[0] |= 1u << frame;
  };
  mark(eligible, 1);
  mark(eligible, 2);
  mark(eligible, 3);
  mark(allocated, 1);
  mark(allocated, 2);
  mark(allocated, 3);
  mark(permanent, 3);
  REQUIRE(hal::x86::frame_available(0, eligible, allocated, permanent) == false);
  REQUIRE(hal::x86::frame_available(1, eligible, allocated, permanent) == false);

  hal::x86::FrameOwnerLedger<8, 3> ledger;
  ledger.reset();
  REQUIRE(ledger.register_owner(11));
  REQUIRE(ledger.assign(11, 1, true, true) ==
          hal::x86::FrameOwnerAssignment::Assigned);
  REQUIRE(ledger.assign(11, 2, true, true) ==
          hal::x86::FrameOwnerAssignment::Assigned);
  REQUIRE(ledger.assign(11, 3, true, true) ==
          hal::x86::FrameOwnerAssignment::Assigned);

  size_t freed = 0;
  const auto release = [&](size_t frame) {
    REQUIRE(ledger.release(frame));
    allocated[0] &= ~(1u << frame);
    ++freed;
  };
  REQUIRE_FALSE(ledger.release_region(
      11, 4096, 3, 4096, 8, eligible, allocated, permanent, release));
  REQUIRE(freed == 0);
  REQUIRE(ledger.owner(1) == 11);
  REQUIRE(ledger.owner(2) == 11);
  REQUIRE(ledger.owner(3) == 11);

  mark(permanent, 3);
  permanent[0] &= ~(1u << 3);
  REQUIRE_FALSE(ledger.release_region(
      11, 4097, 1, 4096, 8, eligible, allocated, permanent, release));
  REQUIRE_FALSE(ledger.release_region(
      12, 4096, 2, 4096, 8, eligible, allocated, permanent, release));
  REQUIRE_FALSE(ledger.release_region(
      11, 7 * 4096, 2, 4096, 8, eligible, allocated, permanent, release));
  REQUIRE_FALSE(ledger.release_region(
      11, 4096, 2, 4096, 8, eligible, allocated, nullptr, release));
  REQUIRE(ledger.release_region(
      11, 4096, 2, 4096, 8, eligible, allocated, permanent, release));
  REQUIRE(freed == 2);
  uint64_t frames = 0;
  REQUIRE(ledger.query(11, frames));
  REQUIRE(frames == 1);
}

TEST_CASE("Address-space teardown releases only owned user mappings",
          "[task-manager][pmm][vmm]") {
  uint32_t releasedOwner = 0;
  uintptr_t releasedFrame = 0;
  const auto releaser = [&](uint32_t owner, uintptr_t frame) {
    releasedOwner = owner;
    releasedFrame = frame;
    return true;
  };

  REQUIRE(hal::x86::reclaim_owned_mapping(9, true, true, 0x12345000,
                                          releaser));
  REQUIRE(releasedOwner == 9);
  REQUIRE(releasedFrame == 0x12345000);
  releasedOwner = 0;
  REQUIRE(hal::x86::reclaim_owned_mapping(9, true, false, 0x2000,
                                          releaser));
  REQUIRE(hal::x86::reclaim_owned_mapping(9, false, true, 0x3000,
                                          releaser));
  REQUIRE(hal::x86::reclaim_owned_mapping(0, true, true, 0x4000,
                                          releaser));
  REQUIRE(releasedOwner == 0);
}

TEST_CASE("Timer ticks partition interrupted process, system and exact idle",
          "[task-manager][scheduler]") {
  kernel::sched::ExecutionAccounting state{};
  state.clock_available = true;
  uint64_t process = 0, user = 0, kernel = 0;
  for (auto mode : {kernel::InterruptedMode::User, kernel::InterruptedMode::Kernel}) {
    const auto classification = kernel::sched::classify_execution(true, true, false);
    kernel::sched::account_timer_tick(state, classification, mode, &process, &user, &kernel);
  }
  REQUIRE(process == 2);
  REQUIRE(user == 1);
  REQUIRE(kernel == 1);
  for (bool hasThread : {false, true}) {
    const auto classification = kernel::sched::classify_execution(hasThread, false, false);
    kernel::sched::account_timer_tick(state, classification, kernel::InterruptedMode::Kernel, nullptr, nullptr, nullptr);
  }
  kernel::sched::account_timer_tick(
      state, kernel::sched::classify_execution(true, true, true),
      kernel::InterruptedMode::Kernel,
      &process, &user, &kernel);
  REQUIRE(process == 2);
  REQUIRE(state.system_ticks == 2);
  REQUIRE(state.idle_ticks == 1);
  REQUIRE(state.total_ticks == state.system_ticks + state.idle_ticks + process);
  REQUIRE(state.counter_epoch == 1);
}

TEST_CASE("Tick counter overflow resets its baseline once and never wraps the epoch",
          "[task-manager][scheduler]") {
  kernel::sched::ExecutionAccounting state{};
  state.clock_available = true;
  uint64_t process = UINT64_MAX, user = UINT64_MAX, kernel = 0;
  kernel::sched::account_timer_tick(state, kernel::sched::ExecutionClass::Process,
                                    kernel::InterruptedMode::User, &process, &user, &kernel);
  REQUIRE(state.counter_epoch == 2);
  REQUIRE(process == 1);
  REQUIRE(user == 1);
  REQUIRE(kernel == 0);
  REQUIRE(state.total_ticks == 1);
  state.total_ticks = UINT64_MAX;
  state.idle_ticks = 5;
  kernel::sched::account_timer_tick(state, kernel::sched::ExecutionClass::Idle,
                                    kernel::InterruptedMode::Kernel, nullptr, nullptr, nullptr);
  REQUIRE(state.counter_epoch == 3);
  REQUIRE(state.idle_ticks == 1);
  REQUIRE(state.total_ticks == 1);
  state.counter_epoch = UINT64_MAX;
  state.total_ticks = UINT64_MAX;
  kernel::sched::account_timer_tick(state, kernel::sched::ExecutionClass::System,
                                    kernel::InterruptedMode::Kernel, nullptr, nullptr, nullptr);
  REQUIRE_FALSE(state.clock_available);
  REQUIRE(state.counter_epoch == UINT64_MAX);
  REQUIRE(state.total_ticks == UINT64_MAX);
}

