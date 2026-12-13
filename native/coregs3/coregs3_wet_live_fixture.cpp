// MIT License. Copyright (c) 2026 GT4Recomp contributors.
//
// TASK-090 wet look (coregs3_wet_live.hpp): the composite CoreGS 2.0 notes from the measured batch (Cote d'Azur,
// VBlank 5000: 20 sprites over 640x448, 64x64 picture at 0x3A40), the refusals of anything else, the push block the
// present hands coregs3_wet.comp, the per-pixel GS arithmetic and the first post multiply's alpha.

#include <cstdint>
#include <cstdio>
#include <vector>

#include "coregs3_wet_live.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

using gt4::coregs3::wet_live::Composite;
using gt4::coregs3::wet_live::Refusal;
using gt4::coregs3::wet_live::SpriteVertex;

// The captured registers of the composite (CoreGS 2.0 batch trace): PRIM 0x15E (sprite, TME, ABE, FST), ALPHA 0x58,
// TEX0 0x0007600598007A40 (TBP0 0x3A40, TBW 1, CT32, TW = TH = 6, TCC 1, MODULATE), TEX1 0x60 (linear), FBMSK 0.
constexpr std::uint64_t kPrim = 0x15Eu;
constexpr std::uint64_t kAlpha = 0x58u;
constexpr std::uint64_t kTex0 = 0x0007600598007A40ull;
constexpr std::uint64_t kTex1 = 0x60u;

// The 20 captured sprites: x from -8 in steps of 512 (1/16 pixel), the last at 10232; y -8..7160; U at the captured
// rounding of x * 1032 / 10240 (0, 51, 103, 154, ...), V 0..1032; colour (64,64,64,128).
std::vector<SpriteVertex> monaco_sprites() {
  static const std::uint32_t u[21] = {0,   51,  103, 154, 206, 258, 309, 361, 412, 464, 516,
                                      567, 619, 670, 722, 774, 825, 877, 928, 980, 1032};
  std::vector<SpriteVertex> v;
  for (int sprite = 0; sprite < 20; ++sprite) {
    SpriteVertex a, b;
    a.x4 = sprite == 0 ? -8 : -8 + 512 * sprite;
    a.y4 = sprite == 0 ? -8 : -8;
    a.u = u[sprite];
    a.v = 0;
    b.x4 = -8 + 512 * (sprite + 1);
    b.y4 = 7160;
    b.u = u[sprite + 1];
    b.v = 1032;
    for (SpriteVertex *p : {&a, &b}) {
      p->r = p->g = p->b = 64;
      p->a = 128;
    }
    v.push_back(a);
    v.push_back(b);
  }
  return v;
}

}  // namespace

