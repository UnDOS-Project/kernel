# USER

USER is the kernel-side window manager and desktop UI support: it owns window
and class state, per-thread message queues, menus, input routing, non-client
chrome, and coordination of window painting with GFX. It is not a userland UI
library.

## Initialization and behavior

`kernel/Source/src/main.cpp` initializes GFX first, then calls
`kernel::user::init()` before starting `/System/init.elf`. In
`kernel/Components/User/src/user/rawinput.cpp`, initialization registers a GFX display-change
callback and an Executive process-exit notifier, then starts a high-priority
raw-input worker. The worker consumes keyboard and mouse events, routes them to
windows, and handles focus, capture, menus, and window move/resize gestures.
`rawinput.cpp` also owns the cursor position, the cursor clip and its owner
process, the per-thread `ShowCursor` display count, and each queue's cursor
mode and monochrome shape (USER `430`–`434`, `438`). It selects the shape for
the window under the pointer (mouse capture first), copies it into GFX, and
moves or hides the pointer through `gfx::SetCursorPosition` and
`gfx::SetCursorVisible`. The default shape is the System 7-style arrow; custom
AND/XOR cursors are limited to 32 by 32 pixels. Class `hCursor` and
`WM_SETCURSOR` are not implemented. The exact arrow match and adapter invert
behavior are `NOT_YET_VERIFIED`. See
[SDK](../../../Docs/SDK.md#cursor-position-clip-visibility-and-shape).

Window classes and windows are process-owned; window handles encode a table
index and generation to reject stale handles. The subsystem validates window
relationships and ownership, maintains z-order and geometry, and cleans up a
process's windows, menus, classes, and queues on exit. Each participating
thread gets a fixed 256-entry message ring. Mouse moves can be coalesced;
paint, geometry, and font-change notifications are also synthesized or
coalesced rather than relying solely on ring capacity. Message waits use
Executive scheduler dispatchers.

Painting tracks invalid client areas, clipping and occlusion, supplies
`BeginPaint`/`EndPaint` and window `GetDC`/`ReleaseDC` support, and presents
damage through GFX. USER also draws window frames, captions, menu bars, popup
menus, and minimized-window labels. Updating the system font refreshes this
chrome and notifies window queues.

## Build and dependencies

`kernel/Components/User/CMakeLists.txt` builds `kernel_user` as an OBJECT library from the syscall
adapters and the window, menu, queue, paint, non-client, and raw-input
implementations. `undos_kernel_component(kernel_user USER)` applies the
common kernel component settings and creates `USER_Interface`, which publishes
`include/` and the common kernel interface dependencies. The component's
explicit CMake interface dependency is `GFX_Interface`
(`target_link_libraries(kernel_user PRIVATE GFX_Interface)`).

That CMake dependency supplies GFX headers; it is distinct from runtime API
calls. USER calls GFX display, device-context, and font services through
`kernel/gfx/*`; Executive services through `kernel/scheduler.hpp` and
`kernel/process_notify.hpp`; input services through `kernel/input.hpp`; and
interrupt save/restore routines through
`kernel/hal_interface.hpp`. The final `kernel` target in
`kernel/Source/CMakeLists.txt` includes `kernel_user`, `kernel_gfx`,
`kernel_executive`, and `kernel_input` object libraries. Those provider
targets are linked at the aggregate kernel level, not declared as component
dependencies in this directory's CMake file.

## Files

- `kernel/Components/User/include/kernel/user/user.hpp` declares USER operations, shared constants,
  locking helpers, and their error contracts.
- `kernel/Components/User/include/kernel/user/KWindowObject.hpp` defines
  window, class, and per-thread queue state;
  `include/kernel/user/msgring.hpp` implements the fixed-size queue;
  `include/kernel/user/window_message.hpp` defines the message and style
  values used by USER.
- `kernel/Components/User/src/syscalls/User.cpp` adapts versioned USER syscall arguments to the
  subsystem operations.
- `kernel/Components/User/src/user/window.cpp`, `menu.cpp`, `msgqueue.cpp`,
  `paint.cpp`, `nonclient.cpp`, and `rawinput.cpp` implement window state,
  menus, message delivery, drawing, frame hit-testing/rendering, and input/init
  respectively.
- `kernel/Components/User/src/user/ui_text.hpp` is a private helper for measuring and drawing UI text
  and menu labels with the GFX UI font.
