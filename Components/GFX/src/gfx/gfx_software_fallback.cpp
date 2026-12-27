
#include "stdkrn.hpp"
#include "gfx/bitmap_font.hpp"
#include <gfx/detail/raster_helpers.hpp>
#include <gfx/detail/software_surface.hpp>

namespace {
using kernel::gfx::BytesPerPixel;

uint8_t *SurfaceBase(const kernel::KObjectPtr<kernel::KSurface> &surface) {
  return surface ? kernel::gfx::SoftwareSurfaceBase(*surface) : nullptr;
}

// True when both indexed surfaces give every index the same color.
bool SameIndexedRepresentation(const kernel::KSurface &src,
                               const kernel::KSurface &dst) {
  const bool srcTable = kernel::gfx::HasColorTable(src);
  if (srcTable != kernel::gfx::HasColorTable(dst)) return false;
  if (!srcTable) return true;
  // A 16-entry planar table cannot hold every index of a 256-entry table.
  const uint32_t entries = kernel::gfx::ColorTableEntries(src);
  if (entries != kernel::gfx::ColorTableEntries(dst)) return false;
  for (uint32_t i = 0; i < entries; ++i) {
    if ((src.palette.rgb[i] & 0x00ffffffu) !=
        (dst.palette.rgb[i] & 0x00ffffffu)) return false;
  }
  return true;
}

void StorePixel(uint8_t *pixel, size_t bytes, uint32_t value) {
  switch (bytes) {
    case 1:
      pixel[0] = static_cast<uint8_t>(value);
      break;
    case 2:
      *reinterpret_cast<uint16_t *>(pixel) = static_cast<uint16_t>(value);
      break;
    case 3:
      pixel[0] = static_cast<uint8_t>(value);
      pixel[1] = static_cast<uint8_t>(value >> 8);
      pixel[2] = static_cast<uint8_t>(value >> 16);
      break;
    default:
      *reinterpret_cast<uint32_t *>(pixel) = value;
      break;
  }
}

// Native pixel value of `rgb` in the destination format of `surface`.
uint32_t DestinationPixel(const kernel::KSurface &surface, uint32_t rgb) {
  return kernel::gfx::SurfaceRgbPixel(surface, rgb);
}

// Exact integer form of `origin + floor(offset * sourceLength / destinationLength)`
// that advances one destination pixel per Step().
struct StretchStep {
  uint32_t position;
  uint64_t remainder;
  uint32_t quotientStep;
  uint64_t remainderStep;
  uint64_t length;

  StretchStep(uint32_t origin, uint64_t offset, uint32_t sourceLength,
              uint32_t destinationLength)
      : position(static_cast<uint32_t>(
            origin + offset * sourceLength / destinationLength)),
        remainder(offset * sourceLength % destinationLength),
        quotientStep(sourceLength / destinationLength),
        remainderStep(sourceLength % destinationLength),
        length(destinationLength) {}

  void Step() {
    position += quotientStep;
    remainder += remainderStep;
    if (remainder >= length) {
      remainder -= length;
      ++position;
    }
  }
};

template <typename Store>
void StretchRow(uint8_t *dstPixel, size_t dstBytes, const uint8_t *srcRow,
                const uint32_t *columns, uint32_t count, const uint32_t *map,
                Store store) {
  for (uint32_t i = 0; i < count; ++i) {
    store(dstPixel, map[srcRow[columns[i]]]);
    dstPixel += dstBytes;
  }
}

}// namespace

