// SPDX-License-Identifier: MIT
//
// CoreGS 3.0 live `present` car fragment stage, textured path (TASK-090 car pass round). Copyright (c) 2026 GT4Recomp
// contributors. Written from the measured sampler (coregs3_sampler.cpp), the offline car rasteriser's arithmetic
// (coregs3_render.cpp: MODULATE, the alpha test, the 8-bit ALPHA blend, the destination-alpha test, FBMSK) and the
// captured/tapped GS state, clean room (decision 0070).
//
// The stage reproduces the offline textured car path: the item's texture (decoded to RGBA8 in the atlas) sampled at
// level 0 with the four CLAMP wraps, nearest or the GS bilinear; MODULATE with the lit 8-bit colour (TCC); the emitted
// per-vertex fog toward FOGCOL (the reflection pass's FOGCOL is black); the alpha test (ATE/ATST/AREF, AFAIL KEEP ->
// discard); the destination-alpha test (TEST DATE/DATM against the display word's alpha MSB); the measured ALPHA blend
// (read-modify-write of the display word, the GS `((A-B)*C)>>7+D` with the alpha lane = As, COLCLAMP); FRAME.FBMSK;
// then the captured post chain (coregs3_post.glsl). An untextured item keeps the offline prefetch rule: the lit colour
// with alpha 255, no blend, no FBMSK (coregs3_render's `!textured` write).
//
// The push block is the world's (coregs3_world_push.glsl): columns, TEX0/CLAMP words, atlas rectangle/FOGCOL, TEST/
// ALPHA/FBMSK/flags + the blend equation at flags bits 8..23, and the post word.

#version 450

#extension GL_GOOGLE_include_directive : require
#ifndef COREGS3_INTERLOCK
#define COREGS3_INTERLOCK 0
#endif
// TASK-090 C0 (handoff P0, second half): COREGS3_DEPTH_ONLY=1 is the depth pre-pass variant. It runs the alpha test and
// DATE with late depth tests and stores nothing, so the depth write lands only for fragments that pass both; the item's
// colour draw follows with depth write off. DATE reads the display word, so it has an interlock variant too.
#ifndef COREGS3_DEPTH_ONLY
#define COREGS3_DEPTH_ONLY 0
#endif
// TASK-090 C2: COREGS3_ATTACH=1 is the variant for the native colour attachment (the display image's RGBA8 view): only
// for items with no blend, no DATE, no FBMSK and no alpha-test discard, so it never reads the display word; the final
// word's bytes go to the colour output (byte / 255 stores the same byte in an RGBA8 UNORM attachment), and the API, not
// the interlock, orders overlapping fragments.
#ifndef COREGS3_ATTACH
#define COREGS3_ATTACH 0
#endif
#if COREGS3_ATTACH
layout(location = 0) out vec4 attach_colour;
#endif
#if COREGS3_INTERLOCK
// TASK-090 C0: with pixel interlock the read-modify-write of the display word runs in primitive order for overlapping
// fragments, across draws too. Without it an earlier draw's store could land after a later one's (the car's 8x8-block
// garbage: the opaque shadow written over the body); the variant without stays for devices that lack the feature.
#extension GL_ARB_fragment_shader_interlock : require
layout(pixel_interlock_ordered) in;
#define COREGS3_DISPLAY_COHERENT coherent
#else
#define COREGS3_DISPLAY_COHERENT
#endif
#include "coregs3_world_push.glsl"
#include "coregs3_post.glsl"

// TASK-090 handoff: early depth prevents occluded storage-image writes, but an ATE/DATE discard would leave its depth
// committed. The present layer draws every item that can discard and writes depth twice: the depth-only variant (late
// tests) first, then this colour stage with depth write off, so the colour stage keeps early tests
// (docs/coregs3/COREGS3-NATIVE-PIPELINE-HANDOFF.md P0).
#if !COREGS3_DEPTH_ONLY
layout(early_fragment_tests) in;
#endif

