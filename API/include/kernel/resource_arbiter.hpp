
#pragma once

#include <kernel/kerror.hpp>
#include <kernel/resource.hpp>

// Allocation-agnostic reservation/conflict core. Everything here operates over
// already-built model objects and a caller-supplied node allocator, so the same
// logic is exercised by the hosted unit tests (array/stack nodes) and by the
// kernel resource manager (KE_Malloc'd nodes).
namespace kernel::resource {

// Inclusive-end overlap test: do [aStart,aEnd] and [bStart,bEnd] intersect?
constexpr bool RangesOverlap(uint32_t aStart, uint32_t aEnd, uint32_t bStart, uint32_t bEnd) {
  return aStart <= bEnd && bStart <= aEnd;
}

// Inclusive end of a [start,length] span (length 0 is treated as a single unit).
constexpr uint32_t SpanEnd(uint32_t start, uint32_t length) {
  return start + (length ? length - 1 : 0);
}

// ISA 10-bit decode: a device sees only address bits 9:0, so it repeats
// every 0x400 ports.
constexpr uint32_t kIsaAliasPeriod = 0x400;

// Do two ranges of `type` decode a common address? An exact overlap always
// does. For ports, when either side has kPortDecode10Bit and neither side has
// kPortPositiveDecode, the ranges also collide when they overlap modulo
// 0x400 (an ISA alias). Symmetric in its two sides.
constexpr bool RangesCollide(ResourceType type, uint32_t aStart, uint32_t aEnd, uint16_t aFlags,
                             uint32_t bStart, uint32_t bEnd, uint16_t bFlags) {
  if (RangesOverlap(aStart, aEnd, bStart, bEnd)) return true;
  if (type != ResourceType::Port) return false;
  const uint16_t both = aFlags | bFlags;
  if (!(both & resource_flags::kPortDecode10Bit) || (both & resource_flags::kPortPositiveDecode)) return false;
  if (aEnd - aStart >= kIsaAliasPeriod - 1 || bEnd - bStart >= kIsaAliasPeriod - 1) return true;
  const uint32_t aLo = aStart % kIsaAliasPeriod;
  const uint32_t aHi = aLo + (aEnd - aStart);
  const uint32_t bLo = bStart % kIsaAliasPeriod;
  const uint32_t bHi = bLo + (bEnd - bStart);
  return RangesOverlap(aLo, aHi, bLo, bHi) ||
         RangesOverlap(aLo, aHi, bLo + kIsaAliasPeriod, bHi + kIsaAliasPeriod) ||
         RangesOverlap(aLo + kIsaAliasPeriod, aHi + kIsaAliasPeriod, bLo, bHi);
}

// A requirement conflicts with the reserved set when some already-reserved
// descriptor has the same ResourceType, a colliding range (RangesCollide), and
// the two are not both Shared. `reserved` is any range-for-iterable of
// descriptor-like items exposing `type`, `share`, `flags`, `start`, and
// `length`.
template<typename Reserved>
bool ConflictsWithReserved(const IoResourceDescriptor *desc, const Reserved &reserved) {
  const uint32_t descEnd = SpanEnd(desc->start, desc->length);
  for (const auto &r: reserved) {
    if (r->type != desc->type) continue;
    if (!RangesCollide(desc->type, desc->start, descEnd, desc->flags, r->start, SpanEnd(r->start, r->length), r->flags)) continue;
    const bool bothShared = desc->share == ResourceShare::Shared && r->share == ResourceShare::Shared;
    if (!bothShared) return true;
  }
  return false;
}

// Round `value` up to a multiple of `alignment` (a power of two; 0 is treated
// as 1). Returns false on 32-bit overflow.
constexpr bool AlignUp(uint32_t value, uint32_t alignment, uint32_t &out) {
  if (alignment <= 1) {
    out = value;
    return true;
  }
  const uint32_t mask = alignment - 1;
  if (value > 0xFFFFFFFFu - mask) return false;
  out = (value + mask) & ~mask;
  return true;
}

// Does [start, start+length) with `flags` collide with any entry of `list`
// (same rules as ConflictsWithReserved)? On a collision `blockEnd` is the
// inclusive end of the colliding entry for an exact overlap, or `start` for an
// alias-only collision (the search then steps by one alignment unit).
template<typename List>
bool FindCollision(ResourceType type, ResourceShare share, uint16_t flags, uint32_t start, uint32_t length, const List &list, uint32_t &blockEnd) {
  const uint32_t end = SpanEnd(start, length);
  for (const auto &r: list) {
    if (r->type != type) continue;
    const uint32_t rEnd = SpanEnd(r->start, r->length);
    if (!RangesCollide(type, start, end, flags, r->start, rEnd, r->flags)) continue;
    if (share == ResourceShare::Shared && r->share == ResourceShare::Shared) continue;
    blockEnd = RangesOverlap(start, end, r->start, rEnd) ? rEnd : start;
    return true;
  }
  return false;
}

// Search `desc`'s window for a free start value. Candidates go from
// AlignUp(start) to end - length + 1, stepping by alignment; a collision jumps
// past the colliding grant. Fixed descriptors (or a window narrower than the
// length) have exactly one candidate: `start`. `picked` holds values already
// chosen in the same alternative. Overflow safe.
template<typename Reserved, typename Picked>
bool FindFree(const IoResourceDescriptor *desc, const Reserved &reserved, const Picked &picked, uint32_t &out) {
  const uint32_t length = desc->length ? desc->length : 1;
  uint32_t blockEnd = 0;
  const bool single = desc->option == ResourceOption::Fixed || desc->end < desc->start || desc->end - desc->start < length - 1;
  if (single) {
    if (FindCollision(desc->type, desc->share, desc->flags, desc->start, length, reserved, blockEnd)) return false;
    if (FindCollision(desc->type, desc->share, desc->flags, desc->start, length, picked, blockEnd)) return false;
    out = desc->start;
    return true;
  }
  const uint32_t last = desc->end - (length - 1);
  uint32_t candidate = 0;
  if (!AlignUp(desc->start, desc->alignment, candidate)) return false;
  while (candidate <= last) {
    if (!FindCollision(desc->type, desc->share, desc->flags, candidate, length, reserved, blockEnd) &&
        !FindCollision(desc->type, desc->share, desc->flags, candidate, length, picked, blockEnd)) {
      out = candidate;
      return true;
    }
    if (blockEnd == 0xFFFFFFFFu) return false;
    uint32_t next = 0;
    if (!AlignUp(blockEnd + 1, desc->alignment, next)) return false;
    if (next <= candidate) return false;
    candidate = next;
  }
  return false;
}

// Assign every requirement of a single alternative. A Preferred or Fixed
// descriptor starts a new requirement (choice group); the Alternative
// descriptors that follow it are other ways to satisfy it, tried in order.
// Picked values are emitted into `out` via `alloc` (returns
// CmPartialResourceDescriptor* or nullptr) and also act as reserved for the
// following groups. On failure every node emitted by this call is unlinked
// from `out` and handed to `release`, and ResourceConflict or OutOfMemory is
// returned.
template<typename Reserved, typename Allocator, typename Releaser>
kstd::error_code TryAssignAlternative(const IoResourceList &alt, const Reserved &reserved, CmResourceList &out, Allocator alloc, Releaser release) {
  common::DoubleList<CmPartialResourceDescriptor> picked;
  kstd::error_code status = KernelError::Success;

  auto it = alt.descriptors.begin();
  while (it != alt.descriptors.end() && !status) {
    // One choice group: [it, groupEnd).
    auto groupEnd = it;
    ++groupEnd;
    while (groupEnd != alt.descriptors.end() && (*groupEnd)->option == ResourceOption::Alternative) ++groupEnd;

    bool found = false;
    for (auto g = it; g != groupEnd && !found; ++g) {
      const IoResourceDescriptor *desc = *g;
      uint32_t value = 0;
      if (!FindFree(desc, reserved, picked, value)) continue;
      CmPartialResourceDescriptor *node = alloc();
      if (!node) {
        status = KernelError::OutOfMemory;
        break;
      }
      node->type = desc->type;
      node->share = desc->share;
      node->flags = desc->flags;
      node->start = value;
      node->translatedStart = value;
      node->length = desc->length ? desc->length : 1;
      picked.push_back(node);
      found = true;
    }
    if (!status && !found) status = KernelError::ResourceConflict;
    it = groupEnd;
  }

  while (!picked.empty()) {
    CmPartialResourceDescriptor *node = &picked.front();
    picked.pop_front();
    if (status) release(node);
    else out.descriptors.push_back(node);
  }
  return status;
}

// Compatibility wrapper: same as TryAssignAlternative, with nodes of a failed
// attempt simply unlinked (callers own the allocator's storage).
template<typename Reserved, typename Allocator>
kstd::error_code TryReserveAlternative(const IoResourceList &alt, const Reserved &reserved, CmResourceList &out, Allocator alloc) {
  return TryAssignAlternative(alt, reserved, out, alloc, [](CmPartialResourceDescriptor *) {});
}

}// namespace kernel::resource
