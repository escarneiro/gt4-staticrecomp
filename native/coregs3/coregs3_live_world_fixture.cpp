// TASK-090 CoreGS 3.0 live world: the in-memory per-job texture store on hand-authored jobs and windows. It pins the
// join the live renderer depends on: an item's packet address -> the VU1 job it was posted as -> the texture bytes the
// job samples, with the staleness, replacement, refusal and retention rules, and every refusal counted.
// MIT License. Copyright (c) 2026 João Alano and GT4Recomp contributors.
#include "coregs3_live_world.hpp"
#include "coregs3_tap.hpp"
#include "coregs3_tap_file.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "live_world fixture: FAIL %s\n", what);
    ++failures;
  }
}

// A 4 MiB shadow whose byte at offset B is (B * 7 + 3) & 0xFF, so a copied window is verifiable byte for byte.
std::vector<std::uint8_t> make_slm() {
  std::vector<std::uint8_t> slm(4u * 1024u * 1024u);
  for (std::size_t index = 0; index < slm.size(); ++index)
    slm[index] = static_cast<std::uint8_t>((index * 7u + 3u) & 0xFFu);
  return slm;
}

std::vector<std::uint8_t> window_bytes(const std::vector<std::uint8_t> &slm, const gt4::coregs3::vram::Window *windows,
                                       std::uint32_t count) {
  std::vector<std::uint8_t> bytes;
  for (std::uint32_t index = 0; index < count; ++index) {
    const std::size_t first = static_cast<std::size_t>(windows[index].first_block) * 256u;
    const std::size_t size = static_cast<std::size_t>(windows[index].block_count) * 256u;
    bytes.insert(bytes.end(), slm.begin() + static_cast<std::ptrdiff_t>(first),
                 slm.begin() + static_cast<std::ptrdiff_t>(first + size));
  }
  return bytes;
}

void reset_store(bool active) {
  gt4::coregs3::live_world::reset();
  gt4::coregs3::live_world::set_active(active);
}

}  // namespace

