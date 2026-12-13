// TASK-090 CoreGS 3.0: the offline world pass's item selection rule.
//
// The selected picture is the sky (PassId 2), the far underlay (3) and the main-view course (5). Inside the course pass
// the measured world families are drawn: the ITOP 0x0080 main view and, since the TASK-090 world-families round, the
// 0xB08 nine-qword lighting family, the 0x00A0 two-key morph family and the 0x1278 body pre-pass family. Since format
// version 6 the 0x00A0 items are blended with the draw's captured morph factor instead of substituted; an item without
// the factor keeps the accepted first-key substitution the world-families round counted. Every item must
// pass the shape decoder's family/channel rule (WorldShapeStatus) and its GS state must carry the main-view XYOFFSET
// 0x6C08/0x7208. Since the TASK-090 wet-reflection round the captured reflection pass (PassId 7) is selected too: its
// main-view items are the wet-road reflection-model quads (ITOP 0x0080, the same state rule); its mirror-view items
// (XYOFFSET 0x7C08/0x7C08) stay excluded because they belong to the reflection target's own coordinate system. Every
// other outcome is an explicit, counted exclusion: another dispatch, an item whose shape rule refuses it, an item with
// no position channel, an item with no tapped GS state, and the mirror/second-view items (0x7C08/0x7808 and
// 0x7C08/0x7C08). This unit keeps the rule in one reviewable place so the tool and its fixture cannot drift; it never
// guesses an item into the picture.
#pragma once

#include <cstdint>

#include "coregs3_scene.hpp"
#include "coregs3_shape.hpp"

namespace gt4::coregs3 {

enum class WorldExclusion : std::uint8_t {
  none = 0,
  not_world_pass,
  itop_other,
  shape_refused,
  no_position,
  no_state,
  mirror,
};
const char *world_exclusion_name(WorldExclusion exclusion) noexcept;

// The measured main-view GS XYOFFSET register word (OFX in the low 32 bits, OFY in the high 32).
inline constexpr std::uint64_t kMainViewXyOffset = 0x0000720800006C08ull;

struct WorldItemInput {
  std::uint32_t pass = 0;          // PassId
  std::uint32_t dispatch = 0;      // (run_itop & 0x3FF) * 8; 0 when the run pair is invalid
  bool run_valid = false;
  bool has_position = false;       // the shape scan found a descriptor position array
  // The item's measured world family and channel coverage (coregs3_shape.hpp, world_shape_status). An item whose
  // family rule refuses it is excluded and counted; the status name is the refusal reason in the tool's report.
  // morph_uv_first_key and morph_colour_first_key are accepted substitutions: the geometry is exact and the
  // differing UV/colour key uses the first key, counted by the tool.
  WorldShapeStatus shape_status = WorldShapeStatus::ok;
  bool state_known = false;        // the tap paired the item with a state record (TEST/ALPHA/FRAME/ZBUF/XYOFFSET)
  bool xyoffset_known = false;
  std::uint64_t xyoffset = 0;
  bool test_known = false;
  std::uint64_t test = 0;
  // The paired tapped record's TEST was 0 (ZTST NEVER): the "no-state" item the pass journal must not resurrect.
  bool test_zero = false;
  // TASK-090 wet look (the live present): a reflection-pass item may run any program the course rule accepts. The
  // reflection pass re-draws course geometry with its own state (the road's alpha mask), and on Cote d'Azur that is
  // 0x0B48, 0x0EA0 and 0x10A8, not the 0x0080 the offline S2 capture measured. Off (the offline rule) by default.
  bool reflection_course_programs = false;
};

// The selection of one captured item. `none` means the item is drawn; every other value is a counted exclusion.
// TASK-090 C0 (L5-COREGS3.md at git 1fbd6bf5): the dispatch an item's program is decoded as. GT4_COREGS3_MORPH_ALIAS=<hex>
// [,<hex>...] decodes the named programs as the two-key morph family 0x00A0 (same VIF layout: position, UV and colour
// keys at 0x00/0x20, 0x40/0x60, 0x80/0xA0); any other dispatch is returned unchanged. An experiment until measured.
std::uint32_t world_program_dispatch(std::uint32_t raw_dispatch) noexcept;
// TASK-090 C0 diagnostic: GT4_COREGS3_WORLD_EXTRA_DISPATCH lets a program through the world rule as the main view.
bool experimental_world_dispatch(std::uint32_t dispatch) noexcept;

WorldExclusion world_item_exclusion(const WorldItemInput &item) noexcept;
// TASK-090 (Citta di Aria, L5-COREGS3.md at git 1fbd6bf5): the course rule selects program 0x0B48 (a lighting pre-pass into
// the main view's output; colour from the emitted stream). GT4_COREGS3_WORLD_0B48=0 excludes it again, as before this
// fix. One process-wide setting.
void set_world_program_0b48(bool enabled) noexcept;
// TASK-090: GT4_COREGS3_WORLD_EXCLUDE=<hex>[,<hex>...] excludes the listed course programs again (the A/B of each
// program admitted after 0x0B48: 0x0E60, 0x10A8, and any later one).
bool world_program_excluded(std::uint32_t dispatch) noexcept;
bool world_program_0b48() noexcept;

}  // namespace gt4::coregs3
