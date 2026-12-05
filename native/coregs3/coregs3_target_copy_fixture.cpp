// MIT License. Copyright (c) 2026 GT4Recomp contributors.
//
// TASK-090 C0 target copy: which atlas textures may be replaced by a CoreGS 2.0 target the frame drew, and the pixel
// the copy pass reads for each native texel (coregs3_target_copy.comp mirrors target_copy_source_pixel).

#include <cstdint>
#include <cstdio>

#include "../hw_gs/coregs3/hw_coregs3_post.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

}  // namespace

int main() {
  using gt4::hw::coregs3::TargetCopyRect;
  using gt4::hw::coregs3::target_copy_rect;
  using gt4::hw::coregs3::target_copy_source_pixel;

  // The High Speed Ring car reflection: TEX0 0x0000000620012BC0 is TBP0 0x2BC0, TBW 4, PSM CT32 (256x256).
  TargetCopyRect rect;
  expect(target_copy_rect(0x0000000620012BC0ull, 0, 0, 256, 256, rect), "the CT32 reflection is a candidate");
  expect(rect.bp == 0x2BC0u && rect.bw == 4u && rect.psm == 0u, "TBP0, TBW and PSM come from TEX0");
  expect(rect.width == 256u && rect.height == 256u && rect.x0 == 0u && rect.y0 == 0u, "the decode rectangle is kept");

  // A sub-rectangle keeps its origin (the atlas holds only the decoded region).
  expect(target_copy_rect(0x0000000620012BC0ull, 16, 32, 64, 32, rect) && rect.x0 == 16u && rect.y0 == 32u &&
             rect.width == 64u && rect.height == 32u,
         "a sub-rectangle keeps its origin and size");

  // Indexed and 16-bit textures are never candidates: their decode is not the raw stored word.
  expect(!target_copy_rect(0x0000000620012BC0ull | (0x13ull << 20), 0, 0, 64, 64, rect), "T8 is not a candidate");
  expect(!target_copy_rect(0x0000000620012BC0ull | (0x14ull << 20), 0, 0, 64, 64, rect), "T4 is not a candidate");
  expect(!target_copy_rect(0x0000000620012BC0ull | (0x02ull << 20), 0, 0, 64, 64, rect), "CT16 is not a candidate");
  expect(!target_copy_rect(0x0000000620012BC0ull | (0x01ull << 20), 0, 0, 64, 64, rect), "CT24 is not a candidate");
  expect(!target_copy_rect(0x0000000620012BC0ull, 0, 0, 0, 64, rect), "an empty rectangle is not a candidate");

  // Nearest at native centres: 1x reads the same pixel, 3x the centre of each 3x3 cell, clamped to the image.
  expect(target_copy_source_pixel(0, 1, 256) == 0u && target_copy_source_pixel(255, 1, 256) == 255u, "1x is identity");
  expect(target_copy_source_pixel(0, 3, 768) == 1u && target_copy_source_pixel(1, 3, 768) == 4u &&
             target_copy_source_pixel(255, 3, 768) == 766u,
         "3x reads each cell's centre");
  expect(target_copy_source_pixel(255, 3, 700) == 699u, "a smaller image clamps to its last pixel");

  if (failures != 0) return 1;
  std::printf("coregs3 target copy fixture: ok\n");
  return 0;
}
