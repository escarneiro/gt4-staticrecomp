// TASK-090 speed work: the persistent texture atlas of the CoreGS 3.0 present layer (CPU side only).
//
// Each build of the live layer used to pack every decoded texture it drew into a fresh 4096-wide image (shelf rows of
// the tallest texture) and the presentation tick copied the whole used rectangle (about 4096x1984, 32 MB on Tokyo R246)
// into the staging buffer and uploaded it to the GPU, every build. Most textures are the same from one build to the
// next. Here a texture keeps its place across builds, keyed by its decoded pixels, and only the textures the GPU image
// does not hold yet are uploaded.
//
//   * AtlasShelves: a shelf allocator over the atlas rectangle. A shelf is a full-width row whose height is the
//     texture height rounded up to 8 (every measured GT4 texture height is a multiple of 8); free spans inside a shelf
//     and free row spans between shelves are merged when released, and a shelf that empties returns its rows.
//   * PersistentAtlas: the placed textures by key. A texture used by a build is marked with that build's serial. When
//     the atlas is full, textures last used before the pinned build (the build the ticks draw) are evicted, oldest
//     first, until the new texture fits; the pinned build's and the current build's textures are never evicted, so the
//     GPU image keeps every texture the drawn build samples. Every placement gets a new serial, which is how the
//     uploader tells whether the GPU already holds a rectangle's pixels.
//
// No Vulkan here: the present layer owns the pixel mirror, the staging copy and the upload.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace gt4::hw::coregs3 {

struct AtlasRect {
  std::uint32_t x = 0, y = 0, width = 0, height = 0;
};

class AtlasShelves {
 public:
  AtlasShelves(std::uint32_t width, std::uint32_t height) : width_(width), height_(height) {
    if (height != 0) rows_.push_back({0, height});
  }

  // The shelf height a texture of `height` rows uses.
  static std::uint32_t shelf_height(std::uint32_t height) { return (height + 7u) & ~7u; }

  // Places a width x height rectangle: first fit in a shelf of its height class, else a new shelf from the free rows.
  bool allocate(std::uint32_t width, std::uint32_t height, AtlasRect &out) {
    if (width == 0 || height == 0 || width > width_ || shelf_height(height) > height_) return false;
    const std::uint32_t class_height = shelf_height(height);
    for (Shelf &shelf : shelves_) {
      if (shelf.height != class_height) continue;
      std::uint32_t x = 0;
      if (take_span(shelf.free, width, x)) {
        out = {x, shelf.y, width, height};
        return true;
      }
    }
    std::uint32_t y = 0;
    if (!take_span(rows_, class_height, y)) return false;
    Shelf shelf;
    shelf.y = y;
    shelf.height = class_height;
    shelf.free.push_back({0, width_});
    std::uint32_t x = 0;
    take_span(shelf.free, width, x);
    shelves_.push_back(std::move(shelf));
    out = {x, y, width, height};
    return true;
  }

  // Returns a rectangle allocate() gave. A shelf left empty gives its rows back.
  void release(const AtlasRect &rect) {
    for (std::size_t index = 0; index < shelves_.size(); ++index) {
      Shelf &shelf = shelves_[index];
      if (shelf.y != rect.y) continue;
      insert_span(shelf.free, {rect.x, rect.width});
      if (shelf.free.size() == 1 && shelf.free[0].start == 0 && shelf.free[0].length == width_) {
        insert_span(rows_, {shelf.y, shelf.height});
        shelves_.erase(shelves_.begin() + static_cast<std::ptrdiff_t>(index));
      }
      return;
    }
  }

  std::size_t shelf_count() const { return shelves_.size(); }
  // The rows no shelf holds (for the fixture).
  std::uint32_t free_rows() const {
    std::uint32_t rows = 0;
    for (const Span &span : rows_) rows += span.length;
    return rows;
  }

 private:
  struct Span {
    std::uint32_t start = 0, length = 0;
  };
  struct Shelf {
    std::uint32_t y = 0, height = 0;
    std::vector<Span> free;  // sorted by start, never adjacent
  };

  // First fit: takes `length` from the front of the first span long enough.
  static bool take_span(std::vector<Span> &spans, std::uint32_t length, std::uint32_t &start) {
    for (std::size_t index = 0; index < spans.size(); ++index) {
      Span &span = spans[index];
      if (span.length < length) continue;
      start = span.start;
      span.start += length;
      span.length -= length;
      if (span.length == 0) spans.erase(spans.begin() + static_cast<std::ptrdiff_t>(index));
      return true;
    }
    return false;
  }

