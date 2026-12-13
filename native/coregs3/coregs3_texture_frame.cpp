// TASK-090 CoreGS 3.0: the per-frame texture table. See coregs3_texture_frame.hpp.
#include "coregs3_texture_frame.hpp"

#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "coregs3_gif.hpp"
#include "coregs3_lighting.hpp"
#include "coregs3_shape.hpp"
#include "coregs3_tap.hpp"
#include "coregs3_vram.hpp"
#include "hw_gs_lod.hpp"
#include "hw_gs_registers.hpp"

namespace gt4::coregs3 {
namespace {

// The tracked GS state of the tap walk. `SampleState` carries the per-field "known" flags; TEX0 is kept separately
// because it is the pairing key, not a pixel state.
struct TrackedState {
  SampleState state;
  // TASK-090 track textures: the actual texture registers the VU1 emitted, for the world passes' state binding.
  TextureState texture;
};

// One tapped vertex record of a job that also carries the frame's draws.
struct TapStream {
  std::uint64_t job = 0;  // TASK-090 C0: the VU1 job that emitted the record (its GS memory snapshot is the item's)
  std::uint64_t vblank = 0;  // the VBlank the tap recorded the record at (the car pairing's re-pack rule)
  std::uint32_t vertices = 0;
  bool tex0_known = false;  // the car pairing key: the last TEX0 write's TBP0/PSM
  std::uint32_t tbp0 = 0;
  std::uint32_t psm = 0;
  SampleState state;
  // TASK-090 track textures: the full TEX0/TEX1/CLAMP/TEX2 state in force at the record's first vertex.
  TextureState texture;
  // The per-vertex fog values of the tapped record (0..255), one per vertex, in emission order. Empty when no vertex
  // of the record carried a fog value; the reflection pass then draws with fog 255 (no fog) and counts the fallback.
  std::vector<std::uint8_t> fog;
  // TASK-090 track M1: the tapped S/Q,T/Q of each vertex (the model UV the VU1 emitted), used to pair the item with the
  // exact record by the measured UV equality. `valid` is 0 for a vertex the record emitted without STQ.
  struct Stq {
    float u = 0.0f;
    float v = 0.0f;
    float q = 1.0f;  // the tapped STQ Q (TASK-090 texture mip: the explicit LOD formula's input)
    std::uint8_t valid = 0;
  };
  std::vector<Stq> stq;
  // TASK-090 C0: each vertex's XYZ ADC flag (1: the VU1 emitted it without a drawing kick, so the triangle it closes is
  // not drawn: a culled back face, or a triangle the VU1 clipped and re-emitted elsewhere), in emission order.
  std::vector<std::uint8_t> adc;
  // TASK-090 C0: each vertex's emitted RGBAQ colour (R | G << 8 | B << 16 | A << 24, 0x80 = 1.0), in emission order;
  // empty when no vertex of the record carried one. The VU1's lit result, for programs whose lighting is not modelled.
  std::vector<std::uint32_t> rgba;
};

// Adds the wall time of its scope to a counter (TASK-090 speed work; reporting only).
class SectionTimer {
 public:
  explicit SectionTimer(std::uint64_t &total) : total_(total), start_(std::chrono::steady_clock::now()) {}
  ~SectionTimer() {
    total_ += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start_).count());
  }
  SectionTimer(const SectionTimer &) = delete;
  SectionTimer &operator=(const SectionTimer &) = delete;

 private:
  std::uint64_t &total_;
  std::chrono::steady_clock::time_point start_;
};

// TASK-090 Seoul buildings: GT4_COREGS3_WORLD_JOB_ORDER_PAIR=0 turns the job-order pairing of UV-unmatched course
// items off (the A/B; see its use below).
bool world_job_order_pairing() {
  static const bool enabled = [] {
    const char *text = std::getenv("GT4_COREGS3_WORLD_JOB_ORDER_PAIR");
    return text == nullptr || std::strcmp(text, "0") != 0;
  }();
  return enabled;
}

// TASK-090 Fuji sky: GT4_COREGS3_UNTEXTURED_PAIR_TME_OFF=0 lets a UV-less item without a texture record pair with any
// same-sized stream of its job again, textured or not (the A/B; see its use below).
bool untextured_pair_needs_tme_off() {
  static const bool enabled = [] {
    const char *text = std::getenv("GT4_COREGS3_UNTEXTURED_PAIR_TME_OFF");
    return text == nullptr || std::strcmp(text, "0") != 0;
  }();
  return enabled;
}

std::uint32_t bits(std::uint64_t value, unsigned low, unsigned high) {
  const std::uint64_t mask = high - low == 63 ? ~0ull : ((1ull << (high - low + 1)) - 1ull);
  return static_cast<std::uint32_t>((value >> low) & mask);
}

void apply_register(TrackedState &tracked, const GifRegisterWrite &write, TextureFrameCounters *counters) {
  if (counters != nullptr) counters->tap_state_writes += 1;
  switch (write.address) {
    case 0x06u:  // TEX0_1
    case 0x07u:  // TEX0_2
      tracked.texture.tex0 = write.data;
      tracked.texture.tex0_known = true;
      break;
    case 0x08u:  // CLAMP_1
    case 0x09u:  // CLAMP_2
      tracked.texture.clamp = write.data;
      tracked.texture.clamp_known = true;
      break;
    case 0x14u:  // TEX1_1
    case 0x15u:  // TEX1_2
      tracked.texture.tex1 = write.data;
      tracked.texture.tex1_known = true;
      break;
    case 0x16u:  // TEX2_1
    case 0x17u:  // TEX2_2
      tracked.texture.tex2 = write.data;
      tracked.texture.tex2_known = true;
      break;
    case 0x34u:  // MIPTBP1_1
    case 0x35u:  // MIPTBP1_2
      tracked.texture.miptbp1 = write.data;
      tracked.texture.miptbp1_known = true;
      break;
    case 0x36u:  // MIPTBP2_1
    case 0x37u:  // MIPTBP2_2
      tracked.texture.miptbp2 = write.data;
      tracked.texture.miptbp2_known = true;
      break;
    case 0x42u:  // ALPHA_1
    case 0x43u:  // ALPHA_2
      tracked.state.alpha = write.data;
      tracked.state.alpha_known = true;
      break;
    case 0x47u:  // TEST_1
    case 0x48u:  // TEST_2
      tracked.state.test = write.data;
      tracked.state.test_known = true;
      break;
    case 0x4Cu:  // FRAME_1
    case 0x4Du:  // FRAME_2
      tracked.state.fbmsk = frame_fbmsk(write.data);
      tracked.state.frame_known = true;
      break;
    case 0x4Eu:  // ZBUF_1
    case 0x4Fu:  // ZBUF_2
      tracked.state.zmsk = zbuf_zmsk(write.data);
      tracked.state.zbuf_known = true;
      break;
    case 0x22u:  // SCANMSK
      tracked.state.scanmsk = static_cast<std::uint32_t>(write.data & 3u);
      break;
    case 0x3Du:  // FOGCOL
      tracked.state.fog_colour = static_cast<std::uint32_t>(write.data & 0xFFFFFFu);
      break;
    case 0x18u:  // XYOFFSET_1
    case 0x19u:  // XYOFFSET_2
      tracked.state.xyoffset = write.data;
      tracked.state.xyoffset_known = true;
      break;
    default: break;
  }
}

// One decoded record, reused by the items that name it.
struct RecordTexture {
  bool decoded = false;
  const SampledTexture *sampler = nullptr;  // the record's own sampling state (shared by its items)
};

// TASK-090 track M1: the course pass's journal state, for an item whose exact tapped vertex record could not be paired.
// The K7 marker captures the PGL GS shadow at the pass begin; TEST/ALPHA/XYOFFSET/FOGCOL are the measured pass state
// (the journal's TEST/XYOFFSET match the tap wherever the pass's first draw does not rewrite them). The PRIM is not in
// the journal, so the measured default (0x3C, the majority course tag) is kept and the item is counted as pass-defaulted.
SampleState world_pass_default_state(const FrameSnapshot &frame, std::uint32_t pass) {
  SampleState state = measured_sample_state();
  for (const CapturedPassState &entry : frame.pass_states) {
    if (entry.pass != pass) continue;
    state.from_tap = true;
    state.world_pass_default = true;
    state.test = entry.test & 0xFFFFFFFFu;
    state.test_known = true;
    state.alpha = entry.alpha & 0xFFFFFFFFu;
    state.alpha_known = true;
    state.xyoffset = entry.xyoffset;
    state.xyoffset_known = true;
    state.fog_colour = static_cast<std::uint32_t>(entry.fogcol & 0xFFFFFFu);
    return state;
  }
  return state;
}

}  // namespace

std::size_t TextureDecodeCache::KeyHash::operator()(const Key &key) const noexcept {
  return static_cast<std::size_t>(content_hash64(&key, sizeof key, 0x4B4559));
}

void GifParseCache::begin_frame() { ++frame_; }

std::shared_ptr<const GifPacket> GifParseCache::lookup(std::uint64_t sequence, const std::uint8_t *payload,
                                                       std::size_t bytes) {
  auto found = entries_.find(sequence);
  if (found == entries_.end()) {
    found = entries_.emplace(sequence, Entry{std::make_shared<const GifPacket>(parse_gif(payload, bytes)), 0}).first;
    order_.push_back(sequence);
    misses += 1;
  } else {
    hits += 1;
  }
  found->second.last_frame = frame_;
  return found->second.packet;
}

void GifParseCache::forget_before(std::uint64_t sequence) {
  while (!order_.empty() && order_.front() < sequence) {
    entries_.erase(order_.front());
    order_.pop_front();
  }
}

