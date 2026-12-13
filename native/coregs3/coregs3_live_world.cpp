// TASK-090 CoreGS 3.0 live world: the in-memory per-job texture store. See coregs3_live_world.hpp.
#include "coregs3_live_world.hpp"

#include "coregs3_tap.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>

namespace gt4::coregs3::live_world {
namespace {

struct Store {
  std::mutex mutex;
  bool configured = false;
  bool active = false;   // the store (job sources/records/VRAM base)
  bool world = true;     // the world draw switch (GT4_COREGS3_LIVE_WORLD)
  // Pending job -> the packet addresses it was posted for, in post order (the EE posts before the worker executes).
  std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> job_addresses;
  std::deque<std::uint64_t> pending_order;
  // Pending emitted GIF records, moved into the job record by note_job_textures.
  std::unordered_map<std::uint64_t, std::vector<GifRecord>> pending_streams;
  // Published records, keyed by the full job id. The address table shares them by pointer.
  std::map<std::uint64_t, std::shared_ptr<JobTexture>> records;
  std::unordered_map<std::uint32_t, std::shared_ptr<const JobTexture>> address_textures;
  std::uint64_t newest_vblank = 0;
  // TASK-090 speed work: per window list, the bytes the last copy made (shared by later records with the same bytes),
  // and their block identity (0: not known). Weak: the table never keeps bytes alive; bounded by kShareEntries.
  struct ShareEntry {
    std::vector<vram::Window> windows;
    std::uint64_t identity = 0;
    std::weak_ptr<const std::vector<std::uint8_t>> bytes;
  };
  std::unordered_map<std::uint64_t, ShareEntry> share_table;
  std::uint64_t stream_sequence = 0;  // emission order across jobs, for the tap walk
  std::uint64_t bytes_held = 0;
  struct BaseImage {
    std::vector<std::uint8_t> bytes;
    std::uint32_t first = 0;
    std::uint32_t blocks = 0;
    std::uint64_t vblank = 0;
  };
  std::deque<BaseImage> bases;  // oldest first, at most kBaseImages
  FrameEnv frame_env;
  WetNote wet;
  std::uint32_t wet_streak = 0;  // flushes since the last noted composite
  // TASK-090 ghost: PATH2 SCANMSK writes in EE order, each after the last job posted before it (note_path2).
  struct Path2Event {
    std::uint64_t last_job = 0;
    std::uint32_t value = 0;  // SCANMSK bits 0..1
  };
  std::deque<Path2Event> path2_events;
  Counters counters;
};

// The synthetic A+D record for one SCANMSK value: GIFtag NLOOP 1, EOP, PACKED, NREG 1, REGS A+D; then the write.
struct ScanmskPackets {
  std::uint8_t bytes[4][32] = {};
  ScanmskPackets() {
    for (std::uint32_t value = 0; value < 4; ++value) {
      const std::uint64_t tag_lo = 1ull | (1ull << 15) | (1ull << 60);
      const std::uint64_t tag_hi = 0xEull;
      const std::uint64_t data = value;
      const std::uint64_t address = 0x22ull;
      std::memcpy(bytes[value] + 0, &tag_lo, 8);
      std::memcpy(bytes[value] + 8, &tag_hi, 8);
      std::memcpy(bytes[value] + 16, &data, 8);
      std::memcpy(bytes[value] + 24, &address, 8);
    }
  }
};
const ScanmskPackets &scanmsk_packets() {
  static const ScanmskPackets packets;
  return packets;
}

Store &store() {
  static Store instance;
  return instance;
}

void forget_oldest_pending(Store &s) noexcept {
  while (!s.pending_order.empty()) {
    const std::uint64_t job = s.pending_order.front();
    s.pending_order.pop_front();
    const auto found = s.job_addresses.find(job);
    if (found == s.job_addresses.end()) continue;
    s.job_addresses.erase(found);
    s.counters.sources_dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
}

// Drops records older than the retention window and the address entries that point at them. Called with the mutex held.
// TASK-090 speed work: records are keyed by job id, and a job's VBlank never decreases with its id (jobs execute in
// post order), so the expired records are a prefix of the map; each one names its own addresses. Walking the whole map
// and the whole address table every VBlank cost the GS worker about 0.4 ms per frame in a race. A record out of order
// would only stay until a later prune (the store stays bounded by kMaxRecords). GT4_COREGS3_PRUNE_SCAN=1 walks
// everything as before (A/B).
bool prune_scan_all() noexcept {
  static const bool scan = [] {
    const char *text = std::getenv("GT4_COREGS3_PRUNE_SCAN");
    return text != nullptr && std::strcmp(text, "1") == 0;
  }();
  return scan;
}

void prune_prefix(Store &s, std::uint64_t oldest) noexcept {
  while (!s.records.empty()) {
    const auto it = s.records.begin();
    const JobTexture &record = *it->second;
    if (record.vblank >= oldest) break;
    std::uint64_t record_bytes = record.texture.bytes.size();
    for (const GifRecord &gif : record.gif_records) record_bytes += gif.bytes.size();
    s.bytes_held -= record_bytes;
    s.counters.records_pruned.fetch_add(1, std::memory_order_relaxed);
    for (const std::uint32_t address : record.addresses) {
      const auto entry = s.address_textures.find(address);
      if (entry != s.address_textures.end() && entry->second.get() == &record) s.address_textures.erase(entry);
    }
    s.records.erase(it);
  }
  s.counters.bytes_held.store(s.bytes_held, std::memory_order_relaxed);
}

void prune(Store &s) noexcept {
  const std::uint64_t oldest = s.newest_vblank > kRetentionVblanks ? s.newest_vblank - kRetentionVblanks : 0;
  if (!prune_scan_all()) {
    if (s.newest_vblank > kRetentionVblanks) prune_prefix(s, oldest);
    return;
  }
  for (auto it = s.records.begin(); it != s.records.end();) {
    const JobTexture &record = *it->second;
    if (record.vblank >= oldest || s.newest_vblank <= kRetentionVblanks) {
      ++it;
      continue;
    }
    std::uint64_t record_bytes = record.texture.bytes.size();
    for (const GifRecord &gif : record.gif_records) record_bytes += gif.bytes.size();
    s.bytes_held -= record_bytes;
    s.counters.records_pruned.fetch_add(1, std::memory_order_relaxed);
    it = s.records.erase(it);
  }
  for (auto it = s.address_textures.begin(); it != s.address_textures.end();) {
    const JobTexture &record = *it->second;
    if (record.vblank >= oldest || s.newest_vblank <= kRetentionVblanks) {
      ++it;
      continue;
    }
    it = s.address_textures.erase(it);
  }
  s.counters.bytes_held.store(s.bytes_held, std::memory_order_relaxed);
}

}  // namespace

void configure_from_environment() noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  if (s.configured) return;
  s.configured = true;
  // The store is on whenever the present layer runs: the car pass binds its textures from the same live job records
  // as the world, including in the world-off A/B.
  s.active = true;
  const char *text = std::getenv("GT4_COREGS3_LIVE_WORLD");
  if (text == nullptr || *text == '\0' || std::strcmp(text, "1") == 0) {
    s.world = true;
  } else if (std::strcmp(text, "0") == 0) {
    s.world = false;
  } else {
    s.world = false;
    std::fprintf(stderr, "[coregs3] GT4_COREGS3_LIVE_WORLD=%s is not 0 or 1; the live world stays off\n", text);
  }
}

bool configured() noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  return s.configured;
}

