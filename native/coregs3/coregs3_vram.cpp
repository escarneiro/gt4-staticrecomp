// TASK-090 CoreGS 3.0: the snapshot channel between the EE hooks and the GS stream. See coregs3_vram.hpp.
//
// One atomic function pointer and two counters: the note_* entry points run on the EE guest path (once per K7 marker and
// once per captured draw) and must stay one load and one indirect call, with no allocation, no lock and no file I/O.
// The sink the GS backend installs does the stream-order work on the GS side.
#include "coregs3_vram.hpp"

#include <atomic>
#include <cstring>

namespace gt4::coregs3::vram {
namespace {

std::atomic<SnapshotSink> g_sink{nullptr};
std::atomic<std::uint64_t> g_requests{0};
std::atomic<std::uint64_t> g_delivered{0};
std::atomic<std::uint64_t> g_pass_mask{0};
std::atomic<bool> g_pass_filter{false};
std::atomic<bool> g_draw_marks{true};

void deliver(const SnapshotRequest &request) noexcept {
  const SnapshotSink sink = g_sink.load(std::memory_order_acquire);
  if (sink == nullptr) return;
  g_requests.fetch_add(1, std::memory_order_relaxed);
  sink(request);
  g_delivered.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

void set_snapshot_sink(SnapshotSink sink) noexcept { g_sink.store(sink, std::memory_order_release); }

bool snapshot_sink_installed() noexcept { return g_sink.load(std::memory_order_acquire) != nullptr; }

void set_pass_mark_mask(std::uint64_t pass_mask, bool filter) noexcept {
  g_pass_mask.store(pass_mask, std::memory_order_relaxed);
  g_pass_filter.store(filter, std::memory_order_release);
}

void set_draw_marks_enabled(bool enabled) noexcept { g_draw_marks.store(enabled, std::memory_order_release); }

bool draw_marks_enabled() noexcept { return g_draw_marks.load(std::memory_order_acquire); }

void note_pass_begin(std::uint32_t pass, std::uint64_t vblank) noexcept {
  if (g_pass_filter.load(std::memory_order_acquire) && (pass >= 64u || (g_pass_mask.load(std::memory_order_relaxed) & (1ull << pass)) == 0))
    return;
  SnapshotRequest request;
  request.kind = kRecordPassBegin;
  request.pass = pass;
  request.vblank = vblank;
  deliver(request);
}

void note_draw_textures(std::uint32_t sequence, std::uint64_t vblank, const Window *windows,
                        std::uint32_t window_count) noexcept {
  if (!g_draw_marks.load(std::memory_order_acquire)) return;
  if (windows == nullptr || window_count == 0) return;
  SnapshotRequest request;
  request.kind = kRecordDrawTexture;
  request.label = sequence;
  request.vblank = vblank;
  request.window_count = window_count > kMaxCaptureWindows ? kMaxCaptureWindows : window_count;
  for (std::uint32_t index = 0; index < request.window_count; ++index) request.windows[index] = windows[index];
  deliver(request);
}

SnapshotCounters snapshot_counters() noexcept {
  SnapshotCounters snapshot;
  snapshot.requests = g_requests.load(std::memory_order_relaxed);
  snapshot.delivered = g_delivered.load(std::memory_order_relaxed);
  return snapshot;
}

void reset_snapshot_counters() noexcept {
  g_requests.store(0, std::memory_order_relaxed);
  g_delivered.store(0, std::memory_order_relaxed);
}

}  // namespace gt4::coregs3::vram

namespace gt4::coregs3 {

std::uint64_t content_hash64(const void *data, std::size_t size, std::uint64_t seed) noexcept {
  // Eight bytes at a time through a multiply/xor-shift mix (the 64-bit finaliser constants of SplitMix64), then the
  // tail and the length. Fast enough to hash a frame's texture windows on the present path.
  const auto mix = [](std::uint64_t value) {
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBull;
    value ^= value >> 31;
    return value;
  };
  const auto *bytes = static_cast<const std::uint8_t *>(data);
  std::uint64_t hash = mix(seed ^ 0x9E3779B97F4A7C15ull);
  std::size_t index = 0;
  for (; index + 8 <= size; index += 8) {
    std::uint64_t word;
    std::memcpy(&word, bytes + index, 8);
    hash = mix(hash ^ word) + 0x9E3779B97F4A7C15ull;
  }
  std::uint64_t tail = 0;
  for (std::size_t shift = 0; index < size; ++index, shift += 8) tail |= static_cast<std::uint64_t>(bytes[index]) << shift;
  hash = mix(hash ^ tail ^ (static_cast<std::uint64_t>(size) << 1));
  return hash == 0 ? 1 : hash;
}

// TASK-090 speed work: the job texture records are hashed on the GS worker for every VU1 job (megabytes per frame at a
// race start). content_hash64 is one serial multiply chain; this hashes four independent 8-byte lanes per 32 bytes, so
// the CPU runs the chains side by side, and folds them at the end. Only for the record content hash, a session-local
// decode-cache key (never stored or compared with a pin), so its values may differ from content_hash64's.
std::uint64_t content_hash64_wide(const void *data, std::size_t size, std::uint64_t seed) noexcept {
  const auto mix = [](std::uint64_t value) {
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBull;
    value ^= value >> 31;
    return value;
  };
  const auto *bytes = static_cast<const std::uint8_t *>(data);
  std::uint64_t lane[4] = {mix(seed ^ 0x9E3779B97F4A7C15ull), mix(seed ^ 0x3C6EF372FE94F82Aull),
                           mix(seed ^ 0xDAA66D2C7DDF743Full), mix(seed ^ 0x78DDE6E5FD29F054ull)};
  std::size_t index = 0;
  for (; index + 32 <= size; index += 32) {
    std::uint64_t word[4];
    std::memcpy(word, bytes + index, 32);
    for (int k = 0; k < 4; ++k) lane[k] = mix(lane[k] ^ word[k]) + 0x9E3779B97F4A7C15ull;
  }
  std::uint64_t hash = mix(lane[0] ^ mix(lane[1] ^ mix(lane[2] ^ mix(lane[3]))));
  return content_hash64(bytes + index, size - index, hash ^ static_cast<std::uint64_t>(size));
}

std::uint64_t vram_record_hash(const VramRecord &record) noexcept {
  std::uint64_t hash = content_hash64(record.windows.data(), record.windows.size() * sizeof(vram::Window), 0x5652);
  return content_hash64_wide(record.bytes.data(), record.bytes.size(), hash);
}

}  // namespace gt4::coregs3