void TextureDecodeCache::begin_frame() {
  ++frame;
  for (auto it = entries.begin(); it != entries.end();) {
    if (frame - it->second.last_frame > max_age_frames) {
      it = entries.erase(it);
      ++evicted;
    } else {
      ++it;
    }
  }
  if (entries.size() <= max_entries) return;
  // Over the bound: drop the least recently used until it fits.
  std::vector<std::pair<std::uint64_t, Key>> ages;
  ages.reserve(entries.size());
  for (const auto &[key, entry] : entries) ages.emplace_back(entry.last_frame, key);
  std::sort(ages.begin(), ages.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  for (std::size_t index = 0; index < ages.size() && entries.size() > max_entries; ++index) {
    entries.erase(ages[index].second);
    ++evicted;
  }
}

bool build_frame_texture_table(const FrameSnapshot &frame, const SlmImage &slm, const std::uint8_t *tap_data,
                               const std::vector<TapFileRecord> &tap_records, const TextureFrameOptions &options,
                               FrameTextureTable &table, TextureFrameCounters &counters, std::string &error) {
  (void)error;
  table = FrameTextureTable{};
  counters = TextureFrameCounters{};
  // TASK-090 speed work: the cross-frame decode cache needs the content of every image a decode can read. That is the
  // caller's image (hashed here) and a live job record's windows over it (hashed when the store took them); the
  // sidecar pass/draw/job images have no hash, so a build that uses them decodes everything.
  TextureDecodeCache *decode_cache = options.decode_cache;
  if (options.pass_slms != nullptr || options.draw_textures != nullptr || options.job_textures != nullptr)
    decode_cache = nullptr;
  std::uint64_t base_hash = 0;
  if (decode_cache != nullptr && options.decode_footprint_keys) {
    base_hash = 1;  // the footprint keys read the image themselves: only "the base image is cacheable" is needed here
  } else if (decode_cache != nullptr) {
    const SectionTimer timer(counters.us_base_hash);
    base_hash = slm_image_hash(slm);
  }
  if (base_hash == 0) decode_cache = nullptr;
  FootprintMemo footprint_memo;  // this table's block hashes (the base image and the job records do not change in it)
  table.draws.resize(frame.draws.size());
  table.sequence.resize(frame.draws.size());
  for (std::size_t index = 0; index < frame.draws.size(); ++index) table.sequence[index] = frame.draws[index].sequence;

  // TASK-090 pass textures: the SLM image each pass begin was captured with. Slot 0 is the caller's default image (the
  // frame-end record); every supplied pass image gets its own slot, so a record or a tapped state decoded against one
  // image is never reused for another pass (the payload cache below is keyed by the Format G content hash as well).
  std::vector<const SlmImage *> image_slms{&slm};
  std::uint32_t pass_slot[kPassCount] = {};
  if (options.pass_slms != nullptr) {
    for (std::uint32_t pass = 0; pass < kPassCount; ++pass) {
      if (options.pass_slms->images[pass] == nullptr) continue;
      pass_slot[pass] = static_cast<std::uint32_t>(image_slms.size());
      image_slms.push_back(options.pass_slms->images[pass]);
      counters.world_pass_slm_images += 1;
    }
  }
  const auto is_world_pass = [](std::uint32_t pass) {
    // TASK-090 wet reflection: the reflection pass's 3D items bind their own VU1 job's pixels exactly like the world
    // passes (the pass samples the wet-road mask and the reflection quads from VRAM pages 0x3F28/0x3F80).
    return pass == kPassSky || pass == kPassFarUnderlay || pass == kPassCourse || pass == kPassReflection;
  };

  auto section_start = std::chrono::steady_clock::now();
  const auto section_lap = [&](std::uint64_t &total) {
    const auto now = std::chrono::steady_clock::now();
    total += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - section_start).count());
    section_start = now;
  };
  // ---- 1. The tapped vertex records of the jobs that posted this frame's item packets, with the state they ran under.
  std::vector<TapStream> streams;
  std::set<std::uint64_t> frame_jobs;
  std::map<std::uint32_t, std::vector<std::uint64_t>> address_jobs;
  std::map<std::uint32_t, std::uint32_t> job_of_address;
  // In-memory snapshots carry each record's payload address instead of a file image (TapFileRecord::payload).
  const bool records_in_memory =
      std::any_of(tap_records.begin(), tap_records.end(), [](const TapFileRecord &r) { return r.payload != nullptr; });
  if (options.use_tap && (tap_data != nullptr || records_in_memory)) {
    for (const TapFileRecord &record : tap_records)
      if (record.kind == kTapKindSource && record.vblank == frame.vblank)
        address_jobs[record.address].push_back(record.job);
    for (const CapturedDraw &draw : frame.draws)
      for (std::uint32_t index = 0; index < draw.item_count; ++index) {
        const auto found = address_jobs.find(draw.items[index].address);
        if (found == address_jobs.end()) continue;
        for (std::uint64_t job : found->second) frame_jobs.insert(job);
      }
      // TASK-090 pass textures: the job each item's packet address was posted as (the tap's source record). The first
      // source record is the job the packet belongs to; the per-job SLM record is keyed by its low 32 bits.
      for (const auto &[address, jobs] : address_jobs)
        if (!jobs.empty()) job_of_address[address] = static_cast<std::uint32_t>(jobs.front() & 0xFFFFFFFFull);
    if (options.parse_cache != nullptr) {
      // Drop the parses of records that left the store: they precede the snapshot's first record.
      for (const TapFileRecord &record : tap_records)
        if (record.kind == kTapKindGif && record.sequence != 0) {
          options.parse_cache->forget_before(record.sequence);
          break;
        }
    }
    if (!frame_jobs.empty()) {
      TrackedState tracked;
      tracked.state = measured_sample_state();
      for (const TapFileRecord &record : tap_records) {
        if (record.kind != kTapKindGif) continue;
        counters.tap_records += 1;
        const std::uint8_t *payload = record.payload != nullptr ? record.payload : tap_data + record.offset;
        std::shared_ptr<const GifPacket> parsed;
        GifPacket parsed_here;  // the uncached path (every offline tool) parses into this, as before
        const GifPacket *packet_source = &parsed_here;
        if (options.parse_cache != nullptr && record.payload != nullptr && record.sequence != 0) {
          parsed = options.parse_cache->lookup(record.sequence, payload, record.bytes);
          packet_source = parsed.get();
        } else {
          parsed_here = parse_gif(payload, record.bytes);
        }
        const GifPacket &packet = *packet_source;
        if (!packet.ok) continue;
        const bool in_frame_jobs = frame_jobs.count(record.job) != 0;
        if (in_frame_jobs && !packet.vertices.empty()) {
          // The state the record runs under is the tracked state after the A+D writes that precede its first vertex in
          // transfer order (a write after the vertices applies to the next draw). This is the same per-item state the
          // item-state study measured; the car pass's vertex-less state records are unaffected (the prefix is empty).
          TrackedState at_first = tracked;
          for (std::uint32_t index = 0;
               index < packet.ad_writes_at_first_vertex && index < packet.ad_writes.size(); ++index)
            apply_register(at_first, packet.ad_writes[index], nullptr);
          TapStream stream;
          stream.job = record.job;
          stream.vblank = record.vblank;
          stream.vertices = static_cast<std::uint32_t>(packet.vertices.size());
          stream.tex0_known = at_first.texture.tex0_known;
          stream.tbp0 = hwgs::tex0::Tbp0(at_first.texture.tex0);
          stream.psm = hwgs::tex0::Psm(at_first.texture.tex0);
          stream.state = at_first.state;
          stream.state.from_tap = true;
          stream.texture = at_first.texture;
          // The record's per-vertex fog (the GS fog lane of XYZF2). A record whose vertices carry no fog keeps an empty
          // vector so the renderer can count the fallback instead of inventing values.
          bool any_fog = false;
          stream.fog.reserve(packet.vertices.size());
          stream.stq.reserve(packet.vertices.size());
          stream.adc.reserve(packet.vertices.size());
          stream.rgba.reserve(packet.vertices.size());
          bool any_rgba = false;
          for (const GifVertex &vertex : packet.vertices) {
            if (vertex.has_fog) any_fog = true;
            stream.adc.push_back(vertex.adc ? 1u : 0u);
            if (vertex.has_rgba) any_rgba = true;
            stream.rgba.push_back(static_cast<std::uint32_t>(vertex.r) | (static_cast<std::uint32_t>(vertex.g) << 8) |
                                  (static_cast<std::uint32_t>(vertex.b) << 16) |
                                  (static_cast<std::uint32_t>(vertex.a) << 24));
            stream.fog.push_back(vertex.has_fog ? vertex.fog : 255u);
            TapStream::Stq sample;
            if (vertex.has_st && vertex.q != 0.0f) {
              sample.u = vertex.s / vertex.q;
              sample.v = vertex.t / vertex.q;
              sample.q = vertex.q;
              sample.valid = 1;
            }
            stream.stq.push_back(sample);
          }
          if (!any_rgba) stream.rgba.clear();
          if (!any_fog) {
            stream.fog.clear();
            counters.reflection_fog_missing += 1;
          }
          if (!stream.state.prim_known) {
            // PRIM is a GIFtag field as well as a register write: the GS applies the tag's PRIM for the transfer, and
            // the car pass sets PRIM only through the tag (no PRIM register write appears in the captured stream).
            stream.state.prim = !packet.tags.empty() ? packet.tags.front().prim : packet.vertices.front().prim;
            stream.state.prim_known = true;
          }
          streams.push_back(stream);
        }
        // Every A+D write applies to the tracked state for the records that follow; the snapshot above already applied
        // the prefix that precedes this record's first vertex, so the order is the GS's transfer order.
        for (const GifRegisterWrite &write : packet.ad_writes) apply_register(tracked, write, &counters);
      }
    }
  }

  section_lap(counters.us_tap_streams);
  // TASK-090 Tokyo noise: the VU1's near-plane clip pieces (a clipped triangle is sent as its own small record, after
  // the item's record) by job and texture. A piece has a clipped edge close to the camera: on the near plane, clip
  // z = 0 (the race projection's z row is 1.002 w - 2.002, so w = 1.998 and Q = 1/w = 0.50; measured Q 0.488-0.549), or
  // on a side plane just beyond it (measured Q 0.386-0.397). Tokyo R246 VBlanks 3,000-6,600: 3- to 5-vertex records.
  // An ordinary small record (a sign, a kerb quad) has no two vertices that close (Apricot Hill VBlank 6,250: none for
  // the items under the Dunlop arch).
  constexpr std::uint32_t kClipPieceVertices = 8;
  constexpr float kNearPlaneQMin = 0.30f, kNearPlaneQMax = 0.60f;
  std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> clip_pieces;
  for (const TapStream &stream : streams) {
    if (stream.vertices < 3 || stream.vertices > kClipPieceVertices || !stream.tex0_known) continue;
    int on_plane = 0;
    for (const TapStream::Stq &sample : stream.stq)
      if (sample.valid != 0 && sample.q >= kNearPlaneQMin && sample.q <= kNearPlaneQMax) ++on_plane;
    if (on_plane >= 2) clip_pieces.insert({stream.job, stream.tbp0, stream.psm});
  }
  // TASK-090 vanishing buildings (cdzur_ttbug.rec): the Q window above holds for pieces cut by the race camera's near
  // plane, but not for pieces cut only by a side plane of another projection (Côte d'Azur VBlank 1,900, the pre-race
  // camera: a building at the right edge, every triangle crossing the camera plane, its pieces at Q 0.047-0.109). After
  // the pairing below, a small record of the item's job and texture that no item paired with is taken as its clip
  // output too (clip_pieces_unpaired; GT4_COREGS3_NEAR_PIECES=0 is the A/B).
  std::vector<std::uint8_t> stream_paired(streams.size(), 0);
  struct ClipCandidate {
    std::size_t draw = 0;
    std::uint32_t item = 0;
    std::size_t stream = 0;
  };
  std::vector<ClipCandidate> clip_candidates;
  // TASK-090 speed work: the streams of each vertex count, in stream order. Pairing only ever considers streams whose
  // vertex count equals the item's, so walking this list visits exactly the candidates the full walk accepted, in the
  // same order.
  std::unordered_map<std::uint32_t, std::vector<std::size_t>> streams_by_vertices;
  for (std::size_t stream = 0; stream < streams.size(); ++stream)
    streams_by_vertices[streams[stream].vertices].push_back(stream);
  static const std::vector<std::size_t> kNoStreams;
  const auto streams_with = [&](std::uint32_t vertices) -> const std::vector<std::size_t> & {
    const auto found = streams_by_vertices.find(vertices);
    return found == streams_by_vertices.end() ? kNoStreams : found->second;
  };

  // ---- 2. Per-item channel counts and the model UV flag (the same channel rule build_mesh applies).
  std::vector<std::vector<std::uint32_t>> counts(frame.draws.size());
  std::vector<std::vector<bool>> has_uv(frame.draws.size());
  for (std::size_t draw_index = 0; draw_index < frame.draws.size(); ++draw_index) {
    const CapturedDraw &draw = frame.draws[draw_index];
    counts[draw_index].assign(draw.item_count, 0u);
    has_uv[draw_index].assign(draw.item_count, false);
    if (draw.pass >= 32 || ((options.pass_mask >> draw.pass) & 1u) == 0) continue;
    const ChannelScan scan = scan_channels(frame.packets.data(), frame.packets.size(), draw, options.world_channels);
    for (const ShapeChannel &channel : scan.channels) {
      if (channel.item >= draw.item_count) continue;
      if (!options.world_channels && channel.role == ChannelRole::positions)
        counts[draw_index][channel.item] += channel.vectors;
      if (!options.world_channels && channel.role == ChannelRole::uv) has_uv[draw_index][channel.item] = true;
    }
    if (!options.world_channels && car_position_continuations()) {
      // The car pass's position run (car_position_run, the count build_mesh draws): an item whose list continues past
      // the qword-0 UNPACK pairs with the stream of its whole list.
      for (std::uint32_t item = 0; item < draw.item_count; ++item) {
        const CapturedItem &captured = draw.items[item];
        if (captured.packet_bytes == 0 || captured.packet_offset > frame.packets.size() ||
            captured.packet_bytes > frame.packets.size() - captured.packet_offset)
          continue;
        const std::shared_ptr<const VifPacket> packet =
            decode_packet_shared(frame.packets.data() + captured.packet_offset, captured.packet_bytes);
        if (!packet->ok) continue;
        const CarPositionRun run = car_position_run(*packet);
        if (!run.continuations.empty()) counts[draw_index][item] = run.vectors;
      }
    }
    if (options.world_channels) {
      // The world path pairs the tap by the item's descriptor vertex count (the true list length) and accepts the
      // V2-8/continuation UV arrays the scan reports.
      for (std::uint32_t item = 0; item < draw.item_count; ++item) {
        if (item >= scan.items.size()) continue;
        counts[draw_index][item] = scan.items[item].descriptor_vertices;
        has_uv[draw_index][item] = scan.items[item].has_uv;
      }
    }
  }

  section_lap(counters.us_scan);
  // ---- 3. The Format G key cache (decode once per key per frame), the per-record sampling states and, for the world
  // passes, the per-tapped-state sampling states.
  std::vector<std::pair<TextureKey, std::uint32_t>> cache;  // key -> payload slot
  // TASK-090 pass textures: the record decode cache is keyed by (image id, record index). The image id is the pass
  // image's slot, or 0x40000000 | draw sequence for a per-draw overlay, whose content differs from every other image.
  std::map<std::uint64_t, RecordTexture> record_texture;
  // One entry per distinct tapped state the world passes bind: the (TEX0, TEX1, CLAMP) sampling words plus the last
  // TEX2 word when it is known, plus the SLM image slot the pixels were decoded from (two passes can bind the same
  // register words against different captured images). Two items with the same writes share one decoded sampler exactly
  // as two records with the same Format G key share one payload.
  struct StateKey {
    std::uint64_t tex0 = 0;
    std::uint64_t tex1 = 0;
    std::uint64_t clamp = 0;
    std::uint64_t tex2 = 0;
    std::uint32_t image = 0;
    std::uint64_t miptbp1 = 0;  // TASK-090 texture mip: the resolved chain words, so two images/states never share one
    std::uint64_t miptbp2 = 0;
  };
  const auto same_state = [](const StateKey &a, const StateKey &b) {
    return a.tex0 == b.tex0 && a.tex1 == b.tex1 && a.clamp == b.clamp && a.tex2 == b.tex2 && a.image == b.image &&
           a.miptbp1 == b.miptbp1 && a.miptbp2 == b.miptbp2;
  };
  std::vector<std::pair<StateKey, const SampledTexture *>> state_cache;

  // Finds or creates the payload slot of a decoded texture (the Format G content key cache).
  // TASK-090 speed work: with the decode cache the decoded texture is held by the table and read in place (it was
  // copied into `payloads` every frame); without it the pixels are copied as before.
  const auto payload_slot = [&](const std::shared_ptr<const DecodedTexture> &held) -> std::uint32_t {
    const DecodedTexture &decoded = *held;
    const TextureKey key{decoded.key.textureHash, decoded.key.paletteHash, decoded.key.width, decoded.key.height};
    for (const auto &[cached_key, cached_slot] : cache) {
      if (cached_key == key) {
        counters.cache_hits += 1;
        return cached_slot;
      }
    }
    const std::uint32_t slot = static_cast<std::uint32_t>(table.payload_data.size());
    if (decode_cache != nullptr) {
      table.held.push_back(held);
      table.payload_data.push_back(decoded.rgba.data());
    } else {
      table.payloads.push_back(decoded.rgba);
      table.payload_data.push_back(table.payloads.back().data());
    }
    cache.emplace_back(key, slot);
    return slot;
  };

  // Builds the sampler the renderer reads from a decoded texture. The level-0 mip and filter fallbacks are the world
  // path's declared substitution; the car path keeps its measured refusal.
  const auto make_sampler = [&](const DecodedTexture &decoded, std::uint32_t slot, bool from_state,
                                const TextureState *state) {
    SampledTexture sampler;
    sampler.psm = decoded.record.psm;
    sampler.tw = decoded.record.tw;
    sampler.th = decoded.record.th;
    sampler.tcc = decoded.record.tcc;
    sampler.tfx = decoded.record.tfx;
    // TASK-090 texture mip: a complete chain keeps the record's MXL and real MMAG/MMIN; without one the sampler keeps
    // the level-0 fallback (MXL stored as 0 so the level-0 subset accepts it) and the fact is counted.
    sampler.mip_ready = !decoded.mip_levels.empty();
    sampler.mxl = sampler.mip_ready ? decoded.record.mxl : 0u;
    sampler.miptbp1 = decoded.miptbp1;
    sampler.miptbp2 = decoded.miptbp2;
    sampler.miptbp_from_state = decoded.miptbp_from_state;
    sampler.mip_levels.resize(decoded.mip_levels.size());
    for (std::size_t level = 0; level < decoded.mip_levels.size(); ++level) {
      const DecodedTexture::MipLevel &source = decoded.mip_levels[level];
      SampledTexture::MipLevel &destination = sampler.mip_levels[level];
      destination.level = source.level;
      destination.width = source.width;
      destination.height = source.height;
      destination.rgba = source.rgba;
    }
    sampler.level0_mip_fallback = decoded.level0_mip_fallback;
    sampler.lcm = decoded.record.lcm;
    sampler.lod_l = 0;
    sampler.lod_k_raw = 0;
    sampler.mmag = decoded.record.mmag;
    sampler.mmin = decoded.record.mmin;
    if (decoded.level0_mip_fallback) {
      // The declared level-0 fallback: the record asks for mips (MMIN 2, mip nearest) but only level 0 is decoded, so the
      // GS's minification filter at level 0 is its low bit (0 = nearest) and the magnification filter is replaced by the
      // same nearest form. The mixed MMAG/MMIN pair the car sampler refuses is therefore not passed on.
      sampler.mmag = sampler.mmin = decoded.record.mmin & 1u;
    } else if (!sampler.mip_ready && options.world_channels && decoded.record.mmin > 1u &&
               decoded.record.mmag != decoded.record.mmin) {
      // The world path's level-0 filter fallback: the record asks for a mip filter (MMIN 2/3) but only level 0 is
      // decoded here, so the GS's level-0 minification filter is MMIN's low bit (2 -> nearest, 3 -> linear) and the
      // magnification filter is set to the same form. Counted; the car path keeps its measured refusal.
      sampler.mmag = sampler.mmin = decoded.record.mmin & 1u;
      counters.records_filter_fallback += 1;
    }
    if (sampler.mip_ready) {
      const hwgs::lod::Tex1Fields fields = hwgs::lod::decode_tex1(decoded.record.tex1);
      sampler.lcm = fields.lcm ? 1u : 0u;
      sampler.lod_l = fields.l;
      sampler.lod_k_raw = fields.k_raw;
    }
    sampler.tbp0 = decoded.record.tbp0;
    sampler.wms = decoded.record.wms;
    sampler.wmt = decoded.record.wmt;
    sampler.minu = decoded.record.minu;
    sampler.maxu = decoded.record.maxu;
    sampler.minv = decoded.record.minv;
    sampler.maxv = decoded.record.maxv;
    sampler.width = decoded.width;
    sampler.height = decoded.height;
    sampler.x0 = decoded.x0;
    sampler.y0 = decoded.y0;
    sampler.cache_slot = slot;
    sampler.rgba = table.payload_data[slot];
    sampler.content_texture_hash = decoded.key.textureHash;
    sampler.content_palette_hash = decoded.key.paletteHash;
    sampler.from_state = from_state;
    sampler.palette_via_tex2 = decoded.palette_via_tex2;
    // The register words the sampler state was decoded from: the tapped writes on the state path, the record's own
    // words on the fallback. The binding table prints them either way.
    sampler.source_tex0 = state != nullptr ? state->tex0 : decoded.record.tex0;
    sampler.source_tex1 = state != nullptr ? state->tex1 : decoded.record.tex1;
    sampler.source_clamp = state != nullptr ? state->clamp : decoded.record.clamp;
    return sampler;
  };

  // TASK-090 pass textures: the overlay image is the default image with one record's windows patched in. Only one
  // overlay is applied at a time: switching records restores the previous windows from the default first, so one
  // draw's content never leaks into another's decode.
  SlmImage working;
  bool working_ready = false;
  const VramRecord *applied_overlay = nullptr;
  const auto apply_overlay = [&](const VramRecord *overlay) -> const SlmImage * {
    if (overlay == nullptr) return nullptr;
    const SectionTimer timer(counters.us_overlay);
    if (overlay == applied_overlay) return &working;
    if (!working_ready) {
      working = slm;
      working_ready = true;
    }
    if (applied_overlay != nullptr) {
      working.covered = slm.covered;
      for (const vram::Window &window : applied_overlay->windows) {
        const std::size_t offset = static_cast<std::size_t>(window.first_block) * vram::kBlockBytes;
        std::memcpy(working.local.bytes().data() + offset, slm.local.bytes().data() + offset,
                    static_cast<std::size_t>(window.block_count) * vram::kBlockBytes);
      }
    }
    applied_overlay = nullptr;
    if (!apply_vram_record(*overlay, working, error)) {
      if (overlay->kind == vram::kRecordJobTexture)
        counters.world_job_slm_refused += 1;
      else
        counters.world_draw_slm_refused += 1;
      return nullptr;
    }
    applied_overlay = overlay;
    if (overlay->kind != vram::kRecordJobTexture) counters.world_draw_slm_draws += 1;
    return &working;
  };
  // `image` is the image to decode from, or null when the item's job windows are still to be patched in (`overlay`, the
  // cache path: patched only on a miss). `image_hash` is that image's content hash, 0 when unknown (no caching).
  const auto decode_record_untimed = [&](std::uint32_t record_index, const CapturedTexture &record, const SlmImage *image,
                                         std::uint64_t image_hash, const VramRecord *overlay,
                                         std::uint32_t image_id) -> const SampledTexture * {
    const std::uint64_t key = (static_cast<std::uint64_t>(image_id) << 32) | record_index;
    RecordTexture &entry = record_texture[key];
    if (entry.decoded) return entry.sampler;
    entry.decoded = true;
    TextureDecodeOptions decode_options;
    decode_options.level0_mip_fallback = options.world_channels;
    decode_options.decode_mip_levels = options.world_channels && options.world_mip;
    decode_options.content_keys = options.decode_content_keys;
    const bool cacheable = decode_cache != nullptr && image_hash != 0;
    TextureDecodeCache::Key cache_key;
    if (cacheable) {
      cache_key.kind = 1;
      cache_key.flags = (decode_options.level0_mip_fallback ? 1u : 0u) | (decode_options.decode_mip_levels ? 2u : 0u);
      cache_key.record_hash = content_hash64(record.bytes, sizeof record.bytes, 0x5245);
      cache_key.image_hash = image_hash;
      if (options.decode_footprint_keys) {
        // The image is the base (`image` is &slm) or the base with this item's job windows still to be patched in.
        const SectionTimer timer(counters.us_base_hash);
        TextureRecord fields;
        std::string parse_error;
        cache_key.image_hash =
            parse_texture_record(record.bytes, sizeof record.bytes, fields, parse_error)
                ? texture_footprint_hash(slm, image != nullptr ? nullptr : overlay, fields,
                                         decode_options.decode_mip_levels, 0x5245, &footprint_memo)
                : content_hash64(record.bytes, sizeof record.bytes, 0x4652);  // refused before reading memory
      }
    }
    std::shared_ptr<const DecodedTexture> held;
    if (cacheable) {
      const auto found = decode_cache->entries.find(cache_key);
      if (found != decode_cache->entries.end()) {
        found->second.last_frame = decode_cache->frame;
        decode_cache->hits += 1;
        counters.decode_cache_hits += 1;
        if (found->second.decoded == nullptr) {
          counters.records_refused += 1;
          return nullptr;
        }
        held = found->second.decoded;
      }
    }
    if (held == nullptr) {
      const SlmImage *source = image != nullptr ? image : apply_overlay(overlay);
      if (source == nullptr) {
        counters.records_refused += 1;
        return nullptr;
      }
      auto decoded = std::make_shared<DecodedTexture>();
      std::string decode_error;
      const TextureStatus status =
          decode_texture(*source, record.bytes, sizeof record.bytes, decode_options, *decoded, decode_error);
      if (cacheable) {
        TextureDecodeCache::Entry &stored = decode_cache->entries[cache_key];
        stored.decoded = status == TextureStatus::ok ? decoded : nullptr;
        stored.refusal = decode_error;
        stored.last_frame = decode_cache->frame;
        decode_cache->misses += 1;
        counters.decode_cache_misses += 1;
      }
      if (status != TextureStatus::ok) {
        counters.records_refused += 1;
        return nullptr;
      }
      counters.records_decoded += 1;
      held = std::move(decoded);
    }
    const DecodedTexture &decoded = *held;
    if (decoded.level0_mip_fallback) counters.records_level0_fallback += 1;
    if (decoded.mip_levels_missing != 0u) counters.records_mip_levels_missing += 1;
    if (!decoded.mip_levels.empty()) counters.records_mip_chains += 1;
    const std::uint32_t slot = payload_slot(held);
    table.textures.push_back(make_sampler(decoded, slot, false, nullptr));
    entry.sampler = &table.textures.back();
    return entry.sampler;
  };

  // TASK-090 track textures: decode from the tapped GS state. The payload is shared with the record path by Format G
  // key; the sampler itself is per distinct state, because the filter/wrap fields come from the registers, not the
  // record. A refusal is counted and named, never substituted with the record.
  const auto decode_state_untimed = [&](const TextureState &state, const SlmImage *image, std::uint64_t image_hash,
                                        const VramRecord *overlay, std::uint32_t image_id,
                                        const CapturedTexture *record) -> const SampledTexture * {
    // TASK-090 texture mip: the MIPTBP words. The tap wins when the VU1 stream wrote them; otherwise the item's 40-byte
    // record supplies them (the texture set's own words), counted as inherited. No source means the chain cannot be
    // proven and the level-0 fallback applies.
    std::uint64_t miptbp1 = 0, miptbp2 = 0;
    bool mip_registers_known = false;
    if (state.miptbp1_known || state.miptbp2_known) {
      miptbp1 = state.miptbp1;
      miptbp2 = state.miptbp2;
      mip_registers_known = true;
    } else if (record != nullptr) {
      TextureRecord fields;
      std::string parse_error;
      if (parse_texture_record(record->bytes, sizeof record->bytes, fields, parse_error)) {
        miptbp1 = fields.miptbp1;
        miptbp2 = fields.miptbp2;
        mip_registers_known = true;
        counters.world_mip_registers_from_record += 1;
      }
    }
    if (state.miptbp1_known || state.miptbp2_known) counters.world_mip_registers_from_tap += 1;
    const StateKey key{state.tex0, state.tex1, state.clamp, state.tex2_known ? state.tex2 : 0u, image_id,
                       miptbp1, miptbp2};
    for (const auto &[cached_key, cached_sampler] : state_cache)
      if (same_state(cached_key, key)) return cached_sampler;
    TextureDecodeOptions decode_options;
    decode_options.level0_mip_fallback = options.world_channels;
    decode_options.decode_mip_levels = options.world_channels && options.world_mip;
    decode_options.mip_registers_known = mip_registers_known;
    decode_options.mip_bp1 = miptbp1;
    decode_options.mip_bp2 = miptbp2;
    decode_options.content_keys = options.decode_content_keys;
    // The decode reads only the state's own fields (decode_texture_state): the TEX0/TEX1/CLAMP words, the MIPTBP words
    // (the tapped ones or the options') and the image. The key holds exactly those.
    const bool cacheable = decode_cache != nullptr && image_hash != 0;
    TextureDecodeCache::Key cache_key;
    if (cacheable) {
      cache_key.kind = 0;
      cache_key.flags = (decode_options.level0_mip_fallback ? 1u : 0u) | (decode_options.decode_mip_levels ? 2u : 0u) |
                        (mip_registers_known ? 4u : 0u) | (state.tex0_known ? 8u : 0u) | (state.tex1_known ? 16u : 0u) |
                        (state.clamp_known ? 32u : 0u) | (state.miptbp1_known ? 64u : 0u) |
                        (state.miptbp2_known ? 128u : 0u) | (state.tex2_known ? 256u : 0u);
      cache_key.tex0 = state.tex0;
      cache_key.tex1 = state.tex1;
      cache_key.clamp = state.clamp;
      cache_key.tex2 = state.tex2_known ? state.tex2 : 0u;
      cache_key.miptbp1 = state.miptbp1_known ? state.miptbp1 : miptbp1;
      cache_key.miptbp2 = state.miptbp2_known ? state.miptbp2 : miptbp2;
      cache_key.image_hash = image_hash;
      if (options.decode_footprint_keys) {
        const SectionTimer timer(counters.us_base_hash);
        TextureRecord fields;
        bool from_state = false;
        cache_key.image_hash =
            texture_record_from_state(state, decode_options, fields, from_state)
                ? texture_footprint_hash(slm, image != nullptr ? nullptr : overlay, fields,
                                         decode_options.decode_mip_levels, 0x5354, &footprint_memo)
                : 0x5354u;  // an incomplete state is refused before reading memory
      }
    }
    std::shared_ptr<const DecodedTexture> held;
    std::string decode_error;
    bool refused = false;
    if (cacheable) {
      const auto found = decode_cache->entries.find(cache_key);
      if (found != decode_cache->entries.end()) {
        found->second.last_frame = decode_cache->frame;
        decode_cache->hits += 1;
        counters.decode_cache_hits += 1;
        held = found->second.decoded;
        refused = held == nullptr;
        decode_error = found->second.refusal;
      }
    }
    if (held == nullptr && !refused) {
      const SlmImage *source = image != nullptr ? image : apply_overlay(overlay);
      auto decoded = std::make_shared<DecodedTexture>();
      TextureStatus status = TextureStatus::refused_record;
      if (source == nullptr) {
        decode_error = "the item's job windows could not be applied";
      } else {
        status = decode_texture_state(*source, state, decode_options, *decoded, decode_error);
      }
      if (cacheable && source != nullptr) {
        TextureDecodeCache::Entry &stored = decode_cache->entries[cache_key];
        stored.decoded = status == TextureStatus::ok ? decoded : nullptr;
        stored.refusal = decode_error;
        stored.last_frame = decode_cache->frame;
        decode_cache->misses += 1;
        counters.decode_cache_misses += 1;
      }
      if (status == TextureStatus::ok) {
        counters.records_decoded += 1;
        held = std::move(decoded);
      } else {
        refused = true;
      }
    }
    if (refused) {
      counters.world_state_refused += 1;
      if (counters.state_refusals.size() < 16) {
        char line[256];
        std::snprintf(line, sizeof line, "TEX0 %016llX TEX1 %016llX CLAMP %016llX TEX2 %016llX: %s",
                      static_cast<unsigned long long>(state.tex0), static_cast<unsigned long long>(state.tex1),
                      static_cast<unsigned long long>(state.clamp),
                      static_cast<unsigned long long>(state.tex2), decode_error.c_str());
        counters.state_refusals.push_back(line);
      }
      return nullptr;
    }
    const DecodedTexture &decoded = *held;
    if (decoded.level0_mip_fallback) counters.records_level0_fallback += 1;
    if (decoded.mip_levels_missing != 0u) counters.records_mip_levels_missing += 1;
    if (!decoded.mip_levels.empty()) counters.records_mip_chains += 1;
    if (decoded.palette_via_tex2) counters.world_state_palette_tex2 += 1;
    const std::uint32_t slot = payload_slot(held);
    table.textures.push_back(make_sampler(decoded, slot, true, &state));
    const SampledTexture *result = &table.textures.back();
    state_cache.emplace_back(key, result);
    return result;
  };
  const auto decode_record = [&](std::uint32_t record_index, const CapturedTexture &record, const SlmImage *image,
                                 std::uint64_t image_hash, const VramRecord *overlay,
                                 std::uint32_t image_id) -> const SampledTexture * {
    const SectionTimer timer(counters.us_decode);
    return decode_record_untimed(record_index, record, image, image_hash, overlay, image_id);
  };
  const auto decode_state = [&](const TextureState &state, const SlmImage *image, std::uint64_t image_hash,
                                const VramRecord *overlay, std::uint32_t image_id,
                                const CapturedTexture *record) -> const SampledTexture * {
    const SectionTimer timer(counters.us_decode);
    return decode_state_untimed(state, image, image_hash, overlay, image_id, record);
  };

  // TASK-090 C0: the image a paired item decodes from. The stream it was paired with was emitted by one VU1 job, and
  // that job's snapshot is the GS memory at the moment the item was drawn; the packet address can belong to several
  // jobs of a frame (a reused packet), and the game re-uploads texture regions between passes (High Speed Ring reloads
  // 0x3C60..0x3EA0 three times in one frame), so the address rule could pick a later job's pixels. When the stream's job
  // has a record, `image`/`hash`/`deferred`/`image_id` are replaced by it (cached, or patched in now).
  struct DecodeImage {
    const SlmImage *image = nullptr;
    std::uint64_t hash = 0;
    const VramRecord *deferred = nullptr;
    std::uint32_t image_id = 0;
  };
  const auto stream_job_image = [&](std::size_t stream, DecodeImage &target) {
    if (stream >= streams.size()) return;
    const VramRecord *record = nullptr;
    const std::uint64_t job = streams[stream].job;
    if (options.live_job_records_by_job != nullptr) {
      const auto found = options.live_job_records_by_job->find(job);
      if (found != options.live_job_records_by_job->end()) record = found->second;
    } else if (options.job_textures != nullptr && options.job_textures->records != nullptr) {
      const auto found = options.job_textures->records->find(static_cast<std::uint32_t>(job & 0xFFFFFFFFull));
      if (found != options.job_textures->records->end()) record = found->second;
    }
    if (record == nullptr || record->windows.empty()) return;
    const std::uint32_t image_id = 0x80000000u | record->label;
    if (target.image_id == image_id && (target.image != nullptr || target.deferred == record)) return;
    counters.stream_job_images += 1;
    target.image_id = image_id;
    // The live records' hash is filled lazily by the builder lanes (atomic_ref there and here).
    std::atomic_ref<std::uint64_t> stored_hash(const_cast<std::uint64_t &>(record->content_hash));
    std::uint64_t record_hash = stored_hash.load(std::memory_order_relaxed);
    if (record_hash == 0 && decode_cache != nullptr && !record->windows.empty() && !record->bytes.empty()) {
      // A live record no lane indexed yet: hash it here (the same value any other thread would store).
      record_hash = vram_record_hash(*record);
      stored_hash.store(record_hash, std::memory_order_relaxed);
    }
    if (decode_cache != nullptr && record_hash != 0) {
      const std::uint64_t parts[2] = {base_hash, record_hash};
      target.image = nullptr;
      target.deferred = record;
      target.hash = content_hash64(parts, sizeof parts, 0x4F56);
      return;
    }
    if (const SlmImage *patched = apply_overlay(record)) {
      target.image = patched;
      target.deferred = nullptr;
      target.hash = 0;
    }
  };

  // TASK-090 texture mip: the explicit per-vertex LOD of one item (chapter 01.5/03.6). It needs a complete chain and
  // the item's tapped STQ Q; a chain without Q keeps the counted level-0 fallback. The LOD is the GS formula
  // K/16 - log2|Q|*2^L (LCM = 0) or K/16 (LCM = 1), which is what the reference's CoreGS 2.0 shader samples with
  // (hw_pixel_uber.frag, sample_mipmapped); the level is that value clamped to [0, MXL], not a value relative to a
  // selected base level (the base-level rule belongs to the GPU image layout, not to the sampled LOD).
  const auto attach_mip_lod = [&](TextureBinding &binding, const TapStream *stream) {
    if (!options.world_mip || binding.texture == nullptr || !binding.texture->mip_ready) return;
    binding.mip_base_level = 0;
    if (stream == nullptr || stream->stq.empty()) {
      counters.world_mip_lod_missing += 1;
      return;
    }
    hwgs::lod::Tex1Fields fields;
    fields.lcm = binding.texture->lcm != 0;
    fields.mxl = binding.texture->mxl;
    fields.mmag_linear = binding.texture->mmag != 0;
    fields.mmin = binding.texture->mmin;
    fields.mtba = false;
    fields.l = binding.texture->lod_l;
    fields.k_raw = binding.texture->lod_k_raw;
    binding.vertex_lod.assign(stream->stq.size(), 0.0f);
    bool any = false;
    for (std::size_t index = 0; index < stream->stq.size(); ++index) {
      if (stream->stq[index].valid == 0) continue;
      const double lod =
          hwgs::lod::lod_from_q(stream->stq[index].q, fields.l, fields.k_raw, fields.lcm);
      binding.vertex_lod[index] = static_cast<float>(lod);
      counters.world_mip_lod_min = std::min(counters.world_mip_lod_min, lod);
      counters.world_mip_lod_max = std::max(counters.world_mip_lod_max, lod);
      counters.world_mip_lod_sum += lod;
      counters.world_mip_q_min = std::min(counters.world_mip_q_min, static_cast<double>(stream->stq[index].q));
      counters.world_mip_q_max = std::max(counters.world_mip_q_max, static_cast<double>(stream->stq[index].q));
      counters.world_mip_lod_vertices += 1;
      any = true;
    }
    if (!any) {
      counters.world_mip_lod_missing += 1;
      return;
    }
    counters.world_mip_lod_items += 1;
  };

  // ---- 4. Bind every item and attach its tapped state.
  // TASK-090 pass textures: a world-pass item decodes against the pixels its own VU1 job sampled, falling back to its
  // draw's K1 record, then its pass-begin image, then the frame-end default image, each step counted. Non-world items
  // (the car pass) always use the default image, exactly as before.
  // 0: the pass/default image, 1: the draw's K1 record, 2: the draw's VU1 job record.
  const auto note_world_image = [&](std::uint32_t pass_image, int overlay_kind) {
    if (overlay_kind == 2) {
      counters.world_job_slm += 1;
      return;
    }
    if (overlay_kind == 1) {
      counters.world_draw_slm += 1;
      return;
    }
    if (options.pass_slms == nullptr) return;
    if (pass_image != 0)
      counters.world_pass_slm += 1;
    else
      counters.world_pass_slm_missing += 1;
  };
  if (options.draw_textures != nullptr && options.draw_textures->records != nullptr)
    counters.world_draw_slm_records = options.draw_textures->records->size();
  if (options.job_textures != nullptr && options.job_textures->records != nullptr)
    counters.world_job_slm_records = options.job_textures->records->size();
  const auto items_start = std::chrono::steady_clock::now();
  std::set<std::size_t> no_uv_streams_taken;  // the streams UV-less world items already paired with (frame-wide)
  std::set<std::size_t> uv_tie_streams_taken;  // the streams UV-tied world items already took in their job (C0)
  std::set<std::size_t> uv_paired_streams;     // the streams world items paired with by UV equality (frame-wide)
  std::set<std::size_t> job_order_streams_taken;  // the streams taken by the job-order pairing below (frame-wide)
  for (std::size_t draw_index = 0; draw_index < frame.draws.size(); ++draw_index) {
    const CapturedDraw &draw = frame.draws[draw_index];
    const std::uint32_t draw_image =
        options.pass_slms != nullptr && is_world_pass(draw.pass) && draw.pass < kPassCount ? pass_slot[draw.pass] : 0;
    const SlmImage *draw_slm = image_slms[draw_image];
    const std::uint32_t draw_image_id = draw_image;
    std::vector<TextureBinding> &bindings = table.draws[draw_index];
    bindings.resize(draw.item_count);
    if (draw.pass >= 32 || ((options.pass_mask >> draw.pass) & 1u) == 0) {
      for (TextureBinding &binding : bindings) binding.state = measured_sample_state();
      continue;
    }
    std::size_t cursor = 0;
    // TASK-090 track M1: the last exact-UV-paired state of this draw, for the items whose own record cannot be
    // verified. The measured course items of one draw share their GS state (the per-item census: 1,226 of 1,284 items
    // carry the same TEST/ALPHA), so the neighbouring measured state is a closer default than the pass-begin journal.
    SampleState last_course_state;
    bool have_last_course_state = false;
    for (std::uint32_t index = 0; index < draw.item_count; ++index) {
      const CapturedItem &item = draw.items[index];
      TextureBinding &binding = bindings[index];
      binding.state = measured_sample_state();
      binding.texture_record = item.texture_record;
      counters.items_visited += 1;
      // TASK-090 pass textures: the item's own VU1 job record first (the content its draw sampled), then its draw's K1
      // record (evidence; it predates the frame's uploads), then the pass image and the default.
      const VramRecord *item_overlay = nullptr;
      // TASK-090 live world: the item's own job's pixels, captured in memory before the job executed. The address is the
      // key the live store links at job post time; a missing record is counted and falls through to the offline chain.
      const bool live_world_item = is_world_pass(draw.pass) && options.live_job_textures != nullptr;
      if (live_world_item) {
        const auto found = options.live_job_textures->find(item.address);
        if (found != options.live_job_textures->end()) {
          item_overlay = found->second;
          counters.world_live_job += 1;
        } else {
          counters.world_live_job_missing += 1;
        }
      }
      if (item_overlay == nullptr && is_world_pass(draw.pass) && options.job_textures != nullptr &&
          options.job_textures->records != nullptr) {
        const auto address = job_of_address.find(item.address);
        if (address != job_of_address.end()) {
          const auto found = options.job_textures->records->find(address->second);
          if (found != options.job_textures->records->end()) item_overlay = found->second;
        }
      }
      if (item_overlay == nullptr && is_world_pass(draw.pass) && options.draw_textures != nullptr &&
          options.draw_textures->records != nullptr) {
        const auto found = options.draw_textures->records->find(draw.sequence);
        if (found != options.draw_textures->records->end()) item_overlay = found->second;
      }
      const SlmImage *item_slm = draw_slm;
      std::uint32_t item_image_id = draw_image_id;
      int overlay_kind = 0;
      // The cache path: the image's content is known without building it (the base image's hash and the job record's
      // hash), so the job's windows are patched in only when a decode misses.
      std::uint64_t item_image_hash = draw_slm == &slm ? base_hash : 0;
      const VramRecord *deferred_overlay = nullptr;
      if (item_overlay != nullptr && decode_cache != nullptr && item_overlay->kind == vram::kRecordJobTexture &&
          item_overlay->content_hash != 0) {
        item_slm = nullptr;
        deferred_overlay = item_overlay;
        overlay_kind = 2;
        item_image_id = 0x80000000u | item_overlay->label;
        const std::uint64_t parts[2] = {base_hash, item_overlay->content_hash};
        item_image_hash = content_hash64(parts, sizeof parts, 0x4F56);
      } else if (item_overlay != nullptr) {
        item_image_hash = 0;
        if (const SlmImage *overlay_image = apply_overlay(item_overlay)) {
          item_slm = overlay_image;
          overlay_kind = item_overlay->kind == vram::kRecordJobTexture ? 2 : 1;
          item_image_id = overlay_kind == 2 ? (0x80000000u | item_overlay->label)
                                            : (0x40000000u | draw.sequence);
        }
      }

      // The item's tapped state, when the tap paired it. The pairing advances across the item list in order.
      std::uint64_t pairing_us = 0;
      std::size_t chosen = 0;
      bool matched = false;
      bool moved_pair = false;  // a car item paired across a texture re-pack (its record names the new TBP)
      // TASK-090 C0: the item's colour and texture coordinates come from its stream (0x1278's V2-32 form).
      bool emitted_attributes = false;
      bool ambiguous_pick = false;  // the best UV match tied with another stream (a texture-binding risk)
      // TASK-090 track textures: the stream the texture state is taken from. It is `chosen` unless the UV match tied:
      // then the tied stream whose TEX0 matches the item's record is preferred, because a tie carries no other signal.
      std::size_t texture_pick = 0;
      bool have_texture_pick = false;
      if (!streams.empty() && item.packet_bytes != 0 && counts[draw_index][index] != 0) {
        const SectionTimer pairing_timer(pairing_us);
        const bool has_record = item.texture_record != kNoRecord && item.texture_record < frame.textures.size();
        std::uint32_t item_tbp0 = 0;
        std::uint32_t item_psm = 0;
        if (has_record) {
          const std::uint64_t tex0 = vram::read_u64(frame.textures[item.texture_record].bytes, 0);
          item_tbp0 = bits(tex0, 0, 13);
          item_psm = bits(tex0, 20, 25);
        }
        if (options.world_channels) {
          // TASK-090 track M1: the world items pair by the measured UV equality against every stream of the frame (the
          // item-state study's rule): the record whose tapped S/Q,T/Q best equals the item's model UV at the same vertex
          // index. The streams are not consumed, because a tap record can belong to more than one captured item.
          std::vector<std::array<float, 2>> uvs;
          // Format version 6: a 0x00A0 item's tapped S/Q,T/Q is its post-morph UV, so the pairing compares the blend.
          read_item_uv(frame.packets.data(), frame.packets.size(), item, 16, uvs, morph_blend_of(draw));
          // TASK-090 C0: an item whose colour and texture coordinates come from its stream (0x1278's V2-32 form) has
          // no model UV to compare: it pairs through the UV-less rule below (its own job, same vertex count, order).
          if (!uvs.empty() && world_shape_status(frame.packets.data(), frame.packets.size(), item,
                                                 morph_blend_of(draw), nullptr) == WorldShapeStatus::emitted_attributes) {
            uvs.clear();
            emitted_attributes = true;
            counters.world_pair_emitted += 1;
          }
          // TASK-090 C0 (B-1 sky): a tie is a UV match within float rounding, not only an exactly equal residual. The
          // sky's layers repeat one UV strip with different textures (TEX0 0x31A1/0x3120 in one job, 0x32C1/0x3240 in
          // the next), and the four tapped streams differ by ~1e-8 from rounding, so the strict minimum bound every
          // layer to one stream (one texture). A real UV difference is at least one texel step of the 16-bit/4096 UV
          // (2.4e-4), far above the 1e-5 per vertex allowed here.
          constexpr double kTiePerSample = 1e-5;
          struct Candidate {
            std::size_t stream;
            double error;
            std::size_t samples;
          };
          std::vector<Candidate> candidates;
          for (const std::size_t stream : streams_with(counts[draw_index][index])) {
            double error = 0.0;
            std::size_t samples = 0;
            const std::size_t count = std::min(uvs.size(), streams[stream].stq.size());
            for (std::size_t vertex = 0; vertex < count; ++vertex) {
              if (streams[stream].stq[vertex].valid == 0) continue;
              error += std::fabs(streams[stream].stq[vertex].u - uvs[vertex][0]) +
                       std::fabs(streams[stream].stq[vertex].v - uvs[vertex][1]);
              ++samples;
            }
            if (samples == 0) continue;
            candidates.push_back({stream, error, samples});
          }
          // TASK-090 C0 (B-1 sky): an item without a UV array (the sky dome: positions and colours only, PRIM 0x2C,
          // TME off) has nothing to compare, so it pairs with a stream of its own VU1 job that emitted the same number
          // of vertices. On B-1 the dome's 60- and 20-vertex items each have exactly one such stream in their job; High
          // Speed Ring's dome is four 54-vertex items in one job, so the items take the job's streams in emission order
          // (the first one no earlier UV-less item took). An item left with none stays unpaired, as before; one that has
          // to reuse a stream is counted.
          // TASK-090 Fuji sky: one VU1 job can emit course records before the dome's (Fuji, VBlank 4000: the dome's
          // 64/12-vertex PRIM 0x2C records follow 64-vertex PRIM 0x1C course records in the same job). An item without a
          // texture record is drawn untextured, so, as on the car path, it pairs only with a stream whose PRIM has TME
          // off; a textured stream it passes over is counted. GT4_COREGS3_UNTEXTURED_PAIR_TME_OFF=0 turns this off.
          if (candidates.empty() && uvs.empty() && item_overlay != nullptr &&
              item_overlay->kind == vram::kRecordJobTexture) {
            const bool needs_tme_off = !has_record && untextured_pair_needs_tme_off();
            std::size_t reused = streams.size();
            for (const std::size_t stream : streams_with(counts[draw_index][index])) {
              if (static_cast<std::uint32_t>(streams[stream].job & 0xFFFFFFFFull) != item_overlay->label) continue;
              if (needs_tme_off &&
                  (!streams[stream].state.prim_known || ((streams[stream].state.prim >> 4) & 1u) != 0)) {
                counters.world_pair_no_uv_textured_skipped += 1;
                continue;
              }
              if (no_uv_streams_taken.count(stream) == 0) {
                candidates.push_back({stream, 0.0, 0});
                break;
              }
              if (reused == streams.size()) reused = stream;
            }
            if (candidates.empty() && reused != streams.size()) {
              candidates.push_back({reused, 0.0, 0});
              counters.world_pair_no_uv_job_ambiguous += 1;
            }
            if (!candidates.empty()) {
              no_uv_streams_taken.insert(candidates.front().stream);
              counters.world_pair_no_uv_job += 1;
            }
          }
          double best_error = 1e30;
          std::size_t best_stream = 0;
          for (const Candidate &candidate : candidates) {
            if (candidate.error < best_error) {
              best_error = candidate.error;
              best_stream = candidate.stream;
            }
          }
          std::vector<std::size_t> best_ties;
          for (const Candidate &candidate : candidates)
            if (candidate.error <= best_error + kTiePerSample * static_cast<double>(candidate.samples))
              best_ties.push_back(candidate.stream);
          // Among tied streams, the ones the item's own VU1 job emitted (its job record's label) come first: a stream of
          // another job is the same geometry drawn for another layer or another frame's job.
          if (best_ties.size() > 1 && item_overlay != nullptr && item_overlay->kind == vram::kRecordJobTexture) {
            std::vector<std::size_t> own_job;
            for (const std::size_t stream : best_ties)
              if (static_cast<std::uint32_t>(streams[stream].job & 0xFFFFFFFFull) == item_overlay->label)
                own_job.push_back(stream);
            if (!own_job.empty() && own_job.size() < best_ties.size()) {
              best_ties = std::move(own_job);
              counters.world_texture_pair_own_job += 1;
            }
            // TASK-090 C0: several items of one job with the same UVs (two trees of one model) tie on every stream of
            // that job. Each such item takes the first tied stream, in emission order, that no earlier item of the
            // frame took (the VU1 emits a job's items in packet order), so an item gets its own stream, with its own
            // ADC flags and fog, instead of a neighbour's chosen by residual rounding (High Speed Ring's crossed-plane
            // trees swapped streams from frame to frame and drew their culled back faces as a second tree).
            bool own_ties = !best_ties.empty();
            for (const std::size_t stream : best_ties)
              if (static_cast<std::uint32_t>(streams[stream].job & 0xFFFFFFFFull) != item_overlay->label) own_ties = false;
            if (own_ties && best_ties.size() > 1) {
              std::size_t pick = best_ties.size();
              for (std::size_t tie = 0; tie < best_ties.size(); ++tie)
                if (uv_tie_streams_taken.count(best_ties[tie]) == 0) {
                  pick = tie;
                  break;
                }
              if (pick == best_ties.size()) {
                pick = 0;
                counters.world_pair_tie_reused += 1;
              }
              const std::size_t taken = best_ties[pick];
              best_ties.erase(best_ties.begin() + static_cast<std::ptrdiff_t>(pick));
              best_ties.insert(best_ties.begin(), taken);  // the texture tie-break below still sees every tie
              uv_tie_streams_taken.insert(taken);
              best_stream = taken;
              for (const Candidate &candidate : candidates)
                if (candidate.stream == taken) best_error = candidate.error;
              counters.world_pair_tie_order += 1;
            }
          }
          if (!best_ties.empty() && std::find(best_ties.begin(), best_ties.end(), best_stream) == best_ties.end()) {
            best_error = 1e30;  // the smallest residual among the item's own job's streams
            for (const Candidate &candidate : candidates) {
              if (candidate.error < best_error &&
                  std::find(best_ties.begin(), best_ties.end(), candidate.stream) != best_ties.end()) {
                best_error = candidate.error;
                best_stream = candidate.stream;
              }
            }
          }
          const std::uint32_t best_candidates = static_cast<std::uint32_t>(best_ties.size());
          // The item-state study accepts the best UV match; the summed residual is only a tie-breaker. A best match with
          // no UV sample at all cannot be verified and stays a counted default (the item is then excluded from the
          // selected world picture), never a guessed XYOFFSET/TEST; the UV-less items paired by their own job above are
          // the one exception, and they are counted.
          if (best_error <= 4.0) {
            binding.state = streams[best_stream].state;
            chosen = best_stream;
            matched = true;
            uv_paired_streams.insert(best_stream);
            ambiguous_pick = best_candidates > 1;
            counters.tap_items_paired += 1;
            if (best_candidates > 1) counters.tap_items_ambiguous += 1;
            // TASK-090 track textures: the texture state of a tied UV match. Repeated quad UVs make several streams
            // equally good; among them, prefer the one whose TEX0 (the load-control CLD bit ignored) equals the item's
            // record. With no such stream the first tied stream keeps the state and the tie is counted.
            texture_pick = best_stream;
            have_texture_pick = true;
            const bool world_pass = draw.pass == kPassSky || draw.pass == kPassFarUnderlay ||
                                    draw.pass == kPassCourse || draw.pass == kPassReflection;
            if (world_pass && best_candidates > 1) {
              const auto sampling_tex0 = [](std::uint64_t tex0) { return tex0 & ~(7ull << 61); };
              const std::uint64_t record_tex0 =
                  has_record ? vram::read_u64(frame.textures[item.texture_record].bytes, 0) : 0;
              bool record_match = false;
              if (has_record) {
                for (const std::size_t candidate : best_ties) {
                  if (!streams[candidate].texture.tex0_known) continue;
                  if (sampling_tex0(streams[candidate].texture.tex0) == sampling_tex0(record_tex0)) {
                    texture_pick = candidate;
                    record_match = true;
                    break;
                  }
                }
              }
              if (record_match)
                counters.world_texture_pair_tiebreak += 1;
              else
                counters.world_texture_pair_ambiguous += 1;
            }
            if (draw.pass == kPassCourse) {
              last_course_state = binding.state;
              have_last_course_state = true;
            }
          } else if (world_job_order_pairing() && draw.pass == kPassCourse && !uvs.empty() && item_overlay != nullptr &&
                     item_overlay->kind == vram::kRecordJobTexture) {
            // TASK-090 Seoul buildings: no record carries the item's model UV. Seoul's glass reflection layers (program
            // 0x12C8; VBlank 3200, item 0x00D9B040: 57 vertices, model UV constant per strip) are emitted with UVs the
            // VU1 generates per frame, an additive blend scaled by the destination alpha (ALPHA 0x58) and their own TEX0,
            // so they never match by UV and were drawn opaque on a neighbour's state over the buildings. The item takes
            // the first record of its own job with its vertex count that no item of the frame took (the VU1 emits a
            // job's items in packet order), with that record's state, UVs and colour. Counted; with more than one free
            // record the choice is counted as ambiguous. GT4_COREGS3_WORLD_JOB_ORDER_PAIR=0 leaves it unpaired (A/B).
            std::size_t pick = streams.size();
            std::uint32_t free_records = 0;
            for (const std::size_t stream : streams_with(counts[draw_index][index])) {
              if (static_cast<std::uint32_t>(streams[stream].job & 0xFFFFFFFFull) != item_overlay->label) continue;
              if (uv_paired_streams.count(stream) != 0 || job_order_streams_taken.count(stream) != 0) continue;
              if (pick == streams.size()) pick = stream;
              ++free_records;
            }
            if (pick != streams.size()) {
              binding.state = streams[pick].state;
              binding.emitted_uv = true;
              chosen = pick;
              matched = true;
              texture_pick = pick;
              have_texture_pick = true;
              emitted_attributes = true;
              job_order_streams_taken.insert(pick);
              counters.tap_items_paired += 1;
              counters.world_pair_job_order += 1;
              if (free_records > 1) counters.world_pair_job_order_ambiguous += 1;
            } else {
              counters.tap_items_defaulted += 1;
            }
          } else {
            counters.tap_items_defaulted += 1;
          }
        } else {
          std::uint32_t candidates = 0;
          const std::vector<std::size_t> &candidates_of_count = streams_with(counts[draw_index][index]);
          // The key a stream must carry: the record's, or across a texture re-pack (see CarPairMemory) the previous key
          // for a stream emitted at or before the change. `flip` asks for the other key of the pair.
          const std::uint32_t record_key = item_tbp0 | (item_psm << 16);
          const CarPairMemory::Entry *memory = nullptr;
          if (has_record && options.car_pair_memory != nullptr) {
            CarPairMemory::Entry &entry = options.car_pair_memory->items[frame.textures[item.texture_record].address];
            entry.note(record_key, frame.vblank);
            if (entry.count > 1) memory = &entry;
          }
          // `fallback` accepts any key the record held (a stream whose VBlank the history does not place).
          const auto key_matches = [&](std::size_t stream, bool fallback) {
            const std::uint32_t stream_key = streams[stream].tbp0 | (streams[stream].psm << 16);
            if (memory == nullptr) return stream_key == record_key;
            if (!fallback) return stream_key == memory->key_for(streams[stream].vblank);
            for (std::uint32_t slot = 0; slot < memory->count; ++slot)
              if (stream_key == memory->keys[slot]) return true;
            return false;
          };
          // TASK-090 rear window: a second pass over the same geometry in one VU1 job (High Speed Ring, the player's
          // rear glass: draw 161 blends colour, draw 162 writes only alpha) emits streams with the same vertex counts
          // and TBP0/PSM, differing only in the palette (CBP/CSA). The first key match is then the earlier pass's
          // stream, and the item ran under its FRAME/PRIM/ZBUF. A key match whose whole sampling TEX0 (CLD ignored)
          // equals the record's is preferred; without one the first key match stays.
          const std::uint64_t record_tex0 =
              has_record ? vram::read_u64(frame.textures[item.texture_record].bytes, 0) & ~(7ull << 61) : 0;
          bool exact_found = false;
          const auto search = [&](bool fallback) {
            for (auto it = std::lower_bound(candidates_of_count.begin(), candidates_of_count.end(), cursor);
                 it != candidates_of_count.end(); ++it) {
              const std::size_t stream = *it;
              if (has_record && (!streams[stream].tex0_known || !key_matches(stream, fallback))) continue;
              // A car item without a texture record is drawn untextured (the shadows: PRIM 0x6C, TME off, ABE on, RGB-only
              // FBMSK, no Z write), so it pairs only with a stream whose PRIM has TME off. Without this rule it took the
              // first same-count stream of the frame, often a textured body draw (High Speed Ring VBlank 4642: the player's
              // shadow on a PRIM 0x3C body stream, drawn opaque black beside and under the car).
              if (!has_record &&
                  (!streams[stream].state.prim_known || ((streams[stream].state.prim >> 4) & 1u) != 0))
                continue;
              if (!matched) {
                chosen = stream;
                matched = true;
              }
              if (options.car_pair_exact_tex0 && has_record && !exact_found && streams[stream].texture.tex0_known &&
                  (streams[stream].texture.tex0 & ~(7ull << 61)) == record_tex0) {
                exact_found = true;
                if (chosen != stream) {
                  chosen = stream;
                  counters.tap_items_pair_exact_tex0 += 1;
                }
              }
              ++candidates;
            }
          };
          search(false);
          if (!matched && memory != nullptr) {
            search(true);
            if (matched) counters.tap_items_pair_key_fallback += 1;
          }
          // A texture re-pack (High Speed Ring race, VBlanks 4333-4335: 167 car items, the player's body drawn from the
          // wrong memory): a stream that still carries the previous key is decoded with its own TEX0 (below).
          if (matched && memory != nullptr && (streams[chosen].tbp0 | (streams[chosen].psm << 16)) != record_key) {
            moved_pair = true;
            counters.tap_items_paired_moved += 1;
          }
          if (matched) {
            binding.state = streams[chosen].state;
            cursor = chosen + 1;
            counters.tap_items_paired += 1;
            if (candidates > 1) counters.tap_items_ambiguous += 1;
          } else {
            counters.tap_items_defaulted += 1;
          }
        }
      } else if (!streams.empty()) {
        counters.tap_items_defaulted += 1;
      }
      counters.us_pairing += pairing_us;
      if (options.world_channels && !options.use_tap) {
        // TASK-090 live world: without a `.gt4tap` the world items' GS state is the pass journal's (the K7 pass-begin
        // shadow): TEST, ALPHA, FRAME, ZBUF, XYOFFSET and FOGCOL are measured pass state, and the PRIM keeps the
        // measured default 0x3C (TME+FGE on, ABE off). The sky and far-underlay passes get the journal state here as
        // well, which is what puts their XYOFFSET in the selection rule. Every such item is counted.
        const bool journal_pass = draw.pass == kPassSky || draw.pass == kPassFarUnderlay ||
                                  draw.pass == kPassCourse || draw.pass == kPassReflection;
        if (journal_pass) {
          binding.state = world_pass_default_state(frame, draw.pass);
          counters.world_pass_journal_state += 1;
        }
      }
      if (matched) {
        binding.stream_job = streams[chosen].job;
        binding.stream_vblank = streams[chosen].vblank;
      }
      if (options.world_channels && matched && binding.vertex_fog.empty())
        binding.vertex_fog = streams[chosen].fog;
      if (!options.world_channels && matched && car_adc_cull()) binding.vertex_adc = streams[chosen].adc;
      if (!options.world_channels && matched) {
        const LightProgram program = light_program_of_item(item);
        if (car_passthrough_emitted_colour() && program == LightProgram::passthrough) {
          binding.vertex_rgba = streams[chosen].rgba;
          counters.car_passthrough_emitted += 1;
        } else if (car_unlit_emitted_colour() && program == LightProgram::none) {
          binding.vertex_rgba = streams[chosen].rgba;
          counters.car_unlit_emitted += 1;
        }
      }
      if (options.world_channels && matched) {
        binding.vertex_adc = streams[chosen].adc;
        binding.near_clip_pieces = streams[chosen].tex0_known &&
                                   clip_pieces.count({streams[chosen].job, streams[chosen].tbp0, streams[chosen].psm}) != 0;
        stream_paired[chosen] = 1;
        if (!binding.near_clip_pieces && streams[chosen].tex0_known && !binding.vertex_adc.empty())
          clip_candidates.push_back({draw_index, index, chosen});
        binding.vertex_rgba = streams[chosen].rgba;
        binding.vertex_uv.clear();
        bool any_uv = false;
        for (const TapStream::Stq &sample : streams[chosen].stq) {
          binding.vertex_uv.push_back({sample.u, sample.v});
          any_uv = any_uv || sample.valid != 0;
        }
        if (!any_uv) binding.vertex_uv.clear();
      }
      if (options.world_channels && !matched && draw.pass == kPassCourse) {
        // No exact-UV record for this item (a split/8-bit UV array or a record without STQ): use the draw's last paired
        // course state, or the course pass journal when the draw has none, and count the item. A mirror-view item is
        // excluded by this rule only when its per-item state was paired; the unverified items are selected as main view
        // on the measured neighbour/pass state.
        if (have_last_course_state) {
          binding.state = last_course_state;
          binding.state.world_pass_default = true;
        } else {
          binding.state = world_pass_default_state(frame, kPassCourse);
        }
        if (binding.state.world_pass_default) counters.tap_items_uv_unverified += 1;
      }
      if (options.world_channels && draw.pass == kPassCourse && matched) {
        // A paired course item keeps its own stream's TEST. The pass journal's TEST (0x5800E, alpha test off) used to
        // replace it for every course item, a guard against a UV match landing on an alpha-tested duplicate record of the
        // road on B-1; with the stream-job pairing that trap no longer shows (B-1 unchanged within 0.1 mean difference),
        // and the replacement drew High Speed Ring's trees and fences opaque (their streams run TEST 0x5820D, ATE GREATER
        // 32): solid dark tree blocks and black walls. Keeping the item's TEST brought every one of 696 race frames closer
        // to CoreGS 2.0 (mean 22.48 -> 20.54). The unpaired items keep the neighbour/journal state set above.
        if (binding.state.test_known && binding.state.test == 0) binding.state.world_test_zero = true;
      }

      // TASK-090 track textures: the world passes (sky, far underlay, course) bind the GS state the tap measured, not
      // the 40-byte record. The record stays the fallback only when the tap carried no state at all; a tapped state the
      // decoder refuses stays a counted refusal (never a silent record substitution), and a tapped state can name a
      // texture the capture's record table does not hold (the external cursor case).
      const bool world_pass_item =
          options.world_channels &&
          (draw.pass == kPassSky || draw.pass == kPassFarUnderlay || draw.pass == kPassCourse ||
           draw.pass == kPassReflection);
      const bool has_record = item.texture_record != kNoRecord && item.texture_record < frame.textures.size();
      if (world_pass_item) {
        // The record-vs-tap census: the tapped TEX0 (CLD ignored, because the world stream clears it and loads the
        // palette through TEX2) and the tapped TEX1/CLAMP registers against the item's 40-byte record.
        if (have_texture_pick) {
          const TextureState &texture_state = streams[texture_pick].texture;
          if (!has_record) {
            counters.world_tap_record_absent += 1;
          } else if (texture_state.tex0_known) {
            TextureRecord record_fields;
            std::string parse_error;
            if (parse_texture_record(frame.textures[item.texture_record].bytes,
                                     sizeof frame.textures[item.texture_record].bytes, record_fields, parse_error)) {
              const bool page_differs = hwgs::tex0::Tbp0(texture_state.tex0) != record_fields.tbp0;
              const bool format_differs =
                  hwgs::tex0::Tbw(texture_state.tex0) != record_fields.tbw ||
                  hwgs::tex0::Psm(texture_state.tex0) != record_fields.psm ||
                  hwgs::tex0::Tw(texture_state.tex0) != record_fields.tw ||
                  hwgs::tex0::Th(texture_state.tex0) != record_fields.th ||
                  hwgs::tex0::Tcc(texture_state.tex0) != record_fields.tcc ||
                  hwgs::tex0::Tfx(texture_state.tex0) != record_fields.tfx;
              const bool palette_differs =
                  hwgs::tex0::Cbp(texture_state.tex0) != record_fields.cbp ||
                  hwgs::tex0::Cpsm(texture_state.tex0) != record_fields.cpsm ||
                  hwgs::tex0::Csm(texture_state.tex0) != record_fields.csm ||
                  hwgs::tex0::Csa(texture_state.tex0) != record_fields.csa;
              if (page_differs || format_differs || palette_differs) {
                counters.world_tap_tex0_differs += 1;
                if (page_differs) counters.world_tap_tex0_tbp_differs += 1;
                if (format_differs) counters.world_tap_tex0_format_differs += 1;
                if (palette_differs) counters.world_tap_tex0_palette_differs += 1;
                if (ambiguous_pick) counters.world_tap_diff_ambiguous += 1;
              }
              if (texture_state.tex1_known && texture_state.tex1 != record_fields.tex1) {
                counters.world_tap_tex1_differs += 1;
                if (ambiguous_pick) counters.world_tap_diff_ambiguous += 1;
              }
              if (texture_state.clamp_known && texture_state.clamp != record_fields.clamp) {
                counters.world_tap_clamp_differs += 1;
                if (ambiguous_pick) counters.world_tap_diff_ambiguous += 1;
              }
            }
          }
        }
        // The world path's texture binding.
        const LightProgram program = light_program_of_item(item);
        if (program == LightProgram::body_paint) {
          // The world passes never sample the body/paint texgen map; keep the measured deferral.
          counters.items_texgen_deferred += 1;
          counters.items_untextured += 1;
          continue;
        }
        if (program == LightProgram::none) counters.items_program_unknown += 1;
        // An emitted-attributes item samples with the texture coordinates its paired stream carried.
        const bool stream_uv = emitted_attributes && matched && !binding.vertex_uv.empty();
        if (!has_uv[draw_index][index] && !stream_uv) {
          counters.items_no_uv += 1;
          counters.items_untextured += 1;
          continue;
        }
        const TextureState *tapped = have_texture_pick ? &streams[texture_pick].texture : nullptr;
        if (tapped == nullptr) counters.world_texture_pair_none += 1;
        const bool state_present = tapped != nullptr && tapped->any_register_known();
        if (tapped != nullptr && tapped->sampling_registers_known()) {
          DecodeImage image{item_slm, item_image_hash, deferred_overlay, item_image_id};
          if (have_texture_pick) stream_job_image(texture_pick, image);
          const SampledTexture *sampler =
              decode_state(*tapped, image.image, image.hash, image.deferred, image.image_id,
                           has_record ? &frame.textures[item.texture_record] : nullptr);
          if (sampler == nullptr) {
            counters.items_decode_refused += 1;
            counters.items_untextured += 1;
            continue;
          }
          binding.texture = sampler;
          if (have_texture_pick) {
            binding.vertex_q.resize(streams[texture_pick].stq.size());
            for (std::size_t vertex = 0; vertex < streams[texture_pick].stq.size(); ++vertex)
              binding.vertex_q[vertex] = streams[texture_pick].stq[vertex].q;
          }
          attach_mip_lod(binding, have_texture_pick ? &streams[texture_pick] : nullptr);
          note_world_image(draw_image, overlay_kind);
          counters.world_state_decoded += 1;
          counters.items_textured += 1;
          continue;
        }
        if (state_present) {
          // A tapped state that is missing one of the sampling registers: counted refusal, never a record substitute.
          counters.world_state_refused += 1;
          if (counters.state_refusals.size() < 16)
            counters.state_refusals.push_back("incomplete tapped texture state (TEX0/TEX1/CLAMP)");
          counters.items_decode_refused += 1;
          counters.items_untextured += 1;
          continue;
        }
        // No tapped state: the 40-byte record fallback.
        if (!has_record) {
          counters.items_no_texture += 1;
          counters.items_untextured += 1;
          continue;
        }
        counters.world_record_fallback += 1;
        const SampledTexture *sampler =
            decode_record(item.texture_record, frame.textures[item.texture_record], item_slm, item_image_hash,
                          deferred_overlay, item_image_id);
        if (sampler == nullptr) {
          counters.items_decode_refused += 1;
          counters.items_untextured += 1;
          continue;
        }
        binding.texture = sampler;
        attach_mip_lod(binding, nullptr);
        note_world_image(draw_image, overlay_kind);
        counters.items_textured += 1;
        continue;
      }

      // The texture, if the item samples one.
      if (item.texture_record == kNoRecord || item.texture_record >= frame.textures.size()) {
        counters.items_no_texture += 1;
        counters.items_untextured += 1;
        continue;
      }
      // The record a car item decodes with. Across a texture re-pack the stream's GS memory still has the old layout,
      // so the record's TEX0 (new TBP, CBP and format) is replaced by the paired stream's, the load-control CLD bits
      // kept; the copy gets its own record-cache slot (bit 31 of the index) and the decode cache keys on its bytes.
      std::uint32_t decode_index = item.texture_record;
      const CapturedTexture *decode_source = &frame.textures[item.texture_record];
      CapturedTexture moved_record;
      if (moved_pair && streams[chosen].texture.tex0_known) {
        moved_record = frame.textures[item.texture_record];
        const std::uint64_t cld_bits = 7ull << 61;
        const std::uint64_t tex0 = (vram::read_u64(moved_record.bytes, 0) & cld_bits) |
                                   (streams[chosen].texture.tex0 & ~cld_bits);
        std::memcpy(moved_record.bytes, &tex0, sizeof tex0);
        decode_index = item.texture_record | 0x80000000u;
        decode_source = &moved_record;
      }
      const LightProgram program = light_program_of_item(item);
      if (program == LightProgram::body_paint && options.reflections) {
        // The reflection milestone: the item's second pass samples its CT32 environment map with the pinned texgen S,T
        // (computed by the renderer from the item's block and the mesh vertex). The TEX1/CLAMP state is the item's own
        // 40-byte record (linear/linear, region clamp); TEST/ALPHA/FRAME/ZBUF/FOGCOL and the per-vertex fog are the
        // tapped PRIM 0x7C record. Without a usable tapped record the item keeps the lit colour and is counted.
        const bool usable_state = matched && streams[chosen].vertices == counts[draw_index][index];
        if (!usable_state) {
          counters.items_reflection_no_state += 1;
          counters.items_untextured += 1;
          continue;
        }
        DecodeImage image{&slm, base_hash, nullptr, 0u};
        stream_job_image(chosen, image);
        const SampledTexture *sampler = decode_record(decode_index, *decode_source, image.image, image.hash, image.deferred, image.image_id);
        if (sampler == nullptr) {
          counters.items_decode_refused += 1;
          counters.items_untextured += 1;
          continue;
        }
        binding.texture = sampler;
        binding.reflection = true;
        binding.vertex_fog = streams[chosen].fog;
        counters.items_reflected += 1;
        continue;
      }
      if (program == LightProgram::body_paint) {
        // Pre-reflection mode: the body/paint family samples its environment map with VU1 texgen ST, not the model UV.
        // It keeps the lit colour and records the deferral instead of sampling the wrong coordinate.
        counters.items_texgen_deferred += 1;
        counters.items_untextured += 1;
        continue;
      }
      if (program == LightProgram::none) counters.items_program_unknown += 1;
      if (!has_uv[draw_index][index]) {
        counters.items_no_uv += 1;
        counters.items_untextured += 1;
        continue;
      }
      DecodeImage image{&slm, base_hash, nullptr, 0u};
      if (matched) stream_job_image(chosen, image);
      const SampledTexture *sampler = decode_record(decode_index, *decode_source,
                                                    image.image, image.hash, image.deferred, image.image_id);
      if (sampler == nullptr) {
        counters.items_decode_refused += 1;
        counters.items_untextured += 1;
        continue;
      }
      binding.texture = sampler;
      counters.items_textured += 1;
    }
  }
  if (clip_pieces_unpaired() && !clip_candidates.empty()) {
    std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> unpaired_pieces;
    for (std::size_t at = 0; at < streams.size(); ++at) {
      const TapStream &stream = streams[at];
      if (stream_paired[at] != 0 || !stream.tex0_known || stream.vertices < 3 || stream.vertices > kClipPieceVertices)
        continue;
      unpaired_pieces.insert({stream.job, stream.tbp0, stream.psm});
    }
    for (const ClipCandidate &candidate : clip_candidates) {
      const TapStream &stream = streams[candidate.stream];
      if (unpaired_pieces.count({stream.job, stream.tbp0, stream.psm}) == 0) continue;
      table.draws[candidate.draw][candidate.item].near_clip_pieces = true;
      counters.tap_items_clip_unpaired += 1;
    }
  }
  counters.us_items += static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - items_start).count());
  return true;
}

namespace {
std::atomic<bool> g_car_passthrough_emitted_colour{true};
std::atomic<bool> g_car_unlit_emitted_colour{true};
std::atomic<bool> g_car_adc_cull{true};
std::atomic<bool> g_clip_pieces_unpaired{true};
}  // namespace

void set_car_passthrough_emitted_colour(bool enabled) noexcept { g_car_passthrough_emitted_colour.store(enabled); }
bool car_passthrough_emitted_colour() noexcept { return g_car_passthrough_emitted_colour.load(); }
void set_car_unlit_emitted_colour(bool enabled) noexcept { g_car_unlit_emitted_colour.store(enabled); }
bool car_unlit_emitted_colour() noexcept { return g_car_unlit_emitted_colour.load(); }
void set_car_adc_cull(bool enabled) noexcept { g_car_adc_cull.store(enabled); }
bool car_adc_cull() noexcept { return g_car_adc_cull.load(); }
void set_clip_pieces_unpaired(bool enabled) noexcept { g_clip_pieces_unpaired.store(enabled); }
bool clip_pieces_unpaired() noexcept { return g_clip_pieces_unpaired.load(); }

}  // namespace gt4::coregs3