bool active() noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  return s.active;
}

bool world_enabled() noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  return s.world;
}

void set_active(bool active) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  s.active = active;
  s.world = active;
  s.configured = true;
}

void note_job_source(std::uint64_t job, std::uint32_t guest_address) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  if (!s.active) return;
  std::vector<std::uint32_t> &addresses = s.job_addresses[job];
  if (std::find(addresses.begin(), addresses.end(), guest_address) == addresses.end())
    addresses.push_back(guest_address);
  s.pending_order.push_back(job);
  s.counters.sources.fetch_add(1, std::memory_order_relaxed);
  while (s.job_addresses.size() > kMaxPendingJobs) forget_oldest_pending(s);
}

constexpr std::size_t kShareEntries = 16384;

enum class ShareMode { off, bytes, ids };

ShareMode share_mode() noexcept {
  static const ShareMode mode = [] {
    const char *text = std::getenv("GT4_COREGS3_RECORD_SHARE");
    if (text != nullptr && std::strcmp(text, "0") == 0) return ShareMode::off;
    if (text != nullptr && std::strcmp(text, "bytes") == 0) return ShareMode::bytes;
    return ShareMode::ids;
  }();
  return mode;
}

bool share_audit() noexcept {
  static const bool audit = std::getenv("GT4_COREGS3_RECORD_SHARE_AUDIT") != nullptr &&
                            std::strcmp(std::getenv("GT4_COREGS3_RECORD_SHARE_AUDIT"), "1") == 0;
  return audit;
}

std::uint64_t windows_key(const std::vector<vram::Window> &windows) noexcept {
  std::uint64_t key = 0xCBF29CE484222325ull;
  for (const vram::Window &window : windows) {
    key = (key ^ window.first_block) * 0x100000001B3ull;
    key = (key ^ window.block_count) * 0x100000001B3ull;
  }
  return key;
}