layout(set = 0, binding = 0, r32ui) COREGS3_DISPLAY_COHERENT uniform uimage2D display_image;
layout(set = 0, binding = 1, rgba8) uniform readonly image2D world_atlas;
// TASK-090 car round: the exact written-fragment counters. Word 0 counts the fragments the reflection ranges actually
// wrote (after the alpha test, DATE and the depth test), the offline control's own definition; the world stage counts
// word 1. The buffer is host-visible coherent and zeroed by the CPU before each recorded tick.
layout(set = 0, binding = 2, std430) buffer FragmentCounters {
    uint reflection_fragments;
    uint world_fragments;
    uint reflection_date_failed;
    uint reflection_entered;
} counters;

layout(location = 0) in vec4 colour;
layout(location = 1) in vec2 model_uv;
layout(location = 2) noperspective in float fog;

const uint kFlagTextured = 1u;
const uint kFlagAlphaTest = 2u;
const uint kFlagFog = 4u;
const uint kFlagAlphaFailKeep = 16u;   // the A/B (GT4_COREGS3_AFAIL=keep): every alpha-test failure discards (KEEP)
const uint kFlagLinear = 32u;
const uint kFlagBlend = 64u;   // PRIM.ABE with a measured ALPHA equation: read-modify-write the display word
const uint kFlagDate = 128u;   // TEST.DATE/DATM: the destination alpha test
const uint kFlagCountReflection = 16777216u;  // 1 << 24: this range is a body/paint reflection pass
const uint kFlagUntexturedState = 33554432u;  // 1 << 25: untextured (PRIM TME off) with its stream's blend/DATE/FBMSK
// Bits 26..27: the item's SCANMSK. 2 drops the even output rows, 3 the odd ones (the ghost car's see-through rows).
const uint kFlagScanmskShift = 26u;

uint channel(float value) {
    return uint(clamp(value, 0.0, 1.0) * 255.0 + 0.5);
}

int wrap_texel(int texel, uint log2_size, uint mode, int minimum, int maximum) {
    int last = int((1u << log2_size) - 1u);
    if (mode == 0u) return texel & last;                       // REPEAT
    if (mode == 1u) return clamp(texel, 0, last);              // CLAMP
    if (mode == 2u) return clamp(texel, minimum, maximum);     // REGION_CLAMP
    return (texel & minimum) | maximum;                        // REGION_REPEAT
}

bool fetch_texel(ivec2 local, ivec2 extent, ivec2 origin, out uvec4 texel) {
    if (local.x < 0 || local.y < 0 || local.x >= extent.x || local.y >= extent.y) return false;
    vec4 value = imageLoad(world_atlas, origin + local);
    texel = uvec4(channel(value.r), channel(value.g), channel(value.b), channel(value.a));
    return true;
}

uint fog_mix(uint c, uint fc, int f) {
    const int value = (f * int(c) + (255 - f) * int(fc)) >> 8;
    return uint(clamp(value, 0, 255));
}

// One channel of the GS ALPHA blend (coregs3_sampler.cpp's blend_fragment): ((A - B) * C) >> 7 + D, arithmetic shift,
// COLCLAMP to 0..255. `equation` packs a(0-1), b(2-3), c(4-5), d(6-7) and FIX (8-15); the selectors are 0 = source,
// 1 = destination; C is 0 = As, 1 = Ad, else FIX.
#if COREGS3_ATTACH
// TASK-090 C5: the source side of a GS blend the colour attachment represents exactly (the CPU routes only these here:
// A and B never Cd, C never Ad unless A == B). With D = Cd the fixed-function blend adds (A = Cs) or subtracts (A = 0) the
// returned |((A - B) * C) >> 7| from the destination, and the UNORM clamps give the GS COLCLAMP; otherwise nothing
// depends on the destination and the whole result is returned.
uint attach_blend_source(uint cs, uint as, uint equation) {
    const uint a = equation & 3u;
    const uint b = (equation >> 2) & 3u;
    const uint c = (equation >> 4) & 3u;
    const uint d = (equation >> 6) & 3u;
    const uint fix = (equation >> 8) & 0xFFu;
    const int factor = c == 0u ? int(as) : c == 2u ? int(fix) : 0;
    const int av = a == 0u ? int(cs) : 0;
    const int bv = b == 0u ? int(cs) : 0;
    const int term = ((av - bv) * factor) >> 7;
    if (d == 1u) return uint(clamp(abs(term), 0, 255));
    return uint(clamp(term + (d == 0u ? int(cs) : 0), 0, 255));
}
#endif
int blend_channel(uint cs, uint cd, uint as, uint ad, uint equation) {
    const uint a = equation & 3u;
    const uint b = (equation >> 2) & 3u;
    const uint c = (equation >> 4) & 3u;
    const uint d = (equation >> 6) & 3u;
    const uint fix = (equation >> 8) & 0xFFu;
    const int factor = c == 0u ? int(as) : c == 1u ? int(ad) : int(fix);
    const int av = a == 0u ? int(cs) : a == 1u ? int(cd) : 0;
    const int bv = b == 0u ? int(cs) : b == 1u ? int(cd) : 0;
    const int dv = d == 0u ? int(cs) : d == 1u ? int(cd) : 0;
    return clamp((((av - bv) * factor) >> 7) + dv, 0, 255);
}

