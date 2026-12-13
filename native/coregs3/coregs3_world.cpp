// TASK-090 CoreGS 3.0: the world item selection rule. See coregs3_world.hpp.
#include "coregs3_world.hpp"

#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace gt4::coregs3 {

const char *world_exclusion_name(WorldExclusion exclusion) noexcept {
  switch (exclusion) {
  case WorldExclusion::none: return "selected";
  case WorldExclusion::not_world_pass: return "not-world-pass";
  case WorldExclusion::itop_other: return "itop-other";
  case WorldExclusion::shape_refused: return "shape-refused";
  case WorldExclusion::no_position: return "no-position";
  case WorldExclusion::no_state: return "no-state";
  case WorldExclusion::mirror: return "mirror-view";
  }
  return "unknown";
}

// TASK-090 C0 diagnostic (L5-COREGS3.md at git 1fbd6bf5): GT4_COREGS3_WORLD_EXTRA_DISPATCH=<hex>[,<hex>...] lets course
// items of a program the rule does not know through, decoded as the main view. An experiment to measure a program
// family; never a default.
namespace {
std::atomic<bool> g_world_program_0b48{true};
}  // namespace

void set_world_program_0b48(bool enabled) noexcept { g_world_program_0b48.store(enabled); }

bool world_program_excluded(std::uint32_t dispatch) noexcept {
  static const std::vector<std::uint32_t> excluded = [] {
    std::vector<std::uint32_t> list;
    if (const char *text = std::getenv("GT4_COREGS3_WORLD_EXCLUDE")) {
      const char *cursor = text;
      while (*cursor != '\0') {
        char *end = nullptr;
        const unsigned long value = std::strtoul(cursor, &end, 16);
        if (end == cursor) break;
        list.push_back(static_cast<std::uint32_t>(value));
        cursor = *end == ',' ? end + 1 : end;
      }
      std::fprintf(stderr, "[coregs3] world rule: programs excluded again %s\n", text);
    }
    return list;
  }();
  for (const std::uint32_t value : excluded)
    if (value == dispatch) return true;
  return false;
}
bool world_program_0b48() noexcept { return g_world_program_0b48.load(); }

bool experimental_world_dispatch(std::uint32_t dispatch) noexcept {
  static const std::vector<std::uint32_t> extra = [] {
    std::vector<std::uint32_t> list;
    if (const char *text = std::getenv("GT4_COREGS3_WORLD_EXTRA_DISPATCH")) {
      const char *cursor = text;
      while (*cursor != '\0') {
        char *end = nullptr;
        const unsigned long value = std::strtoul(cursor, &end, 16);
        if (end == cursor) break;
        list.push_back(static_cast<std::uint32_t>(value));
        cursor = *end == ',' ? end + 1 : end;
      }
      std::fprintf(stderr, "[coregs3] world rule: experimental programs %s (decoded as the main view)\n", text);
    }
    return list;
  }();
  return std::find(extra.begin(), extra.end(), dispatch) != extra.end();
}

std::uint32_t world_program_dispatch(std::uint32_t raw_dispatch) noexcept {
  // <hex>[:<hex>] pairs: the program and the family it is decoded as (default the morph 0x00A0).
  static const std::vector<std::pair<std::uint32_t, std::uint32_t>> aliases = [] {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> list;
    if (const char *text = std::getenv("GT4_COREGS3_MORPH_ALIAS")) {
      const char *cursor = text;
      while (*cursor != '\0') {
        char *end = nullptr;
        const unsigned long value = std::strtoul(cursor, &end, 16);
        if (end == cursor) break;
        unsigned long target = 0x00A0u;
        if (*end == ':') {
          const char *target_text = end + 1;
          target = std::strtoul(target_text, &end, 16);
          if (end == target_text) break;
        }
        list.emplace_back(static_cast<std::uint32_t>(value), static_cast<std::uint32_t>(target));
        cursor = *end == ',' ? end + 1 : end;
      }
      std::fprintf(stderr, "[coregs3] world program aliases %s (experiment)\n", text);
    }
    return list;
  }();
  for (const auto &[program, family] : aliases)
    if (program == raw_dispatch) return family;
  return raw_dispatch;
}