// The identity of the windows' bytes from the block identities (order matters; never 0).
std::uint64_t windows_identity(const std::vector<vram::Window> &windows, const std::uint64_t *block_ids) noexcept {
  std::uint64_t identity = 0x9E3779B97F4A7C15ull;
  for (const vram::Window &window : windows) {
    for (std::uint32_t block = 0; block < window.block_count; ++block) {
      identity ^= block_ids[window.first_block + block] + 0x9E3779B97F4A7C15ull + (identity << 6) + (identity >> 2);
    }
  }
  return identity == 0 ? 1 : identity;
}

// Whether `bytes` are the windows' bytes in `slm`.
bool same_window_bytes(const std::vector<vram::Window> &windows, const std::vector<std::uint8_t> &bytes,
                       const std::uint8_t *slm) noexcept {
  std::size_t offset = 0;
  for (const vram::Window &window : windows) {
    const std::size_t size = static_cast<std::size_t>(window.block_count) * vram::kBlockBytes;
    if (offset + size > bytes.size() ||
        std::memcmp(bytes.data() + offset, slm + static_cast<std::size_t>(window.first_block) * vram::kBlockBytes,
                    size) != 0)
      return false;
    offset += size;
  }
  return offset == bytes.size();
}

void note_job_textures(std::uint64_t job, std::uint64_t vblank, const vram::Window *windows,
                       std::uint32_t window_count, const std::uint8_t *slm, const JobTargetCopy *copies,
                       std::uint32_t copy_count, const std::uint64_t *block_ids) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  if (!s.active) return;
  // The address list is what makes the record reachable; a job whose source was never seen (or was forgotten) is
  // dropped instead of being kept in an unreachable table.
  const auto linked = s.job_addresses.find(job);
  if (linked == s.job_addresses.end()) {
    s.counters.jobs_unlinked.fetch_add(1, std::memory_order_relaxed);
    s.pending_streams.erase(job);  // a job with no posted source is dropped; never keep its records
    return;
  }
  const auto stream = s.pending_streams.find(job);
  const bool has_stream = stream != s.pending_streams.end() && !stream->second.empty();
  const bool has_windows = windows != nullptr && window_count != 0;
  if ((!has_windows && !has_stream) || window_count > vram::kMaxJobWindows ||
      (has_windows && slm == nullptr)) {
    s.counters.jobs_refused.fetch_add(1, std::memory_order_relaxed);
    s.counters.refused_empty.fetch_add(1, std::memory_order_relaxed);
    s.pending_streams.erase(job);
    return;
  }
  if (s.records.size() >= kMaxRecords) {
    s.counters.jobs_refused.fetch_add(1, std::memory_order_relaxed);
    s.counters.refused_records.fetch_add(1, std::memory_order_relaxed);
    s.pending_streams.erase(job);
    return;
  }
  auto record = std::make_shared<JobTexture>();
  record->job = job;
  record->vblank = vblank;
  record->addresses = linked->second;
  if (copies != nullptr) record->target_copies.assign(copies, copies + copy_count);
  std::uint32_t total_blocks = 0;
  std::uint64_t stream_bytes = 0;
  if (has_windows) {
    for (std::uint32_t index = 0; index < window_count; ++index) {
      vram::Window window = windows[index];
      if (window.block_count == 0 || window.first_block >= vram::kBlocksTotal ||
          window.block_count > vram::kBlocksTotal - window.first_block) {
        s.counters.jobs_refused.fetch_add(1, std::memory_order_relaxed);
        s.counters.refused_window.fetch_add(1, std::memory_order_relaxed);
        s.pending_streams.erase(job);
        return;
      }
      record->texture.windows.push_back(window);
      total_blocks += window.block_count;
    }
  }
  if (has_stream) {
    record->gif_records = std::move(stream->second);
    s.pending_streams.erase(stream);
    for (const GifRecord &gif : record->gif_records) stream_bytes += gif.bytes.size();
  }
  if (s.bytes_held + static_cast<std::uint64_t>(total_blocks) * vram::kBlockBytes + stream_bytes > kMaxBytes) {
    s.counters.jobs_refused.fetch_add(1, std::memory_order_relaxed);
    s.counters.refused_bytes.fetch_add(1, std::memory_order_relaxed);
    s.pending_streams.erase(job);
    return;
  }
  // TASK-090 speed work: the bytes of an earlier record with the same windows and the same bytes are shared.
  bool shared = false;
  const ShareMode mode = has_windows ? share_mode() : ShareMode::off;
  const bool by_ids = mode == ShareMode::ids && block_ids != nullptr;
  std::uint64_t key = 0, identity = 0;
  if (mode != ShareMode::off) {
    key = windows_key(record->texture.windows);
    if (by_ids) identity = windows_identity(record->texture.windows, block_ids);
    const auto entry = s.share_table.find(key);
    if (entry != s.share_table.end() && entry->second.windows == record->texture.windows) {
      if (std::shared_ptr<const std::vector<std::uint8_t>> earlier = entry->second.bytes.lock()) {
        bool same = false;
        if (by_ids) {
          same = identity == entry->second.identity;
          if (same && share_audit() && !same_window_bytes(record->texture.windows, *earlier, slm)) {
            s.counters.share_audit_mismatches.fetch_add(1, std::memory_order_relaxed);
            same = false;
          }
        } else {
          same = same_window_bytes(record->texture.windows, *earlier, slm);
        }
        if (same) {
          record->texture.bytes.share(std::move(earlier));
          shared = true;
        }
      }
    }
  }
  if (!shared) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(total_blocks) * vram::kBlockBytes);
    for (const vram::Window &window : record->texture.windows) {
      const std::size_t first = static_cast<std::size_t>(window.first_block) * vram::kBlockBytes;
      const std::size_t size = static_cast<std::size_t>(window.block_count) * vram::kBlockBytes;
      bytes.insert(bytes.end(), slm + first, slm + first + size);
    }
    record->texture.bytes = std::move(bytes);
    if (mode != ShareMode::off) {
      if (s.share_table.size() >= kShareEntries) s.share_table.clear();
      Store::ShareEntry &entry = s.share_table[key];
      entry.windows = record->texture.windows;
      entry.identity = identity;
      entry.bytes = record->texture.bytes.shared();
    }
  }
  if (mode != ShareMode::off)
    (shared ? s.counters.share_shared : s.counters.share_copied).fetch_add(1, std::memory_order_relaxed);
  record->texture.kind = vram::kRecordJobTexture;
  record->texture.label = static_cast<std::uint32_t>(job);
  record->texture.vblank = vblank;
  // TASK-090 speed work: the content hash is the builder's decode-cache key, so the builder computes it when it first
  // indexes the record (hw_coregs3_present.cpp, BuildLane::index_records_by_job): hashing every job's windows here cost
  // the GS worker about a fifth of its time at a race start. GT4_COREGS3_LAZY_HASH=0 hashes here as before (A/B).
  static const bool lazy_hash = std::getenv("GT4_COREGS3_LAZY_HASH") == nullptr ||
                                std::strcmp(std::getenv("GT4_COREGS3_LAZY_HASH"), "0") != 0;
  record->texture.content_hash = lazy_hash ? 0 : vram_record_hash(record->texture);
  if (vblank > s.newest_vblank) {
    s.newest_vblank = vblank;
    prune(s);
  }
  s.bytes_held += record->texture.bytes.size() + stream_bytes;
  s.counters.bytes_held.store(s.bytes_held, std::memory_order_relaxed);
  for (const std::uint32_t address : linked->second) s.address_textures[address] = record;
  s.records.emplace(job, record);
  s.job_addresses.erase(linked);
  // The pending order is a FIFO of every posted job; executed jobs are dropped from its front so it never accumulates
  // a whole session of postings (a menu frame posts ~2,000 item packets).
  while (!s.pending_order.empty() && s.job_addresses.find(s.pending_order.front()) == s.job_addresses.end())
    s.pending_order.pop_front();
  s.counters.job_records.fetch_add(1, std::memory_order_relaxed);
}

