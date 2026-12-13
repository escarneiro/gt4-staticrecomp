// TASK-090 CoreGS 3.0 live world: the pixels of the captured world passes, held in memory for the live renderer.
//
// The `.gt4vram` sidecar solves the same problem offline: the world passes sample texture pages that the frame uploads
// *during* the course pass, so the frame-end snapshot and every pass-begin snapshot hold the wrong content (page 0x36D0
// is an advert atlas there, while the road draws sample road). The measured fix is the per-VU1-job snapshot taken on the
// GS worker right before the job executes (docs/coregs3/COREGS3-HOOKS.md §24): every command posted before the job, its texture
// uploads included, has run and nothing of the job has. This module is that snapshot, kept in memory instead of written
// to a file, so `GT4_COREGS3=present` can bind the world textures live.
//
// Two channels join the item to its pixels:
//   * the EE posts every shape item's VIF packet as a VU1 job (`mtvu_runtime.cpp`, the same site that feeds the
//     `.gt4tap` source records). `note_job_source` stores `job -> {packet guest address}` in a bounded pending table.
//   * the GS worker executes the job and calls `note_job_textures` with the texture/palette windows its TEX0 writes bind
//     (coregs3_texwin.hpp), copied from the CPU shadow of GS local memory before the job runs. Every address the job was
//     posted for receives a shared, immutable record, so an item looks its pixels up by its own packet address.
//
// A record is kept for `kRetentionVblanks` guest frames after the worker's VBlank counter reached it. The live layer
// draws the newest captured frame and, when that frame's job has not executed yet (the worker lags the EE by about one
// VBlank), the previous record of the same address is still found: the same material uploaded into the same pages one
// frame earlier. That fallback is measured and counted by the caller (`vblank` is in the record), never guessed.
//
// Threading: `note_job_source` runs on the EE thread at job post, `note_job_textures` on the GS worker, `find` on the
// renderer's thread. One mutex serialises them; the per-frame traffic is a few thousand small entries, and the copies
// happen only for captured world jobs (the branch is off unless the live world is active).
//
// This header is dependency-free (coregs3_vram.hpp only) so it links into the game library, the GS worker and the
// renderer. It never reads or writes guest memory.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "coregs3_tap_file.hpp"
#include "coregs3_vram.hpp"
#include "coregs3_wet_live.hpp"

