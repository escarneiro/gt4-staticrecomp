// TASK-090 CoreGS 3.0: the live frame ring of the debug-only `GT4_COREGS3=present` mode (docs/coregs3/COREGS3-HOOKS.md §10.3).
//
// The hooks close one FrameSnapshot per guest VBlank in finish_frame() (native/coregs3/coregs3_hooks.cpp). In `present`
// mode that snapshot is published here with an O(1) vector swap; the live renderer (native/hw_gs/coregs3/) claims the
// newest complete frame the same way. The guest thread publishes and never waits for the renderer: the publish takes the
// ring lock with try_lock and counts a drop instead of blocking. Both sides swap whole std::vectors, so the buffers of a
// claimed frame travel back into the ring and are reused by the next capture without a per-frame allocation.
//
// No guest memory, no capture file and no CoreGS 2.0 target is involved: the ring holds the snapshot the observe-only
// hooks already build. This module is plain C++ so it can be linked into the game (gt4_coregs3) and into the renderer.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "coregs3_host_clock.hpp"
#include "coregs3_lighting.hpp"
#include "coregs3_presentation.hpp"
#include "coregs3_scene.hpp"
#include "coregs3_timeline.hpp"

namespace gt4::coregs3::present {

// A small ring, as the plan's §5.5 asks (default 8): the renderer claims the newest frame and the publisher keeps going.
inline constexpr std::uint32_t kRingFrames = 8;

// TASK-090 C3: the route of every world and car range drawn by a tick. The first three go through the native colour
// attachment (GT4_COREGS3_ATTACH=1): no blend, or a GS blend the fixed-function blend represents exactly (C5): the
// destination plus (add) or minus (subtract) a source-only term. The others name why a range stays on the storage-image
// path, the first reason that applies in this order. Counted whether the attachment path is on or not.
enum class AttachRoute : std::uint8_t {
  plain,       // no blend, or a blend independent of the destination
  add,         // Cd + ((Cs - 0) * C >> 7) (or A == B: Cd)
  subtract,    // Cd - ((0 - Cs) * C >> 7)
  mask_rgb,    // plain with FBMSK 0xFF000000 (or AFAIL RGB_ONLY under it): the write mask keeps the alpha byte
  mask_alpha,  // plain with FBMSK 0x00FFFFFF: only the alpha byte written
  rgb_only,    // plain with AFAIL RGB_ONLY: RGB from every fragment, then alpha from the passing ones (two draws)
  sky,         // the world's sky background (no depth test)
  legacy,      // the untextured legacy car path (GT4_COREGS3_CAR_TEXTURES=0)
  date,        // DATE reads the destination alpha
  fbmsk,       // FRAME.FBMSK keeps destination bits that are not whole bytes the write mask expresses, or with a blend
  afail_rgb,   // AFAIL RGB_ONLY with a blend or an alpha-only mask
  unpaired,    // can discard and write depth, but the depth pre-pass is off
  blend_dst,   // the blend reads Cd in A or B, or Ad as the factor
  blend_post,  // the post chain runs per fragment: the blend must undo it on Cd
  blend_state, // a car item without the GS state (texture refused) carries a blend
  count
};
inline constexpr const char *kAttachRouteNames[] = {
    "plain", "add",       "subtract", "mask_rgb",  "mask_alpha", "rgb_only",   "sky",        "legacy",
    "date",  "fbmsk",     "afail_rgb", "unpaired", "blend_dst",  "blend_post", "blend_state"};
static_assert(sizeof(kAttachRouteNames) / sizeof(kAttachRouteNames[0]) == static_cast<std::size_t>(AttachRoute::count));

// Set by the hooks' configure_from_environment() when GT4_COREGS3=present. False in the ref build (no hooks linked), so
// the renderer stays inert there and `off|shadow` are unchanged.
void set_active(bool active) noexcept;
bool active() noexcept;

// Producer (EE thread, finish_frame): moves `frame` into the ring with O(1) vector swaps. Never waits.
void publish(FrameSnapshot &frame) noexcept;

// Consumer (GS worker, after ComposeFrameGpu): swaps the newest complete frame into `frame`, or returns false when no
// frame was ever published (or none since the last claim). The caller's previous buffers go into the ring for reuse.
// Not noexcept: the ring lock may in principle fail to lock (std::system_error); the producer's try_lock never waits.
bool claim_latest(FrameSnapshot &frame);
// TASK-090 C0: as claim_latest, but the newest unclaimed frame whose VBlank is at most `last_vblank`; newer frames stay
// in the ring for a later claim. The present layer passes the newest frame whose VU1 jobs the GS worker has run, so
// the live world finds each item's own job record instead of the one an older frame left at the same packet address.
bool claim_through(FrameSnapshot &frame, std::uint64_t last_vblank);
// Diagnostic: the VBlank of the newest published frame not claimed yet (0 when there is none). Does not claim.
std::uint64_t newest_unclaimed_vblank();

// Counters. The producer updates published/dropped, the consumer the render figures, and the report reads them from
// another thread; every field is atomic with relaxed ordering, which is enough for diagnostics.
// TASK-090 live world: one captured frame's world build, as the present layer measured it. The selection counts name
// every exclusion the shared rule returned; the texture counts name where each item's pixels came from (its own job's
// live record, the same material one or more frames older, or nothing) and every refusal. `blend_deferred`,
// `depth_defaulted` and `alpha_fail_defaulted` are the states this live world simplifies; `fog_items`/`fog_missing`
// count the emitted per-vertex fog and its identity fallback, and `filter_linear` the GS bilinear items.
struct WorldFrameCounters {
  std::uint32_t draws = 0;             // world draws that produced at least one range
  std::uint32_t items = 0;             // selected items
  std::uint64_t vertices = 0;          // world vertices uploaded
  std::uint64_t triangles = 0;         // triangles in the ranges
  std::uint32_t atlas_textures = 0;    // unique textures packed into the atlas
  std::uint32_t atlas_refused = 0;     // items whose texture did not fit the atlas
  std::uint32_t texture_live = 0;      // items bound to their own job's live record
  std::uint32_t texture_stale = 0;     // items bound to a record from an earlier frame (counted fallback)
  std::uint32_t texture_missing = 0;   // items with no live record for their address
  std::uint32_t texture_refused = 0;   // items whose decode or sampler state was refused
  std::uint32_t texture_untextured = 0;  // items skipped because no usable texture binding exists (the base stays)
  std::uint32_t texture_no_record = 0;   // ... no 40-byte texture record
  std::uint32_t untextured_drawn = 0;    // TASK-090 C0: items whose tapped PRIM has TME off, drawn with their colour
  std::uint32_t texture_no_uv = 0;       // ... no model UV channel (the emitted UV pairing could not start)
  std::uint32_t texture_texgen = 0;      // ... the body/paint texgen family (no model UV path)
  std::uint32_t fog_items = 0;           // ranges whose PRIM.FGE applies the fog
  std::uint32_t fog_missing = 0;         // vertices with no emitted fog value (the 255 identity is used)
  std::uint32_t back_faces_culled = 0;   // triangles the VU1 culled as back faces (ADC, facing away), not drawn
  std::uint32_t adc_front_kept = 0;      // ADC triangles facing the front (the VU1's clipping), drawn
  std::uint32_t near_clipped = 0;  // TASK-090: skipped triangles clipped at the VU1 near plane (clip z = 0)
  std::uint32_t near_drawn_dropped = 0;  // drawn (non-ADC) triangles with a corner at or behind the camera plane
  std::uint32_t near_dropped = 0;        // ADC triangles crossing the camera plane, facing away, not drawn
  std::uint32_t colour_emitted = 0;      // items of an unmodelled lighting program coloured from their emitted RGBA
  std::uint32_t colour_emitted_missing = 0;  // ... of those, vertices with no emitted colour (decoded colour kept)
  std::uint32_t uv_emitted = 0;          // items drawn with their emitted texture coordinates (0x1278's V2-32 form)
  std::uint32_t filter_linear = 0;       // items sampled with the GS bilinear
  std::uint32_t filter_defaulted = 0;    // linear items sampled nearest because GT4_COREGS3_WORLD_FILTER=nearest
  std::uint32_t mip_defaulted = 0;       // textures decoded at level 0 with TEX1.MXL > 0 (the table's fallback)
  std::uint32_t refused_draws = 0;     // world draws refused (mesh decode, matrix)
  std::uint32_t excluded_itop = 0;
  std::uint32_t excluded_shape = 0;
  std::uint32_t excluded_no_state = 0;
  std::uint32_t excluded_mirror = 0;
  std::uint32_t excluded_no_position = 0;
  std::uint32_t skipped_reflection = 0;  // the reflection pass (PassId 7) left out (GT4_COREGS3_WET=0)
  // TASK-090 wet look: reflection-pass items excluded by the world rules (program, state, mirror view). They are
  // optional (the pass only writes the road's alpha mask), so they do not count against the 3D replace's coverage.
  std::uint32_t wet_excluded = 0;
  std::uint32_t sky_skipped = 0;         // sky items not drawn (the GS base keeps the sky and the HUD)
  std::uint32_t far_skipped = 0;         // far-underlay items not drawn (the base keeps its background; GT4_COREGS3_WORLD_BACKGROUND=1 draws both)
  std::uint32_t blend_deferred = 0;      // items whose PRIM enables blending (drawn opaque)
  std::uint32_t depth_defaulted = 0;     // items whose TEST is not ZTE + GEQUAL (drawn with the measured rule)
  std::uint32_t alpha_fail_defaulted = 0;  // items with AFAIL other than KEEP (drawn with their AFAIL since C0)
  // TASK-090 live post chain: items drawn with the captured multiplies/CT16 epilogue, of those the ones with the
  // faithful CT16 model, and the frames that asked for faithful without a noted dither environment.
  std::uint32_t post_items = 0;
  std::uint32_t post_faithful = 0;
  std::uint32_t post_env_missing = 0;
  // TASK-090 world shading (coregs3_lighting.hpp, shade_mesh_items): the measured per-item VU1 programs applied to the
  // world's vertices. Fallback vertices keep the decoded base colour; the counters name them.
  std::uint32_t light_draws_lit = 0;
  std::uint32_t light_draws_fallback = 0;
  std::uint64_t light_vertices_lit = 0;
  std::uint64_t light_vertices_fallback = 0;
};
void note_world_frame(const WorldFrameCounters &counts) noexcept;
void note_world_tick(std::uint32_t draw_calls, std::uint64_t samples) noexcept;
// TASK-090 C0: how a drawn tick applied the post chain: as one pass over the 3D image (the base carries no 3D) or per
// fragment (the base keeps its own, already post-processed 3D). Ticks with the chain off count in neither.
void note_post_tick(bool whole_image) noexcept;

struct Counters {
  std::atomic<std::uint64_t> published{0};       // frames moved into the ring
  std::atomic<std::uint64_t> dropped_publish{0}; // publish found the ring busy (the frame was not published)
  std::atomic<std::uint64_t> claims{0};          // claims that returned a frame
  std::atomic<std::uint64_t> empty_claims{0};    // claims with no new frame
  std::atomic<std::uint64_t> passes{0};          // overlay passes submitted
  std::atomic<std::uint64_t> passes_refused{0};  // frames refused before a pass (no draws, capacity, init failure)
  std::atomic<std::uint64_t> draws{0};           // draw calls issued (one per captured draw)
  std::atomic<std::uint64_t> draws_refused{0};   // captured draws skipped (no matrix, mesh decode, capacity)
  // Draws still drawn but left on the base colour because the measured VU1 light block (or the normals/colours the
  // formula needs) was absent; and the uploaded vertices that kept that base colour for the same reason. Every draw
  // call is counted once in `draws`, so a lit draw is `draws - draws_unlit`.
  std::atomic<std::uint64_t> draws_unlit{0};
  std::atomic<std::uint64_t> vertices_unlit{0};
  std::atomic<std::uint64_t> vertices{0};        // vertices uploaded to the GPU for the drawn draws
  std::atomic<std::uint64_t> triangles{0};       // triangles in those draw calls
  std::atomic<std::uint64_t> last_vblank{0};     // guest VBlank of the last frame a pass ran for
  // The per-item lighting outcome of every captured draw the pass shaded, summed over passes. The families are
  // coregs3_lighting.hpp's LightProgram values; a draw can appear in more than one family (the capture mixes programs
  // inside a draw). `light_status` counts mesh vertices by their outcome (ok plus the fallback reasons).
  std::array<std::atomic<std::uint64_t>, kLightProgramCount> family_items{};
  std::array<std::atomic<std::uint64_t>, kLightProgramCount> family_items_lit{};
  std::array<std::atomic<std::uint64_t>, kLightProgramCount> family_items_fallback{};
  std::array<std::atomic<std::uint64_t>, kLightProgramCount> family_vertices_lit{};
  std::array<std::atomic<std::uint64_t>, kLightProgramCount> family_vertices_fallback{};
  std::array<std::atomic<std::uint64_t>, kLightProgramCount> family_draws_lit{};
  std::array<std::atomic<std::uint64_t>, kLightProgramCount> family_draws_fallback{};
  std::array<std::atomic<std::uint64_t>, kLightStatusCount> light_status{};
  std::atomic<std::uint64_t> items_uploaded{0};
  std::atomic<std::uint64_t> items_carried{0};
  std::atomic<std::uint64_t> items_uncertain{0};
  std::atomic<std::uint64_t> items_none{0};
  // TASK-090 live world, summed over the whole run: the frames built, the draw calls and occlusion samples of the
  // ticks, and the selection/texture/simplification counts of WorldFrameCounters.
  std::atomic<std::uint64_t> world_frames{0};
  std::atomic<std::uint64_t> world_ticks{0};
  std::atomic<std::uint64_t> world_draw_calls{0};
  std::atomic<std::uint64_t> world_samples{0};
  std::atomic<std::uint64_t> world_draws{0};
  std::atomic<std::uint64_t> world_items{0};
  std::atomic<std::uint64_t> world_vertices{0};
  std::atomic<std::uint64_t> world_triangles{0};
  std::atomic<std::uint64_t> world_atlas_textures{0};
  std::atomic<std::uint64_t> world_atlas_refused{0};
  std::atomic<std::uint64_t> world_texture_live{0};
  std::atomic<std::uint64_t> world_texture_stale{0};
  std::atomic<std::uint64_t> world_texture_missing{0};
  std::atomic<std::uint64_t> world_texture_refused{0};
  std::atomic<std::uint64_t> world_texture_untextured{0};
  std::atomic<std::uint64_t> world_texture_no_record{0};
  std::atomic<std::uint64_t> world_untextured_drawn{0};
  std::atomic<std::uint64_t> world_texture_no_uv{0};
  std::atomic<std::uint64_t> world_texture_texgen{0};
  std::atomic<std::uint64_t> world_fog_items{0};
  std::atomic<std::uint64_t> world_fog_missing{0};
  std::atomic<std::uint64_t> world_back_faces_culled{0};
  std::atomic<std::uint64_t> world_adc_front_kept{0};
  std::atomic<std::uint64_t> world_near_dropped{0};
  std::atomic<std::uint64_t> world_near_clipped{0};
  std::atomic<std::uint64_t> world_near_drawn_dropped{0};
  std::atomic<std::uint64_t> world_colour_emitted{0};
  std::atomic<std::uint64_t> world_colour_emitted_missing{0};
  std::atomic<std::uint64_t> world_uv_emitted{0};
  std::atomic<std::uint64_t> world_filter_linear{0};
  std::atomic<std::uint64_t> world_filter_defaulted{0};
  std::atomic<std::uint64_t> world_mip_defaulted{0};
  std::atomic<std::uint64_t> world_post_items{0};
  std::atomic<std::uint64_t> world_post_faithful{0};
  std::atomic<std::uint64_t> world_post_env_missing{0};
  std::atomic<std::uint64_t> world_post_pass_ticks{0};      // the chain as one pass over the 3D image
  std::atomic<std::uint64_t> world_post_fragment_ticks{0};  // the chain per fragment (base 3D kept)
  std::atomic<std::uint64_t> world_light_draws_lit{0};
  std::atomic<std::uint64_t> world_light_draws_fallback{0};
  std::atomic<std::uint64_t> world_light_vertices_lit{0};
  std::atomic<std::uint64_t> world_light_vertices_fallback{0};
  // TASK-090 car pass round: the textured car table's item counts (the offline frame-0 control is 219 textured / 80
  // reflected / 36 no-record / 0 refused) and the atlas textures it packed.
  std::atomic<std::uint64_t> car_textured_items{0};
  std::atomic<std::uint64_t> car_reflection_items{0};
  std::atomic<std::uint64_t> car_no_record_items{0};
  std::atomic<std::uint64_t> car_refused_items{0};
  std::atomic<std::uint64_t> car_reflection_fragments{0};  // the reflection items' occlusion-query samples (the
                                                           // offline control writes 20,302 of 23,034 candidates)
  std::atomic<std::uint64_t> car_atlas_textures{0};
  // TASK-090 C0: CT32 atlas textures a tick copied from the CoreGS 2.0 target the game drew them into this frame (the
  // car reflection), and the candidates that kept the memory decode (no live target, or the copy pass was full).
  std::atomic<std::uint64_t> target_copies{0};
  std::atomic<std::uint64_t> target_copy_misses{0};
  // TASK-090 wet look (coregs3_wet_live.hpp): ticks that applied the wet-road composite, wet ranges they drew, and the
  // ticks with wet ranges that left the composite out, by reason (no noted composite; no live CoreGS 2.0 target for its
  // picture; the base still carries its 3D, so the post chain runs per fragment).
  std::atomic<std::uint64_t> wet_ticks{0};
  std::atomic<std::uint64_t> wet_ranges{0};
  std::atomic<std::uint64_t> wet_no_composite{0};
  std::atomic<std::uint64_t> wet_no_target{0};
  std::atomic<std::uint64_t> wet_base_3d{0};
  // TASK-090 pace car wheels: car textures copied from their own job's target copy (taken by the GS worker right
  // before that job executed), and the copies of those placed in an atlas.
  std::atomic<std::uint64_t> job_target_items{0};
  std::atomic<std::uint64_t> job_target_copies{0};
  // TASK-090 C0: car and world ranges drawn with a depth pre-pass (they can discard and write depth), over all ticks.
  std::atomic<std::uint64_t> depth_prepass_draws{0};
  // TASK-090 ghost: car items drawn with a SCANMSK row mask (2 or 3), over all ticks.
  std::atomic<std::uint64_t> car_scanmsk_items{0};
  // TASK-090 C2: draws through the native colour attachment, and render pass switches between the two paths.
  std::atomic<std::uint64_t> attach_draws{0};
  std::atomic<std::uint64_t> attach_switches{0};
  std::atomic<std::uint64_t> attach_routes[static_cast<std::size_t>(AttachRoute::count)]{};  // C3, per tick range
  std::atomic<std::uint64_t> world_refused_draws{0};
  std::atomic<std::uint64_t> world_excluded_itop{0};
  std::atomic<std::uint64_t> world_excluded_shape{0};
  std::atomic<std::uint64_t> world_excluded_no_state{0};
  std::atomic<std::uint64_t> world_excluded_mirror{0};
  std::atomic<std::uint64_t> world_excluded_no_position{0};
  std::atomic<std::uint64_t> world_skipped_reflection{0};
  std::atomic<std::uint64_t> world_sky_skipped{0};
  std::atomic<std::uint64_t> world_far_skipped{0};

