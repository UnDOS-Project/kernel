// Foreground system palette (Win32 rules). GFX owns the hardware table; USER
// decides which logical palette it shows: the one realized by the active root
// window. Docs/Graphics.md "System palette".
#include <kernel/gfx/palette.hpp>
#include <kernel/gfx/screen.hpp>
#include <kernel/user/user.hpp>
#include <kernel/user/window_message.hpp>

namespace kernel::user {
namespace {
// One logical palette per root window. Realizing from a child window stores
// the palette of its root; the last realize wins.
struct PaletteRecord {
  uint32_t hwnd{0};
  uint32_t count{0};
  uint32_t rgb[KPalette::kSize]{};
};

constexpr uint32_t kMaxPaletteRecords = 16;
PaletteRecord g_records[kMaxPaletteRecords];

SystemPaletteUse g_use{SystemPaletteUse::Static};
// Root window that set a non-static use. Static comes back when it loses the
// foreground (UnDOS deviation: Win32 keeps the use until the caller resets it).
uint32_t g_useHwnd{0};
// Use of the table now in the display: chrome draws with static colors only.
SystemPaletteUse g_loadedUse{SystemPaletteUse::Static};

PaletteRecord *find_record(uint32_t hwnd) noexcept {
  for (auto &record: g_records)
    if (record.hwnd == hwnd) return &record;
  return nullptr;
}

KWindowObject *root_of(KWindowObject &window) noexcept {
  auto *w = &window;
  while (w->parent)
    if (auto *parent = lookup_locked(w->parent)) w = parent;
    else break;
  return w;
}

kstd::expected<KWindowObject *, kstd::error_code> owned_root_locked(KProcessObject &caller, uint32_t hwnd) noexcept {
  auto *window = lookup_locked(hwnd);
  if (!window) return kstd::unexpected(KernelError::InvalidHandle);
  if (window->process != &caller) return kstd::unexpected(KernelError::AccessDenied);
  return root_of(*window);
}

// Returns the number of logical entries the foreground table maps.
uint32_t load_foreground_locked() noexcept {
  const auto *active = active_window_locked();
  if (g_useHwnd && (!active || active->hwnd != g_useHwnd)) {
    g_use = SystemPaletteUse::Static;
    g_useHwnd = 0;
  }
  const uint32_t entries = gfx::SystemPaletteEntries();
  if (!entries) return 0;
  const auto *record = active ? find_record(active->hwnd) : nullptr;
  KPalette table{};
  const uint32_t mapped = BuildSystemPalette(entries, g_use, record ? record->rgb : nullptr,
                                             record ? record->count : 0, table);
  if (!gfx::LoadSystemPalette(table)) return mapped;
  // Pixels on the screen keep their indices. Win32: windows repaint when they
  // get PaletteChanged. Frames and the desktop use static colors only, so the
  // screen repaints only when the statics move (another use).
  const uint32_t cause = active ? active->hwnd : 0;
  for (auto *w = topmost_locked(); w; w = w->below)
    if (!w->parent && w->queue) (void) post_locked(*w->queue, w->hwnd, kMsgPaletteChanged, cause, 0);
  if (g_loadedUse != g_use) expose_locked(screen_rect());
  g_loadedUse = g_use;
  return mapped;
}
}// namespace

void apply_foreground_palette_locked() noexcept { (void) load_foreground_locked(); }

void palette_window_destroyed_locked(const KWindowObject &window) noexcept {
  if (auto *record = find_record(window.hwnd)) *record = {};
  if (g_useHwnd == window.hwnd) g_useHwnd = 0;
}

kstd::expected<uint32_t, kstd::error_code> realize_palette(KProcessObject &caller, uint32_t hwnd, const uint32_t *colors,
                                                           size_t count, bool background) noexcept {
  if (count > KPalette::kSize || (count && !colors)) return kstd::unexpected(KernelError::InvalidArgument);
  Guard guard;
  const auto root = owned_root_locked(caller, hwnd);
  if (!root) return kstd::unexpected(root.error());
  auto *record = find_record((*root)->hwnd);
  if (!record) record = find_record(0);
  if (!record) return kstd::unexpected(KernelError::ResourceLimitExceeded);
  record->hwnd = (*root)->hwnd;
  record->count = static_cast<uint32_t>(count);
  for (uint32_t i = 0; i < record->count; ++i) record->rgb[i] = colors[i] & 0x00ffffffu;
  // A background realize changes no system entry; draws use the nearest one.
  if (background || active_window_locked() != *root) return 0u;
  return load_foreground_locked();
}

kstd::expected<uint32_t, kstd::error_code> set_system_palette_use(KProcessObject &caller, uint32_t hwnd,
                                                                  uint32_t use) noexcept {
  if (use < static_cast<uint32_t>(SystemPaletteUse::Static) || use > static_cast<uint32_t>(SystemPaletteUse::NoStatic256))
    return kstd::unexpected(KernelError::InvalidArgument);
  Guard guard;
  const auto root = owned_root_locked(caller, hwnd);
  if (!root) return kstd::unexpected(root.error());
  if (!gfx::SystemPaletteEntries()) return kstd::unexpected(KernelError::Unsupported);
  if (active_window_locked() != *root) return kstd::unexpected(KernelError::AccessDenied);
  const auto previous = static_cast<uint32_t>(g_use);
  g_use = static_cast<SystemPaletteUse>(use);
  g_useHwnd = g_use == SystemPaletteUse::Static ? 0 : (*root)->hwnd;
  (void) load_foreground_locked();
  return previous;
}

uint32_t get_system_palette_use() noexcept {
  Guard guard;
  return static_cast<uint32_t>(g_use);
}
}// namespace kernel::user
