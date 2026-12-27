#include "stdkrn.hpp"
#include "syscalls.hpp"
#include <kernel/device.hpp>
#include <kernel/io.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/kobject/KVttyObject.hpp>
#include <kernel/object_manager.hpp>
#include <undos/syscalls/__enum_IoControlCode.h>
#include <undos/syscalls/__enum_TtySetAction.h>
#include <undos/syscalls/__struct_IoctlSerialConfig.h>

kstd::error_code handle_Create_V1(__KRN_TTY_CREATE_V1 &&args) {
  args.sourceHandle = args.sinkHandle = UINT32_MAX;
  const auto currentThread = KE_SCHED_GetCurrentThread();
  if (currentThread == nullptr) return kernel::KernelError::NoCurrentThread;
  const auto proc = currentThread->owner_process;
  if (!proc) return kernel::KernelError::NoCurrentProcess;

  const kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  if (!vtty) return kernel::KernelError::OutOfMemory;

  const auto ioSource = KE_IO_CreateTtySourceStream(vtty, "TtySource");
  if (!ioSource) return ioSource.error();
  const auto ioSink = KE_IO_CreateTtySinkStream(vtty, "TtySink");
  if (!ioSink) return ioSink.error();

  const auto sourceHandle = proc->handles.Allocate(
      *ioSource,
      kernel::ProcessHandleTable::HandleAccess::Read | kernel::ProcessHandleTable::HandleAccess::Write,
      kernel::ProcessHandleTable::HandleFlags::Inheritable);
  if (!sourceHandle) return sourceHandle.error();
  const auto sinkHandle = proc->handles.Allocate(
      *ioSink,
      kernel::ProcessHandleTable::HandleAccess::Read | kernel::ProcessHandleTable::HandleAccess::Write,
      kernel::ProcessHandleTable::HandleFlags::Inheritable);

  if (!sinkHandle) {
    proc->handles.Close(*sourceHandle);
    return sinkHandle.error();
  }
  args.sourceHandle = static_cast<uint32_t>(*sourceHandle);
  args.sinkHandle = static_cast<uint32_t>(*sinkHandle);
  return {};
}

kstd::error_code handle_CreateReader_V1(__KRN_TTY_CREATEREADER_V1 &&args) {
  args.readerHandle = UINT32_MAX;
  const auto currentThread = KE_SCHED_GetCurrentThread();
  if (!currentThread) return kernel::KernelError::NoCurrentThread;
  const auto proc = currentThread->owner_process;
  if (!proc) return kernel::KernelError::NoCurrentProcess;
  const auto entry = proc->handles.Lookup(static_cast<kernel::KHandle>(args.sinkHandle));
  if (!entry) return kernel::KernelError::InvalidHandle;
  if (!(static_cast<uint32_t>(entry->access) &
        static_cast<uint32_t>(kernel::ProcessHandleTable::HandleAccess::Read)))
    return kernel::KernelError::AccessDenied;
  const auto sink = entry->object.As<kernel::KIOObject>();
  if (!sink || sink->ops != &kernel::io::TtySinkOps || !sink->vtty)
    return kernel::KernelError::WrongObjectType;
  const auto reader = KE_IO_CreateTtySinkStream(sink->vtty);
  if (!reader) return reader.error();
  (*reader)->blockingRead = true;
  (*reader)->ownsTtyEndpoint = false;
  const auto handle = proc->handles.Allocate(*reader,
      kernel::ProcessHandleTable::HandleAccess::Read,
      kernel::ProcessHandleTable::HandleFlags::Inheritable);
  if (!handle) return handle.error();
  args.readerHandle = static_cast<uint32_t>(*handle);
  return {};
}

