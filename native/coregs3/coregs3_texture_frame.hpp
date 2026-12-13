// TASK-090 CoreGS 3.0: the per-frame texture table of the offline reference renderer.
//
// The `.gt4scene` capture names, per item, a 40-byte PGLUtexture record; the `.gt4vram` sidecar holds the GS local
// memory the record points at; the `.gt4tap` tap holds the A+D state records the VU1 emitted for the draw (TEST, ALPHA,
// FRAME, ZBUF, the PRIM in force and, for the world passes, the TEX0/TEX1/CLAMP/TEX2 writes). This unit joins them into
// one `FrameTextureTable`:
//
//   * it decodes every texture record the frame's items use, once per record, and shares the decoded RGBA8 between
//     records that produce the same Format G content key (the decoder has to run to compute the key, so the cache
//     avoids the duplicate bytes and the duplicate sampler state, not the second decode pass);
//   * it binds, per item, the SampledTexture the offline sampler reads, or no texture with a counted reason (no record,
//     no model UV channel, a refused decode, or the body/paint texgen deferral of this milestone);
//   * TASK-090 track textures: for the world passes (sky, far underlay, course) it decodes the texture from the tapped
//     TEX0/TEX1/CLAMP/TEX2 state at the item's draw, not from the 40-byte record; the record is the fallback only when
//     the tap carried no state, and every refused state is counted. The texture state of a UV tie prefers the tied
//     stream whose TEX0 matches the item's record (repeated quad UVs make the global UV search ambiguous for the page);
//   * it attaches the tap's per-item SampleState (TEST/ALPHA/FRAME/ZBUF/PRIM) by the proven pairing of the `uv` gate:
//     walk the tap records of the draw's jobs in emission order, keep the last A+D register writes as state, and give
//     each item the next vertex record whose vertex count and TEX0 (TBP0, PSM) match. A field the tap never wrote, and
//     the whole state when no tap is supplied, keeps the measured car-pass default and is counted.
//
// The tap's source records carry the capture frame's VBlank for the jobs it posted (the PATH1 GIF records themselves
// arrive about three VBlanks later on this machine), which is how a tapped job is tied to one captured frame.
//
// Every refusal is explicit and counted. This unit is built only with the native decoder (GT4_HW_GS), because it calls
// it; the sampler it feeds (coregs3_sampler.hpp) is always built.
#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <memory>
#include <unordered_map>
#include <mutex>
#include <vector>

#include "coregs3_gif.hpp"
#include "coregs3_sampler.hpp"
#include "coregs3_scene.hpp"
#include "coregs3_texture.hpp"
#include "coregs3_tap_file.hpp"

