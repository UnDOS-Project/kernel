# IO component

The IO component implements kernel device I/O, stream objects, DMA adapter
dispatch, the virtual file system (VFS), and the IO system-call handlers. Its
kernel-facing extension header is `include/kernel/io/adapters.hpp`; the public
device, DMA, and VFS contracts are in `kernel/API/include/kernel/io.hpp`,
`kernel/API/include/kernel/dma.hpp`, and `kernel/API/include/kernel/vfs.hpp`.

## Behavior and initialization

- `src/io.cpp` creates devices and buses, owns the device admission gate and
  removal rundown, and registers interrupts with the dispatch subsystem.
- `src/io_async.cpp` implements the async flight table, the `KE_IO_*Async`
  submission entry points, `KE_IO_Complete`, cancellation, quiesce
  (`QuiesceForRemoval` for PnP), the blocking `KE_IO_ReadDevice`-style
  adapters, and the completion worker. It is the only device I/O dispatch
  path.
  `kernel::io::InitFlights()` (declared in `include/kernel/io/flights.hpp`)
  starts the worker. The kernel calls it from `kernel/Source/src/main.cpp`
  before PnP initialization. `kernel::io::ConfigureFlightTable()` sets the
  slot count once from `CurrentControlSet/System/IO/FlightSlots` (UInt32,
  16 to 1024, default 64), before boot drivers load.
- `src/device_producers.cpp` records producers (`KE_IO_RegisterProducer`)
  and connected interrupts against their device. PnP calls
  `kernel::io::RundownProducers` after a successful removal to stop what the
  driver left running.
- `src/device_topology.cpp` maintains device-stack and bus-child topology,
  including the shared topology lock and traversal helpers.
- `src/io_object.cpp` implements `KIOObject` operations, device streams, and
  adaptation of devices or registered foreign objects into streams.
- `src/dma_manager.cpp` searches a device's driver stack and parent buses for a
  DMA adapter, then falls back to the registered system-controller provider
  only for non-master requests. A device that owns its DMA engine must obtain
  an adapter from its bus; it never falls back to the ISA 8237 provider.
- `src/vfs_mount.cpp`, `src/vfs_file.cpp`, `src/vfs_operations.cpp`,
  `src/vfs_sync.cpp`, and `src/vfs_file_ops.cpp` implement filesystem
  registration, mounts, file handles, directory operations, synchronization, and
  stream adapters. `kernel::vfs::init()`
  registers a power notification to sync mounted volumes before suspend and
  shutdown. The kernel calls it from `kernel/Source/src/main.cpp` before
  boot-volume initialization. Volume-removal events force-unmount affected
  mounts.
- `src/syscalls/IO.cpp` implements the IO syscall handlers. It resolves process
  handles and access rights, opens device/object streams or VFS files, and
  forwards file and stream operations to the relevant APIs.

The source layout separates device operations (`src/io.cpp`), topology
(`src/device_topology.cpp`), and stream objects (`src/io_object.cpp`), alongside
`src/dma_manager.cpp` and the VFS sources; `src/syscalls/IO.cpp` contains the
syscall boundary. The `include/kernel/io/` headers are component-local
extension points: `adapters.hpp` lets other kernel code register foreign-object
stream adapters. `vfs.hpp` declares the VFS initialization entry point.
`flights.hpp` declares the async flight initialization entry point and the
hosted-test hooks.

## Build and dependencies

`CMakeLists.txt` builds `kernel_io` as an object library from these source files
and applies `undos_kernel_component(kernel_io IO)`. That helper in
`kernel/Source/CMakeLists.txt` creates `IO_Interface`, exporting this
component's `include/` directory and the shared interface targets `libkcpp`,
`KernelHeaders`, `KernelUserlandShared`, and `KernelSyscallDispatch`. The
common kernel compile settings also add private warning/options and font
resource targets plus private source include paths; these are build settings,
not IO-specific public interfaces.

At runtime, IO uses kernel APIs rather than linking peer component targets
from its own CMake file: device and DMA contracts/callbacks from
`kernel/io.hpp` and `kernel/dma.hpp`; VFS contracts from `kernel/vfs.hpp`; and
object-manager, scheduler/handle-table, power, event/PnP, and dispatch
services. In particular, interrupt integration goes through dispatch, which
owns the HAL interrupt connection; IO source does not call HAL interrupt
entry points directly. These API collaborations are distinct from
`IO_Interface`'s CMake dependencies. The final kernel target combines
`kernel_io` with the other kernel objects in `kernel/Source/CMakeLists.txt`,
where those runtime API implementations are provided.
