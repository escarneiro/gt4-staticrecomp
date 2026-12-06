// TASK-090 CoreGS 3.0, C0: controls for the car pairing's memory across texture re-packs (CarPairMemory).
//
// The measured High Speed Ring sequence pins the rule: a record's key moved 0x3080 -> 0x3000 at frame VBlank 4489 and
// 0x3000 -> 0x2FE0 at 4490; the paired streams lag, so a stream emitted at VBlank v carries the newest key that appeared
// before v (4487 and 4488: 0x3080, 4490: 0x3000, 4491: 0x2FE0), and the oldest kept key when none did.
#include <cstdint>
#include <cstdio>

#include "coregs3_texture_frame.hpp"

namespace {

using gt4::coregs3::CarPairMemory;

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

}  // namespace

int main() {
  CarPairMemory::Entry entry;
  entry.note(0x3080, 4300);
  check(entry.count == 1, "a first key is kept");
  check(entry.key_for(4200) == 0x3080, "a stream older than the only key gets that key");
  entry.note(0x3080, 4488);
  check(entry.count == 1 && entry.since[0] == 4300, "the same key again changes nothing");

  // Two re-packs in a row (the measured VBlanks 4489 and 4490).
  entry.note(0x3000, 4489);
  entry.note(0x2FE0, 4490);
  check(entry.count == 3, "each new key is kept");
  check(entry.key_for(4487) == 0x3080, "stream 4487 still draws from the first address");
  check(entry.key_for(4488) == 0x3080, "stream 4488 still draws from the first address");
  check(entry.key_for(4489) == 0x3080, "stream 4489 still draws from the first address");
  check(entry.key_for(4490) == 0x3000, "stream 4490 draws from the second address");
  check(entry.key_for(4491) == 0x2FE0, "stream 4491 draws from the newest address");
  check(entry.key_for(9999) == 0x2FE0, "a later stream draws from the newest address");

  // The history is bounded: the oldest key falls out, and a stream older than every kept key gets the oldest kept one.
  entry.note(0x2FC0, 4500);
  entry.note(0x2FA0, 4510);
  check(entry.count == CarPairMemory::kHistory, "the history holds at most kHistory keys");
  check(entry.keys[CarPairMemory::kHistory - 1] == 0x3000, "the oldest key fell out");
  check(entry.key_for(4000) == 0x3000, "a very old stream gets the oldest kept key");
  check(entry.key_for(4505) == 0x2FC0, "a stream between two changes gets the earlier one's key");

  if (failures == 0) std::printf("coregs3 car pair memory fixture: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