JobTargetCopy job_target_request(std::uint64_t tex0) noexcept {
  JobTargetCopy copy;
  copy.bp = static_cast<std::uint32_t>(tex0 & 0x3FFFu);
  copy.bw = static_cast<std::uint32_t>((tex0 >> 14) & 0x3Fu);
  copy.psm = static_cast<std::uint32_t>((tex0 >> 20) & 0x3Fu);
  copy.width = 1u << std::min<std::uint32_t>(static_cast<std::uint32_t>((tex0 >> 26) & 0xFu), 10u);
  copy.height = 1u << std::min<std::uint32_t>(static_cast<std::uint32_t>((tex0 >> 30) & 0xFu), 10u);
  return copy;
}

bool job_target_wanted(std::uint64_t tex0) noexcept { return ((tex0 >> 20) & 0x3Fu) == 0u; }

const JobTargetCopy *find_job_target_copy(const JobTexture &record, std::uint64_t tex0, std::uint32_t x0,
                                          std::uint32_t y0, std::uint32_t width, std::uint32_t height) noexcept {
  const JobTargetCopy wanted = job_target_request(tex0);
  for (const JobTargetCopy &copy : record.target_copies) {
    if (copy.bp == wanted.bp && copy.bw == wanted.bw && copy.psm == wanted.psm && x0 >= copy.x0 && y0 >= copy.y0 &&
        static_cast<std::uint64_t>(x0) + width <= static_cast<std::uint64_t>(copy.x0) + copy.width &&
        static_cast<std::uint64_t>(y0) + height <= static_cast<std::uint64_t>(copy.y0) + copy.height)
      return &copy;
  }
  return nullptr;
}

