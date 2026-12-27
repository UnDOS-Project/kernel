#include "realization.hpp"

namespace kernel::font {
namespace {
using undos::font::Section;

constexpr uint32_t HeaderAscentAt = 28;
constexpr uint32_t HeaderDescentAt = 32;
constexpr uint32_t HeaderLineGapAt = 36;

uint32_t point_capacity(const FaceLimits &limits) {
  const uint32_t points = limits.maxPoints > limits.maxCompositePoints ? limits.maxPoints : limits.maxCompositePoints;
  return points + glyph::PhantomPoints;
}

uint32_t stack_capacity(const FaceLimits &limits) { return limits.maxStackElements + StackHeadroom; }

size_t cvt_bytes(const Face &face) {
  return face.isBitmap() ? 0 : face.view().section(Section::Cvt).size;
}

// Scratch the realization allocates, used to reject oversized faces first.
size_t scratch_bytes(const Face &face) {
  if (face.isBitmap())
    return 0;
  const auto &limits = face.limits();
  const size_t points = point_capacity(limits);
  size_t total = points * (2 * sizeof(vm::Point) + 3 + sizeof(uint32_t));
  total += points * (raster::MaxCurveSegments * sizeof(raster::Edge) + sizeof(raster::Crossing));
  total += static_cast<size_t>(limits.maxTwilightPoints) * (2 * sizeof(vm::Point) + 1);
  total += static_cast<size_t>(limits.maxStorage) * (sizeof(int32_t) + 1);
  total += static_cast<size_t>(limits.maxFunctionDefs) * sizeof(vm::Function);
  total += static_cast<size_t>(limits.maxInstructionDefs) * sizeof(vm::InstructionDef);
  total += stack_capacity(limits) * sizeof(int32_t);
  total += face.maxProgramBytes() + size_t{1};
  total += cvt_bytes(face);
  // Post-prep snapshot of storage, CVT and twilight.
  total += static_cast<size_t>(limits.maxTwilightPoints) * (2 * sizeof(vm::Point) + 1);
  total += static_cast<size_t>(limits.maxStorage) * (sizeof(int32_t) + 1);
  total += cvt_bytes(face);
  return total;
}
}// namespace

kstd::expected<Ref<Realization>, kstd::error_code> Realization::create(const Ref<Face> &face, uint32_t ppem,
                                                                       HintPolicy policy) {
  if (!face || ppem < undos::font::MinPpem || ppem > undos::font::MaxPpem)
    return kstd::unexpected(KernelError::InvalidArgument);
  if (face->isBitmap() && ppem != face->bitmapPpem())
    return kstd::unexpected(KernelError::InvalidArgument);
  if (scratch_bytes(*face) > MaxRealizationBytes)
    return kstd::unexpected(KernelError::ResourceLimitExceeded);
  auto realization = make_ref<Realization>(face, ppem, policy);
  if (!realization)
    return kstd::unexpected(KernelError::OutOfMemory);
  if (realization->format_ == Format::TTF) {
    if (!realization->ttf_.buffers_ok())
      return kstd::unexpected(KernelError::OutOfMemory);
    if (const auto error = realization->ttf_.prepared(); error)
      return kstd::unexpected(error);
  }
  return realization;
}

RealizationTTF::RealizationTTF(const Face &face, uint32_t ppem, HintPolicy policy)
    : face_(face), ppem_(ppem), policy_(policy), active_(!face.isBitmap()),
      cvt_(active_ ? cvt_bytes(face) / sizeof(int32_t) : 0),
      storage_(active_ ? face.limits().maxStorage : 0), stack_(active_ ? stack_capacity(face.limits()) : 0),
      written_(active_ ? face.limits().maxStorage : 0), boundaries_(active_ ? face.maxProgramBytes() + size_t{1} : 0),
      functions_(active_ ? face.limits().maxFunctionDefs : 0), instructionDefs_(active_ ? face.limits().maxInstructionDefs : 0),
      twilightOriginal_(active_ ? face.limits().maxTwilightPoints : 0), twilightCurrent_(active_ ? face.limits().maxTwilightPoints : 0),
      original_(active_ ? point_capacity(face.limits()) : 0), current_(active_ ? point_capacity(face.limits()) : 0),
      twilightTouched_(active_ ? face.limits().maxTwilightPoints : 0), touched_(active_ ? point_capacity(face.limits()) : 0),
      onCurve_(active_ ? point_capacity(face.limits()) : 0), onCurveBackup_(active_ ? point_capacity(face.limits()) : 0),
      contourEnds_(active_ ? point_capacity(face.limits()) : 0),
      snapStorage_(active_ ? face.limits().maxStorage : 0), snapCvt_(active_ ? cvt_bytes(face) / sizeof(int32_t) : 0),
      snapWritten_(active_ ? face.limits().maxStorage : 0), snapTwilightTouched_(active_ ? face.limits().maxTwilightPoints : 0),
      snapTwilightOriginal_(active_ ? face.limits().maxTwilightPoints : 0), snapTwilightCurrent_(active_ ? face.limits().maxTwilightPoints : 0),
      edges_(active_ ? raster::edge_capacity(point_capacity(face.limits())) : 0), crossings_(edges_.size()),
      // The inert loader borrows only an empty view and empty buffers, never bitmap bytes.
      loader_(active_ ? face.view() : undos::font::ResourceView({}), state_,
              {.original = {original_.data(), original_.size()}, .current = {current_.data(), current_.size()}, .touched = {touched_.data(), touched_.size()}, .onCurve = {onCurve_.data(), onCurve_.size()}, .onCurveBackup = {onCurveBackup_.data(), onCurveBackup_.size()}, .contourEnds = {contourEnds_.data(), contourEnds_.size()}, .stack = {stack_.data(), stack_.size()}, .boundaries = {boundaries_.data(), boundaries_.size()}, .snapshot = {.storage = {snapStorage_.data(), snapStorage_.size()}, .storageWritten = {snapWritten_.data(), snapWritten_.size()}, .cvt = {snapCvt_.data(), snapCvt_.size()}, .twilightOriginal = {snapTwilightOriginal_.data(), snapTwilightOriginal_.size()}, .twilightCurrent = {snapTwilightCurrent_.data(), snapTwilightCurrent_.size()}, .twilightTouched = {snapTwilightTouched_.data(), snapTwilightTouched_.size()}}},
              active_ ? &face.fontProgram() : nullptr) {
  if (!active_ || !buffers_ok())
    return;
  wire_state();
  prepared_ = loader_.prepare(ppem_);
}

bool RealizationTTF::buffers_ok() const {
  if (!active_)
    return false;
  const auto &limits = face_.limits();
  const size_t points = point_capacity(limits);
  return cvt_.size() == cvt_bytes(face_) / sizeof(int32_t) &&
         storage_.size() == limits.maxStorage && written_.size() == limits.maxStorage &&
         stack_.size() == stack_capacity(limits) && boundaries_.size() == face_.maxProgramBytes() + size_t{1} &&
         functions_.size() == limits.maxFunctionDefs && instructionDefs_.size() == limits.maxInstructionDefs &&
         twilightOriginal_.size() == limits.maxTwilightPoints && twilightCurrent_.size() == limits.maxTwilightPoints &&
         twilightTouched_.size() == limits.maxTwilightPoints && original_.size() == points &&
         current_.size() == points && touched_.size() == points && onCurve_.size() == points &&
         onCurveBackup_.size() == points && contourEnds_.size() == points &&
         edges_.size() == raster::edge_capacity(points) && crossings_.size() == edges_.size() &&
         snapStorage_.size() == storage_.size() && snapWritten_.size() == written_.size() &&
         snapCvt_.size() == cvt_.size() && snapTwilightOriginal_.size() == twilightOriginal_.size() &&
         snapTwilightCurrent_.size() == twilightCurrent_.size() && snapTwilightTouched_.size() == twilightTouched_.size();
}

void RealizationTTF::wire_state() {
  state_.storage = {storage_.data(), storage_.size()};
  state_.storageWritten = {written_.data(), written_.size()};
  state_.cvt = {cvt_.data(), cvt_.size()};
  state_.functions = {functions_.data(), functions_.size()};
  state_.instructionDefs = {instructionDefs_.data(), instructionDefs_.size()};
  state_.twilight = {.original = {twilightOriginal_.data(), twilightOriginal_.size()},
                     .current = {twilightCurrent_.data(), twilightCurrent_.size()},
                     .touched = {twilightTouched_.data(), twilightTouched_.size()}};
}

RealizationStats RealizationTTF::stats() const {
  return {.renders = renders_.load(), .fallbacks = fallbacks_.load()};
}

kstd::error_code RealizationBitmap::lineMetrics(undos::font::PixelLineMetrics &metrics) const {
  if (!face_.isBitmap())
    return KernelError::InvalidState;
  const auto bitmap = face_.bitmapView();
  metrics.ascent = bitmap.ascent();
  metrics.descent = bitmap.descent();
  metrics.lineGap = bitmap.lineGap();
  metrics.height = metrics.ascent + metrics.descent + metrics.lineGap;
  return {};
}

kstd::error_code RealizationTTF::lineMetrics(undos::font::PixelLineMetrics &metrics) const {
  if (!active_)
    return KernelError::InvalidState;
  const auto *header = face_.view().bytes().data;
  const undos::font::SourceLineMetrics source{.ascent = undos::font::read_i32(header + HeaderAscentAt),
                                              .descent = undos::font::read_i32(header + HeaderDescentAt),
                                              .lineGap = undos::font::read_i32(header + HeaderLineGapAt)};
  if (undos::font::scale_line_metrics(source, ppem_, face_.unitsPerEm(), metrics) != undos::font::ScaleError::None)
    return KernelError::InvalidResource;
  return {};
}

kstd::error_code RealizationBitmap::measure(uint32_t glyphId, GlyphMeasurement &measurement) {
  if (!face_.isBitmap())
    return KernelError::InvalidState;
  if (glyphId >= face_.glyphCount())
    return KernelError::InvalidArgument;
  const auto glyph = face_.bitmapView().glyph(glyphId);
  measurement = {.left = glyph.left, .top = glyph.top, .width = glyph.width, .height = glyph.height, .advance = glyph.advance};
  return {};
}

kstd::error_code RealizationTTF::measure(uint32_t glyphId, GlyphMeasurement &measurement) {
  if (!active_)
    return KernelError::InvalidState;
  glyph::Outline outline;
  if (const auto error = loader_.load(glyphId, policy_ == HintPolicy::Hinted, outline); error)
    return error;
  raster::Bounds bounds;
  if (const auto error = raster::measure(outline, bounds); error)
    return error;
  const int64_t top = bounds.height
                          ? static_cast<int64_t>(bounds.bottom) + bounds.height - 1
                          : 0;
  if (top < INT32_MIN || top > INT32_MAX)
    return KernelError::OutOfRange;
  measurement = {.left = bounds.left,
                 .top = static_cast<int32_t>(top),
                 .width = bounds.width,
                 .height = bounds.height,
                 .advance = outline.advance / vm::Pixel};
  fallbacks_.fetch_add(outline.fallbacks);
  return {};
}

kstd::expected<Ref<GlyphMask>, kstd::error_code> RealizationBitmap::glyph(uint32_t glyphId) {
  if (!face_.isBitmap())
    return kstd::unexpected(KernelError::InvalidState);
  if (glyphId >= face_.glyphCount())
    return kstd::unexpected(KernelError::InvalidArgument);
  const auto source = face_.bitmapView().glyph(glyphId);
  if (source.mask.size > MaxMaskBytes)
    return kstd::unexpected(KernelError::ResourceLimitExceeded);
  auto mask = make_ref<GlyphMask>();
  if (!mask)
    return kstd::unexpected(KernelError::OutOfMemory);
  mask->left = source.left;
  mask->top = source.top;
  mask->width = source.width;
  mask->height = source.height;
  mask->stride = source.stride;
  mask->advance = source.advance;
  mask->bits.resize(source.mask.size);
  if (mask->bits.size() != source.mask.size)
    return kstd::unexpected(KernelError::OutOfMemory);
  for (size_t i = 0; i < source.mask.size; ++i) mask->bits[i] = source.mask.data[i];
  if (source.mask.size)
    renders_.fetch_add(1);
  return mask;
}

kstd::expected<Ref<GlyphMask>, kstd::error_code> RealizationTTF::glyph(uint32_t glyphId) {
  if (!active_)
    return kstd::unexpected(KernelError::InvalidState);
  glyph::Outline outline;
  if (const auto error = loader_.load(glyphId, policy_ == HintPolicy::Hinted, outline); error)
    return kstd::unexpected(error);
  raster::Bounds bounds;
  if (const auto error = raster::measure(outline, bounds); error)
    return kstd::unexpected(error);
  if (!bounds.width || !bounds.height) {
    auto mask = make_ref<GlyphMask>();
    if (!mask)
      return kstd::unexpected(KernelError::OutOfMemory);
    mask->advance = outline.advance / vm::Pixel;
    mask->hinted = outline.hinted;
    mask->fallbacks = outline.fallbacks;
    fallbacks_.fetch_add(outline.fallbacks);
    return mask;
  }
  const size_t bytes = raster::stride_for(bounds.width) * size_t{bounds.height};
  if (bytes > MaxMaskBytes)
    return kstd::unexpected(KernelError::ResourceLimitExceeded);
  auto mask = make_ref<GlyphMask>();
  if (!mask)
    return kstd::unexpected(KernelError::OutOfMemory);
  mask->bits.resize(bytes);
  if (mask->bits.size() != bytes)
    return kstd::unexpected(KernelError::OutOfMemory);
  raster::Bitmap bitmap;
  const raster::Workspace workspace{.edges = {edges_.data(), edges_.size()}, .crossings = {crossings_.data(), crossings_.size()}};
  if (const auto error = raster::render(outline, workspace, {mask->bits.data(), mask->bits.size()}, bitmap); error)
    return kstd::unexpected(error);
  mask->left = bitmap.left;
  mask->top = bitmap.top;
  mask->width = bitmap.width;
  mask->height = bitmap.height;
  mask->stride = bitmap.stride;
  mask->advance = outline.advance / vm::Pixel;
  mask->hinted = outline.hinted;
  mask->fallbacks = outline.fallbacks;
  renders_.fetch_add(1);
  fallbacks_.fetch_add(outline.fallbacks);
  return mask;
}

Realization::Realization(const Ref<Face> &face, uint32_t ppem, HintPolicy policy)
    : face_(face), ppem_(ppem), policy_(policy),
      format_(face->isBitmap() ? Format::Bitmap : Format::TTF),
      bitmap_(*face_), ttf_(*face_, ppem_, policy_) {}

bool Realization::hinting() const {
  return format_ == Format::Bitmap ? bitmap_.hinting() : ttf_.hinting();
}

RealizationStats Realization::stats() const {
  return format_ == Format::Bitmap ? bitmap_.stats() : ttf_.stats();
}

kstd::error_code Realization::lineMetrics(undos::font::PixelLineMetrics &metrics) const {
  return format_ == Format::Bitmap ? bitmap_.lineMetrics(metrics) : ttf_.lineMetrics(metrics);
}

kstd::error_code Realization::measure(uint32_t glyphId, GlyphMeasurement &measurement) {
  kstd::unique_lock lock(mutex_);
  return format_ == Format::Bitmap ? bitmap_.measure(glyphId, measurement)
                                   : ttf_.measure(glyphId, measurement);
}

kstd::expected<Ref<GlyphMask>, kstd::error_code> Realization::glyph(uint32_t glyphId) {
  kstd::unique_lock lock(mutex_);
  return format_ == Format::Bitmap ? bitmap_.glyph(glyphId) : ttf_.glyph(glyphId);
}

}// namespace kernel::font
