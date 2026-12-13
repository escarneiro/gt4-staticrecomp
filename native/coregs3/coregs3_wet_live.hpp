// TASK-090 CoreGS 3.0: the live wet-look reflection (the darker asphalt on every course).
//
// After the course, GT4 draws its wet-road look in three steps (CoreGS 2.0 frame trace, Cote d'Azur VBlank 5000 and
// the offline S2 census of coregs3_wet_composite.hpp):
//   1. a full-screen clear of the frame's alpha (FBMSK 0x00FFFFFF, alpha 0);
//   2. the reflection pass's main-view items (PassId 7), drawn with FBMSK 0x00FFFFFF: they write only the alpha, the
//      per-pixel strength of the reflection;
//   3. one PATH2 batch of full-screen sprites that samples a small sky picture the GS rendered this frame (CT32, 64x64
//      at 0x3A40 on Cote d'Azur, 128x128 at 0x3140 on the S2 capture), MODULATE with a constant vertex colour
//      (64,64,64,128), linear filtering, blended `(Cs - 0) * Ad + Cd`: the picture added to the frame in proportion to
//      the alpha written by step 2.
// The two full-screen multiplies of the post chain (FIX 127, FIX 255) follow, so the added light is doubled with the
// rest of the 3D. The first follows the composite at once and writes the alpha lane too (FBMSK 0): every pixel then
// holds its vertex alpha (128 on Cote d'Azur), which the cars drawn next test (the reflection's DATE). The present runs
// the multiplies after the cars, so the composite leaves that alpha itself (Composite::after_alpha).
//
// The live present draws steps 1 and 2 itself (its world). Step 3 is a PATH2 batch the present does not capture, so
// CoreGS 2.0, which sees every GS batch, notes its parameters here (composite_from_batch) and the present applies them
// to its own image with CoreGS 2.0's live render target as the sampled picture. Only the measured signature is noted;
// anything else is refused with a reason, never approximated. Clean room (decision 0070).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gt4::coregs3::wet_live {

// One sprite vertex as CoreGS 2.0 holds it: the screen position in 1/16 pixel with the XYOFFSET removed, the UV in
// 1/16 texel (PRIM.FST) and the vertex colour.
struct SpriteVertex {
  std::int32_t x4 = 0, y4 = 0;
  std::uint32_t u = 0, v = 0;
  std::uint8_t r = 0, g = 0, b = 0, a = 0;
};

// The noted composite: everything the present needs to apply step 3 to its own image.
struct Composite {
  bool valid = false;
  std::uint64_t tex0 = 0;   // TEX0: the sampled picture (TBP0, TBW, PSM CT32, TW, TH, TCC, TFX)
  std::uint64_t tex1 = 0;   // TEX1: MMAG/MMIN (linear or nearest)
  std::uint64_t clamp = 0;  // CLAMP: WMS/WMT and the region
  std::uint8_t rgba[4] = {0, 0, 0, 0};  // the constant vertex colour
  // The sprites' union in screen 1/16 pixels (XYOFFSET removed) and the UV range it maps to, in 1/16 texels. Every
  // sprite of the batch lies on this one linear map (checked), so the batch is a single screen-to-texture scale.
  std::int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  std::int32_t u0 = 0, v0 = 0, u1 = 0, v1 = 0;
  std::uint32_t sprites = 0;
  // The picture's texels when the batch samples GS memory rather than a target the GS drew (Tokyo R246: an uploaded
  // 64x64 at 0x3580): the CT32 words, row-major from (0, 0), 2^TW x 2^TH. Empty for a rendered picture, which the present
  // takes from CoreGS 2.0's live target.
  std::vector<std::uint32_t> texels;
  // The alpha the first post multiply (is_post_multiply, FIX 127) writes over the frame right after the composite.
  bool after_alpha_known = false;
  std::uint8_t after_alpha = 0;
};
// The largest picture the present holds for a GS-memory composite (TW, TH up to 8).
constexpr std::uint32_t kMaxPictureLog2 = 8;