void note_job_target_copy(const char *refusal) noexcept {
  Counters &c = store().counters;
  if (refusal == nullptr) {
    c.target_copies.fetch_add(1, std::memory_order_relaxed);
  } else if (std::strcmp(refusal, "no_target") == 0) {
    c.target_copy_no_target.fetch_add(1, std::memory_order_relaxed);
  } else if (std::strcmp(refusal, "not_this_vblank") == 0) {
    c.target_copy_not_this_vblank.fetch_add(1, std::memory_order_relaxed);
  } else if (std::strcmp(refusal, "memory_newer") == 0) {
    c.target_copy_memory_newer.fetch_add(1, std::memory_order_relaxed);
  } else if (std::strcmp(refusal, "not_covered") == 0) {
    c.target_copy_not_covered.fetch_add(1, std::memory_order_relaxed);
  } else {
    c.target_copy_other.fetch_add(1, std::memory_order_relaxed);
  }
}

void note_job_windows(std::uint32_t used, std::uint32_t dropped) noexcept {
  Counters &c = store().counters;
  const std::uint64_t needed = static_cast<std::uint64_t>(used) + dropped;
  std::uint64_t seen = c.job_windows_max.load(std::memory_order_relaxed);
  while (needed > seen && !c.job_windows_max.compare_exchange_weak(seen, needed, std::memory_order_relaxed)) {
  }
  if (dropped != 0) {
    c.jobs_windows_overflow.fetch_add(1, std::memory_order_relaxed);
    c.job_windows_dropped.fetch_add(dropped, std::memory_order_relaxed);
  }
}

void note_job_stream(std::uint64_t job, std::uint64_t vblank, const std::uint8_t *data,
                     const std::uint32_t *offsets, const std::uint32_t *sizes, std::uint32_t count) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  if (!s.active || data == nullptr || offsets == nullptr || sizes == nullptr || count == 0) return;
  while (s.pending_streams.size() > kMaxPendingJobs) s.pending_streams.erase(s.pending_streams.begin());
  std::vector<GifRecord> &records = s.pending_streams[job];
  for (std::uint32_t index = 0; index < count; ++index) {
    if (sizes[index] == 0 || sizes[index] % 16u != 0) continue;
    const std::size_t offset = offsets[index];
    GifRecord gif;
    gif.sequence = s.stream_sequence++;
    gif.job = job;
    gif.vblank = vblank;
    gif.bytes.assign(data + offset, data + offset + sizes[index]);
    records.push_back(std::move(gif));
    s.counters.stream_records.fetch_add(1, std::memory_order_relaxed);
  }
}

void note_path2(const std::uint8_t *data, std::size_t bytes, std::uint64_t last_job) noexcept {
  if (data == nullptr) return;
  // Walk the GIF tags without the lock; only a SCANMSK write takes it (a few per frame).
  std::size_t offset = 0;
  while (offset + 16 <= bytes) {
    std::uint64_t lo = 0, hi = 0;
    std::memcpy(&lo, data + offset, 8);
    std::memcpy(&hi, data + offset + 8, 8);
    offset += 16;
    const std::uint64_t nloop = lo & 0x7FFFu;
    const std::uint32_t flg = static_cast<std::uint32_t>((lo >> 58) & 3u);
    std::uint32_t nreg = static_cast<std::uint32_t>((lo >> 60) & 0xFu);
    if (nreg == 0) nreg = 16;
    if (flg == 0) {
      for (std::uint64_t loop = 0; loop < nloop; ++loop)
        for (std::uint32_t reg = 0; reg < nreg; ++reg) {
          if (offset + 16 > bytes) return;
          if (((hi >> (4u * reg)) & 0xFu) == 0xEu && data[offset + 8] == 0x22u) {
            Store &s = store();
            const std::lock_guard<std::mutex> lock(s.mutex);
            if (!s.active) return;
            // GT4 rewrites SCANMSK 0 around most car jobs; only a change of value moves the GS state, so a repeat of
            // the newest kept value is not stored (it would only push the ghost's writes out of the bound).
            const std::uint32_t value = static_cast<std::uint32_t>(data[offset] & 3u);
            if (!s.path2_events.empty() && s.path2_events.back().value == value) {
              offset += 16;
              continue;
            }
            if (s.path2_events.size() >= kMaxPath2Events) {
              s.path2_events.pop_front();
              s.counters.path2_dropped.fetch_add(1, std::memory_order_relaxed);
            }
            s.path2_events.push_back({last_job, value});
            s.counters.path2_scanmsk.fetch_add(1, std::memory_order_relaxed);
          }
          offset += 16;
        }
    } else if (flg == 1) {
      offset += ((nloop * nreg + 1) / 2) * 16;
    } else {
      offset += nloop * 16;
    }
  }
}

