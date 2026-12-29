#include "user/ui_text.hpp"
#include <kernel/gfx/screen.hpp>
#include <kernel/user/user.hpp>
#include <kernel/input.hpp>
#include <kernel/process_notify.hpp>
#include <kernel/scheduler.hpp>

namespace kernel::user {
namespace {
struct InputState {
  int32_t mouseX{0}, mouseY{0};
  uint32_t buttons{0}, modifiers{0};
  uint32_t dragHwnd{0};
  HitTest dragHit{HitTest::Nowhere};
  int32_t dragX{0}, dragY{0};
  URect dragRect{};
  uint32_t lastClickHwnd{0}, lastClickTime{0};
  int32_t lastClickX{0}, lastClickY{0};
  HitTest lastClickHit{HitTest::Nowhere};
  bool dragPending{false};// a drag move awaits the end of the queued burst
  // Cursor clip; clipOwner null means no clip. The owner is cleared on its
  // exit and on activation of another process.
  URect clip{};
  const KProcessObject *clipOwner{nullptr};
  bool cursorHidden{false};// last visibility handed to GFX
  uint32_t cursorShapeSerial{0};
} g_input;
uint32_t g_cursorShapeSerial{0};

URect cursor_bounds_locked() noexcept {
  return cursor_bounds(screen_rect(), g_input.clipOwner ? &g_input.clip : nullptr);
}

// The pointer hides while the window under it (capture first) belongs to a
// thread whose ShowCursor count is negative.
void update_cursor_visibility_locked() noexcept {
  const auto *target = mouse_target_locked(g_input.mouseX, g_input.mouseY);
  const auto *queue = target ? target->queue : nullptr;
  const uint32_t serial = queue ? queue->cursorSerial : 0;
  if (serial != g_input.cursorShapeSerial) {
    gfx::SetCursorShape(queue && queue->cursorMode == CursorMode::Custom ? &queue->cursorShape : nullptr);
    g_input.cursorShapeSerial = serial;
  }
  const bool hide = queue && (queue->cursorCount < 0 || queue->cursorMode == CursorMode::None);
  if (hide != g_input.cursorHidden) {
    g_input.cursorHidden = hide;
    gfx::SetCursorVisible(!hide);
  }
}

uint32_t packed_point(const KWindowObject &window) noexcept {
  const auto point = screen_to_client_locked(window, {.left = g_input.mouseX, .top = g_input.mouseY, .right = 0, .bottom = 0});
  return (static_cast<uint32_t>(point.top & 0xFFFF) << 16) |
         static_cast<uint32_t>(point.left & 0xFFFF);
}

void post_mouse(KWindowObject &window, uint32_t message) noexcept {
  if (window.queue)
    post_locked(*window.queue, window.hwnd, message,
                g_input.buttons | ((g_input.modifiers & 0x1FF) << 16), packed_point(window));
}

bool resize_hit(HitTest hit) noexcept {
  return hit >= HitTest::Left && hit <= HitTest::BottomRight;
}

void drag_locked() noexcept {
  g_input.dragPending = false;
  auto *window = lookup_locked(g_input.dragHwnd);
  if (!window || !effectively_visible_locked(*window) || window->state != KWindowObject::State::Restored) {
    g_input.dragHwnd = 0;
    return;
  }
  auto rect = g_input.dragRect;
  const int32_t dx = g_input.mouseX - g_input.dragX, dy = g_input.mouseY - g_input.dragY;
  const auto hit = g_input.dragHit;
  if (hit == HitTest::Caption)
    rect = rect.Offset(dx, dy);
  else {
    if (hit == HitTest::Left || hit == HitTest::TopLeft || hit == HitTest::BottomLeft)
      rect.left += dx;
    if (hit == HitTest::Right || hit == HitTest::TopRight || hit == HitTest::BottomRight)
      rect.right += dx;
    if (hit == HitTest::Top || hit == HitTest::TopLeft || hit == HitTest::TopRight)
      rect.top += dy;
    if (hit == HitTest::Bottom || hit == HitTest::BottomLeft || hit == HitTest::BottomRight)
      rect.bottom += dy;
    const int32_t minWidth = 4 * kCaptionButtonSize;
    const int32_t minHeight = 2 * kBorderWidth + caption_height_locked() +
                              menu_text_locked().text_height();
    if (rect.right - rect.left < minWidth) {
      if (hit == HitTest::Left || hit == HitTest::TopLeft || hit == HitTest::BottomLeft)
        rect.left = rect.right - minWidth;
      else
        rect.right = rect.left + minWidth;
    }
    if (rect.bottom - rect.top < minHeight) {
      if (hit == HitTest::Top || hit == HitTest::TopLeft || hit == HitTest::TopRight)
        rect.top = rect.bottom - minHeight;
      else
        rect.bottom = rect.top + minHeight;
    }
  }
  // Interactive child movement stays within the parent's client. The syscall
  // also permits partially clipped children for intentional layouts.
  if (const auto *parent = lookup_locked(window->parent)) {
    const auto bounds = client_to_screen_locked(*parent, client_rect_locked(*parent));
    if (g_input.dragHit == HitTest::Caption) {
      if (rect.left < bounds.left)
        rect = rect.Offset(bounds.left - rect.left, 0);
      if (rect.top < bounds.top)
        rect = rect.Offset(0, bounds.top - rect.top);
      if (rect.right > bounds.right)
        rect = rect.Offset(bounds.right - rect.right, 0);
      if (rect.bottom > bounds.bottom)
        rect = rect.Offset(0, bounds.bottom - rect.bottom);
    } else
      rect = rect.Intersect(bounds);
  }
  if (!rect.Empty() && rect.left >= -32768 && rect.top >= -32768 &&
      rect.right <= 32767 && rect.bottom <= 32767 && !move_window_locked(*window, rect))
    window->restoredRect = rect;
}

void mouse_locked(const input::MouseInputEvent &event) noexcept {
  const auto bounds = cursor_bounds_locked();
  if (bounds.Empty())
    return;
  const int64_t x = event.isMovementAbsolute ? event.lastX : static_cast<int64_t>(g_input.mouseX) + event.lastX;
  const int64_t y = event.isMovementAbsolute ? event.lastY : static_cast<int64_t>(g_input.mouseY) + event.lastY;
  const auto point = clamp_cursor(x, y, bounds);
  g_input.mouseX = point.x;
  g_input.mouseY = point.y;
  gfx::BeginScreenDraw();
  // Each drag step redraws the moved window and what it uncovered, so plain
  // moves are applied once per queued burst. Button changes apply at once,
  // so a release ends the drag at its final position.
  if (g_input.dragHwnd) {
    if (event.buttonFlags)
      drag_locked();
    else
      g_input.dragPending = true;
  }

  const bool leftDown = (event.buttonFlags & input::mouse_button_flags::LeftDown) != 0;
  if (menu_mouse_locked(g_input.mouseX, g_input.mouseY, leftDown)) {
    if (event.buttonFlags & input::mouse_button_flags::LeftDown)
      g_input.buttons |= 1;
    if (event.buttonFlags & input::mouse_button_flags::LeftUp)
      g_input.buttons &= ~1u;
    if (event.buttonFlags & input::mouse_button_flags::RightDown)
      g_input.buttons |= 2;
    if (event.buttonFlags & input::mouse_button_flags::RightUp)
      g_input.buttons &= ~2u;
    gfx::SetCursorPosition(g_input.mouseX, g_input.mouseY);
    update_cursor_visibility_locked();
    gfx::EndScreenDraw();
    return;
  }

  auto *captured = lookup_locked(capture_locked());
  auto *target = mouse_target_locked(g_input.mouseX, g_input.mouseY);
  const bool dragging = g_input.dragHwnd != 0;
  if (event.buttonFlags & input::mouse_button_flags::LeftDown) {
    g_input.buttons |= 1;
    if (captured)
      post_mouse(*captured, kMsgLButtonDown);
    else if (target) {
      const auto hit = hit_test_locked(*target, g_input.mouseX, g_input.mouseY);
      const auto time = static_cast<uint32_t>(event.timestamp.count() / 1000000);
      const int32_t dx = g_input.mouseX - g_input.lastClickX, dy = g_input.mouseY - g_input.lastClickY;
      const bool doubleClick = g_input.lastClickHwnd == target->hwnd && g_input.lastClickHit == hit &&
                               time - g_input.lastClickTime <= 500 && dx >= -4 && dx <= 4 && dy >= -4 && dy <= 4;
      g_input.lastClickHwnd = doubleClick ? 0 : target->hwnd;
      g_input.lastClickTime = time;
      g_input.lastClickX = g_input.mouseX;
      g_input.lastClickY = g_input.mouseY;
      g_input.lastClickHit = hit;
      if (target->state != KWindowObject::State::Minimized)
        set_focus_locked(target->hwnd);
      if (target->state == KWindowObject::State::Minimized) {
        if (doubleClick || !target->parent)
          show_command_locked(*target, 4);
        else
          set_focus_locked(target->hwnd);
      } else if (hit == HitTest::Client) {
        post_mouse(*target, doubleClick ? kMsgLButtonDoubleClick : kMsgLButtonDown);
      } else if (hit == HitTest::SysMenu) {
        if (doubleClick && target->queue)
          post_locked(*target->queue, target->hwnd, kMsgClose, 0, 0);
        else if (target->queue)
          post_locked(*target->queue, target->hwnd, 0x00A1, static_cast<uint32_t>(HitTest::SysMenu),
                      (static_cast<uint32_t>(g_input.mouseY & 0xFFFF) << 16) |
                          static_cast<uint32_t>(g_input.mouseX & 0xFFFF));
      } else if (hit == HitTest::MinButton)
        show_command_locked(*target, 2);
      else if (hit == HitTest::MaxButton || (hit == HitTest::Caption && doubleClick))
        show_command_locked(*target, target->state == KWindowObject::State::Maximized ? 4 : 3);
      else if (target->state == KWindowObject::State::Restored && (hit == HitTest::Caption || resize_hit(hit))) {
        g_input.dragHwnd = target->hwnd;
        g_input.dragHit = hit;
        g_input.dragX = g_input.mouseX;
        g_input.dragY = g_input.mouseY;
        g_input.dragRect = target->rect;
      }
    } else {
      set_focus_locked(0);
      set_active_window_locked(0);
    }
  }
  if (event.buttonFlags & input::mouse_button_flags::LeftUp) {
    g_input.buttons &= ~1u;
    if (!g_input.dragHwnd && target && (captured || hit_test_locked(*target, g_input.mouseX, g_input.mouseY) == HitTest::Client))
      post_mouse(*target, kMsgLButtonUp);
    g_input.dragHwnd = 0;
  }
  if (event.buttonFlags & input::mouse_button_flags::RightDown) {
    g_input.buttons |= 2;
    if (target && (captured || hit_test_locked(*target, g_input.mouseX, g_input.mouseY) == HitTest::Client))
      post_mouse(*target, kMsgRButtonDown);
  }
  if (event.buttonFlags & input::mouse_button_flags::RightUp) {
    g_input.buttons &= ~2u;
    if (target && (captured || hit_test_locked(*target, g_input.mouseX, g_input.mouseY) == HitTest::Client))
      post_mouse(*target, kMsgRButtonUp);
  }
  if (!dragging && !g_input.dragHwnd && target && (event.lastX || event.lastY) &&
      (captured || hit_test_locked(*target, g_input.mouseX, g_input.mouseY) == HitTest::Client))
    post_mouse(*target, kMsgMouseMove);
  gfx::SetCursorPosition(g_input.mouseX, g_input.mouseY);
  update_cursor_visibility_locked();
  gfx::EndScreenDraw();
}

// Moves the pointer to the clamped point, as a raw move without buttons does.
kstd::error_code warp_locked(int64_t x, int64_t y) noexcept {
  const auto bounds = cursor_bounds_locked();
  if (bounds.Empty())
    return KernelError::DeviceNotReady;
  const auto point = clamp_cursor(x, y, bounds);
  if (point.x == g_input.mouseX && point.y == g_input.mouseY) {
    update_cursor_visibility_locked();
    return {};
  }
  g_input.mouseX = point.x;
  g_input.mouseY = point.y;
  gfx::BeginScreenDraw();
  if (g_input.dragHwnd)
    drag_locked();
  else if (auto *target = mouse_target_locked(point.x, point.y);
           target && (lookup_locked(capture_locked()) || hit_test_locked(*target, point.x, point.y) == HitTest::Client))
    post_mouse(*target, kMsgMouseMove);
  gfx::SetCursorPosition(point.x, point.y);
  update_cursor_visibility_locked();
  gfx::EndScreenDraw();
  return {};
}

void release_clip_locked() noexcept {
  g_input.clipOwner = nullptr;
  g_input.clip = {};
}

void keyboard_locked(const input::KeyboardInputEvent &event) noexcept {
  g_input.modifiers = event.modifiers;
  const bool released = (event.keyFlags & input::key_flags::Break) != 0;
  const bool control = (event.modifiers & input::modifier_flags::Control) != 0;
  const bool alt = (event.modifiers & input::modifier_flags::Alt) != 0;
  const bool shift = (event.modifiers & input::modifier_flags::Shift) != 0;
  if (menu_key_locked(event.virtualKey, alt, !released))
    return;
  if (!released && !(event.keyFlags & input::key_flags::Repeat)) {
    if ((event.virtualKey == 0x09 && (alt || control)) || (event.virtualKey == 0x75 && control)) {
      cycle_window_locked(control && !alt, shift);// Alt+Tab roots, Ctrl+Tab/F6 groups.
      return;
    }
    if (alt && event.virtualKey == 0x73) {// Alt+F4
      if (const auto *w = focused_window_locked(); w && w->queue)
        post_locked(*w->queue, w->hwnd, kMsgClose, 0, 0);
      return;
    }
    if (alt && event.virtualKey == 0x20) {// Alt+Space opens the focused frame's system menu.
      auto *window = focused_window_locked();
      if (!window)
        window = active_window_locked();
      if (window && window->state == KWindowObject::State::Minimized && window->parent && !released && event.virtualKey == 0x0D) {
        show_command_locked(*window, 4);
        return;
      }
      if (window && window->queue && effectively_visible_locked(*window)) {
        const int32_t border = (window->style & kStyleBorder) ? kBorderWidth : 0;
        const int32_t x = window->rect.left + border;
        const int32_t y = window->rect.top + border + caption_height_locked();
        post_locked(*window->queue, window->hwnd, 0x00A1, static_cast<uint32_t>(HitTest::SysMenu),
                    (static_cast<uint32_t>(y & 0xFFFF) << 16) | static_cast<uint32_t>(x & 0xFFFF));
      }
      return;
    }
  }
  auto *window = focused_window_locked();
  if (!window)
    window = active_window_locked();
  if (!window || !window->queue || !effectively_visible_locked(*window) || window->state == KWindowObject::State::Minimized)
    return;
  // Win32 keystroke lParam: repeat count, scan code, extended, context (Alt),
  // previous state and transition. Modifiers travel in the message keyState.
  const bool repeat = (event.keyFlags & input::key_flags::Repeat) != 0;
  const uint32_t metadata = 1u | ((static_cast<uint32_t>(event.scanCode) & 0xFFu) << 16) |
                            ((event.keyFlags & input::key_flags::Extended) ? 1u << 24 : 0u) |
                            (alt ? 1u << 29 : 0u) | (released || repeat ? 1u << 30 : 0u) |
                            (released ? 1u << 31 : 0u);
  const uint32_t keyState = event.modifiers & 0x1FF;
  // Alt+key (without Ctrl, which is AltGr-like) becomes a system keystroke;
  // releasing Alt itself is a system key-up, as in Win32.
  const bool system = (alt && !control) || (released && (event.virtualKey == 0x12 || event.virtualKey == 0xA4 || event.virtualKey == 0xA5) && !control);
  post_locked(*window->queue, window->hwnd,
              system ? (released ? kMsgSysKeyUp : kMsgSysKeyDown) : (released ? kMsgKeyUp : kMsgKeyDown),
              event.virtualKey, metadata, keyState);
  if (event.character && !released && !control)
    post_locked(*window->queue, window->hwnd, alt ? kMsgSysChar : kMsgChar,
                static_cast<uint8_t>(event.character), metadata, keyState);
}

void raw_input_thread(void *) {
  {
    Guard guard;
    const auto screen = screen_rect();
    g_input.mouseX = (screen.left + screen.right) / 2;
    g_input.mouseY = (screen.top + screen.bottom) / 2;
    gfx::SetCursorPosition(g_input.mouseX, g_input.mouseY);
  }

  // Bounds the coalesced burst, so a steady event stream still moves the window.
  constexpr uint32_t kMaxCoalescedMoves = 16;
  uint32_t coalesced = 0;

  for (;;) {
    input::AnyInputEvent event{};

    if (g_input.dragPending) {
      if (coalesced >= kMaxCoalescedMoves || !KE_INPUT_DequeueEvent(event)) {
        Guard guard;
        if (g_input.dragPending && g_input.dragHwnd) {
          gfx::BeginScreenDraw();
          drag_locked();
          gfx::EndScreenDraw();
        }
        g_input.dragPending = false;
        coalesced = 0;
        continue;
      }
      ++coalesced;
    } else {
      const auto next = KE_INPUT_WaitEvent(kstd::chrono::milliseconds(1000));
      if (!next)
        continue;
      event = *next;
    }

    Guard guard;
    if (event.base.is<input::MouseInputEvent>())
      mouse_locked(event.mouse);
    else if (event.base.is<input::KeyboardInputEvent>())
      keyboard_locked(event.keyboard);
  }
}
}// namespace

namespace {
// GFX reports screen events here; it has no notion of windows.
void on_display_changed(const gfx::DisplayChange &change) noexcept {
  Guard scene;
  SceneDrawGuard drawing;
  if (change.modeCommitted)
    display_input_changed_locked(change.firstActivation);
  display_changed_locked(change.bpp);
  // The bound surface starts with the default table.
  apply_foreground_palette_locked();
}
}// namespace

kstd::error_code init() noexcept {
  gfx::RegisterDisplayChangedHandler(on_display_changed);
  constexpr auto notify = [](ProcessEvent event, KProcessObject &process, void *) noexcept -> kstd::error_code {
    if (event == ProcessEvent::Exiting)
      on_process_exit(process);
    return {};
  };
  if (const auto status = KE_PS_RegisterNotify(notify, nullptr, ProcessNotifyOrder::User))
    return status;
  init_raw_input();
  return {};
}

void init_raw_input() noexcept {
  if (const auto worker = KE_SCHED_CreateThread(raw_input_thread, nullptr, kernel::ThreadPriority::High); !worker)
    KE_Print("USER: cannot create raw input worker: {}", worker.error().message());
}

void display_input_changed_locked(bool firstActivation) noexcept {
  g_input.dragHwnd = 0;
  g_input.dragPending = false;
  g_input.lastClickHwnd = 0;
  set_capture_locked(0);
  const auto screen = screen_rect();
  if (screen.Empty())
    return;
  if (g_input.clipOwner) {
    g_input.clip = g_input.clip.Intersect(screen);
    if (g_input.clip.Empty())
      release_clip_locked();
  }
  const auto bounds = cursor_bounds_locked();
  const auto point = firstActivation ? clamp_cursor(screen.right / 2, screen.bottom / 2, bounds)
                                     : clamp_cursor(g_input.mouseX, g_input.mouseY, bounds);
  g_input.mouseX = point.x;
  g_input.mouseY = point.y;
  gfx::SetCursorPosition(g_input.mouseX, g_input.mouseY);
}

void cursor_activation_changed_locked(const KWindowObject *active) noexcept {
  if (g_input.clipOwner && (!active || active->process != g_input.clipOwner))
    release_clip_locked();
}

void cursor_process_exit_locked(const KProcessObject &proc) noexcept {
  if (g_input.clipOwner == &proc)
    release_clip_locked();
  update_cursor_visibility_locked();
}

kstd::error_code set_cursor_pos(int32_t x, int32_t y) noexcept {
  Guard guard;
  return warp_locked(x, y);
}

CursorPoint get_cursor_pos() noexcept {
  Guard guard;
  return {.x = g_input.mouseX, .y = g_input.mouseY};
}

kstd::error_code clip_cursor(KProcessObject &caller, const URect *rect) noexcept {
  Guard guard;
  if (!rect) {
    release_clip_locked();
    return {};
  }
  if (rect->Empty())
    return KernelError::InvalidArgument;
  if (const auto *active = active_window_locked(); !active || active->process != &caller)
    return KernelError::AccessDenied;
  const auto screen = screen_rect();
  if (screen.Empty())
    return KernelError::DeviceNotReady;
  const auto clip = rect->Intersect(screen);
  if (clip.Empty())
    return KernelError::InvalidArgument;
  g_input.clip = clip;
  g_input.clipOwner = &caller;
  return warp_locked(g_input.mouseX, g_input.mouseY);
}

URect get_clip_cursor() noexcept {
  Guard guard;
  return cursor_bounds_locked();
}

kstd::expected<int32_t, kstd::error_code> show_cursor(bool show) noexcept {
  if (const auto status = ensure_current_queue())
    return kstd::unexpected(status);
  Guard guard;
  const auto queue = queue_for_current_locked();
  if (!queue)
    return kstd::unexpected(queue.error());
  auto &count = (*queue)->cursorCount;
  if (show ? count < INT32_MAX : count > INT32_MIN)
    count += show ? 1 : -1;
  update_cursor_visibility_locked();
  return count;
}

kstd::error_code set_cursor_shape(uint32_t mode, uint32_t hotX, uint32_t hotY,
                                  uint32_t width, uint32_t height,
                                  kstd::span<const uint8_t> andMask,
                                  kstd::span<const uint8_t> xorMask) noexcept {
  if (mode > static_cast<uint32_t>(CursorMode::None))
    return KernelError::InvalidArgument;
  gfx::CursorShape shape{};
  if (mode == static_cast<uint32_t>(CursorMode::Custom)) {
    if (width < 1 || width > 32 || height < 1 || height > 32 || hotX >= width || hotY >= height)
      return KernelError::InvalidArgument;
    const uint32_t rowBytes = ((width + 15) / 16) * 2;
    const size_t planeBytes = static_cast<size_t>(rowBytes) * height;
    if (andMask.size() != planeBytes || xorMask.size() != planeBytes)
      return KernelError::InvalidArgument;
    shape.width = width;
    shape.height = height;
    shape.hotX = hotX;
    shape.hotY = hotY;
    for (uint32_t y = 0; y < height; ++y) {
      for (uint32_t x = 0; x < width; ++x) {
        const uint8_t bit = static_cast<uint8_t>(0x80u >> (x & 7));
        const size_t byte = static_cast<size_t>(y) * rowBytes + x / 8;
        const uint32_t pixel = 1u << (31 - x);
        if (andMask[byte] & bit)
          shape.andRows[y] |= pixel;
        if (xorMask[byte] & bit)
          shape.xorRows[y] |= pixel;
      }
    }
  }

  if (const auto status = ensure_current_queue())
    return status;
  Guard guard;
  const auto queue = queue_for_current_locked();
  if (!queue)
    return queue.error();
  auto &target = **queue;
  target.cursorMode = static_cast<CursorMode>(mode);
  if (mode == static_cast<uint32_t>(CursorMode::Custom))
    target.cursorShape = shape;
  if (++g_cursorShapeSerial == 0)
    ++g_cursorShapeSerial;
  target.cursorSerial = g_cursorShapeSerial;
  update_cursor_visibility_locked();
  return {};
}
}// namespace kernel::user