void main() {
    uvec4 vertex = uvec4(channel(colour.r), channel(colour.g), channel(colour.b), channel(colour.a));
    uvec4 result = vertex;
    const uint flags = world.state.w;
    const uint scan_mask = (flags >> kFlagScanmskShift) & 3u;
    if (scan_mask >= 2u && (uint(gl_FragCoord.y) & 1u) == (scan_mask & 1u)) discard;
    const bool reflection = (flags & kFlagCountReflection) != 0u;
    if (reflection) atomicAdd(counters.reflection_entered, 1u);
    const bool textured = (flags & kFlagTextured) != 0u;
    bool sampled = false;
    if (textured) {
        const uint tex0_lo = world.tex_words.x;
        const uint tex0_hi = world.tex_words.y;
        const uint tw = (tex0_lo >> 26) & 0xFu;
        // TEX0.TH is bits 30..33 and TEX0.TCC bit 34: both straddle the 32-bit halves of the register word (TH bits
        // 32..33 and TCC bit 34 live in tex0_hi bits 0..1 and 2), exactly like the GS layout and hw_gs_registers.hpp.
        const uint th = ((tex0_lo >> 30) & 0x3u) | ((tex0_hi & 0x3u) << 2);
        const uint tcc = (tex0_hi >> 2) & 1u;
        const uint clamp_lo = world.tex_words.z;
        const uint clamp_hi = world.tex_words.w;
        const uint wms = clamp_lo & 3u;
        const uint wmt = (clamp_lo >> 2) & 3u;
        const int minu = int((clamp_lo >> 4) & 0x3FFu);
        const int maxu = int((clamp_lo >> 14) & 0x3FFu);
        const int minv = int(((clamp_hi & 3u) << 8) | (clamp_lo >> 24));
        const int maxv = int((clamp_hi >> 2) & 0x3FFu);
        const int s = int(clamp(floor(model_uv.x * float(1u << tw) * 16.0), -1.0e9, 1.0e9));
        const int t = int(clamp(floor(model_uv.y * float(1u << th) * 16.0), -1.0e9, 1.0e9));
        const uint origin_word = world.atlas.x;
        const uint rect_word = world.atlas.y;
        const uint size_word = world.atlas.z;
        const ivec2 origin = ivec2(int(origin_word & 0xFFFFu), int(origin_word >> 16));
        const ivec2 rect = ivec2(int(rect_word & 0xFFFFu), int(rect_word >> 16));
        const ivec2 extent = ivec2(int(size_word & 0xFFFFu), int(size_word >> 16));
        uvec4 texel = uvec4(0u);
        if ((flags & kFlagLinear) != 0u) {
            const int ss = s - 8;
            const int st = t - 8;
            const int base_x = ss >> 4;
            const int base_y = st >> 4;
            const int fx = ss & 15;
            const int fy = st & 15;
            const ivec2 p00 = ivec2(wrap_texel(base_x, tw, wms, minu, maxu) - rect.x,
                                    wrap_texel(base_y, th, wmt, minv, maxv) - rect.y);
            const ivec2 p10 = ivec2(wrap_texel(base_x + 1, tw, wms, minu, maxu) - rect.x, p00.y);
            const ivec2 p01 = ivec2(p00.x, wrap_texel(base_y + 1, th, wmt, minv, maxv) - rect.y);
            const ivec2 p11 = ivec2(p10.x, p01.y);
            uvec4 c00, c10, c01, c11;
            if (fetch_texel(p00, extent, origin, c00) && fetch_texel(p10, extent, origin, c10) &&
                fetch_texel(p01, extent, origin, c01) && fetch_texel(p11, extent, origin, c11)) {
                const int w00 = (16 - fx) * (16 - fy);
                const int w10 = fx * (16 - fy);
                const int w01 = (16 - fx) * fy;
                const int w11 = fx * fy;
                texel = uvec4(uint((int(c00.x) * w00 + int(c10.x) * w10 + int(c01.x) * w01 + int(c11.x) * w11) >> 8),
                              uint((int(c00.y) * w00 + int(c10.y) * w10 + int(c01.y) * w01 + int(c11.y) * w11) >> 8),
                              uint((int(c00.z) * w00 + int(c10.z) * w10 + int(c01.z) * w01 + int(c11.z) * w11) >> 8),
                              uint((int(c00.w) * w00 + int(c10.w) * w10 + int(c01.w) * w01 + int(c11.w) * w11) >> 8));
                sampled = true;
            }
        } else {
            const ivec2 local = ivec2(wrap_texel(s >> 4, tw, wms, minu, maxu) - rect.x,
                                      wrap_texel(t >> 4, th, wmt, minv, maxv) - rect.y);
            sampled = fetch_texel(local, extent, origin, texel);
        }
        if (sampled) {
            result = uvec4(min(255u, (texel.x * vertex.x) >> 7u), min(255u, (texel.y * vertex.y) >> 7u),
                           min(255u, (texel.z * vertex.z) >> 7u),
                           tcc != 0u ? min(255u, (texel.w * vertex.w) >> 7u) : vertex.w);
        }
    }
    if ((flags & kFlagFog) != 0u) {
        const int f = int(clamp(fog + 0.5, 0.0, 255.0));
        const uint fogc = world.atlas.w;
        result = uvec4(fog_mix(result.x, fogc & 0xFFu, f), fog_mix(result.y, (fogc >> 8) & 0xFFu, f),
                       fog_mix(result.z, (fogc >> 16) & 0xFFu, f), result.w);
    }
    bool keep_alpha_lane = false;  // AFAIL RGB_ONLY on a failure: the destination keeps its alpha lane
    if ((flags & kFlagAlphaTest) != 0u) {
        const uint test = world.state.x;
        const uint atst = (test >> 1) & 7u;
        const uint aref = (test >> 4) & 0xFFu;
        const uint alpha = result.w;
        bool pass = true;
        if (atst == 0u) pass = false;
        else if (atst == 1u) pass = true;
        else if (atst == 2u) pass = alpha < aref;
        else if (atst == 3u) pass = alpha <= aref;
        else if (atst == 4u) pass = alpha == aref;
        else if (atst == 5u) pass = alpha >= aref;
        else if (atst == 6u) pass = alpha > aref;
        else pass = alpha != aref;
        if (!pass) {
            // TASK-090 C0: TEST.AFAIL, as the world stage: KEEP nothing, FB_ONLY colour, ZB_ONLY depth only, RGB_ONLY
            // colour without the alpha lane. Depth on a failure comes only from the pre-pass (ZB_ONLY).
            const uint afail = (flags & kFlagAlphaFailKeep) != 0u ? 0u : (test >> 12) & 3u;
#if COREGS3_DEPTH_ONLY
            if (afail != 2u) discard;
#else
            if (afail == 0u || afail == 2u) discard;
            keep_alpha_lane = afail == 3u;
#endif
        }
    }
    uint old_word = 0u;
    bool old_read = false;
    const ivec2 at = ivec2(gl_FragCoord.xy);
    // Everything that reads or writes the display word runs inside the interlock; a DATE failure clears `write` instead of
    // discarding there (the fragment is discarded after the critical section ends).
    bool write = true;
#if COREGS3_INTERLOCK
    beginInvocationInterlockARB();
#endif
    // The GS state applies to a textured item and to an untextured one paired with an untextured stream (the shadows);
    // an item whose texture was refused keeps the offline prefetch write.
    const bool gs_state = textured || (flags & kFlagUntexturedState) != 0u;
    if (gs_state && (flags & kFlagDate) != 0u) {
        old_word = imageLoad(display_image, at).x;
        old_read = true;
        const bool expected = ((world.state.x >> 15) & 1u) != 0u;
        const bool msb = (old_word & 0x80000000u) != 0u;
        if (msb != expected) {
#if !COREGS3_DEPTH_ONLY
            if (reflection) atomicAdd(counters.reflection_date_failed, 1u);
#endif
            write = false;
        }
    }
#if !COREGS3_DEPTH_ONLY
    if (write) {
        if (gs_state && (flags & kFlagBlend) != 0u) {
#if COREGS3_ATTACH
            const uint equation = world.state.w >> 8u;
            result.x = attach_blend_source(result.x, result.w, equation);
            result.y = attach_blend_source(result.y, result.w, equation);
            result.z = attach_blend_source(result.z, result.w, equation);
        }
        if (false) {
#endif
            if (!old_read) {
                old_word = imageLoad(display_image, at).x;
                old_read = true;
            }
            const uint equation = world.state.w >> 8u;
            const uint as = result.w;
            const uint ad = (old_word >> 24) & 0xFFu;
            // The destination in the game's own range (post_undo: a no-op unless the chain runs per fragment).
            result.x = uint(blend_channel(result.x, post_undo(old_word & 0xFFu, world.post), as, ad, equation));
            result.y = uint(blend_channel(result.y, post_undo((old_word >> 8) & 0xFFu, world.post), as, ad, equation));
            result.z = uint(blend_channel(result.z, post_undo((old_word >> 16) & 0xFFu, world.post), as, ad, equation));
            result.w = as;  // the GS writes As to the alpha lane
        }
        uint word = result.x | (result.y << 8) | (result.z << 16) | (result.w << 24);
        if (!gs_state) {
            // The offline prefetch write: the lit colour with an opaque alpha, no blend, no FBMSK.
            word = result.x | (result.y << 8) | (result.z << 16) | (255u << 24);
        } else {
#if !COREGS3_ATTACH
            if (!old_read) {
                old_word = imageLoad(display_image, at).x;
                old_read = true;
            }
#endif
            // The captured post chain on this fragment's final colour (the alpha lane is not post-processed).
            const uvec4 post = post_epilogue(uvec4(word & 0xFFu, (word >> 8) & 0xFFu, (word >> 16) & 0xFFu,
                                                   (word >> 24) & 0xFFu), world.post, uvec2(at));
            word = post.x | (post.y << 8) | (post.z << 16) | (word & 0xFF000000u);
            const uint fbmsk = world.state.z | (keep_alpha_lane ? 0xFF000000u : 0u);
#if !COREGS3_ATTACH
            // (The attachment path masks whole bytes with the pipeline's colour write mask: TASK-090 C5.)
            if (fbmsk != 0u) word = (old_word & fbmsk) | (word & ~fbmsk);
#endif
        }
        if ((flags & kFlagCountReflection) != 0u) atomicAdd(counters.reflection_fragments, 1u);
#if COREGS3_ATTACH
        attach_colour = vec4(float(word & 0xFFu), float((word >> 8) & 0xFFu), float((word >> 16) & 0xFFu),
                             float(word >> 24)) / 255.0;
#else
        imageStore(display_image, at, uvec4(word, 0u, 0u, 0u));
#endif
    }
#endif  // !COREGS3_DEPTH_ONLY
#if COREGS3_INTERLOCK
    endInvocationInterlockARB();
#endif
    if (!write) discard;
}