UNDOS_KERNEL_API_DEF kstd::error_code KE_GFX_SoftwareFillRect(
    const kernel::KObjectPtr<kernel::KSurface> &dst,
    int x, int y, int w, int h,
    uint32_t colorIndex) noexcept {
  auto *base = SurfaceBase(dst);
  if (!base) {
    return kernel::KernelError::Unsupported;
  }
  if (w <= 0 || h <= 0) {
    return kernel::KernelError::InvalidSize;
  }

  int64_t right = static_cast<int64_t>(x) + w;
  int64_t bottom = static_cast<int64_t>(y) + h;
  if (right > dst->width) right = dst->width;
  if (bottom > dst->height) bottom = dst->height;
  const int64_t left = x < 0 ? 0 : x;
  const int64_t top = y < 0 ? 0 : y;
  if (right <= left || bottom <= top) return {};
  const size_t bytes = BytesPerPixel(dst->pixelFormat);
  for (int64_t row = top; row < bottom; ++row) {
    auto *pixel = base + static_cast<ptrdiff_t>(row) * dst->pitch +
                  static_cast<ptrdiff_t>(left) * static_cast<ptrdiff_t>(bytes);
    kernel::gfx::FillPixels(pixel, static_cast<uint32_t>(right - left), bytes, colorIndex);
  }
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_GFX_SoftwareDrawLine(
    const kernel::KObjectPtr<kernel::KSurface> &dst,
    int x0, int y0, int x1, int y1,
    uint32_t colorIndex) noexcept {
  auto *base = SurfaceBase(dst);
  if (!base) {
    return kernel::KernelError::Unsupported;
  }
  const size_t bytes = BytesPerPixel(dst->pixelFormat);
  const ptrdiff_t pitch = dst->pitch;
  return kernel::gfx::ForEachLinePixel(x0, y0, x1, y1, dst->width, dst->height,
      [&](int32_t x, int32_t y) {
        StorePixel(base + static_cast<ptrdiff_t>(y) * pitch + static_cast<ptrdiff_t>(x) * static_cast<ptrdiff_t>(bytes),
                   bytes, colorIndex);
      });
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_GFX_SoftwareBitBlt(
    const kernel::KObjectPtr<kernel::KSurface> &dst,
    int dstX, int dstY,
    const kernel::KObjectPtr<kernel::KSurface> &src,
    int srcX, int srcY,
    uint32_t width, uint32_t height,
    kernel::RasterOp rop) noexcept {
  if (rop != kernel::RasterOp::SRCCOPY) {
    // Only straight copy is implemented in the software fallback.
    return kernel::KernelError::Unsupported;
  }

  if (width == 0 || height == 0) {
    return {};
  }

  // 1. Resolve raw surface memory base pointers once
  uint8_t *dstBase = SurfaceBase(dst);
  const uint8_t *srcBase = SurfaceBase(src);

  if (!dstBase || !srcBase) {
    return kernel::KernelError::Unsupported;
  }

  kernel::gfx::BlitRect copy{.dstX = dstX, .dstY = dstY, .srcX = srcX, .srcY = srcY, .width = width, .height = height};
  if (!kernel::gfx::ClipBlit(copy, dst->width, dst->height, src->width, src->height)) return {};
  dstX = static_cast<int>(copy.dstX);
  dstY = static_cast<int>(copy.dstY);
  srcX = static_cast<int>(copy.srcX);
  srcY = static_cast<int>(copy.srcY);
  width = static_cast<uint32_t>(copy.width);
  height = static_cast<uint32_t>(copy.height);

  // 2. Cache invariant parameters locally
  const int32_t dstPitch = dst->pitch;
  const int32_t srcPitch = src->pitch;
  const kernel::PixelFormat dstFmt = dst->pixelFormat;
  const kernel::PixelFormat srcFmt = src->pixelFormat;
  const size_t dstBpp = BytesPerPixel(dstFmt);
  const size_t srcBpp = BytesPerPixel(srcFmt);
  // Indexed surfaces with a table (DIB, 8bpp display) read through it.
  const bool srcTable = kernel::gfx::HasColorTable(*src);
  const bool dstTable = kernel::gfx::HasColorTable(*dst);
  const bool sharedBacking = dst->backing == src->backing;
  if (sharedBacking && (dstPitch != srcPitch || dstFmt != srcFmt)) return kernel::KernelError::Unsupported;

  // Calculate starting byte offsets for the top-left of the blit region
  uint8_t *dstRow = dstBase + static_cast<ptrdiff_t>(dstY) * dstPitch +
                    static_cast<ptrdiff_t>(dstX) * static_cast<ptrdiff_t>(dstBpp);
  const uint8_t *srcRow = srcBase + static_cast<ptrdiff_t>(srcY) * srcPitch +
                          static_cast<ptrdiff_t>(srcX) * static_cast<ptrdiff_t>(srcBpp);

  // --------------------------------------------------------------------------
  // FAST PATH: Matching Pixel Formats (Direct Memory Copy)
  // --------------------------------------------------------------------------
  if (dstFmt == srcFmt &&
      (srcFmt != kernel::PixelFormat::INDEX8 ||
       SameIndexedRepresentation(*src, *dst))) {
    const size_t bytesPerRow = width * dstBpp;

    // Check if both source and destination rows are completely contiguous in
    // memory. A negative (bottom-up) pitch is never contiguous.
    if (dstPitch > 0 && srcPitch > 0 &&
        bytesPerRow == static_cast<size_t>(dstPitch) &&
        bytesPerRow == static_cast<size_t>(srcPitch)) {
      // Single bulk transfer for the entire region
      kstd::memmove(dstRow, srcRow, bytesPerRow * height);
      return {};
    }

    // Bottom-up logical traversal protects vertically overlapping rows.
    if (sharedBacking && dstY > srcY) {
      dstRow += static_cast<ptrdiff_t>(height - 1) * dstPitch;
      srcRow += static_cast<ptrdiff_t>(height - 1) * srcPitch;
      for (uint32_t row = 0; row < height; ++row) {
        kstd::memmove(dstRow, srcRow, bytesPerRow);
        dstRow -= dstPitch;
        srcRow -= srcPitch;
      }
      return {};
    }

    // Row-by-row memory copy, including horizontal overlap.
    for (uint32_t row = 0; row < height; ++row) {
      kstd::memmove(dstRow, srcRow, bytesPerRow);
      dstRow += dstPitch;
      srcRow += srcPitch;
    }
    return {};
  }

  // --------------------------------------------------------------------------
  // SLOW PATH: Format Conversion (Hoisted Branches)
  // --------------------------------------------------------------------------
  const bool backwards = sharedBacking &&
                         reinterpret_cast<uintptr_t>(dstRow) > reinterpret_cast<uintptr_t>(srcRow);
  const bool reverseRows = sharedBacking && (backwards == (dstPitch > 0));
  if (reverseRows) {
    dstRow += static_cast<ptrdiff_t>(height - 1) * dstPitch;
    srcRow += static_cast<ptrdiff_t>(height - 1) * srcPitch;
  }
  auto readRgb = [&](const uint8_t *pixel) {
    uint32_t rgb = 0;
    switch (srcFmt) {
      case kernel::PixelFormat::INDEX8:
        rgb = srcTable ? src->palette.rgb[pixel[0]] & 0x00ffffffu
                       : kernel::gfx::Palette16Rgb(pixel[0]);
        break;
      case kernel::PixelFormat::RGB24:
        rgb = static_cast<uint32_t>(pixel[0]) |
              (static_cast<uint32_t>(pixel[1]) << 8) |
              (static_cast<uint32_t>(pixel[2]) << 16);
        break;
      case kernel::PixelFormat::ARGB32:
        rgb = *reinterpret_cast<const uint32_t *>(pixel) & 0xffffffu;
        break;
      case kernel::PixelFormat::RGB15: {
        const uint32_t value = *reinterpret_cast<const uint16_t *>(pixel);
        const uint32_t r = (value >> 10) & 31;
        const uint32_t g = (value >> 5) & 31;
        const uint32_t b = value & 31;
        rgb = (((r << 3) | (r >> 2)) << 16) |
              (((g << 3) | (g >> 2)) << 8) | (b << 3) | (b >> 2);
        break;
      }
      case kernel::PixelFormat::RGB16: {
        const uint32_t value = *reinterpret_cast<const uint16_t *>(pixel);
        const uint32_t r = (value >> 11) & 31;
        const uint32_t g = (value >> 5) & 63;
        const uint32_t b = value & 31;
        rgb = (((r << 3) | (r >> 2)) << 16) |
              (((g << 2) | (g >> 4)) << 8) | (b << 3) | (b >> 2);
        break;
      }
    }
    return rgb;
  };
  // The nearest DIB entry is a search of 256 entries; runs of one color are common.
  uint32_t lastRgb = UINT32_MAX, lastNative = 0;
  auto toNative = [&](uint32_t rgb) {
    if (!dstTable) return DestinationPixel(*dst, rgb);
    if (rgb != lastRgb) {
      lastRgb = rgb;
      lastNative = kernel::gfx::NearestPaletteIndex(dst->palette, rgb, kernel::gfx::ColorTableEntries(*dst));
    }
    return lastNative;
  };
  // An indexed source has at most 256 values: each is converted once, on first use.
  const bool indexedSource = srcFmt == kernel::PixelFormat::INDEX8;
  uint32_t indexMap[256];
  uint32_t indexKnown[256 / 32]{};
  for (uint32_t row = 0; row < height; ++row) {
    const uint8_t *srcPixel = srcRow + (backwards ? (width - 1) * srcBpp : 0);
    uint8_t *dstPixel = dstRow + (backwards ? (width - 1) * dstBpp : 0);

    for (uint32_t col = 0; col < width; ++col) {
      uint32_t native;
      if (indexedSource) {
        const uint8_t index = srcPixel[0];
        if (!(indexKnown[index / 32] & (1u << (index % 32)))) {
          indexMap[index] = toNative(readRgb(srcPixel));
          indexKnown[index / 32] |= 1u << (index % 32);
        }
        native = indexMap[index];
      } else {
        native = toNative(readRgb(srcPixel));
      }
      StorePixel(dstPixel, dstBpp, native);

      if (col + 1 < width) {
        srcPixel += backwards ? -static_cast<ptrdiff_t>(srcBpp) : static_cast<ptrdiff_t>(srcBpp);
        dstPixel += backwards ? -static_cast<ptrdiff_t>(dstBpp) : static_cast<ptrdiff_t>(dstBpp);
      }
    }

    if (row + 1 < height) {
      dstRow += reverseRows ? -static_cast<ptrdiff_t>(dstPitch) : dstPitch;
      srcRow += reverseRows ? -static_cast<ptrdiff_t>(srcPitch) : srcPitch;
    }
  }

  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_GFX_SoftwareStretchBlt(
    const kernel::KObjectPtr<kernel::KSurface> &dst,
    int64_t dstX, int64_t dstY,
    uint32_t dstWidth, uint32_t dstHeight,
    const kernel::KObjectPtr<kernel::KSurface> &src,
    int srcX, int srcY,
    uint32_t srcWidth, uint32_t srcHeight,
    kernel::StretchBltMode mode,
    kernel::RasterOp rop,
    const kernel::KClipRect &clip) noexcept {
  if (mode != kernel::StretchBltMode::ColorOnColor ||
      rop != kernel::RasterOp::SRCCOPY)
    return kernel::KernelError::Unsupported;
  if (!dstWidth || !dstHeight || !srcWidth || !srcHeight ||
      dstX > INT64_MAX - static_cast<int64_t>(dstWidth) ||
      dstY > INT64_MAX - static_cast<int64_t>(dstHeight))
    return kernel::KernelError::InvalidSize;
  if (srcX < 0 || srcY < 0 ||
      static_cast<uint64_t>(srcX) + srcWidth > (src ? src->width : 0) ||
      static_cast<uint64_t>(srcY) + srcHeight > (src ? src->height : 0))
    return kernel::KernelError::InvalidArgument;
  if (!src || !src->dibSection ||
      src->type != kernel::SurfaceType::OffscreenBitmap || src->adapter ||
      src->pixelFormat != kernel::PixelFormat::INDEX8 ||
      !SurfaceBase(src) || !SurfaceBase(dst) ||
      src->width > INT32_MAX || src->height > INT32_MAX ||
      dst->width > INT32_MAX || dst->height > INT32_MAX)
    return kernel::KernelError::Unsupported;

  const int64_t left = clip.left > dstX ? clip.left : dstX;
  const int64_t top = clip.top > dstY ? clip.top : dstY;
  const int64_t dstRight = dstX + static_cast<int64_t>(dstWidth);
  const int64_t dstBottom = dstY + static_cast<int64_t>(dstHeight);
  const int64_t right = clip.right < dstRight ? clip.right : dstRight;
  const int64_t bottom = clip.bottom < dstBottom ? clip.bottom : dstBottom;
  const int64_t clippedLeft = left < 0 ? 0 : left;
  const int64_t clippedTop = top < 0 ? 0 : top;
  const int64_t clippedRight = right > dst->width ? dst->width : right;
  const int64_t clippedBottom = bottom > dst->height ? dst->height : bottom;
  if (clippedRight <= clippedLeft || clippedBottom <= clippedTop) return {};

  // A destination with the same table (a realized palette) keeps the indices.
  const bool identity = dst->pixelFormat == kernel::PixelFormat::INDEX8 &&
                        SameIndexedRepresentation(*src, *dst);
  uint32_t map[kernel::KPalette::kSize];
  for (uint32_t i = 0; i < kernel::KPalette::kSize; ++i)
    map[i] = identity ? i : DestinationPixel(*dst, src->palette.rgb[i] & 0x00ffffffu);

  const uint8_t *srcBase = SurfaceBase(src);
  uint8_t *dstBase = SurfaceBase(dst);
  const ptrdiff_t srcPitch = src->pitch;
  const ptrdiff_t dstPitch = dst->pitch;
  const size_t dstBytes = BytesPerPixel(dst->pixelFormat);
  const uint32_t count = static_cast<uint32_t>(clippedRight - clippedLeft);
  const uint32_t rows = static_cast<uint32_t>(clippedBottom - clippedTop);
  const StretchStep firstColumn(static_cast<uint32_t>(srcX),
                                static_cast<uint64_t>(clippedLeft - dstX),
                                srcWidth, dstWidth);
  const StretchStep firstRow(static_cast<uint32_t>(srcY),
                             static_cast<uint64_t>(clippedTop - dstY),
                             srcHeight, dstHeight);
  uint8_t *dstOrigin = dstBase + static_cast<ptrdiff_t>(clippedTop) * dstPitch +
                       static_cast<ptrdiff_t>(clippedLeft) *
                           static_cast<ptrdiff_t>(dstBytes);

  // Source columns of one strip, so the kernel stack use stays bounded.
  constexpr uint32_t kStripColumns = 256;
  uint32_t columns[kStripColumns];
  auto fillColumns = [&](StretchStep &column, uint32_t width) {
    for (uint32_t i = 0; i < width; ++i) {
      columns[i] = column.position;
      column.Step();
    }
  };
  auto drawStrip = [&](uint8_t *dstRow, StretchStep row, uint32_t rowCount,
                       uint32_t width) {
    const size_t stripBytes = static_cast<size_t>(width) * dstBytes;
    const uint8_t *previousDstRow = nullptr;
    uint32_t previousSourceY = 0;
    for (uint32_t i = 0; i < rowCount; ++i) {
      if (previousDstRow && row.position == previousSourceY) {
        kstd::memcpy(dstRow, previousDstRow, stripBytes);
      } else {
        previousDstRow = dstRow;
        previousSourceY = row.position;
        const uint8_t *srcRow =
            srcBase + static_cast<ptrdiff_t>(row.position) * srcPitch;
        switch (dstBytes) {
          case 1:
            StretchRow(dstRow, 1, srcRow, columns, width, map,
                       [](uint8_t *pixel, uint32_t value) {
                         pixel[0] = static_cast<uint8_t>(value);
                       });
            break;
          case 2:
            StretchRow(dstRow, 2, srcRow, columns, width, map,
                       [](uint8_t *pixel, uint32_t value) {
                         *reinterpret_cast<uint16_t *>(pixel) =
                             static_cast<uint16_t>(value);
                       });
            break;
          case 3:
            StretchRow(dstRow, 3, srcRow, columns, width, map,
                       [](uint8_t *pixel, uint32_t value) {
                         pixel[0] = static_cast<uint8_t>(value);
                         pixel[1] = static_cast<uint8_t>(value >> 8);
                         pixel[2] = static_cast<uint8_t>(value >> 16);
                       });
            break;
          default:
            StretchRow(dstRow, 4, srcRow, columns, width, map,
                       [](uint8_t *pixel, uint32_t value) {
                         *reinterpret_cast<uint32_t *>(pixel) = value;
                       });
            break;
        }
      }
      dstRow += dstPitch;
      row.Step();
    }
  };

  if (dst->backing != src->backing) {
    // Each strip covers all rows. A repeated source row is copied from the
    // previous destination row.
    StretchStep column = firstColumn;
    for (uint32_t start = 0; start < count; start += kStripColumns) {
      const uint32_t width =
          count - start < kStripColumns ? count - start : kStripColumns;
      fillColumns(column, width);
      drawStrip(dstOrigin + static_cast<ptrdiff_t>(start) *
                                static_cast<ptrdiff_t>(dstBytes),
                firstRow, rows, width);
    }
  } else {
    // The destination can change source pixels. Keep the row-major write
    // order, so each read sees the same pixels as a per-pixel loop.
    StretchStep row = firstRow;
    uint8_t *dstRow = dstOrigin;
    for (uint32_t y = 0; y < rows; ++y) {
      StretchStep column = firstColumn;
      for (uint32_t start = 0; start < count; start += kStripColumns) {
        const uint32_t width =
            count - start < kStripColumns ? count - start : kStripColumns;
        fillColumns(column, width);
        drawStrip(dstRow + static_cast<ptrdiff_t>(start) *
                               static_cast<ptrdiff_t>(dstBytes),
                  row, 1, width);
      }
      dstRow += dstPitch;
      row.Step();
    }
  }
  return {};
}
