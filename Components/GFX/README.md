# GFX component

The GFX component is the kernel graphics/device-context subsystem. It owns
graphics-adapter and display-topology setup, Video Present state, desktop
screen/cursor presentation, palette-based drawing, DCI-style device-context
handles, and the kernel font resource/realization pipeline.

## Public API

`include/kernel/gfx/` is published through the `GFX_Interface` target:

- `gfx.hpp` initializes GFX and exposes adapter/display helpers, monitor
  capabilities, timing parsing, mode enumeration, and topology state.
- `screen.hpp` exposes the scene/screen API, software cursor behavior,
  display-change notification, window/DC binding, and font registry lookup.
- `fill.hpp` exposes palette-indexed display fills and fill modes.
- `dc_fwd.hpp` defines `HDC`, invalid handles, and detached DC owners.
- `ui_font.hpp` exposes the published UI/default-font snapshot and glyph-mask
  interface.

The public headers depend on Kernel shared types and GFX types from
`KernelHeaders`/`KernelUserlandShared`, including KObject/KDisplay forwards,
EDID and monitor definitions, clip regions, and the screen geometry types.

## Initialization and behavior

Kernel startup waits for PnP/device quiescence and graphics drivers, loads
last-resort drivers if no target exists, and calls `kernel::gfx::wait_for_drivers()`
before `kernel::gfx::init()` in `kernel/Source/src/main.cpp`. `init()` registers
GFX with the process-notify system at `ProcessNotifyOrder::Gfx`; process exit
then releases uncommitted font uploads and closes DCs owned by that process
(`src/gfx/process_state.cpp`).

Graphics-adapter management in `src/gfx/gfx_management.cpp` creates and
retires `KGraphicsAdapter`/`KDisplay` objects, subscribes to backing-device PnP
events, probes heads and EDID, refreshes topology snapshots, validates and
commits display modes and paths, and keeps the active desktop target. The sole
public KDisplay-creation loop is `start_adapter()`; `wait_for_drivers()` waits
for all enumerated adapters to reach a stable state. Monitor defaults come from
`\System\Monitors\Default` or a built-in fallback
(`src/gfx/monitor_config.cpp`).

The scene lock serializes cursor/display/DC operations. `src/gfx/screen.cpp`
manages active-display lookup, cursor hide/save/draw/restoration, presentation,
and display-change callbacks. Window DC binding and process-owned DC lifetime
are handled in `src/gfx/process_state.cpp`; `src/gfx/gfx_dc_table.cpp` maintains
a fixed table of 4096 slots with 16-bit index plus generation handles. Closing
a DC invalidates its HDC and detaches KSurface/KObject owners for release outside
locks.

`src/gfx/fill.cpp` chooses shadow, deferred, adapter, or software fill behavior;
`src/gfx/gfx_software_fallback.cpp` implements CPU-visible fill, line and
`SRCCOPY` blit operations. The V1 GFX syscall handlers in
`src/syscalls/GFX.cpp` cover DC, GDI object, region, text/raster, video-present,
and font-upload/acquire/select operations.

Font support spans `src/gfx/font/`: resource upload and the face registry
(`font_resources.cpp`, `face.cpp`), realization and rasterization
(`realization.cpp`, `raster.cpp`, `scaler.cpp`, `glyph.cpp`), text layout
(`text.cpp`), UI/default font publication (`font_system.cpp`,
`default_font.cpp`, `ui_font.cpp`), and the TrueType-style VM
(`vm*.cpp`). Resource bytes use the shared `undos::font` wire-format implementation
from `undos-abi/src/font_resource.cpp`.

## Build and dependencies

`CMakeLists.txt` defines `kernel_gfx` as an `OBJECT` library and routes it
through `undos_kernel_component(kernel_gfx GFX)`.

- CMake interface: `GFX_Interface` publishes `include/`, and the component
  function links it with `libkcpp`, `KernelHeaders`,
  `KernelUserlandShared`, and `KernelSyscallDispatch`. It also gives every kernel
  component private kernel compile settings and src/include paths.
- Private build link: `undos_font_resource` is added by the shared kernel
  compile-settings function for wire-format/font-resource support.
- Runtime/API dependencies: the implementation uses kernel object-manager,
  process-notify, PnP/event, scheduler, configuration-manager, memory,
  syscall, and graphics object interfaces declared by `KernelHeaders`/the
  Kernel API headers. Graphics adapters and KDisplay/KSurface are supplied
  through their KObject interfaces; GFX invokes adapter hooks such as
  `Probe`, `ConfigureDisplay`, `GetModeInfo`, `FillRect`, `ReadPixel`, and
  `Present`.
- HAL/non-header runtime calls: some code invokes HAL and kernel allocator
  facilities directly (for example `HAL_PLATFORM_Panic`,
  `HAL_ATOMIC_*`, `KE_Malloc`, and `KE_Free`) and exported kernel functions
  rather than component CMake `target_link_libraries()` entries. These are
  resolved through the kernel executable/object linkage, not a separate GFX
  shared library.

No other CMake component target is declared as a direct GFX link dependency;
cross-component code is reached through public/kernel interfaces.

## File layout

- `CMakeLists.txt`: `kernel_gfx` sources and component registration.
- `include/kernel/gfx/`: public GFX, screen, fill, DC-forward, and UI-font API.
- `src/syscalls/GFX.cpp`: V1 GFX syscall implementation and raster/GDI dispatch.
- `src/gfx/gfx_management.cpp`: adapter/display/PnP/topology and video-present
  management.
- `src/gfx/screen.cpp`, `fill.cpp`, `gfx_software_fallback.cpp`: scene cursor,
  presentation, fills, and software raster fallback.
- `src/gfx/process_state.cpp`, `gfx_dc_table.cpp`,
  `KDeviceContextTable.hpp`: process exit cleanup and fixed DC slots.
- `src/gfx/monitor_config.cpp`: monitor registry parsing and EDID capabilities.
- `src/gfx/font/`: font uploads, face registry, realizations, rasterization,
  text layout, UI publication, and VM implementation.
