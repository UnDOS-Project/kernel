#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.hpp>

#include <kernel/kobject/KMemoryBackingObject.hpp>
#include <kernel/kobject/KSurface.hpp>

namespace kernel::gfx {

inline size_t BytesPerPixel(PixelFormat format) {
  switch (format) {
    case PixelFormat::RGB24:
      return 3;
    case PixelFormat::ARGB32:
      return 4;
    case PixelFormat::RGB15:
    case PixelFormat::RGB16:
      return 2;
    case PixelFormat::INDEX8:
    default:
      return 1;
  }
}

// Kernel alias for the pixel data of `surface`, or nullptr if its backing is
// not CPU-addressable. A shared DIB alias can be populated on first access.
inline uint8_t *SoftwareSurfaceBase(const KSurface &surface) {
  if (!surface.backing || !surface.backing->directAddress) return nullptr;
  if (static_cast<uint32_t>(surface.pixelFormat) > static_cast<uint32_t>(PixelFormat::RGB16)) return nullptr;
  // A planar framebuffer (notably VGA mode12) is not INDEX8 packed storage.
  if (surface.type == SurfaceType::Framebuffer && !(surface.flags & SurfaceFlags::Linear)) return nullptr;
  const int64_t pitch = surface.pitch < 0 ? -static_cast<int64_t>(surface.pitch) : surface.pitch;
  if (pitch < static_cast<int64_t>(surface.width) * static_cast<int64_t>(BytesPerPixel(surface.pixelFormat))) return nullptr;
  const uint64_t required = static_cast<uint64_t>(pitch) * surface.height;
  if (required > surface.backing->size || required > PTRDIFF_MAX) return nullptr;
  auto *base = surface.backing->directAddress.as_ptr<uint8_t>();
  if (surface.pitch < 0)
    base += static_cast<ptrdiff_t>(surface.height - 1) * pitch;
  return base;
}

// Writes `count` pixels of native `value`, `bytes` bytes each, from `pixel`.
inline void FillPixels(uint8_t *pixel, uint32_t count, size_t bytes, uint32_t value) {
  switch (bytes) {
    case 1:
      kstd::memset(pixel, static_cast<int>(value & 0xffu), count);
      return;
    case 2:
      if (count && (reinterpret_cast<uintptr_t>(pixel) & 2)) {
        *reinterpret_cast<uint16_t *>(pixel) = static_cast<uint16_t>(value);
        pixel += 2;
        --count;
      }
      kstd::memset32(reinterpret_cast<uint32_t *>(pixel), (value & 0xffffu) * 0x10001u, count / 2);
      if (count & 1)
        *reinterpret_cast<uint16_t *>(pixel + (count & ~1u) * 2u) = static_cast<uint16_t>(value);
      return;
    case 4:
      kstd::memset32(reinterpret_cast<uint32_t *>(pixel), value, count);
      return;
    default:
      for (; count; --count) {
        for (size_t byte = 0; byte < bytes; ++byte) pixel[byte] = static_cast<uint8_t>(value >> (8 * byte));
        pixel += bytes;
      }
      return;
  }
}

}// namespace kernel::gfx
