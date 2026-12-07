// MIT License. Copyright (c) 2026 GT4Recomp contributors.
// Written from the GS rules in docs/hw-renderer-spec (chapters 08 and 14) and the live car stage (coregs3_car.frag), clean
// room (decision 0069).
//
// TASK-090 milestone C1: synthetic raster tests of the CoreGS 3.0 present layer's car path, with no game involved. Each
// scene draws a few untextured rectangles (two triangles each, edges on whole pixels so no pixel centre lies on an edge,
// flat colour and depth) through PresentLayer::draw_raster_test, which runs the live recording path (draw_tick: depth
// pre-pass, alpha test, DATE, blend, FBMSK, interlock where the device has it), and compares every pixel of the R32_UINT
// result with a CPU reference of the GS rules:
//   - depth 1/w with GEQUAL; a fragment that fails the alpha test (AFAIL KEEP) or DATE writes neither colour nor depth;
//   - ALPHA ((A - B) * C >> 7) + D per channel, clamped (COLCLAMP), alpha lane = As;
//   - FRAME.FBMSK keeps the masked bits of the old word.
// The scenes are the handoff's P0 list where untextured items can express it: an opaque pair in both draw orders, a
// cutout in front of an opaque surface in both orders, two equal-depth overlapping parts, a blended layer, a DATE layer
// over a destination-alpha pattern and an FBMSK layer. Exit 77 (skipped) without a Vulkan 1.2 device that can run the
// layer (D32 depth attachment, depth clamp).
// TASK-090 C2: every scene runs twice, on the storage-image path and with the native colour attachment
// (PresentConfig::colour_attachment: the opaque items through the target's RGBA8 view), over a target created
// attachable as CoreGS 2.0 creates its display image then; one more scene switches between the two paths repeatedly.

#include "coregs3/hw_coregs3_present.hpp"
#include "coregs3_present.hpp"
#include "hw_gs_vulkan_loader.hpp"
#include "writeback/hw_gs_vulkan_device_table.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kSkipCode = 77;
constexpr std::uint32_t kSize = 64;
constexpr std::uint32_t kClearWord = 0x00302010u;  // R 0x10, G 0x20, B 0x30, alpha 0

using gt4::hw::coregs3::RasterTestRange;
using gt4::hw::coregs3::RasterTestVertex;

// GS registers.
constexpr std::uint64_t kZGequal = (1ull << 16) | (2ull << 17);                  // ZTE on, ZTST GEQUAL
constexpr std::uint64_t kAlphaGreaterZero = 1ull | (6ull << 1);                // ATE on, ATST GREATER, AREF 0
constexpr std::uint64_t kTestOpaque = kZGequal | kAlphaGreaterZero;
constexpr std::uint64_t kDateZero = (1ull << 14);                              // DATE on, DATM 0: pass when alpha MSB 0
constexpr std::uint32_t kPrimBlend = 1u << 6;                                  // PRIM.ABE
constexpr std::uint64_t kAlphaMix = 0x44;  // A = Cs, B = Cd, C = As, D = Cd: (Cs - Cd) * As + Cd
// TASK-090 C5: equations the colour attachment represents exactly.
constexpr std::uint64_t kAlphaAdd = 0x48;                             // Cs * As + Cd
constexpr std::uint64_t kAlphaSubtractFix = 0x62 | (0x40ull << 32);  // (0 - Cs) * FIX + Cd, FIX 0x40
constexpr std::uint64_t kAlphaNoDestination = 0x28 | (0x40ull << 32);  // Cs * FIX + Cs
constexpr std::uint64_t kAlphaKeepDestination = 0x40;                 // (Cs - Cs) * As + Cd
// TASK-090 C4: ATE on, ATST GREATER, AREF 0, with TEST.AFAIL.
constexpr std::uint64_t afail(std::uint64_t mode) { return kAlphaGreaterZero | (mode << 12); }

struct Rect {
  std::uint32_t x0, y0, x1, y1;  // pixels x0..x1-1, y0..y1-1
};

