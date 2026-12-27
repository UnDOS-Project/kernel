#pragma once

#include "face.hpp"
#include "glyph.hpp"
#include "raster.hpp"

#include "scaler.hpp"
#include <atomic.hpp>
#include <mutex.hpp>

namespace kernel::font {

struct RealizationTestAccess;

// Largest mask a realization produces. A larger glyph fails explicitly.
constexpr size_t MaxMaskBytes = 64 * 1024;
// Largest scratch a realization may allocate. Larger faces fail explicitly.
constexpr size_t MaxRealizationBytes = 1024 * 1024;
// Headroom above maxp's stack depth for fpgm, prep and glyph programs.
constexpr uint32_t StackHeadroom = 32;

enum class HintPolicy : uint8_t { Unhinted = 0,
                                  Hinted = 1 };

// Immutable monochrome glyph shared with drawing code. Row 0 is the top row.
// left/top are pixels from the pen origin with y growing upward.
// advance is whole pixels. An empty glyph keeps its advance.
struct GlyphMask final : RefCounted {
  int32_t left{0};
  int32_t top{0};
  uint32_t width{0};
  uint32_t height{0};
  uint32_t stride{0};
  int32_t advance{0};
  // At least one glyph program ran to completion for this mask.
  bool hinted{false};
  // Glyph programs that failed and were replaced by unhinted points.
  uint32_t fallbacks{0};
  kstd::vector<uint8_t> bits;
};

struct RealizationStats {
  // Successful nonempty bitmap rasterizations; empty masks are not counted.
  uint32_t renders{0};
  uint32_t fallbacks{0};
};

struct GlyphMeasurement {
  int32_t left{0};
  int32_t top{0};
  uint32_t width{0};
  uint32_t height{0};
  int32_t advance{0};
};

class RealizationBitmap {
  public:
  explicit RealizationBitmap(const Face &face) : face_(face) {}
  RealizationBitmap(const RealizationBitmap &) = delete;
  RealizationBitmap &operator=(const RealizationBitmap &) = delete;
  bool hinting() const { return false; }
  RealizationStats stats() const { return {.renders = renders_.load(), .fallbacks = 0}; }
  kstd::error_code lineMetrics(undos::font::PixelLineMetrics &metrics) const;
  kstd::error_code measure(uint32_t glyphId, GlyphMeasurement &measurement);
  kstd::expected<Ref<GlyphMask>, kstd::error_code> glyph(uint32_t glyphId);

  private:
  const Face &face_;
  kstd::atomic<uint32_t> renders_{0};
};

class RealizationTTF {
  public:
  RealizationTTF(const Face &face, uint32_t ppem, HintPolicy policy);
  RealizationTTF(const RealizationTTF &) = delete;
  RealizationTTF &operator=(const RealizationTTF &) = delete;
  bool hinting() const { return active_ && loader_.hinting(); }
  RealizationStats stats() const;
  bool buffers_ok() const;
  kstd::error_code prepared() const {
    if (!active_)
      return KernelError::InvalidState;
    return prepared_;
  }
  kstd::error_code lineMetrics(undos::font::PixelLineMetrics &metrics) const;
  kstd::error_code measure(uint32_t glyphId, GlyphMeasurement &measurement);
  kstd::expected<Ref<GlyphMask>, kstd::error_code> glyph(uint32_t glyphId);

  private:
  friend struct RealizationTestAccess;
  void wire_state();

  const Face &face_;
  uint32_t ppem_;
  HintPolicy policy_;
  const bool active_;
  kstd::atomic<uint32_t> renders_{0}, fallbacks_{0};
  kstd::vector<int32_t> cvt_, storage_, stack_;
  kstd::vector<uint8_t> written_, boundaries_;
  kstd::vector<vm::Function> functions_;
  kstd::vector<vm::InstructionDef> instructionDefs_;
  kstd::vector<vm::Point> twilightOriginal_, twilightCurrent_, original_, current_;
  kstd::vector<uint8_t> twilightTouched_, touched_, onCurve_, onCurveBackup_;
  kstd::vector<uint32_t> contourEnds_;
  // Post-prep snapshot (see glyph::Workspace::Snapshot).
  kstd::vector<int32_t> snapStorage_, snapCvt_;
  kstd::vector<uint8_t> snapWritten_, snapTwilightTouched_;
  kstd::vector<vm::Point> snapTwilightOriginal_, snapTwilightCurrent_;
  kstd::vector<raster::Edge> edges_;
  kstd::vector<raster::Crossing> crossings_;
  vm::State state_{};
  glyph::GlyphLoader loader_;
  kstd::error_code prepared_{};
};

// A face at one size and hinting policy. The selected implementation owns all
// mutable state. Construction may run font and prep programs, so create in
// preemptible context, never under USER's scene lock or a DC lock.
class Realization final : public RefCounted {
  public:
  // Errors: InvalidArgument, ResourceLimitExceeded, OutOfMemory, or a loader error.
  static kstd::expected<Ref<Realization>, kstd::error_code> create(const Ref<Face> &face, uint32_t ppem,
                                                                   HintPolicy policy);
  Realization(const Ref<Face> &face, uint32_t ppem, HintPolicy policy);

  const Ref<Face> &face() const { return face_; }
  uint32_t ppem() const { return ppem_; }
  HintPolicy policy() const { return policy_; }
  // True when font and prep programs ran and glyph programs may execute.
  bool hinting() const;
  RealizationStats stats() const;
  // Pixel line extents from the face's source metrics.
  kstd::error_code lineMetrics(undos::font::PixelLineMetrics &metrics) const;
  // Measures without allocating a mask or rasterizing.
  kstd::error_code measure(uint32_t glyphId, GlyphMeasurement &measurement);
  // Requests serialize mutable state. Failures do not roll back completed
  // loader state changes; empty glyphs return an advance-only mask.
  kstd::expected<Ref<GlyphMask>, kstd::error_code> glyph(uint32_t glyphId);

  private:
  friend struct RealizationTestAccess;
  enum class Format : uint8_t { Bitmap,
                                TTF };
  Ref<Face> face_;// Outlives both implementations and their borrowed resource bytes.
  const uint32_t ppem_;
  const HintPolicy policy_;
  const Format format_;
  Mutex mutex_;
  RealizationBitmap bitmap_;
  RealizationTTF ttf_;
};

}// namespace kernel::font