int main() {
  namespace wet = gt4::coregs3::wet_live;
  const std::vector<SpriteVertex> sprites = monaco_sprites();

  // The measured batch is a composite and carries its one linear map.
  expect(wet::is_candidate(kPrim, kAlpha), "the measured batch passes the pre-check");
  Composite c;
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0, kTex1, 0, 0, sprites.data(), sprites.size(), c) ==
             Refusal::none,
         "the measured batch is noted");
  expect(c.valid && c.sprites == 20u, "20 sprites");
  expect(c.x0 == -8 && c.x1 == 10232 && c.y0 == -8 && c.y1 == 7160, "the screen union");
  expect(c.u0 == 0 && c.u1 == 1032 && c.v0 == 0 && c.v1 == 1032, "the UV range");
  expect(c.rgba[0] == 64 && c.rgba[3] == 128, "the vertex colour");
  expect(c.texels.empty() && !c.after_alpha_known, "texels and the multiply's alpha are the caller's");

  // Every other batch is refused with its reason.
  expect(!wet::is_candidate(kPrim, 0x44u), "another blend fails the pre-check");
  expect(wet::composite_from_batch(0x15Bu, kAlpha, kTex0, kTex1, 0, 0, sprites.data(), sprites.size(), c) ==
             Refusal::not_sprite,
         "a triangle is not a composite");
  expect(wet::composite_from_batch(kPrim & ~0x100u, kAlpha, kTex0, kTex1, 0, 0, sprites.data(), sprites.size(), c) ==
             Refusal::not_uv,
         "STQ coordinates are refused");
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0 | (0x13ull << 20), kTex1, 0, 0, sprites.data(),
                                   sprites.size(), c) == Refusal::psm,
         "an indexed picture is refused");
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0, kTex1, 0, 0x00FFFFFFu, sprites.data(), sprites.size(), c) ==
             Refusal::fbmsk,
         "a masked write is refused");
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0 | (1ull << 35), kTex1, 0, 0, sprites.data(), sprites.size(),
                                   c) == Refusal::tfx,
         "DECAL is refused");
  std::vector<SpriteVertex> odd(sprites.begin(), sprites.end() - 1);
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0, kTex1, 0, 0, odd.data(), odd.size(), c) == Refusal::vertices,
         "an odd vertex count is refused");
  std::vector<SpriteVertex> tinted = sprites;
  tinted[7].g = 65;
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0, kTex1, 0, 0, tinted.data(), tinted.size(), c) ==
             Refusal::colour,
         "a varying colour is refused");
  std::vector<SpriteVertex> bent = sprites;
  bent[10].u += 40;
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0, kTex1, 0, 0, bent.data(), bent.size(), c) ==
             Refusal::mapping,
         "a sprite off the linear map is refused");
  expect(!c.valid, "a refusal leaves no composite");

  // The push block: sizes, colour, the TW/TH/linear/TCC word and the multiply's alpha.
  expect(wet::composite_from_batch(kPrim, kAlpha, kTex0, kTex1, 0, 0, sprites.data(), sprites.size(), c) ==
             Refusal::none,
         "noted again");
  wet::Push push = wet::composite_push(c, 1920, 1344, 640, 448, 3);
  expect((push.mode & 0xFFu) == 1u && ((push.mode >> 8) & 1u) == 0u, "composite mode, source alpha");
  expect(push.output_size == (1920u | (1344u << 16)) && push.native_size == (640u | (448u << 16)), "sizes");
  expect(push.colour == 0x80404040u, "colour bytes");
  expect((push.texture & 0xFu) == 6u && ((push.texture >> 4) & 0xFu) == 6u, "TW and TH");
  expect(((push.texture >> 8) & 1u) == 1u && ((push.texture >> 13) & 1u) == 1u, "linear and TCC");
  expect(push.scale == 3.0f, "the target's scale");
  c.after_alpha_known = true;
  c.after_alpha = 128;
  push = wet::composite_push(c, 640, 448, 640, 448, 1);
  expect(((push.mode >> 8) & 1u) == 1u && ((push.mode >> 16) & 0xFFu) == 128u, "the multiply's alpha");

  // The GS arithmetic: Cs = texel * 64 >> 7, Cd + (Cs * Ad >> 7), clamped; the alpha written.
  // A road pixel at 16 with Ad 0x40 and a texel of 120: Cs 60, 60 * 64 >> 7 = 30, 16 + 30 = 46.
  const std::uint32_t colour = 0x80404040u;
  std::uint32_t out = wet::composite_pixel(0x40101010u, 0x80787878u, colour, true);
  expect((out & 0xFFu) == 46u && ((out >> 8) & 0xFFu) == 46u && ((out >> 16) & 0xFFu) == 46u, "the added light");
  expect((out >> 24) == 0x80u, "the source alpha (texel 0x80 x vertex 0x80 >> 7)");
  // No mask: nothing added.
  out = wet::composite_pixel(0x00101010u, 0x80FFFFFFu, colour, true);
  expect((out & 0x00FFFFFFu) == 0x00101010u, "Ad 0 adds nothing");
  // Clamp at 255.
  out = wet::composite_pixel(0xFFF0F0F0u, 0x80FFFFFFu, colour, true);
  expect((out & 0xFFu) == 255u, "the clamp");
  // TCC 0 writes the vertex alpha; the multiply's alpha wins when noted.
  expect((wet::composite_pixel(0x40101010u, 0x11787878u, colour, false) >> 24) == 0x80u, "TCC 0: vertex alpha");
  expect((wet::composite_pixel(0x40101010u, 0x11787878u, colour, true, 0x55) >> 24) == 0x55u, "after alpha");

  // The first post multiply: untextured sprite, (Cd - 0) * FIX, FIX 127, unmasked.
  const std::uint64_t multiply = 0xA9u | (127ull << 32);
  expect(wet::is_post_multiply(0x146u, multiply, 0), "the FIX 127 multiply");
  expect(!wet::is_post_multiply(0x146u, 0xA9u | (255ull << 32), 0), "FIX 255 is the second multiply");
  expect(!wet::is_post_multiply(0x156u, multiply, 0), "a textured sprite is not the multiply");
  expect(!wet::is_post_multiply(0x146u, multiply, 0xFF000000u), "a masked write is not the multiply");

  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("coregs3_wet_live_fixture: ok\n");
  return 0;
}