RasterTestRange rect_range(const Rect &rect, float w, std::uint32_t word) {
  RasterTestRange range;
  const auto vertex = [&](std::uint32_t x, std::uint32_t y) {
    RasterTestVertex v;
    v.x = static_cast<float>(x);
    v.y = static_cast<float>(y);
    v.w = w;
    v.r = word & 0xFFu;
    v.g = (word >> 8) & 0xFFu;
    v.b = (word >> 16) & 0xFFu;
    v.a = (word >> 24) & 0xFFu;
    return v;
  };
  range.vertices = {vertex(rect.x0, rect.y0), vertex(rect.x1, rect.y0), vertex(rect.x1, rect.y1),
                    vertex(rect.x0, rect.y0), vertex(rect.x1, rect.y1), vertex(rect.x0, rect.y1)};
  range.test = kTestOpaque;
  return range;
}

// The CPU reference: one rectangle drawn with the GS rules over `colour`/`depth`.
struct Reference {
  std::vector<std::uint32_t> colour = std::vector<std::uint32_t>(kSize * kSize, kClearWord);
  std::vector<float> depth = std::vector<float>(kSize * kSize, 0.0f);  // cleared to 0 (farthest)

  static int blend_channel(int cs, int cd, int as, int ad, std::uint64_t alpha) {
    const int a = static_cast<int>(alpha & 3u), b = static_cast<int>((alpha >> 2) & 3u);
    const int c = static_cast<int>((alpha >> 4) & 3u), d = static_cast<int>((alpha >> 6) & 3u);
    const int fix = static_cast<int>((alpha >> 32) & 0xFFu);
    const int av = a == 0 ? cs : a == 1 ? cd : 0;
    const int bv = b == 0 ? cs : b == 1 ? cd : 0;
    const int dv = d == 0 ? cs : d == 1 ? cd : 0;
    const int factor = c == 0 ? as : c == 1 ? ad : fix;
    return std::clamp((((av - bv) * factor) >> 7) + dv, 0, 255);
  }

  void draw(const Rect &rect, float w, std::uint32_t word, const RasterTestRange &range) {
    const float z = 1.0f / w;
    for (std::uint32_t y = rect.y0; y < rect.y1; ++y)
      for (std::uint32_t x = rect.x0; x < rect.x1; ++x) {
        const std::size_t at = static_cast<std::size_t>(y) * kSize + x;
        const std::uint32_t old = colour[at];
        const int as = static_cast<int>(word >> 24);
        // Alpha test (ATST, AREF) and TEST.AFAIL: KEEP nothing, FB_ONLY colour without depth, ZB_ONLY depth without
        // colour, RGB_ONLY colour without the alpha lane and without depth.
        std::uint32_t afail_mask = 0;
        bool write_colour = true, write_depth = range.zmsk == 0;
        if ((range.test & 1u) != 0) {
          const int atst = static_cast<int>((range.test >> 1) & 7u), aref = static_cast<int>((range.test >> 4) & 0xFFu);
          const bool pass = atst == 1 || (atst == 2 && as < aref) || (atst == 3 && as <= aref) ||
                            (atst == 4 && as == aref) || (atst == 5 && as >= aref) || (atst == 6 && as > aref) ||
                            (atst == 7 && as != aref);
          if (!pass) {
            const int afail = static_cast<int>((range.test >> 12) & 3u);
            if (afail == 0) continue;
            write_depth = afail == 2 && write_depth;
            write_colour = afail != 2;
            if (afail == 3) afail_mask = 0xFF000000u;
          }
        }
        if (((range.test >> 14) & 1u) != 0) {
          const bool msb = (old >> 31) != 0;
          const bool datm = ((range.test >> 15) & 1u) != 0;
          if (msb != datm) continue;
        }
        if (!(z >= depth[at])) continue;
        std::uint32_t result = word;
        if ((range.prim & kPrimBlend) != 0) {
          const int ad = static_cast<int>(old >> 24);
          std::uint32_t mixed = 0;
          for (int lane = 0; lane < 3; ++lane) {
            const int cs = static_cast<int>((word >> (lane * 8)) & 0xFFu);
            const int cd = static_cast<int>((old >> (lane * 8)) & 0xFFu);
            mixed |= static_cast<std::uint32_t>(blend_channel(cs, cd, as, ad, range.alpha)) << (lane * 8);
          }
          result = mixed | (static_cast<std::uint32_t>(as) << 24);
        }
        const std::uint32_t mask = range.fbmsk | afail_mask;
        if (write_colour) colour[at] = (old & mask) | (result & ~mask);
        if (write_depth) depth[at] = z;
      }
  }
};

