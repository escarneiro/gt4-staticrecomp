// MIT License. Copyright (c) 2026 GT4Recomp contributors.
//
// TASK-090 speed work: CPU checks of the persistent texture atlas (hw_coregs3_atlas.hpp), no GPU involved.
//   - the shelf allocator keeps every rectangle inside the atlas and apart from every other, merges released spans and
//     gives an emptied shelf's rows back;
//   - a texture keeps its entry and serial across builds;
//   - a full atlas evicts only entries last used before the pinned build (the drawn build's and the current build's
//     entries stay), oldest first, and refuses when nothing may be evicted;
//   - a random sequence of builds never leaves two live entries overlapping.

#include "coregs3/hw_coregs3_atlas.hpp"

#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {

using gt4::hw::coregs3::AtlasEntry;
using gt4::hw::coregs3::AtlasKey;
using gt4::hw::coregs3::AtlasRect;
using gt4::hw::coregs3::AtlasShelves;
using gt4::hw::coregs3::PersistentAtlas;

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

bool overlap(const AtlasRect &a, const AtlasRect &b) {
  return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

AtlasKey key_of(std::uint64_t pixels, std::uint32_t width, std::uint32_t height) {
  AtlasKey key;
  key.pixels = pixels;
  key.width = width;
  key.height = height;
  return key;
}

void shelves() {
  AtlasShelves atlas(64, 64);
  AtlasRect a, b, c, d;
  check(atlas.allocate(32, 16, a) && atlas.allocate(32, 13, b), "two 16-row textures fit one shelf");
  check(a.y == b.y && a.x == 0 && b.x == 32, "same height class: side by side on one shelf");
  check(atlas.allocate(8, 32, c) && c.y == 16, "a taller class opens the next shelf");
  check(!atlas.allocate(65, 8, d), "wider than the atlas is refused");
  check(atlas.free_rows() == 64 - 16 - 32, "free rows after two shelves");
  atlas.release(a);
  check(atlas.allocate(32, 16, d) && d.x == 0 && d.y == a.y, "a released span is reused");
  atlas.release(d);
  atlas.release(b);
  check(atlas.shelf_count() == 1 && atlas.free_rows() == 64 - 32, "an emptied shelf gives its rows back");
  atlas.release(c);
  check(atlas.shelf_count() == 0 && atlas.free_rows() == 64, "every row free again, merged");
  AtlasRect full;
  check(atlas.allocate(64, 64, full), "the merged rows hold a full-size texture");
}

void persistence() {
  PersistentAtlas atlas(64, 64);
  AtlasEntry *first = atlas.place(key_of(1, 32, 32), 1, 0);
  check(first != nullptr, "placed in build 1");
  const std::uint64_t serial = first->serial;
  const AtlasRect rect = first->rect;
  AtlasEntry *again = atlas.use(key_of(1, 32, 32), 2);
  check(again != nullptr && again->serial == serial && again->rect.x == rect.x && again->rect.y == rect.y,
        "build 2 finds the same entry, serial and place");
  check(atlas.use(key_of(1, 32, 16), 2) == nullptr, "another size is another texture");
  AtlasKey unique = key_of(1, 32, 32);
  unique.unique = 7;
  check(atlas.use(unique, 2) == nullptr, "a unique key never shares");
}

void eviction() {
  // 64x64: four 32x32 textures fill it.
  PersistentAtlas atlas(64, 64);
  check(atlas.place(key_of(1, 32, 32), 1, 0) && atlas.place(key_of(2, 32, 32), 1, 0), "build 1: textures 1, 2");
  check(atlas.place(key_of(3, 32, 32), 2, 1) && atlas.place(key_of(4, 32, 32), 2, 1), "build 2: textures 3, 4");
  // Build 3 draws while build 2 is pinned: texture 1 is used again by build 3, texture 2 was last used by build 1.
  check(atlas.use(key_of(1, 32, 32), 3) != nullptr, "build 3 uses texture 1");
  AtlasEntry *fifth = atlas.place(key_of(5, 32, 32), 3, 2);
  check(fifth != nullptr, "build 3 places texture 5 by evicting");
  check(atlas.evicted == 1, "exactly one entry evicted");
  check(atlas.use(key_of(2, 32, 32), 3) == nullptr, "the evicted one is texture 2 (last used before the pinned build)");
  check(atlas.use(key_of(3, 32, 32), 3) && atlas.use(key_of(4, 32, 32), 3), "the pinned build's textures stay");
  // Now everything is used by build 3 (current) or build 2 (pinned): nothing may go.
  check(atlas.place(key_of(6, 32, 32), 3, 2) == nullptr && atlas.refused == 1, "refused when only pinned remain");
  // Build 4 with build 3 pinned: texture 1, 3, 4, 5 all used by build 3, so still refused.
  check(atlas.place(key_of(6, 32, 32), 4, 3) == nullptr, "build 3's textures are pinned for build 4");
  // Build 5 with build 4 pinned (build 4 used only texture 5): texture 1 goes first (oldest last use 3, same as the
  // others; any of them is allowed), and the new one gets a new serial.
  check(atlas.use(key_of(5, 32, 32), 4) != nullptr, "build 4 uses texture 5");
  AtlasEntry *sixth = atlas.place(key_of(6, 32, 32), 5, 4);
  check(sixth != nullptr && sixth->serial != fifth->serial, "build 5 places texture 6 with a new serial");
  check(atlas.use(key_of(5, 32, 32), 5) != nullptr, "texture 5 (used by the pinned build 4) stays");
}

void random_builds() {
  PersistentAtlas atlas(512, 512);
  std::mt19937 random(12345);
  const std::uint32_t sizes[] = {8, 16, 24, 32, 48, 64, 96, 128};
  std::uint64_t pinned = 0;
  for (std::uint64_t build = 1; build <= 400; ++build) {
    const int textures = 20 + static_cast<int>(random() % 40);
    for (int index = 0; index < textures; ++index) {
      const std::uint64_t pixels = 1 + random() % 300;  // a pool of 300 textures, many reused across builds
      const std::uint32_t width = sizes[pixels % 8], height = sizes[(pixels / 8) % 8];
      const AtlasKey key = key_of(pixels, width, height);
      if (atlas.use(key, build) == nullptr) atlas.place(key, build, pinned);
    }
    std::vector<AtlasRect> rects;
    atlas.for_each([&](const AtlasKey &, const AtlasEntry &entry) {
      check(entry.rect.x + entry.rect.width <= 512 && entry.rect.y + entry.rect.height <= 512, "inside the atlas");
      rects.push_back(entry.rect);
    });
    for (std::size_t a = 0; a < rects.size(); ++a)
      for (std::size_t b = a + 1; b < rects.size(); ++b)
        if (overlap(rects[a], rects[b])) {
          check(false, "two live entries overlap");
          return;
        }
    if (random() % 4 != 0) pinned = build;  // sometimes a build is skipped (never drawn): the pin stays older
  }
  check(atlas.evicted > 0, "the random builds needed evictions");
}

}  // namespace

int main() {
  shelves();
  persistence();
  eviction();
  random_builds();
  if (failures != 0) {
    std::fprintf(stderr, "%d atlas checks failed\n", failures);
    return 1;
  }
  std::printf("persistent atlas checks passed\n");
  return 0;
}
