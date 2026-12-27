# Initial

This component provides two early-startup services: a temporary, read-only view
of files on a BIOS-visible volume and a helper for selecting a volume by ID.
Startup sequencing and the later switch to the chosen root filesystem are
orchestrated by `kernel/Source/src/main.cpp`, not by this component.

## Behavior

- `kernel::initial::init_boot_device_volume(volume_id)` selects the unique BIOS
  FAT12, FAT16, or FAT32 volume with that serial, creates the `BootDeviceVolume`
  device, registers its filesystem callbacks, and mounts it at `/`
  (`src/initial/boot_device_vfs.cpp`). The VFS lookup callback accumulates a
  path component by component; opening a file reads and caches its contents,
  and reads then copy from that buffer. There is no write callback, so this is
  a read-only boot-time source. Initialization failures panic.
- The private `minifat::ReadFile()` helper
  (`src/initial/mini_fat16.cpp`, declared in
  `src/initial/mini_fat16.hpp`) reads the selected BIOS volume directly. It
  scans primary MBR partitions, GPT entries, and unpartitioned FAT volumes.
  GPT entry arrays are limited to 16 KiB; extended partitions are unsupported.
  It follows FAT12, FAT16, and FAT32 directory and file cluster chains.
  FAT32 uses the active FAT when mirroring is disabled. Paths use uppercase
  8.3 names with the same truncation as `Tools/make-initial-disk.py`. It reads
  whole files and has no write support; it is not a general-purpose disk or
  filesystem driver.
- `kernel::root_volume_selector::ParseVolumeId()` parses exactly
  `XXXX-XXXX` hexadecimal text, case-insensitively. `FindVolumeById()` scans
  device-directory entries for readable volume devices and calls the supplied
  `KVolumeIdProbe`; it reports a unique match, no match, ambiguity, or the
  first probe error. `kernel/Source/src/main.cpp` supplies the FAT filesystem's
  probe when resolving a `root=UUID=...` selector.

## Build and dependencies

`CMakeLists.txt` builds `kernel_initial` as an object library from
`boot_device_vfs.cpp`, `root_volume_selector.cpp`, and `mini_fat16.cpp`, then
applies `undos_kernel_component(kernel_initial Initial)`. That shared CMake
function publishes `Initial_Interface` with this component's `include/`
directory and the common interface dependencies `libkcpp`, `KernelHeaders`,
`KernelUserlandShared`, and `KernelSyscallDispatch`. It also applies shared
kernel compile settings (including private warning/options and font-resource
targets); `src/` and `drivers/volmgr/` are private include paths. The
partition helpers in `kernel/storage/partition.hpp` are header-only. This component
declares no other component-interface dependency. The kernel object target
includes `kernel_initial` in `kernel/Source/CMakeLists.txt`.

The public headers are `include/kernel/initial/boot_device_vfs.hpp` and
`include/kernel/initial/root_volume_selector.hpp`. The implementation and
private FAT reader are under `src/initial/`.

At the API/runtime boundary, initialization calls the IO and VFS APIs declared
in `kernel/API/include/kernel/io.hpp` and `kernel/API/include/kernel/vfs.hpp`;
the selector uses device/filesystem object contracts in
`kernel/API/include/kernel/device.hpp` and
`kernel/API/include/kernel/kobject/KFilesystemObject.hpp`. The FAT reader
calls the x86-only `HAL_BOOTDEV_GetHardDiskCount()` and
`HAL_BOOTDEV_ReadSectors()` contracts in
`kernel/API/include/kernel/hal/x86/bootdev.hpp`; initialization also calls
`HAL_PLATFORM_Panic()` from `kernel/API/include/kernel/hal_interface.hpp`.
These are API/HAL symbol dependencies, not additional component-interface
targets declared by `Initial`.