WorldExclusion world_item_exclusion(const WorldItemInput &item) noexcept {
  if (item.pass != kPassSky && item.pass != kPassFarUnderlay && item.pass != kPassCourse &&
      item.pass != kPassReflection)
    return WorldExclusion::not_world_pass;
  if (item.pass == kPassSky || item.pass == kPassFarUnderlay) {
    // The sky and far-underlay draws are entirely in the picture; their items are not filtered by program.
    return item.has_position ? WorldExclusion::none : WorldExclusion::no_position;
  }
  if (item.pass == kPassReflection) {
    // TASK-090 wet reflection: the captured pass's 3D items are the reflection-model quads the VU1 runs through the
    // main-view passthrough program (ITOP 0x0080). The main-view items carry the main-view XYOFFSET and are drawn at
    // their captured projection; the two mirror-view quads (XYOFFSET 0x7C08/0x7C08) belong to the reflection target's
    // own coordinate system and would land in the wrong place in this picture, so they stay counted exclusions. Every
    // item needs its tapped state (the pass writes destination alpha or RGB only through FRAME.FBMSK, and the state
    // names which) and a non-zero TEST, exactly the course rule.
    if (!item.run_valid) return WorldExclusion::itop_other;
    if (item.dispatch != 0x0080u) {
      if (!item.reflection_course_programs) return WorldExclusion::itop_other;
      WorldItemInput course = item;  // the course rule decides the program; its later checks are this pass's own
      course.pass = kPassCourse;
      return world_item_exclusion(course);
    }
    if (!item.has_position) return WorldExclusion::no_position;
    if (item.shape_status != WorldShapeStatus::ok && item.shape_status != WorldShapeStatus::morph_uv_first_key &&
        item.shape_status != WorldShapeStatus::morph_colour_first_key &&
        item.shape_status != WorldShapeStatus::emitted_attributes &&
        item.shape_status != WorldShapeStatus::morph_single_key)
      return WorldExclusion::shape_refused;
    if (!item.state_known || !item.xyoffset_known) return WorldExclusion::no_state;
    if (item.xyoffset != kMainViewXyOffset) return WorldExclusion::mirror;
    if (item.test_zero) return WorldExclusion::no_state;
    if (!item.test_known || item.test == 0) return WorldExclusion::no_state;
    return WorldExclusion::none;
  }
  if (!item.run_valid) return WorldExclusion::itop_other;
  switch (item.dispatch) {
  case 0x0B08u:  // the nine-qword first-power glass/lamp family
  case 0x00A0u:  // the two-key morph family
  case 0x1278u:  // the float/normal pre-pass into the body/paint output
  case 0x0080u:  // the main view
  case 0x14F8u:  // TASK-090 C0: the main view's layout, or the morph's two keys (coregs3_shape.cpp resolve_world_dispatch)
  case 0x1508u:  // TASK-090 C0: the sky's three-qword gain program, High Speed Ring's course geometry too
  case 0x12C8u:  // TASK-090 C0: High Speed Ring's main course program, the main view's layout with a V3-32 UV array
  case 0x0EA0u:  // TASK-090 C0: High Speed Ring's point-lit course program (bridge, grandstands): the main view's layout
    break;
  case 0x0B48u:  // TASK-090: Citta di Aria's course program (a directional-light pre-pass): the main view's layout
    if (!world_program_0b48()) return WorldExclusion::itop_other;
    if (world_program_excluded(item.dispatch)) return WorldExclusion::itop_other;
    break;
  case 0x0E60u:  // TASK-090: Tsukuba's and the Nordschleife's lit course program: the main view's layout, emitted colour
  case 0x10A8u:  // TASK-090: Tokyo R246's environment-mapped course items: main-view positions, emitted colour and UV
  case 0x0B28u:  // TASK-090: Tsukuba's two-key course program, accepted when both keys are equal (the shape rule)
  case 0x0118u:  // TASK-090: the Beginner course's lit course program (the same packets as the main view, emitted colour)
  case 0x0CA8u:  // TASK-090: New York's specular-lit course program (road, barriers): the main view's layout, emitted colour
    if (world_program_excluded(item.dispatch)) return WorldExclusion::itop_other;
    break;
  default:
    if (experimental_world_dispatch(item.dispatch)) break;
    return WorldExclusion::itop_other;
  }
  if (!item.has_position) return WorldExclusion::no_position;
  if (item.shape_status != WorldShapeStatus::ok && item.shape_status != WorldShapeStatus::morph_uv_first_key &&
      item.shape_status != WorldShapeStatus::morph_colour_first_key &&
        item.shape_status != WorldShapeStatus::emitted_attributes &&
        item.shape_status != WorldShapeStatus::morph_single_key)
    return WorldExclusion::shape_refused;
  if (!item.state_known || !item.xyoffset_known) return WorldExclusion::no_state;
  if (item.xyoffset != kMainViewXyOffset) return WorldExclusion::mirror;
  if (item.test_zero) return WorldExclusion::no_state;
  if (!item.test_known || item.test == 0) return WorldExclusion::no_state;
  return WorldExclusion::none;
}

}  // namespace gt4::coregs3
