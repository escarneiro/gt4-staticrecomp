// MIT License. Copyright (c) 2026 João Alano and GT4Recomp contributors.
// Written from docs/coregs3/COREGS3-HOOKS.md §10.3 and native/coregs3 (TASK-090 M4), clean room (decision 0070).
//
// The live `present` pass of CoreGS 3.0. Every captured draw of the newest published frame becomes one triangle-list draw
// call per measured position encoding, with the draw's own metre-transform columns in a push constant (the measured VU1
// convention, coregs3_vertex.hpp: linear columns scaled by the shape's `value` and the encoding's units), drawn
// into the composed display image by a fragment-stage imageStore (the image has no COLOR_ATTACHMENT usage; see the
// header) with a private D32 depth attachment and depth compare GEQUAL (the GS's equal-depth rule). Nothing here touches
// CoreGS 2.0's targets, its command buffers, its command pool or the GS stream; the pass runs after the compose
// submission and waits before the frame is presented or dumped.
//
// Dither: the fragment stage writes 8-bit RGBA8 words (coregs3_present.frag), so this pass never applies the PS2's CT16
// dither and `GT4_COREGS3_DITHER` does not change its pixels. The base image is CoreGS 2.0's composed CT16 output and
// keeps its own dither until CoreGS 3.0 owns the 3D frame (phase 4).

// Vulkan create-info structs are initialised with sType only (pNext defaults to null by the spec). The device-entry
// table redefines vkCmdClearColorImage, which the loader header already names; the backend's other translation units
// carry the same two suppressions.
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wmacro-redefined"

#include "hw_coregs3_present.hpp"

#include "../shaders/hw_shader_blobs.hpp"
#include "../writeback/hw_gs_vulkan_device_table.hpp"

#include "coregs3_alpha_span.hpp"
#include "coregs3_vif.hpp"
#include "coregs3_dither.hpp"
#include "hw_coregs3_atlas.hpp"
#include "hw_coregs3_post.hpp"
#include "coregs3_live_world.hpp"
#include "coregs3_lighting.hpp"
#include "coregs3_reflection.hpp"
#include "coregs3_presentation.hpp"
#include "coregs3_present.hpp"
#include "coregs3_render.hpp"
#include "coregs3_sampler.hpp"
#include "coregs3_scene.hpp"
#include "coregs3_shape.hpp"
#include "coregs3_texture_frame.hpp"
#include "coregs3_vertex.hpp"
#include "coregs3_vram.hpp"
#include "coregs3_world.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <functional>
#include <future>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gt4::hw::coregs3 {
namespace {

constexpr VkFormat kTargetFormat = VK_FORMAT_R32_UINT;
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
constexpr std::uint32_t kMaxVerticesPerFrame = 1u << 20;  // 1,048,576 vertices = 16 MiB; a night frame uses ~12k
// TASK-090 Apricot Hill: a triangle edge longer than half the 16-bit model position range is a strip join (see
// near_span), never a surface.
constexpr float kStripJoinSpan = 32768.0f;
constexpr VkDeviceSize kInitialVertexBytes = 1u << 20;

// TASK-090 live world. The decoded textures are RGBA8 in one storage image; the world vertex stage reads the captured
// 0xC1 columns from a 112-byte push constant and the fragment stage samples nearest at level 0, applies MODULATE, the
// alpha test and FRAME.FBMSK (see shaders/coregs3_world.frag). Depth is 1/cw like the car pass, so both pipelines share
// the private D32 image and the world occludes the car correctly (and the car occludes the world).
constexpr VkFormat kAtlasFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr std::uint32_t kAtlasWidth = 4096;
constexpr std::uint32_t kAtlasHeight = 4096;
constexpr std::uint32_t kMaxWorldVertices = 1u << 19;  // 524,288 vertices = 12 MiB
constexpr VkDeviceSize kInitialWorldVertexBytes = 1u << 20;

// The car fragment stage's extra flags (the world's kWorldFlag* values are shared): the measured ALPHA blend and the
// destination-alpha test, plus the blend equation packed into flags bits 8..23 and the reflection-range fragment
// counter at bit 24.
constexpr std::uint32_t kCarFlagBlend = 1u << 6;
constexpr std::uint32_t kCarFlagDate = 1u << 7;
constexpr std::uint32_t kCarFlagCountReflection = 1u << 24;
// An untextured item drawn with its paired stream's GS state (PRIM TME off): blend, DATE and FBMSK apply as for a
// textured item, instead of the opaque lit-colour prefetch write kept for items whose texture was refused.
constexpr std::uint32_t kCarFlagUntexturedState = 1u << 25;
// TASK-090 ghost: the item's SCANMSK (2 or 3) at bits 26..27; the car fragment stage then drops the even (2) or odd (3)
// output rows, as CoreGS 2.0 does (IN-530). GT4_COREGS3_SCANMSK=0 is the A/B (every row drawn, the ghost opaque).
constexpr std::uint32_t kCarFlagScanmskShift = 26;
constexpr std::uint32_t kCarFlagScanmskMask = 3u << kCarFlagScanmskShift;

// TASK-090 C1: a car range's state flags from its GS registers (TEST, ALPHA, PRIM, ZBUF.ZMSK), shared by the live
// path and the synthetic raster tests (PresentLayer::draw_raster_test), so a test range is packed exactly as a real one.
struct CarStateFlags {
  std::uint32_t flags = 0;
  bool blend = false;
  bool date = false;
  bool depth_write = true;
};
CarStateFlags car_state_flags(std::uint64_t test, std::uint64_t alpha, std::uint32_t prim, std::uint32_t zmsk,
                              bool alpha_fail_keep);

// The world push-constant flags (mirrored by the fragment shader's kFlag* constants).
constexpr std::uint32_t kWorldFlagTextured = 1u << 0;
constexpr std::uint32_t kWorldFlagAlphaTest = 1u << 1;
constexpr std::uint32_t kWorldFlagFog = 1u << 2;  // the item's PRIM.FGE: apply the per-vertex fog toward FOGCOL
// TASK-090 C0: PRIM.ABE on: the fragment stage blends with the item's ALPHA equation, packed at bits 8..23 as the car
// stage packs it (a, b, c, d two bits each, then FIX). It used to be "deferred" (drawn opaque), which turned the course's
// blended decal layers (program 0x14F8's road marks) into solid dark shapes.
constexpr std::uint32_t kWorldFlagBlend = 1u << 3;
// TASK-090 C0: the stages apply TEST.AFAIL (KEEP, FB_ONLY, ZB_ONLY, RGB_ONLY); this bit is the A/B that forces KEEP
// (GT4_COREGS3_AFAIL=keep), the earlier rule that turned the fences' wire mesh (AFAIL RGB_ONLY) invisible.
constexpr std::uint32_t kWorldFlagAlphaFailKeep = 1u << 4;
constexpr std::uint32_t kWorldFlagLinear = 1u << 5;  // the item's TEX1 filter is linear: GS bilinear sampling

CarStateFlags car_state_flags(std::uint64_t test, std::uint64_t alpha, std::uint32_t prim, std::uint32_t zmsk,
                              bool alpha_fail_keep) {
  CarStateFlags out;
  if ((test & 1u) != 0) {
    out.flags |= kWorldFlagAlphaTest;
    if (alpha_fail_keep && ((test >> 12) & 3u) != 0) out.flags |= kWorldFlagAlphaFailKeep;
  }
  if ((prim & (1u << 5)) != 0) out.flags |= kWorldFlagFog;
  const bool abe = (prim & (1u << 6)) != 0;
  const gt4::coregs3::BlendEquation equation = gt4::coregs3::decode_blend_equation(alpha);
  const bool measured_blend = gt4::coregs3::blend_family(alpha) != gt4::coregs3::BlendFamily::other;
  if (abe && measured_blend) {
    out.flags |= kCarFlagBlend;
    const std::uint32_t packed = (equation.a & 3u) | ((equation.b & 3u) << 2) | ((equation.c & 3u) << 4) |
                                 ((equation.d & 3u) << 6) | ((equation.fix & 0xFFu) << 8);
    out.flags |= packed << 8u;
    out.blend = true;
  }
  if (((test >> 14) & 1u) != 0) {
    out.flags |= kCarFlagDate;
    out.date = true;
  }
  out.depth_write = zmsk == 0;
  return out;
}

struct WorldVertex {
  float x = 0.0f;  // captured model units (int32 lane, raw int16, or V3-32 float)
  float y = 0.0f;
  float z = 0.0f;
  std::uint8_t red = 255;
  std::uint8_t green = 255;
  std::uint8_t blue = 255;
  std::uint8_t alpha = 255;
  float u = 0.0f;
  float v = 0.0f;
  // The emitted per-vertex fog (0..255), interpolated screen-linearly like the GS fog lane. 255 is the no-fog identity
  // in the GS mix ((255*c + 0*fogcol) >> 8), used for an item whose tap record carried no fog.
  float fog = 255.0f;
};
static_assert(sizeof(WorldVertex) == 28, "the world vertex record must match the pipeline's 28-byte stride");

// The layout the two world stages declare in shaders/coregs3_world_push.glsl (std140: vec4 columns, then three uvec4s).
struct WorldPush {
  float columns[16] = {};  // c0..c3, each four lanes, in column order (c0.x..w, c1.x..w, ...)
  std::uint32_t tex0_lo = 0;
  std::uint32_t tex0_hi = 0;
  std::uint32_t clamp_lo = 0;
  std::uint32_t clamp_hi = 0;
  std::uint32_t atlas_origin = 0;  // x | y << 16
  std::uint32_t atlas_rect = 0;    // x0 | y0 << 16 (the decoded rectangle's origin in texture coordinates)
  std::uint32_t atlas_size = 0;    // width | height << 16
  std::uint32_t fog_colour = 0;  // FOGCOL (R in bits 0-7, G 8-15, B 16-23) from the tapped/pass-journal state
  std::uint32_t test = 0;
  std::uint32_t alpha = 0;
  std::uint32_t fbmsk = 0;
  std::uint32_t flags = 0;
  // The captured post chain's packed word (hw_coregs3_post.hpp): output/native sizes, flags, DIMX. Both the world and
  // the car fragment stages read it, so both pipelines push the whole struct.
  std::uint32_t post[4] = {};
};
static_assert(sizeof(WorldPush) == 128, "the world push constant must match coregs3_world_push.glsl and coregs3_post.glsl");

struct WorldRange {
  std::uint32_t first = 0;  // first WorldVertex
  std::uint32_t count = 0;  // vertices (a multiple of three)
  bool sky = false;         // the sky pass: drawn as the background, no depth test or write
  // TASK-090 wet look: a reflection-pass item (the road's alpha mask), drawn after the alpha clear that follows the
  // course and before the sky-picture composite (coregs3_wet_live.hpp).
  bool wet = false;
  bool may_discard = true;  // TASK-090 C0: a fragment can fail the alpha test (set by mark_discarding_ranges)
  // TASK-090 Trial Mountain buried car: the item's ZBUF.ZMSK is 0 (the GS writes its depth). The road's surface layers
  // run with ZMSK 1; drawn with depth write they hid the bottom of the car's tyres and its shadow.
  bool depth_write = true;
  // TASK-090 C0 diagnostics (GT4_COREGS3_WORLD_PROBE): the captured draw and item, the item's packet address and the
  // paired stream's job. Reports only.
  std::uint64_t sequence = 0;
  std::uint32_t item = 0;
  std::uint32_t address = 0;
  std::uint64_t stream_job = 0;
  std::uint32_t pass = 0;      // the captured draw's pass (kPass*)
  std::uint32_t dispatch = 0;  // the item's VU1 program dispatch (0: no program run)
  // The back-face rule's inputs (drawn triangles with negative / positive screen area) and its result (0: none).
  std::int32_t drawn_negative = 0;
  std::int32_t drawn_positive = 0;
  std::int32_t back_sign = 0;
  std::uint64_t object_id = 0;        // the timeline's object key, for the interpolated matrix of a tick
  std::uint32_t object_instance = 0;
  WorldPush push;
};

// Where one decoded texture sits in the atlas.
struct AtlasPlacement {
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  // TASK-090 C0: the texture's level-0 alpha span (0..255 when a live CoreGS 2.0 target may replace it), for the
  // depth pre-pass rule (coregs3_alpha_span.hpp).
  std::uint32_t alpha_min = 0;
  std::uint32_t alpha_max = 255;
};

// TASK-090 C0: a CT32 texture placed in the atlas that may be a picture the game rendered this frame (the car
// reflection's sphere map at 0x2BC0): the texture rectangle in GS memory and its atlas origin. The draw asks CoreGS 2.0
// for a live target over the rectangle and, when there is one, copies it over the decoded (stale) memory words.
struct TargetCopy {
  std::uint32_t bp = 0, bw = 0, psm = 0;
  std::uint32_t x0 = 0, y0 = 0, width = 0, height = 0;
  std::uint32_t atlas_x = 0, atlas_y = 0;
  // TASK-090 pace car wheels: the image is already known (the job's own target copy, live_world::JobTargetCopy), so
  // the draw copies from it instead of asking for CoreGS 2.0's frame-end target.
  bool resolved = false;
  gt4::hw::coregs3::RenderTargetImage target;
};
// The copies one tick records at most (one descriptor set each); further candidates keep the memory decode, counted.
constexpr std::uint32_t kMaxTargetCopies = 8;

// The vertex record of the pass: model position in metres, the lit V4-8 colour, the model UV (10.4 units, or the
// reflection texgen S,T in texel units) and the emitted per-vertex fog byte. 28 bytes: the legacy pipeline reads the
// first 16, the textured car stage all four attributes.
struct PresentVertex {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
  std::uint8_t red = 255;
  std::uint8_t green = 255;
  std::uint8_t blue = 255;
  std::uint8_t alpha = 255;
  float u = 0.0f;
  float v = 0.0f;
  float fog = 255.0f;
};
static_assert(sizeof(PresentVertex) == 28, "the present vertex record must match the pipeline's 28-byte stride");

// One captured car item's range in the textured path: its GS state and texture (the world push layout) plus the flags
// the car fragment stage implements (the measured blend, the destination-alpha test) and the depth-write rule.
struct CarRange {
  std::uint32_t first = 0;
  std::uint32_t count = 0;
  WorldPush push;         // columns, TEX0/CLAMP, atlas rectangle, TEST/ALPHA/FBMSK/FOGCOL, flags + blend equation
  bool textured = false;
  bool blend = false;
  bool date = false;
  bool depth_write = true;
  bool reflection = false;
  bool may_discard = true;  // TASK-090 C0: a fragment can fail the alpha test or DATE (set by mark_discarding_ranges)
  // TASK-090 car round diagnostics: the captured draw and item this range came from, so GT4_COREGS3_CAR_DEBUG=<sequence>
  // can dump one draw's state, projected geometry and coverage.
  std::uint64_t sequence = 0;
  std::uint32_t item = 0xFFFFFFFFu;
};

// One captured draw's place in the shared vertex buffer, with the metre-transform columns the vertex stage consumes.
struct DrawRange {
  std::uint32_t first = 0;   // first vertex (triangle list)
  std::uint32_t count = 0;   // vertices (a multiple of three)
  float columns[16] = {};    // c0..c3 of the metre transform for this range's position encoding, in column order
};

bool find_memory_type(const VkPhysicalDeviceMemoryProperties &properties, std::uint32_t bits,
                      VkMemoryPropertyFlags wanted, std::uint32_t &index) {
  for (std::uint32_t type = 0; type < properties.memoryTypeCount; ++type) {
    if ((bits & (1u << type)) != 0 && (properties.memoryTypes[type].propertyFlags & wanted) == wanted) {
      index = type;
      return true;
    }
  }
  return false;
}

bool format_has(VkPhysicalDevice physical, VkFormat format, VkFormatFeatureFlags wanted) {
  VkFormatProperties properties{};
  gt4_hw_vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
  return (properties.optimalTilingFeatures & wanted) == wanted;
}

bool finite_rows(const float *rows) {
  for (int index = 0; index < 16; ++index)
    if (!(rows[index] == rows[index]) || rows[index] == std::numeric_limits<float>::infinity() ||
        rows[index] == -std::numeric_limits<float>::infinity())
      return false;
  return true;
}

// The push-constant columns for a row-major model->clip matrix whose linear part is in the shape-scaled upload space
// (the `draw_matrix.row` form): a metre position multiplies it by 4096 for a V3-16 channel and by 1 for a V3-32
// channel (coregs3_vertex.hpp), and the translation column is never scaled.
gt4::coregs3::VertexColumns columns_from_upload_rows(const float *rows, gt4::coregs3::PositionEncoding encoding) {
  const float scale = encoding == gt4::coregs3::PositionEncoding::integer_16
                          ? gt4::coregs3::kModelPositionUnitsPerMetre
                          : 1.0f;
  gt4::coregs3::VertexColumns columns;
  for (int column = 0; column < 3; ++column)
    for (int row = 0; row < 4; ++row) columns.column[column][row] = rows[row * 4 + column] * scale;
  for (int row = 0; row < 4; ++row) columns.column[3][row] = rows[row * 4 + 3];
  return columns;
}

}  // namespace

// TASK-090 speed work (L5-COREGS3.md at git 1fbd6bf5): the present layer's CPU phases, measured when
// GT4_COREGS3_PRESENT_TIMING=1 and printed as ms per built frame every kReportFrames claimed frames. Off: no clock read.
struct PhaseTimes {
  enum Phase : std::size_t {
    car_base, car_records, car_tap, car_table, car_items,
    world_records, world_base, world_tap, world_table, world_mesh,
    tick_geometry, tick_draw, tick_wait_previous, tick_upload, tick_record, tick_gpu_wait, count
  };
  static constexpr const char *kNames[count] = {
      "car_base", "car_records", "car_tap", "car_table", "car_items", "world_records", "world_base", "world_tap",
      "world_table", "world_mesh", "tick_geometry", "tick_draw", "tick_wait_previous", "tick_upload", "tick_record",
      "tick_gpu_wait"};
  static constexpr std::uint64_t kReportFrames = 300;
  const char *label = "build";
  bool on = false;
  std::array<std::uint64_t, count> us{};
  // build_frame_texture_table's own sections, both tables summed: tap streams, scan, overlay, pairing, decode.
  std::array<std::uint64_t, 7> table_us{};
  std::uint64_t cache_hits = 0, cache_misses = 0;
  std::uint64_t upkeep_us = 0, call_us = 0;
  std::uint64_t wall_us = 0;  // TASK-090 speed work: run_build's wall time (the phases are summed over both lanes)
  std::size_t cache_entries = 0, parse_entries = 0;  // sizes after the last build  // cache begin_frame, and the whole build_frame_texture_table call
  // TASK-090 speed work: adds another timer's sums (the car half's, built on its own thread) and clears them.
  void absorb(PhaseTimes &other) {
    for (std::size_t phase = 0; phase < count; ++phase) us[phase] += other.us[phase];
    for (std::size_t index = 0; index < table_us.size(); ++index) table_us[index] += other.table_us[index];
    cache_hits += other.cache_hits;
    cache_misses += other.cache_misses;
    cache_entries += other.cache_entries;
    parse_entries += other.parse_entries;
    upkeep_us += other.upkeep_us;
    call_us += other.call_us;
    other.us.fill(0);
    other.table_us.fill(0);
    other.cache_hits = other.cache_misses = other.upkeep_us = other.call_us = 0;
  }
  void add_table(const gt4::coregs3::TextureFrameCounters &c) {
    if (!on) return;
    table_us[0] += c.us_tap_streams;
    table_us[1] += c.us_scan;
    table_us[2] += c.us_overlay;
    table_us[3] += c.us_pairing;
    table_us[4] += c.us_decode;
    table_us[5] += c.us_base_hash;
    table_us[6] += c.us_items;
  }
  std::uint64_t frames = 0;  // frames whose tables were built
  std::uint64_t ticks = 0;   // drawn presentation ticks
  std::chrono::steady_clock::time_point last{};
  PhaseTimes() = default;
  explicit PhaseTimes(const char *name) : label(name) {}
  void start() {
    if (on) last = std::chrono::steady_clock::now();
  }
  void lap(Phase phase) {
    if (!on) return;
    const auto now = std::chrono::steady_clock::now();
    us[phase] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - last).count());
    last = now;
  }
  void report_if_due() {
    if (!on || frames == 0 || frames % kReportFrames != 0) return;
    std::fprintf(stderr, "[coregs3] present timing (%s) ms/frame over %llu frames, %llu ticks:", label,
                 static_cast<unsigned long long>(frames), static_cast<unsigned long long>(ticks));
    double total = 0;
    for (std::size_t phase = 0; phase < count; ++phase) {
      if (us[phase] == 0) continue;
      const double ms = static_cast<double>(us[phase]) / 1000.0 / static_cast<double>(frames);
      total += ms;
      std::fprintf(stderr, " %s=%.2f", kNames[phase], ms);
    }
    std::fprintf(stderr, " total=%.2f", total);
    if (wall_us != 0) std::fprintf(stderr, " wall=%.2f", static_cast<double>(wall_us) / 1000.0 / static_cast<double>(frames));
    std::fprintf(stderr, "\n");
    const double n = static_cast<double>(frames) * 1000.0;
    if (std::strcmp(label, "build") != 0) {
      us.fill(0);
      frames = 0;
      ticks = 0;
      return;
    }
    std::fprintf(stderr,
                 "[coregs3] present timing, inside the tables ms/frame: tap_streams=%.2f scan=%.2f overlay=%.2f "
                 "pairing=%.2f decode=%.2f base_hash=%.2f item_loop=%.2f\n",
                 table_us[0] / n, table_us[1] / n, table_us[2] / n, table_us[3] / n, table_us[4] / n,
                 table_us[5] / n, table_us[6] / n);
    std::fprintf(stderr, "[coregs3] present timing, decode cache: hits %llu misses %llu; cache upkeep %.2f ms/frame, "
                 "table calls %.2f ms/frame; decode entries %zu, parse entries %zu\n",
                 static_cast<unsigned long long>(cache_hits), static_cast<unsigned long long>(cache_misses),
                 upkeep_us / n, call_us / n, cache_entries, parse_entries);
    const gt4::coregs3::VifDecodeCacheCounters vif = gt4::coregs3::vif_decode_cache_counters();
    std::fprintf(stderr, "[coregs3] present timing, VIF decode cache (session): hits %llu misses %llu entries %llu\n",
                 static_cast<unsigned long long>(vif.hits), static_cast<unsigned long long>(vif.misses),
                 static_cast<unsigned long long>(vif.entries));
    cache_hits = cache_misses = 0;
    upkeep_us = call_us = 0;
    wall_us = 0;
    table_us.fill(0);
    us.fill(0);
    frames = 0;
    ticks = 0;
  }
};

// TASK-090 speed work: GT4_COREGS3_TABLE_VERIFY=1 builds each live texture table a second time over every pass (the
// pre-filter behaviour) and counts the items of the filtered passes whose binding differs. Equal means the pass filter
// changed only the work, not a binding the live path reads.
bool same_sampler(const gt4::coregs3::SampledTexture *a, const gt4::coregs3::SampledTexture *b) {
  if (a == nullptr || b == nullptr) return a == b;
  if (a->width != b->width || a->height != b->height || a->x0 != b->x0 || a->y0 != b->y0 ||
      a->source_tex0 != b->source_tex0 || a->source_tex1 != b->source_tex1 || a->source_clamp != b->source_clamp ||
      a->psm != b->psm || a->tcc != b->tcc || a->mmag != b->mmag || a->mmin != b->mmin || a->mxl != b->mxl ||
      a->wms != b->wms || a->wmt != b->wmt || a->minu != b->minu || a->maxu != b->maxu || a->minv != b->minv ||
      a->maxv != b->maxv || a->mip_ready != b->mip_ready || a->mip_levels.size() != b->mip_levels.size())
    return false;
  const std::size_t bytes = static_cast<std::size_t>(a->width) * a->height * 4u;
  if ((a->rgba == nullptr) != (b->rgba == nullptr)) return false;
  if (a->rgba != nullptr && std::memcmp(a->rgba, b->rgba, bytes) != 0) return false;
  for (std::size_t level = 0; level < a->mip_levels.size(); ++level)
    if (a->mip_levels[level].rgba != b->mip_levels[level].rgba) return false;
  return true;
}

bool same_binding(const gt4::coregs3::TextureBinding &a, const gt4::coregs3::TextureBinding &b) {
  const gt4::coregs3::SampleState &x = a.state, &y = b.state;
  const bool state = x.from_tap == y.from_tap && x.test_known == y.test_known && x.alpha_known == y.alpha_known &&
                     x.frame_known == y.frame_known && x.zbuf_known == y.zbuf_known && x.prim_known == y.prim_known &&
                     x.test == y.test && x.alpha == y.alpha && x.fbmsk == y.fbmsk && x.zmsk == y.zmsk &&
                     x.prim == y.prim && x.fog_colour == y.fog_colour && x.xyoffset == y.xyoffset &&
                     x.xyoffset_known == y.xyoffset_known && x.world_pass_default == y.world_pass_default &&
                     x.world_test_zero == y.world_test_zero;
  return state && a.texture_record == b.texture_record && a.reflection == b.reflection &&
         a.vertex_fog == b.vertex_fog && a.vertex_q == b.vertex_q && a.vertex_lod == b.vertex_lod &&
         a.mip_base_level == b.mip_base_level && same_sampler(a.texture, b.texture);
}

// Items of the masked passes whose binding differs between the filtered and the all-pass table.
std::uint64_t binding_mismatches(const gt4::coregs3::FrameSnapshot &frame, const gt4::coregs3::FrameTextureTable &filtered,
                                 const gt4::coregs3::FrameTextureTable &all, std::uint32_t mask, std::uint64_t &compared) {
  std::uint64_t differ = 0;
  for (const gt4::coregs3::CapturedDraw &draw : frame.draws) {
    if (draw.pass >= 32 || ((mask >> draw.pass) & 1u) == 0) continue;
    const std::vector<gt4::coregs3::TextureBinding> *a = filtered.for_draw(draw.sequence);
    const std::vector<gt4::coregs3::TextureBinding> *b = all.for_draw(draw.sequence);
    if (a == nullptr || b == nullptr || a->size() != b->size()) {
      differ += draw.item_count;
      compared += draw.item_count;
      continue;
    }
    for (std::size_t item = 0; item < a->size(); ++item) {
      ++compared;
      if (!same_binding((*a)[item], (*b)[item])) ++differ;
    }
  }
  return differ;
}

// The layer whose builder thread runs, for the exit handler below. The backend that owns the layer is never destroyed
// (the Vulkan device must not be torn down during process exit), so without the handler the builder would keep reading
// the frame ring and the live store while exit() destroys them (measured: a SIGSEGV in a build at exit).
std::atomic<void (*)()> g_stop_builder_at_exit{nullptr};

constexpr std::uint32_t kCarPassMask = 1u << gt4::coregs3::kPassCars;
constexpr std::uint32_t kWorldPassMask =
    (1u << gt4::coregs3::kPassSky) | (1u << gt4::coregs3::kPassFarUnderlay) | (1u << gt4::coregs3::kPassCourse);

// TASK-090 C0 (handoff P0, second half): whether a car or world range's fragments can be discarded after the early
// depth test: the alpha test can fail for an alpha the range can reach (texture span x vertex span,
// coregs3_alpha_span.hpp; AFAIL KEEP, or a defaulted AFAIL that still discards), or the car stage's DATE where it
// applies (a textured item, or an untextured one with its stream's state). Such a range that writes depth gets a depth
// pre-pass, so a discarded fragment never leaves its depth.
template <typename Vertex>
bool range_can_discard(const WorldPush &push, bool car, const Vertex *vertices, std::uint32_t count,
                       const std::unordered_map<std::uint32_t, AtlasPlacement> &atlas_alpha) {
  if (car && (push.flags & kCarFlagDate) != 0 && (push.flags & (kWorldFlagTextured | kCarFlagUntexturedState)) != 0)
    return true;
  if (car && (push.flags & kCarFlagScanmskMask) != 0) return true;  // the masked rows discard
  if ((push.flags & kWorldFlagAlphaTest) == 0) return false;
  std::uint32_t vertex_min = 255, vertex_max = 0;
  for (std::uint32_t index = 0; index < count; ++index) {
    vertex_min = std::min<std::uint32_t>(vertex_min, vertices[index].alpha);
    vertex_max = std::max<std::uint32_t>(vertex_max, vertices[index].alpha);
  }
  if (count == 0) return false;
  const bool textured = (push.flags & kWorldFlagTextured) != 0;
  const bool tcc = ((push.tex0_hi >> 2) & 1u) != 0;
  std::uint32_t texture_min = 0, texture_max = 255;  // unknown placement: the whole range
  if (textured) {
    const auto found = atlas_alpha.find(push.atlas_origin);
    if (found != atlas_alpha.end()) {
      texture_min = found->second.alpha_min;
      texture_max = found->second.alpha_max;
    }
  }
  const gt4::coregs3::AlphaSpan span =
      gt4::coregs3::modulate_alpha_span(textured, tcc, texture_min, texture_max, vertex_min, vertex_max);
  return gt4::coregs3::alpha_test_can_fail(push.test | 1u, span);  // the stage tests on the flag, not on TEST.ATE
}

// TASK-090 C3: the route of one world or car range (coregs3_present.hpp's AttachRoute): through the colour attachment
// (plain, add, subtract) or the first reason it stays on the storage-image path. `state`: the item uses the GS state (a
// world item always; a car item when textured or untextured-state, else the offline prefetch write ignores blend, DATE
// and FBMSK). C4: an alpha-tested item can discard on the attachment path (KEEP and ZB_ONLY discard the colour, FB_ONLY
// writes it; the depth comes from the pre-pass), except RGB_ONLY, which keeps the destination alpha lane. C5: a blend
// goes there when the fixed-function blend gives the GS result exactly: A and B never Cd, C never Ad (unless A == B, the
// term is then 0), and the post chain not run per fragment (the storage path undoes it on Cd).
gt4::coregs3::present::AttachRoute attach_route(const WorldPush &push, bool car, bool state, bool may_discard,
                                                bool depth_write, bool depth_prepass, bool fragment_post) {
  using gt4::coregs3::present::AttachRoute;
  if (car && state && (push.flags & kCarFlagDate) != 0) return AttachRoute::date;
  if (may_discard && depth_write && !depth_prepass) return AttachRoute::unpaired;
  AttachRoute route = AttachRoute::plain;
  if ((push.flags & (car ? kCarFlagBlend : kWorldFlagBlend)) != 0) {
    if (!state) return AttachRoute::blend_state;
    if (fragment_post) return AttachRoute::blend_post;
    const std::uint32_t equation = push.flags >> 8u;
    const std::uint32_t a = equation & 3u, b = (equation >> 2) & 3u, c = (equation >> 4) & 3u, d = (equation >> 6) & 3u;
    if (a == 1u || b == 1u || (c == 1u && a != b)) return AttachRoute::blend_dst;
    if (d != 1u) route = AttachRoute::plain;              // nothing reads the destination
    else if (a == b || a == 0u) route = AttachRoute::add;  // Cd + (Cs * C >> 7), or Cd
    else route = AttachRoute::subtract;                    // Cd - (Cs * C >> 7), the GS floor of the negative term
  }
  // FBMSK in whole bytes: the pipeline's colour write mask, for an unblended item.
  if (state && push.fbmsk != 0) {
    if (route == AttachRoute::plain && push.fbmsk == 0xFF000000u) route = AttachRoute::mask_rgb;
    else if (route == AttachRoute::plain && push.fbmsk == 0x00FFFFFFu) route = AttachRoute::mask_alpha;
    else return AttachRoute::fbmsk;
  }
  // AFAIL RGB_ONLY: under the RGB mask the alpha byte is never written anyway; unmasked, the two-draw split.
  const std::uint32_t afail = static_cast<std::uint32_t>(push.test >> 12) & 3u;
  if (may_discard && (push.flags & kWorldFlagAlphaTest) != 0 && (push.flags & kWorldFlagAlphaFailKeep) == 0 &&
      afail == 3u) {
    if (route == AttachRoute::plain) return AttachRoute::rgb_only;
    if (route != AttachRoute::mask_rgb) return AttachRoute::afail_rgb;
  }
  return route;
}

struct PresentLayer::Impl {
  PresentConfig config;
  bool initialised = false;
  // The car and world fragment stages run their pixel-interlock variants (ordered display-word writes): the device has
  // the feature and GT4_COREGS3_INTERLOCK is not 0 (the A/B; set in init before the shaders are made).
  bool use_interlock = false;
  // TASK-090 C0: the depth pre-pass for ranges that can discard and write depth (range_can_discard).
  // GT4_COREGS3_DEPTH_PREPASS=0 is the A/B: those ranges then write depth in the early test, discarded or not.
  bool depth_prepass = true;
  // TASK-090 C0: drop the world triangles the VU1 culled as back faces (GT4_COREGS3_BACK_FACES=draw is the A/B).
  bool cull_back_faces = true;
  // TASK-090 Trial Mountain buried car: the back-face rule also culls VU1-skipped (ADC) world triangles that cross the
  // camera plane, facing by the homogeneous determinant (GT4_COREGS3_NEAR_CULL=0 is the A/B).
  bool near_cull = true;
  // TASK-090 Apricot Hill Dunlop arch: an item with no triangle sent to the GS drops every skipped triangle that crosses
  // the camera plane, whatever its facing (GT4_COREGS3_NEAR_UNKNOWN=0 is the A/B).
  bool near_unknown_cull = true;
  // TASK-090 Tokyo noise: the VU1 clips a skipped triangle that crosses its near plane (clip z = 0, the matrix's own
  // z row: w ~ 2 in a race view) and sends the part beyond it as separate small GS packets. Such a triangle is clipped
  // at that plane here and its far part drawn, in place of the two rules above that drop it or draw all of it in front
  // of the camera. Only for an item whose job sent such pieces with its texture: the VU1 does not clip every item
  // (Apricot Hill VBlank 6,250: the items under the Dunlop arch get none, and clipped here they covered the screen)
  // (GT4_COREGS3_NEAR_CLIP=0 is the A/B).
  bool near_clip = true;
  // TASK-090 Apricot Hill Dunlop arch band: a skipped triangle that crosses the camera plane and has an edge longer
  // than half the 16-bit position range is a strip join between two far-apart runs of the mesh, never a surface: the
  // VU1 draws nothing of it (no clip pieces, nothing in CoreGS 2.0). It is dropped whatever its item's other triangles
  // say (GT4_COREGS3_NEAR_SPAN=0 is the A/B).
  bool near_span = true;
  // TASK-090 Trial Mountain buried car: a world item with ZBUF.ZMSK=1 draws without depth write, as the GS does
  // (GT4_COREGS3_WORLD_ZMSK=0 is the A/B: every world item writes depth, as before).
  bool world_zmsk = true;
  // TASK-090 C0: every alpha-test failure discards (KEEP) instead of the item's TEST.AFAIL (GT4_COREGS3_AFAIL=keep,
  // the A/B).
  bool alpha_fail_keep = false;
  // TASK-090 ghost: apply the tapped SCANMSK to car ranges (GT4_COREGS3_SCANMSK=0 is the A/B).
  bool scanmsk = true;

  VkShaderModule vertex_module = VK_NULL_HANDLE;
  VkShaderModule fragment_module = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  VkRenderPass render_pass = VK_NULL_HANDLE;
  // TASK-090 C2: the native colour attachment path. The tick starts in render_pass (depth cleared); a run of attachable
  // items switches to attach_pass (the target's RGBA8 view and the depth, both loaded), and the next storage-image item
  // back to load_pass (depth loaded). Each switch ends the pass and puts a barrier between the two kinds of write.
  bool attach_enabled = false;
  VkRenderPass load_pass = VK_NULL_HANDLE;
  VkRenderPass attach_pass = VK_NULL_HANDLE;
  VkShaderModule car_attach_fragment_module = VK_NULL_HANDLE;
  VkShaderModule world_attach_fragment_module = VK_NULL_HANDLE;
  // [0] depth write, [1] none (ZMSK, or the colour after a pre-pass); [route] plain, add, subtract, mask_rgb, mask_alpha
  // (C5; rgb_only draws mask_rgb then mask_alpha). The depth
  // pre-pass pipelines of the attachment pass (C4) write no colour.
  VkPipeline car_attach[2][5] = {};
  VkPipeline world_attach[2][5] = {};
  VkPipeline car_attach_depth = VK_NULL_HANDLE;
  VkPipeline world_attach_depth = VK_NULL_HANDLE;
  VkImageView pending_attach_view = VK_NULL_HANDLE;
  VkFramebuffer pending_attach_framebuffer = VK_NULL_HANDLE;
  // The attachment pipelines' colour states (set up with attach_pass), indexed as the routes: [0] written, no blend; [1]
  // Cd + source; [2] Cd - source (the alpha lane takes the source As in both); [3] RGB only; [4] alpha only; [5] nothing
  // written (the depth pre-pass).
  static constexpr int kAttachColourStates = 5;
  static constexpr int kAttachDepthState = 5;
  VkPipelineColorBlendAttachmentState attach_blend_attachments[6] = {};
  VkPipelineColorBlendStateCreateInfo attach_blend_states[6] = {};
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkCommandBuffer command = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  // Depth target and its framebuffer, recreated when the composed image's size changes.
  VkImage depth_image = VK_NULL_HANDLE;
  VkDeviceMemory depth_memory = VK_NULL_HANDLE;
  VkImageView depth_view = VK_NULL_HANDLE;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  std::uint32_t depth_width = 0;
  std::uint32_t depth_height = 0;

  // The composed image saved before the first presentation tick of a guest frame. A rate above 60 Hz draws several
  // ticks over the same 60 Hz composed base; restoring the base before every later tick keeps a tick's interpolated
  // cars from leaving ghosts of the previous tick. R32_UINT like the target, no view needed, both images stay GENERAL.
  VkImage base_image = VK_NULL_HANDLE;
  VkDeviceMemory base_memory = VK_NULL_HANDLE;
  std::uint32_t base_width = 0;
  std::uint32_t base_height = 0;
  bool base_general = false;  // the base was transitioned out of UNDEFINED

  // Host-visible vertex buffer, grown as the captured frames need.
  VkBuffer vertex_buffer = VK_NULL_HANDLE;
  VkDeviceMemory vertex_memory = VK_NULL_HANDLE;
  void *vertex_mapped = nullptr;
  VkDeviceSize vertex_capacity = 0;

  // TASK-090 live world: the second pipeline pair, its vertex buffer and the texture atlas.
  bool live_world_enabled = false;
  bool live_world_background = false;  // GT4_COREGS3_WORLD_BACKGROUND=1: draw the sky and far underlay too
  // TASK-090 Seoul sky: a paired 0x00A0 item with only its first key is drawn from that key
  // (WorldShapeStatus::morph_single_key). GT4_COREGS3_A0_SINGLE_KEY=0 leaves it out, as before (A/B).
  bool a0_single_key = true;
  bool live_world_bilinear = true;     // GT4_COREGS3_WORLD_FILTER=nearest is the bilinear A/B
  bool live_world_fog = true;          // GT4_COREGS3_WORLD_FOG=0 is the fog A/B
  // TASK-090 wet look (coregs3_wet_live.hpp): the reflection pass's alpha-only road mask and the sky-picture composite.
  // GT4_COREGS3_WET=0 leaves the pass out, as before (A/B).
  bool live_wet = true;
  bool replace3d = false;              // TASK-090 3D replace: the split checkpoint has no base 3D (see init)
  bool live_world_light = true;        // GT4_COREGS3_WORLD_LIGHT=0 keeps the decoded base colours (the shading A/B)
  bool claim_newest = false;           // GT4_COREGS3_CLAIM=newest: the newest published frame (the A/B of claim_through)
  bool present_debug = false;          // GT4_COREGS3_PRESENT_DEBUG=1: one line per render with the claimed frame
  PhaseTimes timing;                   // GT4_COREGS3_PRESENT_TIMING=1: the build's phases (car_*, world_*)
  PhaseTimes tick_timing{"tick"};      // the draw's phases (tick_*), on the drawing thread
  bool table_verify = false;           // GT4_COREGS3_TABLE_VERIFY=1: compare the pass-filtered tables with all-pass ones
  // TASK-090 speed work: the decoded textures of earlier frames, one cache per table (coregs3_texture_frame.hpp).
  // GT4_COREGS3_DECODE_CACHE=0 decodes every texture every frame (the A/B).
  bool decode_cache_enabled = true;
  // TASK-090 speed work: the decode cache keys on each texture's own blocks (GT4_COREGS3_DECODE_KEY=image: the whole
  // image, the A/B).
  bool decode_footprint_keys = true;
  double replace_min_coverage = 0.98;  // GT4_COREGS3_REPLACE_3D_MIN_COVERAGE (0..1)
  gt4::coregs3::TextureDecodeCache car_decode_cache;
  gt4::coregs3::TextureDecodeCache world_decode_cache;
  gt4::coregs3::CarPairMemory car_pair_memory;  // the car pairing's keys across texture re-packs
  // GT4_COREGS3_PARSE_CACHE=0 copies and parses every record (the A/B).
  bool parse_cache_enabled = true;
  // TASK-090 speed work: what one half of a build (the car table or the world) owns while it runs, so the two halves
  // can run on two threads: the parsed tapped records, the job records a snapshot points into (held while the table
  // reads them), those records by job id (TASK-090 C0: a paired item decodes against the job that emitted its stream,
  // TextureFrameOptions::live_job_records_by_job), and the phase timer it laps.
  struct BuildLane {
    gt4::coregs3::GifParseCache parse_cache;  // the lane's parsed tapped records
    std::vector<std::shared_ptr<const gt4::coregs3::live_world::JobTexture>> tap_keep_alive;
    std::map<std::uint64_t, const gt4::coregs3::VramRecord *> records_by_job;
    PhaseTimes *timing = nullptr;
    const std::map<std::uint64_t, const gt4::coregs3::VramRecord *> *index_records_by_job() {
      records_by_job.clear();
      for (const auto &record : tap_keep_alive) {
        if (record == nullptr || record->texture.windows.empty()) continue;
        // TASK-090 speed work: the content hash the capture leaves at 0 (GT4_COREGS3_LAZY_HASH), computed by the first
        // lane that indexes the record. The record is immutable once stored, so both lanes compute the same value;
        // atomic_ref makes their concurrent writes, and the table's read, well defined.
        std::atomic_ref<std::uint64_t> hash(const_cast<std::uint64_t &>(record->texture.content_hash));
        if (hash.load(std::memory_order_relaxed) == 0)
          hash.store(gt4::coregs3::vram_record_hash(record->texture), std::memory_order_relaxed);
        records_by_job.emplace(record->job, &record->texture);
      }
      return &records_by_job;
    }
  };
  BuildLane car_lane, world_lane;
  PhaseTimes car_timing;  // the car lane's timer, absorbed into `timing` after each build
  // TASK-090 speed work: the car half builds on its own thread while the world builds its tables (GT4_COREGS3_PARALLEL_
  // BUILD=0 builds them one after the other, the A/B).
  bool parallel_build = true;
  std::uint64_t verify_frames = 0, verify_items = 0, verify_differ = 0;
  // Builds a table filtered to `mask` and, in the verify mode, the all-pass table it replaces; counts the differences.
  bool build_filtered_table(const gt4::coregs3::FrameSnapshot &frame, const gt4::coregs3::SlmImage &slm,
                            const std::uint8_t *tap,
                            const std::vector<gt4::coregs3::TapFileRecord> &tap_records,
                            gt4::coregs3::TextureFrameOptions options, std::uint32_t mask,
                            gt4::coregs3::FrameTextureTable &table, gt4::coregs3::TextureFrameCounters &counters,
                            BuildLane &lane, std::string &error) {
    options.pass_mask = mask;
    PhaseTimes &timing = *lane.timing;
    gt4::coregs3::TextureDecodeCache &cache = mask == kCarPassMask ? car_decode_cache : world_decode_cache;
    const auto upkeep_start = std::chrono::steady_clock::now();
    if (decode_cache_enabled) {
      cache.begin_frame();
      options.decode_cache = &cache;
      options.decode_footprint_keys = decode_footprint_keys;
      options.decode_content_keys = false;  // no texture-pack names live; payloads are shared by their pixels
    }
    if (parse_cache_enabled) {
      lane.parse_cache.begin_frame();
      options.parse_cache = &lane.parse_cache;
    }
    if (mask == kCarPassMask) {
      if (car_pair_memory.items.size() > 65536) car_pair_memory.items.clear();  // a bound, never reached in a race
      options.car_pair_memory = &car_pair_memory;
      // GT4_COREGS3_CAR_PAIR_EXACT=0: the first key match, as before the rear-window fix (A/B only).
      static const bool pair_exact = [] {
        const char *text = std::getenv("GT4_COREGS3_CAR_PAIR_EXACT");
        return text == nullptr || std::strcmp(text, "0") != 0;
      }();
      options.car_pair_exact_tex0 = pair_exact;
    }
    const auto call_start = std::chrono::steady_clock::now();
    if (timing.on)
      timing.upkeep_us += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(call_start - upkeep_start).count());
    const bool built = gt4::coregs3::build_frame_texture_table(frame, slm, tap, tap_records, options, table, counters, error);
    if (timing.on)
      timing.call_us += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - call_start).count());
    if (!built) return false;
    timing.add_table(counters);
    // This lane's own sizes only (the other lane may be changing its caches on another thread); absorb() sums them.
    timing.cache_entries = cache.entries.size();
    timing.parse_entries = lane.parse_cache.size();
    timing.cache_hits += counters.decode_cache_hits;
    timing.cache_misses += counters.decode_cache_misses;
    if (!table_verify) return true;
    // The reference build: every pass, no cache (each texture decoded and each record parsed from the frame's own data).
    options.pass_mask = 0xFFFFFFFFu;
    options.decode_cache = nullptr;
    options.parse_cache = nullptr;
    gt4::coregs3::FrameTextureTable all;
    gt4::coregs3::TextureFrameCounters all_counters;
    std::string all_error;
    if (!gt4::coregs3::build_frame_texture_table(frame, slm, tap, tap_records, options, all, all_counters, all_error)) {
      std::fprintf(stderr, "[coregs3] table verify: the all-pass table was refused: %s\n", all_error.c_str());
      return true;
    }
    std::uint64_t compared = 0;
    const std::uint64_t differ = binding_mismatches(frame, table, all, mask, compared);
    ++verify_frames;
    verify_items += compared;
    verify_differ += differ;
    if (differ != 0 || verify_frames % 50 == 0)
      std::fprintf(stderr, "[coregs3] table verify: frame %llu mask 0x%X items %llu differ %llu (total: %llu tables, %llu items, %llu differ)\n",
                   static_cast<unsigned long long>(frame.vblank), mask, static_cast<unsigned long long>(compared),
                   static_cast<unsigned long long>(differ), static_cast<unsigned long long>(verify_frames),
                   static_cast<unsigned long long>(verify_items), static_cast<unsigned long long>(verify_differ));
    return true;
  }
  // TASK-090 dither option (coregs3_dither.hpp): one setting across the offline chain and the live path. In `faithful`
  // the fragment stages apply the captured CT16 present model to the pixels they write (the dither round's model); in
  // `off` they keep the modulated 8-bit colour. The CoreGS 2.0 composed base keeps its own CT16 dither either way.
  gt4::coregs3::DitherMode dither = gt4::coregs3::kDefaultDitherMode;
  // TASK-090 live post chain (hw_coregs3_post.hpp): the two captured multiplies and the CT16 model. On by default since
  // C0 (L5-COREGS3.md at git 1fbd6bf5, "the darker picture"): with the world drawing the tapped GS state its colours are at
  // the game's pre-post level, and the chain runs once over the 3D image when the base carries no 3D (coregs3_post.comp).
  // The 2026-11-11 A/B that kept it opt-in measured an overshoot that came from applying it per fragment, where every
  // blended item read an already multiplied destination. The multiplies have separate measurement switches and an
  // invalid value refuses the layer like the dither option does.
  bool post_enabled = true;    // GT4_COREGS3_POST (0 = the A/B): the game's two full-screen multiplies, on since C0
  bool post_fix127 = true;     // GT4_COREGS3_POST_FIX127=0
  bool post_fix255 = true;     // GT4_COREGS3_POST_FIX255=0
  // Written by the draw (update_post_words), read by the world build's counters: atomic, the build may be elsewhere.
  std::atomic<bool> post_faithful{false};  // the effective faithful mode: the switch is 1 and a frame environment was noted
  std::atomic<bool> post_env_missing_frame{false};  // this frame asked for faithful with no noted dither environment
  std::uint32_t post_words[4] = {0u, 0u, 0u, 0u};  // the packed push word the fragment stages read
  // TASK-090 C0: the base frame the backend handed over has no 3D of its own (core 2's 3D replace ran for it). Then the
  // world and the cars draw in the game's own colour range and the chain runs once over the whole 3D image
  // (`post_pass_words`, coregs3_post.comp); otherwise the fragment stages apply it to the pixels they write.
  std::atomic<bool> base_replaced3d{false};
  bool post_pass_now = false;
  std::uint32_t post_pass_words[4] = {0u, 0u, 0u, 0u};
  // TASK-090 car pass round: the textured + reflection car path. GT4_COREGS3_CAR_TEXTURES=0 keeps the legacy path (lit
  // vertex colour only) byte for byte and is the A/B.
  bool car_textures = true;
  std::atomic<bool> car_pending{false};  // a claimed frame the car table has not been built for yet
  std::uint64_t car_uploaded_vblank = ~0ull;
  // TASK-090 car round diagnostics: GT4_COREGS3_CAR_DEBUG=<captured draw sequence> prints one draw's per-item binding
  // state at build time and dumps its ranges' projected coverage after the build. GT4_COREGS3_CAR_DEBUG_DUMP=<path>
  // writes the projected pixel masks (the `<path>` all-ranges mask and `<path>.refl.pgm` reflection-only mask).
  // TASK-090 speed work: the tick no longer waits for its own submission (GT4_COREGS3_TICK_WAIT=1 restores the wait, the
  // A/B). A barrier at the end of the pass orders its writes before every later command on the queue (the 2D composite,
  // the present copy, the next frame); the next tick's fence wait protects what it rewrites. What needed the finished
  // submission is deferred to that wait: the fragment counters and the temporary target view.
  const bool tick_wait = std::getenv("GT4_COREGS3_TICK_WAIT") != nullptr &&
                         std::strcmp(std::getenv("GT4_COREGS3_TICK_WAIT"), "0") != 0;
  bool submission_pending = false;            // a submission whose fence has not been waited for
  VkImageView pending_target_view = VK_NULL_HANDLE;  // the view that submission uses, destroyed after its wait
  std::int64_t car_debug_sequence = -1;
  std::string car_debug_dump;
  std::atomic<bool> car_debug_reported{false};  // set by the build, read by the draw

  // The car table cache of the newest claimed frame (built on its first presentation tick, under world_mutex).
  struct CarItemState {
    WorldPush push;  // state/texture/flags (columns are filled per tick)
    bool textured = false;
    bool blend = false;
    bool date = false;
    bool depth_write = true;
    bool reflection = false;
    const std::vector<std::uint8_t> *fog = nullptr;  // the reflection item's per-vertex fog, mesh order
    // A 0x0080 pass-through item's emitted RGBA (its paired stream, mesh order; car_passthrough_emitted_colour).
    const std::vector<std::uint32_t> *emitted_rgba = nullptr;
    // The paired stream's per-vertex ADC flags (mesh order; car_adc_cull): a triangle whose kick vertex carries ADC was
    // not drawn by the GS.
    const std::vector<std::uint8_t> *adc = nullptr;
  };
  struct CarDrawState {
    std::uint64_t sequence = 0;
    std::vector<CarItemState> items;
  };
  // TASK-090 speed work: everything one claimed frame's CPU build produces. Two of them: the draw reads `front` (under
  // world_mutex) while the builder fills `back`; a finished build is swapped in under world_mutex. Built on the builder
  // thread (GT4_COREGS3_ASYNC_BUILD, default on) or inline on the first presentation tick of a claimed frame (=0).
  struct FrameBuild {
    gt4::coregs3::FrameSnapshot frame;  // the claimed frame this build is for (the car geometry is drawn from it)
    // Car pass.
    bool car_textures_frame = false;  // the switch in force for the build (the A/B path was built)
    bool car_valid = false;
    std::uint64_t car_built_vblank = ~0ull;
    std::uint32_t car_atlas_refused = 0;    // items whose texture could not be placed in the frame atlas
    std::uint32_t car_binding_refused = 0;  // items the offline car subset refuses (lit-colour prefetch)
    gt4::coregs3::FrameTextureTable car_table;
    std::vector<CarDrawState> car_draws;
    // TASK-090 speed: each car draw's mesh and lighting, built once by the build (they depend only on the captured
    // draw), parallel to car_draws; the tick only places them. Empty when GT4_COREGS3_CAR_MESH_IN_BUILD=0 (the tick
    // builds them itself, as before).
    struct CarMesh {
      bool built = false;
      std::string error;
      gt4::coregs3::Mesh mesh;
      std::vector<gt4::coregs3::ShadedVertex> shades;
      gt4::coregs3::LightCounters lighting;
    };
    std::vector<CarMesh> car_meshes;
    // The job records the car table binds, kept alive for the build (the map points at their texture records).
    std::map<std::uint32_t, std::shared_ptr<const gt4::coregs3::live_world::JobTexture>> car_live_records;
    std::map<std::uint32_t, const gt4::coregs3::VramRecord *> car_live_map;
    // The shared texture atlas of the build (the car and the world pack into the same image).
    // Keyed by the decoded pixels (the table shares one RGBA buffer per content key), not by the sampler: many samplers
    // (one per job image and register state) carry the same pixels, and packing each copy filled the 2048x2048 atlas
    // on High Speed Ring (184,108 items refused). The sampling fields stay per item in the push constants.
    std::map<std::tuple<const std::uint8_t *, std::uint32_t, std::uint32_t>, AtlasPlacement> atlas_placements;
    // TASK-090 C0: every placement by its packed origin (x | y << 16, the push's atlas_origin), for the alpha spans.
    std::unordered_map<std::uint32_t, AtlasPlacement> atlas_by_origin;
    std::uint32_t atlas_x = 0;
    std::uint32_t atlas_y = 0;
    std::uint32_t atlas_row_height = 0;
    std::vector<std::uint8_t> world_atlas_pixels;  // kAtlasWidth x kAtlasHeight x 4, only the used rows are meaningful
                                                   // (GT4_COREGS3_ATLAS_PERSIST=0 only; else the layer's atlas_mirror)
    // TASK-090 speed work, the persistent atlas: the build's serial (entries it uses are marked with it), the serial of
    // the build the ticks drew when it started (whose entries it must not evict), and every entry it uses, which the
    // tick uploads when the GPU image does not hold them yet.
    std::uint64_t atlas_build = 0;
    std::uint64_t atlas_pinned = 0;
    struct AtlasUse {
      gt4::hw::coregs3::AtlasRect rect;
      std::uint64_t serial = 0;
    };
    std::vector<AtlasUse> atlas_uses;
    std::uint32_t world_atlas_used_w = 0;
    std::uint32_t world_atlas_used_h = 0;
    std::vector<TargetCopy> target_copies;  // CT32 placements a live CoreGS 2.0 target may replace (see TargetCopy)
    // TASK-090 pace car wheels: placements of job target copies, keyed by the copy's image view and the sampled
    // rectangle (x0, y0, width, height): two cars' wheels decode to the same stale memory but are different pictures.
    std::map<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, AtlasPlacement>
        job_copy_placements;
    // World passes.
    std::vector<WorldVertex> world_vertices;
    std::vector<WorldRange> world_ranges;
    std::uint64_t world_built_vblank = ~0ull;
    bool world_valid = false;
    // TASK-090 C0: the course coverage of the build (items drawn, items lost to an exclusion or a missing texture).
    std::uint64_t world_items_drawn = 0;
    std::uint64_t world_items_lost = 0;
  };
  FrameBuild builds[2];
  FrameBuild *front = &builds[0];
  FrameBuild *back = &builds[1];
  // The builder thread (GT4_COREGS3_ASYNC_BUILD=0 builds inline instead). build_mutex guards the request state; the
  // claim copies the newest frame into `back` only while the builder is idle.
  bool async_build = true;
  std::thread builder;
  std::mutex build_mutex;
  std::condition_variable build_cv;
  bool build_requested = false;
  bool builder_busy = false;
  bool builder_stop = false;
  std::uint64_t builds_skipped = 0;  // claimed frames the builder was still busy for (the draw kept the previous build)
  // TASK-090 camera cuts: which guest frame the CoreGS 2.0 base shows. A frame V's VU1 jobs run at worker VBlank V + 1
  // and its picture is on screen at V + 3 (measured at the High Speed Ring and Tokyo cuts: the first frame of a new
  // shot is drawn by the base three VBlanks after its capture). The layer draws that frame, so the 3D, the base's 2D
  // and the fades change shot together. GT4_COREGS3_DISPLAY_LAG=<n> sets the offset (2 was the earlier claim).
  std::uint64_t display_lag = 3;
  // The build pipeline (builder thread, car textures on, lag 3 or more): at VBlank W the layer claims frame W - lag + 1
  // and hands it to the builder, so the build has one VBlank before the base shows that frame (note_guest_frame_pipelined).
  // Without it the draw took whichever build had finished, one to three frames behind the base (a black frame after a
  // camera cut, the old shot after it). GT4_COREGS3_PIPELINE=0 restores that behaviour (A/B).
  bool build_pipeline = true;
  bool build_ready = false;    // build_mutex: the builder finished `back` and the claim thread has not swapped it in
  gt4::coregs3::FrameSnapshot claim_snapshot;  // claim thread: the ring's buffers for the frame being claimed
  // Claim thread: what the timeline and the shot test need of a claimed frame not shown yet.
  struct DisplayFrame {
    std::uint64_t vblank = 0;
    std::uint32_t draw_count = 0;
    gt4::coregs3::CameraSnapshot camera;
    gt4::coregs3::TimelineFrame timeline;
  };
  std::deque<DisplayFrame> display_queue;
  DisplayFrame shown_frame;  // claim thread: the frame the base shows now
  double build_wait_ms = 0.0;      // GT4_COREGS3_BUILD_WAIT_MS: how long a VBlank waits for its frame's build
  std::uint64_t pipeline_waits = 0;  // VBlanks that waited for the builder
  double pipeline_wait_ms = 0.0;     // and how long in total
  std::uint64_t builds_behind = 0;   // displayed frames drawn with an older build (the builder did not keep up)
  double cut_wait_ms = 100.0;        // GT4_COREGS3_CUT_WAIT_MS: the wait for a new shot's build (0: none, the A/B)
  // TASK-090 El Capitan freeze: when the newest build is this many VBlanks older than the GS worker (the capture
  // refused the frames since, or the builder is stuck), the layer draws nothing and lets CoreGS 2.0's own 3D show,
  // instead of a frozen picture. GT4_COREGS3_STALE_VBLANKS (0: never, the A/B).
  std::uint64_t stale_vblanks = 30;
  std::atomic<std::uint64_t> last_worker_vblank{0};
  std::atomic<bool> layer_stale{false};
  std::atomic<std::uint64_t> stale_frames{0};  // guest frames the layer stood down for
  std::atomic<bool> shot_mismatch{false};  // the displayed frame's build is of another shot: the layer draws nothing
  std::uint64_t shot_mismatches = 0;  // displayed frames left undrawn for that
  // TASK-090 C0: world items the rule refused for their VU1 program, per raw dispatch (0xFFFFFFFF: no valid run),
  // printed every 600 builds so a session's log names the programs its track still loses. Builder side only.
  std::map<std::uint32_t, std::uint64_t> excluded_programs;
  std::map<std::uint32_t, std::uint64_t> wet_exclusions;  // TASK-090 wet look: dispatch | exclusion << 16
  // TASK-090 C0: the shape rule's refusals over the session by (program << 8 | WorldShapeStatus), reported with the
  // excluded programs.
  std::map<std::uint64_t, std::uint64_t> shape_refusals;
  std::uint64_t builds_done = 0;
  std::vector<std::uint8_t> car_tap_data;
  std::vector<gt4::coregs3::TapFileRecord> car_tap_records;
  std::vector<CarRange> car_ranges;
  std::uint64_t car_emitted_missing = 0;
  std::uint64_t car_adc_culled = 0;  // car triangles left out because the VU1 kicked them with ADC (not drawn by the GS)  // pass-through vertices past their emitted RGBA (decoded colour kept)

  VkShaderModule car_vertex_module = VK_NULL_HANDLE;
  VkShaderModule car_fragment_module = VK_NULL_HANDLE;
  VkPipeline car_pipeline = VK_NULL_HANDLE;        // textured car: depth test GEQUAL, depth write
  VkPipeline car_nodepth_pipeline = VK_NULL_HANDLE;  // ZBUF.ZMSK=1 items (reflection, alpha-only glass/shadow)
  // TASK-090 C0: the car depth pre-pass (alpha test and DATE, late depth tests, no colour), before the colour draw on
  // car_nodepth_pipeline.
  VkShaderModule car_depth_fragment_module = VK_NULL_HANDLE;
  VkPipeline car_depth_pipeline = VK_NULL_HANDLE;
  VkShaderModule world_vertex_module = VK_NULL_HANDLE;
  VkShaderModule world_fragment_module = VK_NULL_HANDLE;
  VkPipeline world_pipeline = VK_NULL_HANDLE;      // depth test GEQUAL, depth write
  VkPipeline world_sky_pipeline = VK_NULL_HANDLE;  // the sky background: no depth test, no depth write
  // TASK-090 C0: the world depth pre-pass (alpha test, late depth tests, no colour) and the colour draw after it
  // (GEQUAL, no depth write).
  VkShaderModule world_depth_fragment_module = VK_NULL_HANDLE;
  VkPipeline world_depth_pipeline = VK_NULL_HANDLE;
  VkPipeline world_nodepth_pipeline = VK_NULL_HANDLE;
  // TASK-090 C0: the post chain as one compute pass over the 3D image (coregs3_post.comp), used when the base frame
  // carries no 3D of its own (the 3D replace); its layout is the set above with a 16-byte push word.
  VkShaderModule post_compute_module = VK_NULL_HANDLE;
  VkPipelineLayout post_pipeline_layout = VK_NULL_HANDLE;
  VkPipeline post_pipeline = VK_NULL_HANDLE;
  // TASK-090 C0: the target copy (coregs3_target_copy.comp): a CoreGS 2.0 target (binding 0, R32_UINT) into the atlas
  // (binding 1), one descriptor set per copy of a tick.
  VkShaderModule target_copy_module = VK_NULL_HANDLE;
  VkDescriptorSetLayout target_copy_set_layout = VK_NULL_HANDLE;
  VkPipelineLayout target_copy_pipeline_layout = VK_NULL_HANDLE;
  VkPipeline target_copy_pipeline = VK_NULL_HANDLE;
  VkDescriptorPool target_copy_pool = VK_NULL_HANDLE;
  VkDescriptorSet target_copy_sets[kMaxTargetCopies] = {};
  // TASK-090 wet look: coregs3_wet.comp (the alpha clear and the sky-picture composite) on the target copy's two-image
  // set layout (binding 0 the CoreGS 2.0 picture, binding 1 the display image), with its own set from the same pool.
  VkShaderModule wet_module = VK_NULL_HANDLE;
  VkPipelineLayout wet_pipeline_layout = VK_NULL_HANDLE;
  VkPipeline wet_pipeline = VK_NULL_HANDLE;
  VkDescriptorSet wet_set = VK_NULL_HANDLE;
  // The picture of a composite that samples GS memory (wet_live::Composite::texels): a 256x256 R32_UINT image filled
  // from a mapped staging buffer before the tick's render pass. Created on first use.
  VkImage wet_picture_image = VK_NULL_HANDLE;
  VkDeviceMemory wet_picture_memory = VK_NULL_HANDLE;
  VkImageView wet_picture_view = VK_NULL_HANDLE;
  VkBuffer wet_staging = VK_NULL_HANDLE;
  VkDeviceMemory wet_staging_memory = VK_NULL_HANDLE;
  void *wet_staging_mapped = nullptr;
  bool wet_picture_general = false;
  // This tick's plan (prepare_wet, before the render pass; record_wet uses it inside): whether the composite runs, its
  // push block and the picture's view.
  bool wet_planned = false;
  gt4::coregs3::wet_live::Push wet_push;
  VkImageView wet_plan_view = VK_NULL_HANDLE;
  VkBuffer world_vertex_buffer = VK_NULL_HANDLE;
  VkDeviceMemory world_vertex_memory = VK_NULL_HANDLE;
  void *world_vertex_mapped = nullptr;
  VkDeviceSize world_vertex_capacity = 0;
  VkImage atlas_image = VK_NULL_HANDLE;
  VkDeviceMemory atlas_memory = VK_NULL_HANDLE;
  VkImageView atlas_view = VK_NULL_HANDLE;
  VkBuffer atlas_staging = VK_NULL_HANDLE;
  VkDeviceMemory atlas_staging_memory = VK_NULL_HANDLE;
  void *atlas_staging_mapped = nullptr;
  bool atlas_general = false;  // the atlas was transitioned to GENERAL and copied at least once
  // TASK-090 speed work: the persistent atlas (hw_coregs3_atlas.hpp). Textures keep their place across builds and the
  // tick uploads only the rectangles the GPU image does not hold. GT4_COREGS3_ATLAS_PERSIST=0 packs and uploads the
  // whole atlas every build, as before (the A/B).
  bool atlas_persistent = true;
  gt4::hw::coregs3::PersistentAtlas atlas_table{kAtlasWidth, kAtlasHeight};
  std::vector<std::uint8_t> atlas_mirror;  // kAtlasWidth x kAtlasHeight x 4: every placed entry's pixels (builder writes)
  std::uint64_t atlas_build_serial = 0;    // builder side: the last build serial handed out
  std::uint64_t atlas_unique_serial = 0;   // builder side: keys of entries that are never shared
  std::atomic<std::uint64_t> front_atlas_build{0};  // the atlas serial of `front`, stored at every swap
  // Drawing side: the serial whose pixels the GPU image holds at each entry origin (x | y << 16).
  std::unordered_map<std::uint32_t, std::uint64_t> atlas_resident;
  // Rectangles and bytes uploaded (persistent mode); written by the drawing side, read by the builder's report.
  std::atomic<std::uint64_t> atlas_uploads{0}, atlas_upload_bytes{0}, atlas_staging_overflows{0};
  // TASK-090 car round: the exact written-fragment counters of the fragment stages (a storage buffer at binding 2,
  // std430: word 0 = the car's reflection ranges, word 1 = the world, word 2 = reflection DATE failures, word 3 =
  // reflection fragments that reached the stage). The GS/offline control counts fragments the passes actually wrote,
  // after the alpha test, DATE and the depth test, so an occlusion query cannot supply it (it counts depth-passing
  // samples and, on this driver, only the last begin/end span). The buffer is host-visible and coherent: draw_tick
  // reads it after the fence and zeroes it for the next submission.
  VkBuffer fragment_count_buffer = VK_NULL_HANDLE;
  VkDeviceMemory fragment_count_memory = VK_NULL_HANDLE;
  void *fragment_count_mapped = nullptr;
  std::uint64_t last_reflection_written = 0;      // fragments the car reflection ranges wrote in the last tick
  std::uint64_t last_world_written = 0;           // fragments the world ranges wrote in the last tick
  std::uint64_t last_reflection_date_failed = 0;  // reflection fragments the DATE test discarded
  std::uint64_t last_reflection_entered = 0;      // reflection fragments that reached the stage (passed depth)

  // The world build of the newest claimed frame. Written by note_guest_frame (the claim thread) and read by render; one
  // mutex covers both sides. The texture table is local to the build (the ranges hold copies of what they need).
  std::mutex world_mutex;
  std::uint64_t world_uploaded_vblank = ~0ull;
  bool world_pending = false;  // a claimed frame the world has not been built for yet
  std::uint64_t last_world_samples = 0;  // occlusion-query samples of the last tick's world draws
  std::uint64_t last_reflection_samples = 0;  // fragments the car reflection ranges wrote (the fragment counter)
  std::uint32_t last_world_draw_calls = 0;
  // The empty base SLM image: the live world decodes only the windows a job's own record carries, so a texture page the
  // capture does not cover is refused by the decoder instead of reading stale bytes.
  gt4::coregs3::SlmImage world_base_slm;

  // Reused between frames: the claim swaps the ring's buffers into these vectors, and build_frame refills them.
  gt4::coregs3::FrameSnapshot frame;
  bool has_frame = false;      // at least one complete frame was claimed
  bool frame_drew_any = false;  // a tick of this guest frame already saved the composed base image
  std::vector<PresentVertex> vertices;
  std::vector<DrawRange> ranges;
  std::vector<gt4::coregs3::DrawTransform> transforms;  // the presentation instant's per-object matrices

  void destroy_depth() {
    if (framebuffer != VK_NULL_HANDLE) gt4_hwd_vkDestroyFramebuffer(config.device, framebuffer, nullptr);
    if (depth_view != VK_NULL_HANDLE) gt4_hwd_vkDestroyImageView(config.device, depth_view, nullptr);
    if (depth_image != VK_NULL_HANDLE) gt4_hwd_vkDestroyImage(config.device, depth_image, nullptr);
    if (depth_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(config.device, depth_memory, nullptr);
    framebuffer = VK_NULL_HANDLE;
    depth_view = VK_NULL_HANDLE;
    depth_image = VK_NULL_HANDLE;
    depth_memory = VK_NULL_HANDLE;
    depth_width = 0;
    depth_height = 0;
  }

  void destroy_wet_picture() {
    if (wet_picture_view != VK_NULL_HANDLE) gt4_hwd_vkDestroyImageView(config.device, wet_picture_view, nullptr);
    if (wet_picture_image != VK_NULL_HANDLE) gt4_hwd_vkDestroyImage(config.device, wet_picture_image, nullptr);
    if (wet_picture_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(config.device, wet_picture_memory, nullptr);
    if (wet_staging_mapped != nullptr) gt4_hwd_vkUnmapMemory(config.device, wet_staging_memory);
    if (wet_staging != VK_NULL_HANDLE) gt4_hwd_vkDestroyBuffer(config.device, wet_staging, nullptr);
    if (wet_staging_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(config.device, wet_staging_memory, nullptr);
    wet_picture_view = VK_NULL_HANDLE;
    wet_picture_image = VK_NULL_HANDLE;
    wet_picture_memory = VK_NULL_HANDLE;
    wet_staging_mapped = nullptr;
    wet_staging = VK_NULL_HANDLE;
    wet_staging_memory = VK_NULL_HANDLE;
    wet_picture_general = false;
  }

  // TASK-090 wet look: the GS-memory picture's image and staging buffer (see wet_picture_image).
  bool ensure_wet_picture(std::string &error) {
    if (wet_picture_view != VK_NULL_HANDLE) return true;
    constexpr std::uint32_t side = 1u << gt4::coregs3::wet_live::kMaxPictureLog2;
    VkPhysicalDeviceMemoryProperties memory{};
    gt4_hwd_vkGetPhysicalDeviceMemoryProperties(config.physical, &memory);
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = kTargetFormat;
    image_info.extent = {side, side, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkMemoryRequirements requirements{};
    std::uint32_t type = 0;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    if (gt4_hwd_vkCreateImage(config.device, &image_info, nullptr, &wet_picture_image) != VK_SUCCESS) goto failed;
    gt4_hwd_vkGetImageMemoryRequirements(config.device, wet_picture_image, &requirements);
    if (!find_memory_type(memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type)) goto failed;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &allocate, nullptr, &wet_picture_memory) != VK_SUCCESS ||
        gt4_hwd_vkBindImageMemory(config.device, wet_picture_image, wet_picture_memory, 0) != VK_SUCCESS)
      goto failed;
    view_info.image = wet_picture_image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = kTargetFormat;
    view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (gt4_hwd_vkCreateImageView(config.device, &view_info, nullptr, &wet_picture_view) != VK_SUCCESS) goto failed;
    buffer_info.size = static_cast<VkDeviceSize>(side) * side * 4u;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (gt4_hwd_vkCreateBuffer(config.device, &buffer_info, nullptr, &wet_staging) != VK_SUCCESS) goto failed;
    gt4_hwd_vkGetBufferMemoryRequirements(config.device, wet_staging, &requirements);
    if (!find_memory_type(memory, requirements.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, type))
      goto failed;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &allocate, nullptr, &wet_staging_memory) != VK_SUCCESS ||
        gt4_hwd_vkBindBufferMemory(config.device, wet_staging, wet_staging_memory, 0) != VK_SUCCESS ||
        gt4_hwd_vkMapMemory(config.device, wet_staging_memory, 0, VK_WHOLE_SIZE, 0, &wet_staging_mapped) != VK_SUCCESS)
      goto failed;
    return true;
  failed:
    error = "the CoreGS 3.0 wet-look picture image could not be created";
    destroy_wet_picture();
    return false;
  }

  void destroy_base() {
    if (base_image != VK_NULL_HANDLE) gt4_hwd_vkDestroyImage(config.device, base_image, nullptr);
    if (base_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(config.device, base_memory, nullptr);
    base_image = VK_NULL_HANDLE;
    base_memory = VK_NULL_HANDLE;
    base_width = 0;
    base_height = 0;
    base_general = false;
  }

  void destroy_vertex_buffer() {
    if (vertex_mapped != nullptr) {
      gt4_hwd_vkUnmapMemory(config.device, vertex_memory);
      vertex_mapped = nullptr;
    }
    if (vertex_buffer != VK_NULL_HANDLE) gt4_hwd_vkDestroyBuffer(config.device, vertex_buffer, nullptr);
    if (vertex_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(config.device, vertex_memory, nullptr);
    vertex_buffer = VK_NULL_HANDLE;
    vertex_memory = VK_NULL_HANDLE;
    vertex_capacity = 0;
  }

  // Releases the live world's Vulkan objects. The pipelines and shader modules go before the pipeline layout that owns
  // them, which shutdown() destroys next.
  void destroy_world() {
    const VkDevice device = config.device;
    if (device == VK_NULL_HANDLE) return;
    if (atlas_staging_mapped != nullptr) {
      gt4_hwd_vkUnmapMemory(device, atlas_staging_memory);
      atlas_staging_mapped = nullptr;
    }
    if (atlas_staging != VK_NULL_HANDLE) gt4_hwd_vkDestroyBuffer(device, atlas_staging, nullptr);
    if (atlas_staging_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(device, atlas_staging_memory, nullptr);
    if (atlas_view != VK_NULL_HANDLE) gt4_hwd_vkDestroyImageView(device, atlas_view, nullptr);
    if (atlas_image != VK_NULL_HANDLE) gt4_hwd_vkDestroyImage(device, atlas_image, nullptr);
    if (atlas_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(device, atlas_memory, nullptr);
    atlas_staging = VK_NULL_HANDLE;
    atlas_staging_memory = VK_NULL_HANDLE;
    atlas_view = VK_NULL_HANDLE;
    atlas_image = VK_NULL_HANDLE;
    atlas_memory = VK_NULL_HANDLE;
    atlas_general = false;
    atlas_resident.clear();
    if (world_vertex_mapped != nullptr) {
      gt4_hwd_vkUnmapMemory(device, world_vertex_memory);
      world_vertex_mapped = nullptr;
    }
    if (world_vertex_buffer != VK_NULL_HANDLE) gt4_hwd_vkDestroyBuffer(device, world_vertex_buffer, nullptr);
    if (world_vertex_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(device, world_vertex_memory, nullptr);
    world_vertex_buffer = VK_NULL_HANDLE;
    world_vertex_memory = VK_NULL_HANDLE;
    world_vertex_capacity = 0;
    if (car_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, car_pipeline, nullptr);
    if (car_nodepth_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, car_nodepth_pipeline, nullptr);
    if (car_vertex_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, car_vertex_module, nullptr);
    if (car_fragment_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, car_fragment_module, nullptr);
    if (car_depth_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, car_depth_pipeline, nullptr);
    if (car_depth_fragment_module != VK_NULL_HANDLE)
      gt4_hwd_vkDestroyShaderModule(device, car_depth_fragment_module, nullptr);
    car_depth_pipeline = VK_NULL_HANDLE;
    car_depth_fragment_module = VK_NULL_HANDLE;
    car_pipeline = VK_NULL_HANDLE;
    car_nodepth_pipeline = VK_NULL_HANDLE;
    car_vertex_module = VK_NULL_HANDLE;
    car_fragment_module = VK_NULL_HANDLE;
    if (world_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, world_pipeline, nullptr);
    if (world_sky_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, world_sky_pipeline, nullptr);
    if (world_vertex_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, world_vertex_module, nullptr);
    if (world_fragment_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, world_fragment_module, nullptr);
    if (world_depth_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, world_depth_pipeline, nullptr);
    if (world_nodepth_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, world_nodepth_pipeline, nullptr);
    if (world_depth_fragment_module != VK_NULL_HANDLE)
      gt4_hwd_vkDestroyShaderModule(device, world_depth_fragment_module, nullptr);
    world_depth_pipeline = VK_NULL_HANDLE;
    world_nodepth_pipeline = VK_NULL_HANDLE;
    world_depth_fragment_module = VK_NULL_HANDLE;
    world_pipeline = VK_NULL_HANDLE;
    world_sky_pipeline = VK_NULL_HANDLE;
    world_vertex_module = VK_NULL_HANDLE;
    world_fragment_module = VK_NULL_HANDLE;
    for (int write = 0; write < 2; ++write)
      for (int route = 0; route < kAttachColourStates; ++route)
        for (VkPipeline *attach : {&car_attach[write][route], &world_attach[write][route]}) {
          if (*attach != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, *attach, nullptr);
          *attach = VK_NULL_HANDLE;
        }
    for (VkPipeline *attach : {&car_attach_depth, &world_attach_depth}) {
      if (*attach != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, *attach, nullptr);
      *attach = VK_NULL_HANDLE;
    }
    for (VkShaderModule *attach : {&car_attach_fragment_module, &world_attach_fragment_module}) {
      if (*attach != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, *attach, nullptr);
      *attach = VK_NULL_HANDLE;
    }
  }

  void destroy_fragment_counter() {
    const VkDevice device = config.device;
    if (device == VK_NULL_HANDLE) return;
    if (fragment_count_mapped != nullptr) {
      gt4_hwd_vkUnmapMemory(device, fragment_count_memory);
      fragment_count_mapped = nullptr;
    }
    if (fragment_count_buffer != VK_NULL_HANDLE) gt4_hwd_vkDestroyBuffer(device, fragment_count_buffer, nullptr);
    if (fragment_count_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(device, fragment_count_memory, nullptr);
    fragment_count_buffer = VK_NULL_HANDLE;
    fragment_count_memory = VK_NULL_HANDLE;
  }

  void stop_builder() {
    {
      const std::lock_guard<std::mutex> lock(build_mutex);
      builder_stop = true;
    }
    build_cv.notify_all();
    if (builder.joinable()) builder.join();
  }

  void shutdown() {
    stop_builder();
    const VkDevice device = config.device;
    if (device == VK_NULL_HANDLE) return;
    finish_pending_submission();
    destroy_depth();
    destroy_base();
    destroy_wet_picture();
    destroy_world();
    destroy_fragment_counter();
    destroy_vertex_buffer();
    if (pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, pipeline, nullptr);
    if (post_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, post_pipeline, nullptr);
    if (post_pipeline_layout != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipelineLayout(device, post_pipeline_layout, nullptr);
    if (post_compute_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, post_compute_module, nullptr);
    post_pipeline = VK_NULL_HANDLE;
    post_pipeline_layout = VK_NULL_HANDLE;
    post_compute_module = VK_NULL_HANDLE;
    if (wet_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, wet_pipeline, nullptr);
    if (wet_pipeline_layout != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipelineLayout(device, wet_pipeline_layout, nullptr);
    if (wet_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, wet_module, nullptr);
    wet_pipeline = VK_NULL_HANDLE;
    wet_pipeline_layout = VK_NULL_HANDLE;
    wet_module = VK_NULL_HANDLE;
    wet_set = VK_NULL_HANDLE;  // freed with target_copy_pool
    if (target_copy_pipeline != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipeline(device, target_copy_pipeline, nullptr);
    if (target_copy_pipeline_layout != VK_NULL_HANDLE)
      gt4_hwd_vkDestroyPipelineLayout(device, target_copy_pipeline_layout, nullptr);
    if (target_copy_pool != VK_NULL_HANDLE) gt4_hwd_vkDestroyDescriptorPool(device, target_copy_pool, nullptr);
    if (target_copy_set_layout != VK_NULL_HANDLE)
      gt4_hwd_vkDestroyDescriptorSetLayout(device, target_copy_set_layout, nullptr);
    if (target_copy_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, target_copy_module, nullptr);
    target_copy_pipeline = VK_NULL_HANDLE;
    target_copy_pipeline_layout = VK_NULL_HANDLE;
    target_copy_pool = VK_NULL_HANDLE;
    target_copy_set_layout = VK_NULL_HANDLE;
    target_copy_module = VK_NULL_HANDLE;
    for (VkDescriptorSet &set : target_copy_sets) set = VK_NULL_HANDLE;
    if (render_pass != VK_NULL_HANDLE) gt4_hwd_vkDestroyRenderPass(device, render_pass, nullptr);
    if (load_pass != VK_NULL_HANDLE) gt4_hwd_vkDestroyRenderPass(device, load_pass, nullptr);
    if (attach_pass != VK_NULL_HANDLE) gt4_hwd_vkDestroyRenderPass(device, attach_pass, nullptr);
    load_pass = VK_NULL_HANDLE;
    attach_pass = VK_NULL_HANDLE;
    if (pipeline_layout != VK_NULL_HANDLE) gt4_hwd_vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
    if (descriptor_pool != VK_NULL_HANDLE) gt4_hwd_vkDestroyDescriptorPool(device, descriptor_pool, nullptr);
    if (set_layout != VK_NULL_HANDLE) gt4_hwd_vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
    if (vertex_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, vertex_module, nullptr);
    if (fragment_module != VK_NULL_HANDLE) gt4_hwd_vkDestroyShaderModule(device, fragment_module, nullptr);
    if (fence != VK_NULL_HANDLE) gt4_hw_vkDestroyFence(device, fence, nullptr);
    if (command_pool != VK_NULL_HANDLE) gt4_hw_vkDestroyCommandPool(device, command_pool, nullptr);
    pipeline = VK_NULL_HANDLE;
    render_pass = VK_NULL_HANDLE;
    pipeline_layout = VK_NULL_HANDLE;
    descriptor_pool = VK_NULL_HANDLE;
    set_layout = VK_NULL_HANDLE;
    vertex_module = VK_NULL_HANDLE;
    fragment_module = VK_NULL_HANDLE;
    fence = VK_NULL_HANDLE;
    command = VK_NULL_HANDLE;
    command_pool = VK_NULL_HANDLE;
    descriptor_set = VK_NULL_HANDLE;
    initialised = false;
  }

  // TASK-090 C0: the post chain's compute pass (coregs3_post.comp): binding 0 of the present set, a 16-byte push word.
  bool create_post_pipeline(std::string &error) {
    if (!make_shader(hwgs::shaders::coregs3_post_compute_words, hwgs::shaders::coregs3_post_compute_word_count,
                     post_compute_module, error))
      return false;
    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push.offset = 0;
    push.size = sizeof(post_pass_words);
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push;
    if (gt4_hwd_vkCreatePipelineLayout(config.device, &layout_info, nullptr, &post_pipeline_layout) != VK_SUCCESS) {
      error = "vkCreatePipelineLayout failed for the CoreGS 3.0 post pass";
      return false;
    }
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = post_compute_module;
    info.stage.pName = "main";
    info.layout = post_pipeline_layout;
    if (gt4_hwd_vkCreateComputePipelines(config.device, VK_NULL_HANDLE, 1, &info, nullptr, &post_pipeline) !=
        VK_SUCCESS) {
      error = "vkCreateComputePipelines failed for the CoreGS 3.0 post pass";
      return false;
    }
    return true;
  }

  // TASK-090 C0: the target copy pass (coregs3_target_copy.comp) with its own two-image set layout and a small pool of
  // sets, one per copy a tick records (updated after the previous tick's fence, like the present set).
  bool create_target_copy_pipeline(std::string &error) {
    if (!make_shader(hwgs::shaders::coregs3_target_copy_compute_words,
                     hwgs::shaders::coregs3_target_copy_compute_word_count, target_copy_module, error))
      return false;
    VkDescriptorSetLayoutBinding bindings[2]{};
    for (std::uint32_t index = 0; index < 2; ++index) {
      bindings[index].binding = index;
      bindings[index].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      bindings[index].descriptorCount = 1;
      bindings[index].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 2;
    set_info.pBindings = bindings;
    if (gt4_hwd_vkCreateDescriptorSetLayout(config.device, &set_info, nullptr, &target_copy_set_layout) != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout failed for the CoreGS 3.0 target copy";
      return false;
    }
    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push.offset = 0;
    push.size = 28;  // uvec4 source, uvec2 destination, float scale
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &target_copy_set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push;
    if (gt4_hwd_vkCreatePipelineLayout(config.device, &layout_info, nullptr, &target_copy_pipeline_layout) !=
        VK_SUCCESS) {
      error = "vkCreatePipelineLayout failed for the CoreGS 3.0 target copy";
      return false;
    }
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = target_copy_module;
    info.stage.pName = "main";
    info.layout = target_copy_pipeline_layout;
    if (gt4_hwd_vkCreateComputePipelines(config.device, VK_NULL_HANDLE, 1, &info, nullptr, &target_copy_pipeline) !=
        VK_SUCCESS) {
      error = "vkCreateComputePipelines failed for the CoreGS 3.0 target copy";
      return false;
    }
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u * (kMaxTargetCopies + 1u)};
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = kMaxTargetCopies + 1u;  // the copies' sets and the wet pass's
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = &pool_size;
    if (gt4_hwd_vkCreateDescriptorPool(config.device, &pool_info, nullptr, &target_copy_pool) != VK_SUCCESS) {
      error = "vkCreateDescriptorPool failed for the CoreGS 3.0 target copy";
      return false;
    }
    VkDescriptorSetLayout layouts[kMaxTargetCopies];
    for (VkDescriptorSetLayout &layout : layouts) layout = target_copy_set_layout;
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = target_copy_pool;
    allocate.descriptorSetCount = kMaxTargetCopies;
    allocate.pSetLayouts = layouts;
    if (gt4_hwd_vkAllocateDescriptorSets(config.device, &allocate, target_copy_sets) != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets failed for the CoreGS 3.0 target copy";
      return false;
    }
    return create_wet_pipeline(error);
  }

  // TASK-090 wet look: coregs3_wet.comp on the target copy's set layout, 64 push bytes (wet_live::Push).
  bool create_wet_pipeline(std::string &error) {
    if (!make_shader(hwgs::shaders::coregs3_wet_compute_words, hwgs::shaders::coregs3_wet_compute_word_count,
                     wet_module, error))
      return false;
    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push.offset = 0;
    push.size = sizeof(gt4::coregs3::wet_live::Push);
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &target_copy_set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push;
    if (gt4_hwd_vkCreatePipelineLayout(config.device, &layout_info, nullptr, &wet_pipeline_layout) != VK_SUCCESS) {
      error = "vkCreatePipelineLayout failed for the CoreGS 3.0 wet pass";
      return false;
    }
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = wet_module;
    info.stage.pName = "main";
    info.layout = wet_pipeline_layout;
    if (gt4_hwd_vkCreateComputePipelines(config.device, VK_NULL_HANDLE, 1, &info, nullptr, &wet_pipeline) !=
        VK_SUCCESS) {
      error = "vkCreateComputePipelines failed for the CoreGS 3.0 wet pass";
      return false;
    }
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = target_copy_pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &target_copy_set_layout;
    if (gt4_hwd_vkAllocateDescriptorSets(config.device, &allocate, &wet_set) != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets failed for the CoreGS 3.0 wet pass";
      return false;
    }
    return true;
  }

  // TASK-090 wet look (coregs3_wet_live.hpp): after the course, the game clears the frame's alpha, draws the reflection
  // pass's items into the alpha alone (the road's reflection strength) and adds a small sky picture, rendered this frame
  // by the GS, in proportion to that alpha; the post chain then brightens it with the rest. The present does the same
  // with the composite CoreGS 2.0 noted and its live target as the picture. It needs the base without its 3D (the post
  // chain then runs once after this; otherwise the world's fragments are already brightened and the base carries the
  // game's own wet look), a noted composite and a live target; a tick without one of them leaves the wet ranges out,
  // counted. Called inside the world's render pass, it leaves the storage pass open.
  // TASK-090 wet look: this tick's plan, decided before the render pass (a GS-memory picture is uploaded here).
  void prepare_wet(const FrameBuild &fb, std::uint32_t width, std::uint32_t height) {
    wet_planned = false;
    wet_plan_view = VK_NULL_HANDLE;
    if (!live_world_enabled || !fb.world_valid || wet_pipeline == VK_NULL_HANDLE) return;
    bool any_wet = false;
    for (const WorldRange &range : fb.world_ranges) any_wet = any_wet || range.wet;
    if (!any_wet) return;
    auto &counters = gt4::coregs3::present::mutable_counters();
    if (!post_pass_now) {
      ++counters.wet_base_3d;
      return;
    }
    const gt4::coregs3::live_world::WetNote note = gt4::coregs3::live_world::wet_composite();
    const gt4::coregs3::live_world::FrameEnv env = gt4::coregs3::live_world::frame_env();
    const gt4::coregs3::wet_live::Composite &composite = note.composite;
    if (!composite.valid || !env.valid || env.native_width == 0 || env.native_height == 0) {
      ++counters.wet_no_composite;
      return;
    }
    const std::uint32_t tbp = static_cast<std::uint32_t>(composite.tex0 & 0x3FFFu);
    const std::uint32_t tbw = static_cast<std::uint32_t>((composite.tex0 >> 14) & 0x3Fu);
    const std::uint32_t tw = static_cast<std::uint32_t>((composite.tex0 >> 26) & 0xFu);
    const std::uint32_t th = static_cast<std::uint32_t>((composite.tex0 >> 30) & 0xFu);
    gt4::hw::coregs3::RenderTargetImage picture;
    if (!composite.texels.empty()) {
      // A picture in GS memory: its texels, read by CoreGS 2.0 at the batch, into the present's own image.
      std::string error;
      if (composite.texels.size() != (std::size_t{1} << (tw + th)) || !ensure_wet_picture(error)) {
        ++counters.wet_no_target;
        return;
      }
      const std::uint32_t side = 1u << gt4::coregs3::wet_live::kMaxPictureLog2;
      const std::uint32_t w = 1u << tw, h = 1u << th;
      for (std::uint32_t row = 0; row < h; ++row)
        std::memcpy(static_cast<std::uint8_t *>(wet_staging_mapped) + static_cast<std::size_t>(row) * side * 4u,
                    composite.texels.data() + static_cast<std::size_t>(row) * w, static_cast<std::size_t>(w) * 4u);
      VkImageMemoryBarrier to_transfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      to_transfer.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
      to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      to_transfer.oldLayout = wet_picture_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
      to_transfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_transfer.image = wet_picture_image;
      to_transfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                  nullptr, 0, nullptr, 1, &to_transfer);
      VkBufferImageCopy region{};
      region.bufferRowLength = side;
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageExtent = {w, h, 1};
      gt4_hwd_vkCmdCopyBufferToImage(command, wet_staging, wet_picture_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                     &region);
      VkImageMemoryBarrier to_shader = to_transfer;
      to_shader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      to_shader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      to_shader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      to_shader.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                  nullptr, 0, nullptr, 1, &to_shader);
      wet_picture_general = true;
      picture.view = reinterpret_cast<std::uint64_t>(wet_picture_view);
      picture.scale = 1;
    } else if (!config.render_target || tw > 10 || th > 10 ||
               !config.render_target(tbp, tbw, 0u, 0u, 0u, 1u << tw, 1u << th, picture) || picture.view == 0) {
      ++counters.wet_no_target;
      if (present_debug)
        std::fprintf(stderr, "[coregs3] wet look: no live target for TEX0 %016llX (TBP 0x%04X TBW %u %ux%u)\n",
                     static_cast<unsigned long long>(composite.tex0), tbp, tbw, 1u << tw, 1u << th);
      return;
    }
    wet_planned = true;
    wet_plan_view = reinterpret_cast<VkImageView>(picture.view);
    wet_push = gt4::coregs3::wet_live::composite_push(composite, width, height, env.native_width, env.native_height,
                                                      picture.scale);
    if (present_debug)
      std::fprintf(stderr,
                   "[coregs3] wet look: TEX0 %016llX %s sprites %u colour %u,%u,%u,%u screen %d,%d..%d,%d uv %d,%d..%d,%d "
                   "after alpha %s %u\n",
                   static_cast<unsigned long long>(composite.tex0), composite.texels.empty() ? "target" : "memory",
                   composite.sprites, composite.rgba[0], composite.rgba[1], composite.rgba[2], composite.rgba[3],
                   composite.x0, composite.y0, composite.x1, composite.y1, composite.u0, composite.v0, composite.u1,
                   composite.v1, composite.after_alpha_known ? "noted" : "not noted", composite.after_alpha);
  }

  // TASK-090 wet look (coregs3_wet_live.hpp): after the course, the game clears the frame's alpha, draws the reflection
  // pass's items into the alpha alone (the road's reflection strength) and adds a small sky picture, rendered this frame
  // by the GS or uploaded, in proportion to that alpha; the post chain then brightens it with the rest. The present does
  // the same with the composite CoreGS 2.0 noted (prepare_wet's plan). Without a plan (the base still has its 3D, no
  // noted composite, no picture) the wet ranges are left out, counted. Called inside the world's render pass, it leaves
  // the storage pass open.
  template <typename UseAttach, typename DrawRange, typename BindWorld>
  void record_wet(const FrameBuild &fb, std::uint32_t width, std::uint32_t height, UseAttach &use_attach,
                  DrawRange &draw_world_range, BindWorld &bind_world, bool &in_attach, VkPipeline &bound_pipeline,
                  VkImageView display_view) {
    if (!wet_planned) return;
    std::uint64_t wet_count = 0;
    for (const WorldRange &range : fb.world_ranges) wet_count += range.wet ? 1u : 0u;
    auto &counters = gt4::coregs3::present::mutable_counters();
    VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, wet_plan_view, VK_IMAGE_LAYOUT_GENERAL},
                                       {VK_NULL_HANDLE, display_view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2]{};
    for (std::uint32_t binding = 0; binding < 2; ++binding) {
      writes[binding].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[binding].dstSet = wet_set;
      writes[binding].dstBinding = binding;
      writes[binding].descriptorCount = 1;
      writes[binding].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      writes[binding].pImageInfo = &images[binding];
    }
    gt4_hwd_vkUpdateDescriptorSets(config.device, 2, writes, 0, nullptr);

    // One compute dispatch between two storage passes: the fragments' image writes before it, its writes before the
    // next fragments (and the picture's CoreGS 2.0 writes, earlier on the queue, before its reads).
    const auto compute_between = [&](const gt4::coregs3::wet_live::Push &push) {
      use_attach(false);
      gt4_hwd_vkCmdEndRenderPass(command);
      const VkPipelineStageFlags fragment_stages =
          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
          VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      VkMemoryBarrier before{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      before.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
      before.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                  1, &before, 0, nullptr, 0, nullptr);
      gt4_hwd_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, wet_pipeline);
      gt4_hwd_vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, wet_pipeline_layout, 0, 1, &wet_set, 0,
                                      nullptr);
      gt4_hwd_vkCmdPushConstants(command, wet_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
      gt4_hwd_vkCmdDispatch(command, (width + 7u) / 8u, (height + 7u) / 8u, 1u);
      VkMemoryBarrier after{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, fragment_stages, 0, 1, &after, 0,
                                  nullptr, 0, nullptr);
      VkRenderPassBeginInfo next{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
      next.renderPass = load_pass;
      next.framebuffer = framebuffer;
      next.renderArea = {{0, 0}, {width, height}};
      gt4_hwd_vkCmdBeginRenderPass(command, &next, VK_SUBPASS_CONTENTS_INLINE);
      in_attach = false;
      bound_pipeline = VK_NULL_HANDLE;
    };
    gt4::coregs3::wet_live::Push clear;
    clear.mode = 0u;
    clear.output_size = (width & 0xFFFFu) | (height << 16);
    compute_between(clear);
    for (const WorldRange &range : fb.world_ranges) {
      if (!range.wet) continue;
      bind_world(range.depth_write ? world_pipeline : world_nodepth_pipeline);
      draw_world_range(range);
    }
    compute_between(wet_push);
    ++counters.wet_ticks;
    counters.wet_ranges += wet_count;
  }

  // TASK-090 C0: copies the live CoreGS 2.0 targets over the build's CT32 candidates in the atlas (after the atlas
  // upload of this tick, before the render pass). The targets were drawn by earlier submissions on this queue, so one
  // memory barrier from all commands orders their writes before the copy's reads.
  void record_target_copies(const FrameBuild &fb) {
    if (fb.target_copies.empty() || !atlas_general || target_copy_pipeline == VK_NULL_HANDLE) return;
    struct Planned {
      const TargetCopy *copy;
      gt4::hw::coregs3::RenderTargetImage target;
    };
    std::vector<Planned> planned;
    std::uint64_t misses = 0;
    for (const TargetCopy &copy : fb.target_copies) {
      gt4::hw::coregs3::RenderTargetImage target;
      if (copy.resolved && planned.size() < kMaxTargetCopies) {
        planned.push_back({&copy, copy.target});
        ++gt4::coregs3::present::mutable_counters().job_target_copies;
      } else if (!copy.resolved && planned.size() < kMaxTargetCopies &&
                 config.render_target(copy.bp, copy.bw, copy.psm, copy.x0, copy.y0, copy.width, copy.height, target)) {
        planned.push_back({&copy, target});
      } else {
        ++misses;
      }
    }
    auto &counters = gt4::coregs3::present::mutable_counters();
    counters.target_copy_misses += misses;
    if (planned.empty()) return;
    counters.target_copies += planned.size();

    VkMemoryBarrier targets_written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    targets_written.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    targets_written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkImageMemoryBarrier atlas_to_write{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    atlas_to_write.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    atlas_to_write.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    atlas_to_write.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    atlas_to_write.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    atlas_to_write.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    atlas_to_write.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    atlas_to_write.image = atlas_image;
    atlas_to_write.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                                &targets_written, 0, nullptr, 1, &atlas_to_write);
    gt4_hwd_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, target_copy_pipeline);
    for (std::size_t index = 0; index < planned.size(); ++index) {
      const TargetCopy &copy = *planned[index].copy;
      const gt4::hw::coregs3::RenderTargetImage &target = planned[index].target;
      VkDescriptorImageInfo images[2] = {
          {VK_NULL_HANDLE, reinterpret_cast<VkImageView>(target.view), VK_IMAGE_LAYOUT_GENERAL},
          {VK_NULL_HANDLE, atlas_view, VK_IMAGE_LAYOUT_GENERAL}};
      VkWriteDescriptorSet writes[2]{};
      for (std::uint32_t binding = 0; binding < 2; ++binding) {
        writes[binding].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[binding].dstSet = target_copy_sets[index];
        writes[binding].dstBinding = binding;
        writes[binding].descriptorCount = 1;
        writes[binding].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[binding].pImageInfo = &images[binding];
      }
      gt4_hwd_vkUpdateDescriptorSets(config.device, 2, writes, 0, nullptr);
      gt4_hwd_vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, target_copy_pipeline_layout, 0, 1,
                                      &target_copy_sets[index], 0, nullptr);
      std::uint32_t push[7] = {copy.x0, copy.y0, copy.width, copy.height, copy.atlas_x, copy.atlas_y, 0u};
      const float scale = static_cast<float>(target.scale);
      std::memcpy(&push[6], &scale, sizeof scale);
      gt4_hwd_vkCmdPushConstants(command, target_copy_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push,
                                 push);
      gt4_hwd_vkCmdDispatch(command, (copy.width + 7u) / 8u, (copy.height + 7u) / 8u, 1);
    }
    VkImageMemoryBarrier atlas_to_read = atlas_to_write;
    atlas_to_read.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    atlas_to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                                0, nullptr, 0, nullptr, 1, &atlas_to_read);
  }

  bool make_shader(const std::uint32_t *words, std::size_t count, VkShaderModule &module, std::string &error) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = count * sizeof(std::uint32_t);
    info.pCode = words;
    if (gt4_hwd_vkCreateShaderModule(config.device, &info, nullptr, &module) != VK_SUCCESS) {
      error = "vkCreateShaderModule failed for the CoreGS 3.0 present stage";
      return false;
    }
    return true;
  }

  bool create_objects(std::string &error) {
    if (!make_shader(hwgs::shaders::coregs3_present_vertex_words, hwgs::shaders::coregs3_present_vertex_word_count,
                     vertex_module, error) ||
        !make_shader(hwgs::shaders::coregs3_present_fragment_words, hwgs::shaders::coregs3_present_fragment_word_count,
                     fragment_module, error)) {
      return false;
    }

    VkDescriptorSetLayoutBinding bindings[3]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;  // compute: the post pass
    bindings[1].binding = 1;  // TASK-090 live world: the decoded texture atlas
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[2].binding = 2;  // TASK-090 car round: the written-fragment counters (reflection, world)
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 3;
    set_info.pBindings = bindings;
    if (gt4_hwd_vkCreateDescriptorSetLayout(config.device, &set_info, nullptr, &set_layout) != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout failed for the CoreGS 3.0 present layer";
      return false;
    }

    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    push.offset = 0;
    push.size = sizeof(WorldPush);  // vf24..vf27 for the car stage; the world stage adds its item state
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push;
    if (gt4_hwd_vkCreatePipelineLayout(config.device, &layout_info, nullptr, &pipeline_layout) != VK_SUCCESS) {
      error = "vkCreatePipelineLayout failed for the CoreGS 3.0 present layer";
      return false;
    }
    if (!create_post_pipeline(error)) return false;
    if (!create_target_copy_pipeline(error)) return false;

    // One D32 depth attachment, no colour attachment: the fragment stage writes the display image as a storage image.
    VkAttachmentDescription depth{};
    depth.format = kDepthFormat;
    depth.samples = VK_SAMPLE_COUNT_1_BIT;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    // TASK-090 C2: kept when the tick may continue in another pass.
    depth.storeOp = attach_enabled ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // the contents are cleared every pass
    depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference depth_reference{};
    depth_reference.attachment = 0;
    depth_reference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 0;
    subpass.pDepthStencilAttachment = &depth_reference;
    VkRenderPassCreateInfo pass_info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    pass_info.attachmentCount = 1;
    pass_info.pAttachments = &depth;
    pass_info.subpassCount = 1;
    pass_info.pSubpasses = &subpass;
    if (gt4_hwd_vkCreateRenderPass(config.device, &pass_info, nullptr, &render_pass) != VK_SUCCESS) {
      error = "vkCreateRenderPass failed for the CoreGS 3.0 present layer";
      return false;
    }
    // TASK-090 C2: the same depth attachment loaded (load_pass: compatible with render_pass, so its framebuffer and
    // pipelines serve). The wet look resumes the world in it after its compute steps, so it always exists.
    VkAttachmentDescription loaded = depth;
    loaded.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    loaded.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    pass_info.pAttachments = &loaded;
    if (gt4_hwd_vkCreateRenderPass(config.device, &pass_info, nullptr, &load_pass) != VK_SUCCESS) {
      error = "vkCreateRenderPass failed for the CoreGS 3.0 depth-load pass";
      return false;
    }
    if (attach_enabled) {
      // TASK-090 C2: the colour + depth pass of the attachable items.
      VkAttachmentDescription attachments[2]{};
      attachments[0].format = VK_FORMAT_R8G8B8A8_UNORM;
      attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
      attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      attachments[0].initialLayout = VK_IMAGE_LAYOUT_GENERAL;
      attachments[0].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
      attachments[1] = loaded;
      const VkAttachmentReference colour_reference{0, VK_IMAGE_LAYOUT_GENERAL};
      VkAttachmentReference loaded_reference = depth_reference;
      loaded_reference.attachment = 1;
      VkSubpassDescription attach_subpass = subpass;
      attach_subpass.colorAttachmentCount = 1;
      attach_subpass.pColorAttachments = &colour_reference;
      attach_subpass.pDepthStencilAttachment = &loaded_reference;
      VkRenderPassCreateInfo attach_info = pass_info;
      attach_info.attachmentCount = 2;
      attach_info.pAttachments = attachments;
      attach_info.pSubpasses = &attach_subpass;
      if (gt4_hwd_vkCreateRenderPass(config.device, &attach_info, nullptr, &attach_pass) != VK_SUCCESS) {
        error = "vkCreateRenderPass failed for the CoreGS 3.0 colour attachment pass";
        return false;
      }
      for (int state = 0; state < 6; ++state) {
        VkPipelineColorBlendAttachmentState &attachment = attach_blend_attachments[state];
        attachment = VkPipelineColorBlendAttachmentState{};
        const VkColorComponentFlags rgb = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
        attachment.colorWriteMask = state == kAttachDepthState ? 0u
                                    : state == 3              ? rgb
                                    : state == 4              ? VK_COLOR_COMPONENT_A_BIT
                                                              : rgb | VK_COLOR_COMPONENT_A_BIT;
        if (state == 1 || state == 2) {
          attachment.blendEnable = VK_TRUE;
          attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
          attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
          attachment.colorBlendOp = state == 1 ? VK_BLEND_OP_ADD : VK_BLEND_OP_REVERSE_SUBTRACT;
          attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
          attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
          attachment.alphaBlendOp = VK_BLEND_OP_ADD;
        }
        attach_blend_states[state] = VkPipelineColorBlendStateCreateInfo{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        attach_blend_states[state].attachmentCount = 1;
        attach_blend_states[state].pAttachments = &attachment;
      }
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex_module;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment_module;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vertex_binding{};
    vertex_binding.binding = 0;
    vertex_binding.stride = sizeof(PresentVertex);
    vertex_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    VkVertexInputAttributeDescription attributes[2]{};
    attributes[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
    attributes[1] = {1, 0, VK_FORMAT_R8G8B8A8_UNORM, 12};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &vertex_binding;
    vertex_input.vertexAttributeDescriptionCount = 2;
    vertex_input.pVertexAttributeDescriptions = attributes;

    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    // The clip z is constant 1 with w = cw: depth clamp keeps a vertex with 0 < cw < 1 instead of clipping it away,
    // and clamps its 1/cw depth into the [0, 1] range. The device feature is checked before this layer is created.
    raster.depthClampEnable = VK_TRUE;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;  // the VU1's own cull is not reproduced here (docs/coregs3/COREGS3-PLAN.md step 1e)
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth_state{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth_state.depthTestEnable = VK_TRUE;
    depth_state.depthWriteEnable = VK_TRUE;
    // depth = 1/cw: the nearer vertex has the greater value. The GS rule measured by the CPU reference is GEQUAL
    // (coregs3_render.cpp: a later primitive wins at equal depth), which matters for the car's coincident body layers:
    // with strict GREATER the earlier, untextured layer wins the tie and hides the lit body.
    depth_state.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    depth_state.depthBoundsTestEnable = VK_FALSE;
    depth_state.stencilTestEnable = VK_FALSE;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 0;  // no blending: the fragment stage stores the packed word itself
    const VkDynamicState dynamic_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo pipeline_info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &assembly;
    pipeline_info.pViewportState = &viewport;
    pipeline_info.pRasterizationState = &raster;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pDepthStencilState = &depth_state;
    pipeline_info.pColorBlendState = &blend;
    pipeline_info.pDynamicState = &dynamic;
    pipeline_info.layout = pipeline_layout;
    pipeline_info.renderPass = render_pass;
    if (gt4_hwd_vkCreateGraphicsPipelines(config.device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline) !=
        VK_SUCCESS) {
      error = "vkCreateGraphicsPipelines failed for the CoreGS 3.0 present layer";
      return false;
    }

    // TASK-090 car pass round: the textured car stage (position, lit colour, model UV, fog) with the per-item state and
    // the measured blend/DATE, and the depth-write-off variant for ZBUF.ZMSK=1 items (the reflection and the alpha-only
    // glass/shadow draws). The legacy pipeline above stays for GT4_COREGS3_CAR_TEXTURES=0 (the byte-identical A/B).
    if (!make_shader(hwgs::shaders::coregs3_car_vertex_words, hwgs::shaders::coregs3_car_vertex_word_count,
                     car_vertex_module, error) ||
        !make_shader(use_interlock ? hwgs::shaders::coregs3_car_fragment_interlock_words
                                   : hwgs::shaders::coregs3_car_fragment_words,
                     use_interlock ? hwgs::shaders::coregs3_car_fragment_interlock_word_count
                                   : hwgs::shaders::coregs3_car_fragment_word_count,
                     car_fragment_module, error) ||
        !make_shader(use_interlock ? hwgs::shaders::coregs3_car_fragment_depth_interlock_words
                                   : hwgs::shaders::coregs3_car_fragment_depth_words,
                     use_interlock ? hwgs::shaders::coregs3_car_fragment_depth_interlock_word_count
                                   : hwgs::shaders::coregs3_car_fragment_depth_word_count,
                     car_depth_fragment_module, error))
      return false;
    if (attach_enabled && !make_shader(hwgs::shaders::coregs3_car_fragment_attach_words,
                                       hwgs::shaders::coregs3_car_fragment_attach_word_count,
                                       car_attach_fragment_module, error))
      return false;
    {
      VkPipelineShaderStageCreateInfo car_stages[2]{};
      car_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      car_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
      car_stages[0].module = car_vertex_module;
      car_stages[0].pName = "main";
      car_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      car_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      car_stages[1].module = car_fragment_module;
      car_stages[1].pName = "main";
      VkVertexInputBindingDescription car_binding{};
      car_binding.binding = 0;
      car_binding.stride = sizeof(PresentVertex);
      car_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
      VkVertexInputAttributeDescription car_attributes[4]{};
      car_attributes[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
      car_attributes[1] = {1, 0, VK_FORMAT_R8G8B8A8_UNORM, 12};
      car_attributes[2] = {2, 0, VK_FORMAT_R32G32_SFLOAT, 16};
      car_attributes[3] = {3, 0, VK_FORMAT_R32_SFLOAT, 24};
      VkPipelineVertexInputStateCreateInfo car_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      car_input.vertexBindingDescriptionCount = 1;
      car_input.pVertexBindingDescriptions = &car_binding;
      car_input.vertexAttributeDescriptionCount = 4;
      car_input.pVertexAttributeDescriptions = car_attributes;
      // Pass 0: the colour stage with depth write; 1: without (ZMSK=1, and the colour draw after a pre-pass); 2: the depth
      // pre-pass stage (late tests, depth write, no colour).
      for (int pass = 0; pass < 3; ++pass) {
        car_stages[1].module = pass == 2 ? car_depth_fragment_module : car_fragment_module;
        VkPipelineDepthStencilStateCreateInfo car_depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        car_depth.depthTestEnable = VK_TRUE;
        car_depth.depthWriteEnable = pass != 1 ? VK_TRUE : VK_FALSE;
        car_depth.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
        car_depth.depthBoundsTestEnable = VK_FALSE;
        car_depth.stencilTestEnable = VK_FALSE;
        VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        info.stageCount = 2;
        info.pStages = car_stages;
        info.pVertexInputState = &car_input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &multisample;
        info.pDepthStencilState = &car_depth;
        info.pColorBlendState = &blend;
        info.pDynamicState = &dynamic;
        info.layout = pipeline_layout;
        info.renderPass = render_pass;
        VkPipeline &target = pass == 0 ? car_pipeline : pass == 1 ? car_nodepth_pipeline : car_depth_pipeline;
        if (gt4_hwd_vkCreateGraphicsPipelines(config.device, VK_NULL_HANDLE, 1, &info, nullptr, &target) != VK_SUCCESS) {
          error = "vkCreateGraphicsPipelines failed for the CoreGS 3.0 textured car stage";
          return false;
        }
        if (attach_enabled) {
          // TASK-090 C2-C5: the same stages in the attachment pass: the colour stage per blend route, and the depth
          // pre-pass with nothing written to the colour attachment.
          info.renderPass = attach_pass;
          for (int route = 0; route < (pass == 2 ? 1 : kAttachColourStates); ++route) {
            if (pass < 2) car_stages[1].module = car_attach_fragment_module;
            info.pColorBlendState = &attach_blend_states[pass == 2 ? kAttachDepthState : route];
            VkPipeline &attach = pass == 2 ? car_attach_depth : car_attach[pass][route];
            if (gt4_hwd_vkCreateGraphicsPipelines(config.device, VK_NULL_HANDLE, 1, &info, nullptr, &attach) !=
                VK_SUCCESS) {
              error = "vkCreateGraphicsPipelines failed for the CoreGS 3.0 car colour attachment stage";
              return false;
            }
          }
        }
      }
    }

    VkDescriptorPoolSize pool_sizes[2]{};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    pool_sizes[0].descriptorCount = 2;  // the display image and the world texture atlas
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pool_sizes[1].descriptorCount = 1;  // the written-fragment counters
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = 1;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = pool_sizes;
    if (gt4_hwd_vkCreateDescriptorPool(config.device, &pool_info, nullptr, &descriptor_pool) != VK_SUCCESS) {
      error = "vkCreateDescriptorPool failed for the CoreGS 3.0 present layer";
      return false;
    }
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = descriptor_pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &set_layout;
    if (gt4_hwd_vkAllocateDescriptorSets(config.device, &allocate, &descriptor_set) != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets failed for the CoreGS 3.0 present layer";
      return false;
    }
    // The fragment counters: four host-visible coherent uint words the fragment stages atomically add to (word 0 the
    // car's reflection ranges, word 1 the world, word 2 the reflection DATE failures, word 3 the reflection fragments
    // entering the stage). draw_tick reads them after the fence and zeroes them for the next submission, so the F8
    // report names fragments that were actually written, exactly like the offline controls.
    {
      VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      buffer_info.size = 16;
      buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      if (gt4_hwd_vkCreateBuffer(config.device, &buffer_info, nullptr, &fragment_count_buffer) != VK_SUCCESS) {
        error = "vkCreateBuffer failed for the CoreGS 3.0 fragment counters";
        return false;
      }
      VkMemoryRequirements requirements{};
      gt4_hwd_vkGetBufferMemoryRequirements(config.device, fragment_count_buffer, &requirements);
      VkPhysicalDeviceMemoryProperties memory{};
      gt4_hwd_vkGetPhysicalDeviceMemoryProperties(config.physical, &memory);
      std::uint32_t type = 0;
      if (!find_memory_type(memory, requirements.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, type)) {
        error = "no host-visible coherent memory for the CoreGS 3.0 fragment counters";
        return false;
      }
      VkMemoryAllocateInfo memory_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      memory_info.allocationSize = requirements.size;
      memory_info.memoryTypeIndex = type;
      if (gt4_hwd_vkAllocateMemory(config.device, &memory_info, nullptr, &fragment_count_memory) != VK_SUCCESS) {
        error = "vkAllocateMemory failed for the CoreGS 3.0 fragment counters";
        return false;
      }
      if (gt4_hwd_vkBindBufferMemory(config.device, fragment_count_buffer, fragment_count_memory, 0) != VK_SUCCESS) {
        error = "vkBindBufferMemory failed for the CoreGS 3.0 fragment counters";
        return false;
      }
      if (gt4_hwd_vkMapMemory(config.device, fragment_count_memory, 0, 16, 0, &fragment_count_mapped) != VK_SUCCESS) {
        error = "vkMapMemory failed for the CoreGS 3.0 fragment counters";
        return false;
      }
      std::memset(fragment_count_mapped, 0, 16);
      VkDescriptorBufferInfo counter_info{fragment_count_buffer, 0, 16};
      VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = descriptor_set;
      write.dstBinding = 2;
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      write.pBufferInfo = &counter_info;
      gt4_hwd_vkUpdateDescriptorSets(config.device, 1, &write, 0, nullptr);
    }

    VkCommandPoolCreateInfo command_pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    command_pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    command_pool_info.queueFamilyIndex = config.queue_family;
    if (gt4_hw_vkCreateCommandPool(config.device, &command_pool_info, nullptr, &command_pool) != VK_SUCCESS) {
      error = "vkCreateCommandPool failed for the CoreGS 3.0 present layer";
      return false;
    }
    VkCommandBufferAllocateInfo command_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    command_info.commandPool = command_pool;
    command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_info.commandBufferCount = 1;
    if (gt4_hw_vkAllocateCommandBuffers(config.device, &command_info, &command) != VK_SUCCESS) {
      error = "vkAllocateCommandBuffers failed for the CoreGS 3.0 present layer";
      return false;
    }
    // Signalled, so the first render's wait returns at once; every submit resets it first.
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (gt4_hw_vkCreateFence(config.device, &fence_info, nullptr, &fence) != VK_SUCCESS) {
      error = "vkCreateFence failed for the CoreGS 3.0 present layer";
      return false;
    }

    if (!create_vertex_buffer(kInitialVertexBytes, error)) return false;
    if (!create_world_objects(error)) return false;
    initialised = true;
    return true;
  }

  bool create_vertex_buffer(VkDeviceSize bytes, std::string &error) {
    destroy_vertex_buffer();
    const VkDeviceSize size = std::max<VkDeviceSize>(bytes, kInitialVertexBytes);
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = size;
    buffer_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (gt4_hwd_vkCreateBuffer(config.device, &buffer_info, nullptr, &vertex_buffer) != VK_SUCCESS) {
      error = "vkCreateBuffer failed for the CoreGS 3.0 present vertices";
      return false;
    }
    VkMemoryRequirements requirements{};
    gt4_hwd_vkGetBufferMemoryRequirements(config.device, vertex_buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    gt4_hwd_vkGetPhysicalDeviceMemoryProperties(config.physical, &memory);
    std::uint32_t type = 0;
    if (!find_memory_type(memory, requirements.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, type)) {
      error = "no host-visible coherent memory for the CoreGS 3.0 present vertices";
      return false;
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &allocate, nullptr, &vertex_memory) != VK_SUCCESS) {
      error = "vkAllocateMemory failed for the CoreGS 3.0 present vertices";
      return false;
    }
    if (gt4_hwd_vkBindBufferMemory(config.device, vertex_buffer, vertex_memory, 0) != VK_SUCCESS) {
      error = "vkBindBufferMemory failed for the CoreGS 3.0 present vertices";
      return false;
    }
    if (gt4_hwd_vkMapMemory(config.device, vertex_memory, 0, size, 0, &vertex_mapped) != VK_SUCCESS) {
      error = "vkMapMemory failed for the CoreGS 3.0 present vertices";
      return false;
    }
    vertex_capacity = size;
    return true;
  }

  bool ensure_vertex_buffer(VkDeviceSize bytes, std::string &error) {
    if (vertex_capacity >= bytes) return true;
    const VkDeviceSize grown = std::max<VkDeviceSize>(bytes, vertex_capacity * 2u);
    return create_vertex_buffer(grown, error);
  }

  // ---- TASK-090 live world resources ------------------------------------------------------------------------------

  bool create_world_vertex_buffer(VkDeviceSize bytes, std::string &error) {
    if (world_vertex_mapped != nullptr) {
      gt4_hwd_vkUnmapMemory(config.device, world_vertex_memory);
      world_vertex_mapped = nullptr;
    }
    if (world_vertex_buffer != VK_NULL_HANDLE) gt4_hwd_vkDestroyBuffer(config.device, world_vertex_buffer, nullptr);
    if (world_vertex_memory != VK_NULL_HANDLE) gt4_hwd_vkFreeMemory(config.device, world_vertex_memory, nullptr);
    world_vertex_buffer = VK_NULL_HANDLE;
    world_vertex_memory = VK_NULL_HANDLE;
    world_vertex_capacity = 0;
    const VkDeviceSize size = std::max<VkDeviceSize>(bytes, kInitialWorldVertexBytes);
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = size;
    buffer_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (gt4_hwd_vkCreateBuffer(config.device, &buffer_info, nullptr, &world_vertex_buffer) != VK_SUCCESS) {
      error = "vkCreateBuffer failed for the CoreGS 3.0 world vertices";
      return false;
    }
    VkMemoryRequirements requirements{};
    gt4_hwd_vkGetBufferMemoryRequirements(config.device, world_vertex_buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    gt4_hwd_vkGetPhysicalDeviceMemoryProperties(config.physical, &memory);
    std::uint32_t type = 0;
    if (!find_memory_type(memory, requirements.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, type)) {
      error = "no host-visible coherent memory for the CoreGS 3.0 world vertices";
      return false;
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &allocate, nullptr, &world_vertex_memory) != VK_SUCCESS) {
      error = "vkAllocateMemory failed for the CoreGS 3.0 world vertices";
      return false;
    }
    if (gt4_hwd_vkBindBufferMemory(config.device, world_vertex_buffer, world_vertex_memory, 0) != VK_SUCCESS) {
      error = "vkBindBufferMemory failed for the CoreGS 3.0 world vertices";
      return false;
    }
    if (gt4_hwd_vkMapMemory(config.device, world_vertex_memory, 0, size, 0, &world_vertex_mapped) != VK_SUCCESS) {
      error = "vkMapMemory failed for the CoreGS 3.0 world vertices";
      return false;
    }
    world_vertex_capacity = size;
    return true;
  }

  bool ensure_world_vertex_buffer(VkDeviceSize bytes, std::string &error) {
    if (world_vertex_capacity >= bytes) return true;
    return create_world_vertex_buffer(std::max<VkDeviceSize>(bytes, world_vertex_capacity * 2u), error);
  }

  // One world pipeline: the same storage-image fragment as the car pass, with the world's 24-byte vertex and 112-byte
  // push constant. `depth_test` is false only for the sky background (no depth test, no depth write); `depth_write` is
  // false for the colour draw after a depth pre-pass; `fragment` is the colour stage or the depth pre-pass stage.
  bool make_world_pipeline(VkPipeline &pipeline, bool depth_test, bool depth_write, VkShaderModule fragment,
                           std::string &error, const VkPipelineColorBlendStateCreateInfo *attach = nullptr) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = world_vertex_module;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vertex_binding{};
    vertex_binding.binding = 0;
    vertex_binding.stride = sizeof(WorldVertex);
    vertex_binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    VkVertexInputAttributeDescription attributes[4]{};
    attributes[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};  // captured model position
    attributes[1] = {1, 0, VK_FORMAT_R8G8B8A8_UNORM, 12};    // V4-8 colour
    attributes[2] = {2, 0, VK_FORMAT_R32G32_SFLOAT, 16};     // u, v
    attributes[3] = {3, 0, VK_FORMAT_R32_SFLOAT, 24};        // emitted per-vertex fog (0..255)
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &vertex_binding;
    vertex_input.vertexAttributeDescriptionCount = 4;
    vertex_input.pVertexAttributeDescriptions = attributes;

    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = VK_TRUE;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth_state{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth_state.depthTestEnable = depth_test ? VK_TRUE : VK_FALSE;
    depth_state.depthWriteEnable = depth_test && depth_write ? VK_TRUE : VK_FALSE;
    depth_state.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    depth_state.depthBoundsTestEnable = VK_FALSE;
    depth_state.stencilTestEnable = VK_FALSE;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    const VkDynamicState dynamic_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo pipeline_info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &assembly;
    pipeline_info.pViewportState = &viewport;
    pipeline_info.pRasterizationState = &raster;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pDepthStencilState = &depth_state;
    pipeline_info.pColorBlendState = &blend;
    pipeline_info.pDynamicState = &dynamic;
    pipeline_info.layout = pipeline_layout;
    pipeline_info.renderPass = render_pass;
    if (attach != nullptr) {  // TASK-090 C2: the attachment pass, with this colour state
      pipeline_info.renderPass = attach_pass;
      pipeline_info.pColorBlendState = attach;
    }
    if (gt4_hwd_vkCreateGraphicsPipelines(config.device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline) !=
        VK_SUCCESS) {
      error = "vkCreateGraphicsPipelines failed for the CoreGS 3.0 world stage";
      return false;
    }
    return true;
  }

  // TASK-090 C2-C5: the world stages in the attachment pass (see car_attach).
  bool make_world_attach_pipelines(std::string &error) {
    if (!make_shader(hwgs::shaders::coregs3_world_fragment_attach_words,
                     hwgs::shaders::coregs3_world_fragment_attach_word_count, world_attach_fragment_module, error))
      return false;
    for (int write = 0; write < 2; ++write)
      for (int route = 0; route < kAttachColourStates; ++route)
        if (!make_world_pipeline(world_attach[write][route], true, write == 0, world_attach_fragment_module, error,
                                 &attach_blend_states[route]))
          return false;
    return make_world_pipeline(world_attach_depth, true, true, world_depth_fragment_module, error,
                               &attach_blend_states[kAttachDepthState]);
  }

  // The decoded-texture atlas: one storage image the world fragment stage samples with imageLoad.
  bool create_atlas(std::string &error) {
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = kAtlasFormat;
    image_info.extent = {kAtlasWidth, kAtlasHeight, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (gt4_hwd_vkCreateImage(config.device, &image_info, nullptr, &atlas_image) != VK_SUCCESS) {
      error = "vkCreateImage failed for the CoreGS 3.0 world atlas";
      return false;
    }
    VkMemoryRequirements requirements{};
    gt4_hwd_vkGetImageMemoryRequirements(config.device, atlas_image, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    gt4_hwd_vkGetPhysicalDeviceMemoryProperties(config.physical, &memory);
    std::uint32_t type = 0;
    if (!find_memory_type(memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type)) {
      error = "no device-local memory for the CoreGS 3.0 world atlas";
      return false;
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &allocate, nullptr, &atlas_memory) != VK_SUCCESS) {
      error = "vkAllocateMemory failed for the CoreGS 3.0 world atlas";
      return false;
    }
    if (gt4_hwd_vkBindImageMemory(config.device, atlas_image, atlas_memory, 0) != VK_SUCCESS) {
      error = "vkBindImageMemory failed for the CoreGS 3.0 world atlas";
      return false;
    }
    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = atlas_image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = kAtlasFormat;
    view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (gt4_hwd_vkCreateImageView(config.device, &view_info, nullptr, &atlas_view) != VK_SUCCESS) {
      error = "vkCreateImageView failed for the CoreGS 3.0 world atlas";
      return false;
    }
    const VkDeviceSize staging_bytes = static_cast<VkDeviceSize>(kAtlasWidth) * kAtlasHeight * 4u;
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = staging_bytes;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (gt4_hwd_vkCreateBuffer(config.device, &buffer_info, nullptr, &atlas_staging) != VK_SUCCESS) {
      error = "vkCreateBuffer failed for the CoreGS 3.0 world atlas staging";
      return false;
    }
    gt4_hwd_vkGetBufferMemoryRequirements(config.device, atlas_staging, &requirements);
    if (!find_memory_type(memory, requirements.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, type)) {
      error = "no host-visible coherent memory for the CoreGS 3.0 world atlas staging";
      return false;
    }
    VkMemoryAllocateInfo staging_allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    staging_allocate.allocationSize = requirements.size;
    staging_allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &staging_allocate, nullptr, &atlas_staging_memory) != VK_SUCCESS) {
      error = "vkAllocateMemory failed for the CoreGS 3.0 world atlas staging";
      return false;
    }
    if (gt4_hwd_vkBindBufferMemory(config.device, atlas_staging, atlas_staging_memory, 0) != VK_SUCCESS) {
      error = "vkBindBufferMemory failed for the CoreGS 3.0 world atlas staging";
      return false;
    }
    if (gt4_hwd_vkMapMemory(config.device, atlas_staging_memory, 0, staging_bytes, 0, &atlas_staging_mapped) !=
        VK_SUCCESS) {
      error = "vkMapMemory failed for the CoreGS 3.0 world atlas staging";
      return false;
    }
    if (atlas_persistent) {
      atlas_mirror.assign(static_cast<std::size_t>(kAtlasWidth) * kAtlasHeight * 4u, 0);
    } else {
      for (FrameBuild &build : builds)
        build.world_atlas_pixels.assign(static_cast<std::size_t>(kAtlasWidth) * kAtlasHeight * 4u, 0);
    }
    return true;
  }

  bool create_world_objects(std::string &error) {
    if (!live_world_enabled) return true;
    if (!format_has(config.physical, kAtlasFormat, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
      error = "the device cannot use R8G8B8A8_UNORM as a storage image; the live world stays off";
      std::fprintf(stderr, "[coregs3] live world refused: %s\n", error.c_str());
      live_world_enabled = false;
      error.clear();
      return true;  // the car layer keeps working without the world
    }
    if (!make_shader(hwgs::shaders::coregs3_world_vertex_words, hwgs::shaders::coregs3_world_vertex_word_count,
                     world_vertex_module, error) ||
        !make_shader(use_interlock ? hwgs::shaders::coregs3_world_fragment_interlock_words
                                   : hwgs::shaders::coregs3_world_fragment_words,
                     use_interlock ? hwgs::shaders::coregs3_world_fragment_interlock_word_count
                                   : hwgs::shaders::coregs3_world_fragment_word_count,
                     world_fragment_module, error) ||
        !make_shader(hwgs::shaders::coregs3_world_fragment_depth_words,
                     hwgs::shaders::coregs3_world_fragment_depth_word_count, world_depth_fragment_module, error)) {
      return false;
    }
    if (!make_world_pipeline(world_pipeline, true, true, world_fragment_module, error) ||
        !make_world_pipeline(world_sky_pipeline, false, false, world_fragment_module, error) ||
        !make_world_pipeline(world_nodepth_pipeline, true, false, world_fragment_module, error) ||
        !make_world_pipeline(world_depth_pipeline, true, true, world_depth_fragment_module, error) ||
        (attach_enabled && !make_world_attach_pipelines(error)))
      return false;
    if (!create_world_vertex_buffer(kInitialWorldVertexBytes, error)) return false;
    if (!create_atlas(error)) return false;
    VkDescriptorImageInfo atlas_descriptor{VK_NULL_HANDLE, atlas_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = descriptor_set;
    write.dstBinding = 1;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &atlas_descriptor;
    gt4_hwd_vkUpdateDescriptorSets(config.device, 1, &write, 0, nullptr);
    return true;
  }


  bool ensure_depth(std::uint32_t width, std::uint32_t height, std::string &error) {
    if (depth_image != VK_NULL_HANDLE && depth_width == width && depth_height == height) return true;
    destroy_depth();
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = kDepthFormat;
    image_info.extent = {width, height, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (gt4_hwd_vkCreateImage(config.device, &image_info, nullptr, &depth_image) != VK_SUCCESS) {
      error = "vkCreateImage failed for the CoreGS 3.0 present depth";
      return false;
    }
    VkMemoryRequirements requirements{};
    gt4_hwd_vkGetImageMemoryRequirements(config.device, depth_image, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    gt4_hwd_vkGetPhysicalDeviceMemoryProperties(config.physical, &memory);
    std::uint32_t type = 0;
    if (!find_memory_type(memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type)) {
      error = "no device-local memory for the CoreGS 3.0 present depth";
      return false;
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &allocate, nullptr, &depth_memory) != VK_SUCCESS) {
      error = "vkAllocateMemory failed for the CoreGS 3.0 present depth";
      return false;
    }
    if (gt4_hwd_vkBindImageMemory(config.device, depth_image, depth_memory, 0) != VK_SUCCESS) {
      error = "vkBindImageMemory failed for the CoreGS 3.0 present depth";
      return false;
    }
    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = depth_image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = kDepthFormat;
    view_info.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (gt4_hwd_vkCreateImageView(config.device, &view_info, nullptr, &depth_view) != VK_SUCCESS) {
      error = "vkCreateImageView failed for the CoreGS 3.0 present depth";
      return false;
    }
    VkFramebufferCreateInfo framebuffer_info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer_info.renderPass = render_pass;
    framebuffer_info.attachmentCount = 1;
    framebuffer_info.pAttachments = &depth_view;
    framebuffer_info.width = width;
    framebuffer_info.height = height;
    framebuffer_info.layers = 1;
    if (gt4_hwd_vkCreateFramebuffer(config.device, &framebuffer_info, nullptr, &framebuffer) != VK_SUCCESS) {
      error = "vkCreateFramebuffer failed for the CoreGS 3.0 present layer";
      return false;
    }
    depth_width = width;
    depth_height = height;
    return true;
  }

  // The scratch copy of the composed image (see `base_image`). TRANSFER_DST for the save, TRANSFER_SRC for the restores.
  bool ensure_base_image(std::uint32_t width, std::uint32_t height, std::string &error) {
    if (base_image != VK_NULL_HANDLE && base_width == width && base_height == height) return true;
    destroy_base();
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = kTargetFormat;
    image_info.extent = {width, height, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (gt4_hwd_vkCreateImage(config.device, &image_info, nullptr, &base_image) != VK_SUCCESS) {
      error = "vkCreateImage failed for the CoreGS 3.0 present base image";
      return false;
    }
    VkMemoryRequirements requirements{};
    gt4_hwd_vkGetImageMemoryRequirements(config.device, base_image, &requirements);
    VkPhysicalDeviceMemoryProperties memory{};
    gt4_hwd_vkGetPhysicalDeviceMemoryProperties(config.physical, &memory);
    std::uint32_t type = 0;
    if (!find_memory_type(memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type)) {
      error = "no device-local memory for the CoreGS 3.0 present base image";
      destroy_base();
      return false;
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(config.device, &allocate, nullptr, &base_memory) != VK_SUCCESS) {
      error = "vkAllocateMemory failed for the CoreGS 3.0 present base image";
      destroy_base();
      return false;
    }
    if (gt4_hwd_vkBindImageMemory(config.device, base_image, base_memory, 0) != VK_SUCCESS) {
      error = "vkBindImageMemory failed for the CoreGS 3.0 present base image";
      destroy_base();
      return false;
    }
    base_width = width;
    base_height = height;
    return true;
  }

  // TASK-090 car round diagnostics: projects and rasterises the ranges of one captured draw on the CPU with the same
  // columns and the same (clip.x, -clip.y, 1, clip.w) vertex stage the pipelines use, so the debug mask is the geometry
  // the GPU receives, independent of the depth test, DATE and the sampler. Writes `<path>` (every range of the draw) and
  // `<path>.refl.pgm` (the reflection ranges only) and prints one line per range and the totals.
  void dump_car_debug_mask(std::uint32_t width, std::uint32_t height, const std::string &path) {
    if (width == 0 || height == 0) return;
    std::vector<std::uint8_t> all_mask(static_cast<std::size_t>(width) * height, 0);
    std::vector<std::uint8_t> refl_mask(all_mask.size(), 0);
    std::uint64_t samples = 0, reflection_samples = 0, ranges = 0, reflection_ranges = 0;
    for (const CarRange &range : car_ranges) {
      if (car_debug_sequence != 0 && range.sequence != static_cast<std::uint64_t>(car_debug_sequence)) continue;
      ++ranges;
      if (range.reflection) ++reflection_ranges;
      std::vector<std::uint8_t> &mask = range.reflection ? refl_mask : all_mask;
      float uv_min[2] = {1.0e30f, 1.0e30f}, uv_max[2] = {-1.0e30f, -1.0e30f};
      float fog_min = 1.0e30f, fog_max = -1.0e30f;
      float w_min = 1.0e30f, w_max = -1.0e30f;
      float scr_min[2] = {1.0e30f, 1.0e30f}, scr_max[2] = {-1.0e30f, -1.0e30f};
      std::uint32_t samples_before = static_cast<std::uint32_t>(range.reflection ? reflection_samples : samples);
      for (std::uint32_t corner = 0; corner + 2 < range.count; corner += 3) {
        float sx[3], sy[3];
        bool behind = false;
        for (int k = 0; k < 3; ++k) {
          const PresentVertex &vertex = vertices[range.first + corner + k];
          const float p[3] = {vertex.x, vertex.y, vertex.z};
          float clip[4];
          for (int row = 0; row < 4; ++row) {
            clip[row] = range.push.columns[0 * 4 + row] * p[0] + range.push.columns[1 * 4 + row] * p[1] +
                        range.push.columns[2 * 4 + row] * p[2] + range.push.columns[3 * 4 + row];
          }
          uv_min[0] = std::min(uv_min[0], vertex.u);
          uv_min[1] = std::min(uv_min[1], vertex.v);
          uv_max[0] = std::max(uv_max[0], vertex.u);
          uv_max[1] = std::max(uv_max[1], vertex.v);
          fog_min = std::min(fog_min, vertex.fog);
          fog_max = std::max(fog_max, vertex.fog);
          w_min = std::min(w_min, clip[3]);
          w_max = std::max(w_max, clip[3]);
          if (!(clip[3] > 0.0f) || !std::isfinite(clip[3])) behind = true;
          const float ndc_x = clip[0] / clip[3];
          const float ndc_y = -clip[1] / clip[3];
          sx[k] = (ndc_x * 0.5f + 0.5f) * static_cast<float>(width);
          sy[k] = (ndc_y * 0.5f + 0.5f) * static_cast<float>(height);
          scr_min[0] = std::min(scr_min[0], sx[k]);
          scr_min[1] = std::min(scr_min[1], sy[k]);
          scr_max[0] = std::max(scr_max[0], sx[k]);
          scr_max[1] = std::max(scr_max[1], sy[k]);
        }
        if (behind) continue;
        const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
        if (area == 0.0f) continue;
        const float inv_area = 1.0f / area;
        const int min_x = std::max(0, static_cast<int>(std::floor(std::min({sx[0], sx[1], sx[2]}))));
        const int max_x = std::min(static_cast<int>(width) - 1, static_cast<int>(std::ceil(std::max({sx[0], sx[1], sx[2]}))));
        const int min_y = std::max(0, static_cast<int>(std::floor(std::min({sy[0], sy[1], sy[2]}))));
        const int max_y = std::min(static_cast<int>(height) - 1, static_cast<int>(std::ceil(std::max({sy[0], sy[1], sy[2]}))));
        for (int y = min_y; y <= max_y; ++y) {
          for (int x = min_x; x <= max_x; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float py = static_cast<float>(y) + 0.5f;
            const float w0 = ((sx[1] - sx[0]) * (py - sy[0]) - (sy[1] - sy[0]) * (px - sx[0])) * inv_area;
            const float w1 = ((sx[2] - sx[1]) * (py - sy[1]) - (sy[2] - sy[1]) * (px - sx[1])) * inv_area;
            const float w2 = ((sx[0] - sx[2]) * (py - sy[2]) - (sy[0] - sy[2]) * (px - sx[2])) * inv_area;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
            mask[static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)] = 1;
            if (range.reflection) ++reflection_samples; else ++samples;
          }
        }
      }
      const std::uint32_t pixels = static_cast<std::uint32_t>(range.reflection ? reflection_samples : samples) -
                                   samples_before;
      std::fprintf(stderr,
                   "[coregs3] car debug range %llu seq %llu item %u tex0 %08X%08X origin %08X first %u count %u refl %d tex %d blend %d date %d zwrite %d "
                   "screen x %.1f..%.1f y %.1f..%.1f w %.3f..%.3f cov %u uv %.3f..%.3f / %.3f..%.3f fog %.0f..%.0f\n",
                   static_cast<unsigned long long>(ranges), static_cast<unsigned long long>(range.sequence), range.item,
                   range.push.tex0_hi, range.push.tex0_lo, range.push.atlas_origin, range.first, range.count,
                   range.reflection ? 1 : 0, range.textured ? 1 : 0, range.blend ? 1 : 0, range.date ? 1 : 0,
                   range.depth_write ? 1 : 0, static_cast<double>(scr_min[0]), static_cast<double>(scr_max[0]),
                   static_cast<double>(scr_min[1]), static_cast<double>(scr_max[1]), static_cast<double>(w_min),
                   static_cast<double>(w_max), pixels,
                   static_cast<double>(uv_min[0]), static_cast<double>(uv_max[0]), static_cast<double>(uv_min[1]),
                   static_cast<double>(uv_max[1]), static_cast<double>(fog_min), static_cast<double>(fog_max));
    }
    std::uint64_t all_pixels = 0, refl_pixels = 0;
    for (std::size_t index = 0; index < all_mask.size(); ++index) {
      all_pixels += all_mask[index] != 0;
      refl_pixels += refl_mask[index] != 0;
    }
    std::fprintf(stderr,
                 "[coregs3] car debug vblank %llu draw %lld: ranges %llu (reflection %llu) samples %llu (reflection %llu) mask "
                 "pixels %llu (reflection %llu)\n",
                 static_cast<unsigned long long>(frame.vblank), static_cast<long long>(car_debug_sequence), static_cast<unsigned long long>(ranges),
                 static_cast<unsigned long long>(reflection_ranges), static_cast<unsigned long long>(samples),
                 static_cast<unsigned long long>(reflection_samples), static_cast<unsigned long long>(all_pixels),
                 static_cast<unsigned long long>(refl_pixels));
    const auto write_pgm = [&](const std::string &file, const std::vector<std::uint8_t> &mask) {
      std::FILE *out = std::fopen(file.c_str(), "wb");
      if (out == nullptr) return;
      std::fprintf(out, "P5\n%u %u\n255\n", width, height);
      std::fwrite(mask.data(), 1, mask.size(), out);
      std::fclose(out);
    };
    if (!path.empty()) {
      write_pgm(path, all_mask);
      write_pgm(path + ".refl.pgm", refl_mask);
    }
  }

  // TASK-090 car round depth diagnostic: reconstructs the depth test of one captured draw on the CPU. The base depth
  // is the max over every depth-writing range captured before the draw (depth = 1/cw, the GS GEQUAL rule), then each
  // fragment of the draw's reflection ranges is tested against it. The count separates "the geometry does not reach the
  // pixels" from "the depth test rejects it", the two explanations of a low fragment count.
  void dump_car_debug_depth(std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0 || car_debug_sequence <= 0) return;
    const std::uint64_t debug = static_cast<std::uint64_t>(car_debug_sequence);
    std::vector<float> base_depth(static_cast<std::size_t>(width) * height, 0.0f);
    const auto project = [&](const CarRange &range, std::uint32_t corner_index, float &sx, float &sy, float &depth) {
      const PresentVertex &vertex = vertices[range.first + corner_index];
      const float p[3] = {vertex.x, vertex.y, vertex.z};
      float clip[4];
      for (int row = 0; row < 4; ++row)
        clip[row] = range.push.columns[0 * 4 + row] * p[0] + range.push.columns[1 * 4 + row] * p[1] +
                    range.push.columns[2 * 4 + row] * p[2] + range.push.columns[3 * 4 + row];
      if (!(clip[3] > 0.0f) || !std::isfinite(clip[3])) return false;
      sx = (clip[0] / clip[3] * 0.5f + 0.5f) * static_cast<float>(width);
      sy = (-clip[1] / clip[3] * 0.5f + 0.5f) * static_cast<float>(height);
      depth = clip[3] > 1.0f ? 1.0f / clip[3] : 1.0f;  // the pipeline's depth clamp
      return true;
    };
    const auto rasterise = [&](const CarRange &range, auto &&fragment) {
      for (std::uint32_t corner = 0; corner + 2 < range.count; corner += 3) {
        float ax, ay, ad, bx, by, bd, cx, cy, cd;
        if (!project(range, corner, ax, ay, ad) || !project(range, corner + 1, bx, by, bd) ||
            !project(range, corner + 2, cx, cy, cd))
          continue;
        const float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
        if (area == 0.0f) continue;
        const float inv_area = 1.0f / area;
        const int min_x = std::max(0, static_cast<int>(std::floor(std::min({ax, bx, cx}))));
        const int max_x = std::min(static_cast<int>(width) - 1, static_cast<int>(std::ceil(std::max({ax, bx, cx}))));
        const int min_y = std::max(0, static_cast<int>(std::floor(std::min({ay, by, cy}))));
        const int max_y = std::min(static_cast<int>(height) - 1, static_cast<int>(std::ceil(std::max({ay, by, cy}))));
        for (int y = min_y; y <= max_y; ++y) {
          for (int x = min_x; x <= max_x; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float py = static_cast<float>(y) + 0.5f;
            const float w0 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) * inv_area;
            const float w1 = ((cx - bx) * (py - by) - (cy - by) * (px - bx)) * inv_area;
            const float w2 = ((ax - cx) * (py - cy) - (ay - cy) * (px - cx)) * inv_area;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
            fragment(static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x), w0 * ad + w1 * bd + w2 * cd);
          }
        }
      }
    };
    // GT4_COREGS3_CAR_DEBUG_PIXEL=<x>,<y>: every car range of the frame over that display pixel, in drawing order, with
    // its depth there (1/cw, larger is nearer) and its state, to see which layer a decal pass is tested against.
    static const std::array<int, 2> probe_pixel = [] {
      std::array<int, 2> value{-1, -1};
      if (const char *text = std::getenv("GT4_COREGS3_CAR_DEBUG_PIXEL")) {
        if (std::sscanf(text, "%d,%d", &value[0], &value[1]) != 2) value = {-1, -1};
      }
      return value;
    }();
    if (probe_pixel[0] >= 0 && probe_pixel[0] < static_cast<int>(width) && probe_pixel[1] >= 0 &&
        probe_pixel[1] < static_cast<int>(height)) {
      const std::size_t target = static_cast<std::size_t>(probe_pixel[1]) * width + static_cast<std::size_t>(probe_pixel[0]);
      for (const CarRange &range : car_ranges) {
        float nearest = -1.0f;
        rasterise(range, [&](std::size_t pixel, float depth) {
          if (pixel == target) nearest = std::max(nearest, depth);
        });
        if (nearest < 0.0f) continue;
        std::fprintf(stderr,
                     "[coregs3] car debug pixel vblank %llu (%d,%d): seq %llu item %u depth %.6f (w %.4f) refl %d blend %d "
                     "date %d zwrite %d tex0 %08X%08X test %08X\n",
                     static_cast<unsigned long long>(frame.vblank), probe_pixel[0], probe_pixel[1],
                     static_cast<unsigned long long>(range.sequence), range.item, static_cast<double>(nearest),
                     static_cast<double>(1.0f / nearest), range.reflection ? 1 : 0, range.blend ? 1 : 0, range.date ? 1 : 0,
                     range.depth_write ? 1 : 0, range.push.tex0_hi, range.push.tex0_lo, range.push.test);
      }
    }
    std::uint64_t base_fragments = 0;
    for (const CarRange &range : car_ranges) {
      if (range.sequence >= debug || !range.depth_write) continue;
      rasterise(range, [&](std::size_t pixel, float depth) {
        base_depth[pixel] = std::max(base_depth[pixel], depth);
        ++base_fragments;
      });
    }
    std::uint64_t tested = 0, passed = 0;
    // The relative shortfall (base - depth) / base of each failing fragment: how far behind the decal pass lands.
    std::vector<float> shortfall;
    for (const CarRange &range : car_ranges) {
      if (range.sequence != debug || !range.reflection) continue;
      rasterise(range, [&](std::size_t pixel, float depth) {
        ++tested;
        if (depth >= base_depth[pixel]) ++passed;
        else if (base_depth[pixel] > 0.0f) shortfall.push_back((base_depth[pixel] - depth) / base_depth[pixel]);
      });
    }
    std::sort(shortfall.begin(), shortfall.end());
    const auto quantile = [&](double q) {
      return shortfall.empty() ? 0.0 : static_cast<double>(shortfall[static_cast<std::size_t>(q * (shortfall.size() - 1))]);
    };
    std::fprintf(stderr,
                 "[coregs3] car debug depth vblank %llu draw %lld: base fragments %llu reflection tested %llu depth "
                 "passed %llu (%.1f%%); failing shortfall relative median %.3g p90 %.3g p99 %.3g max %.3g\n",
                 static_cast<unsigned long long>(frame.vblank), static_cast<long long>(car_debug_sequence),
                 static_cast<unsigned long long>(base_fragments), static_cast<unsigned long long>(tested),
                 static_cast<unsigned long long>(passed), tested == 0 ? 0.0 : 100.0 * static_cast<double>(passed) / tested,
                 quantile(0.5), quantile(0.9), quantile(0.99), quantile(1.0));
  }

  // The shared texture atlas of the frame: the car table and the world table pack their decoded textures into the same
  // image, which both pipelines bind. Reset once per claimed frame by the first build.
  void reset_atlas(FrameBuild &b) {
    b.atlas_placements.clear();
    b.atlas_by_origin.clear();
    b.atlas_x = 0;
    b.atlas_y = 0;
    b.atlas_row_height = 0;
    b.world_atlas_used_w = 0;
    b.world_atlas_used_h = 0;
    b.target_copies.clear();
    b.job_copy_placements.clear();
    b.atlas_uses.clear();
    b.atlas_build = ++atlas_build_serial;
    b.atlas_pinned = front_atlas_build.load(std::memory_order_acquire);
  }

  // The persistent atlas: the entry of `sampler`'s pixels, placed (and its pixels written to the mirror) when no build
  // has placed it yet. `shared` false gives the use an entry of its own (a rectangle a GPU copy overwrites).
  bool place_persistent(FrameBuild &b, const gt4::coregs3::SampledTexture &sampler, bool shared,
                        AtlasPlacement &placement) {
    gt4::hw::coregs3::AtlasKey key;
    key.pixels = sampler.content_texture_hash;
    key.palette = sampler.content_palette_hash;
    key.width = sampler.width;
    key.height = sampler.height;
    if (!shared || key.pixels == 0) key.unique = ++atlas_unique_serial;
    gt4::hw::coregs3::AtlasEntry *entry = key.unique == 0 ? atlas_table.use(key, b.atlas_build) : nullptr;
    if (entry == nullptr) {
      entry = atlas_table.place(key, b.atlas_build, b.atlas_pinned);
      if (entry == nullptr) return false;
      const gt4::hw::coregs3::AtlasRect &rect = entry->rect;
      for (std::uint32_t row = 0; row < sampler.height; ++row)
        std::memcpy(atlas_mirror.data() + (static_cast<std::size_t>(rect.y + row) * kAtlasWidth + rect.x) * 4u,
                    sampler.rgba + static_cast<std::size_t>(row) * sampler.width * 4u,
                    static_cast<std::size_t>(sampler.width) * 4u);
      entry->alpha_min = 255;
      entry->alpha_max = 0;
      for (std::size_t texel = 0; texel < static_cast<std::size_t>(sampler.width) * sampler.height; ++texel) {
        const std::uint32_t alpha = sampler.rgba[texel * 4u + 3u];
        entry->alpha_min = std::min(entry->alpha_min, alpha);
        entry->alpha_max = std::max(entry->alpha_max, alpha);
      }
    }
    placement.x = entry->rect.x;
    placement.y = entry->rect.y;
    placement.alpha_min = entry->alpha_min;
    placement.alpha_max = entry->alpha_max;
    b.atlas_uses.push_back({entry->rect, entry->serial});
    b.world_atlas_used_w = std::max(b.world_atlas_used_w, placement.x + sampler.width);
    b.world_atlas_used_h = std::max(b.world_atlas_used_h, placement.y + sampler.height);
    return true;
  }

  // Packs one decoded texture into the atlas (the world build's measured shelf packing) and returns its placement, or
  // false when it does not fit (the caller counts the refusal; the item keeps the base colour).
  // TASK-090 pace car wheels: with `job_copy` (the item's job holds a copy of the target its texture is), the placement
  // is the copy's own and the draw copies that image over it.
  bool pack_atlas_texture(FrameBuild &b, const gt4::coregs3::SampledTexture &sampler, AtlasPlacement &placement,
                          const gt4::coregs3::live_world::JobTargetCopy *job_copy = nullptr) {
    const auto key = std::make_tuple(sampler.rgba, sampler.width, sampler.height);
    const auto copy_key = std::make_tuple(job_copy != nullptr ? job_copy->view : 0ull, sampler.x0, sampler.y0,
                                          sampler.width, sampler.height);
    if (job_copy != nullptr) {
      auto found = b.job_copy_placements.find(copy_key);
      if (found != b.job_copy_placements.end()) {
        placement = found->second;
        return true;
      }
    } else {
      auto found = b.atlas_placements.find(key);
      if (found != b.atlas_placements.end()) {
        placement = found->second;
        return true;
      }
    }
    if (sampler.rgba == nullptr || sampler.width == 0 || sampler.height == 0 || sampler.width > kAtlasWidth ||
        sampler.height > kAtlasHeight)
      return false;
    // A CT32 texture may be a target the game drew this frame; the draw decides with CoreGS 2.0's live targets.
    gt4::hw::coregs3::TargetCopyRect rect;
    const bool target_candidate =
        job_copy == nullptr && config.render_target &&
        gt4::hw::coregs3::target_copy_rect(sampler.source_tex0, sampler.x0, sampler.y0, sampler.width, sampler.height,
                                           rect);
    if (atlas_persistent) {
      // A rectangle a GPU copy overwrites is never shared with another use, nor kept for a later build.
      if (!place_persistent(b, sampler, job_copy == nullptr && !target_candidate, placement)) return false;
    } else {
      if (b.atlas_x + sampler.width > kAtlasWidth) {
        b.atlas_x = 0;
        b.atlas_y += b.atlas_row_height;
        b.atlas_row_height = 0;
      }
      if (b.atlas_y + sampler.height > kAtlasHeight) return false;
      placement.x = b.atlas_x;
      placement.y = b.atlas_y;
      for (std::uint32_t row = 0; row < sampler.height; ++row)
        std::memcpy(b.world_atlas_pixels.data() +
                        (static_cast<std::size_t>(placement.y + row) * kAtlasWidth + placement.x) * 4u,
                    sampler.rgba + static_cast<std::size_t>(row) * sampler.width * 4u,
                    static_cast<std::size_t>(sampler.width) * 4u);
      placement.alpha_min = 255;
      placement.alpha_max = 0;
      for (std::size_t texel = 0; texel < static_cast<std::size_t>(sampler.width) * sampler.height; ++texel) {
        const std::uint32_t alpha = sampler.rgba[texel * 4u + 3u];
        placement.alpha_min = std::min(placement.alpha_min, alpha);
        placement.alpha_max = std::max(placement.alpha_max, alpha);
      }
      b.atlas_x += sampler.width;
      b.atlas_row_height = std::max(b.atlas_row_height, sampler.height);
      b.world_atlas_used_w = std::max(b.world_atlas_used_w, placement.x + sampler.width);
      b.world_atlas_used_h = std::max(b.world_atlas_used_h, placement.y + sampler.height);
    }
    if (job_copy != nullptr) {
      TargetCopy copy;
      copy.bp = job_copy->bp;
      copy.bw = job_copy->bw;
      copy.psm = job_copy->psm;
      copy.x0 = sampler.x0;
      copy.y0 = sampler.y0;
      copy.width = sampler.width;
      copy.height = sampler.height;
      copy.atlas_x = placement.x;
      copy.atlas_y = placement.y;
      copy.resolved = true;
      copy.target.image = job_copy->image;
      copy.target.view = job_copy->view;
      copy.target.scale = job_copy->scale;
      b.target_copies.push_back(copy);
      placement.alpha_min = 0;  // the copy replaces these texels: their alpha is not known here
      placement.alpha_max = 255;
      b.job_copy_placements.emplace(copy_key, placement);
      b.atlas_by_origin[placement.x | (placement.y << 16)] = placement;
      return true;
    }
    if (target_candidate) {
      TargetCopy copy;
      copy.bp = rect.bp;
      copy.bw = rect.bw;
      copy.psm = rect.psm;
      copy.x0 = rect.x0;
      copy.y0 = rect.y0;
      copy.width = rect.width;
      copy.height = rect.height;
      copy.atlas_x = placement.x;
      copy.atlas_y = placement.y;
      b.target_copies.push_back(copy);
      // The copy may replace these texels with the live target's: their alpha is not known here.
      placement.alpha_min = 0;
      placement.alpha_max = 255;
    }
    b.atlas_placements.emplace(key, placement);
    b.atlas_by_origin[placement.x | (placement.y << 16)] = placement;
    return true;
  }

  // One captured draw -> one triangle-list draw call per measured position encoding. Positions are metres (build_mesh's
  // scale) and colours are the per-item lit vertex colours (coregs3_lighting.hpp, shade_mesh_items): every item is
  // shaded with its own program and its own TOPS+0xC9 block, and the push constant carries the draw's metre columns
  // (coregs3_vertex.hpp: the linear part scaled by the shape's `value` and by the encoding's units, translation
  // unscaled). `overrides` is the presentation timeline's matrix per object of this frame: a `captured_newer` entry
  // draws exactly as the capture does (byte-identical at 60 Hz), any other entry builds the metre columns from its
  // row-major upload-space matrix. Returns false when the frame as a whole cannot be drawn (capacity); a draw that
  // fails to decode is counted in `refused` and left to the GS-drawn image underneath. `unlit_draws` counts the drawn
  // draws with no lit vertex; `unlit_vertices` counts the uploaded triangle corners that kept their base colour.
  // `lighting` accumulates the per-family and per-status detail the F8 report prints.
  bool build_frame(const std::vector<gt4::coregs3::DrawTransform> *overrides, std::uint32_t &refused,
                   std::uint32_t &unlit_draws, std::uint64_t &unlit_vertices, gt4::coregs3::LightCounters &lighting) {
    vertices.clear();
    ranges.clear();
    refused = 0;
    unlit_draws = 0;
    unlit_vertices = 0;
    std::vector<gt4::coregs3::ShadedVertex> shades;
    // Instance numbering exactly as timeline_frame numbers it: accepted draws (valid matrix) in draw order, per id.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> instances;
    for (const gt4::coregs3::CapturedDraw &draw : frame.draws) {
      // TASK-090 live world: with the world on, the snapshot also carries its passes (all_draws); this build is the car
      // pass only. With the world off the snapshot is car-only and the filter is inert, so the A/B path is unchanged.
      if (live_world_enabled && draw.pass != gt4::coregs3::kPassCars) continue;
      const gt4::coregs3::DrawMatrix matrix = gt4::coregs3::draw_matrix(draw);
      if (!matrix.valid) {
        ++refused;
        continue;
      }
      gt4::coregs3::ObjectKey key = gt4::coregs3::object_key(draw);
      std::uint32_t instance = 0;
      bool known = false;
      for (auto &entry : instances)
        if (entry.first == key.id) {
          instance = entry.second;
          entry.second += 1;
          known = true;
          break;
        }
      if (!known) instances.push_back({key.id, 1u});
      key.instance = instance;
      const gt4::coregs3::DrawTransform *override = nullptr;
      if (overrides != nullptr)
        for (const gt4::coregs3::DrawTransform &candidate : *overrides)
          if (candidate.key.id == key.id && candidate.key.instance == key.instance) {
            override = &candidate;
            break;
          }
      const bool blend = override != nullptr && override->source != gt4::coregs3::TransformSource::captured_newer;
      if (blend && !finite_rows(override->matrix)) {
        ++refused;
        continue;
      }
      gt4::coregs3::Mesh mesh;
      std::string mesh_error;
      if (!gt4::coregs3::build_mesh(frame.packets.data(), frame.packets.size(), draw, gt4::coregs3::MeshOptions{},
                                    mesh, mesh_error)) {
        ++refused;
        continue;
      }
      const std::size_t triangles = mesh.indices.size() / 3u;
      if (triangles == 0) {
        ++refused;
        continue;
      }
      // A triangle must ride one position encoding: its three corners were written by one item's position channel. A
      // mesh that mixes encodings inside a triangle is not something the measured format produces, so refuse the draw
      // instead of drawing it with a guessed matrix.
      bool mixed_encoding = false;
      for (std::size_t index = 0; index + 2 < mesh.indices.size() && !mixed_encoding; index += 3) {
        const gt4::coregs3::PositionEncoding encoding =
            gt4::coregs3::mesh_position_encoding(mesh.vertices[mesh.indices[index]]);
        for (std::size_t corner = 1; corner < 3; ++corner)
          if (gt4::coregs3::mesh_position_encoding(mesh.vertices[mesh.indices[index + corner]]) != encoding)
            mixed_encoding = true;
      }
      if (mixed_encoding) {
        ++refused;
        continue;
      }
      const std::uint64_t needed = static_cast<std::uint64_t>(vertices.size()) + triangles * 3u;
      if (needed > kMaxVerticesPerFrame) {
        vertices.clear();
        ranges.clear();
        return false;
      }
      // Shade every mesh vertex with its own item's program and block; an item whose selector or block cannot be used
      // keeps its base colour and is counted, never shaded with guessed constants.
      gt4::coregs3::LightCounters draw_lighting;
      gt4::coregs3::shade_mesh_items(draw, mesh, draw_lighting, &shades);
      lighting.add(draw_lighting);
      if (draw_lighting.draws_fallback != 0) ++unlit_draws;
      // One range per position encoding: the push constant carries the metre columns, and the V3-16 and V3-32 sets
      // differ by 4096 raw units per metre (coregs3_vertex.hpp). Triangles of one encoding stay contiguous because each
      // item appends its own vertices in one channel, so a range boundary is exact.
      gt4::coregs3::PositionEncoding range_encoding = gt4::coregs3::PositionEncoding::integer_16;
      bool have_range = false;
      DrawRange range;
      const auto open_range = [&](gt4::coregs3::PositionEncoding encoding) {
        gt4::coregs3::VertexColumns built;
        const gt4::coregs3::VertexColumns *columns = encoding == gt4::coregs3::PositionEncoding::integer_16
                                                         ? &matrix.integer_positions
                                                         : &matrix.float_positions;
        if (blend) {
          built = columns_from_upload_rows(override->matrix, encoding);
          columns = &built;
        }
        range = DrawRange{};
        range.first = static_cast<std::uint32_t>(vertices.size());
        range.count = 0;
        range_encoding = encoding;
        have_range = true;
        std::memcpy(range.columns, &columns->column[0][0], sizeof range.columns);
      };
      for (std::size_t index = 0; index + 2 < mesh.indices.size(); index += 3) {
        const gt4::coregs3::PositionEncoding encoding =
            gt4::coregs3::mesh_position_encoding(mesh.vertices[mesh.indices[index]]);
        if (!have_range || encoding != range_encoding) {
          if (have_range) ranges.push_back(range);
          open_range(encoding);
        }
        for (std::size_t corner = 0; corner < 3; ++corner) {
          const std::uint32_t source_index = mesh.indices[index + corner];
          const gt4::coregs3::MeshVertex &source = mesh.vertices[source_index];
          PresentVertex vertex;
          vertex.x = source.position[0];
          vertex.y = source.position[1];
          vertex.z = source.position[2];
          vertex.red = source.color[0];
          vertex.green = source.color[1];
          vertex.blue = source.color[2];
          vertex.alpha = 255;  // the CPU reference writes an opaque layer (coregs3_render)
          if (shades[source_index].status != gt4::coregs3::LightStatus::ok) ++unlit_vertices;
          vertices.push_back(vertex);
          range.count += 1;
        }
      }
      if (have_range) ranges.push_back(range);
    }
    return !ranges.empty();
  }


  // TASK-090 car pass round: the per-frame car texture table and per-item state. Built once per claimed frame on its first
  // presentation tick, under world_mutex, from the same live job records the world uses (the store is on in `present`).
  // The table binds the car items' T4/T8 textures and the body/paint CT32 environment-map reflection, exactly as the
  // offline car path does (use_tap, reflections, world_channels = false). The atlas is shared with the world build.
  void build_car_table(FrameBuild &b) {
    b.car_valid = false;
    b.car_draws.clear();
    b.car_built_vblank = b.frame.vblank;
    b.car_textures_frame = car_textures;
    car_debug_reported = false;
    b.car_atlas_refused = 0;
    b.car_binding_refused = 0;
    if (!car_textures) {
      car_pending = false;
      return;
    }
    reset_atlas(b);
    PhaseTimes &timing = *car_lane.timing;
    timing.start();
    // The base image (world_base_slm) is copied once per build by run_build, before either half starts.
    timing.lap(PhaseTimes::car_base);
    b.car_live_records.clear();
    b.car_live_map.clear();
    std::uint32_t car_draws_seen = 0;
    std::uint32_t car_items_seen = 0;
    std::uint32_t car_missing_records = 0;
    std::vector<std::uint32_t> addresses;
    const auto car_records =
        frame_records(b, [](std::uint32_t pass) { return pass == gt4::coregs3::kPassCars; });
    for (const gt4::coregs3::CapturedDraw &draw : b.frame.draws) {
      if (draw.pass != gt4::coregs3::kPassCars) continue;
      ++car_draws_seen;
      car_items_seen += draw.item_count;
      for (std::uint32_t index = 0; index < draw.item_count; ++index) {
        const gt4::coregs3::CapturedItem &item = draw.items[index];
        if (item.packet_bytes == 0 || b.car_live_map.count(item.address) != 0) continue;
        const auto frame_record = car_records.find(item.address);
        const std::shared_ptr<const gt4::coregs3::live_world::JobTexture> record =
            frame_record == car_records.end() ? nullptr : frame_record->second;
        if (record == nullptr) {
          ++car_missing_records;
          continue;
        }
        b.car_live_records.emplace(item.address, record);
        addresses.push_back(item.address);
      }
    }
    for (const auto &entry : b.car_live_records) b.car_live_map.emplace(entry.first, &entry.second->texture);
    std::sort(addresses.begin(), addresses.end());
    addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
    timing.lap(PhaseTimes::car_records);
    car_tap_data.clear();
    car_tap_records.clear();
    const bool live_tap =
        gt4::coregs3::live_world::build_tap_snapshot(b.frame.vblank, addresses, car_tap_data, car_tap_records,
                                                    parse_cache_enabled ? &car_lane.tap_keep_alive : nullptr);
    timing.lap(PhaseTimes::car_tap);
    gt4::coregs3::TextureFrameOptions options;
    options.use_tap = live_tap;
    options.live_job_textures = &b.car_live_map;
    if (live_tap && parse_cache_enabled) options.live_job_records_by_job = car_lane.index_records_by_job();
    // TASK-090 C0: the body/paint reflection pass samples the car's environment map, which the game renders on the GPU
    // into one shared place (TBP 0x2BC0) once per car, just before drawing that car: only the car job's own snapshot
    // holds that car's map (the frame-end image holds the last car's). The job's snapshot copies GS memory only, which
    // does not hold the map (it lives on the GPU); the GS worker instead copies the CoreGS 2.0 target on the GPU before
    // the job runs (hw_gs_stream_sink.cpp SnapshotJobTextures, core2 Coregs3CopyJobTarget), and the record keeps that
    // copy (live_world::JobTexture::target_copies, used where the car items are packed below).
    options.reflections = true;
    options.world_channels = false;
    b.car_table = gt4::coregs3::FrameTextureTable{};
    gt4::coregs3::TextureFrameCounters texture_counters;
    std::string table_error;
    const bool car_table_built =
        build_filtered_table(b.frame, world_base_slm, live_tap ? car_tap_data.data() : nullptr, car_tap_records, options,
                             kCarPassMask, b.car_table, texture_counters, car_lane, table_error);
    // The records may point into job records only `car_lane.tap_keep_alive` holds, which the next snapshot replaces:
    // never keep them past the build.
    car_tap_records.clear();
    car_tap_data.clear();
    if (!car_table_built) {
      std::fprintf(stderr, "[coregs3] car table refused: %s\n", table_error.c_str());
      car_pending = false;
      return;
    }
    timing.lap(PhaseTimes::car_table);
    {
      gt4::coregs3::present::Counters &counters_out = gt4::coregs3::present::mutable_counters();
      counters_out.car_textured_items.fetch_add(texture_counters.items_textured, std::memory_order_relaxed);
      counters_out.car_reflection_items.fetch_add(texture_counters.items_reflected, std::memory_order_relaxed);
      counters_out.car_no_record_items.fetch_add(texture_counters.items_no_texture, std::memory_order_relaxed);
      counters_out.car_refused_items.fetch_add(texture_counters.records_refused, std::memory_order_relaxed);
    }
    if (present_debug)
      std::fprintf(stderr,
                   "[coregs3] car table: VBlank %llu draws %u items %u unique %zu live records %zu missing %u live "
                   "tap %d textured %llu reflected %llu no_texture %llu refused %llu stream_job_images %llu moved %llu "
                   "key_fallback %llu exact_tex0 %llu passthrough_emitted %llu unlit_emitted %llu\n",
                   static_cast<unsigned long long>(b.frame.vblank), car_draws_seen, car_items_seen, addresses.size(),
                   b.car_live_records.size(), car_missing_records, live_tap ? 1 : 0,
                   static_cast<unsigned long long>(texture_counters.items_textured),
                   static_cast<unsigned long long>(texture_counters.items_reflected),
                   static_cast<unsigned long long>(texture_counters.items_no_texture),
                   static_cast<unsigned long long>(texture_counters.records_refused),
                   static_cast<unsigned long long>(texture_counters.stream_job_images),
                   static_cast<unsigned long long>(texture_counters.tap_items_paired_moved),
                   static_cast<unsigned long long>(texture_counters.tap_items_pair_key_fallback),
                   static_cast<unsigned long long>(texture_counters.tap_items_pair_exact_tex0),
                   static_cast<unsigned long long>(texture_counters.car_passthrough_emitted),
                   static_cast<unsigned long long>(texture_counters.car_unlit_emitted));
    b.car_draws.reserve(b.frame.draws.size());
    std::uint64_t scanmsk_items = 0;
    for (const gt4::coregs3::CapturedDraw &draw : b.frame.draws) {
      if (draw.pass != gt4::coregs3::kPassCars) continue;
      CarDrawState state;
      state.sequence = draw.sequence;
      state.items.resize(draw.item_count);
      const std::vector<gt4::coregs3::TextureBinding> *bindings = b.car_table.for_draw(draw.sequence);
      for (std::uint32_t index = 0; index < draw.item_count; ++index) {
        CarItemState &item = state.items[index];
        if (bindings == nullptr || index >= bindings->size()) continue;
        const gt4::coregs3::TextureBinding &binding = (*bindings)[index];
        const gt4::coregs3::SampleState &sample = binding.state;
        item.push.test = static_cast<std::uint32_t>(sample.test & 0xFFFFFFFFu);
        item.push.alpha = static_cast<std::uint32_t>(sample.alpha & 0xFFFFFFFFu);
        item.push.fbmsk = sample.fbmsk;
        item.push.fog_colour = sample.fog_colour & 0xFFFFFFu;
        const CarStateFlags state_flags =
            car_state_flags(sample.test, sample.alpha, sample.prim, sample.zmsk, alpha_fail_keep);
        std::uint32_t flags = state_flags.flags;
        item.blend = state_flags.blend;
        item.date = state_flags.date;
        item.depth_write = state_flags.depth_write;
        if (binding.texture == nullptr && sample.from_tap && sample.prim_known && ((sample.prim >> 4) & 1u) == 0)
          flags |= kCarFlagUntexturedState;
        if (scanmsk && sample.scanmsk >= 2u) {
          flags |= (sample.scanmsk & 3u) << kCarFlagScanmskShift;
          ++scanmsk_items;
        }
        item.reflection = binding.reflection;
        if (binding.reflection) flags |= kCarFlagCountReflection;
        if (binding.reflection && !binding.vertex_fog.empty()) item.fog = &binding.vertex_fog;
        if (!binding.vertex_rgba.empty()) item.emitted_rgba = &binding.vertex_rgba;
        if (!binding.vertex_adc.empty()) item.adc = &binding.vertex_adc;
        // The offline car rasteriser validates each item's binding before it samples (coregs3_sampler.hpp check_binding
        // for the base items, coregs3_reflection.hpp check_reflection_binding for the reflection pass) and keeps the
        // opaque lit-colour prefetch for an item outside the measured subset. The live path must refuse the same items;
        // in the measured b.frame that is the five items carrying ALPHA 0x48, `(Cs-0)*As+Cd`, an equation the offline
        // sampler refuses (the blend is neither the normal 0x44 nor the additive 0x58 form). Sampling them would write
        // the texture unblended, which is what made the lamp bars and the far-car trim differ. (Since the Audi S4 tail
        // lights, 0x48 is the measured `additive_source` family and is drawn blended; GT4_COREGS3_CAR_BLEND_ADD_AS=0
        // refuses it again.)
        bool texture_usable = binding.texture != nullptr;
        if (texture_usable) {
          const bool accepted =
              binding.reflection
                  ? gt4::coregs3::check_reflection_binding(binding) == gt4::coregs3::ReflectionBindingStatus::ok
                  : gt4::coregs3::check_binding(binding) == gt4::coregs3::BindingStatus::ok;
          if (!accepted) {
            texture_usable = false;
            ++b.car_binding_refused;
            if (static_cast<std::int64_t>(draw.sequence) == car_debug_sequence)
              std::fprintf(stderr,
                           "[coregs3] car debug vblank %llu draw %llu item %u: binding refused (%s); lit-colour "
                           "prefetch\n",
                           static_cast<unsigned long long>(b.frame.vblank),
                           static_cast<unsigned long long>(draw.sequence), index,
                           binding.reflection
                               ? gt4::coregs3::reflection_binding_status_name(
                                     gt4::coregs3::check_reflection_binding(binding))
                               : gt4::coregs3::binding_status_name(gt4::coregs3::check_binding(binding)));
          }
        }
        if (!texture_usable && static_cast<std::int64_t>(draw.sequence) == car_debug_sequence)
          std::fprintf(stderr,
                       "[coregs3] car debug vblank %llu draw %llu item %u: untextured (texture %d from_tap %d prim_known "
                       "%d) test %08llX alpha %08llX fbmsk %08X zmsk %u prim %02X blend %d date %d zwrite %d flags %08X\n",
                       static_cast<unsigned long long>(b.frame.vblank), static_cast<unsigned long long>(draw.sequence),
                       index, binding.texture != nullptr ? 1 : 0, sample.from_tap ? 1 : 0, sample.prim_known ? 1 : 0,
                       static_cast<unsigned long long>(sample.test), static_cast<unsigned long long>(sample.alpha),
                       sample.fbmsk, sample.zmsk, static_cast<unsigned>(sample.prim), item.blend ? 1 : 0,
                       item.date ? 1 : 0, item.depth_write ? 1 : 0, flags);
        if (texture_usable) {
          const gt4::coregs3::SampledTexture &sampler = *binding.texture;
          // TASK-090 pace car wheels: a CT32 texture the item's own job found as a live target (copied by the GS
          // worker right before the job ran) is that copy, not the memory decode nor the frame-end target.
          const gt4::coregs3::live_world::JobTargetCopy *job_copy = nullptr;
          if (sampler.psm == 0u) {
            const auto record = b.car_live_records.find(draw.items[index].address);
            if (record != b.car_live_records.end() && record->second != nullptr)
              job_copy = gt4::coregs3::live_world::find_job_target_copy(*record->second, sampler.source_tex0, sampler.x0,
                                                                        sampler.y0, sampler.width, sampler.height);
          }
          const bool placed_before =
              job_copy != nullptr
                  ? b.job_copy_placements.count(std::make_tuple(job_copy->view, sampler.x0, sampler.y0, sampler.width,
                                                                sampler.height)) != 0
                  : b.atlas_placements.find(std::make_tuple(sampler.rgba, sampler.width, sampler.height)) !=
                        b.atlas_placements.end();
          AtlasPlacement placement;
          if (pack_atlas_texture(b, sampler, placement, job_copy)) {
            if (job_copy != nullptr) ++gt4::coregs3::present::mutable_counters().job_target_items;
            if (!placed_before) ++gt4::coregs3::present::mutable_counters().car_atlas_textures;
            item.push.tex0_lo = static_cast<std::uint32_t>(sampler.source_tex0 & 0xFFFFFFFFu);
            item.push.tex0_hi = static_cast<std::uint32_t>(sampler.source_tex0 >> 32);
            item.push.clamp_lo = static_cast<std::uint32_t>(sampler.source_clamp & 0xFFFFFFFFu);
            item.push.clamp_hi = static_cast<std::uint32_t>(sampler.source_clamp >> 32);
            item.push.atlas_origin = placement.x | (placement.y << 16);
            item.push.atlas_rect = (sampler.x0 | (sampler.y0 << 16));
            item.push.atlas_size = (sampler.width | (sampler.height << 16));
            flags |= kWorldFlagTextured;
            if (sampler.mmag != 0 || sampler.mmin != 0) flags |= kWorldFlagLinear;
            item.textured = true;
          } else {
            ++b.car_atlas_refused;
          }
          if (static_cast<std::int64_t>(draw.sequence) == car_debug_sequence)
            std::fprintf(stderr,
                         "[coregs3] car debug vblank %llu draw %llu item %u: tex0 %016llX psm %02X tw %u th %u %ux%u rect %u,%u "
                         "clamp %016llX wms %u wmt %u region %u..%u / %u..%u mmag %u mmin %u tcc %u tbp0 0x%04X "
                         "atlas %s %u,%u refl %d test %08llX alpha %08llX fbmsk %08X zmsk %u prim %02X fogcol %06X "
                         "blend %d date %d zwrite %d\n",
                         static_cast<unsigned long long>(b.frame.vblank), static_cast<unsigned long long>(draw.sequence), index,
                         static_cast<unsigned long long>(sampler.source_tex0),
                         static_cast<unsigned>(sampler.psm), static_cast<unsigned>(sampler.tw),
                         static_cast<unsigned>(sampler.th), static_cast<unsigned>(sampler.width),
                         static_cast<unsigned>(sampler.height), static_cast<unsigned>(sampler.x0),
                         static_cast<unsigned>(sampler.y0),
                         static_cast<unsigned long long>(sampler.source_clamp), static_cast<unsigned>(sampler.wms),
                         static_cast<unsigned>(sampler.wmt), static_cast<unsigned>(sampler.minu),
                         static_cast<unsigned>(sampler.maxu), static_cast<unsigned>(sampler.minv),
                         static_cast<unsigned>(sampler.maxv), static_cast<unsigned>(sampler.mmag),
                         static_cast<unsigned>(sampler.mmin), static_cast<unsigned>(sampler.tcc),
                         static_cast<unsigned>(sampler.tbp0), item.textured ? (placed_before ? "shared" : "placed") : "FAILED",
                         static_cast<unsigned>(placement.x), static_cast<unsigned>(placement.y),
                         binding.reflection ? 1 : 0, static_cast<unsigned long long>(sample.test),
                         static_cast<unsigned long long>(sample.alpha), sample.fbmsk, sample.zmsk,
                         static_cast<unsigned>(sample.prim), sample.fog_colour, item.blend ? 1 : 0,
                         item.date ? 1 : 0, item.depth_write ? 1 : 0);
          if (static_cast<std::int64_t>(draw.sequence) == car_debug_sequence && sampler.rgba != nullptr) {
            // The decoded texels' channel ranges (level 0), and the histogram of their alpha in eight bins.
            std::array<std::uint32_t, 4> low{255, 255, 255, 255}, high{0, 0, 0, 0};
            std::array<std::uint32_t, 8> alpha_bins{};
            const std::size_t texels = static_cast<std::size_t>(sampler.width) * sampler.height;
            for (std::size_t texel = 0; texel < texels; ++texel)
              for (int lane = 0; lane < 4; ++lane) {
                const std::uint32_t value = sampler.rgba[texel * 4 + lane];
                low[lane] = std::min(low[lane], value);
                high[lane] = std::max(high[lane], value);
                if (lane == 3) ++alpha_bins[std::min<std::uint32_t>(value / 32u, 7u)];
              }
            std::fprintf(stderr,
                         "[coregs3] car debug vblank %llu draw %llu item %u texels: R %u..%u G %u..%u B %u..%u A %u..%u "
                         "alpha bins/32 %u %u %u %u %u %u %u %u\n",
                         static_cast<unsigned long long>(b.frame.vblank), static_cast<unsigned long long>(draw.sequence),
                         index, low[0], high[0], low[1], high[1], low[2], high[2], low[3], high[3], alpha_bins[0],
                         alpha_bins[1], alpha_bins[2], alpha_bins[3], alpha_bins[4], alpha_bins[5], alpha_bins[6],
                         alpha_bins[7]);
          }
        } else if (static_cast<std::int64_t>(draw.sequence) == car_debug_sequence) {
          std::fprintf(stderr, "[coregs3] car debug vblank %llu draw %llu item %u: no texture (binding %s) refl %d test %08llX "
                               "alpha %08llX fbmsk %08X zmsk %u prim %02X\n",
                       static_cast<unsigned long long>(b.frame.vblank), static_cast<unsigned long long>(draw.sequence), index,
                       bindings == nullptr ? "missing" : "null", binding.reflection ? 1 : 0,
                       static_cast<unsigned long long>(sample.test), static_cast<unsigned long long>(sample.alpha),
                       sample.fbmsk, sample.zmsk, static_cast<unsigned>(sample.prim));
        }
        item.push.flags = flags;
      }
      b.car_draws.push_back(std::move(state));
    }
    gt4::coregs3::present::mutable_counters().car_scanmsk_items += scanmsk_items;
    b.car_valid = !b.car_draws.empty();
    build_car_meshes(b);
    car_pending = false;
    timing.lap(PhaseTimes::car_items);
  }

  // TASK-090 speed: the car meshes of a build, matched to car_draws exactly as build_frame_textured walks them (every
  // car-pass draw in order; a draw whose sequence is not the next state's skips that state).
  bool car_mesh_in_build = true;
  void build_car_meshes(FrameBuild &b) {
    b.car_meshes.clear();
    if (!car_mesh_in_build || !b.car_valid) return;
    b.car_meshes.resize(b.car_draws.size());
    std::size_t draw_index = 0;
    for (const gt4::coregs3::CapturedDraw &draw : b.frame.draws) {
      if (draw.pass != gt4::coregs3::kPassCars) continue;
      if (draw_index >= b.car_draws.size()) break;
      if (b.car_draws[draw_index].sequence != draw.sequence) {
        ++draw_index;
        continue;
      }
      FrameBuild::CarMesh &cached = b.car_meshes[draw_index++];
      cached.built = gt4::coregs3::build_mesh(b.frame.packets.data(), b.frame.packets.size(), draw,
                                              gt4::coregs3::MeshOptions{}, cached.mesh, cached.error) &&
                     !cached.mesh.indices.empty();
      if (cached.built) gt4::coregs3::shade_mesh_items(draw, cached.mesh, cached.lighting, &cached.shades);
    }
  }

  // TASK-090 car pass round: the textured car path. Same draw list and lit colours as build_frame, but every triangle is
  // emitted per item with the item's TEX0/CLAMP/atlas rectangle/UV/fog and its measured state, and the body/paint
  // reflection items carry their texgen S,T instead of the model UV. A reflection item whose texgen coordinate cannot be
  // computed is skipped and counted, never drawn with a guessed one.
  bool build_frame_textured(const std::vector<gt4::coregs3::DrawTransform> *overrides, std::uint32_t &refused,
                            std::uint32_t &unlit_draws, std::uint64_t &unlit_vertices,
                            gt4::coregs3::LightCounters &lighting) {
    const FrameBuild &fb = *front;  // the newest finished build (read under world_mutex)
    vertices.clear();
    car_ranges.clear();
    car_emitted_missing = 0;
    car_adc_culled = 0;
    refused = 0;
    unlit_draws = 0;
    unlit_vertices = 0;
    if (!fb.car_valid) return false;
    std::vector<gt4::coregs3::ShadedVertex> shades;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> instances;
    std::size_t draw_index = 0;
    // TASK-090 C0: the build may be older than the claimed frame (the builder thread falls behind on about a third of
    // the frames in a race). The timeline's matrices are the claimed frame's, so a car then takes them even when they
    // are the newest captured ones, or it stands still for a frame and jumps against a world that moves every frame
    // (the opponents looked laggy at a full 60 fps).
    const bool build_behind = fb.frame.vblank != frame.vblank;
    for (const gt4::coregs3::CapturedDraw &draw : fb.frame.draws) {
      if (draw.pass != gt4::coregs3::kPassCars) continue;
      // The instance number exactly as timeline_frame gives it: every draw with a valid, finite matrix, in draw order,
      // per id, counted before a draw missing from the car table is skipped (otherwise the next car of the same model
      // took its matrix).
      const gt4::coregs3::DrawMatrix matrix = gt4::coregs3::draw_matrix(draw);
      const bool numbered = matrix.valid && finite_rows(&matrix.row[0][0]);
      gt4::coregs3::ObjectKey key = gt4::coregs3::object_key(draw);
      std::uint32_t instance = 0;
      if (numbered) {
        bool known = false;
        for (auto &entry : instances)
          if (entry.first == key.id) {
            instance = entry.second;
            entry.second += 1;
            known = true;
            break;
          }
        if (!known) instances.push_back({key.id, 1u});
      }
      key.instance = instance;
      if (draw_index >= fb.car_draws.size() || fb.car_draws[draw_index].sequence != draw.sequence) {
        ++draw_index;
        continue;
      }
      const FrameBuild::CarMesh *cached =
          draw_index < fb.car_meshes.size() ? &fb.car_meshes[draw_index] : nullptr;
      const CarDrawState &car_state = fb.car_draws[draw_index++];
      // GT4_COREGS3_CAR_DEBUG=<sequence> (0 = every draw): why a car draw is refused before it gets a range.
      const auto report_refusal = [&](const char *reason) {
        if (car_debug_sequence < 0 ||
            (car_debug_sequence != 0 && static_cast<std::int64_t>(draw.sequence) != car_debug_sequence))
          return;
        std::fprintf(stderr, "[coregs3] car debug vblank %llu draw %llu refused: %s\n",
                     static_cast<unsigned long long>(fb.frame.vblank), static_cast<unsigned long long>(draw.sequence),
                     reason);
      };
      if (!matrix.valid) {
        report_refusal("no valid matrix");
        ++refused;
        continue;
      }
      const gt4::coregs3::DrawTransform *override = nullptr;
      if (overrides != nullptr)
        for (const gt4::coregs3::DrawTransform &candidate : *overrides)
          if (candidate.key.id == key.id && candidate.key.instance == key.instance) {
            override = &candidate;
            break;
          }
      const bool blend_override =
          override != nullptr &&
          (override->source != gt4::coregs3::TransformSource::captured_newer || build_behind);
      if (blend_override && !finite_rows(override->matrix)) {
        report_refusal("override matrix not finite");
        ++refused;
        continue;
      }
      gt4::coregs3::Mesh built_mesh;
      std::string mesh_error;
      gt4::coregs3::LightCounters draw_lighting;
      const gt4::coregs3::Mesh *mesh_source = &built_mesh;
      const std::vector<gt4::coregs3::ShadedVertex> *shades_source = &shades;
      if (cached != nullptr) {
        // Built by the build (build_car_meshes): the same mesh and lighting, off the drawing thread.
        if (!cached->built) {
          report_refusal(cached->error.empty() ? "empty mesh" : cached->error.c_str());
          ++refused;
          continue;
        }
        mesh_source = &cached->mesh;
        shades_source = &cached->shades;
        draw_lighting = cached->lighting;
      } else {
        if (!gt4::coregs3::build_mesh(fb.frame.packets.data(), fb.frame.packets.size(), draw,
                                      gt4::coregs3::MeshOptions{}, built_mesh, mesh_error) ||
            built_mesh.indices.empty()) {
          report_refusal(mesh_error.empty() ? "empty mesh" : mesh_error.c_str());
          ++refused;
          continue;
        }
        gt4::coregs3::shade_mesh_items(draw, built_mesh, draw_lighting, &shades);
      }
      const gt4::coregs3::Mesh &mesh = *mesh_source;
      const std::vector<gt4::coregs3::ShadedVertex> &draw_shades = *shades_source;
      lighting.add(draw_lighting);
      if (draw_lighting.draws_fallback != 0) ++unlit_draws;
      std::vector<std::uint32_t> first_vertex(mesh.vertices.size(), 0xFFFFFFFFu);
      for (std::uint32_t index = 0; index < mesh.vertices.size(); ++index)
        if (first_vertex[mesh.vertices[index].item] == 0xFFFFFFFFu)
          first_vertex[mesh.vertices[index].item] = index;
      std::uint32_t uv_item = 0xFFFFFFFFu;
      std::vector<float> item_uv;
      bool item_uv_ok = false;
      const auto reflection_uv = [&](std::uint32_t item) -> const std::vector<float> * {
        if (uv_item == item) return item_uv_ok ? &item_uv : nullptr;
        uv_item = item;
        item_uv.clear();
        item_uv_ok = true;
        const std::uint32_t first = first_vertex[item];
        std::uint32_t count = 0;
        for (std::uint32_t index = first; index < mesh.vertices.size() && mesh.vertices[index].item == item; ++index)
          ++count;
        item_uv.resize(static_cast<std::size_t>(count) * 2u, 0.0f);
        for (std::uint32_t index = 0; index < count; ++index) {
          gt4::coregs3::ReflectionCoordinate coordinate;
          if (gt4::coregs3::reflection_st(draw.items[item], mesh.vertices[first + index], coordinate) !=
              gt4::coregs3::ReflectionStatus::ok) {
            item_uv_ok = false;
            break;
          }
          item_uv[index * 2u] = coordinate.s;
          item_uv[index * 2u + 1u] = coordinate.t;
        }
        return item_uv_ok ? &item_uv : nullptr;
      };
      CarRange current;
      bool have_range = false;
      gt4::coregs3::PositionEncoding range_encoding = gt4::coregs3::PositionEncoding::integer_16;
      std::uint32_t current_item = 0xFFFFFFFFu;
      const auto open_range = [&](std::uint32_t item, gt4::coregs3::PositionEncoding encoding) {
        const CarItemState &item_state = car_state.items[item];
        gt4::coregs3::VertexColumns built;
        const gt4::coregs3::VertexColumns *columns = encoding == gt4::coregs3::PositionEncoding::integer_16
                                                         ? &matrix.integer_positions
                                                         : &matrix.float_positions;
        if (blend_override) {
          built = columns_from_upload_rows(override->matrix, encoding);
          columns = &built;
        }
        current = CarRange{};
        current.first = static_cast<std::uint32_t>(vertices.size());
        current.count = 0;
        current.push = item_state.push;
        current.textured = item_state.textured;
        current.blend = item_state.blend;
        current.date = item_state.date;
        current.depth_write = item_state.depth_write;
        current.reflection = item_state.reflection;
        current.sequence = draw.sequence;
        current.item = item;
        for (int column = 0; column < 4; ++column)
          for (int row = 0; row < 4; ++row) current.push.columns[column * 4 + row] = columns->column[column][row];
        range_encoding = encoding;
        have_range = true;
      };
      for (std::size_t triangle = 0; triangle + 2 < mesh.indices.size(); triangle += 3) {
        const std::uint32_t first_index = mesh.indices[triangle];
        const gt4::coregs3::MeshVertex &first = mesh.vertices[first_index];
        const std::uint32_t item = first.item;
        if (item >= car_state.items.size()) continue;
        const CarItemState &item_state = car_state.items[item];
        const gt4::coregs3::PositionEncoding encoding = gt4::coregs3::mesh_position_encoding(first);
        if (item != current_item) {
          if (have_range) car_ranges.push_back(current);
          have_range = false;
          current_item = item;
        }
        const std::vector<float> *uvs = nullptr;
        if (item_state.reflection) {
          uvs = reflection_uv(item);
          if (uvs == nullptr) {
            have_range = false;
            ++refused;
            continue;
          }
        }
        if (!have_range || encoding != range_encoding) {
          if (have_range) car_ranges.push_back(current);
          open_range(item, encoding);
        }
        const std::uint32_t first_item_vertex = first_vertex[item];
        if (item_state.adc != nullptr) {
          // The strip's kick vertex is the triangle's highest index; the GS drew nothing for it when the VU1 set ADC.
          const std::uint32_t kick =
              std::max({mesh.indices[triangle], mesh.indices[triangle + 1], mesh.indices[triangle + 2]}) -
              first_item_vertex;
          if (kick < item_state.adc->size() && (*item_state.adc)[kick] != 0) {
            // An ADC triangle is left out when the GS could not have drawn it: a corner at or behind the eye, or outside
            // the GS's 4096-unit coordinate window. The VU1 projection centres the screen at 2048 with scales 320 (x)
            // and -224 (y) (the captured projection rows), so the window spans 2048/320 = 6.4 screen half-widths
            // and 2048/224 = 9.14 half-heights. From the hood camera the car's own body wraps around the eye: its
            // triangles reach far outside, the VU1 drops them whole and the GPU would draw their visible part (a grey
            // slab). The other ADC triangles stay, as in the world path: leaving them all out also removed geometry the
            // GS draws (the interior through an opponent's windscreen, chase camera; Hypothesis: the VU1 re-emits it).
            constexpr float kGsWindowHalfWidths = 2048.0f / 320.0f;
            constexpr float kGsWindowHalfHeights = 2048.0f / 224.0f;
            bool drop = false;
            for (std::uint32_t corner = 0; corner < 3 && !drop; ++corner) {
              const gt4::coregs3::MeshVertex &source = mesh.vertices[mesh.indices[triangle + corner]];
              const float *c = current.push.columns;
              const float w = c[3] * source.position[0] + c[7] * source.position[1] + c[11] * source.position[2] + c[15];
              const float x = c[0] * source.position[0] + c[4] * source.position[1] + c[8] * source.position[2] + c[12];
              const float y = c[1] * source.position[0] + c[5] * source.position[1] + c[9] * source.position[2] + c[13];
              drop = !(w > 0.0f) || std::fabs(x) > kGsWindowHalfWidths * w || std::fabs(y) > kGsWindowHalfHeights * w;
            }
            if (drop) {
              ++car_adc_culled;
              continue;
            }
          }
        }
        for (std::uint32_t corner = 0; corner < 3; ++corner) {
          const std::uint32_t source_index = mesh.indices[triangle + corner];
          const gt4::coregs3::MeshVertex &source = mesh.vertices[source_index];
          PresentVertex vertex;
          vertex.x = source.position[0];
          vertex.y = source.position[1];
          vertex.z = source.position[2];
          vertex.red = source.color[0];
          vertex.green = source.color[1];
          vertex.blue = source.color[2];
          vertex.alpha = source.color[3];
          if (item_state.emitted_rgba != nullptr) {
            const std::uint32_t local = source_index - first_item_vertex;
            if (local < item_state.emitted_rgba->size()) {
              const std::uint32_t rgba = (*item_state.emitted_rgba)[local];
              vertex.red = static_cast<std::uint8_t>(rgba & 0xFFu);
              vertex.green = static_cast<std::uint8_t>((rgba >> 8) & 0xFFu);
              vertex.blue = static_cast<std::uint8_t>((rgba >> 16) & 0xFFu);
              vertex.alpha = static_cast<std::uint8_t>(rgba >> 24);
            } else {
              ++car_emitted_missing;
            }
          }
          if (uvs != nullptr) {
            const std::uint32_t local = source_index - first_item_vertex;
            vertex.u = local * 2u < uvs->size() ? (*uvs)[local * 2u] : 0.0f;
            vertex.v = local * 2u + 1u < uvs->size() ? (*uvs)[local * 2u + 1u] : 0.0f;
            vertex.fog = 255.0f;
            if (item_state.fog != nullptr && local < item_state.fog->size()) vertex.fog = (*item_state.fog)[local];
          } else {
            vertex.u = source.uv[0];
            vertex.v = source.uv[1];
            vertex.fog = 255.0f;
          }
          if (draw_shades[source_index].status != gt4::coregs3::LightStatus::ok) ++unlit_vertices;
          vertices.push_back(vertex);
          current.count += 1;
        }
      }
      if (have_range) car_ranges.push_back(current);
    }
    // TASK-090 C0: which car ranges can discard (their depth pre-pass).
    for (CarRange &range : car_ranges)
      range.may_discard = range_can_discard(range.push, true, vertices.data() + range.first, range.count,
                                            fb.atlas_by_origin);
    return !car_ranges.empty();
  }

  // TASK-090 live world: selects and builds the captured sky/far-underlay/course passes of the frame the claim just
  // swapped in. The selection is the offline world path's shared rule (`coregs3::world_item_exclusion`); the per-item GS
  // state is the K7 pass journal (no `.gt4tap` exists in the live path, so the table's journal branch supplies it), and
  // the pixels come from the live per-job store (`coregs3_live_world.hpp`). Every exclusion, refusal and simplification
  // is counted; nothing is guessed. Called on the claim thread with `world_mutex` held.
  // `before_mesh` runs after the world's tables and before it packs its first texture into the atlas: in a parallel
  // build it waits for the car half (which packs first) and resets the atlas when no car frame was built.
  void build_world(FrameBuild &b, const std::function<void()> &before_mesh) {
    b.world_valid = false;
    b.world_vertices.clear();
    b.world_ranges.clear();
    PhaseTimes &timing = *world_lane.timing;
    b.world_built_vblank = b.frame.vblank;
    gt4::coregs3::present::WorldFrameCounters counts;
    timing.start();
    // TASK-090 wet look: the reflection pass joins the world (its main-view items write the road's alpha mask).
    const bool wet = live_wet;
    const auto is_world_draw = [wet](std::uint32_t pass) {
      return pass == gt4::coregs3::kPassSky || pass == gt4::coregs3::kPassFarUnderlay ||
             pass == gt4::coregs3::kPassCourse || (wet && pass == gt4::coregs3::kPassReflection);
    };

    // 1. The pixels. Each world item's packet address names the VU1 job it was posted as; the live store holds the
    // texture/palette windows that job sampled, copied before it executed. The map holds the immutable job records, so
    // the table points at their texture records directly and they stay alive for the build (no per-frame copy).
    std::map<std::uint32_t, std::shared_ptr<const gt4::coregs3::live_world::JobTexture>> live_records;
    std::map<std::uint32_t, const gt4::coregs3::VramRecord *> live_map;
    std::vector<std::uint32_t> world_addresses;  // the addresses the tap snapshot needs (deduplicated below)
    const auto world_records = frame_records(b, is_world_draw);
    for (const gt4::coregs3::CapturedDraw &draw : b.frame.draws) {
      if (!is_world_draw(draw.pass)) continue;
      for (std::uint32_t index = 0; index < draw.item_count; ++index) {
        const gt4::coregs3::CapturedItem &item = draw.items[index];
        if (item.packet_bytes == 0 || live_map.count(item.address) != 0) continue;
        const auto frame_record = world_records.find(item.address);
        const std::shared_ptr<const gt4::coregs3::live_world::JobTexture> record =
            frame_record == world_records.end() ? nullptr : frame_record->second;
        if (record == nullptr) {
          counts.texture_missing += 1;
          continue;
        }
        // The measured phase: the worker's VBlank counter at a job is the capture b.frame's own + 1 (the tap's records
        // carry the same relation). A record at or above that is this b.frame's; anything older is the same material
        // uploaded into the same pages in an earlier b.frame, a counted fallback.
        if (record->vblank >= b.frame.vblank + 1) {
          counts.texture_live += 1;
        } else {
          counts.texture_stale += 1;
        }
        live_records.emplace(item.address, record);
        world_addresses.push_back(item.address);
      }
    }
    for (const auto &entry : live_records) live_map.emplace(entry.first, &entry.second->texture);
    timing.lap(PhaseTimes::world_records);

    // 2. The per-b.frame texture table: the emitted (live tap) or record state for the items, the pass journal for the
    // world items' GS state, and the live job record for their pixels. The base image is the b.frame-end GS local memory
    // over the measured world range (the `.gt4vram` vblank record's role offline): a page no job window covers decodes
    // from it, never from a zero fill. Without a base yet the table refuses those decodes and counts them.
    // The base image (world_base_slm) is copied once per build by run_build, before either half starts.
    timing.lap(PhaseTimes::world_base);
    gt4::coregs3::TextureFrameOptions texture_options;
    texture_options.world_channels = true;
    texture_options.live_job_textures = &live_map;
    // TASK-090 live world: the job records captured on the GS worker are the same PATH1 bytes the `.gt4tap` file holds.
    // Synthesizing their record view lets the offline pairing attach the emitted per-item TEX0/TEX1/CLAMP state, the
    // emitted UVs and the per-vertex fog without a capture file; the pixels still come from the live job store. When no
    // record is available the table uses the 40-byte record path and counts the refusals.
    std::vector<std::uint8_t> tap_data;
    std::vector<gt4::coregs3::TapFileRecord> tap_records;
    std::sort(world_addresses.begin(), world_addresses.end());
    world_addresses.erase(std::unique(world_addresses.begin(), world_addresses.end()), world_addresses.end());
    const bool live_tap =
        gt4::coregs3::live_world::build_tap_snapshot(b.frame.vblank, world_addresses, tap_data, tap_records,
                                                    parse_cache_enabled ? &world_lane.tap_keep_alive : nullptr);
    timing.lap(PhaseTimes::world_tap);
    texture_options.use_tap = live_tap;
    if (live_tap && parse_cache_enabled) texture_options.live_job_records_by_job = world_lane.index_records_by_job();
    gt4::coregs3::FrameTextureTable table;
    gt4::coregs3::TextureFrameCounters texture_counters;
    std::string table_error;
    if (!build_filtered_table(b.frame, world_base_slm, live_tap ? tap_data.data() : nullptr, tap_records, texture_options,
                              kWorldPassMask | (wet ? 1u << gt4::coregs3::kPassReflection : 0u), table,
                              texture_counters, world_lane, table_error)) {
      std::fprintf(stderr, "[coregs3] live world: texture table refused: %s\n", table_error.c_str());
      counts.refused_draws += 1;
      gt4::coregs3::present::note_world_frame(counts);
      return;
    }
    counts.mip_defaulted += static_cast<std::uint32_t>(texture_counters.records_level0_fallback);
    timing.lap(PhaseTimes::world_table);
    before_mesh();
    timing.start();  // the wait for the car half is not world time
    if (present_debug)
      std::fprintf(stderr,
                   "[coregs3] world table: tap %d textured %llu no_record %llu no_uv %llu decode_refused %llu "
                   "state %llu record_fallback %llu live_job %llu live_missing %llu paired %llu defaulted %llu "
                   "mip %llu\n",
                   live_tap ? 1 : 0, static_cast<unsigned long long>(texture_counters.items_textured),
                   static_cast<unsigned long long>(texture_counters.items_no_texture),
                   static_cast<unsigned long long>(texture_counters.items_no_uv),
                   static_cast<unsigned long long>(texture_counters.items_decode_refused),
                   static_cast<unsigned long long>(texture_counters.world_state_decoded),
                   static_cast<unsigned long long>(texture_counters.world_record_fallback),
                   static_cast<unsigned long long>(texture_counters.world_live_job),
                   static_cast<unsigned long long>(texture_counters.world_live_job_missing),
                   static_cast<unsigned long long>(texture_counters.tap_items_paired),
                   static_cast<unsigned long long>(texture_counters.tap_items_defaulted),
                   static_cast<unsigned long long>(texture_counters.records_level0_fallback));
    if (present_debug) {
      const gt4::coregs3::live_world::Counters &lw = gt4::coregs3::live_world::counters();
      std::fprintf(stderr, "[coregs3] world tap: snapshot jobs %llu records %llu refused %llu; state_refused %llu\n",
                   static_cast<unsigned long long>(lw.snapshot_jobs.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(lw.snapshot_vertices.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(lw.snapshot_refused.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(texture_counters.world_state_refused));
      for (std::size_t index = 0; index < texture_counters.state_refusals.size() && index < 4; ++index)
        std::fprintf(stderr, "[coregs3] world tap refusal: %s\n", texture_counters.state_refusals[index].c_str());
    }

    // 3. Select and build. Instance numbering is the timeline's exactly (accepted draws in draw order, per id), so the
    // per-tick overrides find the same object.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> instances;
    for (const gt4::coregs3::CapturedDraw &draw : b.frame.draws) {
      const gt4::coregs3::DrawMatrix matrix = gt4::coregs3::draw_matrix(draw);
      if (!matrix.valid) continue;
      gt4::coregs3::ObjectKey key = gt4::coregs3::object_key(draw);
      std::uint32_t instance = 0;
      bool known = false;
      for (auto &entry : instances)
        if (entry.first == key.id) {
          instance = entry.second;
          entry.second += 1;
          known = true;
          break;
        }
      if (!known) instances.push_back({key.id, 1u});
      key.instance = instance;
      if (!is_world_draw(draw.pass)) {
        // The reflection pass is left out only with GT4_COREGS3_WET=0 (the A/B), and counted.
        if (draw.pass == gt4::coregs3::kPassReflection) counts.skipped_reflection += draw.item_count;
        continue;
      }
      if (!live_world_background &&
          (draw.pass == gt4::coregs3::kPassSky || draw.pass == gt4::coregs3::kPassFarUnderlay)) {
        // The sky and the far underlay are the pass's own background layers: the sky is a skybox that covers the whole
        // viewport and the far underlay a distant fill. Drawing either over the CoreGS 2.0 image would hide the GS sky,
        // the HUD and every 2D layer the base already has, so the first live world keeps the base's background and draws
        // only the course (`GT4_COREGS3_WORLD_BACKGROUND=1` restores both). The items are counted per pass.
        for (std::uint32_t index = 0; index < draw.item_count; ++index) {
          if (draw.items[index].packet_bytes == 0) continue;
          if (draw.pass == gt4::coregs3::kPassSky) ++counts.sky_skipped;
          else ++counts.far_skipped;
        }
        continue;
      }

      const gt4::coregs3::ChannelScan scan =
          gt4::coregs3::scan_channels(b.frame.packets.data(), b.frame.packets.size(), draw, true);
      const std::vector<gt4::coregs3::TextureBinding> *bindings = table.for_draw(draw.sequence);
      std::vector<std::uint8_t> item_mask(draw.item_count, 0);
      // TASK-090 C0: each item's shape status (an emitted-attributes item takes its colour and UV from its stream).
      std::vector<gt4::coregs3::WorldShapeStatus> item_status(draw.item_count, gt4::coregs3::WorldShapeStatus::ok);
      std::uint32_t selected = 0;
      for (std::uint32_t index = 0; index < draw.item_count; ++index) {
        const gt4::coregs3::CapturedItem &item = draw.items[index];
        gt4::coregs3::WorldItemInput input;
        input.pass = draw.pass;
        input.reflection_course_programs = true;  // TASK-090 wet look (coregs3_world.hpp)
        input.run_valid = item.run_valid != 0;
        input.dispatch = input.run_valid ? gt4::coregs3::world_program_dispatch((item.run_itop & 0x3FFu) * 8u) : 0u;
        input.has_position = index < scan.items.size() && scan.items[index].has_position && item.packet_bytes != 0;
        const gt4::coregs3::MorphBlend morph = gt4::coregs3::morph_blend_of(draw);
        input.shape_status =
            item.packet_bytes != 0
                ? gt4::coregs3::world_shape_status(b.frame.packets.data(), b.frame.packets.size(), item, morph, nullptr)
                : gt4::coregs3::WorldShapeStatus::unsupported_program;
        const gt4::coregs3::SampleState *state =
            bindings != nullptr && index < bindings->size() ? &(*bindings)[index].state : nullptr;
        if (state != nullptr) {
          input.state_known = state->from_tap;
          input.xyoffset_known = state->xyoffset_known;
          input.xyoffset = state->xyoffset;
          input.test_known = state->test_known;
          input.test = state->test;
          input.test_zero = state->world_test_zero;
        }
        const bool paired = bindings != nullptr && index < bindings->size() && (*bindings)[index].stream_job != 0;
        const gt4::coregs3::WorldExclusion exclusion = gt4::coregs3::world_item_exclusion(input);
        if (draw.pass == gt4::coregs3::kPassReflection && exclusion != gt4::coregs3::WorldExclusion::none) {
          // TASK-090 wet look: an optional item; counted apart (and by program and reason for the debug report).
          ++counts.wet_excluded;
          ++wet_exclusions[(input.run_valid ? (item.run_itop & 0x3FFu) * 8u : 0xFFFFu) |
                           (static_cast<std::uint32_t>(exclusion) << 16) |
                           (exclusion == gt4::coregs3::WorldExclusion::no_state
                                ? (static_cast<std::uint32_t>(input.state_known) << 24) |
                                      (static_cast<std::uint32_t>(input.xyoffset_known) << 25) |
                                      (static_cast<std::uint32_t>(input.test_zero) << 26) |
                                      (static_cast<std::uint32_t>(input.test_known) << 27) |
                                      (static_cast<std::uint32_t>(state != nullptr) << 28)
                                : 0u)];
          continue;
        }
        switch (exclusion) {
        case gt4::coregs3::WorldExclusion::none:
          if (input.shape_status == gt4::coregs3::WorldShapeStatus::morph_single_key && (!a0_single_key || !paired)) {
            // A first-key 0x00A0 item is drawn only when its emitted record paired with it (coregs3_shape.hpp).
            ++counts.excluded_shape;
            ++shape_refusals[(static_cast<std::uint64_t>(input.dispatch) << 8) |
                             static_cast<std::uint64_t>(input.shape_status)];
            break;
          }
          item_mask[index] = 1;
          item_status[index] = input.shape_status;
          ++selected;
          break;
        case gt4::coregs3::WorldExclusion::itop_other:
          ++counts.excluded_itop;
          ++excluded_programs[input.run_valid ? (item.run_itop & 0x3FFu) * 8u : 0xFFFFFFFFu];
          break;
        case gt4::coregs3::WorldExclusion::shape_refused:
          ++counts.excluded_shape;
          ++shape_refusals[(static_cast<std::uint64_t>(input.dispatch) << 8) |
                           static_cast<std::uint64_t>(input.shape_status)];
          break;
        case gt4::coregs3::WorldExclusion::no_position: ++counts.excluded_no_position; break;
        case gt4::coregs3::WorldExclusion::no_state: ++counts.excluded_no_state; break;
        case gt4::coregs3::WorldExclusion::mirror: ++counts.excluded_mirror; break;
        default: break;
        }
      }
      if (selected == 0) continue;
      gt4::coregs3::MeshOptions mesh_options;
      mesh_options.world_channels = true;
      mesh_options.item_mask = item_mask.data();
      gt4::coregs3::Mesh mesh;
      std::string mesh_error;
      if (!gt4::coregs3::build_mesh(b.frame.packets.data(), b.frame.packets.size(), draw, mesh_options, mesh, mesh_error) ||
          mesh.indices.empty()) {
        ++counts.refused_draws;
        continue;
      }
      // TASK-090 world shading: the offline renderer's measured per-item VU1 lighting (coregs3_lighting.hpp,
      // shade_mesh_items) applied to the world's vertices, each item with its own program, light block and selector.
      // An item whose selector or block cannot be used keeps its decoded base colour and is counted, never shaded with
      // guessed constants. GT4_COREGS3_WORLD_LIGHT=0 keeps the base colours and is the A/B.
      gt4::coregs3::LightCounters draw_lighting;
      if (live_world_light) {
        gt4::coregs3::shade_mesh_items(draw, mesh, draw_lighting, nullptr);
        counts.light_draws_lit += static_cast<std::uint32_t>(draw_lighting.draws_lit);
        counts.light_draws_fallback += static_cast<std::uint32_t>(draw_lighting.draws_fallback);
        counts.light_vertices_lit += draw_lighting.vertices_lit;
        counts.light_vertices_fallback += draw_lighting.vertices_fallback;
      }
      ++counts.draws;
      counts.items += selected;
      counts.vertices += mesh.vertices.size();
      counts.triangles += mesh.indices.size() / 3;

      // One range per contiguous run of triangles of one item: each carries its item's GS state, texture binding and
      // emitted per-vertex fog. An item without a usable texture binding is skipped (the CoreGS 2.0 base already holds
      // the faithful pixels there) and counted by reason, never drawn with a constant bright vertex colour.
      std::vector<std::uint32_t> first_vertex(mesh.vertices.size(), 0xFFFFFFFFu);
      for (std::uint32_t index = 0; index < mesh.vertices.size(); ++index)
        if (first_vertex[mesh.vertices[index].item] == 0xFFFFFFFFu) first_vertex[mesh.vertices[index].item] = index;
      WorldRange current;
      bool have_range = false;
      std::uint32_t current_item = 0xFFFFFFFFu;
      std::uint32_t skipped_item = 0xFFFFFFFFu;
      const std::vector<std::uint8_t> *current_fog = nullptr;
      std::uint32_t current_first = 0;
      bool current_fog_on = false;
      const auto close_range = [&] {
        if (!have_range) return;
        if (current.count != 0) b.world_ranges.push_back(current);
        have_range = false;
      };
      // Fills `next` with the item's state and texture; false when the item has no usable binding (counted by reason).
      const auto open_range = [&](std::uint32_t item_index, bool item_has_uv) -> bool {
        WorldRange next;
        next.sky = draw.pass == gt4::coregs3::kPassSky;
        next.wet = draw.pass == gt4::coregs3::kPassReflection;
        next.object_id = key.id;
        next.object_instance = key.instance;
        next.sequence = draw.sequence;
        next.item = item_index;
        next.pass = draw.pass;
        if (item_index < draw.item_count) {
          next.address = draw.items[item_index].address;
          const gt4::coregs3::CapturedItem &probe_item = draw.items[item_index];
          if (probe_item.run_valid != 0)
            next.dispatch = gt4::coregs3::world_program_dispatch((probe_item.run_itop & 0x3FFu) * 8u);
        }
        WorldPush &push = next.push;
        for (int column = 0; column < 4; ++column)
          for (int row = 0; row < 4; ++row) push.columns[column * 4 + row] = matrix.row[row][column];
        const gt4::coregs3::TextureBinding *binding =
            bindings != nullptr && item_index < bindings->size() ? &(*bindings)[item_index] : nullptr;
        const gt4::coregs3::SampleState state =
            binding != nullptr ? binding->state : gt4::coregs3::measured_sample_state();
        if (binding != nullptr) next.stream_job = binding->stream_job;
        push.test = static_cast<std::uint32_t>(state.test & 0xFFFFFFFFu);
        push.alpha = static_cast<std::uint32_t>(state.alpha & 0xFFFFFFFFu);
        push.fbmsk = state.fbmsk;
        push.fog_colour = state.fog_colour & 0xFFFFFFu;
        next.depth_write = !(world_zmsk && state.zmsk != 0);
        std::uint32_t flags = 0;
        const bool alpha_test = (state.test & 1u) != 0;
        const std::uint32_t afail = static_cast<std::uint32_t>((state.test >> 12) & 3u);
        if (alpha_test) {
          flags |= kWorldFlagAlphaTest;
          if (afail != 0) {
            if (alpha_fail_keep) flags |= kWorldFlagAlphaFailKeep;
            ++counts.alpha_fail_defaulted;  // the counter keeps its name: items with AFAIL other than KEEP
          }
        }
        // Fog: the emitted per-vertex fog toward FOGCOL when the item's PRIM.FGE is on. The sky pass's measured state
        // has no fog; it is drawn only with GT4_COREGS3_WORLD_BACKGROUND and stays unfogged then (the offline rule).
        if (live_world_fog && ((state.prim >> 5) & 1u) != 0 && draw.pass != gt4::coregs3::kPassSky)
          flags |= kWorldFlagFog;
        if (((state.prim >> 6) & 1u) != 0) {
          const gt4::coregs3::BlendEquation equation = gt4::coregs3::decode_blend_equation(state.alpha);
          const std::uint32_t packed = (equation.a & 3u) | ((equation.b & 3u) << 2) | ((equation.c & 3u) << 4) |
                                       ((equation.d & 3u) << 6) | ((equation.fix & 0xFFu) << 8);
          flags |= kWorldFlagBlend | (packed << 8u);
          ++counts.blend_deferred;  // the counter keeps its name: items drawn with the blend (no longer deferred)
        }
        if (draw.pass != gt4::coregs3::kPassSky) {
          // The world pipeline implements the measured course rule (ZTE on, ZTST GEQUAL). A pass or item whose journal
          // TEST asks for another depth rule is drawn with that rule and counted, never silently assumed to match.
          const std::uint32_t zte = (push.test >> 16) & 1u;
          const std::uint32_t ztst = (push.test >> 17) & 3u;
          if (zte == 0 || ztst != 2) ++counts.depth_defaulted;
        }
        bool textured = false;
        if (binding != nullptr && binding->texture != nullptr &&
            gt4::coregs3::check_world_binding(*binding) == gt4::coregs3::BindingStatus::ok) {
          const gt4::coregs3::SampledTexture &sampler = *binding->texture;
          const bool placed_before =
              b.atlas_placements.find(std::make_tuple(sampler.rgba, sampler.width, sampler.height)) !=
              b.atlas_placements.end();
          AtlasPlacement placement;
          const bool placed = pack_atlas_texture(b, sampler, placement);
          if (!placed) {
            ++counts.atlas_refused;
          } else {
            if (!placed_before) ++counts.atlas_textures;
            push.tex0_lo = static_cast<std::uint32_t>(sampler.source_tex0 & 0xFFFFFFFFu);
            push.tex0_hi = static_cast<std::uint32_t>(sampler.source_tex0 >> 32);
            push.clamp_lo = static_cast<std::uint32_t>(sampler.source_clamp & 0xFFFFFFFFu);
            push.clamp_hi = static_cast<std::uint32_t>(sampler.source_clamp >> 32);
            push.atlas_origin = placement.x | (placement.y << 16);
            push.atlas_rect = (sampler.x0 | (sampler.y0 << 16));
            push.atlas_size = (sampler.width | (sampler.height << 16));
            flags |= kWorldFlagTextured;
            textured = true;
            if (sampler.mmag != 0 || sampler.mmin != 0) {
              if (live_world_bilinear) {
                flags |= kWorldFlagLinear;
                ++counts.filter_linear;
              } else {
                ++counts.filter_defaulted;  // the A/B forces nearest
              }
            }
          }
        }
        if (!textured && binding != nullptr && binding->state.from_tap && binding->state.prim_known &&
            ((binding->state.prim >> 4) & 1u) == 0) {
          // TASK-090 C0: the item's emitted PRIM has TME off: the GS draws it with its Gouraud colour alone, so the native
          // world does too (no texture flag) instead of leaving a hole when the base 3D is replaced.
          ++counts.untextured_drawn;
          push.flags = flags;
          current = next;
          have_range = true;
          return true;
        }
        if (!textured) {
          // Name the reason and leave the pixel to the CoreGS 2.0 base: a missing binding never becomes a bright
          // constant colour.
          ++counts.texture_untextured;
          if (binding != nullptr && binding->texture != nullptr) {
            ++counts.texture_refused;
          } else if (item_index < draw.item_count &&
                     draw.items[item_index].texture_record == gt4::coregs3::kNoRecord) {
            ++counts.texture_no_record;
          } else if (!item_has_uv) {
            ++counts.texture_no_uv;
          } else if (gt4::coregs3::light_program_of_item(draw.items[item_index]) ==
                     gt4::coregs3::LightProgram::body_paint) {
            ++counts.texture_texgen;
          } else {
            ++counts.texture_refused;
          }
          return false;
        }
        push.flags = flags;
        current = next;
        have_range = true;
        return true;
      };

      // TASK-090 C0 (back faces): the vertex that closes a triangle (the GS kick: the highest of its three item-local
      // indices, for strips and lists alike), and the sign of the triangle's screen area under the range's columns (0
      // when a corner is at or behind the eye, or the triangle is edge-on).
      const std::vector<std::uint8_t> *current_adc = nullptr;
      bool current_clip_pieces = false;  // the item's job sent near-plane clip pieces (TextureBinding::near_clip_pieces)
      const std::vector<std::uint32_t> *current_rgba = nullptr;  // the emitted colours of the current item, if used
      const std::vector<std::array<float, 2>> *current_uv = nullptr;  // its emitted texture coordinates, if used
      int current_back_sign = 0;
      const auto triangle_kick = [&](std::size_t at) {
        return static_cast<std::uint32_t>(std::max({mesh.indices[at], mesh.indices[at + 1], mesh.indices[at + 2]}));
      };
      // The facing of a triangle's part in front of the camera, for a triangle that crosses the camera plane (a corner
      // at clip w <= 0, where the screen sign is undefined): the sign of det[x y w] of its clip corners, which equals
      // the screen area's sign wherever all three w are positive and is the facing of the clipped part otherwise.
      // 0 when no corner crosses the plane.
      // The clip-space z of a triangle's corners (the matrix's z row): the VU1 keeps the part with z >= 0.
      const auto corner_clip_z = [&](std::size_t at, const WorldPush &push, double out[3]) {
        bool below = false;
        for (int corner = 0; corner < 3; ++corner) {
          const gt4::coregs3::MeshVertex &source = mesh.vertices[mesh.indices[at + corner]];
          float p[3];
          if (source.has_lane_position) {
            for (int axis = 0; axis < 3; ++axis) p[axis] = static_cast<float>(source.lane_position[axis]);
          } else if (source.has_raw_position) {
            for (int axis = 0; axis < 3; ++axis) p[axis] = static_cast<float>(source.raw_position[axis]);
          } else {
            for (int axis = 0; axis < 3; ++axis) p[axis] = source.position[axis];
          }
          out[corner] = static_cast<double>(push.columns[2]) * p[0] + static_cast<double>(push.columns[6]) * p[1] +
                        static_cast<double>(push.columns[10]) * p[2] + push.columns[14];
          if (out[corner] < 0.0) below = true;
        }
        return below;
      };
      // The largest per-axis distance between two corners of a triangle, in model units.
      const auto triangle_span = [&](std::size_t at) {
        float p[3][3];
        for (int corner = 0; corner < 3; ++corner) {
          const gt4::coregs3::MeshVertex &source = mesh.vertices[mesh.indices[at + corner]];
          for (int axis = 0; axis < 3; ++axis)
            p[corner][axis] = source.has_lane_position  ? static_cast<float>(source.lane_position[axis])
                              : source.has_raw_position ? static_cast<float>(source.raw_position[axis])
                                                        : source.position[axis];
        }
        float span = 0.0f;
        for (int axis = 0; axis < 3; ++axis)
          span = std::max({span, std::fabs(p[0][axis] - p[1][axis]), std::fabs(p[1][axis] - p[2][axis]),
                           std::fabs(p[2][axis] - p[0][axis])});
        return span;
      };
      const auto triangle_crossing_sign = [&](std::size_t at, const WorldPush &push) {
        double c[3][3];
        bool crossing = false;
        for (int corner = 0; corner < 3; ++corner) {
          const gt4::coregs3::MeshVertex &source = mesh.vertices[mesh.indices[at + corner]];
          float p[3];
          if (source.has_lane_position) {
            for (int axis = 0; axis < 3; ++axis) p[axis] = static_cast<float>(source.lane_position[axis]);
          } else if (source.has_raw_position) {
            for (int axis = 0; axis < 3; ++axis) p[axis] = static_cast<float>(source.raw_position[axis]);
          } else {
            for (int axis = 0; axis < 3; ++axis) p[axis] = source.position[axis];
          }
          const int rows[3] = {0, 1, 3};
          for (int k = 0; k < 3; ++k)
            c[corner][k] = static_cast<double>(push.columns[rows[k]]) * p[0] + push.columns[4 + rows[k]] * p[1] +
                           push.columns[8 + rows[k]] * p[2] + push.columns[12 + rows[k]];
          if (!(c[corner][2] > 0.0)) crossing = true;
        }
        if (!crossing) return 0;
        const double det = c[0][0] * (c[1][1] * c[2][2] - c[2][1] * c[1][2]) -
                           c[1][0] * (c[0][1] * c[2][2] - c[2][1] * c[0][2]) +
                           c[2][0] * (c[0][1] * c[1][2] - c[1][1] * c[0][2]);
        return det > 0.0 ? 1 : det < 0.0 ? -1 : 0;
      };
      const auto triangle_screen_sign = [&](std::size_t at, const WorldPush &push) {
        float sx[3], sy[3];
        for (int corner = 0; corner < 3; ++corner) {
          const gt4::coregs3::MeshVertex &source = mesh.vertices[mesh.indices[at + corner]];
          float p[3];
          if (source.has_lane_position) {
            for (int axis = 0; axis < 3; ++axis) p[axis] = static_cast<float>(source.lane_position[axis]);
          } else if (source.has_raw_position) {
            for (int axis = 0; axis < 3; ++axis) p[axis] = static_cast<float>(source.raw_position[axis]);
          } else {
            for (int axis = 0; axis < 3; ++axis) p[axis] = source.position[axis];
          }
          float clip[4];
          for (int row = 0; row < 4; ++row)
            clip[row] = push.columns[row] * p[0] + push.columns[4 + row] * p[1] + push.columns[8 + row] * p[2] +
                        push.columns[12 + row];
          if (!(clip[3] > 0.0f) || !std::isfinite(clip[3])) return 0;
          sx[corner] = clip[0] / clip[3];
          sy[corner] = clip[1] / clip[3];
        }
        const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
        return area > 0.0f ? 1 : area < 0.0f ? -1 : 0;
      };
      for (std::size_t triangle = 0; triangle + 2 < mesh.indices.size(); triangle += 3) {
        const gt4::coregs3::MeshVertex &first = mesh.vertices[mesh.indices[triangle]];
        if (!have_range && first.item == skipped_item) continue;
        if (!have_range || first.item != current_item) {
          close_range();
          current_item = first.item;
          const gt4::coregs3::TextureBinding *binding =
              bindings != nullptr && first.item < bindings->size() ? &(*bindings)[first.item] : nullptr;
          const bool item_has_uv =
              first_vertex[first.item] < mesh.vertices.size() && mesh.vertices[first_vertex[first.item]].has_uv;
          if (!open_range(first.item, item_has_uv)) {
            skipped_item = first.item;
            current_fog = nullptr;
            continue;
          }
          skipped_item = 0xFFFFFFFFu;
          current_fog = binding != nullptr && !binding->vertex_fog.empty() ? &binding->vertex_fog : nullptr;
          current_first = first_vertex[first.item];
          // TASK-090 C0: an item whose VU1 lighting program is not modelled (High Speed Ring's point-lit 0x0EA0) takes
          // the colour the VU1 emitted for each vertex, from its paired stream; without one it keeps the decoded colour,
          // counted.
          current_rgba = nullptr;
          current_uv = nullptr;
          // TASK-090 Seoul buildings: an item paired with its job's record by emission order (TextureBinding::emitted_uv)
          // takes that record's colour and texture coordinates too.
          const bool emitted_attributes =
              (first.item < item_status.size() &&
               item_status[first.item] == gt4::coregs3::WorldShapeStatus::emitted_attributes) ||
              (binding != nullptr && binding->emitted_uv);
          if (first.item < draw.item_count &&
              (emitted_attributes ||
               gt4::coregs3::light_program_of_item(draw.items[first.item]) == gt4::coregs3::LightProgram::none)) {
            if (binding != nullptr && !binding->vertex_rgba.empty()) {
              current_rgba = &binding->vertex_rgba;
              ++counts.colour_emitted;
            }
          }
          // TASK-090 C0: 0x1278's V2-32 form: the texture coordinates the VU1 emitted (S/Q, T/Q), from the stream.
          if (emitted_attributes && binding != nullptr && !binding->vertex_uv.empty()) {
            current_uv = &binding->vertex_uv;
            ++counts.uv_emitted;
          }
          // TASK-090 C0: the VU1 culls back faces by emitting the closing vertex without a drawing kick (XYZ ADC). The
          // paired stream's flags say which triangles the GS skipped; the item's drawn triangles give its front winding
          // in this frame's projection. A skipped triangle facing the other way is a culled back face and is dropped
          // (drawn, it ties in depth with the front face and wins or loses per pixel: the blinking guard rails). A
          // skipped triangle facing the front is the VU1's clipping, which the GPU does itself: it is kept.
          current_back_sign = 0;
          if (cull_back_faces && binding != nullptr && !binding->vertex_adc.empty()) {
            const std::vector<std::uint8_t> &adc = binding->vertex_adc;
            int drawn_front[2] = {0, 0};  // drawn triangles with negative / positive screen area
            for (std::size_t other = triangle; other + 2 < mesh.indices.size(); other += 3) {
              if (mesh.vertices[mesh.indices[other]].item != first.item) break;
              const std::uint32_t kick = triangle_kick(other) - current_first;
              if (kick >= adc.size() || adc[kick] != 0) continue;
              const int sign = triangle_screen_sign(other, current.push);
              if (sign != 0) ++drawn_front[sign > 0 ? 1 : 0];
            }
            // The drawn triangles' majority winding is the item's front. The minority may be a few triangles seen almost
            // edge-on, which our projection orients differently from the VU1's (a crossed-plane tree: one such
            // triangle made the whole item count as double-sided on alternate frames, and its culled back faces
            // reappeared as a second tree). A minority above one in eight is a double-sided item: nothing is dropped.
            // Nothing drawn (the whole item culled, like the back of a guard rail): the course's front winding, which
            // the mesh builder makes one for every item (measured, High Speed Ring VBlank 4,200: 445 single-sided
            // items front "+" under a negative-determinant transform, 5 "-", none mirrored), flipped for a mirroring
            // transform.
            const int majority = std::max(drawn_front[0], drawn_front[1]);
            const int minority = std::min(drawn_front[0], drawn_front[1]);
            if (majority > 0 && minority * 8 <= majority) current_back_sign = drawn_front[0] >= drawn_front[1] ? 1 : -1;
            current.drawn_negative = drawn_front[0];
            current.drawn_positive = drawn_front[1];
            if (drawn_front[0] == 0 && drawn_front[1] == 0) {
              const float *m = current.push.columns;  // the linear part: columns 0..2, rows 0..2
              const double determinant =
                  static_cast<double>(m[0]) * (static_cast<double>(m[5]) * m[10] - static_cast<double>(m[9]) * m[6]) -
                  static_cast<double>(m[4]) * (static_cast<double>(m[1]) * m[10] - static_cast<double>(m[9]) * m[2]) +
                  static_cast<double>(m[8]) * (static_cast<double>(m[1]) * m[6] - static_cast<double>(m[5]) * m[2]);
              if (determinant != 0.0) current_back_sign = determinant < 0.0 ? -1 : 1;
            }
            current_adc = &adc;
            current_clip_pieces = binding->near_clip_pieces;
            current.back_sign = current_back_sign;
          } else {
            current_adc = nullptr;
            current_clip_pieces = false;
          }
          current_fog_on = (current.push.flags & kWorldFlagFog) != 0;
          current.first = static_cast<std::uint32_t>(b.world_vertices.size());
          if (current_fog_on && current_fog != nullptr) ++counts.fog_items;
        }
        bool adc_skipped = false;
        bool clip_near = false;
        double clip_z[3] = {0.0, 0.0, 0.0};
        if (current_adc != nullptr) {
          const std::uint32_t kick = triangle_kick(triangle) - current_first;
          if (kick < current_adc->size() && (*current_adc)[kick] != 0) {
            adc_skipped = true;
            if (current_back_sign != 0 && triangle_screen_sign(triangle, current.push) == current_back_sign) {
              ++counts.back_faces_culled;
              continue;
            }
            // A skipped triangle crossing the camera plane has no screen sign: its part in front of the camera faces by
            // the homogeneous determinant. One facing away is a back face the VU1's clipper culls (Trial Mountain
            // VBlank 3,000: a grass bank seen from behind beside a trackside camera, drawn over the whole screen).
            if (near_cull && current_back_sign != 0 && triangle_crossing_sign(triangle, current.push) == current_back_sign) {
              ++counts.near_dropped;
              continue;
            }
            // An item the VU1 sent nothing of: every triangle of it was culled or clipped, and its back-face sign is only
            // the course's winding guess. A skipped triangle of it that crosses the camera plane was clipped away by the
            // VU1, whatever its facing, so it is not drawn (Apricot Hill VBlank 6,250: the arch's shadow on the road,
            // drawn over the whole screen as a dark slab while the car drives under the Dunlop arch).
            // A strip join: an edge over half the 16-bit position range (Apricot Hill VBlank 6,200: 65,180 units, the
            // arch's shadow drawn as a dark band across the road; the VU1 sent no piece of it).
            if (near_cull && near_span && triangle_span(triangle) > kStripJoinSpan &&
                triangle_crossing_sign(triangle, current.push) != 0) {
              ++counts.near_dropped;
              continue;
            }
            if (near_cull && near_clip && current_clip_pieces && corner_clip_z(triangle, current.push, clip_z)) {
              clip_near = true;
            } else if (near_cull && near_unknown_cull && current.drawn_negative == 0 && current.drawn_positive == 0 &&
                       triangle_crossing_sign(triangle, current.push) != 0) {
              ++counts.near_dropped;
              continue;
            }
            ++counts.adc_front_kept;
          }
        }
        // A triangle the VU1 sent to the GS (not skipped) with a corner at or behind the camera plane: the GS has no
        // clipper and rasterises the projected corners, which lands off screen or as a sliver; the GPU's clip draws its
        // whole front part instead (Deep Forest VBlank 4,700: a hillside triangle with a corner at w = -38.8 drawn over
        // the sky after the second tunnel). Such a triangle is not drawn.
        if (near_cull && !adc_skipped && triangle_crossing_sign(triangle, current.push) != 0) {
          ++counts.near_drawn_dropped;
          continue;
        }
        WorldVertex corners[3];
        for (std::uint32_t corner = 0; corner < 3; ++corner) {
          const gt4::coregs3::MeshVertex &source = mesh.vertices[mesh.indices[triangle + corner]];
          WorldVertex vertex;
          if (source.has_lane_position) {
            vertex.x = static_cast<float>(source.lane_position[0]);
            vertex.y = static_cast<float>(source.lane_position[1]);
            vertex.z = static_cast<float>(source.lane_position[2]);
          } else if (source.has_raw_position) {
            vertex.x = static_cast<float>(source.raw_position[0]);
            vertex.y = static_cast<float>(source.raw_position[1]);
            vertex.z = static_cast<float>(source.raw_position[2]);
          } else {
            vertex.x = source.position[0];
            vertex.y = source.position[1];
            vertex.z = source.position[2];
          }
          vertex.red = source.color[0];
          vertex.green = source.color[1];
          vertex.blue = source.color[2];
          vertex.alpha = source.color[3];
          if (current_rgba != nullptr) {
            const std::uint32_t local = static_cast<std::uint32_t>(mesh.indices[triangle + corner]) - current_first;
            if (local < current_rgba->size()) {
              const std::uint32_t rgba = (*current_rgba)[local];
              vertex.red = static_cast<std::uint8_t>(rgba & 0xFFu);
              vertex.green = static_cast<std::uint8_t>((rgba >> 8) & 0xFFu);
              vertex.blue = static_cast<std::uint8_t>((rgba >> 16) & 0xFFu);
              vertex.alpha = static_cast<std::uint8_t>(rgba >> 24);
            } else {
              ++counts.colour_emitted_missing;
            }
          }
          vertex.u = source.uv[0];
          vertex.v = source.uv[1];
          if (current_uv != nullptr) {
            const std::uint32_t local = static_cast<std::uint32_t>(mesh.indices[triangle + corner]) - current_first;
            if (local < current_uv->size()) {
              vertex.u = (*current_uv)[local][0];
              vertex.v = (*current_uv)[local][1];
            }
          }
          if (current_fog_on) {
            const std::uint32_t local = static_cast<std::uint32_t>(mesh.indices[triangle + corner]) - current_first;
            if (current_fog != nullptr && local < current_fog->size()) {
              vertex.fog = static_cast<float>((*current_fog)[local]);
            } else {
              ++counts.fog_missing;  // the 255 identity keeps the colour; counted, never guessed
            }
          }
          corners[corner] = vertex;
        }
        if (!clip_near) {
          for (const WorldVertex &vertex : corners) b.world_vertices.push_back(vertex);
          current.count += 3;
          continue;
        }
        // Sutherland-Hodgman against clip z >= 0; clip-space linear weights are the perspective-correct ones, and the
        // positions are affine in the model, so every attribute interpolates with the same weight.
        const auto mix = [](const WorldVertex &a, const WorldVertex &c, double t) {
          const auto lerp = [t](float x, float y) { return static_cast<float>(x + (y - x) * t); };
          const auto lerp8 = [t](std::uint8_t x, std::uint8_t y) {
            return static_cast<std::uint8_t>(std::lround(x + (static_cast<double>(y) - x) * t));
          };
          WorldVertex out = a;
          out.x = lerp(a.x, c.x);
          out.y = lerp(a.y, c.y);
          out.z = lerp(a.z, c.z);
          out.u = lerp(a.u, c.u);
          out.v = lerp(a.v, c.v);
          out.fog = lerp(a.fog, c.fog);
          out.red = lerp8(a.red, c.red);
          out.green = lerp8(a.green, c.green);
          out.blue = lerp8(a.blue, c.blue);
          out.alpha = lerp8(a.alpha, c.alpha);
          return out;
        };
        WorldVertex polygon[4];
        int count = 0;
        for (int corner = 0; corner < 3; ++corner) {
          const int next = (corner + 1) % 3;
          const double d0 = clip_z[corner], d1 = clip_z[next];
          if (d0 >= 0.0) polygon[count++] = corners[corner];
          if ((d0 >= 0.0) != (d1 >= 0.0)) polygon[count++] = mix(corners[corner], corners[next], d0 / (d0 - d1));
        }
        if (count < 3) {
          ++counts.near_dropped;
          continue;
        }
        ++counts.near_clipped;
        for (int fan = 1; fan + 1 < count; ++fan) {
          b.world_vertices.push_back(polygon[0]);
          b.world_vertices.push_back(polygon[fan]);
          b.world_vertices.push_back(polygon[fan + 1]);
          current.count += 3;
        }
      }
      close_range();
    }
    probe_world(b);
    // TASK-090 C0: which course ranges can discard (their depth pre-pass, recorded per tick).
    for (WorldRange &range : b.world_ranges)
      range.may_discard = !range.sky && range_can_discard(range.push, false, b.world_vertices.data() + range.first,
                                                          range.count, b.atlas_by_origin);
    timing.lap(PhaseTimes::world_mesh);
    b.world_items_drawn = counts.items >= counts.texture_untextured ? counts.items - counts.texture_untextured : 0;
    b.world_items_lost = static_cast<std::uint64_t>(counts.excluded_itop) + counts.excluded_shape +
                         counts.excluded_no_state + counts.excluded_no_position + counts.texture_untextured;
    counts.post_items = post_enabled ? counts.items : 0;
    counts.post_faithful = (post_enabled && post_faithful) ? counts.items : 0;
    counts.post_env_missing = post_env_missing_frame ? 1u : 0u;
    b.world_valid = !b.world_ranges.empty();
    if (!b.world_valid && (counts.draws != 0 || counts.excluded_itop + counts.excluded_shape +
                                              counts.excluded_no_state + counts.excluded_mirror +
                                              counts.excluded_no_position != 0)) {
      std::fprintf(stderr, "[coregs3] live world: no drawable world ranges in b.frame %llu (draws %u)\n",
                   static_cast<unsigned long long>(b.frame.vblank), counts.draws);
    }
    gt4::coregs3::present::note_world_frame(counts);
  }

  // Claims the newest complete captured frame and records it in the presentation timeline. Called once per guest
  // VBlank by the backend, whether or not a picture is drawn: the timeline must sample every 60 Hz guest state.
  // One claimed frame's CPU build into `b` (b.frame holds the frame): the car table, then the world. On the builder
  // thread (async) or on the drawing thread (GT4_COREGS3_ASYNC_BUILD=0); nothing here touches Vulkan or `front`.
  // TASK-090 C0 diagnostic: GT4_COREGS3_ATLAS_DUMP=<vblank>:<path> writes the first build at or after that VBlank: its
  // atlas (`<path>.ppm`, the used rectangle, RGB) and one line per car item (`<path>.txt`: draw, item, flags, TEX0,
  // atlas origin/size, reflection). Builder thread only; never on by default.
  void maybe_dump_atlas(const FrameBuild &b) {
    // GT4_COREGS3_ATLAS_DUMP=<first>-<last>:<path>: every build whose frame is in the range, as <path>.<frame>.ppm (the
    // atlas's used rectangle), <path>.<frame>.alpha.pgm (its alpha lane) and <path>.<frame>.txt (the car items, with each
    // one's paired stream).
    static const std::tuple<long long, long long, std::string> target = [] {
      std::tuple<long long, long long, std::string> value{-1, -1, {}};
      if (const char *text = std::getenv("GT4_COREGS3_ATLAS_DUMP")) {
        const char *colon = std::strchr(text, ':');
        char *end = nullptr;
        const long long first = std::strtoll(text, &end, 10);
        const long long last = (end != nullptr && *end == '-') ? std::strtoll(end + 1, nullptr, 10) : first;
        if (colon != nullptr) value = {first, last, std::string(colon + 1)};
      }
      return value;
    }();
    const long long frame_vblank = static_cast<long long>(b.frame.vblank);
    if (std::get<0>(target) < 0 || frame_vblank < std::get<0>(target) || frame_vblank > std::get<1>(target)) return;
    const std::string base = std::get<2>(target) + "." + std::to_string(frame_vblank);
    const std::uint32_t w = b.world_atlas_used_w, h = b.world_atlas_used_h;
    const std::vector<std::uint8_t> &pixels = atlas_persistent ? atlas_mirror : b.world_atlas_pixels;
    if (std::FILE *file = std::fopen((base + ".ppm").c_str(), "wb")) {
      std::fprintf(file, "P6\n%u %u\n255\n", w, h);
      for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x)
          std::fwrite(pixels.data() + (static_cast<std::size_t>(y) * kAtlasWidth + x) * 4u, 1, 3, file);
      std::fclose(file);
    }
    if (std::FILE *file = std::fopen((base + ".alpha.pgm").c_str(), "wb")) {  // the alpha lane (GS 0x80 = 1.0)
      std::fprintf(file, "P5\n%u %u\n255\n", w, h);
      for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x)
          std::fputc(pixels[(static_cast<std::size_t>(y) * kAtlasWidth + x) * 4u + 3u], file);
      std::fclose(file);
    }
    if (std::FILE *file = std::fopen((base + ".txt").c_str(), "w")) {
      std::fprintf(file,
                   "# frame %llu\n# draw item textured reflection flags tex0 origin size rect address record stream_job "
                   "stream_vblank\n",
                   static_cast<unsigned long long>(b.frame.vblank));
      for (const CarDrawState &draw : b.car_draws) {
        const std::vector<gt4::coregs3::TextureBinding> *bindings =
            b.car_table.for_draw(static_cast<std::uint32_t>(draw.sequence));
        const gt4::coregs3::CapturedDraw *captured = nullptr;
        for (const gt4::coregs3::CapturedDraw &candidate : b.frame.draws)
          if (candidate.sequence == draw.sequence) captured = &candidate;
        for (std::size_t index = 0; index < draw.items.size(); ++index) {
          const CarItemState &item = draw.items[index];
          const gt4::coregs3::TextureBinding *binding =
              bindings != nullptr && index < bindings->size() ? &(*bindings)[index] : nullptr;
          const std::uint32_t address =
              captured != nullptr && index < captured->item_count ? captured->items[index].address : 0u;
          std::fprintf(file, "%llu %zu %d %d %08X %08X%08X %08X %08X %08X %08X %u %llu %llu\n",
                       static_cast<unsigned long long>(draw.sequence), index, item.textured ? 1 : 0,
                       item.reflection ? 1 : 0, item.push.flags, item.push.tex0_hi, item.push.tex0_lo,
                       item.push.atlas_origin, item.push.atlas_size, item.push.atlas_rect, address,
                       binding != nullptr ? binding->texture_record : 0xFFFFFFFFu,
                       static_cast<unsigned long long>(binding != nullptr ? binding->stream_job : 0),
                       static_cast<unsigned long long>(binding != nullptr ? binding->stream_vblank : 0));
        }
      }
      std::fclose(file);
    }
  }

  // TASK-090 C0 diagnostics: GT4_COREGS3_WORLD_PROBE=<first>-<last>:<x>,<y> prints, for every build whose frame is in
  // the range, each world range with a triangle over display pixel (x, y) (640x448, the captured projection, not the
  // tick's interpolated one): its draw and item, packet address, paired job, TEX0, TEST, flags, atlas origin, mean
  // vertex colour, and per covering triangle its screen winding and depth (1/w). Each line also names the item's pass
  // and VU1 program, and every sky and far-underlay range of the frame is listed first with its screen box (the
  // vertices in front of the camera) and how many vertices are behind it. Reports only.
  void probe_world(const FrameBuild &b) const {
    static const std::array<long long, 4> probe = [] {
      std::array<long long, 4> value{-1, -1, 0, 0};
      if (const char *text = std::getenv("GT4_COREGS3_WORLD_PROBE")) {
        long long first = 0, last = 0, x = 0, y = 0;
        if (std::sscanf(text, "%lld-%lld:%lld,%lld", &first, &last, &x, &y) == 4) value = {first, last, x, y};
        else std::fprintf(stderr, "[coregs3] GT4_COREGS3_WORLD_PROBE=%s is not <first>-<last>:<x>,<y>; ignored\n", text);
      }
      return value;
    }();
    const long long frame = static_cast<long long>(b.frame.vblank);
    if (probe[0] < 0 || frame < probe[0] || frame > probe[1]) return;
    const float px = static_cast<float>(probe[2]) + 0.5f, py = static_cast<float>(probe[3]) + 0.5f;
    for (std::size_t index = 0; index < b.world_ranges.size(); ++index) {
      const WorldRange &range = b.world_ranges[index];
      if (range.pass != gt4::coregs3::kPassSky && range.pass != gt4::coregs3::kPassFarUnderlay) continue;
      float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
      std::uint32_t behind = 0;
      double colour_sum[4] = {0, 0, 0, 0};
      for (std::uint32_t v = 0; v < range.count; ++v) {
        const WorldVertex &vertex = b.world_vertices[range.first + v];
        colour_sum[0] += vertex.red;
        colour_sum[1] += vertex.green;
        colour_sum[2] += vertex.blue;
        colour_sum[3] += vertex.alpha;
        float clip[4];
        for (int row = 0; row < 4; ++row)
          clip[row] = range.push.columns[row] * vertex.x + range.push.columns[4 + row] * vertex.y +
                      range.push.columns[8 + row] * vertex.z + range.push.columns[12 + row];
        if (!(clip[3] > 0.0f)) {
          ++behind;
          continue;
        }
        const float x = (clip[0] / clip[3] * 0.5f + 0.5f) * 640.0f, y = (-clip[1] / clip[3] * 0.5f + 0.5f) * 448.0f;
        lo[0] = std::min(lo[0], x);
        lo[1] = std::min(lo[1], y);
        hi[0] = std::max(hi[0], x);
        hi[1] = std::max(hi[1], y);
      }
      std::fprintf(stderr,
                   "[coregs3] world probe %lld background range %zu pass %u dispatch %04X seq %llu item %u vertices %u "
                   "behind %u box %.0f,%.0f-%.0f,%.0f tex0 %08X%08X test %08X flags %08X job %llu colour %.0f %.0f %.0f "
                   "%.0f\n",
                   frame, index, range.pass,
                   range.dispatch, static_cast<unsigned long long>(range.sequence), range.item, range.count, behind,
                   lo[0], lo[1], hi[0], hi[1], range.push.tex0_hi, range.push.tex0_lo, range.push.test, range.push.flags,
                   static_cast<unsigned long long>(range.stream_job), colour_sum[0] / std::max(range.count, 1u),
                   colour_sum[1] / std::max(range.count, 1u), colour_sum[2] / std::max(range.count, 1u),
                   colour_sum[3] / std::max(range.count, 1u));
    }
    for (std::size_t index = 0; index < b.world_ranges.size(); ++index) {
      const WorldRange &range = b.world_ranges[index];
      bool printed = false;
      for (std::uint32_t corner = 0; corner + 2 < range.count; corner += 3) {
        float sx[3], sy[3], inverse_w[3];
        bool behind = false;
        for (int k = 0; k < 3; ++k) {
          const WorldVertex &v = b.world_vertices[range.first + corner + k];
          float clip[4];
          for (int row = 0; row < 4; ++row)
            clip[row] = range.push.columns[row] * v.x + range.push.columns[4 + row] * v.y +
                        range.push.columns[8 + row] * v.z + range.push.columns[12 + row];
          if (!(clip[3] > 0.0f)) behind = true;
          inverse_w[k] = 1.0f / clip[3];
          sx[k] = (clip[0] / clip[3] * 0.5f + 0.5f) * 640.0f;
          sy[k] = (-clip[1] / clip[3] * 0.5f + 0.5f) * 448.0f;
        }
        if (behind) continue;
        const float e0 = (sx[2] - sx[1]) * (py - sy[1]) - (sy[2] - sy[1]) * (px - sx[1]);
        const float e1 = (sx[0] - sx[2]) * (py - sy[2]) - (sy[0] - sy[2]) * (px - sx[2]);
        const float e2 = (sx[1] - sx[0]) * (py - sy[0]) - (sy[1] - sy[0]) * (px - sx[0]);
        if (!((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0))) continue;
        const float area = e0 + e1 + e2;
        if (area == 0.0f) continue;
        if (!printed) {
          double sum[4] = {0, 0, 0, 0};
          for (std::uint32_t v = 0; v < range.count; ++v) {
            const WorldVertex &vertex = b.world_vertices[range.first + v];
            sum[0] += vertex.red;
            sum[1] += vertex.green;
            sum[2] += vertex.blue;
            sum[3] += vertex.alpha;
          }
          std::fprintf(stderr,
                       "[coregs3] world probe %lld range %zu seq %llu pass %u dispatch %04X item %u address %08X job %llu "
                       "tex0 %08X%08X test %08X flags %08X origin %08X sky %d colour %.0f %.0f %.0f %.0f drawn -%d +%d back %d\n",
                       frame, index, static_cast<unsigned long long>(range.sequence), range.pass, range.dispatch,
                       range.item, range.address,
                       static_cast<unsigned long long>(range.stream_job), range.push.tex0_hi, range.push.tex0_lo,
                       range.push.test, range.push.flags, range.push.atlas_origin, range.sky ? 1 : 0,
                       sum[0] / range.count, sum[1] / range.count, sum[2] / range.count, sum[3] / range.count,
                       range.drawn_negative, range.drawn_positive, range.back_sign);
          printed = true;
        }
        const float depth = (e0 * inverse_w[0] + e1 * inverse_w[1] + e2 * inverse_w[2]) / area;
        float uv[2];
        for (int axis = 0; axis < 2; ++axis) {
          float sum = 0.0f;
          for (int k = 0; k < 3; ++k) {
            const WorldVertex &v = b.world_vertices[range.first + corner + k];
            sum += (k == 0 ? e0 : k == 1 ? e1 : e2) * inverse_w[k] * (axis == 0 ? v.u : v.v);
          }
          uv[axis] = sum / area / depth;  // perspective-correct
        }
        std::fprintf(stderr, "[coregs3] world probe %lld   triangle %u winding %c depth %.6f uv %.4f %.4f\n", frame,
                     corner / 3, area > 0.0f ? '+' : '-', depth, uv[0], uv[1]);
      }
    }
  }

  // TASK-090 C0: the live job record of each item address of the passes `wanted` accepts, for this build's frame
  // (live_world::records_for_frame: the job the GS worker ran at frame + 1, not the newest repost of the packet).
  template <typename Wanted>
  std::unordered_map<std::uint32_t, std::shared_ptr<const gt4::coregs3::live_world::JobTexture>> frame_records(
      const FrameBuild &b, Wanted wanted) {
    std::vector<std::uint32_t> addresses;
    for (const gt4::coregs3::CapturedDraw &draw : b.frame.draws) {
      if (!wanted(draw.pass)) continue;
      for (std::uint32_t index = 0; index < draw.item_count; ++index)
        if (draw.items[index].packet_bytes != 0) addresses.push_back(draw.items[index].address);
    }
    std::sort(addresses.begin(), addresses.end());
    addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
    return gt4::coregs3::live_world::records_for_frame(b.frame.vblank, addresses);
  }

  // The GS memory image the GS worker noted at the build's frame + 1, into world_base_slm: the base both tables decode
  // against (the car half and the world half read it, neither writes it).
  void copy_base_image(const FrameBuild &b) {
    std::vector<std::uint8_t> base_bytes;
    std::uint32_t base_first = 0, base_blocks = 0;
    std::uint64_t base_vblank = 0;
    auto bytes = world_base_slm.local.bytes();
    std::fill(bytes.begin(), bytes.end(), 0);
    world_base_slm.covered.clear();
    if (gt4::coregs3::live_world::copy_vram_base(base_bytes, base_first, base_blocks, base_vblank, b.frame.vblank + 1u)) {
      const std::size_t at = static_cast<std::size_t>(base_first) * gt4::coregs3::vram::kBlockBytes;
      if (at + base_bytes.size() <= bytes.size()) {
        std::memcpy(bytes.data() + at, base_bytes.data(), base_bytes.size());
        world_base_slm.cover(gt4::coregs3::vram::Window{base_first, base_blocks});
      }
    }
    if (present_debug)
      std::fprintf(stderr, "[coregs3] world base: blocks 0x%04X..0x%04X vblank %llu\n", base_first,
                   base_blocks == 0 ? 0u : base_first + base_blocks - 1u, static_cast<unsigned long long>(base_vblank));
  }

  void run_build(FrameBuild &b, const gt4::coregs3::FrameSnapshot &claimed) {
    if (&claimed != &b.frame) b.frame = claimed;
    const auto wall_start = std::chrono::steady_clock::now();
    gt4::coregs3::vif_decode_cache_begin_build();
    // TASK-090 speed work: the base image both halves decode against, copied once (it was copied by each half).
    timing.start();
    if (car_textures || live_world_enabled) copy_base_image(b);
    timing.lap(PhaseTimes::world_base);
    car_lane.timing = &car_timing;
    world_lane.timing = &timing;
    car_timing.on = timing.on;
    const auto reset_without_cars = [this, &b] {
      if (!b.car_textures_frame) reset_atlas(b);
    };
    if (live_world_enabled && parallel_build && !table_verify) {
      // The car half on a helper thread; the world builds its tables meanwhile and waits for it before packing.
      std::future<void> car_half = std::async(std::launch::async, [this, &b] { build_car_table(b); });
      bool waited = false;
      build_world(b, [&] {
        car_half.wait();
        waited = true;
        reset_without_cars();
      });
      car_half.get();
      if (!waited) reset_without_cars();
    } else {
      build_car_table(b);
      if (live_world_enabled) {
        build_world(b, reset_without_cars);
      } else {
        b.world_valid = false;
        b.world_vertices.clear();
        b.world_ranges.clear();
      }
    }
    timing.absorb(car_timing);
    if (timing.on)
      timing.wall_us += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - wall_start).count());
    maybe_dump_atlas(b);
    ++builds_done;
    if (builds_done % 600 == 0 && !shape_refusals.empty()) {
      std::fprintf(stderr, "[coregs3] live world shape refusals (items over the session):");
      for (const auto &[key, items] : shape_refusals)
        std::fprintf(stderr, " 0x%04llX:%s=%llu", static_cast<unsigned long long>(key >> 8),
                     gt4::coregs3::world_shape_status_name(static_cast<gt4::coregs3::WorldShapeStatus>(key & 0xFFu)),
                     static_cast<unsigned long long>(items));
      std::fprintf(stderr, "\n");
    }
    if (present_debug && !wet_exclusions.empty()) {
      // dispatch / WorldExclusion / for no_state: state_known, xyoffset_known, test_zero, test_known, binding (bits 0-4)
      std::fprintf(stderr, "[coregs3] wet exclusions (items over the session, dispatch/reason/state bits):");
      for (const auto &[key, items] : wet_exclusions)
        std::fprintf(stderr, " 0x%04X/%u/%02X=%llu", key & 0xFFFFu, (key >> 16) & 0xFFu, key >> 24,
                     static_cast<unsigned long long>(items));
      std::fprintf(stderr, "\n");
    }
    if (builds_done % 600 == 0 && !excluded_programs.empty()) {
      std::vector<std::pair<std::uint64_t, std::uint32_t>> sorted;
      for (const auto &[dispatch, items] : excluded_programs) sorted.emplace_back(items, dispatch);
      std::sort(sorted.rbegin(), sorted.rend());
      std::fprintf(stderr, "[coregs3] live world excluded programs (items over the session):");
      for (std::size_t index = 0; index < sorted.size() && index < 8; ++index) {
        if (sorted[index].second == 0xFFFFFFFFu)
          std::fprintf(stderr, " invalid=%llu", static_cast<unsigned long long>(sorted[index].first));
        else
          std::fprintf(stderr, " 0x%04X=%llu", sorted[index].second, static_cast<unsigned long long>(sorted[index].first));
      }
      std::fprintf(stderr, "\n");
    }
    ++timing.frames;
    if (timing.on && timing.frames % PhaseTimes::kReportFrames == 0)
      std::fprintf(stderr,
                   "[coregs3] present builds: %s, display lag %llu, claimed frames skipped while the builder was busy "
                   "%llu, frames shown with an older build %llu (of another shot, not drawn: %llu), VBlanks waiting "
                   "for the builder %llu (%.1f ms)\n",
                   pipeline_active() ? "builder thread, pipelined" : async_build ? "builder thread" : "inline",
                   static_cast<unsigned long long>(display_lag), static_cast<unsigned long long>(builds_skipped),
                   static_cast<unsigned long long>(builds_behind), static_cast<unsigned long long>(shot_mismatches),
                   static_cast<unsigned long long>(pipeline_waits), pipeline_wait_ms);
    if (timing.on && timing.frames % PhaseTimes::kReportFrames == 0)
      std::fprintf(stderr, "[coregs3] present stale: guest frames with CoreGS 2.0's 3D because the newest build was over %llu "
                   "VBlanks old: %llu\n",
                   static_cast<unsigned long long>(stale_vblanks),
                   static_cast<unsigned long long>(stale_frames.load(std::memory_order_relaxed)));
    if (timing.on && timing.frames % PhaseTimes::kReportFrames == 0 && atlas_persistent)
      std::fprintf(stderr,
                   "[coregs3] persistent atlas: %zu entries in %zu shelves (%u free rows), placed %llu, evicted %llu, "
                   "refused %llu; uploaded %llu rectangles, %.1f MB; staging overflows %llu\n",
                   atlas_table.size(), atlas_table.shelves().shelf_count(), atlas_table.shelves().free_rows(),
                   static_cast<unsigned long long>(atlas_table.placed),
                   static_cast<unsigned long long>(atlas_table.evicted),
                   static_cast<unsigned long long>(atlas_table.refused),
                   static_cast<unsigned long long>(atlas_uploads.load(std::memory_order_relaxed)),
                   static_cast<double>(atlas_upload_bytes.load(std::memory_order_relaxed)) / 1e6,
                   static_cast<unsigned long long>(atlas_staging_overflows.load(std::memory_order_relaxed)));
    timing.report_if_due();
  }

  void builder_main() {
    std::unique_lock<std::mutex> lock(build_mutex);
    for (;;) {
      build_cv.wait(lock, [this] { return builder_stop || build_requested; });
      if (builder_stop) return;
      build_requested = false;
      builder_busy = true;
      FrameBuild *target = back;
      lock.unlock();
      run_build(*target, target->frame);
      if (pipeline_active()) {
        // The claim thread swaps the build in at the VBlank the base shows its frame (note_guest_frame).
        lock.lock();
        builder_busy = false;
        build_ready = true;
        build_cv.notify_all();
        continue;  // the lock is held again, as the wait at the top of the loop expects
      }
      {
        const std::lock_guard<std::mutex> swap_lock(world_mutex);
        std::swap(front, back);
        front_atlas_build.store(front->atlas_build, std::memory_order_release);
      }
      lock.lock();
      builder_busy = false;
    }
  }

  // The claim side of the builder: copy the newest claimed frame into `back` and wake the builder, unless it is still
  // building an earlier frame (the draw then keeps the previous build; the next claim asks again).
  void request_build() {
    const std::lock_guard<std::mutex> lock(build_mutex);
    if (builder_busy || build_requested) {
      ++builds_skipped;
      return;
    }
    // TASK-090 speed work: with car textures (the default) the draw reads only the claimed frame's VBlank and draw count
    // after this hand-off (the geometry comes from the build), so the snapshot is swapped into the build instead of
    // copied (megabytes of packets at a race start, on the GS worker). The non-textured A/B draws from `frame` itself.
    if (car_textures) {
      const std::uint64_t vblank = frame.vblank;
      const std::uint32_t draw_count = frame.draw_count;
      std::swap(back->frame, frame);
      frame.vblank = vblank;
      frame.draw_count = draw_count;
    } else {
      back->frame = frame;
    }
    build_requested = true;
    build_cv.notify_one();
  }

  // Lag 3 or more: the frame claimed one VBlank early (W - lag + 1) must still be one whose VU1 jobs have all run.
  bool pipeline_active() const {
    return async_build && build_pipeline && car_textures && !claim_newest && display_lag >= 3u;
  }

  // TASK-090 camera cuts: true when a build of `built` would draw another shot than `shown` shows.
  static bool another_shot(const gt4::coregs3::FrameSnapshot &built, const gt4::coregs3::FrameSnapshot &shown) {
    return gt4::coregs3::another_shot(built.draw_count, built.camera, shown.draw_count, shown.camera);
  }

  // TASK-090 camera cuts, the pipelined claim (pipeline_active). At VBlank W:
  //   1. the displayed frame is the newest claimed one at or before W - lag (the frame the base shows): the timeline is
  //      noted with it, so the cars' matrices and the frame header are always the base's frame;
  //   2. the newest finished build not newer than that frame is swapped in (after waiting up to
  //      GT4_COREGS3_BUILD_WAIT_MS for it when its build is still running; 0 by default);
  //   3. the next frame (W - lag + 1, the newest whose VU1 jobs have run) is claimed and handed to the builder when it
  //      is idle, so its build has one VBlank before the base shows it.
  // When the builder keeps up, the world is the base's frame; when it does not, the world is the newest older build and
  // the cars take the displayed frame's matrices (build_behind), as before.
  bool note_guest_frame_pipelined(std::uint64_t worker_vblank, bool trace) {
    // 1. The displayed frame.
    bool displayed = false;
    if (worker_vblank >= display_lag) {
      const std::uint64_t shown = worker_vblank - display_lag;
      while (!display_queue.empty() && display_queue.front().vblank <= shown) {
        std::swap(shown_frame, display_queue.front());
        display_queue.pop_front();
        displayed = true;
      }
      if (displayed) {
        // The draw reads only the header of `frame` with car textures on (the geometry comes from the build).
        frame.vblank = shown_frame.vblank;
        frame.draw_count = shown_frame.draw_count;
        frame.camera = shown_frame.camera;
      }
    }
    // 2. Its build, or the newest older one. An older build of another shot (a camera cut, or 3D against none) would
    //    show the wrong picture: then the VBlank waits for the displayed frame's build (GT4_COREGS3_CUT_WAIT_MS, 100 by
    //    default; a new shot's first build decodes its textures cold and takes a few VBlanks), and draws nothing when
    //    that build is not the displayed frame's either.
    bool swapped = false;
    const auto swap_in_ready = [&] {
      if (build_ready && back->frame.vblank <= frame.vblank) {
        build_ready = false;
        const std::lock_guard<std::mutex> lock(world_mutex);
        std::swap(front, back);
        front_atlas_build.store(front->atlas_build, std::memory_order_release);
        swapped = true;
      }
    };
    const auto wait_for_build = [&](std::unique_lock<std::mutex> &lock, double milliseconds) {
      const auto before = std::chrono::steady_clock::now();
      build_cv.wait_for(lock, std::chrono::duration<double, std::milli>(milliseconds),
                        [this] { return build_ready || builder_stop; });
      ++pipeline_waits;
      pipeline_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count();
    };
    shot_mismatch = false;
    {
      std::unique_lock<std::mutex> lock(build_mutex);
      const auto own_build_running = [&] {
        return (builder_busy || build_requested) && back->frame.vblank <= frame.vblank;
      };
      swap_in_ready();
      if (displayed && front->frame.vblank != frame.vblank && own_build_running() && build_wait_ms > 0.0) {
        wait_for_build(lock, build_wait_ms);
        swap_in_ready();
      }
      if (displayed && another_shot(front->frame, frame)) {
        if (own_build_running() && cut_wait_ms > 0.0) {
          wait_for_build(lock, cut_wait_ms);
          swap_in_ready();
        }
        shot_mismatch = another_shot(front->frame, frame);
      }
    }
    if (displayed) {
      has_frame = true;
      frame_drew_any = false;
      gt4::coregs3::present::note_timeline_frame(shown_frame.timeline, shown_frame.camera);
      if (front->frame.vblank != frame.vblank) ++builds_behind;
      if (shot_mismatch) ++shot_mismatches;
    } else {
      // No new complete frame: the previous batch must not be drawn (or presented) again.
      gt4::coregs3::present::clear_host_clock_plan();
    }
    // 3. The next frame.
    const std::uint64_t newest = trace ? gt4::coregs3::present::newest_unclaimed_vblank() : 0;
    const bool claimed = worker_vblank + 1u >= display_lag &&
                         gt4::coregs3::present::claim_through(claim_snapshot, worker_vblank + 1u - display_lag);
    bool handed = false;
    if (claimed) {
      DisplayFrame &queued = display_queue.emplace_back();
      queued.vblank = claim_snapshot.vblank;
      queued.draw_count = claim_snapshot.draw_count;
      queued.camera = claim_snapshot.camera;
      queued.timeline = gt4::coregs3::present::prepare_timeline_frame(claim_snapshot);
      while (display_queue.size() > 8u) display_queue.pop_front();
      {
        const std::lock_guard<std::mutex> lock(build_mutex);
        if (!builder_busy && !build_requested && !build_ready) {
          std::swap(back->frame, claim_snapshot);
          build_requested = true;
          handed = true;
        } else {
          ++builds_skipped;
        }
      }
      if (handed) build_cv.notify_all();
    }
    if (trace)
      std::fprintf(stderr,
                   "[coregs3] claim-trace worker %llu newest %llu claimed %s%llu%s | shows %s%llu with build %llu%s%s\n",
                   static_cast<unsigned long long>(worker_vblank), static_cast<unsigned long long>(newest),
                   claimed ? "" : "none ", static_cast<unsigned long long>(claimed ? display_queue.back().vblank : 0),
                   handed ? " (to the builder)" : claimed ? " (builder busy)" : "", displayed ? "" : "no new frame, ",
                   static_cast<unsigned long long>(frame.vblank), static_cast<unsigned long long>(front->frame.vblank),
                   swapped ? " (swapped in)" : "", shot_mismatch ? ", another shot: not drawn" : "");
    return true;
  }

  bool note_guest_frame(std::uint64_t worker_vblank, std::string &error) {
    if (!initialised) {
      error = "the CoreGS 3.0 present layer is not initialised";
      return false;
    }
    static const char *claim_trace = std::getenv("GT4_COREGS3_CLAIM_TRACE");  // <first>-<last> worker VBlanks
    const char *trace_last = claim_trace != nullptr ? std::strchr(claim_trace, '-') : nullptr;
    const bool trace_claim = claim_trace != nullptr && worker_vblank >= std::strtoull(claim_trace, nullptr, 10) &&
                             worker_vblank <= std::strtoull(trace_last != nullptr ? trace_last + 1 : claim_trace,
                                                            nullptr, 10);
    last_worker_vblank.store(worker_vblank, std::memory_order_relaxed);
    if (pipeline_active()) return note_guest_frame_pipelined(worker_vblank, trace_claim);
    // TASK-090 C0: a frame whose VU1 jobs the GS worker has run (V + 1 <= worker_vblank - 1), so every item finds its
    // own job record; claiming the newest published frame bound the course to the record an older frame left at the
    // same packet address (wrong signs and boards). Camera cuts: the frame the base shows, V = worker_vblank - lag.
    const std::uint64_t newest_before = trace_claim ? gt4::coregs3::present::newest_unclaimed_vblank() : 0;
    const bool claimed = claim_newest || worker_vblank < display_lag
                             ? gt4::coregs3::present::claim_latest(frame)
                             : gt4::coregs3::present::claim_through(frame, worker_vblank - display_lag);
    if (trace_claim)
      std::fprintf(stderr, "[coregs3] claim-trace worker %llu newest %llu claimed %s%llu draws %u\n",
                   static_cast<unsigned long long>(worker_vblank), static_cast<unsigned long long>(newest_before),
                   claimed ? "" : "none, keeps ", static_cast<unsigned long long>(frame.vblank),
                   frame.draw_count);
    if (!claimed) {
      // No new complete frame: the previous batch must not be drawn (or presented) again.
      gt4::coregs3::present::clear_host_clock_plan();
      return true;
    }
    has_frame = true;
    frame_drew_any = false;
    gt4::coregs3::present::note_guest_frame(frame);
    if (car_textures) car_pending = true;
    if (live_world_enabled) {
      // The inline build is lazy (render() runs it when a tick is due), so a headless run that draws one frame in 200
      // does not pay the world's CPU work on the other 199. The flag is set under the mutex that also guards the build.
      const std::lock_guard<std::mutex> lock(world_mutex);
      world_pending = true;
    }
    if (async_build && (car_textures || live_world_enabled)) request_build();
    return true;
  }

  // Records the copy of the composed image into `base_image` (the first tick of a guest frame) or the restore of that
  // base into the target (every later tick). Both images stay in GENERAL; only the access masks change. Without the
  // restore, the second tick of a 120 Hz frame would draw over the first tick's cars.
  void record_base_copy(VkImage target, std::uint32_t width, std::uint32_t height, bool first_tick) {
    const auto make = [](VkImage image, VkAccessFlags source, VkAccessFlags destination, bool from_undefined) {
      VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      barrier.srcAccessMask = source;
      barrier.dstAccessMask = destination;
      barrier.oldLayout = from_undefined ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
      barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.image = image;
      barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      return barrier;
    };
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = region.srcSubresource;
    region.extent = {width, height, 1};
    if (first_tick) {
      // Composition (or the previous tick) wrote the target with a compute/fragment shader; the base starts undefined.
      VkImageMemoryBarrier before[2] = {
          make(target, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, false),
          make(base_image, 0, VK_ACCESS_TRANSFER_WRITE_BIT, !base_general)};
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, before);
      gt4_hwd_vkCmdCopyImage(command, target, VK_IMAGE_LAYOUT_GENERAL, base_image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
      VkImageMemoryBarrier after[2] = {
          make(base_image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, false),
          make(target, VK_ACCESS_TRANSFER_READ_BIT,
               VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, false)};
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                  0, nullptr, 2, after);
      base_general = true;
    } else {
      VkImageMemoryBarrier before = make(target, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, false);
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                  nullptr, 0, nullptr, 1, &before);
      gt4_hwd_vkCmdCopyImage(command, base_image, VK_IMAGE_LAYOUT_GENERAL, target, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
      VkImageMemoryBarrier after =
          make(target, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, false);
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  0, 0, nullptr, 0, nullptr, 1, &after);
    }
  }

  // One presentation tick: uploads the vertices build_frame produced and draws them over `target` (after saving or
  // restoring the composed base). Waits for the submission before returning.
  // TASK-090 C1: the synthetic raster test (PresentLayer::draw_raster_test). A build of its own with car textures on
  // and no world, the ranges packed as the live path packs a car item (car_state_flags, untextured state, the same
  // discard rule), identity columns that put each vertex at its pixel with depth 1/w, then the live draw_tick.
  FrameBuild raster_test_build;
  std::uint64_t raster_test_serial = 0;
  bool draw_raster_test(const std::vector<RasterTestRange> &tests, std::uint64_t target, std::uint32_t width,
                        std::uint32_t height, const SubmitOverlay &submit, std::string &error) {
    if (!initialised) {
      error = "the CoreGS 3.0 present layer is not initialised";
      return false;
    }
    if (width == 0 || height == 0) return true;
    if (!ensure_depth(width, height, error) || !ensure_base_image(width, height, error)) return false;
    const std::lock_guard<std::mutex> world_lock(world_mutex);
    FrameBuild &fb = raster_test_build;
    fb.car_textures_frame = true;
    fb.car_valid = true;
    fb.car_built_vblank = ++raster_test_serial;
    fb.world_valid = false;
    fb.world_ranges.clear();
    fb.world_atlas_used_w = 0;
    fb.world_atlas_used_h = 0;
    fb.atlas_uses.clear();
    fb.target_copies.clear();
    car_ranges.clear();
    vertices.clear();
    const std::unordered_map<std::uint32_t, AtlasPlacement> no_atlas;
    for (const RasterTestRange &test : tests) {
      CarRange range;
      range.first = static_cast<std::uint32_t>(vertices.size());
      range.count = static_cast<std::uint32_t>(test.vertices.size() / 3u * 3u);
      // clip = (x, y, 0, w): c0 = (1,0,0,0), c1 = (0,1,0,0), c2 = (0,0,0,1), c3 = 0; the vertex stage flips y.
      const float columns[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
      std::memcpy(range.push.columns, columns, sizeof columns);
      range.push.test = static_cast<std::uint32_t>(test.test & 0xFFFFFFFFu);
      range.push.alpha = static_cast<std::uint32_t>(test.alpha & 0xFFFFFFFFu);
      range.push.fbmsk = test.fbmsk;
      const CarStateFlags state = car_state_flags(test.test, test.alpha, test.prim, test.zmsk, alpha_fail_keep);
      range.push.flags = state.flags | kCarFlagUntexturedState;
      if ((test.prim & (1u << 6)) != 0 && (range.push.flags & kCarFlagBlend) == 0) {
        // TASK-090 C5 tests: every equation blends here, as the world stage packs them (the car stage blends only the
        // measured families); the fragment stages share the blend arithmetic.
        const gt4::coregs3::BlendEquation equation = gt4::coregs3::decode_blend_equation(test.alpha);
        const std::uint32_t packed = (equation.a & 3u) | ((equation.b & 3u) << 2) | ((equation.c & 3u) << 4) |
                                     ((equation.d & 3u) << 6) | ((equation.fix & 0xFFu) << 8);
        range.push.flags |= kCarFlagBlend | (packed << 8u);
        range.blend = true;
      }
      range.textured = false;
      range.blend = state.blend;
      range.date = state.date;
      range.depth_write = state.depth_write;
      for (std::uint32_t index = 0; index < range.count; ++index) {
        const RasterTestVertex &source = test.vertices[index];
        PresentVertex vertex;
        const float ndc_x = source.x / static_cast<float>(width) * 2.0f - 1.0f;
        const float ndc_y = source.y / static_cast<float>(height) * 2.0f - 1.0f;
        vertex.x = ndc_x * source.w;
        vertex.y = -ndc_y * source.w;
        vertex.z = source.w;
        vertex.red = source.r;
        vertex.green = source.g;
        vertex.blue = source.b;
        vertex.alpha = source.a;
        vertices.push_back(vertex);
      }
      range.may_discard = range_can_discard(range.push, true, vertices.data() + range.first, range.count, no_atlas);
      car_ranges.push_back(range);
    }
    for (std::uint32_t &word : post_words) word = 0;  // raw GS rules: no post chain
    FrameBuild *const live_front = front;
    front = &fb;
    const bool drawn = draw_tick(target, width, height, submit, true, error);
    front = live_front;
    if (!drawn) return false;
    return finish_pending_submission() || (error = "vkWaitForFences failed after the raster test", false);
  }

  // TASK-090 speed work: waits for the last submission of the pass when one is pending, then does what needed it
  // finished: the fragment counters (the exact written-fragment counts of that tick, for the F8 report, zeroed for the
  // next recording; the host-visible coherent buffer needs no flush) and the target view it used. With the tick wait off
  // the counters are therefore one tick late.
  bool finish_pending_submission() {
    const VkDevice device = config.device;
    if (submission_pending) {
      if (gt4_hw_vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return false;
      submission_pending = false;
      if (fragment_count_mapped != nullptr) {
        const std::uint32_t *counts = static_cast<const std::uint32_t *>(fragment_count_mapped);
        last_reflection_written = counts[0];
        last_world_written = counts[1];
        last_reflection_date_failed = counts[2];
        last_reflection_entered = counts[3];
        last_reflection_samples = last_reflection_written;
        last_world_samples = last_world_written;
        gt4::coregs3::present::mutable_counters().car_reflection_fragments.store(last_reflection_written,
                                                                                 std::memory_order_relaxed);
        std::memset(fragment_count_mapped, 0, 16);
      }
    }
    if (pending_target_view != VK_NULL_HANDLE) {
      gt4_hwd_vkDestroyImageView(device, pending_target_view, nullptr);
      pending_target_view = VK_NULL_HANDLE;
    }
    if (pending_attach_framebuffer != VK_NULL_HANDLE) {
      gt4_hwd_vkDestroyFramebuffer(device, pending_attach_framebuffer, nullptr);
      pending_attach_framebuffer = VK_NULL_HANDLE;
    }
    if (pending_attach_view != VK_NULL_HANDLE) {
      gt4_hwd_vkDestroyImageView(device, pending_attach_view, nullptr);
      pending_attach_view = VK_NULL_HANDLE;
    }
    return true;
  }

  bool draw_tick(std::uint64_t target, std::uint32_t width, std::uint32_t height, const SubmitOverlay &submit,
                 bool first_tick, std::string &error) {
    const FrameBuild &fb = *front;  // the newest finished build (read under world_mutex)
    const VkDevice device = config.device;
    const VkDeviceSize vertex_bytes = static_cast<VkDeviceSize>(vertices.size()) * sizeof(PresentVertex);
    if (!ensure_vertex_buffer(vertex_bytes, error)) return false;

    // The previous submission is always waited for before returning, but keep the rule explicit: nothing may still use
    // the vertex buffer, the descriptor set or the temporary view when they are rewritten.
    if (!finish_pending_submission()) {
      error = "vkWaitForFences failed before the CoreGS 3.0 present pass";
      return false;
    }
    if (gt4_hw_vkResetFences(device, 1, &fence) != VK_SUCCESS) {
      error = "vkResetFences failed for the CoreGS 3.0 present pass";
      return false;
    }
    tick_timing.lap(PhaseTimes::tick_wait_previous);
    std::memcpy(vertex_mapped, vertices.data(), static_cast<std::size_t>(vertex_bytes));  // coherent: no flush

    // TASK-090 live world: a new frame's world data is uploaded once, before its first tick. The claim thread built it
    // under `world_mutex` (render holds it for the whole tick loop), and the previous submission was waited for above.
    const bool upload_world = live_world_enabled && fb.world_valid && world_uploaded_vblank != fb.world_built_vblank;
    const bool upload_car_atlas = fb.car_textures_frame && fb.car_built_vblank != car_uploaded_vblank;
    if (std::getenv("GT4_COREGS3_ATLAS_DUMP") != nullptr)
      std::fprintf(stderr,
                   "[coregs3] draw build %llu: world valid %d built %llu uploaded %llu | car frame %d built %llu uploaded "
                   "%llu | upload world %d car %d | atlas %ux%u\n",
                   static_cast<unsigned long long>(fb.frame.vblank), fb.world_valid ? 1 : 0,
                   static_cast<unsigned long long>(fb.world_built_vblank),
                   static_cast<unsigned long long>(world_uploaded_vblank), fb.car_textures_frame ? 1 : 0,
                   static_cast<unsigned long long>(fb.car_built_vblank),
                   static_cast<unsigned long long>(car_uploaded_vblank), upload_world ? 1 : 0, upload_car_atlas ? 1 : 0,
                   fb.world_atlas_used_w, fb.world_atlas_used_h);
    if (upload_world) {
      const VkDeviceSize world_bytes = static_cast<VkDeviceSize>(fb.world_vertices.size()) * sizeof(WorldVertex);
      if (!ensure_world_vertex_buffer(world_bytes, error)) return false;
      if (world_bytes != 0)
        std::memcpy(world_vertex_mapped, fb.world_vertices.data(), static_cast<std::size_t>(world_bytes));
    }
    // The persistent atlas: the regions of the build's entries the GPU image does not hold, packed into the staging.
    std::vector<VkBufferImageCopy> atlas_regions;
    if ((upload_world || upload_car_atlas) && atlas_persistent) {
      std::uint8_t *mapped = static_cast<std::uint8_t *>(atlas_staging_mapped);
      VkDeviceSize offset = 0;
      for (const FrameBuild::AtlasUse &use : fb.atlas_uses) {
        const std::uint32_t origin = use.rect.x | (use.rect.y << 16);
        auto resident = atlas_resident.find(origin);
        if (resident != atlas_resident.end() && resident->second == use.serial) continue;
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(use.rect.width) * use.rect.height * 4u;
        if (offset + bytes > static_cast<VkDeviceSize>(kAtlasWidth) * kAtlasHeight * 4u) {
          // Never measured: the build's distinct entries cover at most the atlas. Left unrefreshed, and counted.
          ++atlas_staging_overflows;
          continue;
        }
        for (std::uint32_t row = 0; row < use.rect.height; ++row)
          std::memcpy(mapped + offset + static_cast<std::size_t>(row) * use.rect.width * 4u,
                      atlas_mirror.data() +
                          (static_cast<std::size_t>(use.rect.y + row) * kAtlasWidth + use.rect.x) * 4u,
                      static_cast<std::size_t>(use.rect.width) * 4u);
        VkBufferImageCopy region{};
        region.bufferOffset = offset;
        region.bufferRowLength = use.rect.width;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {static_cast<std::int32_t>(use.rect.x), static_cast<std::int32_t>(use.rect.y), 0};
        region.imageExtent = {use.rect.width, use.rect.height, 1};
        atlas_regions.push_back(region);
        atlas_resident[origin] = use.serial;
        // Regions start on 16 bytes (a texel is 4; the copy's offset must be a multiple of 4, 16 keeps rows aligned).
        offset += (bytes + 15u) & ~VkDeviceSize{15};
      }
      atlas_uploads += atlas_regions.size();
      atlas_upload_bytes += offset;
      world_uploaded_vblank = fb.world_built_vblank;
      car_uploaded_vblank = fb.car_built_vblank;
    } else if (upload_world || upload_car_atlas) {
      // The atlas staging holds only the used top-left rectangle, row by row, which is the region copied to the image.
      if (fb.world_atlas_used_w != 0 && fb.world_atlas_used_h != 0) {
        std::uint8_t *mapped = static_cast<std::uint8_t *>(atlas_staging_mapped);
        for (std::uint32_t row = 0; row < fb.world_atlas_used_h; ++row)
          std::memcpy(mapped + static_cast<std::size_t>(row) * fb.world_atlas_used_w * 4u,
                      fb.world_atlas_pixels.data() + static_cast<std::size_t>(row) * kAtlasWidth * 4u,
                      static_cast<std::size_t>(fb.world_atlas_used_w) * 4u);
      }
      world_uploaded_vblank = fb.world_built_vblank;
      car_uploaded_vblank = fb.car_built_vblank;
    }
    tick_timing.lap(PhaseTimes::tick_upload);

    VkImageView target_view = VK_NULL_HANDLE;
    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = reinterpret_cast<VkImage>(target);
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = kTargetFormat;
    view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (gt4_hwd_vkCreateImageView(device, &view_info, nullptr, &target_view) != VK_SUCCESS) {
      error = "vkCreateImageView failed for the composed display image";
      return false;
    }
    // TASK-090 C2: the target's RGBA8 view and the colour + depth framebuffer of the attachment pass.
    VkImageView attach_view = VK_NULL_HANDLE;
    VkFramebuffer attach_framebuffer = VK_NULL_HANDLE;
    const auto destroy_target_view = [&] {
      if (target_view != VK_NULL_HANDLE) gt4_hwd_vkDestroyImageView(device, target_view, nullptr);
      target_view = VK_NULL_HANDLE;
      if (attach_framebuffer != VK_NULL_HANDLE) gt4_hwd_vkDestroyFramebuffer(device, attach_framebuffer, nullptr);
      attach_framebuffer = VK_NULL_HANDLE;
      if (attach_view != VK_NULL_HANDLE) gt4_hwd_vkDestroyImageView(device, attach_view, nullptr);
      attach_view = VK_NULL_HANDLE;
    };
    if (attach_enabled) {
      VkImageViewCreateInfo rgba = view_info;
      rgba.format = VK_FORMAT_R8G8B8A8_UNORM;
      bool made = gt4_hwd_vkCreateImageView(device, &rgba, nullptr, &attach_view) == VK_SUCCESS;
      if (made) {
        const VkImageView views[2] = {attach_view, depth_view};
        VkFramebufferCreateInfo framebuffer_info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        framebuffer_info.renderPass = attach_pass;
        framebuffer_info.attachmentCount = 2;
        framebuffer_info.pAttachments = views;
        framebuffer_info.width = width;
        framebuffer_info.height = height;
        framebuffer_info.layers = 1;
        made = gt4_hwd_vkCreateFramebuffer(device, &framebuffer_info, nullptr, &attach_framebuffer) == VK_SUCCESS;
      }
      if (!made) {
        destroy_target_view();
        error = "the colour attachment view or framebuffer of the composed display image failed (C2)";
        return false;
      }
    }
    VkDescriptorImageInfo image_descriptor{VK_NULL_HANDLE, target_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = descriptor_set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &image_descriptor;
    gt4_hwd_vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

    if (gt4_hw_vkResetCommandBuffer(command, 0) != VK_SUCCESS) {
      destroy_target_view();
      error = "vkResetCommandBuffer failed for the CoreGS 3.0 present pass";
      return false;
    }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (gt4_hw_vkBeginCommandBuffer(command, &begin) != VK_SUCCESS) {
      destroy_target_view();
      error = "vkBeginCommandBuffer failed for the CoreGS 3.0 present pass";
      return false;
    }
    record_base_copy(reinterpret_cast<VkImage>(target), width, height, first_tick);
    // The atlas copy goes before the render pass: its last use in the previous tick was the fragment stage, and the
    // barrier below hands it to the transfer stage and back to the fragment stage as a readable storage image. Both the
    // world and the car-only build pack into the same atlas, so either upload must reach the image: gating this on the
    // world alone left the car-only A/B (GT4_COREGS3_LIVE_WORLD=0) sampling an image that was never copied.
    const bool atlas_copy = atlas_persistent ? !atlas_regions.empty()
                                             : (upload_world || upload_car_atlas) && fb.world_atlas_used_w != 0 &&
                                                   fb.world_atlas_used_h != 0;
    if (atlas_copy) {
      VkImageMemoryBarrier to_transfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      to_transfer.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
      to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      to_transfer.oldLayout = atlas_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
      to_transfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_transfer.image = atlas_image;
      to_transfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                  nullptr, 0, nullptr, 1, &to_transfer);
      if (atlas_persistent) {
        gt4_hwd_vkCmdCopyBufferToImage(command, atlas_staging, atlas_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       static_cast<std::uint32_t>(atlas_regions.size()), atlas_regions.data());
      } else {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {fb.world_atlas_used_w, fb.world_atlas_used_h, 1};
        region.bufferRowLength = fb.world_atlas_used_w;
        gt4_hwd_vkCmdCopyBufferToImage(command, atlas_staging, atlas_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                       &region);
      }
      VkImageMemoryBarrier to_shader = to_transfer;
      to_shader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      to_shader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      to_shader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      to_shader.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                  nullptr, 0, nullptr, 1, &to_shader);
      atlas_general = true;
    }
    record_target_copies(fb);
    prepare_wet(fb, width, height);
    VkClearValue clear{};
    clear.depthStencil = {0.0f, 0};
    VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    pass.renderPass = render_pass;
    pass.framebuffer = framebuffer;
    pass.renderArea = {{0, 0}, {width, height}};
    pass.clearValueCount = 1;
    pass.pClearValues = &clear;
    gt4_hwd_vkCmdBeginRenderPass(command, &pass, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    gt4_hwd_vkCmdSetViewport(command, 0, 1, &viewport);
    VkRect2D scissor{{0, 0}, {width, height}};
    gt4_hwd_vkCmdSetScissor(command, 0, 1, &scissor);
    gt4_hwd_vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &descriptor_set, 0,
                                    nullptr);
    last_world_draw_calls = 0;
    std::uint64_t prepass_draws = 0;  // TASK-090 C0: ranges drawn with a depth pre-pass this tick
    // TASK-090 C2: which pass is open (the tick starts in render_pass), the pipeline bound in it, and the counts.
    bool in_attach = false;
    VkPipeline bound_pipeline = VK_NULL_HANDLE;
    std::uint64_t attach_draws = 0, attach_switches = 0;
    // TASK-090 C3: every range's route, counted whether the attachment path is on or not.
    using gt4::coregs3::present::AttachRoute;
    std::uint64_t routes[static_cast<std::size_t>(AttachRoute::count)] = {};
    const bool fragment_post = ((post_words[1] >> 22) & 3u) != 0u;
    const auto attachable = [](AttachRoute route) { return route <= AttachRoute::rgb_only; };
    const auto use_attach = [&](bool want) {
      if (want == in_attach) return;
      gt4_hwd_vkCmdEndRenderPass(command);
      VkMemoryBarrier between{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      between.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      between.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      const VkPipelineStageFlags stages =
          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
          VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      gt4_hw_vkCmdPipelineBarrier(command, stages, stages, 0, 1, &between, 0, nullptr, 0, nullptr);
      VkRenderPassBeginInfo next{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
      next.renderPass = want ? attach_pass : load_pass;
      next.framebuffer = want ? attach_framebuffer : framebuffer;
      next.renderArea = {{0, 0}, {width, height}};
      gt4_hwd_vkCmdBeginRenderPass(command, &next, VK_SUBPASS_CONTENTS_INLINE);
      in_attach = want;
      bound_pipeline = VK_NULL_HANDLE;
      ++attach_switches;
    };
    // TASK-090 live world: the sky first (background: no depth test or write), then the far underlay and the course
    // (depth = 1/cw, GEQUAL like the car pass, so the world and the cars occlude each other correctly), then the cars.
    if (live_world_enabled && fb.world_valid && !fb.world_ranges.empty()) {
      const VkDeviceSize world_offset = 0;
      gt4_hwd_vkCmdBindVertexBuffers(command, 0, 1, &world_vertex_buffer, &world_offset);
      gt4_hwd_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, world_sky_pipeline);
      bound_pipeline = world_sky_pipeline;
      const auto draw_world_range = [&](const WorldRange &range, std::uint32_t extra_flags = 0) {
        WorldPush push = range.push;
        push.flags |= extra_flags;  // TASK-090 C5: the alpha half of an rgb_only split discards every failure
        // The presentation timeline's matrix for this object: at 60 Hz it is the captured one (byte-identical), between
        // ticks it is the interpolated one, in the same row-major upload space draw_matrix.row produces.
        for (const gt4::coregs3::DrawTransform &candidate : transforms) {
          if (candidate.key.id != range.object_id || candidate.key.instance != range.object_instance) continue;
          for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
              push.columns[column * 4 + row] = candidate.matrix[row * 4 + column];
          break;
        }
        for (int word = 0; word < 4; ++word) push.post[word] = post_words[word];
        gt4_hwd_vkCmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0, sizeof push, &push);
        gt4_hwd_vkCmdDraw(command, range.count, 1, range.first, 0);
        ++last_world_draw_calls;
      };
      for (const WorldRange &range : fb.world_ranges)
        if (range.sky) {
          draw_world_range(range);
          ++routes[static_cast<std::size_t>(AttachRoute::sky)];
        }
      // TASK-090 C0: a range that can discard draws its depth pre-pass first, then its colour with depth write off.
      const auto bind_world = [&](VkPipeline selected) {
        if (selected == bound_pipeline) return;
        gt4_hwd_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, selected);
        bound_pipeline = selected;
      };
      // A run of consecutive opaque cutouts (no blend, no FBMSK) shares one pre-pass: all their depth draws, then all
      // their colours. That is exact for opaque writes under GEQUAL: each pixel keeps the nearest passing fragment of
      // the run (the later one at a tie), as the draws one by one would. Blended or masked ranges get their own pair.
      const auto opaque_cutout = [](const WorldRange &range) {
        // AFAIL KEEP too (or forced): a failing fragment that still writes colour is not an opaque cutout.
        const bool keep = ((range.push.test >> 12) & 3u) == 0 || (range.push.flags & kWorldFlagAlphaFailKeep) != 0;
        return range.may_discard && keep && (range.push.flags & kWorldFlagBlend) == 0 && range.push.fbmsk == 0;
      };
      const std::vector<WorldRange> &ranges_in = fb.world_ranges;
      for (std::size_t index = 0; index < ranges_in.size();) {
        const WorldRange &range = ranges_in[index];
        if (range.sky || range.wet) {  // the wet ranges are drawn after the course (below)
          ++index;
          continue;
        }
        // A ZMSK range writes no depth: no pre-pass, its colour drawn with depth write off.
        if (!depth_prepass || !range.may_discard || !range.depth_write) {
          const AttachRoute route = attach_route(range.push, false, true, range.may_discard, range.depth_write,
                                                 depth_prepass, fragment_post);
          ++routes[static_cast<std::size_t>(route)];
          const bool attach = attach_enabled && attachable(route) && route != AttachRoute::rgb_only;
          use_attach(attach);
          // (rgb_only needs the two-draw split: such a ZMSK range takes the plain no-write pipeline.)
          bind_world(attach ? world_attach[range.depth_write ? 0 : 1][static_cast<int>(route)]
                            : range.depth_write ? world_pipeline : world_nodepth_pipeline);
          draw_world_range(range);
          attach_draws += attach ? 1u : 0u;
          ++index;
          continue;
        }
        std::size_t end = index + 1;
        if (opaque_cutout(range))
          while (end < ranges_in.size() && !ranges_in[end].sky && !ranges_in[end].wet && opaque_cutout(ranges_in[end]))
            ++end;
        // TASK-090 C4: the run goes through the attachment pass when every range in it can.
        bool attach = attach_enabled;
        for (std::size_t run = index; run < end; ++run) {
          const AttachRoute route =
              attach_route(ranges_in[run].push, false, true, true, true, depth_prepass, fragment_post);
          ++routes[static_cast<std::size_t>(route)];
          attach = attach && attachable(route);
        }
        use_attach(attach);
        bind_world(attach ? world_attach_depth : world_depth_pipeline);
        for (std::size_t run = index; run < end; ++run) draw_world_range(ranges_in[run]);
        for (std::size_t run = index; run < end; ++run) {
          const WorldRange &item = ranges_in[run];
          if (!attach) {
            bind_world(world_nodepth_pipeline);
            draw_world_range(item);
            continue;
          }
          const AttachRoute route = attach_route(item.push, false, true, true, true, depth_prepass, fragment_post);
          if (route == AttachRoute::rgb_only) {
            // RGB from every fragment that is not discarded, then the alpha byte from the passing ones.
            bind_world(world_attach[1][static_cast<int>(AttachRoute::mask_rgb)]);
            draw_world_range(item);
            bind_world(world_attach[1][static_cast<int>(AttachRoute::mask_alpha)]);
            draw_world_range(item, kWorldFlagAlphaFailKeep);
            continue;
          }
          bind_world(world_attach[1][static_cast<int>(route)]);
          draw_world_range(item);
        }
        attach_draws += attach ? 2u * (end - index) : 0u;
        prepass_draws += end - index;
        index = end;
      }
      record_wet(fb, width, height, use_attach, draw_world_range, bind_world, in_attach, bound_pipeline,
                 target_view);
    }
    const VkDeviceSize offset = 0;
    gt4_hwd_vkCmdBindVertexBuffers(command, 0, 1, &vertex_buffer, &offset);
    if (fb.car_textures_frame) {
      // TASK-090 car pass round: the textured path, one draw per per-item range; the depth-write selection is the
      // ZBUF.ZMSK rule (the reflection and the alpha-only glass/shadow items use the no-write pipeline). The reflection
      // ranges' written fragments are counted by the fragment stage itself (kCarFlagCountReflection), which is the
      // offline control's own definition.
      // TASK-090 diagnostic (measurement only, off by default): GT4_COREGS3_CAR_SKIP=<seq>[:<item>],... leaves those car
      // ranges undrawn, to see which layer makes a pixel.
      static const std::vector<std::pair<std::uint64_t, std::int64_t>> car_skip = [] {
        std::vector<std::pair<std::uint64_t, std::int64_t>> list;
        if (const char *text = std::getenv("GT4_COREGS3_CAR_SKIP")) {
          std::string spec(text);
          std::size_t start = 0;
          while (start < spec.size()) {
            const std::size_t end = std::min(spec.find(',', start), spec.size());
            const std::string entry = spec.substr(start, end - start);
            const std::size_t colon = entry.find(':');
            list.emplace_back(std::strtoull(entry.c_str(), nullptr, 10),
                              colon == std::string::npos ? -1 : std::strtoll(entry.c_str() + colon + 1, nullptr, 10));
            start = end + 1;
          }
        }
        return list;
      }();
      for (std::size_t range_index = 0; range_index < car_ranges.size(); ++range_index) {
        const CarRange &range = car_ranges[range_index];
        bool skipped = false;
        for (const auto &[sequence, item] : car_skip)
          skipped = skipped || (range.sequence == sequence && (item < 0 || range.item == static_cast<std::uint32_t>(item)));
        if (skipped) continue;
        // TASK-090 C0: a depth-writing range that can discard draws its depth pre-pass first, then its colour on the
        // no-write pipeline.
        const bool prepass = depth_prepass && range.depth_write && range.may_discard;
        const auto bind_car = [&](VkPipeline selected) {
          if (selected == bound_pipeline) return;
          gt4_hwd_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, selected);
          bound_pipeline = selected;
        };
        const bool state = (range.push.flags & (kWorldFlagTextured | kCarFlagUntexturedState)) != 0;
        const AttachRoute route = attach_route(range.push, true, state, range.may_discard, range.depth_write,
                                               depth_prepass, fragment_post);
        ++routes[static_cast<std::size_t>(route)];
        const bool attach = attach_enabled && attachable(route);
        use_attach(attach);
        WorldPush push = range.push;
        for (int word = 0; word < 4; ++word) push.post[word] = post_words[word];
        gt4_hwd_vkCmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0, sizeof push, &push);
        if (prepass) {
          bind_car(attach ? car_attach_depth : car_depth_pipeline);
          gt4_hwd_vkCmdDraw(command, range.count, 1, range.first, 0);
          ++prepass_draws;
        }
        if (attach && route == AttachRoute::rgb_only) {
          // TASK-090 C5: RGB from every fragment that is not discarded, then the alpha byte from the passing ones (a
          // discarding item never writes depth in its colour draw).
          bind_car(car_attach[1][static_cast<int>(AttachRoute::mask_rgb)]);
          gt4_hwd_vkCmdDraw(command, range.count, 1, range.first, 0);
          push.flags |= kWorldFlagAlphaFailKeep;
          gt4_hwd_vkCmdPushConstants(command, pipeline_layout,
                                     VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
          bind_car(car_attach[1][static_cast<int>(AttachRoute::mask_alpha)]);
        } else if (attach)
          bind_car(car_attach[range.depth_write && !prepass ? 0 : 1][static_cast<int>(route)]);
        else
          bind_car(range.depth_write && !prepass ? car_pipeline : car_nodepth_pipeline);
        gt4_hwd_vkCmdDraw(command, range.count, 1, range.first, 0);
        attach_draws += attach ? 1u : 0u;
      }
    } else {
      use_attach(false);
      gt4_hwd_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      routes[static_cast<std::size_t>(AttachRoute::legacy)] += ranges.size();
      for (const DrawRange &range : ranges) {
        // The car fragment stage reads the post word too, so the push covers the whole struct for both stages.
        WorldPush push{};
        for (int column = 0; column < 16; ++column) push.columns[column] = range.columns[column];
        for (int word = 0; word < 4; ++word) push.post[word] = post_words[word];
        gt4_hwd_vkCmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0, sizeof push, &push);
        gt4_hwd_vkCmdDraw(command, range.count, 1, range.first, 0);
      }
    }
    gt4_hwd_vkCmdEndRenderPass(command);
    gt4::coregs3::present::mutable_counters().depth_prepass_draws += prepass_draws;
    gt4::coregs3::present::mutable_counters().attach_draws += attach_draws;
    gt4::coregs3::present::mutable_counters().attach_switches += attach_switches;
    for (std::size_t route = 0; route < static_cast<std::size_t>(AttachRoute::count); ++route)
      if (routes[route] != 0) gt4::coregs3::present::mutable_counters().attach_routes[route] += routes[route];
    if (attach_switches != 0) {
      // TASK-090 C2: the colour attachment writes reach whatever reads the image next (the post pass, the composite).
      VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      written.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      written.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &written, 0, nullptr, 0, nullptr);
    }
    if (post_pass_now) {
      // TASK-090 C0: the post chain once over the whole 3D image, after every world and car fragment (their GS blends
      // read the game's own colour range), before the 2D layer is composited over it.
      VkImageMemoryBarrier drawn{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      drawn.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      drawn.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      drawn.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      drawn.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      drawn.image = reinterpret_cast<VkImage>(target);
      drawn.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      drawn.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      drawn.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &drawn);
      gt4_hwd_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, post_pipeline);
      gt4_hwd_vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, post_pipeline_layout, 0, 1,
                                      &descriptor_set, 0, nullptr);
      gt4_hwd_vkCmdPushConstants(command, post_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof post_pass_words,
                                 post_pass_words);
      gt4_hwd_vkCmdDispatch(command, (width + 7u) / 8u, (height + 7u) / 8u, 1u);
    }
    {
      // The next reader is the present copy, the dump readback (a transfer) or the next tick's restore copy.
      VkImageMemoryBarrier after{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      after.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      after.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      after.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      after.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      after.image = reinterpret_cast<VkImage>(target);
      after.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      after.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                            VK_ACCESS_SHADER_WRITE_BIT;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                                  nullptr, 1, &after);
    }
    {
      // Every write of this pass (fragment storage-image stores, compute, transfers) before any later command on the
      // queue: the first scope of a barrier covers everything earlier in submission order, the second everything later.
      VkMemoryBarrier all{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      all.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
      all.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      gt4_hw_vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                                  &all, 0, nullptr, 0, nullptr);
    }
    if (gt4_hw_vkEndCommandBuffer(command) != VK_SUCCESS) {
      destroy_target_view();
      error = "vkEndCommandBuffer failed for the CoreGS 3.0 present pass";
      return false;
    }
    if (!submit(command, fence, error)) {
      destroy_target_view();
      return false;
    }
    submission_pending = true;
    pending_target_view = target_view;  // destroyed after this submission's fence wait
    target_view = VK_NULL_HANDLE;
    pending_attach_view = attach_view;
    pending_attach_framebuffer = attach_framebuffer;
    attach_view = VK_NULL_HANDLE;
    attach_framebuffer = VK_NULL_HANDLE;
    tick_timing.lap(PhaseTimes::tick_record);
    if (tick_wait && !finish_pending_submission()) {
      error = "vkWaitForFences failed after the CoreGS 3.0 present pass";
      return false;
    }
    tick_timing.lap(PhaseTimes::tick_gpu_wait);
    if (present_debug && fb.car_textures_frame) {
      std::size_t reflection_ranges = 0;
      std::uint64_t reflection_vertices = 0;
      for (const CarRange &range : car_ranges)
        if (range.reflection) {
          ++reflection_ranges;
          reflection_vertices += range.count;
        }
      std::fprintf(stderr,
                   "[coregs3] car draw vblank %llu: ranges %zu reflection ranges %zu reflection vertices %llu reflection "
                   "samples %llu (entered %llu date failed %llu) world samples %llu atlas refused %u binding refused %u emitted "
                   "missing %llu adc culled %llu\n",
                   static_cast<unsigned long long>(frame.vblank), car_ranges.size(), reflection_ranges,
                   static_cast<unsigned long long>(reflection_vertices),
                   static_cast<unsigned long long>(last_reflection_samples),
                   static_cast<unsigned long long>(last_reflection_entered),
                   static_cast<unsigned long long>(last_reflection_date_failed),
                   static_cast<unsigned long long>(last_world_samples), fb.car_atlas_refused, fb.car_binding_refused,
                   static_cast<unsigned long long>(car_emitted_missing),
                   static_cast<unsigned long long>(car_adc_culled));
    }
    destroy_target_view();
    return true;
  }

  // One presentation tick of `batch`: interpolates the instant, builds its mesh and draws it over `target`. A tick with
  // nothing drawable is counted and leaves `target` as it was; the caller then decides whether to present it. The first
  // drawn tick of a guest frame saves the composed image as the base (draw_tick's `first_tick`), so drawing tick k,
  // handing its image to the presenter and then drawing tick k+1 does not leave ghosts.
  // TASK-090 live post chain: packs the frame's push word. The faithful CT16 model needs the noted dither registers and
  // the native display size; without them the mode falls back to the modern 8-bit output and the frame is counted.
  void update_post_words(std::uint32_t width, std::uint32_t height) {
    const gt4::coregs3::live_world::FrameEnv env = gt4::coregs3::live_world::frame_env();
    const bool faithful_requested = dither == gt4::coregs3::DitherMode::faithful;
    post_faithful = faithful_requested && env.valid;
    post_env_missing_frame = faithful_requested && !env.valid;
    gt4::hw::coregs3::PostParameters parameters;
    parameters.enabled = post_enabled;
    parameters.fix127 = post_fix127;
    parameters.fix255 = post_fix255;
    parameters.faithful = post_faithful;
    parameters.dthe = env.dthe != 0;
    parameters.colclamp = env.colclamp != 0;
    parameters.dimx = env.dimx;
    parameters.native_width = env.native_width;
    parameters.native_height = env.native_height;
    parameters.output_width = width;
    parameters.output_height = height;
    // With the base's 3D replaced the chain runs once over the whole 3D image and the fragment stages get it off;
    // otherwise they write over a base that is already post-processed and apply it to their own pixels.
    const bool chain_wanted = parameters.enabled || parameters.faithful;
    post_pass_now = chain_wanted && base_replaced3d.load(std::memory_order_relaxed);
    gt4::hw::coregs3::build_post_words(parameters, post_pass_words);
    if (post_pass_now) {
      parameters.enabled = false;
      parameters.faithful = false;
    }
    gt4::hw::coregs3::build_post_words(parameters, post_words);
  }

  bool draw_presentation_tick(std::uint32_t tick, const gt4::coregs3::PresentationClock::Due &batch, std::uint64_t target,
                              std::uint32_t width, std::uint32_t height, const SubmitOverlay &submit, bool &drew,
                              std::string &error) {
    drew = false;
    update_post_words(width, height);
    // TASK-090 live world: the ticks draw the newest finished build (`front`); every tick of a guest frame sees the same
    // build, because a finished build is swapped in only under world_mutex, which a tick holds for its whole draw. The
    // builder thread builds outside this lock; with GT4_COREGS3_ASYNC_BUILD=0 the build of a newly claimed frame runs
    // here, on its first presentation tick, as before.
    const std::lock_guard<std::mutex> world_lock(world_mutex);
    if (!async_build && ((car_textures && car_pending) || (live_world_enabled && world_pending))) {
      run_build(*back, frame);
      std::swap(front, back);
      front_atlas_build.store(front->atlas_build, std::memory_order_release);
      car_pending = false;
      world_pending = false;
    }
    // TASK-090 camera cuts: the only build at hand is of another shot than the base shows; nothing is drawn.
    if (shot_mismatch) return true;
    // TASK-090 El Capitan freeze: no recent build; CoreGS 2.0's 3D shows (replace_3d_now said so this frame).
    if (layer_stale.load(std::memory_order_relaxed)) return true;
    const FrameBuild &fb = *front;
    if (std::getenv("GT4_COREGS3_ATLAS_DUMP") != nullptr)
      std::fprintf(stderr, "[coregs3] tick claimed %llu draws build %llu\n", static_cast<unsigned long long>(frame.vblank),
                   static_cast<unsigned long long>(fb.frame.vblank));
    tick_timing.start();
    const std::uint64_t instant = batch.first + static_cast<std::uint64_t>(tick) * batch.step;
    gt4::coregs3::present::interpolated_transforms(instant, transforms, /*count=*/true);
    std::uint32_t refused = 0;
    std::uint32_t unlit_draws = 0;
    std::uint64_t unlit_vertices = 0;
    gt4::coregs3::LightCounters lighting;
    const bool car_drawn =
        (fb.car_textures_frame ? fb.frame.draw_count : frame.draw_count) != 0 &&
        (fb.car_textures_frame
             ? build_frame_textured(transforms.empty() ? nullptr : &transforms, refused, unlit_draws, unlit_vertices,
                                    lighting)
             : build_frame(transforms.empty() ? nullptr : &transforms, refused, unlit_draws, unlit_vertices,
                           lighting));
    if (fb.car_textures_frame && car_debug_sequence >= 0 && !car_debug_reported) {
      // One debug dump per claimed frame's first tick: the same geometry the GPU receives, projected on the CPU.
      car_debug_reported = true;
      const std::string dump =
          car_debug_dump.empty() ? std::string() : car_debug_dump + "." + std::to_string(frame.vblank);
      dump_car_debug_mask(width, height, dump);
      dump_car_debug_depth(width, height);
    }
    tick_timing.lap(PhaseTimes::tick_geometry);
    if (!car_drawn) gt4::coregs3::present::note_pass_refused(refused);
    const bool world_drawn = live_world_enabled && fb.world_valid && !fb.world_ranges.empty();
    if (!car_drawn && !world_drawn) return true;
    if (!draw_tick(target, width, height, submit, !frame_drew_any, error)) return false;
    tick_timing.lap(PhaseTimes::tick_draw);
    ++tick_timing.ticks;
    ++tick_timing.frames;
    tick_timing.report_if_due();
    frame_drew_any = true;
    drew = true;
    gt4::coregs3::present::note_draw_tick();
    if (post_enabled || post_faithful) gt4::coregs3::present::note_post_tick(post_pass_now);
    if (world_drawn) gt4::coregs3::present::note_world_tick(last_world_draw_calls, last_world_samples);
    const std::uint64_t vertex_count = static_cast<std::uint64_t>(vertices.size());
    gt4::coregs3::present::note_render(frame.vblank, static_cast<std::uint32_t>(ranges.size()), refused, unlit_draws,
                                      vertex_count, unlit_vertices, vertex_count / 3u, lighting);
    return true;
  }

  bool render(std::uint64_t target, std::uint32_t width, std::uint32_t height, const SubmitOverlay &submit,
              std::string &error) {
    if (!initialised) {
      error = "the CoreGS 3.0 present layer is not initialised";
      return false;
    }
    if (width == 0 || height == 0) return true;  // nothing to draw into
    if (!has_frame) return true;                 // no captured frame yet
    const gt4::coregs3::PresentationClock::Due batch = gt4::coregs3::present::due_ticks();
    if (batch.count == 0) return true;  // no presentation instant due with the frame last noted
    const gt4::coregs3::present::TimelineConfig &timeline = gt4::coregs3::present::timeline_config();
    std::uint32_t first_tick = 0;
    std::uint32_t tick_count = batch.count;
    if (timeline.selected_tick != UINT32_MAX) {
      // Diagnostic for image evidence: draw only the selected tick of this guest frame, over the saved base.
      first_tick = std::min(timeline.selected_tick, batch.count - 1u);
      tick_count = 1;
    }
    if (present_debug)
      std::fprintf(stderr, "[coregs3] present render frame %llu ticks %u first %llu\n",
                   static_cast<unsigned long long>(frame.vblank), tick_count,
                   static_cast<unsigned long long>(batch.first));
    if (!ensure_depth(width, height, error)) return false;
    if (!ensure_base_image(width, height, error)) return false;
    frame_drew_any = false;  // a whole-batch render draws one guest frame
    for (std::uint32_t tick = first_tick; tick < first_tick + tick_count; ++tick) {
      bool drew = false;
      if (!draw_presentation_tick(tick, batch, target, width, height, submit, drew, error)) return false;
    }
    return true;
  }

  bool render_tick(std::uint64_t target, std::uint32_t width, std::uint32_t height, std::uint32_t tick,
                   const SubmitOverlay &submit, bool &drew, std::string &error) {
    drew = false;
    if (!initialised) {
      error = "the CoreGS 3.0 present layer is not initialised";
      return false;
    }
    if (width == 0 || height == 0) return true;  // nothing to draw into
    if (!has_frame) return true;                 // no captured frame yet
    const gt4::coregs3::PresentationClock::Due batch = gt4::coregs3::present::due_ticks();
    if (tick >= batch.count) return true;  // not a tick of the batch last noted
    if (!ensure_depth(width, height, error)) return false;
    if (!ensure_base_image(width, height, error)) return false;
    return draw_presentation_tick(tick, batch, target, width, height, submit, drew, error);
  }
};

PresentLayer::PresentLayer() : impl_(std::make_unique<Impl>()) {}
PresentLayer::~PresentLayer() { shutdown(); }

bool PresentLayer::init(const PresentConfig &config, std::string &error) {
  Impl &s = *impl_;
  if (s.initialised) {
    error = "the CoreGS 3.0 present layer is already initialised";
    return false;
  }
  s.config = config;
  {
    const char *interlock = std::getenv("GT4_COREGS3_INTERLOCK");
    s.use_interlock = config.pixel_interlock && !(interlock != nullptr && std::strcmp(interlock, "0") == 0);
    const char *attach = std::getenv("GT4_COREGS3_ATTACH");
    s.attach_enabled = config.colour_attachment || (attach != nullptr && std::strcmp(attach, "0") != 0);
    if (s.attach_enabled) std::fprintf(stderr, "[coregs3] present: opaque items through the colour attachment (C2)\n");
    std::fprintf(stderr, "[coregs3] present display-word ordering: %s\n",
                 s.use_interlock ? "pixel interlock" : config.pixel_interlock ? "unordered (GT4_COREGS3_INTERLOCK=0)"
                                                                             : "unordered (no pixel interlock)");
  }
  if (config.instance == VK_NULL_HANDLE || config.physical == VK_NULL_HANDLE || config.device == VK_NULL_HANDLE ||
      config.queue == VK_NULL_HANDLE) {
    error = "the CoreGS 3.0 present layer needs the backend's instance, physical device, device and queue";
    return false;
  }
  // The pass needs the clamp: the clip z is 1 with w = cw, so without it every vertex with 0 < cw < 1 is clipped away.
  if (!config.depth_clamp_enabled) {
    error = "the device has no depthClamp feature enabled; the live present pass needs it";
    return false;
  }
  if (!format_has(config.physical, kDepthFormat, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
    error = "the device cannot use D32_SFLOAT as a depth attachment";
    return false;
  }
  if (!format_has(config.physical, kTargetFormat, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
    error = "the device cannot use R32_UINT as a storage image";
    return false;
  }
  // The live world's resources are created inside create_objects, so its switch must be known before that call: the
  // store is configured by the hooks in `present`, and only an unusual build order needs the fallback parse here.
  if (!gt4::coregs3::live_world::configured()) gt4::coregs3::live_world::configure_from_environment();
  s.live_world_enabled = gt4::coregs3::live_world::active();
  const char *background = std::getenv("GT4_COREGS3_WORLD_BACKGROUND");
  if (background != nullptr && std::strcmp(background, "1") == 0) s.live_world_background = true;
  if (const char *single = std::getenv("GT4_COREGS3_A0_SINGLE_KEY"); single != nullptr && std::strcmp(single, "0") == 0)
    s.a0_single_key = false;
  // TASK-090 3D replace (docs/coregs3/COREGS3-2D-SPLIT.md §8.6): with the 2D split on and the live world drawing the course,
  // the checkpoint behind the present is composed without CoreGS 2.0's own 3D (the game's 3D still runs and is the
  // present target's content, but the split does not show it), so the native sky and far underlay become the
  // background and the picture has no duplicated 3D. GT4_COREGS3_REPLACE_3D=0 keeps the base's 3D for the A/B; an
  // explicit GT4_COREGS3_WORLD_BACKGROUND=0 keeps the sky/far off (the base's clear colour then shows).
  {
    const char *replace = std::getenv("GT4_COREGS3_REPLACE_3D");
    bool replace_wanted = true;
    if (replace != nullptr) {
      if (std::strcmp(replace, "0") == 0) {
        replace_wanted = false;
      } else if (std::strcmp(replace, "1") != 0) {
        error = std::string("GT4_COREGS3_REPLACE_3D=") + replace + " is not 0 or 1";
        return false;
      }
    }
    const char *overlay = std::getenv("GT4_COREGS3_2D_OVERLAY");
    const bool split = overlay == nullptr || std::strcmp(overlay, "0") != 0;
    s.replace3d = replace_wanted && split && s.live_world_enabled;
    if (s.replace3d && background == nullptr) s.live_world_background = true;
  }
  if (const char *filter = std::getenv("GT4_COREGS3_WORLD_FILTER"); filter != nullptr && std::strcmp(filter, "nearest") == 0)
    s.live_world_bilinear = false;
  if (const char *fog = std::getenv("GT4_COREGS3_WORLD_FOG"); fog != nullptr && std::strcmp(fog, "0") == 0)
    s.live_world_fog = false;
  if (const char *wet = std::getenv("GT4_COREGS3_WET"); wet != nullptr && std::strcmp(wet, "0") == 0)
    s.live_wet = false;
  if (const char *light = std::getenv("GT4_COREGS3_WORLD_LIGHT"); light != nullptr && std::strcmp(light, "0") == 0)
    s.live_world_light = false;
  if (const char *textures = std::getenv("GT4_COREGS3_CAR_TEXTURES");
      textures != nullptr && std::strcmp(textures, "0") == 0)
    s.car_textures = false;
  if (const char *debug = std::getenv("GT4_COREGS3_CAR_DEBUG"); debug != nullptr && *debug != '\0') {
    char *end = nullptr;
    const long long sequence = std::strtoll(debug, &end, 0);
    if (end == debug || *end != '\0' || sequence < 0) {
      error = std::string("GT4_COREGS3_CAR_DEBUG=") + debug +
              " is not a captured draw sequence (0 = every range)";
      return false;
    }
    s.car_debug_sequence = sequence;
  }
  if (const char *dump = std::getenv("GT4_COREGS3_CAR_DEBUG_DUMP"); dump != nullptr) s.car_debug_dump = dump;
  s.present_debug = std::getenv("GT4_COREGS3_PRESENT_DEBUG") != nullptr;
  if (const char *afail = std::getenv("GT4_COREGS3_AFAIL"); afail != nullptr) {
    if (std::strcmp(afail, "keep") == 0) {
      s.alpha_fail_keep = true;
    } else if (std::strcmp(afail, "test") != 0) {
      error = std::string("GT4_COREGS3_AFAIL=") + afail + " is not test or keep";
      return false;
    }
  }
  if (const char *faces = std::getenv("GT4_COREGS3_BACK_FACES"); faces != nullptr) {
    if (std::strcmp(faces, "draw") == 0) {
      s.cull_back_faces = false;
    } else if (std::strcmp(faces, "cull") != 0) {
      error = std::string("GT4_COREGS3_BACK_FACES=") + faces + " is not cull or draw";
      return false;
    }
  }
  if (const char *text = std::getenv("GT4_COREGS3_NEAR_CULL"); text != nullptr && std::strcmp(text, "0") == 0)
    s.near_cull = false;
  if (const char *text = std::getenv("GT4_COREGS3_NEAR_UNKNOWN"); text != nullptr && std::strcmp(text, "0") == 0)
    s.near_unknown_cull = false;
  if (const char *text = std::getenv("GT4_COREGS3_NEAR_SPAN"); text != nullptr && std::strcmp(text, "0") == 0)
    s.near_span = false;
  if (const char *text = std::getenv("GT4_COREGS3_NEAR_CLIP"); text != nullptr && std::strcmp(text, "0") == 0)
    s.near_clip = false;
  if (const char *text = std::getenv("GT4_COREGS3_WORLD_ZMSK"); text != nullptr && std::strcmp(text, "0") == 0)
    s.world_zmsk = false;
  if (const char *text = std::getenv("GT4_COREGS3_SCANMSK"); text != nullptr && std::strcmp(text, "0") == 0)
    s.scanmsk = false;
  if (const char *prepass = std::getenv("GT4_COREGS3_DEPTH_PREPASS"); prepass != nullptr) {
    if (std::strcmp(prepass, "0") == 0) {
      s.depth_prepass = false;
    } else if (std::strcmp(prepass, "1") != 0) {
      error = std::string("GT4_COREGS3_DEPTH_PREPASS=") + prepass + " is not 0 or 1";
      return false;
    }
  }
  if (const char *claim = std::getenv("GT4_COREGS3_CLAIM"); claim != nullptr) {
    if (std::strcmp(claim, "newest") == 0) {
      s.claim_newest = true;
    } else if (std::strcmp(claim, "worker") != 0) {
      error = std::string("GT4_COREGS3_CLAIM=") + claim + " is not worker or newest";
      return false;
    }
  }
  s.timing.on = std::getenv("GT4_COREGS3_PRESENT_TIMING") != nullptr;
  s.tick_timing.on = s.timing.on;
  s.table_verify = std::getenv("GT4_COREGS3_TABLE_VERIFY") != nullptr;
  if (const char *coverage = std::getenv("GT4_COREGS3_REPLACE_3D_MIN_COVERAGE")) {
    char *end = nullptr;
    const double value = std::strtod(coverage, &end);
    if (end == coverage || *end != '\0' || !(value >= 0.0 && value <= 1.0)) {
      error = std::string("GT4_COREGS3_REPLACE_3D_MIN_COVERAGE=") + coverage + " is not a number from 0 to 1";
      return false;
    }
    s.replace_min_coverage = value;
  }
  if (const char *cache = std::getenv("GT4_COREGS3_DECODE_CACHE"); cache != nullptr && std::strcmp(cache, "0") == 0)
    s.decode_cache_enabled = false;
  if (const char *cache = std::getenv("GT4_COREGS3_PARSE_CACHE"); cache != nullptr && std::strcmp(cache, "0") == 0)
    s.parse_cache_enabled = false;
  // TASK-090 speed work: GT4_COREGS3_ATLAS_PERSIST=0 packs and uploads the whole atlas every build (the A/B).
  if (const char *persist = std::getenv("GT4_COREGS3_ATLAS_PERSIST"); persist != nullptr) {
    if (std::strcmp(persist, "0") == 0) {
      s.atlas_persistent = false;
    } else if (std::strcmp(persist, "1") != 0) {
      error = std::string("GT4_COREGS3_ATLAS_PERSIST=") + persist + " is not 0 or 1";
      return false;
    }
  }
  // TASK-090 pace car hood camera: car triangles the VU1 kicked with ADC are left out (GT4_COREGS3_CAR_ADC=0 draws them,
  // as before).
  {
    const char *adc = std::getenv("GT4_COREGS3_CAR_ADC");
    gt4::coregs3::set_car_adc_cull(adc == nullptr || std::strcmp(adc, "0") != 0);
  }
  // TASK-090 vanishing buildings: unpaired small records of an item's job and texture count as its clip pieces
  // (GT4_COREGS3_NEAR_PIECES=0 keeps the near-plane Q window alone, as before).
  {
    const char *pieces = std::getenv("GT4_COREGS3_NEAR_PIECES");
    gt4::coregs3::set_clip_pieces_unpaired(pieces == nullptr || std::strcmp(pieces, "0") != 0);
  }
  // TASK-090 Audi S4 wheels and mirrors: car items of an unmodelled lighting program take their emitted RGBA
  // (GT4_COREGS3_CAR_EMITTED_UNLIT=0 keeps the decoded colour, as before).
  {
    const char *unlit = std::getenv("GT4_COREGS3_CAR_EMITTED_UNLIT");
    gt4::coregs3::set_car_unlit_emitted_colour(unlit == nullptr || std::strcmp(unlit, "0") != 0);
  }
  // TASK-090 Audi S4 tail lights: ALPHA 0x48 (Cs * As + Cd, the lamp glow) is a measured blend family
  // (GT4_COREGS3_CAR_BLEND_ADD_AS=0 refuses it, as before: the lamp then draws as an opaque lit colour).
  {
    const char *glow = std::getenv("GT4_COREGS3_CAR_BLEND_ADD_AS");
    gt4::coregs3::set_blend_additive_source(glow == nullptr || std::strcmp(glow, "0") != 0);
  }
  // TASK-090 Citta di Aria: the course rule selects program 0x0B48 (GT4_COREGS3_WORLD_0B48=0 excludes it, as before).
  {
    const char *aria = std::getenv("GT4_COREGS3_WORLD_0B48");
    gt4::coregs3::set_world_program_0b48(aria == nullptr || std::strcmp(aria, "0") != 0);
  }
  // TASK-090 350z rear window: car pass-through items take their emitted RGBA (GT4_COREGS3_CAR_EMITTED_PASSTHROUGH=0
  // keeps the decoded colour, as before).
  {
    const char *emitted = std::getenv("GT4_COREGS3_CAR_EMITTED_PASSTHROUGH");
    gt4::coregs3::set_car_passthrough_emitted_colour(emitted == nullptr || std::strcmp(emitted, "0") != 0);
  }
  // TASK-090 car transform: a car draw that uploads its own matrix uses the packet (GT4_COREGS3_CAR_MATRIX=vu0 keeps the
  // pre-call VU0 block for every draw, as before).
  {
    const char *matrix = std::getenv("GT4_COREGS3_CAR_MATRIX");
    if (matrix != nullptr && std::strcmp(matrix, "vu0") != 0 && std::strcmp(matrix, "packet") != 0) {
      error = std::string("GT4_COREGS3_CAR_MATRIX=") + matrix + " is not packet or vu0";
      return false;
    }
    gt4::coregs3::set_car_matrix_from_packet(matrix == nullptr || std::strcmp(matrix, "vu0") != 0);
  }
  // TASK-090 GT-R body: car position lists continued past the qword-0 UNPACK (GT4_COREGS3_CAR_POSITION_RUN=0 reads only
  // the qword-0 UNPACK, as before; such an item's draw is then refused whole).
  {
    const char *position_run = std::getenv("GT4_COREGS3_CAR_POSITION_RUN");
    gt4::coregs3::set_car_position_continuations(position_run == nullptr || std::strcmp(position_run, "0") != 0);
  }
  // TASK-090 speed work: decoded VIF packets by content across builds (GT4_COREGS3_VIF_CACHE=0 decodes every request).
  {
    const char *vif_cache = std::getenv("GT4_COREGS3_VIF_CACHE");
    gt4::coregs3::set_vif_decode_cache(vif_cache == nullptr || std::strcmp(vif_cache, "0") != 0);
  }
  if (const char *parallel = std::getenv("GT4_COREGS3_PARALLEL_BUILD"); parallel != nullptr) {
    if (std::strcmp(parallel, "0") == 0) {
      s.parallel_build = false;
    } else if (std::strcmp(parallel, "1") != 0) {
      error = std::string("GT4_COREGS3_PARALLEL_BUILD=") + parallel + " is not 0 or 1";
      return false;
    }
  }
  if (const char *key = std::getenv("GT4_COREGS3_DECODE_KEY"); key != nullptr) {
    if (std::strcmp(key, "image") == 0) {
      s.decode_footprint_keys = false;
    } else if (std::strcmp(key, "footprint") != 0) {
      error = std::string("GT4_COREGS3_DECODE_KEY=") + key + " is not footprint or image";
      return false;
    }
  }
  // TASK-090 dither option: an invalid value refuses the layer instead of being interpreted. The mode does not change
  // this pass's pixels (they are written as 8-bit RGBA8 words); it is one setting across the offline and live paths.
  {
    std::string dither_error;
    if (!gt4::coregs3::dither_mode_from_environment(s.dither, dither_error)) {
      error = dither_error;
      return false;
    }
  }
  // TASK-090 live post chain: unset or `1` keeps the operation, `0` turns it off for the A/B, anything else refuses
  // the layer with the value named, never interpreted.
  const auto parse_post_switch = [&error](const char *name, bool &value) -> bool {
    const char *text = std::getenv(name);
    if (text == nullptr || *text == '\0') return true;  // the compiled default
    if (std::strcmp(text, "1") == 0) {
      value = true;
      return true;
    }
    if (std::strcmp(text, "0") == 0) {
      value = false;
      return true;
    }
    error = std::string(name) + "=" + text + " is not 0 or 1";
    return false;
  };
  if (!parse_post_switch("GT4_COREGS3_POST", s.post_enabled) ||
      !parse_post_switch("GT4_COREGS3_POST_FIX127", s.post_fix127) ||
      !parse_post_switch("GT4_COREGS3_POST_FIX255", s.post_fix255))
    return false;

  std::vector<std::string> missing;
  if (!gt4::hw::vulkan_device::load_device_entry_points(config.instance, missing)) {
    error = "missing Vulkan entry points for the CoreGS 3.0 present layer:";
    for (const std::string &name : missing) error += " " + name;
    return false;
  }
  if (!s.create_objects(error)) {
    s.shutdown();
    return false;
  }
  // TASK-090 speed work: the per-frame CPU build on its own thread (GT4_COREGS3_ASYNC_BUILD=0 builds inline on the
  // drawing thread, as before).
  if (const char *async = std::getenv("GT4_COREGS3_ASYNC_BUILD"); async != nullptr && std::strcmp(async, "0") == 0)
    s.async_build = false;
  if (const char *mesh = std::getenv("GT4_COREGS3_CAR_MESH_IN_BUILD"); mesh != nullptr && std::strcmp(mesh, "0") == 0)
    s.car_mesh_in_build = false;  // TASK-090 speed: the A/B of build_car_meshes
  if (const char *pipeline = std::getenv("GT4_COREGS3_PIPELINE"); pipeline != nullptr && std::strcmp(pipeline, "0") == 0)
    s.build_pipeline = false;  // TASK-090 camera cuts: the A/B of the pipelined claim
  if (const char *lag = std::getenv("GT4_COREGS3_DISPLAY_LAG"); lag != nullptr) {
    const unsigned long long value = std::strtoull(lag, nullptr, 10);
    if (value >= 2u && value <= 8u) s.display_lag = value;  // below 2 a frame's jobs have not all run
    else std::fprintf(stderr, "[coregs3] GT4_COREGS3_DISPLAY_LAG=%s ignored (2..8)\n", lag);
  }
  if (const char *wait = std::getenv("GT4_COREGS3_BUILD_WAIT_MS"); wait != nullptr)
    s.build_wait_ms = std::max(0.0, std::strtod(wait, nullptr));
  if (const char *wait = std::getenv("GT4_COREGS3_CUT_WAIT_MS"); wait != nullptr)
    s.cut_wait_ms = std::max(0.0, std::strtod(wait, nullptr));
  if (const char *stale = std::getenv("GT4_COREGS3_STALE_VBLANKS"); stale != nullptr)
    s.stale_vblanks = std::strtoull(stale, nullptr, 10);
  if (s.async_build) {
    s.builder = std::thread([&s] { s.builder_main(); });
    // Registered after the statics the build reads were constructed, so it runs before their destructors. The frame
    // ring is a namespace-scope static; the live store is a function-local one, constructed here if the hooks have not.
    (void)gt4::coregs3::live_world::active();
    static Impl *stopping = nullptr;
    stopping = &s;
    if (g_stop_builder_at_exit.exchange(+[] { if (stopping != nullptr) stopping->stop_builder(); }) == nullptr)
      std::atexit([] {
        if (void (*stop)() = g_stop_builder_at_exit.load()) stop();
      });
  }
  // The presentation timeline is configured by the hooks at startup; when they did not run (an unusual build order),
  // parse the same variables here rather than defaulting silently.
  if (!gt4::coregs3::present::timeline_configured()) {
    gt4::coregs3::present::TimelineConfig timeline;
    std::string config_error;
    if (!gt4::coregs3::present::timeline_config_from_environment(timeline, config_error)) {
      error = config_error;
      s.shutdown();
      return false;
    }
    gt4::coregs3::present::set_timeline_config(timeline);
  }
  const gt4::coregs3::present::TimelineConfig &timeline = gt4::coregs3::present::timeline_config();
  std::fprintf(stderr,
               "[coregs3] present layer: R32_UINT storage image, D32 depth, depth clamp, vf24..vf27 push constant, "
               "%u Hz %s%s, live world %s, dither %s, post chain %s (FIX 127 %s, FIX 255 %s; the CoreGS 2.0 base "
               "keeps its own CT16 dither until phase 4), 3D replace %s (base 3D %s, world background %s)\n",
               timeline.hz, gt4::coregs3::presentation_mode_name(timeline.mode),
               timeline.selected_tick == UINT32_MAX ? "" : " (diagnostic: one tick per frame)",
               s.live_world_enabled ? "on" : "off", gt4::coregs3::dither_mode_name(s.dither),
               s.post_enabled ? "on" : "off", s.post_fix127 ? "on" : "off", s.post_fix255 ? "on" : "off",
               s.replace3d ? "on" : "off", s.replace3d ? "suppressed in the split checkpoint" : "kept (A/B)",
               s.live_world_background ? "on" : "off");
  return true;
}

bool PresentLayer::replace_3d() const { return impl_->replace3d; }

bool PresentLayer::replace_3d_now() {
  Impl &s = *impl_;
  if (!s.replace3d) return false;
  const std::lock_guard<std::mutex> lock(s.world_mutex);
  const auto &build = *s.front;
  // TASK-090 El Capitan freeze: a build far older than the GS worker would freeze the 3D; stand down instead.
  const std::uint64_t worker = s.last_worker_vblank.load(std::memory_order_relaxed);
  const bool stale = s.stale_vblanks != 0 && build.frame.vblank != ~0ull && worker > build.frame.vblank + s.stale_vblanks;
  if (stale != s.layer_stale.load(std::memory_order_relaxed) && s.present_debug)
    std::fprintf(stderr, "[coregs3] present %s at worker VBlank %llu (newest build %llu)\n",
                 stale ? "stands down" : "resumes", static_cast<unsigned long long>(worker),
                 static_cast<unsigned long long>(build.frame.vblank));
  s.layer_stale.store(stale, std::memory_order_relaxed);
  if (stale) {
    s.stale_frames.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (!s.live_world_enabled) return true;
  const std::uint64_t seen = build.world_items_drawn + build.world_items_lost;
  if (seen == 0) return true;
  return static_cast<double>(build.world_items_drawn) >= s.replace_min_coverage * static_cast<double>(seen);
}

void PresentLayer::note_base(bool replaced3d) {
  impl_->base_replaced3d.store(replaced3d, std::memory_order_relaxed);
}

void PresentLayer::shutdown() { impl_->shutdown(); }

bool PresentLayer::draw_raster_test(const std::vector<RasterTestRange> &ranges, std::uint64_t target, std::uint32_t width,
                                    std::uint32_t height, const SubmitOverlay &submit, std::string &error) {
  return impl_->draw_raster_test(ranges, target, width, height, submit, error);
}

bool PresentLayer::note_guest_frame(std::uint64_t worker_vblank, std::string &error) {
  return impl_->note_guest_frame(worker_vblank, error);
}

bool PresentLayer::render(std::uint64_t target, std::uint32_t width, std::uint32_t height, const SubmitOverlay &submit,
                          std::string &error) {
  return impl_->render(target, width, height, submit, error);
}

bool PresentLayer::render_tick(std::uint64_t target, std::uint32_t width, std::uint32_t height, std::uint32_t tick,
                               const SubmitOverlay &submit, bool &drew, std::string &error) {
  return impl_->render_tick(target, width, height, tick, submit, drew, error);
}

}  // namespace gt4::hw::coregs3