  std::atomic<std::uint64_t> world_blend_deferred{0};
  std::atomic<std::uint64_t> world_depth_defaulted{0};
  std::atomic<std::uint64_t> world_alpha_fail_defaulted{0};
};

const Counters &counters() noexcept;
// The present layer's own accumulation path (the car table counts its item outcomes into the same atomics the F8 report
// reads); a reader only ever needs the const view.
Counters &mutable_counters() noexcept;
void note_render(std::uint64_t vblank, std::uint32_t draws, std::uint32_t draws_refused, std::uint32_t draws_unlit,
                 std::uint64_t vertices, std::uint64_t vertices_unlit, std::uint64_t triangles,
                 const LightCounters &lighting) noexcept;
void note_pass_refused(std::uint32_t draws_refused) noexcept;

// --- the presentation timeline (docs/coregs3/COREGS3-PLAN.md §5.5) ----------------------------------------------------------
// The live layer presents at a constant rate chosen by the owner (20/30/45/60/120/144 Hz, default 60) instead of once
// per guest VBlank: every guest frame is recorded in a `coregs3::FrameRing` with its guest timestamp and camera, and
// each presentation instant interpolates the two latest frames (coregs3_presentation.hpp). The guest itself is never
// retimed. `nearest` repeats the nearest captured frame, the baseline the interpolation is measured against.
struct TimelineConfig {
  std::uint32_t hz = 0;  // 0: not configured (the layer must refuse)
  PresentationMode mode = PresentationMode::interpolate;
  // Diagnostic for image evidence: draw only this due tick of each guest frame (0-based), leaving that tick's image in
  // the composed frame; UINT32_MAX draws every due tick, so the last one is what a present would show.
  std::uint32_t selected_tick = UINT32_MAX;
};

// Reads GT4_COREGS3_PRESENT_HZ (default 60), GT4_COREGS3_PRESENT_MODE (interpolate|nearest, default interpolate) and
// the diagnostic GT4_COREGS3_PRESENT_TICK. An unusable value is refused with `error`, never defaulted.
bool timeline_config_from_environment(TimelineConfig &config, std::string &error) noexcept;
void set_timeline_config(const TimelineConfig &config) noexcept;
const TimelineConfig &timeline_config() noexcept;
bool timeline_configured() noexcept;

// The timeline's own counters; every field is atomic so the F8 report thread can read them. `interpolated` counts
// objects drawn with a blended matrix, `entrywise` those blended entry by entry (the rank-deficient fallback), and
// `nearest` those drawn with a captured matrix. `predicted` stays 0 until the prediction switch lands.
struct TimelineCounters {
  std::atomic<std::uint64_t> frames{0};        // guest frames recorded in the timeline
  std::atomic<std::uint64_t> instants{0};      // presentation instants produced by the clock
  std::atomic<std::uint64_t> skipped{0};       // instants lost to a stall (the clock jumped to the newest grid point)
  std::atomic<std::uint64_t> pairs{0};         // instants whose frame pair and camera could be used
  std::atomic<std::uint64_t> pairs_refused{0}; // unordered/too far apart, camera invalid, or a camera cut
  std::atomic<std::uint64_t> paired{0};        // objects present in both frames
  std::atomic<std::uint64_t> only_newer{0};
  std::atomic<std::uint64_t> only_older{0};
  std::atomic<std::uint64_t> interpolated{0};  // objects drawn with the rigid interpolation
  std::atomic<std::uint64_t> entrywise{0};     // objects drawn with the entrywise fallback
  std::atomic<std::uint64_t> nearest{0};       // objects drawn with a captured matrix
  std::atomic<std::uint64_t> predicted{0};     // reserved; prediction is not implemented here
  std::atomic<std::uint64_t> dropped_discontinuity{0};  // objects dropped to the newest frame by a cut/teleport
  std::atomic<std::uint64_t> draw_ticks{0};    // presentation ticks the layer actually drew
  // Frame-time histogram of the presentation clock: the interval between consecutive instants, in guest ticks (8-tick
  // buckets, the last bucket is 248+) and the exact arithmetic the report prints.
  std::atomic<std::uint64_t> interval_count{0};
  std::atomic<std::uint64_t> interval_sum{0};
  std::atomic<std::uint64_t> interval_min{0};
  std::atomic<std::uint64_t> interval_max{0};
  std::array<std::atomic<std::uint64_t>, 32> interval_hist{};
  // TASK-090 host clock (coregs3_host_clock.hpp): the due instants it scheduled on the display grid and the ones it
  // dropped, accumulated by note_guest_frame. `host_ticks` counts the instants handed to the window presenter.
  std::atomic<std::uint64_t> host_plans{0};
  std::atomic<std::uint64_t> host_ticks{0};
  std::atomic<std::uint64_t> host_late{0};
  std::atomic<std::uint64_t> host_stale{0};
  std::atomic<std::uint64_t> host_skipped{0};
  std::atomic<std::uint64_t> host_duplicates{0};
};
const TimelineCounters &timeline_counters() noexcept;
void note_draw_tick() noexcept;  // the layer drew one presentation tick

// Records one claimed guest frame in the timeline and advances the presentation clock. Called once per guest VBlank
// by the live layer, whether or not the frame is drawn (a headless run still samples the timeline every frame).
// Not noexcept: it allocates the frame's object list.
void note_guest_frame(const FrameSnapshot &frame);
// TASK-090 camera cuts: the same in two steps, so a frame claimed one VBlank before it is shown keeps only its object
// matrices and camera (a captured draw record is ~80 KB) until note_timeline_frame records it.
TimelineFrame prepare_timeline_frame(const FrameSnapshot &frame);
void note_timeline_frame(const TimelineFrame &timeline, const CameraSnapshot &camera);

// The instants the latest guest frame made due (a fixed grid in guest ticks; see PresentationClock).
PresentationClock::Due due_ticks() noexcept;

// TASK-090 host clock: the presentation times of the latest due batch, scheduled for a window that presents at the
// requested rate (coregs3_host_clock.hpp). Empty unless the rate is above the guest's 60 Hz; the backend uses it only
// when it can present more than one picture per guest frame. `host_clock_enabled` is the timeline's decision (a
// configured rate above 60 Hz), not whether a window is attached.
bool host_clock_enabled() noexcept;
const HostPresentationClock::Plan &host_clock_plan() noexcept;
// A VBlank with no new captured frame: the previous batch must not be drawn or presented again.
void clear_host_clock_plan() noexcept;

// The transforms of the newest frame's objects at one presentation instant, ready for the present layer. Objects of
// the newest frame only: the newest frame's draw list is the image's reference (an object that disappeared from it is
// counted `only_older` and not drawn). `count` adds the outcome to `timeline_counters()`; the live layer passes true,
// so the counters describe the ticks it presents (in a headless evidence run, the dumped frames). Not noexcept:
// allocates.
void interpolated_transforms(std::uint64_t instant_ticks, std::vector<DrawTransform> &out, bool count);

}  // namespace gt4::coregs3::present