struct Scene {
  const char *name;
  std::vector<RasterTestRange> ranges;
  Reference reference;
  void add(const Rect &rect, float w, std::uint32_t word, std::uint64_t test = kTestOpaque, std::uint32_t prim = 0,
           std::uint64_t alpha = 0, std::uint32_t fbmsk = 0, std::uint32_t zmsk = 0) {
    RasterTestRange range = rect_range(rect, w, word);
    range.test = test;
    range.prim = prim;
    range.alpha = alpha;
    range.fbmsk = fbmsk;
    range.zmsk = zmsk;
    reference.draw(rect, w, word, range);
    ranges.push_back(range);
  }
};

std::vector<Scene> scenes() {
  std::vector<Scene> out;
  const Rect left{8, 8, 40, 40}, right{24, 24, 56, 56};
  {
    Scene s{"opaque far then near"};
    s.add(left, 4.0f, 0x800000FFu);   // red, depth 0.25
    s.add(right, 2.0f, 0x8000FF00u);  // green, depth 0.5: wins the overlap
    out.push_back(std::move(s));
  }
  {
    Scene s{"opaque near then far"};
    s.add(right, 2.0f, 0x8000FF00u);
    s.add(left, 4.0f, 0x800000FFu);  // behind: loses the overlap
    out.push_back(std::move(s));
  }
  {
    Scene s{"cutout in front, drawn first"};
    s.add(right, 2.0f, 0x00FFFFFFu);  // alpha 0: fails ATE (GREATER 0) everywhere, must leave no depth
    s.add(left, 4.0f, 0x800000FFu);   // behind it, still visible in the overlap
    out.push_back(std::move(s));
  }
  {
    Scene s{"cutout in front, drawn last"};
    s.add(left, 4.0f, 0x800000FFu);
    s.add(right, 2.0f, 0x00FFFFFFu);
    out.push_back(std::move(s));
  }
  {
    Scene s{"equal-depth overlap (wheel over body)"};
    s.add(left, 3.0f, 0x80202020u);
    s.add(right, 3.0f, 0x80C0C0C0u);  // same depth, later: GEQUAL keeps it
    out.push_back(std::move(s));
  }
  {
    Scene s{"blended layer"};
    s.add(left, 3.0f, 0x80FF0000u);                                     // blue base
    s.add(right, 3.0f, 0x400000FFu, kZGequal, kPrimBlend, kAlphaMix, 0, 1);  // red, As 0x40, no depth write
    out.push_back(std::move(s));
  }
  {
    Scene s{"DATE over a destination-alpha pattern"};
    s.add(Rect{8, 8, 32, 56}, 3.0f, 0x80404040u);   // alpha 0x80: MSB set
    s.add(Rect{32, 8, 56, 56}, 3.0f, 0x00404040u, kZGequal);  // alpha 0: MSB clear (no alpha test: written)
    s.add(Rect{8, 24, 56, 40}, 3.0f, 0x8000FFFFu, kZGequal | kDateZero);  // passes only where the MSB is clear
    out.push_back(std::move(s));
  }
  {
    Scene s{"path switches: opaque, blend, opaque, cutout, opaque"};
    s.add(Rect{4, 4, 60, 60}, 5.0f, 0x80101080u);                                        // opaque far
    s.add(left, 4.0f, 0x40FF0000u, kZGequal, kPrimBlend, kAlphaMix, 0, 1);                // blended
    s.add(Rect{16, 16, 48, 48}, 3.0f, 0x8000C000u);                                       // opaque nearer
    s.add(right, 2.0f, 0x00FFFFFFu);                                                      // cutout: no colour, no depth
    s.add(Rect{20, 36, 60, 44}, 2.5f, 0x80C0C0C0u);                                       // opaque, behind the cutout
    out.push_back(std::move(s));
  }
  {
    Scene s{"cutout FB_ONLY: colour without depth"};
    s.add(left, 4.0f, 0x800000FFu);
    s.add(right, 2.0f, 0x00FFFF00u, kZGequal | afail(1));        // fails: colour written, no depth
    s.add(Rect{20, 20, 44, 44}, 3.0f, 0x80FF00FFu);              // behind it, still drawn over it
    out.push_back(std::move(s));
  }
  {
    Scene s{"cutout ZB_ONLY: depth without colour"};
    s.add(right, 2.0f, 0x00FFFF00u, kZGequal | afail(2));        // fails: depth written, no colour
    s.add(left, 4.0f, 0x800000FFu);                              // hidden where the cutout wrote depth
    out.push_back(std::move(s));
  }
  {
    Scene s{"cutout RGB_ONLY: colour without the alpha lane"};
    s.add(left, 4.0f, 0x800000FFu);
    s.add(right, 2.0f, 0x00FFFF00u, kZGequal | afail(3));        // fails: RGB written, alpha kept, no depth
    out.push_back(std::move(s));
  }
  {
    Scene s{"blend add, saturating"};
    s.add(left, 3.0f, 0x80606060u);
    s.add(right, 3.0f, 0x80C04020u, kZGequal, kPrimBlend, kAlphaAdd, 0, 1);
    out.push_back(std::move(s));
  }
  {
    Scene s{"blend subtract with FIX, odd values"};
    s.add(left, 3.0f, 0x80F0A010u);
    s.add(right, 3.0f, 0x30310F63u, kZGequal, kPrimBlend, kAlphaSubtractFix, 0, 1);
    out.push_back(std::move(s));
  }
  {
    Scene s{"blend independent of the destination"};
    s.add(left, 3.0f, 0x80F0A010u);
    s.add(right, 3.0f, 0x30C1310Fu, kZGequal, kPrimBlend, kAlphaNoDestination, 0, 1);
    out.push_back(std::move(s));
  }
  {
    Scene s{"blend A == B keeps the destination colour"};
    s.add(left, 3.0f, 0x80F0A010u);
    s.add(right, 3.0f, 0x30C1310Fu, kZGequal, kPrimBlend, kAlphaKeepDestination, 0, 1);
    out.push_back(std::move(s));
  }
  {
    Scene s{"cutout run then additive glow"};
    s.add(Rect{4, 4, 60, 60}, 5.0f, 0x80202020u);
    s.add(left, 3.0f, 0x00FFFFFFu);                              // KEEP cutout (fails)
    s.add(right, 4.0f, 0x80303030u, kZGequal, kPrimBlend, kAlphaAdd, 0, 1);
    s.add(Rect{16, 16, 48, 48}, 2.0f, 0x8000A0A0u);
    out.push_back(std::move(s));
  }
  {
    Scene s{"FBMSK FF000000: the alpha byte kept"};
    s.add(left, 3.0f, 0x80112233u);
    s.add(right, 2.0f, 0x10AABBCCu, kTestOpaque, 0, 0, 0xFF000000u);
    s.add(Rect{30, 4, 60, 30}, 2.5f, 0x00C0C0C0u, kZGequal);  // alpha 0 written: then the mask keeps it at 0
    s.add(Rect{30, 4, 60, 30}, 2.0f, 0x80405060u, kTestOpaque, 0, 0, 0xFF000000u);
    out.push_back(std::move(s));
  }
  {
    Scene s{"FBMSK 00FFFFFF: only the alpha byte"};
    s.add(left, 3.0f, 0x80112233u);
    s.add(right, 2.0f, 0x00AABBCCu, kZGequal, 0, 0, 0x00FFFFFFu, 1);  // alpha 0 into the base's colour, no depth
    out.push_back(std::move(s));
  }
  {
    Scene s{"FBMSK layer"};
    s.add(left, 3.0f, 0x80112233u);
    s.add(right, 3.0f, 0x80AABBCCu, kTestOpaque, 0, 0, 0xFF00FF00u);  // keeps the old alpha and green bytes
    out.push_back(std::move(s));
  }
  return out;
}