void note_vram_base(std::uint64_t vblank, std::uint32_t first_block, std::uint32_t block_count,
                    const std::uint8_t *slm) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  if (!s.active || slm == nullptr || block_count == 0 || first_block >= vram::kBlocksTotal ||
      block_count > vram::kBlocksTotal - first_block) {
    return;
  }
  Store::BaseImage image;
  if (s.bases.size() >= kBaseImages) {
    image = std::move(s.bases.front());  // reuse the oldest buffer
    s.bases.pop_front();
  }
  image.bytes.assign(slm + static_cast<std::size_t>(first_block) * vram::kBlockBytes,
                     slm + static_cast<std::size_t>(first_block + block_count) * vram::kBlockBytes);
  image.first = first_block;
  image.blocks = block_count;
  image.vblank = vblank;
  s.bases.push_back(std::move(image));
}

bool copy_vram_base(std::vector<std::uint8_t> &bytes, std::uint32_t &first_block, std::uint32_t &block_count,
                    std::uint64_t &vblank, std::uint64_t wanted_vblank) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  if (s.bases.empty()) return false;
  const Store::BaseImage *chosen = &s.bases.back();
  if (wanted_vblank != ~0ull)
    for (const Store::BaseImage &image : s.bases)
      if (image.vblank >= wanted_vblank) {
        chosen = &image;
        break;
      }
  bytes = chosen->bytes;
  first_block = chosen->first;
  block_count = chosen->blocks;
  vblank = chosen->vblank;
  return true;
}

namespace {

// Called with the mutex held: the frame's record per requested address (see records_for_frame).
std::unordered_map<std::uint32_t, std::shared_ptr<const JobTexture>> select_for_frame(
    Store &s, std::uint64_t frame_vblank, const std::vector<std::uint32_t> &addresses) {
  std::unordered_map<std::uint32_t, std::shared_ptr<const JobTexture>> chosen;
  chosen.reserve(addresses.size());
  for (const std::uint32_t address : addresses) chosen.emplace(address, nullptr);
  const std::uint64_t wanted = frame_vblank + 1u;
  // Preference: the exact VBlank, then the newest at or before it, then the oldest after it.
  const auto better = [wanted](std::uint64_t candidate, std::uint64_t current) {
    const bool candidate_before = candidate <= wanted, current_before = current <= wanted;
    if (candidate_before != current_before) return candidate_before;
    return candidate_before ? candidate > current : candidate < current;
  };
  for (const auto &entry : s.records) {
    const std::shared_ptr<JobTexture> &record = entry.second;
    for (const std::uint32_t address : record->addresses) {
      const auto found = chosen.find(address);
      if (found == chosen.end()) continue;
      const std::shared_ptr<const JobTexture> &current = found->second;
      if (current == nullptr || better(record->vblank, current->vblank)) found->second = record;
    }
  }
  for (const auto &entry : chosen)
    if (entry.second != nullptr && entry.second->vblank > wanted)
      s.counters.frame_later_records.fetch_add(1, std::memory_order_relaxed);
  for (auto it = chosen.begin(); it != chosen.end();) {
    s.counters.lookups.fetch_add(1, std::memory_order_relaxed);
    if (it->second == nullptr) {
      s.counters.lookup_missing.fetch_add(1, std::memory_order_relaxed);
      it = chosen.erase(it);
    } else {
      ++it;
    }
  }
  return chosen;
}

}  // namespace

std::unordered_map<std::uint32_t, std::shared_ptr<const JobTexture>> records_for_frame(
    std::uint64_t frame_vblank, const std::vector<std::uint32_t> &addresses) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  if (!s.active) return {};
  return select_for_frame(s, frame_vblank, addresses);
}