namespace gt4::coregs3 {

struct TextureFrameCounters {
  // TASK-090 speed work: wall microseconds per section of build_frame_texture_table (reporting only; never an input).
  std::uint64_t us_tap_streams = 0;  // section 1: parse the tapped GIF records into streams
  std::uint64_t us_scan = 0;         // section 2: per-item channel scan
  std::uint64_t us_overlay = 0;      // patching each item's job windows into the working SLM image
  std::uint64_t us_pairing = 0;      // pairing items with tapped streams
  std::uint64_t us_decode = 0;       // texture decodes (cache misses and hits)
  std::uint64_t us_base_hash = 0;    // hashing the caller's image for the decode cache
  std::uint64_t us_items = 0;        // the whole per-item loop (includes pairing, overlay and decode)
  std::uint64_t decode_cache_hits = 0;    // decodes the cross-frame cache answered
  std::uint64_t decode_cache_misses = 0;  // decodes that ran and were stored
  std::uint64_t stream_job_images = 0;    // TASK-090 C0: decodes against the paired stream's own job snapshot
  std::uint64_t items_visited = 0;
  std::uint64_t records_decoded = 0;   // decode calls that actually ran (record- or state-path cache misses)
  std::uint64_t records_refused = 0;   // records the decoder refused
  std::uint64_t records_level0_fallback = 0;  // TEX1.MXL > 0 decoded as level 0 (the world path's declared fallback)
  std::uint64_t records_filter_fallback = 0;  // MMIN is a mip filter but only level 0 exists: nearest (MMIN & 1) is used
  // TASK-090 texture mip: the MXL > 0 decode outcomes. `records_mip_chains` counts decoded complete chains,
  // `records_mip_levels_missing` the records whose MIPTBP levels the image did not cover (level-0 fallback), and the two
  // register counters name whether the chain addresses came from the tap's MIPTBP writes or the item's 40-byte record.
  std::uint64_t records_mip_chains = 0;
  std::uint64_t records_mip_levels_missing = 0;
  std::uint64_t world_mip_registers_from_tap = 0;
  std::uint64_t world_mip_registers_from_record = 0;
  // The explicit LOD attachment over the selected items: items whose chain and tapped Q produced a per-vertex LOD, and
  // mip-ready items that had no tapped Q (level-0 fallback at sample time).
  std::uint64_t world_mip_lod_items = 0;
  std::uint64_t world_mip_lod_missing = 0;
  // The measured LOD/Q range over the attached vertices (the report prints it; the census uses it to explain a level).
  double world_mip_lod_min = 1.0e30;
  double world_mip_lod_max = -1.0e30;
  double world_mip_lod_sum = 0.0;
  double world_mip_q_min = 1.0e30;
  double world_mip_q_max = -1.0e30;
  std::uint64_t world_mip_lod_vertices = 0;
  std::uint64_t cache_hits = 0;        // decodes that shared an already decoded Format G payload key
  std::uint64_t items_textured = 0;
  std::uint64_t items_untextured = 0;
  std::uint64_t items_texgen_deferred = 0;  // body/paint: its ST is texgen ST, not the model UV (pre-reflection mode)
  std::uint64_t items_reflected = 0;        // body/paint items bound as their environment-map reflection pass
  std::uint64_t items_reflection_no_state = 0;  // body/paint items with no usable tapped reflection record
  std::uint64_t reflection_fog_missing = 0;     // reflection records whose vertices carried no fog value
  std::uint64_t items_no_texture = 0;       // the item names no texture record
  std::uint64_t items_no_uv = 0;            // the item carries no model UV channel
  std::uint64_t items_decode_refused = 0;   // the texture record was refused by the decoder
  std::uint64_t items_program_unknown = 0;  // the item's VU1 program is not measured (it is still sampled)
  std::uint64_t tap_items_paired = 0;       // items that received a tapped state snapshot
  std::uint64_t tap_items_defaulted = 0;    // items with no matching tapped vertex record
  std::uint64_t tap_items_clip_unpaired = 0;  // world items marked clipped by an unpaired small record (no Q match)
  std::uint64_t tap_items_uv_unverified = 0;  // world items with no exact-UV record: state taken from the pass journal
  std::uint64_t tap_items_ambiguous = 0;    // pairings with more than one candidate vertex record
  std::uint64_t tap_items_paired_moved = 0;  // car items paired with their previous key across a texture re-pack
  std::uint64_t tap_items_pair_key_fallback = 0;  // re-pack items whose stream matched only the other key
  std::uint64_t tap_items_pair_exact_tex0 = 0;    // car items moved past an earlier key match to the exact-TEX0 stream
  std::uint64_t car_passthrough_emitted = 0;      // car 0x0080 pass-through items given their stream's emitted RGBA
  std::uint64_t car_unlit_emitted = 0;            // car items of an unmodelled lighting program given the emitted RGBA
  std::uint64_t tap_records = 0;            // tap records walked
  std::uint64_t tap_state_writes = 0;       // A+D writes applied to the tracked state
  // TASK-090 track textures: the world passes (sky/far-underlay/course) bind the GS state the tap measured, not the
  // 40-byte record. These count the decode source and the record-vs-tap differences over those items.
  std::uint64_t world_state_decoded = 0;      // world items decoded from the tapped TEX0/TEX1/CLAMP(/TEX2) state
  std::uint64_t world_state_refused = 0;      // world items whose tapped state the decoder refused (counted, untextured)
  std::uint64_t world_record_fallback = 0;    // world items with no tapped state: decoded from the 40-byte record
  std::uint64_t world_state_palette_tex2 = 0; // state decodes whose palette bank came from the TEX2 load (CLD = 0)
  // The texture-state pairing counts. The world selection's per-item state keeps the measured global UV pairing; the
  // texture state uses the same UV rule, but when several streams tie on the best UV residual (repeated quad UVs are
  // common on the course) it prefers the tied stream whose TEX0 matches the item's record, because a tie carries no
  // other measured signal. A tie with no record-matching stream keeps the first stream and is counted.
  // TASK-090 live world: the pass journal supplies the world items' TEST/ALPHA/FRAME/ZBUF/XYOFFSET/FOGCOL when no tap
  // is recorded (GT4_COREGS3=present), and their pixels come from the live per-job store (no .gt4vram file).
  std::uint64_t world_pass_journal_state = 0;  // world items whose state came from the K7 pass journal
  std::uint64_t world_live_job = 0;            // world items decoded against their own job's live record
  std::uint64_t world_live_job_missing = 0;    // world items with no live record for their packet address
  std::uint64_t world_texture_pair_tiebreak = 0;  // texture state from a tied stream that matched the item's record
  std::uint64_t world_pair_no_uv_job = 0;           // UV-less world items paired by their own job and vertex count
  std::uint64_t world_pair_no_uv_job_ambiguous = 0; // ... where every such stream was already taken (one reused)
  std::uint64_t world_pair_no_uv_textured_skipped = 0;  // ... same-sized streams of the job passed over: TME on, no record
  std::uint64_t world_texture_pair_own_job = 0;   // a UV tie narrowed to the streams of the item's own VU1 job
  std::uint64_t world_pair_tie_order = 0;         // a UV tie in the own job resolved by emission order (C0)
  std::uint64_t world_pair_tie_reused = 0;        // ... where every tied stream was already taken (the first reused)
  std::uint64_t world_pair_emitted = 0;           // items paired without a model UV (emitted attributes, C0)
  std::uint64_t world_pair_job_order = 0;         // UV-unmatched course items paired with their job's record by order
  std::uint64_t world_pair_job_order_ambiguous = 0;  // ... where more than one same-sized record of the job was free
  std::uint64_t world_texture_pair_ambiguous = 0; // a tie with no record-matching stream: the first stream was used
  std::uint64_t world_texture_pair_none = 0;      // no tapped stream: the record fallback
  // TASK-090 pass textures: the world items decode against the SLM image captured at their own pass begin (sky, far
  // underlay, course). `world_pass_slm_images` is the number of pass images the caller supplied, `world_pass_slm` the
  // items bound against one, `world_pass_slm_missing` the world items whose pass had no image (they decode against the
  // default frame-end image, the counted fallback).
  std::uint64_t world_pass_slm_images = 0;
  std::uint64_t world_pass_slm = 0;
  std::uint64_t world_pass_slm_missing = 0;
  // TASK-090 pass textures: the per-draw overlay (takes precedence over the pass image).
  std::uint64_t world_draw_slm_records = 0;   // draw records the caller supplied for this frame
  std::uint64_t world_draw_slm_draws = 0;     // captured draws with an overlay that was applied
  std::uint64_t world_draw_slm = 0;           // items bound against their own draw's overlay
  std::uint64_t world_draw_slm_refused = 0;   // draw records whose windows could not be applied
  std::uint64_t world_job_slm_records = 0;    // job records the caller supplied for this frame
  std::uint64_t world_job_slm = 0;            // items bound against their own job's overlay
  std::uint64_t world_job_slm_refused = 0;    // job records whose windows could not be applied
  std::uint64_t world_tap_tex0_differs = 0;   // tapped TEX0 differs from the record's (CLD ignored)
  std::uint64_t world_tap_tex0_tbp_differs = 0;      // the texture page (TBP0) differs
  std::uint64_t world_tap_tex0_format_differs = 0;   // PSM/TBW/TW/TH/TCC/TFX differ
  std::uint64_t world_tap_tex0_palette_differs = 0;  // CBP/CPSM/CSM/CSA differ
  std::uint64_t world_tap_tex1_differs = 0;          // the tapped TEX1 register differs from the record's
  std::uint64_t world_tap_clamp_differs = 0;         // the tapped CLAMP register differs from the record's
  std::uint64_t world_tap_diff_ambiguous = 0;        // a differing item whose UV pairing had more than one candidate
  std::uint64_t world_tap_record_absent = 0;  // a tapped state names a texture with no capture record (external cursor)
  std::vector<std::string> state_refusals;    // the first few tapped-state refusals, in words (bounded)
};

// TASK-090 pass textures: the SLM image captured at each pass begin of one frame (the `.gt4vram` version 2 records of
// kind kRecordPassBegin whose `vblank` is the frame's own). An entry may be null: the pass had no record, and its items
// fall back to the table's default (frame-end) image with a counter.
struct PassSlmImages {
  const SlmImage *images[kPassCount] = {};
};

// TASK-090 pass textures: one per-draw texture-window record per captured draw (kind kRecordDrawTexture, the draw's
// own VBlank). The table patches a draw's windows over the default frame-end image before it decodes that draw's items,
// so an item samples the pixels its own draw sampled. The records stay owned by the caller.
struct DrawTextureImages {
  const std::map<std::uint32_t, const VramRecord *> *records = nullptr;  // CapturedDraw::sequence -> record
};

// TASK-090 pass textures: the per-VU1-job texture-window records of one frame (kind kRecordJobTexture). The tap's source
// records give each item's packet address its job, so an item decodes against the pixels its own job sampled: the record
// is copied on the GS worker right before the job executes, after its uploads and before its drawing. This takes
// precedence over every other image.
struct JobTextureImages {
  const std::map<std::uint32_t, const VramRecord *> *records = nullptr;  // job id (low 32 bits) -> record
};

// TASK-090 speed work (L5-COREGS3.md at git 1fbd6bf5): decoded textures kept across frames. The key is every input of the
// decode: the kind (tapped state or 40-byte record), the sampling and mip register words, the decode options, the
// record bytes' hash and the content hash of the image the decode reads (the frame's base image and the item's job
// windows over it). A decode is a pure function of those inputs, so a hit returns what a fresh decode would. Owned by
// the caller (the live present keeps one per table); the offline tools pass none and decode every frame as before.
// TASK-090 C0: the car pairing's memory across frames. A car item is paired with a GS stream by its record's TBP0/PSM;
// when the game re-packs car textures in GS memory, the record names the new address a few VBlanks before the paired
// streams (two VBlanks old at 30 fps) draw from it, and the new address can hold another texture in those streams (a
// swap), and two re-packs can follow each other before the streams catch up (VBlanks 4489 and 4490). Each record keeps
// its last keys with the frame VBlank each one appeared at; a stream emitted at VBlank v carries the newest key that
// appeared before v (the oldest one kept when none did). Keyed by the texture
// record's guest address (one per car instance, rewritten in place by a re-pack; the item address is shared by every
// car of a model); a key is TBP0 | PSM << 16.
struct CarPairMemory {
  static constexpr std::size_t kHistory = 4;
  struct Entry {
    std::uint32_t keys[kHistory] = {};       // newest first
    std::uint64_t since[kHistory] = {};      // the frame VBlank each key appeared at
    std::uint32_t count = 0;
    // The key a stream emitted at `stream_vblank` carries.
    std::uint32_t key_for(std::uint64_t stream_vblank) const noexcept {
      for (std::uint32_t slot = 0; slot < count; ++slot)
        if (since[slot] < stream_vblank) return keys[slot];
      return keys[count - 1];
    }
    void note(std::uint32_t key, std::uint64_t vblank) noexcept {
      if (count != 0 && keys[0] == key) return;
      for (std::size_t slot = kHistory - 1; slot > 0; --slot) {
        keys[slot] = keys[slot - 1];
        since[slot] = since[slot - 1];
      }
      keys[0] = key;
      since[0] = vblank;
      if (count < kHistory) ++count;
    }
  };
  std::unordered_map<std::uint32_t, Entry> items;
};

struct TextureDecodeCache {
  struct Key {
    std::uint32_t kind = 0;   // 0 tapped state, 1 the 40-byte record
    std::uint32_t flags = 0;  // decode options: bit 0 level-0 fallback, bit 1 mip levels, bit 2 mip registers known
    std::uint64_t tex0 = 0, tex1 = 0, clamp = 0, tex2 = 0, miptbp1 = 0, miptbp2 = 0;
    std::uint64_t record_hash = 0;  // the 40-byte record (kind 1)
    std::uint64_t image_hash = 0;
    bool operator==(const Key &) const = default;
  };
  struct KeyHash {
    std::size_t operator()(const Key &key) const noexcept;
  };
  struct Entry {
    std::shared_ptr<const DecodedTexture> decoded;  // null: the decode refused
    std::string refusal;                           // the refusal's words (for the counted reasons)
    std::uint64_t last_frame = 0;
  };
  std::unordered_map<Key, Entry, KeyHash> entries;
  std::uint64_t frame = 0;
  std::uint64_t hits = 0, misses = 0, evicted = 0;
  std::uint64_t max_age_frames = 120;  // an entry unused this long is dropped
  std::size_t max_entries = 16384;
  // Starts a frame: drops entries not used within max_age_frames (and the oldest when over max_entries).
  void begin_frame();
};

// TASK-090 speed work: parsed tapped GIF records kept across frames, keyed by the record's emission sequence (unique
// in a run; TapFileRecord::sequence). A stored record never changes, so its parse is reused while it stays in the live
// store's window. Owned by the caller; only records with a payload pointer and a sequence use it.
// TASK-090 speed work: one per half of a build (the car and world lanes run on two threads; a shared, locked cache
// measured slower: lock waits and erasing the ordered entries). A lookup hands out the shared parse, so dropping an
// entry never frees one in use.
struct GifParseCache {
  struct Entry {
    std::shared_ptr<const GifPacket> packet;
    std::uint64_t last_frame = 0;
  };
  void begin_frame();
  // The parse of a stored record (`payload`, `bytes`), parsed and kept on the first request.
  std::shared_ptr<const GifPacket> lookup(std::uint64_t sequence, const std::uint8_t *payload, std::size_t bytes);
  // The store drops records oldest first and a snapshot lists every stored record in sequence order, so a sequence
  // below the snapshot's first can never be asked for again: dropping them is a pop from the front of the insertion
  // order, not a scan (a scan of the ~33,000 live entries cost ~5 ms per frame).
  void forget_before(std::uint64_t sequence);
  std::size_t size() const noexcept { return entries_.size(); }
  std::uint64_t hits = 0, misses = 0;