enum class Refusal : std::uint32_t {
  none = 0,
  not_sprite,    // PRIM is not a sprite, or not textured, or not blended
  not_uv,        // PRIM.FST off: STQ coordinates (the measured batch uses UV)
  equation,      // ALPHA is not (Cs - 0) * Ad + Cd
  psm,           // the sampled picture is not CT32
  fbmsk,         // FRAME.FBMSK is not 0 (the measured batch writes colour and alpha)
  tfx,           // TEX0.TFX is not MODULATE
  vertices,      // not latch/draw pairs, or no vertices
  colour,        // the vertex colour is not constant
  mapping,       // a sprite is off the batch's single linear screen-to-UV map
  count
};

inline const char *refusal_name(Refusal refusal) noexcept {
  switch (refusal) {
  case Refusal::none: return "none";
  case Refusal::not_sprite: return "not_sprite";
  case Refusal::not_uv: return "not_uv";
  case Refusal::equation: return "equation";
  case Refusal::psm: return "psm";
  case Refusal::fbmsk: return "fbmsk";
  case Refusal::tfx: return "tfx";
  case Refusal::vertices: return "vertices";
  case Refusal::colour: return "colour";
  case Refusal::mapping: return "mapping";
  default: return "other";
  }
}

// The cheap pre-check CoreGS 2.0 runs on every batch: a textured, blended sprite whose ALPHA is (Cs - 0) * Ad + Cd
// (A = 0, B = 2, C = 1, D = 1: 0x58 in the low byte). Only a batch that passes is examined by composite_from_batch.
inline bool is_candidate(std::uint64_t prim, std::uint64_t alpha) noexcept {
  const bool sprite = (prim & 7u) == 6u;
  const bool textured = ((prim >> 4) & 1u) != 0;
  const bool blended = ((prim >> 6) & 1u) != 0;
  return sprite && textured && blended && (alpha & 0xFFu) == 0x58u;
}

// The first post multiply: an untextured blended sprite, (Cd - 0) * FIX + 0 (A = 1, B = 2, C = 2, D = 2: 0xA9 in the
// low byte) with FIX 127, writing colour and alpha. Its vertex alpha is the alpha the frame holds after it.
inline bool is_post_multiply(std::uint64_t prim, std::uint64_t alpha, std::uint32_t fbmsk) noexcept {
  const bool sprite = (prim & 7u) == 6u;
  const bool textured = ((prim >> 4) & 1u) != 0;
  const bool blended = ((prim >> 6) & 1u) != 0;
  return sprite && !textured && blended && (alpha & 0xFFu) == 0xA9u && ((alpha >> 32) & 0xFFu) == 127u && fbmsk == 0u;
}