struct Device {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  std::uint32_t family = 0;
  bool interlock = false;
  std::string name;

  ~Device() {
    if (device != VK_NULL_HANDLE) {
      vkDeviceWaitIdle(device);
      vkDestroyDevice(device, nullptr);
    }
    if (instance != VK_NULL_HANDLE) gt4_hw_vkDestroyInstance(instance, nullptr);
  }

  // 0, kSkipCode (no usable device) or 2 (error).
  int create(std::string &error) {
    if (!gt4::hw::vulkan_loader::load_loader(error)) return kSkipCode;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "hw_coregs3_raster_fixture";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    if (gt4_hw_vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS) {
      error = "vkCreateInstance failed";
      return kSkipCode;
    }
    std::vector<std::string> missing;
    if (!gt4::hw::vulkan_loader::load_headless_entry_points(instance, missing) ||
        !gt4::hw::vulkan_device::load_device_entry_points(instance, missing)) {
      error = "entry points missing:";
      for (const std::string &entry : missing) error += " " + entry;
      return 2;
    }
    std::uint32_t count = 0;
    gt4_hw_vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    gt4_hw_vkEnumeratePhysicalDevices(instance, &count, devices.data());
    for (VkPhysicalDevice candidate : devices) {
      VkPhysicalDeviceProperties props{};
      gt4_hw_vkGetPhysicalDeviceProperties(candidate, &props);
      if (props.apiVersion < VK_API_VERSION_1_2) continue;
      VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      gt4_hw_vkGetPhysicalDeviceFeatures2(candidate, &features);
      if (features.features.depthClamp != VK_TRUE) continue;
      std::uint32_t families = 0;
      gt4_hw_vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, nullptr);
      std::vector<VkQueueFamilyProperties> list(families);
      gt4_hw_vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, list.data());
      for (std::uint32_t index = 0; index < families; ++index) {
        const VkQueueFlags wanted = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        if ((list[index].queueFlags & wanted) != wanted) continue;
        physical = candidate;
        family = index;
        name = props.deviceName;
        break;
      }
      if (physical != VK_NULL_HANDLE) break;
    }
    if (physical == VK_NULL_HANDLE) {
      error = "no Vulkan 1.2 device with graphics, compute and depth clamp";
      return kSkipCode;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue_info.queueFamilyIndex = family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    VkPhysicalDeviceFeatures enabled{};
    enabled.depthClamp = VK_TRUE;
    interlock = gt4::hw::vulkan_loader::pixel_interlock_supported(physical);
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
    interlock_features.fragmentShaderPixelInterlock = VK_TRUE;
    const char *interlock_extension = VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
    VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.pEnabledFeatures = &enabled;
    if (interlock) {
      device_info.pNext = &interlock_features;
      device_info.enabledExtensionCount = 1;
      device_info.ppEnabledExtensionNames = &interlock_extension;
    }
    if (gt4_hw_vkCreateDevice(physical, &device_info, nullptr, &device) != VK_SUCCESS) {
      error = "vkCreateDevice failed";
      return 2;
    }
    vkGetDeviceQueue(device, family, 0, &queue);
    return 0;
  }
};

