#pragma once

#include <kernel/gfx/palette.hpp>
#include <stdint.h>

namespace kernel::gfx {

// Palette indices, not COLORREF/Win32 BGR: the same 16 VGA colors used by USER.
// Default colors; a surface's own table is in KSurface::palette.
constexpr uint32_t Palette16Rgb(uint32_t index) {
  return KDefaultPalette().rgb[index & 15];
}

constexpr uint32_t RgbTo555(uint32_t rgb) {
  return ((rgb >> 9) & 0x7c00) | ((rgb >> 6) & 0x03e0) | ((rgb >> 3) & 0x001f);
}

constexpr uint32_t RgbTo565(uint32_t rgb) {
  return ((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x001f);
}

constexpr uint32_t RgbToPalette16(uint32_t rgb) {
  uint32_t best = 0;
  uint32_t distance = UINT32_MAX;
  for (uint32_t i = 0; i < 16; ++i) {
    const auto candidate = Palette16Rgb(i);
    const int32_t dr = static_cast<int32_t>((rgb >> 16) & 255) - static_cast<int32_t>((candidate >> 16) & 255);
    const int32_t dg = static_cast<int32_t>((rgb >> 8) & 255) - static_cast<int32_t>((candidate >> 8) & 255);
    const int32_t db = static_cast<int32_t>(rgb & 255) - static_cast<int32_t>(candidate & 255);
    const auto d = static_cast<uint32_t>(dr * dr + dg * dg + db * db);
    if (d < distance) {
      best = i;
      distance = d;
    }
  }
  return best;
}

// Index of the first `entries` entries of `palette` nearest to `rgb` (squared
// RGB distance); ties select the lowest index. An exact match stops the search.
constexpr uint32_t NearestPaletteIndex(const KPalette &palette, uint32_t rgb,
                                       uint32_t entries = KPalette::kSize) {
  const int32_t red = static_cast<int32_t>((rgb >> 16) & 255);
  const int32_t green = static_cast<int32_t>((rgb >> 8) & 255);
  const int32_t blue = static_cast<int32_t>(rgb & 255);
  uint32_t best = 0;
  uint32_t distance = UINT32_MAX;
  for (uint32_t i = 0; i < entries && distance; ++i) {
    const auto candidate = palette.rgb[i];
    const int32_t dr = red - static_cast<int32_t>((candidate >> 16) & 255);
    const int32_t dg = green - static_cast<int32_t>((candidate >> 8) & 255);
    const int32_t db = blue - static_cast<int32_t>(candidate & 255);
    const auto d = static_cast<uint32_t>(dr * dr + dg * dg + db * db);
    if (d < distance) {
      best = i;
      distance = d;
    }
  }
  return best;
}

// A DC draw color is a palette16 index (0..15, USER drawing) or, with this
// flag, a 0x00RRGGBB color (SDK COLORREF values). GFX maps both to a pixel of
// the target surface at draw time, so a changed system palette is used.
constexpr uint32_t kDrawColorRgb = 0x01000000u;

constexpr uint32_t DrawColorRgb(uint32_t color) {
  return (color & kDrawColorRgb) ? color & 0x00ffffffu : Palette16Rgb(color);
}

// True when INDEX8 pixels of `surface` index its own KSurface::palette: DIB
// sections and palette-device displays (planar 16-color VGA, packed 256-color).
// Plain indexed bitmaps hold palette16 indices instead.
// A template, so this header does not need the complete KSurface type.
template <typename Surface>
constexpr bool HasColorTable(const Surface &surface) {
  using Format = decltype(surface.pixelFormat);
  using Type = decltype(surface.type);
  if (surface.pixelFormat != Format::INDEX8) return false;
  if (surface.type == Type::Framebuffer) return surface.bpp == 4 || surface.bpp == 8;
  return surface.dibSection;
}

// Number of meaningful entries in the table of a HasColorTable surface.
template <typename Surface>
constexpr uint32_t ColorTableEntries(const Surface &surface) {
  using Type = decltype(surface.type);
  return surface.type == Type::Framebuffer && surface.bpp == 4 ? 16u : KPalette::kSize;
}

// Native pixel value of `rgb` on `surface`.
template <typename Surface>
constexpr uint32_t SurfaceRgbPixel(const Surface &surface, uint32_t rgb) {
  using Format = decltype(surface.pixelFormat);
  rgb &= 0x00ffffffu;
  switch (surface.pixelFormat) {
    case Format::INDEX8:
      if (!HasColorTable(surface)) return RgbToPalette16(rgb);
      return NearestPaletteIndex(surface.palette, rgb, ColorTableEntries(surface));
    case Format::RGB15: return RgbTo555(rgb);
    case Format::RGB16: return RgbTo565(rgb);
    case Format::RGB24: return rgb;
    case Format::ARGB32: return 0xff000000u | rgb;
  }
  return 0;
}

// Native pixel value of draw color `color` (see kDrawColorRgb) on `surface`.
template <typename Surface>
constexpr uint32_t SurfaceDrawColor(const Surface &surface, uint32_t color) {
  using Format = decltype(surface.pixelFormat);
  if (!(color & kDrawColorRgb) && surface.pixelFormat == Format::INDEX8) {
    const uint32_t index = color & 15;
    if (!HasColorTable(surface)) return index;
    if ((surface.palette.rgb[index] & 0x00ffffffu) == Palette16Rgb(index)) return index;
  }
  return SurfaceRgbPixel(surface, DrawColorRgb(color));
}

} // namespace kernel::gfx