// The measured composite from one batch, or the reason it is not one (`out.texels` is left to the caller). `prim` is the effective PRIM, `alpha`, `tex0`,
// `tex1` and `clamp` the context registers, `fbmsk` FRAME.FBMSK.
inline Refusal composite_from_batch(std::uint64_t prim, std::uint64_t alpha, std::uint64_t tex0, std::uint64_t tex1,
                                    std::uint64_t clamp, std::uint32_t fbmsk, const SpriteVertex *vertices,
                                    std::size_t count, Composite &out) {
  out = Composite{};
  if ((prim & 7u) != 6u || ((prim >> 4) & 1u) == 0 || ((prim >> 6) & 1u) == 0) return Refusal::not_sprite;
  if (((prim >> 8) & 1u) == 0) return Refusal::not_uv;
  if ((alpha & 0xFFu) != 0x58u) return Refusal::equation;
  if (((tex0 >> 20) & 0x3Fu) != 0u) return Refusal::psm;
  if (fbmsk != 0u) return Refusal::fbmsk;
  if (((tex0 >> 35) & 3u) != 0u) return Refusal::tfx;
  if (vertices == nullptr || count < 2 || (count & 1u) != 0) return Refusal::vertices;
  for (std::size_t index = 1; index < count; ++index) {
    const SpriteVertex &a = vertices[0];
    const SpriteVertex &b = vertices[index];
    if (a.r != b.r || a.g != b.g || a.b != b.b || a.a != b.a) return Refusal::colour;
  }
  std::int32_t x0 = vertices[0].x4, x1 = x0, y0 = vertices[0].y4, y1 = y0;
  std::int32_t u0 = static_cast<std::int32_t>(vertices[0].u), u1 = u0;
  std::int32_t v0 = static_cast<std::int32_t>(vertices[0].v), v1 = v0;
  for (std::size_t index = 0; index < count; ++index) {
    const SpriteVertex &v = vertices[index];
    x0 = std::min(x0, v.x4);
    x1 = std::max(x1, v.x4);
    y0 = std::min(y0, v.y4);
    y1 = std::max(y1, v.y4);
    u0 = std::min(u0, static_cast<std::int32_t>(v.u));
    u1 = std::max(u1, static_cast<std::int32_t>(v.u));
    v0 = std::min(v0, static_cast<std::int32_t>(v.v));
    v1 = std::max(v1, static_cast<std::int32_t>(v.v));
  }
  if (x1 <= x0 || y1 <= y0 || u1 <= u0 || v1 <= v0) return Refusal::mapping;
  // Every corner on the one linear map, within two 1/16-texel steps (the game rounds each sprite's UV).
  for (std::size_t index = 0; index < count; ++index) {
    const SpriteVertex &v = vertices[index];
    const std::int64_t want_u =
        u0 + (static_cast<std::int64_t>(v.x4 - x0) * (u1 - u0) + (x1 - x0) / 2) / (x1 - x0);
    const std::int64_t want_v =
        v0 + (static_cast<std::int64_t>(v.y4 - y0) * (v1 - v0) + (y1 - y0) / 2) / (y1 - y0);
    const std::int64_t du = static_cast<std::int64_t>(v.u) - want_u;
    const std::int64_t dv = static_cast<std::int64_t>(v.v) - want_v;
    if (du < -2 || du > 2 || dv < -2 || dv > 2) return Refusal::mapping;
  }
  out.valid = true;
  out.tex0 = tex0;
  out.tex1 = tex1;
  out.clamp = clamp;
  out.rgba[0] = vertices[0].r;
  out.rgba[1] = vertices[0].g;
  out.rgba[2] = vertices[0].b;
  out.rgba[3] = vertices[0].a;
  out.x0 = x0;
  out.y0 = y0;
  out.x1 = x1;
  out.y1 = y1;
  out.u0 = u0;
  out.v0 = v0;
  out.u1 = u1;
  out.v1 = v1;
  out.sprites = static_cast<std::uint32_t>(count / 2);
  return Refusal::none;
}

// The push block of coregs3_wet.comp (64 bytes). The layout is the contract between this header and the shader.
struct Push {
  // Bits 0-7: 0 clears the alpha lane, 1 is the composite. Bit 8: the composite writes `bits 16-23` as the alpha
  // (Composite::after_alpha) instead of its source alpha.
  std::uint32_t mode = 0;
  std::uint32_t output_size = 0;   // output width (u16 low) | height (u16 high)
  std::uint32_t native_size = 0;   // native frame width (u16 low) | height (u16 high)
  std::uint32_t colour = 0;        // the vertex colour, RGBA bytes
  std::int32_t screen[4] = {0, 0, 0, 0};  // x0, y0, x1, y1 in 1/16 native pixels
  std::int32_t uv[4] = {0, 0, 0, 0};      // u0, v0, u1, v1 in 1/16 texels
  std::uint32_t texture = 0;       // TW (0-3) | TH (4-7) | linear (8) | WMS (9-10) | WMT (11-12) | TCC (13)
  std::uint32_t region_u = 0;      // CLAMP MINU (bits 0-9) | MAXU (bits 16-25)
  std::uint32_t region_v = 0;      // CLAMP MINV (bits 0-9) | MAXV (bits 16-25)
  float scale = 1.0f;              // the render target's internal scale
};
static_assert(sizeof(Push) == 64, "coregs3_wet.comp reads a 64-byte push block");

