#pragma once

#include <stdint.h>

namespace kernel {

// A surface RGB table: 0x00RRGGBB per index; the high byte is not alpha.
// DIBs use all 256 entries. Entries 0..15 default to the palette16 colors
// used by USER drawing; drivers with a hardware CLUT program it from here.
struct KPalette {
  static constexpr uint32_t kSize = 256;
  uint32_t rgb[kSize];
};

// Default table: the 16 Windows 3.1 colors in IRGB order (0 black, 7 light
// gray, 8 dark gray, 15 white), the remaining entries black. These are the
// palette16 colors used by USER drawing.
constexpr KPalette KDefaultPalette() {
  KPalette palette{};
  constexpr uint32_t colors[16] = {
      0x000000, 0x000080, 0x008000, 0x008080,
      0x800000, 0x800080, 0x808000, 0xc0c0c0,
      0x808080, 0x0000ff, 0x00ff00, 0x00ffff,
      0xff0000, 0xff00ff, 0xffff00, 0xffffff};
  for (uint32_t i = 0; i < 16; ++i) palette.rgb[i] = colors[i];
  return palette;
}

// Win32 SetSystemPaletteUse values.
enum class SystemPaletteUse : uint32_t {
  Static      = 1,// 16 colors: all fixed; 256 colors: 20 fixed at 0..9, 246..255
  NoStatic    = 2,// Black (first) and white (last) fixed
  NoStatic256 = 3,// No fixed entries
};

// The 20 Win32 static colors of a 256-entry system palette: entries 0..9
// and 246..255. They include the 16 palette16 colors.
constexpr uint32_t kStaticColors256[20] = {
    0x000000, 0x800000, 0x008000, 0x808000, 0x000080,
    0x800080, 0x008080, 0xc0c0c0, 0xc0dcc0, 0xa6caf0,
    0xfffbf0, 0xa0a0a4, 0x808080, 0xff0000, 0x00ff00,
    0xffff00, 0x0000ff, 0xff00ff, 0x00ffff, 0xffffff};

// Default system palette of a palette device with `entries` (16 or 256)
// entries. 256 entries: the 20 static colors, a 6x6x6 color cube at
// 10..225 (channel levels are multiples of 51) and 20 grays at 226..245.
constexpr KPalette KDefaultSystemPalette(uint32_t entries) {
  if (entries != KPalette::kSize) return KDefaultPalette();
  KPalette palette{};
  for (uint32_t i = 0; i < 10; ++i) {
    palette.rgb[i] = kStaticColors256[i];
    palette.rgb[246 + i] = kStaticColors256[10 + i];
  }
  uint32_t index = 10;
  for (uint32_t r = 0; r < 6; ++r)
    for (uint32_t g = 0; g < 6; ++g)
      for (uint32_t b = 0; b < 6; ++b)
        palette.rgb[index++] = (r * 51) << 16 | (g * 51) << 8 | b * 51;
  for (uint32_t i = 1; i <= 20; ++i) {
    const uint32_t level = i * 12;
    palette.rgb[index++] = level << 16 | level << 8 | level;
  }
  return palette;
}

// Entries [first, end) of a system palette that a foreground palette can
// change under `use`.
struct SystemPaletteRange {
  uint32_t first;
  uint32_t end;
};

constexpr SystemPaletteRange FreeSystemPaletteRange(uint32_t entries, SystemPaletteUse use) {
  if (entries < 2) return {0, 0};
  switch (use) {
    case SystemPaletteUse::NoStatic256: return {0, entries};
    case SystemPaletteUse::NoStatic: return {1, entries - 1};
    case SystemPaletteUse::Static:
    default: return entries == KPalette::kSize ? SystemPaletteRange{10, 246} : SystemPaletteRange{0, 0};
  }
}

// Builds the system palette for a foreground logical palette, Win32 style.
// The table starts as the default system palette. Logical entries go, in
// order, into the free range. An entry equal to a fixed entry uses that entry
// and takes no free slot (Win32 collapse). Entries that do not fit are not
// loaded. Returns the number of logical entries that have a slot.
constexpr uint32_t BuildSystemPalette(uint32_t entries, SystemPaletteUse use, const uint32_t *logical,
                                      uint32_t count, KPalette &out) {
  out = KDefaultSystemPalette(entries);
  const auto range = FreeSystemPaletteRange(entries, use);
  uint32_t next = range.first;
  uint32_t mapped = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t rgb = logical[i] & 0x00ffffffu;
    bool fixed = false;
    for (uint32_t e = 0; e < entries && !fixed; ++e)
      fixed = (e < range.first || e >= range.end) && out.rgb[e] == rgb;
    if (fixed) {
      ++mapped;
    } else if (next < range.end) {
      out.rgb[next++] = rgb;
      ++mapped;
    }
  }
  return mapped;
}

} // namespace kernel