namespace gt4::coregs3::live_world {

// How many guest frames a job record stays available. The live layer draws the newest captured frame; its own job
// records may be one or two VBlanks behind on this machine, so a small window covers the lag and still bounds memory.
// TASK-090 C0: 16 VBlanks. A build running behind its frame by more than the retention found its frame's records pruned
// and decoded a later frame's memory (a garbage car on High Speed Ring with the builder 15 frames behind in the drawn
// bench); the previous 8 was too short for that case.
inline constexpr std::uint64_t kRetentionVblanks = 16;
// Bounds. A record over these is refused and counted, never truncated silently.
inline constexpr std::uint32_t kMaxRecords = 4096u;
inline constexpr std::uint64_t kMaxBytes = 384u * 1024u * 1024u;  // TASK-090 C0: full texture windows need ~110 MB on High Speed Ring (96 MB refused 205,054 jobs)
// Pending sources whose job never executed (a dropped job): the oldest are forgotten past this bound.
inline constexpr std::uint32_t kMaxPendingJobs = 16384u;
// The synthesized tap snapshot for one frame: bounded like the tap file (the world build refuses over it and counts).
inline constexpr std::uint64_t kMaxSnapshotBytes = 64u * 1024u * 1024u;

// One PATH1 GIF record the job emitted, kept so the world build can synthesize the `.gt4tap` view of the job: the
// per-item TEX0/TEX1/CLAMP state, the emitted UVs and the per-vertex fog. The bytes are the same records the GS worker
// buffers to execute the job.
struct GifRecord {
  std::uint64_t sequence = 0;  // global emission order (the offline tap's file order)
  std::uint64_t job = 0;       // the VU1 job that emitted it
  std::uint64_t vblank = 0;
  std::vector<std::uint8_t> bytes;
};

// TASK-090 pace car wheels: a 32-bit colour texture the job samples that CoreGS 2.0 held as a target drawn in the
// same VBlank, copied on the GPU right before the job executed (core2 Renderer::Coregs3CopyJobTarget). The image
// belongs to CoreGS 2.0's ring and is reused only after its retention; the handles are Vulkan objects as integers.
struct JobTargetCopy {
  std::uint32_t bp = 0, bw = 0, psm = 0;                   // the TEX0 base, width and format it stands for
  std::uint32_t x0 = 0, y0 = 0, width = 0, height = 0;     // the copied native rectangle (texture coordinates)
  std::uint64_t image = 0, view = 0;                       // VkImage and its R32_UINT VkImageView
  std::uint32_t scale = 1;
};

// The copy a TEX0 word asks for: its base, width and format, and the texture rectangle 2^TW x 2^TH from the origin
// (sizes clamped to 1024, the GS maximum). The image fields stay empty.
JobTargetCopy job_target_request(std::uint64_t tex0) noexcept;
// Whether a TEX0 word names a texture the GS worker copies before the job (PSMCT32 only: a target the game drew).
bool job_target_wanted(std::uint64_t tex0) noexcept;

// One job's texture/palette windows and emitted records, copied before the job executed. Immutable once published.
struct JobTexture {
  std::uint64_t job = 0;
  std::uint64_t vblank = 0;  // the GS worker's VBlank counter when the job executed
  // The windows and their bytes (sum(windows.block_count) * 256, concatenated in order) as a job texture record, with
  // its content hash: the frame tables point at it directly (no per-frame copy) and key their decode cache on the hash.
  VramRecord texture;
  std::vector<GifRecord> gif_records;  // the job's PATH1 emissions, in emission order
  std::vector<std::uint32_t> addresses;  // the packet addresses the job was posted for, in post order
  std::vector<JobTargetCopy> target_copies;  // TASK-090: the job's sampled targets, copied before it executed
};

// The copy in `record` that holds a texture of base/width `tex0` over (x0, y0, width, height): same base, buffer width
// and format, the rectangle inside the copied one. Null when the job copied no such target.
const JobTargetCopy *find_job_target_copy(const JobTexture &record, std::uint64_t tex0, std::uint32_t x0,
                                          std::uint32_t y0, std::uint32_t width, std::uint32_t height) noexcept;

// Reads `GT4_COREGS3_LIVE_WORLD` (unset or `1` enables, `0` disables) and marks the store configured. Called by the
// hooks only in `GT4_COREGS3=present`, so a shadow run never starts the per-job capture.
void configure_from_environment() noexcept;
bool configured() noexcept;
bool active() noexcept;  // the store is on in the present path (the car pass needs it too)
// The world draw switch: GT4_COREGS3_LIVE_WORLD (default 1). Independent of the store, so the car pass keeps its live
// texture records in the car-only A/B (GT4_COREGS3_LIVE_WORLD=0).
bool world_enabled() noexcept;
void set_active(bool active) noexcept;  // tests and unusual build orders (sets the store and the world switch)

// The sink the MTVU runtime forwards posted item packets to (see coregs3_tap.hpp's live source sink).
void note_job_source(std::uint64_t job, std::uint32_t guest_address) noexcept;

// Copies the job's windows from the GS local-memory shadow (`slm`, the 4 MiB image the worker owns) and links them to
// the addresses the job was posted for. Runs on the GS worker before the job executes. A job with no windows is still
// published when it has emitted records and posted addresses, so its fog/state reach the world build.
// `copies` (optional) are the job's target copies (JobTargetCopy), kept in the record. `block_ids` (optional) is the
// identity of every block of `slm` (equal identities mean equal bytes; core2 Renderer::Coregs3BlockIds).
//
// TASK-090 speed work: a job whose windows are those of an earlier record that still lives, with the same bytes,
// shares that record's bytes (VramRecord::bytes, RecordBytes) instead of copying them. GT4_COREGS3_RECORD_SHARE picks
// how "the same bytes" is decided: `ids` (default; the block identities, else `bytes`), `bytes` (compares the bytes)
// or `0` (no sharing: every job copies, as before). GT4_COREGS3_RECORD_SHARE_AUDIT=1 also compares the bytes when the
// identities match, counts a difference (share_audit_mismatches) and copies then.
void note_job_textures(std::uint64_t job, std::uint64_t vblank, const vram::Window *windows,
                       std::uint32_t window_count, const std::uint8_t *slm, const JobTargetCopy *copies = nullptr,
                       std::uint32_t copy_count = 0, const std::uint64_t *block_ids = nullptr) noexcept;

// TASK-090 pace car wheels: counts one job-time target copy, made (`refusal` null) or refused (core2's reason name).
void note_job_target_copy(const char *refusal) noexcept;

// TASK-090 C0: counts one job's texture windows on the GS worker: `used` were captured, `dropped` did not fit.
void note_job_windows(std::uint32_t used, std::uint32_t dropped) noexcept;

// Records the job's emitted PATH1 GIF records (the bytes the GS worker is about to execute), for the live tap snapshot.
// `data` holds the records' payloads concatenated; `offsets`/`sizes` name each record. Runs on the GS worker before
// `note_job_textures` for the same job.
void note_job_stream(std::uint64_t job, std::uint64_t vblank, const std::uint8_t *data, const std::uint32_t *offsets,
                     const std::uint32_t *sizes, std::uint32_t count) noexcept;

// TASK-090 ghost: the PATH2 sink (coregs3_tap.hpp live_path2). Runs on the EE thread; walks the packet's GIF tags and
// keeps only its SCANMSK (0x22) A+D writes, each with the last VU1 job posted before it, so `build_tap_snapshot` can
// place the write after that job's PATH1 records (the GS order) as a synthetic A+D record. Bounded; counted.
void note_path2(const std::uint8_t *data, std::size_t bytes, std::uint64_t last_job) noexcept;
inline constexpr std::size_t kMaxPath2Events = 4096;

// The live SLM base: the GS local memory copied at the frame-end flush over `first_block..first_block+block_count`,
// the same role the `.gt4vram` vblank record plays offline (the job records take precedence; a page no job window
// covers falls back to this image, never to a zero fill). Called on the GS worker/EE thread at the VBlank flush.
void note_vram_base(std::uint64_t vblank, std::uint32_t first_block, std::uint32_t block_count,
                    const std::uint8_t *slm) noexcept;
// Copies a base image out; false when none was captured yet. TASK-090 C0: the store keeps the last kBaseImages, and
// `wanted_vblank` picks the one noted at that VBlank (the capture frame V's frame-end image is the one noted at V + 1,
// the sidecar's rule); without it, or when it is gone, the oldest kept image noted at or after it, else the newest. The
// live build runs a frame or two behind the GS worker, and a newer frame-end image holds that frame's re-uploads (the
// cars' texture regions are reloaded every frame), which decoded as garbage on High Speed Ring. `vblank` names the
// image returned.
inline constexpr std::size_t kBaseImages = 16;
bool copy_vram_base(std::vector<std::uint8_t> &bytes, std::uint32_t &first_block, std::uint32_t &block_count,
                    std::uint64_t &vblank, std::uint64_t wanted_vblank = ~0ull) noexcept;

// Synthesizes the `.gt4tap` view of the newest job records for one captured frame: one source record per requested
// packet address (stamped `frame_vblank`) and the jobs' emitted GIF records. `build_frame_texture_table` consumes it
// with `use_tap = true`, so the live world gets the emitted per-item state, UVs and per-vertex fog without a tap file.
// Only the addresses the frame's world items name are included, so the snapshot stays small at 60 Hz. Returns false
// when no address has a record or the snapshot exceeds `kMaxSnapshotBytes` (counted).
// TASK-090 speed work: with `keep_alive`, nothing is copied: each GIF record's `payload` points into the stored record,
// `sequence` is set, `data` stays empty, and `keep_alive` receives the job records that own those bytes (the caller
// holds them while it reads the payloads). Without it, the payloads are copied into `data` as before.
bool build_tap_snapshot(std::uint64_t frame_vblank, const std::vector<std::uint32_t> &addresses,
                        std::vector<std::uint8_t> &data, std::vector<TapFileRecord> &records,
                        std::vector<std::shared_ptr<const JobTexture>> *keep_alive = nullptr) noexcept;

// TASK-090 C0 (L5-COREGS3.md at git 1fbd6bf5): for each address, the stored job record of the frame `frame_vblank`: the one
// the GS worker executed at frame_vblank + 1 (the measured job phase), else the newest older one (the previous frame's
// memory, normally the same pixels), and only when there is none the oldest newer one (counted in
// Counters::frame_later_records: a later frame's memory holds that frame's re-uploads). A packet
// address is reposted every frame, so the newest record (`find`) belongs to a later frame whenever the build runs behind
// the GS worker (the live builder thread does), which bound the cars to a later frame's streams and memory. Addresses
// with no record are absent from the map (counted as missing lookups).
std::unordered_map<std::uint32_t, std::shared_ptr<const JobTexture>> records_for_frame(
    std::uint64_t frame_vblank, const std::vector<std::uint32_t> &addresses) noexcept;

// The newest record published for `guest_address`, or null when the address has none. The shared pointer keeps the
// record alive even when it is pruned from the store while the renderer still uses it.
std::shared_ptr<const JobTexture> find(std::uint32_t guest_address) noexcept;

// The GS dither/frame state at the VBlank flush, for the captured post chain of the live present: DIMX, DTHE, COLCLAMP
// and the native display size the CT16 dither cell is defined over. The faithful CT16 model needs all four; the modern
// path (GT4_COREGS3_DITHER=0) ignores them. Noted by the backend flush from the renderer's register file and display
// layout (the stream-owning thread), read by the present layer's frame build.
struct FrameEnv {
  std::uint64_t dimx = 0;
  std::uint32_t dthe = 0;
  std::uint32_t colclamp = 1;
  std::uint32_t native_width = 0;
  std::uint32_t native_height = 0;
  bool valid = false;
};
void note_frame_env(const FrameEnv &env) noexcept;
FrameEnv frame_env() noexcept;

// TASK-090 wet look: the wet-road composite CoreGS 2.0 saw at each VBlank flush (coregs3_wet_live.hpp). A flush
// without one keeps the last noted composite for kWetHoldFlushes flushes (a frame the game draws over two VBlanks), then
// the composite is no longer valid. `refusal` is CoreGS 2.0's last candidate refusal (wet_live::Refusal), for reports.
constexpr std::uint32_t kWetHoldFlushes = 4;
struct WetNote {
  wet_live::Composite composite;  // valid only while held
  std::uint32_t refusal = 0;
  std::uint64_t noted = 0;   // flushes that carried a composite
  std::uint64_t missing = 0; // flushes that did not
};
void note_wet_composite(const wet_live::Composite *composite, std::uint32_t refusal);
WetNote wet_composite();

struct Counters {
  std::atomic<std::uint64_t> sources = 0;         // pending source entries recorded
  std::atomic<std::uint64_t> sources_dropped{0}; // pending entries forgotten at the bound (their job never executed)
  std::atomic<std::uint64_t> job_records{0};     // job records published
  std::atomic<std::uint64_t> jobs_unlinked{0};   // a job executed with no pending source address: dropped, counted
  std::atomic<std::uint64_t> jobs_refused{0};    // no windows / malformed windows / over the bounds
  std::atomic<std::uint64_t> frame_later_records{0};  // TASK-090 C0: a frame lookup had to use a later frame's job
  // TASK-090 C0: the refusals by reason (they sum to jobs_refused).
  std::atomic<std::uint64_t> refused_empty{0};    // neither windows nor an emitted stream, or too many windows
  std::atomic<std::uint64_t> refused_records{0};  // the store held kMaxRecords
  std::atomic<std::uint64_t> refused_window{0};   // a window outside the 4 MiB image
  std::atomic<std::uint64_t> refused_bytes{0};    // the store held kMaxBytes
  std::atomic<std::uint64_t> records_pruned{0};  // records dropped by the retention window
  std::atomic<std::uint64_t> bytes_held{0};      // bytes of the records currently held (approximate, atomically updated)
  std::atomic<std::uint64_t> lookups{0};
  std::atomic<std::uint64_t> lookup_missing{0};
  std::atomic<std::uint64_t> stream_records{0};    // emitted GIF records stored for the tap snapshot
  std::atomic<std::uint64_t> snapshots{0};         // tap snapshots built
  std::atomic<std::uint64_t> snapshot_refused{0};  // snapshots refused by the byte bound
  std::atomic<std::uint64_t> snapshot_jobs{0};     // distinct jobs in the last snapshot
  std::atomic<std::uint64_t> snapshot_vertices{0}; // GIF records in the last snapshot
  // TASK-090 C0: the per-job texture windows (note_job_windows): the most one job needed, and the jobs/windows that did
  // not fit kMaxJobWindows (their blocks fall back to the frame-end image, so a nonzero value is a known fault).
  std::atomic<std::uint64_t> job_windows_max{0};
  std::atomic<std::uint64_t> jobs_windows_overflow{0};
  std::atomic<std::uint64_t> job_windows_dropped{0};
  // TASK-090 ghost: PATH2 SCANMSK writes kept (note_path2), dropped at kMaxPath2Events, and placed into snapshots.
  std::atomic<std::uint64_t> path2_scanmsk{0};
  std::atomic<std::uint64_t> path2_dropped{0};
  std::atomic<std::uint64_t> path2_placed{0};
  // TASK-090 pace car wheels: the job-time target copies (note_job_target_copy): made, and refused by reason.
  // TASK-090 speed work: job records that shared an earlier record's bytes, those that copied them, and identity
  // matches whose bytes differed (audit mode only; never shared).
  std::atomic<std::uint64_t> share_shared{0};
  std::atomic<std::uint64_t> share_copied{0};
  std::atomic<std::uint64_t> share_audit_mismatches{0};
  std::atomic<std::uint64_t> target_copies{0};
  std::atomic<std::uint64_t> target_copy_no_target{0};      // no live CT32 target at the TEX0's base and width
  std::atomic<std::uint64_t> target_copy_not_this_vblank{0};  // the target was not drawn in this VBlank
  std::atomic<std::uint64_t> target_copy_memory_newer{0};   // GS memory is newer than the target somewhere
  std::atomic<std::uint64_t> target_copy_not_covered{0};    // the target does not cover the texture rectangle
  std::atomic<std::uint64_t> target_copy_other{0};          // ring full, image or copy failure
};
const Counters &counters() noexcept;
void reset() noexcept;  // tests: clears the store and the counters

}  // namespace gt4::coregs3::live_world