bool build_tap_snapshot(std::uint64_t frame_vblank, const std::vector<std::uint32_t> &addresses,
                        std::vector<std::uint8_t> &data, std::vector<TapFileRecord> &records,
                        std::vector<std::shared_ptr<const JobTexture>> *keep_alive) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  data.clear();
  records.clear();
  if (keep_alive != nullptr) keep_alive->clear();
  if (!s.active || addresses.empty()) return false;
  // One source record per requested packet address, stamped with the captured frame so the table's pairing keeps it;
  // the GIF records of the jobs those addresses resolved to.
  // TASK-090 C0: the frame's own job per address, not the newest (a later frame's when the build runs behind).
  const std::unordered_map<std::uint32_t, std::shared_ptr<const JobTexture>> frame_records =
      select_for_frame(s, frame_vblank, addresses);
  std::map<std::uint64_t, std::shared_ptr<const JobTexture>> jobs;  // ordered: deterministic snapshots
  for (const std::uint32_t address : addresses) {
    const auto found = frame_records.find(address);
    if (found == frame_records.end()) continue;
    jobs.emplace(found->second->job, found->second);
  }
  if (jobs.empty()) return false;
  for (const std::uint32_t address : addresses) {
    const auto found = frame_records.find(address);
    if (found == frame_records.end()) continue;
    TapFileRecord record;
    record.kind = kTapKindSource;
    record.job = found->second->job;
    record.vblank = frame_vblank;
    record.address = address;
    records.push_back(record);
  }
  // The state the VU1 emits before an item's vertices can come from records another job emitted (the vertex-less
  // TEX0/TEX1/CLAMP records), so the snapshot keeps the stored records of every job in emission order, as the offline
  // tap file's walk does; the source records above stay filtered to the requested addresses.
  // TASK-090 C0: only the records of the VBlanks the frame's jobs ran in, plus the one before (the vertex-less state
  // records a frame's first jobs inherit). The store keeps kRetentionVblanks of records; walking all of them made the
  // snapshot exceed kMaxSnapshotBytes on every B-1 frame and on High Speed Ring's race start, and a refused snapshot
  // leaves the world and car tables without any tapped state (default PRIM, no blend, record-order texture binding).
  std::uint64_t first_vblank = ~0ull;
  std::uint64_t last_vblank = 0;
  for (const auto &job : jobs) {
    first_vblank = std::min(first_vblank, job.second->vblank);
    last_vblank = std::max(last_vblank, job.second->vblank);
  }
  if (first_vblank > 0) first_vblank -= 1;
  std::vector<std::pair<std::uint64_t, const GifRecord *>> ordered;  // (sequence, record)
  for (const auto &job : s.records) {
    if (job.second->vblank < first_vblank || job.second->vblank > last_vblank) continue;
    for (const GifRecord &gif : job.second->gif_records) ordered.emplace_back(gif.sequence, &gif);
  }
  std::sort(ordered.begin(), ordered.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  // TASK-090 ghost: the PATH2 SCANMSK writes go after the records of the last job posted before them (the workers run
  // jobs in post order, so the job ids rise with the emission sequence). Writes before the window's first job are
  // dropped (GT4 resets SCANMSK to 0 after the ghost, so the walk's default state is the right one there).
  struct Placed {
    std::size_t before = 0;  // index into `ordered` the write precedes
    std::uint32_t value = 0;
    std::uint64_t job = 0;
  };
  std::vector<Placed> placed;
  if (!ordered.empty()) {
    std::uint64_t window_first_job = ~0ull, window_last_job = 0;
    for (const auto &entry : ordered) {
      window_first_job = std::min(window_first_job, entry.second->job);
      window_last_job = std::max(window_last_job, entry.second->job);
    }
    for (const Store::Path2Event &event : s.path2_events) {
      if (event.last_job < window_first_job || event.last_job > window_last_job) continue;
      const auto after = std::find_if(ordered.begin(), ordered.end(),
                                      [&](const auto &entry) { return entry.second->job > event.last_job; });
      placed.push_back({static_cast<std::size_t>(after - ordered.begin()), event.value, event.last_job});
    }
    std::stable_sort(placed.begin(), placed.end(), [](const Placed &a, const Placed &b) { return a.before < b.before; });
  }
  std::size_t next_placed = 0;
  const auto emit_placed = [&](std::size_t index) {
    while (next_placed < placed.size() && placed[next_placed].before == index) {
      const Placed &write = placed[next_placed++];
      TapFileRecord record;
      record.kind = kTapKindGif;
      record.job = write.job;
      record.vblank = 0;
      record.bytes = 32;
      record.sequence = 0;  // not parse-cached: the cache is keyed by the stored records' sequence
      const std::uint8_t *packet = scanmsk_packets().bytes[write.value];
      if (keep_alive != nullptr) {
        record.payload = packet;
      } else {
        record.offset = data.size();
        data.insert(data.end(), packet, packet + 32);
      }
      records.push_back(record);
      s.counters.path2_placed.fetch_add(1, std::memory_order_relaxed);
    }
  };
  std::uint64_t snapshot_bytes = 0;
  std::uint64_t gif_records = 0;
  for (std::size_t ordered_index = 0; ordered_index < ordered.size(); ++ordered_index) {
    emit_placed(ordered_index);
    const auto &entry = ordered[ordered_index];
    const GifRecord &gif = *entry.second;
    if (snapshot_bytes + gif.bytes.size() > kMaxSnapshotBytes) {
      s.counters.snapshot_refused.fetch_add(1, std::memory_order_relaxed);
      data.clear();
      records.clear();
      return false;
    }
    TapFileRecord record;
    record.kind = kTapKindGif;
    record.job = gif.job;
    record.vblank = gif.vblank;
    record.bytes = static_cast<std::uint32_t>(gif.bytes.size());
    record.sequence = gif.sequence + 1;
    if (keep_alive != nullptr) {
      record.payload = gif.bytes.data();
    } else {
      record.offset = data.size();
      data.insert(data.end(), gif.bytes.begin(), gif.bytes.end());
    }
    snapshot_bytes += gif.bytes.size();
    records.push_back(record);
    ++gif_records;
  }
  emit_placed(ordered.size());
  if (keep_alive != nullptr) {
    keep_alive->reserve(s.records.size());
    for (const auto &job : s.records)
      if (job.second->vblank >= first_vblank && job.second->vblank <= last_vblank) keep_alive->push_back(job.second);
  }
  s.counters.snapshots.fetch_add(1, std::memory_order_relaxed);
  s.counters.snapshot_jobs.store(jobs.size(), std::memory_order_relaxed);
  s.counters.snapshot_vertices.store(gif_records, std::memory_order_relaxed);
  return gif_records != 0;
}

