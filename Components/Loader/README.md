# Loader

`kernel_loader` is the kernel-side ELF and module loading component. It handles
ELF images read through the VFS, registers drivers and loadable subsystems,
resolves module exports, and triggers the post-boot `/Enum/Root` phases.

## Responsibilities and lifecycle

- `src/elf_loader.cpp` streams ELF32 headers and loadable segment data from the
  VFS, maps segments, applies supported relocations for relocatable images, and
  captures requested sections and exports. `src/elf_segment_loader.cpp` maps,
  zero-fills, and copies segment pages. `src/elf_init.hpp` validates and runs
  `.ctors` then `.init_array` for kernel-loaded images.
- `src/driver_loader.cpp` implements `KE_DRIVER_Load`: it loads a relocatable
  driver, captures its `.driver_name`, runs initializers and its entry point,
  inserts its driver object, and registers it with PnP. It also provides
  `LoadUserImage` for fixed-address user ELF images. Its configured start
  passes select `Start=Boot`, `Automatic`, or `LastResort` under
  `LocalMachine/CurrentControlSet/Drivers`. PnP demand requests are queued until the root
  filesystem is mounted, then loaded on a worker thread; each service is
  attempted at most once. The executive event pump and PnP worker run at normal
  priority so boot-time demand requests and their binding pass cannot be starved
  by a normal-priority PnP quiescence loop.
- `src/subsystem_loader.cpp` loads relocatable subsystem images, reads the
  module name and requirements from `.note.undos.module`, loads required
  subsystems first, registers exports and binds the module's syscall provider,
  then runs its entry point. The automatic pass selects
  `Start=Automatic` under `LocalMachine/CurrentControlSet/Subsystems`.
- `src/module/module_registry.cpp` registers the `Kernel` and `HAL` boot-symbol
  tables as modules and resolves names across registered module exports.
- After loading `Automatic` and `LastResort` drivers, `src/driver_loader.cpp`
  calls `kernel::pnp::EnumerateRootFromHive(RootStartPhase::Automatic)` and
  `EnumerateRootFromHive(RootStartPhase::LastResort)` so fixed legacy devices
  configured under `LocalMachine/CurrentControlSet/Enum/Root` are probed and reported through PnP.

Startup ordering is visible in `kernel/Source/src/main.cpp`: the boot modules
are registered and the process image loader is installed before driver loading;
the `Boot` driver pass runs before root-volume selection. After the root is
mounted and `LocalMachine` is rebound, automatic-start subsystems load before
automatic-start drivers. The last-resort driver pass runs later only if no
display is available.

## Build and dependencies

`CMakeLists.txt` builds `kernel_loader` as an object library from the driver,
subsystem, ELF, segment-loader, and module-registry sources.
It calls `undos_kernel_component(kernel_loader Loader)` and explicitly links
`Executive_Interface` and `PnP_Interface` privately. These are CMake component
interface targets (include paths and common kernel interfaces), not standalone
runtime libraries. `kernel/Source/CMakeLists.txt` includes the object library
in the final `kernel` target.

Runtime service dependencies are not all represented by those two explicit
CMake interface links:

- Loader calls the VFS API (`kernel/API/include/kernel/vfs.hpp`), whose
  implementation is in the `kernel_io` object target. Configuration-manager
  APIs (`kernel/API/include/kernel/configuration_manager.hpp`) and PnP
  registration, request-draining, quiescence and PDO APIs
  (`kernel/Components/PnP/include/kernel/pnp/pnp_manager.hpp`) are implemented
  by `kernel_pnp`.
- Object management and scheduling/events use executive services; memory
  management uses `kernel/Components/Executive/include/kernel/mm/vmm.hpp`.
  Syscall-provider binding uses the kernel-private
  `kernel/Source/src/syscalls/syscalls.hpp`.
- Page mapping, frame allocation, address-space switching, interrupt state,
  I/O probing, and TLB shootdowns call HAL services declared in
  `kernel/API/include/kernel/hal_interface.hpp`. The selected HAL is a
  separately built image, not linked as a CMake dependency of `kernel_loader`;
  boot symbols are registered as the `HAL` module by
  `src/module/module_registry.cpp`.

The final kernel aggregates the relevant object targets in
`kernel/Source/CMakeLists.txt`. Separately, relocations for loaded drivers and
subsystems resolve through `kernel::module::Resolve`, not CMake library
linkage. Drivers register with PnP; subsystems register module exports and
bind a syscall provider.

## File organization

- `include/kernel/loader/`: public driver, subsystem, and module-registry
  interfaces.
- `src/`: ELF loading and segment mapping, and driver and subsystem loading.
  `src/elf_loader.hpp` defines the shared load policy used by relocatable
  kernel modules and fixed-address user images.
- `src/module/`: module registry implementation.
