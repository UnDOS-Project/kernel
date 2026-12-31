#include <kernel/gfx/gfx.hpp>
#include "gfx/screen_internal.hpp"

#include <kernel/gfx.hpp>
#include <kernel/kobject/KDisplay.hpp>
#include <kernel/kobject/KGraphicsAdapter.hpp>
#include <kernel/kobject/KMemoryBackingObject.hpp>
#include <kernel/kobject/KSurface.hpp>
#include <kernel/mutex.hpp>

namespace kernel::gfx {
namespace {
using Rect = ScreenRect;

Mutex g_sceneLock;
DisplayChangedFn g_displayChanged{nullptr};
uint32_t g_drawHold{0};

// QuickDraw `arrow` (Inside Macintosh): data 1 = black, mask 1 = opaque.
constexpr uint16_t kSystem7Data[16] = {
    0x0000, 0x4000, 0x6000, 0x7000, 0x7800, 0x7C00, 0x7E00, 0x7F00,
    0x7F80, 0x7C00, 0x6C00, 0x4600, 0x0600, 0x0300, 0x0300, 0x0000};
constexpr uint16_t kSystem7Mask[16] = {
    0xC000, 0xE000, 0xF000, 0xF800, 0xFC00, 0xFE00, 0xFF00, 0xFF80,
    0xFFC0, 0xFFE0, 0xFE00, 0xEF00, 0xCF00, 0x8780, 0x0780, 0x0380};

constexpr CursorShape system7_cursor() noexcept {
  CursorShape shape{.width = 16, .height = 16, .hotX = 1, .hotY = 1};
  for (uint32_t y = 0; y < 16; ++y) {
    shape.andRows[y] = UINT32_MAX;
    for (uint32_t x = 0; x < 16; ++x) {
      const uint16_t bit = static_cast<uint16_t>(1u << (15 - x));
      if (!(kSystem7Mask[y] & bit))
        continue;
      const uint32_t pixel = 1u << (31 - x);
      shape.andRows[y] &= ~pixel;
      if (!(kSystem7Data[y] & bit))
        shape.xorRows[y] |= pixel;
    }
  }
  return shape;
}

constexpr CursorShape kSystem7Cursor = system7_cursor();

struct Cursor {
  int32_t x{0}, y{0};
  bool enabled{false}, drawn{false};
  bool hidden{false};
  bool adapterSaved{false};
  CursorShape shape{kSystem7Cursor};
  Rect savedRect{};
  uint8_t saved[32 * 32 * 4]{};
  uint32_t nativeSaved[32 * 32]{};
  KObjectPtr<KSurface> surface;
  KObjectPtr<KGraphicsAdapter> adapter;
} g_cursor;

// The active target, refreshed only when the topology generation moves.
// Callers hold the scene lock, which every target replacement also holds.
KObjectPtr<KDisplay> g_display;
uint32_t g_displayGeneration{0};
const KObjectPtr<KDisplay> kNoDisplay;

const KObjectPtr<KDisplay> &cursor_display() noexcept {
  const uint32_t generation = topology_generation();
  if (generation != g_displayGeneration) {
    g_display = active_video_present_target();
    g_displayGeneration = generation;
  }
  if (!g_display || !g_display->surface || !g_display->isAttachedToDesktop)
    return kNoDisplay;
  return g_display;
}

uint32_t pixel_bytes(const KSurface &surface) noexcept {
  switch (surface.pixelFormat) {
    case PixelFormat::INDEX8: return 1;
    case PixelFormat::RGB15:
    case PixelFormat::RGB16: return 2;
    case PixelFormat::RGB24: return 3;
    case PixelFormat::ARGB32: return 4;
  }
  return 0;
}

Rect bounds_of(const KDisplay &display) noexcept {
  return {.left = 0, .top = 0, .right = static_cast<int32_t>(display.surface->width), .bottom = static_cast<int32_t>(display.surface->height)};
}

void present(const KObjectPtr<KDisplay> &display, const Rect &r) noexcept {
  const auto &adapter = display->adapter;
  if (!adapter || !adapter->Present)
    return;
  const KClipRect rect{.left = r.left, .top = r.top, .right = r.right, .bottom = r.bottom};
  adapter->Present(display->adapter, display->surface, &rect, 1);
}

// Restores the pixels under the cursor; presents them only when asked to.
void cursor_restore(bool presentNow) noexcept {
  const auto &surface = g_cursor.surface;
  const auto *r = &g_cursor.savedRect;
  if (g_cursor.adapterSaved) {
    // One FillRect per run of equal pixels in a row, not one per pixel.
    const int32_t width = r->right - r->left;
    uint32_t index = 0;
    for (int32_t y = r->top; y < r->bottom; ++y) {
      for (int32_t x = 0; x < width;) {
        const uint32_t color = g_cursor.nativeSaved[index + static_cast<uint32_t>(x)];
        int32_t end = x + 1;
        while (end < width && g_cursor.nativeSaved[index + static_cast<uint32_t>(end)] == color) ++end;
        (void) g_cursor.adapter->FillRect(g_cursor.adapter, surface, r->left + x, y, end - x, 1, color);
        x = end;
      }
      index += static_cast<uint32_t>(width);
    }
    g_cursor.drawn = false;
    if (presentNow && g_cursor.adapter->Present) {
      const KClipRect rect{.left = r->left, .top = r->top, .right = r->right, .bottom = r->bottom};
      g_cursor.adapter->Present(g_cursor.adapter, surface, &rect, 1);
    }
    return;
  }
  auto *base = surface->backing->directAddress.as_ptr<uint8_t>();
  const auto bytes = pixel_bytes(*surface);
  uint32_t index = 0;
  for (int32_t y = r->top; y < r->bottom; ++y)
    for (int32_t x = r->left; x < r->right; ++x)
      for (uint32_t b = 0; b < bytes; ++b)
        base[static_cast<size_t>(y) * static_cast<size_t>(surface->pitch) + static_cast<size_t>(x) * bytes + b] = g_cursor.saved[index++];
  g_cursor.drawn = false;
  if (!presentNow)
    return;
  const auto &display = cursor_display();
  if (display && display->surface == surface)
    present(display, *r);
}

// Draws the cursor; `extra` (restored pixels not yet presented) joins its present.
void cursor_draw(const Rect &extra) noexcept {
  const auto &display = cursor_display();
  if (!g_cursor.enabled || g_cursor.hidden || g_cursor.drawn || g_drawHold || !display) {
    if (display && !extra.Empty())
      present(display, extra);
    return;
  }
  const auto &surface = display->surface;
  const auto bytes = pixel_bytes(*surface);
  const Rect screen = bounds_of(*display);
  const auto &shape = g_cursor.shape;
  const int32_t originX = g_cursor.x - static_cast<int32_t>(shape.hotX);
  const int32_t originY = g_cursor.y - static_cast<int32_t>(shape.hotY);
  const auto r = Rect{.left = originX, .top = originY,
                      .right = originX + static_cast<int32_t>(shape.width),
                      .bottom = originY + static_cast<int32_t>(shape.height)}.Intersect(screen);
  const Rect damage = extra.Empty() ? r : r.Union(extra);
  if (r.Empty()) {
    if (!damage.Empty())
      present(display, damage);
    return;
  }
  g_cursor.adapterSaved = false;
  const auto &adapter = display->adapter;
  const bool packed = bytes && surface->backing && surface->backing->directAddress &&
                      surface->pitch > 0 &&
                      static_cast<uint64_t>(surface->pitch) >= static_cast<uint64_t>(surface->width) * bytes &&
                      static_cast<uint64_t>(surface->pitch) * surface->height <= surface->sizeInBytes;
  if (packed) {
    const auto *base = surface->backing->directAddress.as_ptr<uint8_t>();
    uint32_t index = 0;
    for (int32_t y = r.top; y < r.bottom; ++y)
      for (int32_t x = r.left; x < r.right; ++x)
        for (uint32_t b = 0; b < bytes; ++b)
          g_cursor.saved[index++] = base[static_cast<size_t>(y) * static_cast<size_t>(surface->pitch) + static_cast<size_t>(x) * bytes + b];
  } else {
    const auto bail = [&] {
      if (!extra.Empty())
        present(display, extra);
    };
    if (!adapter || !adapter->ReadPixel || !adapter->FillRect)
      return bail();
    uint32_t index = 0;
    for (int32_t y = r.top; y < r.bottom; ++y)
      for (int32_t x = r.left; x < r.right; ++x) {
        const auto pixel = adapter->ReadPixel(adapter, surface, x, y);
        if (!pixel)
          return bail();
        g_cursor.nativeSaved[index++] = *pixel;
      }
    g_cursor.adapterSaved = true;
  }
  g_cursor.surface = surface;
  g_cursor.adapter = adapter;
  g_cursor.savedRect = r;
  g_cursor.drawn = true;
  auto *base = packed ? surface->backing->directAddress.as_ptr<uint8_t>() : nullptr;
  for (int32_t y = r.top; y < r.bottom; ++y) {
    const uint32_t sy = static_cast<uint32_t>(y - originY);
    const uint32_t andRow = shape.andRows[sy];
    const uint32_t xorRow = shape.xorRows[sy];
    for (int32_t x = r.left; x < r.right;) {
      const uint32_t sx = static_cast<uint32_t>(x - originX);
      const uint32_t bit = 1u << (31 - sx);
      const bool andBit = (andRow & bit) != 0;
      const bool xorBit = (xorRow & bit) != 0;
      const uint32_t pixelType = andBit ? (xorBit ? 3u : 0u) : (xorBit ? 2u : 1u);
      int32_t end = x + 1;
      while (end < r.right) {
        const uint32_t nextBit = 1u << (31 - static_cast<uint32_t>(end - originX));
        const bool nextAnd = (andRow & nextBit) != 0;
        const bool nextXor = (xorRow & nextBit) != 0;
        const uint32_t nextType = nextAnd ? (nextXor ? 3u : 0u) : (nextXor ? 2u : 1u);
        if (nextType != pixelType)
          break;
        ++end;
      }
      if (pixelType == 1 || pixelType == 2 || (pixelType == 3 && !packed))
        (void) fill_rect_palette_index_locked(display, x, y, end - x, 1,
                                              pixelType == 2 ? 15u : 0u, FillMode::Auto);
      else if (pixelType == 3) {
        for (int32_t px = x; px < end; ++px) {
          const size_t offset = static_cast<size_t>(y) * static_cast<size_t>(surface->pitch) +
                                static_cast<size_t>(px) * bytes;
          for (uint32_t b = 0; b < bytes; ++b)
            base[offset + b] = static_cast<uint8_t>(~base[offset + b]);
        }
      }
      x = end;
    }
  }
  present(display, damage);
}

bool cursor_saved() noexcept {
  return g_cursor.drawn && g_cursor.surface && g_cursor.surface->backing;
}

void cursor_hide() noexcept {
  if (cursor_saved())
    cursor_restore(true);
}
}// namespace

void scene_lock() noexcept { g_sceneLock.lock(); }
void scene_unlock() noexcept { g_sceneLock.unlock(); }
bool scene_try_lock() noexcept { return g_sceneLock.try_lock(); }

void screen_draw_begin_locked() noexcept {
  cursor_hide();
  ++g_drawHold;
}

void screen_draw_end_locked() noexcept {
  if (g_drawHold)
    --g_drawHold;
  cursor_draw({});
}

ScreenRect cursor_exclude_locked(const KSurface *target, const ScreenRect &bounds) noexcept {
  if (!cursor_saved() || g_cursor.surface.get() != target || g_cursor.savedRect.Intersect(bounds).Empty())
    return {};
  const Rect restored = g_cursor.savedRect;
  cursor_restore(false);
  return restored;
}

void cursor_include_locked(const ScreenRect &restored) noexcept {
  if (restored.Empty())
    return;
  cursor_draw(restored);
}

void cursor_reset_locked() noexcept {
  g_display = nullptr;
  g_displayGeneration = 0;
  g_cursor.drawn = false;
  g_cursor.adapterSaved = false;
  g_cursor.surface = nullptr;
  g_cursor.adapter = nullptr;
  g_cursor.savedRect = {};
}

void SetCursorPosition(int32_t x, int32_t y) noexcept {
  SceneGuard scene;
  // One present covers both the old and the new cursor position.
  Rect restored{};
  if (cursor_saved()) {
    restored = g_cursor.savedRect;
    cursor_restore(false);
  }
  g_cursor.x = x;
  g_cursor.y = y;
  g_cursor.enabled = true;
  cursor_draw(restored);
}

void SetCursorShape(const CursorShape *shape) noexcept {
  SceneGuard scene;
  Rect restored{};
  if (cursor_saved()) {
    restored = g_cursor.savedRect;
    cursor_restore(false);
  }
  if (shape && shape->width >= 1 && shape->width <= 32 && shape->height >= 1 && shape->height <= 32 &&
      shape->hotX < shape->width && shape->hotY < shape->height)
    g_cursor.shape = *shape;
  else
    g_cursor.shape = kSystem7Cursor;
  cursor_draw(restored);
}

void SetCursorVisible(bool visible) noexcept {
  SceneGuard scene;
  if (g_cursor.hidden == !visible)
    return;
  g_cursor.hidden = !visible;
  if (g_cursor.hidden)
    cursor_hide();
  else
    cursor_draw({});
}

void BeginScreenDraw() noexcept {
  SceneGuard scene;
  screen_draw_begin_locked();
}

void EndScreenDraw() noexcept {
  SceneGuard scene;
  screen_draw_end_locked();
}

void PresentDisplay(const KObjectPtr<KDisplay> &display, kstd::span<const ScreenRect> rects) noexcept {
  SceneGuard scene;
  if (rects.empty() || !display || cursor_display().get() != display.get())
    return;
  const auto &adapter = display->adapter;
  uint32_t count = 0;
  for ([[maybe_unused]] const ScreenRect &rect: rects) ++count;
  if (adapter && adapter->Present)
    adapter->Present(display->adapter, display->surface, reinterpret_cast<const KClipRect *>(rects.data()), count);
  // Outside a screen draw the presented pixels are final: put the cursor back.
  cursor_draw({});
}

bool FillRectPaletteIndex(const KObjectPtr<KDisplay> &display, int32_t x, int32_t y, int32_t w,
                          int32_t h, uint32_t index, FillMode mode) noexcept {
  SceneGuard scene;
  if (!display || cursor_display().get() != display.get())
    return false;
  if (g_drawHold || mode == FillMode::Deferred)
    return fill_rect_palette_index_locked(display, x, y, w, h, index, mode);
  // Keep the cursor's saved pixels valid: lift it off the filled area. It
  // comes back with the caller's PresentDisplay, or now if nothing is pending.
  (void) cursor_exclude_locked(display->surface.get(), Rect{.left = x, .top = y, .right = x + w, .bottom = y + h});
  const bool pending = fill_rect_palette_index_locked(display, x, y, w, h, index, mode);
  if (!pending)
    cursor_draw({});
  return pending;
}

void RegisterDisplayChangedHandler(DisplayChangedFn handler) noexcept { g_displayChanged = handler; }

void notify_display_changed(const DisplayChange &change) noexcept {
  if (const auto handler = g_displayChanged)
    handler(change);
}

}// namespace kernel::gfx