 private:
  std::unordered_map<std::uint64_t, Entry> entries_;
  std::deque<std::uint64_t> order_;  // the cached sequences in insertion order (ascending: snapshots are in order)
  std::uint64_t frame_ = 0;
};

struct TextureFrameOptions {
  bool use_tap = false;       // false: every item keeps the measured default state and the counters say so
  bool texture_body = false;  // diagnostic only: let body/paint items through with the model UV (not the milestone)
  // TASK-090 pass textures: when set, a world-pass item (sky/far underlay/course) decodes its pixels from its own pass's
  // image instead of the frame-end default. Null keeps every item on the default image (the version 1 behaviour).
  const PassSlmImages *pass_slms = nullptr;
  // TASK-090 pass textures: when set, an item whose draw has a captured texture-window record decodes against the
  // frame-end image patched with that draw's windows, which takes precedence over the pass image. Null keeps the
  // pass-image behaviour.
  const DrawTextureImages *draw_textures = nullptr;
  // TASK-090 pass textures: the per-job records. They take precedence over the draw record and the pass image; an item
  // with no job record falls back to the draw record, then to its pass image, then to the default image.
  const JobTextureImages *job_textures = nullptr;
  // TASK-090 live world: packet guest address -> the texture record of the VU1 job the item's packet was posted as,
  // captured live on the GS worker before the job executed (coregs3_live_world.hpp). Takes precedence over
  // `job_textures` and the draw/pass images; null keeps the offline path exactly as it was.
  const std::map<std::uint32_t, const VramRecord *> *live_job_textures = nullptr;
  // TASK-090 reflection milestone: bind each body/paint item as its measured environment-map reflection pass (the
  // pinned texgen S,T instead of the model UV), carrying the tapped PRIM 0x7C state and per-vertex fog. False keeps
  // the pre-reflection deferral (the body items stay on the lit colour).
  bool reflections = false;
  // TASK-090 track M1: the world path. The per-item vertex count is the TOPS 0xC0 descriptor count (the tool has already
  // filtered the draws/items), V2-8 and the continuation UV arrays are accepted, and a record with TEX1.MXL > 0 is
  // decoded at level 0 with a counted fallback. False keeps the car pass's measured rule exactly.
  bool world_channels = false;
  // TASK-090 texture mip: decode levels 1..MXL and attach the explicit per-vertex LOD. The world tool enables it by
  // default (the recaptured sidecar carries the road's chain); a caller that leaves it false keeps the counted level-0
  // fallback, so the pre-recapture behaviour stays available without a code path change.
  bool world_mip = false;
  // TASK-090 speed work (L5-COREGS3.md at git 1fbd6bf5): one bit per PassId (bit `pass`). A draw whose pass bit is clear keeps
  // empty default bindings and is not scanned, paired or decoded. The live present builds one table for the car pass
  // and one for the world passes and reads each only for its own draws; the default (every pass) keeps every offline
  // tool exactly as it was.
  std::uint32_t pass_mask = 0xFFFFFFFFu;
  // TASK-090 speed work: the cross-frame decode cache (see TextureDecodeCache). Used only when every image of the build
  // has a known content (no pass images, no per-draw or per-job sidecar images); null decodes every texture.
  TextureDecodeCache *decode_cache = nullptr;
  // TASK-090 speed work: key the decode cache on the blocks each texture can read (texture_footprint_hash) instead of
  // the whole image, so a texture hits across frames while unrelated GS memory (render targets) changes. Off keeps the
  // whole-image key (the A/B, GT4_COREGS3_DECODE_KEY=image in the live present).
  bool decode_footprint_keys = false;
  // TASK-090 speed work: compute the Format G/P content keys on a decode (TextureDecodeOptions::content_keys). The live
  // present turns them off: it never names a texture-pack file and shares payloads by the decoded pixels.
  bool decode_content_keys = true;
  // TASK-090 speed work: the parse cache (see GifParseCache); null parses every record.
  GifParseCache *parse_cache = nullptr;
  // TASK-090 C0: the car pairing's memory across texture re-packs (see CarPairMemory); null pairs by the record only.
  CarPairMemory *car_pair_memory = nullptr;
  // TASK-090 rear window: among the car streams that match an item's key (vertex count, TBP0, PSM), prefer the one whose
  // whole sampling TEX0 equals the record's (a second pass over the same geometry differs only in its palette). False
  // keeps the first key match (A/B switch GT4_COREGS3_CAR_PAIR_EXACT=0).
  bool car_pair_exact_tex0 = true;
  // TASK-090 C0 (L5-COREGS3.md at git 1fbd6bf5): the live store's job records by full job id. A paired item decodes against
  // the snapshot of the job that emitted its paired stream (the GS memory at the moment that job drew it); without this
  // map the offline per-job sidecar records (`job_textures`, by the job's low 32 bits) serve the same purpose.
  const std::map<std::uint64_t, const VramRecord *> *live_job_records_by_job = nullptr;
};

// Builds the table for `frame` from the decoded sidecar image `slm` and (when options.use_tap) the tap file. `tap_data`
// and `tap_records` come from read_tap_file; both may be empty. Returns false only when the frame itself cannot be
// walked (a shape packet does not decode); per-item refusals are counted, not fatal.
bool build_frame_texture_table(const FrameSnapshot &frame, const SlmImage &slm, const std::uint8_t *tap_data,
                               const std::vector<TapFileRecord> &tap_records, const TextureFrameOptions &options,
                               FrameTextureTable &table, TextureFrameCounters &counters, std::string &error);

// TASK-090 (350z rear window, L5-COREGS3.md at git 1fbd6bf5): a car item running the 0x0080 pass-through program does not
// emit its own uploaded V4-8 colour: the VU1 emitted colours an earlier lit item left in VU memory (Confirmed on the
// tap: the 350z hatch glass, own white 255 against emitted 49..64; which earlier item depends on the VU1 output buffers,
// 1 to 9 item runs back in the measured frames). With the switch on (default) such an item's binding carries the RGBA of
// its paired stream (TextureBinding::vertex_rgba), which the live car path draws. GT4_COREGS3_CAR_EMITTED_PASSTHROUGH=0
// keeps the decoded colour, the behaviour before this fix. One process-wide setting.
void set_car_passthrough_emitted_colour(bool enabled) noexcept;
bool car_passthrough_emitted_colour() noexcept;
// TASK-090 (Audi S4 white wheels and mirrors, L5-COREGS3.md at git 1fbd6bf5): a car item whose VU1 program has no lighting
// model (light_program_of_item == none: the S4's wheel program 0x0960 and trim program 0x0748, both lit on the VU1)
// takes its paired stream's emitted RGBA too, as the world's unmodelled programs do; without it the item kept its decoded
// colour (white, alpha 255). GT4_COREGS3_CAR_EMITTED_UNLIT=0 keeps the decoded colour. One process-wide setting.
void set_car_unlit_emitted_colour(bool enabled) noexcept;
bool car_unlit_emitted_colour() noexcept;
// TASK-090 (pace car hood camera, L5-COREGS3.md at git 1fbd6bf5): a car item's binding carries its paired stream's per-vertex
// ADC flags (TextureBinding::vertex_adc), and the live car path leaves out a triangle the VU1 kicked with ADC when the
// GS could not have drawn it (a corner behind the eye or outside the GS coordinate window). From the hood camera the
// car's own body wraps around the eye; the VU1 drops those triangles whole, while the GPU clips and draws their visible
// part (a grey slab across the road). GT4_COREGS3_CAR_ADC=0 draws
// them, the behaviour before this fix. One process-wide setting.
void set_car_adc_cull(bool enabled) noexcept;
bool car_adc_cull() noexcept;
// TASK-090 vanishing buildings (cdzur_ttbug.rec): a world item also counts as clipped by the VU1
// (TextureBinding::near_clip_pieces) when its job sent a small record (3 to 8 vertices) with the item's TBP0 and PSM that
// no item paired with, whatever its Q: pieces cut by a side plane of a non-race camera lie outside the near-plane Q
// window. GT4_COREGS3_NEAR_PIECES=0 keeps the Q window alone. One process-wide setting.
void set_clip_pieces_unpaired(bool enabled) noexcept;
bool clip_pieces_unpaired() noexcept;

}  // namespace gt4::coregs3