kstd::error_code handle_AttachDevice_V1(__KRN_TTY_ATTACHDEVICE_V1 &&args) {
  args.sourceHandle = args.sinkHandle = UINT32_MAX;
  const auto currentThread = KE_SCHED_GetCurrentThread();
  if (!currentThread) return kernel::KernelError::NoCurrentThread;
  const auto proc = currentThread->owner_process;
  if (!proc) return kernel::KernelError::NoCurrentProcess;

  const auto deviceEntry =
      proc->handles.Lookup(static_cast<kernel::KHandle>(args.deviceHandle));
  if (!deviceEntry) return kernel::KernelError::InvalidHandle;
  const auto readWrite =
      kernel::ProcessHandleTable::HandleAccess::Read |
      kernel::ProcessHandleTable::HandleAccess::Write;
  if ((static_cast<uint32_t>(deviceEntry->access) &
       static_cast<uint32_t>(readWrite)) != static_cast<uint32_t>(readWrite)) {
    return kernel::KernelError::AccessDenied;
  }
  const auto deviceStream = deviceEntry->object.As<kernel::KIOObject>();
  if (!deviceStream || deviceStream->ops != &kernel::io::DeviceOps ||
      !deviceStream->device) {
    return kernel::KernelError::WrongObjectType;
  }
  const auto device = KE_IO_AcquireDevice(deviceStream->device);
  if (!device) return kernel::KernelError::DeviceNotReady;

  const kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  if (!vtty) return kernel::KernelError::OutOfMemory;
  const auto sourceStream = KE_IO_CreateTtySourceStream(vtty);
  if (!sourceStream) return sourceStream.error();
  const auto sinkStream = KE_IO_CreateTtySinkStream(vtty);
  if (!sinkStream) return sinkStream.error();
  (*sourceStream)->ownsTtyAttachment = true;

  if (const auto status = KE_TTY_AttachDevice(vtty, device.Ptr()); status)
    return status;

  const auto sourceHandle = proc->handles.Allocate(
      *sourceStream,
      kernel::ProcessHandleTable::HandleAccess::Read | kernel::ProcessHandleTable::HandleAccess::Write,
      kernel::ProcessHandleTable::HandleFlags::Inheritable);
  if (!sourceHandle) {
    KE_TTY_DetachDevice(vtty);
    return sourceHandle.error();
  }
  const auto sinkHandle = proc->handles.Allocate(
      *sinkStream,
      kernel::ProcessHandleTable::HandleAccess::Read | kernel::ProcessHandleTable::HandleAccess::Write,
      kernel::ProcessHandleTable::HandleFlags::Inheritable);
  if (!sinkHandle) {
    proc->handles.Close(*sourceHandle);
    KE_TTY_DetachDevice(vtty);
    return sinkHandle.error();
  }

  args.sourceHandle = static_cast<uint32_t>(*sourceHandle);
  args.sinkHandle = static_cast<uint32_t>(*sinkHandle);
  return {};
}