int main() {
  using namespace gt4::coregs3::live_world;
  const std::vector<std::uint8_t> slm = make_slm();

  // The default environment (no GT4_COREGS3_LIVE_WORLD) enables the store.
  configure_from_environment();
  check(configured(), "configured after configure_from_environment");
  check(active(), "active by default");

  // ---- The join: two addresses posted as one job share its record.
  reset_store(true);
  note_job_source(100, 0x1000);
  note_job_source(100, 0x1004);
  note_job_source(100, 0x1000);  // a repeated source does not duplicate the address
  gt4::coregs3::vram::Window windows[2] = {{0x0100u, 2u}, {0x0200u, 1u}};
  note_job_textures(100, 10, windows, 2, slm.data());
  const std::shared_ptr<const JobTexture> first = find(0x1000);
  check(first != nullptr, "address 0x1000 has a record");
  const std::shared_ptr<const JobTexture> second = find(0x1004);
  check(second != nullptr, "address 0x1004 has a record");
  check(first == second, "both addresses share one immutable record");
  check(first != nullptr && first->job == 100 && first->vblank == 10, "record names its job and VBlank");
  check(first != nullptr && first->texture.windows.size() == 2, "record keeps both windows");
  const std::vector<std::uint8_t> expected = window_bytes(slm, windows, 2);
  check(first != nullptr && first->texture.bytes == expected, "record bytes are the windows' SLM content");

  // ---- A missing address is counted, never guessed.
  check(find(0x2000) == nullptr, "an unposted address has no record");
  check(counters().lookup_missing.load() >= 1, "the miss is counted");

  // ---- A second job for another address; the first record stays.
  note_job_source(101, 0x2000);
  gt4::coregs3::vram::Window window2[1] = {{0x0300u, 1u}};
  note_job_textures(101, 11, window2, 1, slm.data());
  check(find(0x2000) != nullptr, "the second job's address has a record");
  check(find(0x1000) != nullptr, "the first job's address keeps its record");

  // ---- Replacement: a new job for the same address wins, and the previously returned record stays alive.
  note_job_source(102, 0x1000);
  gt4::coregs3::vram::Window window3[1] = {{0x0400u, 1u}};
  note_job_textures(102, 12, window3, 1, slm.data());
  const std::shared_ptr<const JobTexture> replaced = find(0x1000);
  check(replaced != nullptr && replaced->job == 102 && replaced->vblank == 12, "the newest job replaces the address");
  check(first != nullptr && first->job == 100, "the previously returned record is still alive and unchanged");

  // ---- Refusals: no windows, a malformed window, more windows than the capture carries, and an unlinked job.
  reset_store(true);
  note_job_source(200, 0x5000);
  note_job_textures(200, 20, nullptr, 0, slm.data());
  check(counters().jobs_refused.load() == 1, "a job without windows is refused");
  gt4::coregs3::vram::Window malformed[1] = {{gt4::coregs3::vram::kBlocksTotal, 1u}};
  note_job_textures(200, 20, malformed, 1, slm.data());
  check(counters().jobs_refused.load() == 2, "a window outside the 4 MiB image is refused");
  gt4::coregs3::vram::Window too_many[gt4::coregs3::vram::kMaxJobWindows + 1] = {};
  note_job_textures(200, 20, too_many, gt4::coregs3::vram::kMaxJobWindows + 1, slm.data());
  check(counters().jobs_refused.load() == 3, "a job over the window bound is refused");
  check(find(0x5000) == nullptr, "a refused job publishes no record");
  note_job_textures(201, 21, window2, 1, slm.data());
  check(counters().jobs_unlinked.load() == 1, "a job with no posted source is counted and dropped");

  // ---- Inactive: both entry points are inert.
  reset_store(false);
  note_job_source(300, 0x6000);
  note_job_textures(300, 30, window2, 1, slm.data());
  check(find(0x6000) == nullptr, "an inactive store publishes nothing");

  // ---- Retention: a record older than the window is pruned; a newer one stays.
  reset_store(true);
  note_job_source(400, 0x7000);
  note_job_textures(400, 100, window2, 1, slm.data());
  note_job_source(401, 0x7004);
  const std::uint64_t newer = 100 + kRetentionVblanks + 2;
  note_job_textures(401, newer, window2, 1, slm.data());
  check(find(0x7000) == nullptr, "a record past the retention window is pruned from the address table");
  check(find(0x7004) != nullptr, "a record inside the window stays");
  check(counters().records_pruned.load() >= 1, "the prune is counted");
  {
    // TASK-090 speed work (prefix prune): an address a newer job took over keeps the newer record when the older one
    // expires; the expired job's other address goes; the bytes held count only what stays.
    reset_store(true);
    note_job_source(410, 0x7100);
    note_job_source(410, 0x7104);
    note_job_textures(410, 200, window2, 1, slm.data());
    note_job_source(411, 0x7104);  // the same packet address posted again by a later job
    note_job_textures(411, 205, window2, 1, slm.data());
    note_job_source(412, 0x7108);
    note_job_textures(412, 200 + kRetentionVblanks + 1, window2, 1, slm.data());
    check(find(0x7100) == nullptr, "the expired job's own address is dropped");
    const std::shared_ptr<const JobTexture> taken = find(0x7104);
    check(taken != nullptr && taken->job == 411, "an address a newer job took over keeps the newer record");
    check(find(0x7108) != nullptr, "the newest job's address stays");
    check(counters().bytes_held.load() == 2u * window2[0].block_count * gt4::coregs3::vram::kBlockBytes,
          "the bytes held are the two records that stay");
  }

  // ---- The pending-source bound forgets the oldest unexecuted job instead of growing without limit.
  reset_store(true);
  for (std::uint32_t index = 0; index < kMaxPendingJobs + 8u; ++index)
    note_job_source(1000u + index, 0x8000u + index * 4u);
  check(counters().sources_dropped.load() != 0, "pending sources are bounded and the loss is counted");
  note_job_textures(1000, 40, window2, 1, slm.data());
  check(counters().jobs_unlinked.load() == 1, "a forgotten source makes its job unlinked");

  // ---- TASK-090 C0: the tap snapshot holds only the frame's own VBlanks. One address is reposted every VBlank by a new
  // job (as the game does), each job emitting one GIF record. The store keeps kRetentionVblanks of them; a snapshot that
  // walked them all exceeded kMaxSnapshotBytes on B-1 and left the live tables without any tapped state.
  reset_store(true);
  const std::uint8_t gif_payload[16] = {0x01, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  const std::uint32_t gif_offset = 0;
  const std::uint32_t gif_size = sizeof gif_payload;
  for (std::uint64_t vblank = 10; vblank <= 20; ++vblank) {
    const std::uint64_t job = 500 + vblank;
    note_job_source(job, 0x9000);
    note_job_stream(job, vblank, gif_payload, &gif_offset, &gif_size, 1);
    note_job_textures(job, vblank, window2, 1, slm.data());
  }
  std::vector<std::uint8_t> snapshot_data;
  std::vector<gt4::coregs3::TapFileRecord> snapshot_records;
  const bool snapshot =
      build_tap_snapshot(15, std::vector<std::uint32_t>{0x9000}, snapshot_data, snapshot_records, nullptr);
  check(snapshot, "the frame's snapshot is built");
  std::uint32_t source_records = 0, gif_records = 0;
  std::uint64_t source_job = 0, first_gif_vblank = ~0ull, last_gif_vblank = 0;
  for (const gt4::coregs3::TapFileRecord &record : snapshot_records) {
    if (record.kind == gt4::coregs3::kTapKindSource) {
      ++source_records;
      source_job = record.job;
    } else if (record.kind == gt4::coregs3::kTapKindGif) {
      ++gif_records;
      first_gif_vblank = record.vblank < first_gif_vblank ? record.vblank : first_gif_vblank;
      last_gif_vblank = record.vblank > last_gif_vblank ? record.vblank : last_gif_vblank;
    }
  }
  check(source_records == 1 && source_job == 516, "the source is the job the worker ran at frame + 1");
  check(gif_records == 2 && first_gif_vblank == 15 && last_gif_vblank == 16,
        "the snapshot holds the job's VBlank and the one before, not the whole retention window");

  // ---- TASK-090 ghost: the PATH2 SCANMSK writes join the snapshot after the records of the last job posted before them.
  // Three jobs (601..603) emit one record each; the EE sends SCANMSK 2 after job 601 and 0 after job 602 (twice: the
  // repeat is not stored). A write after a job outside the window (500) is dropped from the snapshot.
  reset_store(true);
  const auto scanmsk_packet = [](std::uint8_t value) {
    std::vector<std::uint8_t> packet(32, 0);
    packet[0] = 0x01;  // NLOOP 1
    packet[1] = 0x80;  // EOP
    packet[7] = 0x10;  // NREG 1, FLG PACKED
    packet[8] = 0x0E;  // REGS: A+D
    packet[16] = value;
    packet[24] = 0x22;  // SCANMSK
    return packet;
  };
  for (std::uint64_t job = 601; job <= 603; ++job) {
    note_job_source(job, static_cast<std::uint32_t>(0xA000u + (job - 601u) * 4u));
    note_job_stream(job, 30, gif_payload, &gif_offset, &gif_size, 1);
    note_job_textures(job, 30, window2, 1, slm.data());
  }
  const std::vector<std::uint8_t> scan3 = scanmsk_packet(3), scan2 = scanmsk_packet(2), scan0 = scanmsk_packet(0);
  note_path2(scan3.data(), scan3.size(), 500);
  note_path2(scan2.data(), scan2.size(), 601);
  note_path2(scan0.data(), scan0.size(), 602);
  note_path2(scan0.data(), scan0.size(), 602);
  check(counters().path2_scanmsk.load() == 3, "three SCANMSK changes are kept; the repeated 0 is not");
  snapshot_data.clear();
  snapshot_records.clear();
  check(build_tap_snapshot(30, std::vector<std::uint32_t>{0xA000, 0xA004, 0xA008}, snapshot_data, snapshot_records,
                           nullptr),
        "the ghost snapshot is built");
  std::vector<int> order;  // -1 a job record, else the SCANMSK value of a placed write
  for (const gt4::coregs3::TapFileRecord &record : snapshot_records) {
    if (record.kind != gt4::coregs3::kTapKindGif) continue;
    if (record.bytes == 32 && record.offset + 32 <= snapshot_data.size() && snapshot_data[record.offset + 24] == 0x22)
      order.push_back(snapshot_data[record.offset + 16]);
    else
      order.push_back(-1);
  }
  check(order == std::vector<int>({-1, 2, -1, 0, -1}),
        "SCANMSK 2 follows job 601's record and 0 follows job 602's; the out-of-window write is dropped");
  check(counters().path2_placed.load() == 2, "the two placed writes are counted");

  // ---- TASK-090 speed work: jobs with the same windows and the same bytes share one buffer (RecordBytes).
  {
    std::vector<std::uint8_t> shadow = make_slm();
    gt4::coregs3::vram::Window shared_windows[2] = {{0x0400u, 2u}, {0x0500u, 1u}};
    reset_store(true);
    const std::uint64_t shared_before = counters().share_shared.load();
    note_job_source(800, 0xC000);
    note_job_textures(800, 60, shared_windows, 2, shadow.data());
    note_job_source(801, 0xC004);
    note_job_textures(801, 60, shared_windows, 2, shadow.data());
    const std::shared_ptr<const JobTexture> a = find(0xC000), b = find(0xC004);
    check(a != nullptr && b != nullptr && b->texture.bytes.shares_with(a->texture.bytes),
          "a job with the same windows and bytes shares the earlier record's buffer");
    check(b != nullptr && b->texture.bytes == window_bytes(shadow, shared_windows, 2) && b->texture.label == 801u,
          "the shared record reads the windows' bytes and keeps its own job label");
    check(counters().share_shared.load() == shared_before + 1, "the share is counted");
    shadow[0x0500u * 256u + 17u] ^= 0xFFu;  // a byte of the second window changes
    note_job_source(802, 0xC008);
    note_job_textures(802, 60, shared_windows, 2, shadow.data());
    const std::shared_ptr<const JobTexture> c = find(0xC008);
    check(c != nullptr && !c->texture.bytes.shares_with(a->texture.bytes) &&
              c->texture.bytes == window_bytes(shadow, shared_windows, 2),
          "after a byte changes the job copies the new bytes");
    check(a->texture.bytes == window_bytes(make_slm(), shared_windows, 2), "the earlier records keep their bytes");
    gt4::coregs3::vram::Window other_windows[1] = {{0x0400u, 3u}};  // the same blocks as one window: another list
    note_job_source(803, 0xC00C);
    note_job_textures(803, 60, other_windows, 1, shadow.data());
    const std::shared_ptr<const JobTexture> d = find(0xC00C);
    check(d != nullptr && !d->texture.bytes.shares_with(c->texture.bytes), "another window list never shares");

    // The block identities decide when given: equal identities share without reading the bytes; a changed identity
    // copies.
    reset_store(true);
    std::vector<std::uint64_t> ids(gt4::coregs3::vram::kBlocksTotal);
    for (std::size_t index = 0; index < ids.size(); ++index) ids[index] = index + 1u;
    note_job_source(810, 0xC100);
    note_job_textures(810, 61, shared_windows, 2, shadow.data(), nullptr, 0, ids.data());
    note_job_source(811, 0xC104);
    note_job_textures(811, 61, shared_windows, 2, shadow.data(), nullptr, 0, ids.data());
    const std::shared_ptr<const JobTexture> e = find(0xC100), f = find(0xC104);
    check(e != nullptr && f != nullptr && f->texture.bytes.shares_with(e->texture.bytes),
          "equal block identities share");
    shadow[0x0400u * 256u] ^= 0x55u;
    ids[0x0400u] = 0x10000001u;  // the writer gave the block a new identity
    note_job_source(812, 0xC108);
    note_job_textures(812, 61, shared_windows, 2, shadow.data(), nullptr, 0, ids.data());
    const std::shared_ptr<const JobTexture> g = find(0xC108);
    check(g != nullptr && !g->texture.bytes.shares_with(e->texture.bytes) &&
              g->texture.bytes == window_bytes(shadow, shared_windows, 2),
          "a changed block identity copies the new bytes");

    // Copy on write: changing one holder of shared bytes leaves the other alone.
    gt4::coregs3::RecordBytes first{1, 2, 3};
    gt4::coregs3::RecordBytes second;
    second.share(first.shared());
    second[1] = 9;
    check(first == std::vector<std::uint8_t>({1, 2, 3}) && second == std::vector<std::uint8_t>({1, 9, 3}) &&
              !second.shares_with(first),
          "a write to shared bytes copies them first");
  }

  // ---- TASK-090 pace car wheels: the job-time target copies. The wheel texture the car job binds (TEX0 0x598007EC0:
  // base 0x3EC0, width 1, CT32, 64x64) asks for a 64x64 copy from the origin; a palette texture asks for none.
  {
    const std::uint64_t wheel_tex0 = 0x598007EC0ull;
    const JobTargetCopy request = job_target_request(wheel_tex0);
    check(request.bp == 0x3EC0u && request.bw == 1u && request.psm == 0u && request.x0 == 0u && request.y0 == 0u &&
              request.width == 64u && request.height == 64u,
          "the wheel TEX0 asks for base 0x3EC0, width 1, CT32, 64x64 from the origin");
    check(job_target_wanted(wheel_tex0), "a CT32 texture is copied before its job");
    check(!job_target_wanted(wheel_tex0 | (0x14ull << 20)), "a PSMT4 texture is not");
    check(job_target_request(0xFFFFFFFFFull).width == 1024u, "TW past 10 is clamped to the GS maximum");

    reset_store(true);
    note_job_source(700, 0xB000);
    JobTargetCopy copies[2] = {request, job_target_request(0x620012BC0ull)};  // the wheel and the 256x256 env map
    copies[0].image = 11;
    copies[0].view = 12;
    copies[1].image = 21;
    copies[1].view = 22;
    note_job_textures(700, 50, window2, 1, slm.data(), copies, 2);
    const std::shared_ptr<const JobTexture> car = find(0xB000);
    check(car != nullptr && car->target_copies.size() == 2, "the job record keeps both target copies");
    if (car != nullptr) {
      const JobTargetCopy *wheel = find_job_target_copy(*car, wheel_tex0, 0, 0, 64, 64);
      check(wheel != nullptr && wheel->view == 12u, "the wheel texture finds the wheel copy");
      check(find_job_target_copy(*car, wheel_tex0, 0, 0, 32, 32) == wheel, "a part of the rectangle finds it too");
      check(find_job_target_copy(*car, wheel_tex0, 32, 32, 64, 64) == nullptr,
            "a rectangle past the copied one finds nothing (its texels were not copied)");
      check(find_job_target_copy(*car, wheel_tex0 + 0x20u, 0, 0, 64, 64) == nullptr,
            "another base finds nothing (memory decode stays)");
      check(find_job_target_copy(*car, (wheel_tex0 & ~(0x3Full << 14)) | (2ull << 14), 0, 0, 64, 64) == nullptr,
            "another buffer width finds nothing");
      check(find_job_target_copy(*car, wheel_tex0 | (0x14ull << 20), 0, 0, 64, 64) == nullptr,
            "another format finds nothing");
      const JobTargetCopy *env = find_job_target_copy(*car, 0x620012BC0ull, 0, 0, 256, 256);
      check(env != nullptr && env->view == 22u, "the environment map finds its own copy");
    }
    note_job_source(701, 0xB004);
    note_job_textures(701, 50, window2, 1, slm.data());
    const std::shared_ptr<const JobTexture> plain = find(0xB004);
    check(plain != nullptr && plain->target_copies.empty() &&
              find_job_target_copy(*plain, wheel_tex0, 0, 0, 64, 64) == nullptr,
          "a job without copies (GT4_COREGS3_JOB_TARGET_COPY=0) finds none: the memory decode stays");
    note_job_target_copy(nullptr);
    note_job_target_copy("not_this_vblank");
    note_job_target_copy("ring_full");
    check(counters().target_copies.load() == 1 && counters().target_copy_not_this_vblank.load() == 1 &&
              counters().target_copy_other.load() == 1,
          "made and refused copies are counted by reason");
  }

  if (failures == 0) {
    std::printf("coregs3_live_world: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "coregs3_live_world: %d check(s) failed\n", failures);
  return 1;
}