inline Push composite_push(const Composite &c, std::uint32_t output_width, std::uint32_t output_height,
                           std::uint32_t native_width, std::uint32_t native_height, std::uint32_t scale) noexcept {
  Push push;
  push.mode = 1u | (c.after_alpha_known ? (1u << 8) | (static_cast<std::uint32_t>(c.after_alpha) << 16) : 0u);
  push.output_size = (output_width & 0xFFFFu) | (output_height << 16);
  push.native_size = (native_width & 0xFFFFu) | (native_height << 16);
  push.colour = static_cast<std::uint32_t>(c.rgba[0]) | (static_cast<std::uint32_t>(c.rgba[1]) << 8) |
                (static_cast<std::uint32_t>(c.rgba[2]) << 16) | (static_cast<std::uint32_t>(c.rgba[3]) << 24);
  push.screen[0] = c.x0;
  push.screen[1] = c.y0;
  push.screen[2] = c.x1;
  push.screen[3] = c.y1;
  push.uv[0] = c.u0;
  push.uv[1] = c.v0;
  push.uv[2] = c.u1;
  push.uv[3] = c.v1;
  const std::uint32_t tw = static_cast<std::uint32_t>((c.tex0 >> 26) & 0xFu);
  const std::uint32_t th = static_cast<std::uint32_t>((c.tex0 >> 30) & 0xFu);
  const std::uint32_t linear = ((c.tex1 >> 5) & 1u) != 0 ? 1u : 0u;  // MMAG (the sprites magnify the picture)
  const std::uint32_t wms = static_cast<std::uint32_t>(c.clamp & 3u);
  const std::uint32_t wmt = static_cast<std::uint32_t>((c.clamp >> 2) & 3u);
  const std::uint32_t tcc = static_cast<std::uint32_t>((c.tex0 >> 34) & 1u);
  push.texture = tw | (th << 4) | (linear << 8) | (wms << 9) | (wmt << 11) | (tcc << 13);
  push.region_u = static_cast<std::uint32_t>((c.clamp >> 4) & 0x3FFu) |
                  (static_cast<std::uint32_t>((c.clamp >> 14) & 0x3FFu) << 16);
  push.region_v = static_cast<std::uint32_t>((c.clamp >> 24) & 0x3FFu) |
                  (static_cast<std::uint32_t>((c.clamp >> 34) & 0x3FFu) << 16);
  push.scale = static_cast<float>(scale == 0 ? 1u : scale);
  return push;
}

// One pixel of the composite on the GS integers, the CPU model of coregs3_wet.comp: the sampled texel (already
// filtered) modulated by the vertex colour, times the destination alpha, added to the destination with the clamp.
// Returns the new RGBA word; the alpha lane is the source alpha (the batch writes it, FBMSK 0): the texel's times the
// vertex alpha with TEX0.TCC 1, the vertex alpha with TCC 0; or `after_alpha` when it is not negative (the multiply's).
inline std::uint32_t composite_pixel(std::uint32_t destination, std::uint32_t texel, std::uint32_t colour, bool tcc,
                                     int after_alpha = -1) noexcept {
  const std::uint32_t ad = destination >> 24;
  std::uint32_t word = 0;
  for (std::uint32_t lane = 0; lane < 3; ++lane) {
    const std::uint32_t cd = (destination >> (8 * lane)) & 0xFFu;
    const std::uint32_t t = (texel >> (8 * lane)) & 0xFFu;
    const std::uint32_t vc = (colour >> (8 * lane)) & 0xFFu;
    const std::uint32_t cs = std::min(255u, (t * vc) >> 7);
    const std::uint32_t value = std::min(255u, cd + ((cs * ad) >> 7));
    word |= value << (8 * lane);
  }
  const std::uint32_t as = tcc ? std::min(255u, ((texel >> 24) * (colour >> 24)) >> 7) : colour >> 24;
  return word | ((after_alpha >= 0 ? static_cast<std::uint32_t>(after_alpha) & 0xFFu : as) << 24);
}

}  // namespace gt4::coregs3::wet_live