  // Inserts a free span in order and merges it with its neighbours.
  static void insert_span(std::vector<Span> &spans, Span span) {
    auto at = std::lower_bound(spans.begin(), spans.end(), span.start,
                               [](const Span &a, std::uint32_t start) { return a.start < start; });
    at = spans.insert(at, span);
    if (at + 1 != spans.end() && at->start + at->length == (at + 1)->start) {
      at->length += (at + 1)->length;
      spans.erase(at + 1);
    }
    if (at != spans.begin() && (at - 1)->start + (at - 1)->length == at->start) {
      (at - 1)->length += at->length;
      spans.erase(at);
    }
  }

  std::uint32_t width_ = 0, height_ = 0;
  std::vector<Shelf> shelves_;
  std::vector<Span> rows_;  // free rows between shelves, sorted, merged
};

// The identity of one placed texture: its decoded pixels (the table's content key: with the live options a 64-bit hash
// of the decoded RGBA8, palette applied) and size. `unique` is non-zero for a placement that must never be shared (a
// rectangle a GPU copy overwrites, or a texture with no pixel key): each such use gets its own entry.
struct AtlasKey {
  std::uint64_t pixels = 0;
  std::uint64_t palette = 0;
  std::uint32_t width = 0, height = 0;
  std::uint64_t unique = 0;
  bool operator==(const AtlasKey &) const = default;
};

struct AtlasKeyHash {
  std::size_t operator()(const AtlasKey &key) const noexcept {
    std::uint64_t h = key.pixels * 0x9E3779B97F4A7C15ull;
    h ^= key.palette + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
    h ^= (static_cast<std::uint64_t>(key.width) << 32 | key.height) + (h << 6) + (h >> 2);
    h ^= key.unique + (h << 6) + (h >> 2);
    return static_cast<std::size_t>(h);
  }
};

struct AtlasEntry {
  AtlasRect rect;
  std::uint64_t serial = 0;      // new for every placement (the uploader's residency key)
  std::uint64_t last_build = 0;  // the newest build that used it
  std::uint32_t alpha_min = 0, alpha_max = 255;  // level-0 alpha span, filled by the caller after placing
};

class PersistentAtlas {
 public:
  PersistentAtlas(std::uint32_t width, std::uint32_t height) : shelves_(width, height) {}

  // The entry of `key`, marked as used by `build`; null when the texture is not placed.
  AtlasEntry *use(const AtlasKey &key, std::uint64_t build) {
    const auto found = entries_.find(key);
    if (found == entries_.end()) return nullptr;
    found->second.last_build = std::max(found->second.last_build, build);
    return &found->second;
  }

  // Places a new texture for `build`. When the atlas is full, entries last used before `pinned_build` are evicted,
  // oldest first, until it fits. Null when it does not fit even then (the caller counts the refusal).
  AtlasEntry *place(const AtlasKey &key, std::uint64_t build, std::uint64_t pinned_build) {
    AtlasRect rect;
    if (!shelves_.allocate(key.width, key.height, rect)) {
      std::vector<std::pair<std::uint64_t, AtlasKey>> candidates;
      for (const auto &[entry_key, entry] : entries_)
        if (entry.last_build < pinned_build && entry.last_build < build) candidates.emplace_back(entry.last_build, entry_key);
      std::sort(candidates.begin(), candidates.end(),
                [](const auto &a, const auto &b) { return a.first < b.first; });
      bool fitted = false;
      for (const auto &[last_build, entry_key] : candidates) {
        (void)last_build;
        const auto found = entries_.find(entry_key);
        shelves_.release(found->second.rect);
        entries_.erase(found);
        ++evicted;
        if (shelves_.allocate(key.width, key.height, rect)) {
          fitted = true;
          break;
        }
      }
      if (!fitted) {
        ++refused;
        return nullptr;
      }
    }
    AtlasEntry &entry = entries_[key];
    entry.rect = rect;
    entry.serial = next_serial_++;
    entry.last_build = build;
    ++placed;
    return &entry;
  }

  std::size_t size() const { return entries_.size(); }
  // Visits every placed entry (the fixture's overlap check).
  template <typename Visit>
  void for_each(Visit visit) const {
    for (const auto &[key, entry] : entries_) visit(key, entry);
  }
  const AtlasShelves &shelves() const { return shelves_; }

  std::uint64_t placed = 0, evicted = 0, refused = 0;

 private:
  AtlasShelves shelves_;
  std::unordered_map<AtlasKey, AtlasEntry, AtlasKeyHash> entries_;
  std::uint64_t next_serial_ = 1;
};

}  // namespace gt4::hw::coregs3