kstd::error_code handle_SetConfig_V1(__KRN_TTY_SETCONFIG_V1 &&args) {
  const auto currentThread = KE_SCHED_GetCurrentThread();
  if (currentThread == nullptr) return kernel::KernelError::NoCurrentThread;
  const auto proc = currentThread->owner_process;
  if (!proc) return kernel::KernelError::NoCurrentProcess;

  const auto h = static_cast<kernel::KHandle>(args.handle);
  const auto entry = proc->handles.Lookup(h);
  if (!entry) return kernel::KernelError::InvalidHandle;

  kernel::tty::VttyPtr vtty;
  if (const auto io = entry->object.As<kernel::KIOObject>()) {
    vtty = io->vtty;
  } else if (const auto source = entry->object.As<kernel::KVttySourceObject>()) {
    vtty = source->vtty;
  } else if (const auto sink = entry->object.As<kernel::KVttySinkObject>()) {
    vtty = sink->vtty;
  } else {
    return kernel::KernelError::WrongObjectType;
  }

  if (!vtty) return kernel::KernelError::WrongObjectType;

  if (static_cast<uint32_t>(args.action) >
      static_cast<uint32_t>(TtySetAction_Flush)) {
    return kernel::KernelError::InvalidArgument;
  }

  static constexpr uint32_t speeds[] = {
      0, 50, 75, 110, 134, 150, 200, 300, 600, 1200,
      1800, 2400, 4800, 9600, 19200, 38400, 57600, 115200};
  if (args.inputSpeed >= sizeof(speeds) / sizeof(speeds[0]) ||
      args.outputSpeed >= sizeof(speeds) / sizeof(speeds[0]) ||
      !speeds[args.inputSpeed] || !speeds[args.outputSpeed] ||
      args.inputSpeed != args.outputSpeed) {
    return kernel::KernelError::InvalidArgument;
  }

  kernel::tty::TtyConfig cfg = vtty->get_config();
  cfg.inputFlags = args.inputFlags;
  cfg.outputFlags = args.outputFlags;
  cfg.controlFlags = args.controlFlags;
  cfg.localFlags = args.localFlags;
  cfg.inputSpeed = args.inputSpeed;
  cfg.outputSpeed = args.outputSpeed;
  cfg.size.ws_row = args.rows;
  cfg.size.ws_col = args.cols;
  cfg.eofChar = args.eofChar;
  cfg.eolChar = args.eolChar;
  cfg.eraseChar = args.eraseChar;
  cfg.killChar = args.killChar;
  cfg.intrChar = args.intrChar;
  cfg.quitChar = args.quitChar;
  cfg.startChar = args.startChar;
  cfg.stopChar = args.stopChar;
  cfg.minBytes = args.minBytes;
  cfg.readTimeout = args.readTimeout;

  const auto attachedId = KE_TTY_GetAttachedDevice(vtty);
  if (attachedId) {
    const auto device = KE_IO_AcquireDevice(attachedId);
    if (!device) return kernel::KernelError::DeviceNotReady;
    if (device.Ptr()->deviceType == kernel::device_type::Serial) {
      const uint32_t characterSize = cfg.controlFlags & 0x30u;
      IoctlSerialConfig serial{
          .baud = speeds[cfg.inputSpeed],
          .dataBits = static_cast<uint8_t>(5u + (characterSize >> 4)),
          .stopBits = static_cast<uint8_t>(
              (cfg.controlFlags & kernel::tty::TTY_CSTOPB) ? 2 : 1),
          .parity = static_cast<uint8_t>(
              (cfg.controlFlags & kernel::tty::TTY_PARENB)
                  ? ((cfg.controlFlags & kernel::tty::TTY_PARODD) ? 1 : 2)
                  : 0),
      };
      size_t transferred = 0;
      if (const auto status = KE_IO_ControlDevice(
              device.Ptr(), IoControlCode_SerialConfigure,
              {reinterpret_cast<const uint8_t *>(&serial), sizeof(serial)}, {},
              transferred);
          status) {
        return status;
      }
    }
  }

  if (args.action == TtySetAction_Flush) vtty->flush();
  vtty->set_config(cfg);
  return {};
}

kstd::error_code handle_GetConfig_V1(__KRN_TTY_GETCONFIG_V1 &&args) {
  const auto currentThread = KE_SCHED_GetCurrentThread();
  if (currentThread == nullptr) return kernel::KernelError::NoCurrentThread;
  const auto proc = currentThread->owner_process;
  if (!proc) return kernel::KernelError::NoCurrentProcess;

  const auto h = static_cast<kernel::KHandle>(args.handle);
  const auto entry = proc->handles.Lookup(h);
  if (!entry) return kernel::KernelError::InvalidHandle;

  kernel::tty::VttyPtr vtty;
  if (const auto io = entry->object.As<kernel::KIOObject>()) {
    vtty = io->vtty;
  } else if (const auto source = entry->object.As<kernel::KVttySourceObject>()) {
    vtty = source->vtty;
  } else if (const auto sink = entry->object.As<kernel::KVttySinkObject>()) {
    vtty = sink->vtty;
  } else {
    return kernel::KernelError::WrongObjectType;
  }

  if (!vtty) return kernel::KernelError::WrongObjectType;

  kernel::tty::TtyConfig cfg = vtty->get_config();
  args.inputFlags = cfg.inputFlags;
  args.outputFlags = cfg.outputFlags;
  args.controlFlags = cfg.controlFlags;
  args.localFlags = cfg.localFlags;
  args.inputSpeed = cfg.inputSpeed;
  args.outputSpeed = cfg.outputSpeed;
  args.rows = cfg.size.ws_row;
  args.cols = cfg.size.ws_col;
  args.eofChar = cfg.eofChar;
  args.eolChar = cfg.eolChar;
  args.eraseChar = cfg.eraseChar;
  args.killChar = cfg.killChar;
  args.intrChar = cfg.intrChar;
  args.quitChar = cfg.quitChar;
  args.startChar = cfg.startChar;
  args.stopChar = cfg.stopChar;
  args.minBytes = cfg.minBytes;
  args.readTimeout = cfg.readTimeout;
  return {};
}
