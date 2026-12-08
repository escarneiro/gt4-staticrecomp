// SPDX-License-Identifier: MIT
//
// TASK-090 C0: the alpha a range's fragments can reach, and whether the GS alpha test can fail inside it. Copyright (c)
// 2026 GT4Recomp contributors. Written from the live car/world fragment stages' own arithmetic (coregs3_car.frag,
// coregs3_world.frag: MODULATE `(texel.a * vertex.a) >> 7` clamped to 255 when TEX0.TCC is set, the vertex alpha
// otherwise; the alpha test on the result), clean room (decision 0070).
//
// The present layer gives a range a depth pre-pass only when one of its fragments can be discarded after the early
// depth test (L5-COREGS3.md at git 1fbd6bf5, "depth pre-pass"). The span is conservative: bilinear weights and the
// interpolated vertex alpha stay inside their end points, and a texel the stage cannot fetch keeps the vertex colour,
// so that span is included too. An answer of "cannot fail" is therefore exact for every fragment of the range.

#pragma once

#include <algorithm>
#include <cstdint>

namespace gt4::coregs3 {

struct AlphaSpan {
  std::uint32_t min = 0;
  std::uint32_t max = 255;
};

// The fragment alpha span of one range: `textured` and `tcc` as the stage applies them, the texture's level-0 alpha
// span and the range's vertex alpha span (8-bit, as the stage converts them).
inline AlphaSpan modulate_alpha_span(bool textured, bool tcc, std::uint32_t texture_min, std::uint32_t texture_max,
                                     std::uint32_t vertex_min, std::uint32_t vertex_max) {
  if (!textured || !tcc) return {vertex_min, vertex_max};
  const std::uint32_t low = std::min(255u, (texture_min * vertex_min) >> 7);
  const std::uint32_t high = std::min(255u, (texture_max * vertex_max) >> 7);
  return {std::min(low, vertex_min), std::max(high, vertex_max)};
}

// Whether the alpha test TEST (ATE bit 0, ATST bits 1..3, AREF bits 4..11) can fail for some alpha in `span`. With
// ATE off it never fails.
inline bool alpha_test_can_fail(std::uint32_t test, AlphaSpan span) {
  if ((test & 1u) == 0) return false;
  const std::uint32_t atst = (test >> 1) & 7u;
  const std::uint32_t aref = (test >> 4) & 0xFFu;
  switch (atst) {
    case 0: return true;  // NEVER
    case 1: return false;  // ALWAYS
    case 2: return span.max >= aref;  // LESS: fails at alpha >= AREF
    case 3: return span.max > aref;  // LEQUAL
    case 4: return !(span.min == aref && span.max == aref);  // EQUAL
    case 5: return span.min < aref;  // GEQUAL
    case 6: return span.min <= aref;  // GREATER
    default: return span.min <= aref && aref <= span.max;  // NOTEQUAL
  }
}

}  // namespace gt4::coregs3