std::shared_ptr<const JobTexture> find(std::uint32_t guest_address) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  s.counters.lookups.fetch_add(1, std::memory_order_relaxed);
  const auto found = s.address_textures.find(guest_address);
  if (found == s.address_textures.end()) {
    s.counters.lookup_missing.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  return found->second;
}

void note_frame_env(const FrameEnv &env) noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  s.frame_env = env;
}

FrameEnv frame_env() noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  return s.frame_env;
}

void note_wet_composite(const wet_live::Composite *composite, std::uint32_t refusal) {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  s.wet.refusal = refusal;
  if (composite != nullptr && composite->valid) {
    s.wet.composite = *composite;
    s.wet_streak = 0;
    ++s.wet.noted;
    return;
  }
  ++s.wet.missing;
  if (++s.wet_streak > kWetHoldFlushes) s.wet.composite.valid = false;
}

WetNote wet_composite() {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  return s.wet;
}

const Counters &counters() noexcept { return store().counters; }

void reset() noexcept {
  Store &s = store();
  const std::lock_guard<std::mutex> lock(s.mutex);
  s.job_addresses.clear();
  s.pending_order.clear();
  s.pending_streams.clear();
  s.records.clear();
  s.address_textures.clear();
  s.share_table.clear();
  s.path2_events.clear();
  s.newest_vblank = 0;
  s.bytes_held = 0;
  s.counters.path2_scanmsk.store(0, std::memory_order_relaxed);
  s.counters.path2_dropped.store(0, std::memory_order_relaxed);
  s.counters.path2_placed.store(0, std::memory_order_relaxed);
  s.counters.sources.store(0, std::memory_order_relaxed);
  s.counters.sources_dropped.store(0, std::memory_order_relaxed);
  s.counters.job_records.store(0, std::memory_order_relaxed);
  s.counters.jobs_unlinked.store(0, std::memory_order_relaxed);
  s.counters.jobs_refused.store(0, std::memory_order_relaxed);
  s.counters.records_pruned.store(0, std::memory_order_relaxed);
  s.counters.bytes_held.store(0, std::memory_order_relaxed);
  s.counters.lookups.store(0, std::memory_order_relaxed);
  s.counters.lookup_missing.store(0, std::memory_order_relaxed);
  s.counters.stream_records.store(0, std::memory_order_relaxed);
  s.counters.snapshots.store(0, std::memory_order_relaxed);
  s.counters.snapshot_refused.store(0, std::memory_order_relaxed);
  s.counters.snapshot_jobs.store(0, std::memory_order_relaxed);
  s.counters.snapshot_vertices.store(0, std::memory_order_relaxed);
  s.bases.clear();
}

}  // namespace gt4::coregs3::live_world
