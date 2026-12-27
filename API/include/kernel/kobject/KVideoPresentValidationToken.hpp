#pragma once

#include <kernel/gfx/video_present.hpp>
#include <kernel/kobject/KDisplay.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/kobject/ObjectType.hpp>

namespace kernel {

// TODO: Check these, I don't like a destructor
struct KVideoPresentValidationToken final : KObjectT<KVideoPresentValidationToken, 1, TYPE_VIDEO_PRESENT_TOKEN> {
  using KObjectT::KObjectT;
  uint32_t generation{};
  gfx::VideoPresentPathInfo path{};
  gfx::VideoPresentSnapshotLease snapshot{};
  KObjectPtr<KDisplay> target{nullptr};
  KDisplayModeReservation reservation{};

  ~KVideoPresentValidationToken() override {
    if (reservation.driverData || reservation.binding.backing)
      gfx::video_present_release_reservation(target, reservation);
  }
};

DEFINE_KOBJECT_TRAITS(TYPE_VIDEO_PRESENT_TOKEN, KVideoPresentValidationToken);
}// namespace kernel
