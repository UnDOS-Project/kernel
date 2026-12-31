#include "stdkrn.hpp"
#include <kernel/KDispatcherHeader.hpp>
#include <kernel/device.hpp>
#include <kernel/io.hpp>
#include <kernel/konsole.hpp>
#include <kernel/mutex.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/scheduler.hpp>
#include <kernel/tty/tty_device.hpp>
#include <mutex.hpp>

namespace {
constexpr size_t MAX_ATTACHED_DEVICES = 16;

struct AttachedPair {
  kernel::tty::VttyPtr vtty{nullptr};
  kernel::KDeviceId device{};// bound device (acquired per read/write)
  uint8_t pending[128]{};
  size_t pendingOffset{0};
  size_t pendingLength{0};
  kstd::error_code pendingError{};
  bool rundown{false};
};

AttachedPair s_attachedPairs[MAX_ATTACHED_DEVICES];
kernel::Mutex s_attachLock;
kernel::Mutex s_pumpLock;
kernel::KDispatcherHeader s_pumpWake{.manualReset = false};

struct DrainResult {
  size_t transferred{0};
  kstd::error_code status{};
};

DrainResult DrainSourceToDevice(const kernel::tty::VttyPtr& vtty,
                                kernel::KDeviceId device,
                                AttachedPair& pair);

void tty_pump_thread(void*) {
  for (;;) {
    KE_TTY_PumpAllAttachedDevices();
    const auto status = KE_SCHED_WaitForHeader(s_pumpWake, kstd::chrono::milliseconds(10));
    if (status && status != kernel::KernelError::Timeout) {
      KE_Print("TTY pump wait failed: {}", status.message());
      HAL_PLATFORM_Panic("TTY pump wait failed", __FILE__, __LINE__);
    }
  }
}
}// namespace

namespace kernel::tty::detail {
void StartPumpThread() noexcept {
  const auto worker = KE_SCHED_CreateThread(
      kernel::cfunc<void(void*)>(&tty_pump_thread), nullptr, ThreadPriority::Normal);

  if (!worker) {
    KE_Print("Failed to create TTY pump thread: {}", worker.error().message());
    HAL_PLATFORM_Panic("Failed to create TTY pump thread", __FILE__, __LINE__);
  }
}
}// namespace kernel::tty::detail

UNDOS_KERNEL_API_DEF kstd::expected<kernel::tty::TtyPair, kstd::error_code> KE_TTY_CreatePair(
    const kstd::string_view& namePrefix) noexcept {

  kernel::tty::TtyPair pair;
  pair.vtty = kernel::tty::VttyPtr(new kernel::tty::KVtty());
  if (!pair.vtty)
    return kstd::unexpected(kernel::KernelError::OutOfMemory);

  kstd::static_string<64> sourceName;
  kstd::static_string<64> sinkName;
  kstd::format(sourceName, "{}Source", namePrefix);
  kstd::format(sinkName, "{}Sink", namePrefix);

  auto source = kernel::CreateKObject<kernel::KVttySourceObject>(sourceName);
  if (!source)
    return kstd::unexpected(source.error());
  auto sink = kernel::CreateKObject<kernel::KVttySinkObject>(sinkName);
  if (!sink)
    return kstd::unexpected(sink.error());

  pair.source       = kstd::move(*source);
  pair.sink         = kstd::move(*sink);
  pair.source->vtty = pair.vtty;
  pair.sink->vtty   = pair.vtty;
  return pair;
}