// The R32_UINT target (storage, transfer source and destination), a host-visible readback buffer and a command pool.
struct Target {
  Device &dev;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory image_memory = VK_NULL_HANDLE;
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
  void *mapped = nullptr;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer command = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  explicit Target(Device &device) : dev(device) {}
  ~Target() {
    const VkDevice d = dev.device;
    if (d == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(d);
    if (fence) vkDestroyFence(d, fence, nullptr);
    if (pool) vkDestroyCommandPool(d, pool, nullptr);
    if (buffer) vkDestroyBuffer(d, buffer, nullptr);
    if (buffer_memory) vkFreeMemory(d, buffer_memory, nullptr);
    if (image) vkDestroyImage(d, image, nullptr);
    if (image_memory) vkFreeMemory(d, image_memory, nullptr);
  }

  std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags wanted) const {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(dev.physical, &props);
    for (std::uint32_t index = 0; index < props.memoryTypeCount; ++index)
      if ((bits & (1u << index)) != 0 && (props.memoryTypes[index].propertyFlags & wanted) == wanted) return index;
    return UINT32_MAX;
  }

  bool create(std::string &error) {
    const VkDevice d = dev.device;
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R32_UINT;
    image_info.extent = {kSize, kSize, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // Attachable as CoreGS 2.0's display image is with the C2 path: the RGBA8 view of the same words.
    const VkFormat formats[2] = {VK_FORMAT_R32_UINT, VK_FORMAT_R8G8B8A8_UNORM};
    VkImageFormatListCreateInfo format_list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    format_list.viewFormatCount = 2;
    format_list.pViewFormats = formats;
    image_info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    image_info.pNext = &format_list;
    if (vkCreateImage(d, &image_info, nullptr, &image) != VK_SUCCESS) return error = "vkCreateImage failed", false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(d, image, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(d, &alloc, nullptr, &image_memory) != VK_SUCCESS ||
        vkBindImageMemory(d, image, image_memory, 0) != VK_SUCCESS)
      return error = "target image memory failed", false;
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = kSize * kSize * 4u;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(d, &buffer_info, nullptr, &buffer) != VK_SUCCESS) return error = "vkCreateBuffer failed", false;
    vkGetBufferMemoryRequirements(d, buffer, &req);
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex =
        memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(d, &alloc, nullptr, &buffer_memory) != VK_SUCCESS ||
        vkBindBufferMemory(d, buffer, buffer_memory, 0) != VK_SUCCESS ||
        vkMapMemory(d, buffer_memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
      return error = "readback buffer failed", false;
    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = dev.family;
    if (vkCreateCommandPool(d, &pool_info, nullptr, &pool) != VK_SUCCESS) return error = "command pool failed", false;
    VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb.commandPool = pool;
    cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(d, &cb, &command) != VK_SUCCESS) return error = "command buffer failed", false;
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(d, &fence_info, nullptr, &fence) != VK_SUCCESS) return error = "fence failed", false;
    return true;
  }

  // Runs `record` in one submission and waits.
  template <typename Record>
  bool run(Record &&record, std::string &error) {
    vkResetCommandBuffer(command, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(command, &begin);
    record(command);
    vkEndCommandBuffer(command);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    vkResetFences(dev.device, 1, &fence);
    if (gt4_hw_vkQueueSubmit(dev.queue, 1, &submit, fence) != VK_SUCCESS ||
        vkWaitForFences(dev.device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
      return error = "the fixture's submission failed", false;
    return true;
  }

  static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
  }

  // Clears the target to kClearWord, in VK_IMAGE_LAYOUT_GENERAL (what the layer expects).
  bool clear(std::string &error) {
    return run(
        [&](VkCommandBuffer cmd) {
          barrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
          VkClearColorValue value{};
          value.uint32[0] = kClearWord;
          const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
          vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
          barrier(cmd, image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        },
        error);
  }

  bool read(std::vector<std::uint32_t> &out, std::string &error) {
    if (!run(
            [&](VkCommandBuffer cmd) {
              barrier(cmd, image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
              VkBufferImageCopy region{};
              region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
              region.imageExtent = {kSize, kSize, 1};
              vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
            },
            error))
      return false;
    out.resize(kSize * kSize);
    std::memcpy(out.data(), mapped, out.size() * 4u);
    return true;
  }
};

}  // namespace

int main() {
  Device device;
  std::string error;
  const int created = device.create(error);
  if (created != 0) {
    std::printf("hw_coregs3_raster_fixture: %s\n", error.c_str());
    return created;
  }
  Target target(device);
  if (!target.create(error)) {
    std::printf("hw_coregs3_raster_fixture: %s\n", error.c_str());
    return 2;
  }
  gt4::hw::coregs3::PresentConfig config;
  config.instance = device.instance;
  config.physical = device.physical;
  config.device = device.device;
  config.queue = device.queue;
  config.queue_family = device.family;
  config.depth_clamp_enabled = true;
  config.pixel_interlock = device.interlock;
  const gt4::hw::coregs3::SubmitOverlay submit = [&](VkCommandBuffer command, VkFence fence, std::string &message) {
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    info.commandBufferCount = 1;
    info.pCommandBuffers = &command;
    if (gt4_hw_vkQueueSubmit(device.queue, 1, &info, fence) != VK_SUCCESS) {
      message = "vkQueueSubmit failed";
      return false;
    }
    return true;
  };
  std::printf("device %s, pixel interlock %s\n", device.name.c_str(), device.interlock ? "on" : "off");
  int failures = 0;
  for (const bool attach : {false, true}) {
  gt4::hw::coregs3::PresentLayer layer;
  config.colour_attachment = attach;
  if (!layer.init(config, error)) {
    std::printf("hw_coregs3_raster_fixture: the layer refused the device: %s\n", error.c_str());
    return attach ? 2 : kSkipCode;
  }
  const char *path = attach ? "attach " : "storage";
  for (Scene &scene : scenes()) {
    std::vector<std::uint32_t> pixels;
    // TASK-090 C3: the routes this scene's ranges took (the counters are cumulative: the difference).
    namespace present = gt4::coregs3::present;
    constexpr std::size_t kRoutes = static_cast<std::size_t>(present::AttachRoute::count);
    std::uint64_t before[kRoutes];
    for (std::size_t route = 0; route < kRoutes; ++route) before[route] = present::counters().attach_routes[route].load();
    if (!target.clear(error) ||
        !layer.draw_raster_test(scene.ranges, reinterpret_cast<std::uint64_t>(target.image), kSize, kSize, submit,
                                error) ||
        !target.read(pixels, error)) {
      std::printf("FAIL %s %s: %s\n", path, scene.name, error.c_str());
      ++failures;
      continue;
    }
    std::uint32_t wrong = 0, first_x = 0, first_y = 0, got = 0, want = 0;
    for (std::uint32_t y = 0; y < kSize; ++y)
      for (std::uint32_t x = 0; x < kSize; ++x) {
        const std::size_t at = static_cast<std::size_t>(y) * kSize + x;
        if (pixels[at] == scene.reference.colour[at]) continue;
        if (wrong++ == 0) {
          first_x = x;
          first_y = y;
          got = pixels[at];
          want = scene.reference.colour[at];
        }
      }
    std::string routes;
    for (std::size_t route = 0; route < kRoutes; ++route) {
      const std::uint64_t taken = present::counters().attach_routes[route].load() - before[route];
      if (taken != 0) routes += " " + std::string(present::kAttachRouteNames[route]) + "=" + std::to_string(taken);
    }
    if (wrong == 0) {
      std::printf("ok   %s %s [%s ]\n", path, scene.name, routes.c_str());
    } else {
      std::printf("FAIL %s %s: %u pixels differ, first (%u,%u) got %08X want %08X\n", path, scene.name, wrong,
                  first_x, first_y, got, want);
      ++failures;
    }
  }
  layer.shutdown();
  }
  std::printf("%s: %d scene(s) failed\n", failures == 0 ? "PASS" : "FAIL", failures);
  return failures == 0 ? 0 : 1;
}