namespace {
kstd::error_code BeginAttachmentRundown(AttachedPair& pair) {
  pair.rundown = true;
  pair.vtty->mark_device_rundown();
  return {};
}

void ForgetAttachment(AttachedPair& pair) {
  pair.pendingOffset = 0;
  pair.pendingLength = 0;
  pair.pendingError  = {};
  pair.vtty->mark_device_detached();
  pair.vtty    = nullptr;
  pair.device  = kernel::InvalidDeviceId;
  pair.rundown = false;
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::error_code KE_TTY_AttachDevice(
    const kernel::tty::VttyPtr& vtty,
    const kernel::KDevicePtr<kernel::KDevice>& device) noexcept {
  if (!vtty || !device)
    return kernel::KernelError::InvalidArgument;
  size_t discarded = 0;
  {
    kstd::unique_lock pumpLock(s_pumpLock);
    AttachedPair* pair      = nullptr;
    AttachedPair* available = nullptr;
    bool alreadyAttached;
    {
      kstd::unique_lock lock(s_attachLock);
      for (auto& candidate: s_attachedPairs) {
        if (candidate.vtty.get() == vtty.get())
          pair = &candidate;
        if (candidate.vtty && candidate.vtty.get() != vtty.get() && candidate.device == device->id) {
          return kernel::KernelError::ResourceConflict;
        }
        if (!candidate.vtty && !available)
          available = &candidate;
      }
      alreadyAttached = pair && pair->device == device->id;
      if (pair && !alreadyAttached) {
        if (const auto status = BeginAttachmentRundown(*pair); status)
          return status;
        if (pair->pendingError) {
          const auto status  = pair->pendingError;
          pair->pendingError = {};
          return status;
        }
      } else if (!pair && !available) {
        return kernel::KernelError::ResourceLimitExceeded;
      }
    }
    if (pair && !alreadyAttached) {
      if (const auto status = DrainSourceToDevice(vtty, pair->device, *pair).status)
        return status;
      if (pair->pendingOffset != pair->pendingLength || vtty->source_has_data())
        return kernel::KernelError::WouldBlock;
    }
    if (!alreadyAttached) {
      kstd::unique_lock lock(s_attachLock);
      if (pair) {
        discarded = pair->pendingLength - pair->pendingOffset;
        ForgetAttachment(*pair);
      } else {
        pair = available;
      }
      pair->vtty         = vtty;
      pair->device       = device->id;
      pair->rundown      = false;
      pair->pendingError = {};
      vtty->mark_device_attached();
    }
  }
  if (discarded)
    KE_Print("TTY attach discarded {} pending output bytes", discarded);
  KE_EVENT_Signal(s_pumpWake, false);
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_TTY_TryDetachDevice(
    const kernel::tty::VttyPtr& vtty) noexcept {
  if (!vtty)
    return kernel::KernelError::InvalidArgument;
  {
    kstd::unique_lock pumpLock(s_pumpLock);
    AttachedPair* pair = nullptr;
    {
      kstd::unique_lock lock(s_attachLock);
      for (auto& candidate: s_attachedPairs)
        if (candidate.vtty.get() == vtty.get()) {
          pair = &candidate;
          break;
        }
      if (!pair)
        return {};
      if (const auto status = BeginAttachmentRundown(*pair); status)
        return status;
      if (pair->pendingError) {
        const auto status  = pair->pendingError;
        pair->pendingError = {};
        return status;
      }
    }
    if (const auto status = DrainSourceToDevice(vtty, pair->device, *pair).status)
      return status;
    if (pair->pendingOffset != pair->pendingLength || vtty->source_has_data())
      return kernel::KernelError::WouldBlock;
    {
      kstd::unique_lock lock(s_attachLock);
      ForgetAttachment(*pair);
    }
  }
  return {};
}

UNDOS_KERNEL_API_DEF void KE_TTY_DetachDevice(
    const kernel::tty::VttyPtr& vtty) noexcept {
  if (const auto status = KE_TTY_TryDetachDevice(vtty); status) {
    KE_Print("TTY detach retained the attachment after rundown failed: {}",
             status.message());
  }
}

UNDOS_KERNEL_API_DEF kernel::KDeviceId KE_TTY_GetAttachedDevice(const kernel::tty::VttyPtr& vtty) noexcept {
  if (!vtty)
    return kernel::InvalidDeviceId;
  kstd::unique_lock lock(s_attachLock);

  for (auto& s_attachedPair: s_attachedPairs) {
    if (s_attachedPair.vtty.get() == vtty.get()) {
      return s_attachedPair.device;
    }
  }
  return kernel::InvalidDeviceId;
}

UNDOS_KERNEL_API_DEF kernel::tty::VttyPtr KE_TTY_GetDeviceVtty(const kernel::KDevicePtr<kernel::KDevice>& device) noexcept {
  if (!device)
    return nullptr;
  kstd::unique_lock lock(s_attachLock);

  for (auto& s_attachedPair: s_attachedPairs) {
    if (s_attachedPair.device && s_attachedPair.device == device->id) {
      return s_attachedPair.vtty;
    }
  }
  return nullptr;
}

namespace {
DrainResult DrainSourceToDevice(const kernel::tty::VttyPtr& vtty,
                                kernel::KDeviceId device,
                                AttachedPair& pair) {
  DrainResult result;
  for (;;) {
    if (pair.pendingOffset == pair.pendingLength) {
      pair.pendingOffset = 0;
      pair.pendingLength = vtty->source_read(pair.pending, sizeof(pair.pending));
      if (pair.pendingLength == 0)
        break;
    }
    const size_t remaining = pair.pendingLength - pair.pendingOffset;
    size_t written         = 0;
    const auto status      = KE_IO_WriteDevice(
        device, 0,
        kstd::span<const uint8_t>(pair.pending + pair.pendingOffset,
                                  remaining),
        written);
    if (written > remaining) {
      result.status = kernel::KernelError::IoError;
      break;
    }
    result.transferred += written;
    pair.pendingOffset += written;
    if (status) {
      result.status = status;
      break;
    }
    if (written == 0) {
      result.status = kernel::KernelError::WouldBlock;
      break;
    }
  }
  return result;
}
}// namespace

namespace kernel::tty::detail {
kstd::error_code CheckDeviceAdmission(const VttyPtr& vtty) noexcept {
  if (!vtty)
    return KernelError::InvalidArgument;
  kstd::unique_lock pumpLock(s_pumpLock);
  kstd::unique_lock lock(s_attachLock);
  for (const auto& pair: s_attachedPairs) {
    if (pair.vtty.get() == vtty.get()) {
      if (pair.rundown)
        return KernelError::WouldBlock;
      if (pair.device)
        return {};
    }
  }
  return vtty->is_device_detached() ? KernelError::InvalidState
                                    : KernelError::Success;
}

}// namespace kernel::tty::detail

UNDOS_KERNEL_API_DEF size_t KE_TTY_PumpDevice(const kernel::tty::VttyPtr& vtty) noexcept {
  if (!vtty)
    return 0;
  kstd::unique_lock pumpLock(s_pumpLock);
  AttachedPair* pair = nullptr;
  {
    kstd::unique_lock lock(s_attachLock);
    for (auto& candidate: s_attachedPairs) {
      if (candidate.vtty.get() == vtty.get()) {
        pair = &candidate;
        break;
      }
    }
  }
  if (!pair || !pair->device)
    return 0;
  const auto device = pair->device;

  size_t totalActivity = 0;

  const auto drain = DrainSourceToDevice(vtty, device, *pair);
  totalActivity += drain.transferred;
  if (drain.status && drain.status != kernel::KernelError::WouldBlock && !pair->pendingError)
    pair->pendingError = drain.status;
  if (pair->rundown)
    return totalActivity;

  // 2. Poll device input into source
  uint8_t rxBuf[128];
  size_t readBytes = 0;
  if (const auto status = KE_IO_ReadDevice(device, 0, kstd::span(rxBuf, sizeof(rxBuf)), readBytes);
      !status && readBytes > 0) {
    // A closed endpoint just drops the input.
    (void) vtty->source_write(rxBuf, readBytes);
    totalActivity += readBytes;

    const auto echo = DrainSourceToDevice(vtty, device, *pair);
    totalActivity += echo.transferred;
    if (echo.status && echo.status != kernel::KernelError::WouldBlock && !pair->pendingError)
      pair->pendingError = echo.status;
  }

  return totalActivity;
}

UNDOS_KERNEL_API_DEF void KE_TTY_PumpAllAttachedDevices() noexcept {
  kernel::tty::VttyPtr activeVttys[MAX_ATTACHED_DEVICES];
  size_t count = 0;

  {
    kstd::unique_lock pumpLock(s_pumpLock);
    kstd::unique_lock lock(s_attachLock);
    for (auto& s_attachedPair: s_attachedPairs) {
      if (s_attachedPair.vtty && s_attachedPair.device) {
        activeVttys[count] = s_attachedPair.vtty;
        ++count;
      }
    }
  }

  for (size_t i = 0; i < count; ++i) {
    KE_TTY_PumpDevice(activeVttys[i]);
  }
}
