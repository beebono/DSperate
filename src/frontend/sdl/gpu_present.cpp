// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "core/gpu/gpu_timeline.h"
#include "frontend/sdl/gpu_present.h"
#include "frontend/sdl/video/presenter.h"
#include "core/gpu/gpu_raster.h"
#include "core/gpu/kernels.h"

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if DSPERATE_VULKAN
#include "core/gpu/vk/vk_internal.h"
#if DSPERATE_PI4
#include "core/gpu/split3d.h"
#include <atomic>
#include <cmath>
#include <deque>
#include <numeric>
#endif

#include <cstdlib>
#include <chrono>
#include <unistd.h>

namespace ds::sdl {

using gpu::vk::Access;
using gpu::vk::Api;
using gpu::vk::Buffer;
using gpu::vk::Device;
using gpu::vk::DeviceInternal;

namespace {

// SPIR-V linked in with .incbin: no shader compiler needed to build.
__asm__(".section .rodata\n.balign 4\n.globl ds_present_vert_data\nds_present_vert_data:\n"
        ".incbin \"" DSPERATE_PRESENT_SHADER_DIR "/present_vert.spv\"\n"
        ".globl ds_present_vert_end\nds_present_vert_end:\n"
        ".balign 4\n.globl ds_present_frag_data\nds_present_frag_data:\n"
        ".incbin \"" DSPERATE_PRESENT_SHADER_DIR "/present_frag.spv\"\n"
        ".globl ds_present_frag_end\nds_present_frag_end:\n"
        ".balign 4\n.globl ds_present_merge_data\nds_present_merge_data:\n"
        ".incbin \"" DSPERATE_PRESENT_SHADER_DIR "/present_merge_frag.spv\"\n"
#if DSPERATE_PI4
        ".globl ds_present_merge_end\nds_present_merge_end:\n"
        ".balign 4\n.globl ds_present_v3dv_data\nds_present_v3dv_data:\n"
        ".incbin \"" DSPERATE_PRESENT_SHADER_DIR "/present_v3d_vert.spv\"\n"
        ".globl ds_present_v3dv_end\nds_present_v3dv_end:\n"
        ".balign 4\n.globl ds_present_v3df_data\nds_present_v3df_data:\n"
        ".incbin \"" DSPERATE_PRESENT_SHADER_DIR "/present_v3d_frag.spv\"\n"
        ".globl ds_present_v3df_end\nds_present_v3df_end:\n.previous\n");
#else
        ".globl ds_present_merge_end\nds_present_merge_end:\n.previous\n");
#endif
// DS_VK_SPV_DIR=DIR (diagnostics, as the raster's: core/gpu/vk/vk_shaders.cpp): a present shader whose file is in
// DIR is taken from there, so a variant can be timed on the device without a rebuild.
static bool spv_override(const char* file, VkShaderModuleCreateInfo& si) {
  const char* dir = std::getenv("DS_VK_SPV_DIR");
  if (!dir || !*dir) return false;
  std::FILE* f = std::fopen((std::string(dir) + "/" + file).c_str(), "rb");
  if (!f) return false;
  auto* v = new std::vector<ds::u32>();   // kept: the module may be made later
  ds::u32 w;
  while (std::fread(&w, 4, 1, f) == 1) v->push_back(w);
  std::fclose(f);
  if (v->empty()) { delete v; return false; }
  std::fprintf(stderr, "gpu present: shader %s from %s\n", file, dir);
  si.codeSize = v->size() * 4; si.pCode = v->data();
  return true;
}
} // namespace
// Outside the unnamed namespace: inside it GCC 15 gives the names internal linkage, and the link misses the
// assembler's symbols.
#if DSPERATE_PI4
extern "C" const unsigned char ds_present_vert_data[], ds_present_vert_end[], ds_present_frag_data[], ds_present_frag_end[], ds_present_merge_data[], ds_present_merge_end[],
                          ds_present_v3dv_data[], ds_present_v3dv_end[], ds_present_v3df_data[], ds_present_v3df_end[];
#else
extern "C" const unsigned char ds_present_vert_data[], ds_present_vert_end[], ds_present_frag_data[], ds_present_frag_end[], ds_present_merge_data[], ds_present_merge_end[];
#endif
namespace {

constexpr u32 kFrameWords = 256 * 192;     // one screen
// A slot's planes: both screens, two unused (2, 3), then
// the 3D merge's: each screen's words (4, 5), each screen's coordinate words
// (6, 7: present.frag finds them two planes on), and the line tables (192 words a screen).
constexpr u32 kSlotPlanes = 9;                // present.frag SLOT_PLANES is this
constexpr u32 kSlotWords = kSlotPlanes * kFrameWords;
constexpr u32 kMergePlane = 4, kLinePlane = 8;
// After the slots in `src`: colour correction as a table, a word for each of the 64^3 colours a pixel can have
// (r | g << 6 | b << 12 -> 0xAARRGGBB). A merged screen is corrected in the shader, after its 3D layer is in
// (present.frag lut()): its frame goes up as the core made it.
constexpr u32 kLutWords = 64 * 64 * 64;
constexpr int kSlots = 2;                  // frames in flight + the one being written
constexpr int kMaxBufs = 8;
constexpr u32 kBindings = 3;               // storage buffers: source frames, overlay, grid table (bindings 1..3)
#if DSPERATE_PI4
constexpr u32 kImageBindings = 7;          // the frames as a sampled image, UNORM and sRGB views (bindings 4, 5); the 3D merge's layer (6); the screen merged at the layer's scale (7); the 2D filter's corners (8); a screen filter's pattern (9) and the picture its glow is made from (10)
#else
constexpr u32 kImageBindings = 4;          // the frames as a sampled image, UNORM and sRGB views (bindings 4, 5); the 3D merge's layer (6); the screen merged at the layer's scale (7)
#endif
constexpr u32 kFilters = 4;                // GpuPresent::Filter

struct Push {      // present.vert / present.frag
  s32 rect[4];     // the quad in the logical frame
  u32 a[4];        // presented w, h; logical w, h
  u32 b[4];        // rot, mode (0 view, 1 overlay) | the 3D merge's word plane << 8 | its line table / 192 words << 16 | a line has BG0's X offset << 31, source base (words), view | grid on << 8 | grid brightness << 16
  float s[4];      // view: 256/w, 192/h, 0.5/w, 0.5/h
};

} // namespace

struct GpuPresent::Impl {
  std::shared_ptr<Device> dev;
  const DeviceInternal* vk = nullptr;
  const Api* a = nullptr;
  VkPhysicalDeviceMemoryProperties memprops{};

#if DSPERATE_PI4
  struct Imported { VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkFramebuffer fb = VK_NULL_HANDLE; VkImageView view_srgb = VK_NULL_HANDLE; VkFramebuffer fb_srgb = VK_NULL_HANDLE; u64 holds = 0, area[2] = {}; VkDescriptorSet set[kSlots][2] = {}; int fd = -1; u32 stride = 0; };
#else
  struct Imported { VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkFramebuffer fb = VK_NULL_HANDLE; VkDescriptorSet set[kSlots][2] = {}; int fd = -1; u32 stride = 0; };
#endif
  Buffer over[kSlots];                 // frontend's overlay per slot (logical frame, pitch = lw)
  Buffer tab[kSlots];
  SDL_Rect over_dirty[kSlots] = {};    // drawn region per slot, cleared before next use
  int over_lw = 0, over_lh = 0;
  Imported bufs[kMaxBufs];
  int nbufs = 0;
  u32 w = 0, h = 0;

  Buffer src;                                  // kSlots x kSlotWords
  VkShaderModule vmod = VK_NULL_HANDLE, fmod = VK_NULL_HANDLE;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkRenderPass rp = VK_NULL_HANDLE;            // on an imported buffer: cleared (the letterbox), stored
  // Per filter (present.frag's FILTER, a specialisation constant, so each
  // variant carries only its own sampling): built on first use.
  VkPipeline pipe[kFilters] = {};              // views, opaque (a blend costs a fifth of the pass on Mali)
  VkPipeline pipe_fade[kFilters] = {};         // a fading inset: blended at the constant alpha
  VkPipeline pipe_over = VK_NULL_HANDLE;       // the frontend overlay: blended at its own alpha
  // The 3D merge (present_merge_frag.spv, nearest): opaque and fading, built on first use.
  VkShaderModule fmod_merge = VK_NULL_HANDLE;
  VkPipeline pipe_merge[2] = {};
#if DSPERATE_PI4
#include "frontend/sdl/gpu_present_pi4.inc"
#endif
  // A view's pipeline without what it does not use (present.frag FEAT): filter | fade << 4 | merge << 5 | FEAT << 8.
  std::unordered_map<u32, VkPipeline> pipe_feat;
  bool merge_failed = false;
  // The merge made once at the 3D layer's scale, where the view is larger (present.frag's `merged`): a pass into
  // an image of the layer's size per slot and screen, which the view's quad then takes texel by texel. On the
  // Mali-G52 the merge costs by the pixel (1.4-2.6 ms on a 4x view, 0.3-0.6 on one of a 2x layer's size).
  // A view that filters (bilinear, blended seams) filters this image, the picture with its 3D in: `view_srgb`
  // for the seams blended in linear light (decoded before the sampler weighs).
  struct Pre { VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE, view_srgb = VK_NULL_HANDLE; VkFramebuffer fb = VK_NULL_HANDLE; };
#if DSPERATE_PI4
  // A set per scale, each kept: two screens of one frame can have layers of two scales (Mario Kart DS going into a
  // race: one at 3x, one the raster drew at half that), and the frame in flight or being recorded reads the others.
  struct PreSet { Pre at[kSlots][2]; };
  std::unordered_map<u32, PreSet> pre;
#else
  Pre pre[kSlots][2];
  u32 pre_scale = 0;
#endif
  VkRenderPass rp_pre = VK_NULL_HANDLE;
  bool pre_failed = false;
  u64 pre_frames = 0;
#if DSPERATE_PI4
  void drop_pre(PreSet& set) {
    for (auto& s : set.at) for (Pre& p : s) {
#else
  void drop_pre() {
    for (auto& s : pre) for (Pre& p : s) {
#endif
      if (p.fb) a->vkDestroyFramebuffer(vk->dev, p.fb, nullptr);
      if (p.view) a->vkDestroyImageView(vk->dev, p.view, nullptr);
      if (p.view_srgb) a->vkDestroyImageView(vk->dev, p.view_srgb, nullptr);
      if (p.img) a->vkDestroyImage(vk->dev, p.img, nullptr);
      if (p.mem) a->vkFreeMemory(vk->dev, p.mem, nullptr);
      p = Pre{};
    }
#if !DSPERATE_PI4
    pre_scale = 0;
#endif
  }
#if DSPERATE_PI4
  // The images at a scale in half units, made on first use: 7 MB at 3x. The 2D filter's corners are a set of their
  // own at the screen's size (kCorners).
  static constexpr u32 kCorners = 0x102, kSmall = 0x202;   // kSmall: what a screen filter's glow is made from
  bool ensure_pre(u32 key) {
    if (pre.count(key)) return true;
    const u32 scale2 = key & 0xFFu;
#else
  // The images at `scale2` (half units), made on first use and again when the raster's scale changes (frames in flight first).
  bool ensure_pre(u32 scale2) {
#endif
    if (pre_failed) return false;
#if DSPERATE_PI4
    PreSet set;
    auto fail = [&](const char* what) { std::fprintf(stderr, "gpu present: the 3D merge at the layer's scale is off (%s)\n", what); drop_pre(set); pre_failed = true; return false; };
#else
    if (pre_scale == scale2) return true;
    for (int s = 0; s < kSlots; ++s) if (fence_live[s]) a->vkWaitForFences(vk->dev, 1, &fence[s], VK_TRUE, ~0ull);
    drop_pre();
    auto fail = [&](const char* what) { std::fprintf(stderr, "gpu present: the 3D merge at the layer's scale is off (%s)\n", what); drop_pre(); pre_failed = true; return false; };
#endif
    if (!rp_pre) {
      VkAttachmentDescription at{}; at.format = VK_FORMAT_R8G8B8A8_UNORM; at.samples = VK_SAMPLE_COUNT_1_BIT;
      at.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;   // the quad covers it
      at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
      VkSubpassDependency dep[2]{};
      dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;   // the slot's last reader of the image, a frame ago
      dep[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      dep[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT; dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;   // the view's quad in the pass that follows
      dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; dep[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      VkRenderPassCreateInfo rci{}; rci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO; rci.attachmentCount = 1; rci.pAttachments = &at;
      rci.subpassCount = 1; rci.pSubpasses = &sp; rci.dependencyCount = 2; rci.pDependencies = dep;
      if (a->vkCreateRenderPass(vk->dev, &rci, nullptr, &rp_pre) != VK_SUCCESS) { rp_pre = VK_NULL_HANDLE; return fail("render pass"); }
    }
#if DSPERATE_PI4
    for (auto& s : set.at) for (Pre& p : s) {
#else
    for (auto& s : pre) for (Pre& p : s) {
#endif
      VkImageCreateInfo ii{}; ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO; ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R8G8B8A8_UNORM;
      ii.extent = {128 * scale2, 96 * scale2, 1}; ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
      ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   // the sRGB view
      if (a->vkCreateImage(vk->dev, &ii, nullptr, &p.img) != VK_SUCCESS) { p.img = VK_NULL_HANDLE; return fail("image"); }
      VkMemoryRequirements mr{}; a->vkGetImageMemoryRequirements(vk->dev, p.img, &mr);
      VkMemoryAllocateInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize = mr.size;
      ai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (ai.memoryTypeIndex == ~0u || a->vkAllocateMemory(vk->dev, &ai, nullptr, &p.mem) != VK_SUCCESS) { p.mem = VK_NULL_HANDLE; return fail("memory"); }
      if (a->vkBindImageMemory(vk->dev, p.img, p.mem, 0) != VK_SUCCESS) return fail("memory");
      VkImageViewCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = p.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = VK_FORMAT_R8G8B8A8_UNORM; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      if (a->vkCreateImageView(vk->dev, &vi, nullptr, &p.view) != VK_SUCCESS) { p.view = VK_NULL_HANDLE; return fail("image view"); }
      vi.format = VK_FORMAT_R8G8B8A8_SRGB;
      if (a->vkCreateImageView(vk->dev, &vi, nullptr, &p.view_srgb) != VK_SUCCESS) { p.view_srgb = VK_NULL_HANDLE; return fail("sRGB image view"); }
      VkFramebufferCreateInfo fci{}; fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO; fci.renderPass = rp_pre;
      fci.attachmentCount = 1; fci.pAttachments = &p.view; fci.width = 128 * scale2; fci.height = 96 * scale2; fci.layers = 1;
      if (a->vkCreateFramebuffer(vk->dev, &fci, nullptr, &p.fb) != VK_SUCCESS) { p.fb = VK_NULL_HANDLE; return fail("framebuffer"); }
    }
#if DSPERATE_PI4
    pre.emplace(key, set);
#else
    pre_scale = scale2;
#endif
    return true;
  }
  VkSampler lsamp = VK_NULL_HANDLE;            // the layer is fetched by texel
  u64 merge_frames = 0;
  // The picture last submitted (present()'s skip of a duplicate): a hash of all that decides it, the 3D images
  // it merged, and whether the overlay drew. key_ok false: none, or its buffer is not known to be the one shown.
  u64 key_h = 0, key_g[2] = {}, skipped = 0;
  bool key_ok = false, key_overlay = false, skip_flushed = false;
  const u32* key_px = nullptr;                 // that frame's buffer (DS_PRESENT_SKIP=check compares the next duplicate with it)
  u64 dup_checked = 0, dup_bad = 0;
  // The colour table in `src` is of this correction (a copy: the caller's may be gone, or another at its address).
  gpu::kern::ColourLut lut_of{};
  bool lut_valid = false;
  u64 chk_frames = 0, chk_px = 0, chk_bad = 0, chk_live = 0, chk_cap = 0; // DS_MERGE3D_CHECK
  // The frames again as a sampled image for the filters: the texture unit
  // blends bilinear and seam taps for nothing, where the same blends from the
  // storage buffer in integer cost the Mali-G52 2-3x the nearest pass. One
  // layer per screen per slot; written by a copy from src only when a filter is on.
  VkImage fimg = VK_NULL_HANDLE;
  VkDeviceMemory fmem = VK_NULL_HANDLE;
  VkImageView fview = VK_NULL_HANDLE, fview_srgb = VK_NULL_HANDLE;   // the sRGB view filters in linear light
  VkSampler fsamp = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkCommandPool cmdpool = VK_NULL_HANDLE;
  VkCommandBuffer cmd[kSlots]{};
  VkFence fence[kSlots]{};
  bool fence_live[kSlots] = {false, false};    // a submit is outstanding on this slot
#if DSPERATE_PI4
  ScanoutOut::Part part[ScanoutOut::PARTS] = {};   // set_parts()
  int parts = 0;
#endif
  int pending_buf = -1;                        // tier buffer of the frame in flight, not yet end_frame()'d
  int pending_slot = -1;
  u64 frame = 0;
  u64 wait_ns = 0, waits = 0, frames = 0, late = 0;   // exit-line stats: fence wait time
  VkQueryPool tl_pool = VK_NULL_HANDLE;   // DS_GPU_TIMELINE: a frame's first and last GPU timestamps (two a slot)
  unsigned tl_id = [] { static unsigned n = 0; return n++; }();   // which present this is in the log
  u64 now_ns = 0, now_n = 0;                            // DS_PRESENT_WAITNOW=1: the job's submit-to-signal time (diagnostic; serialises the present)
  u64 t_begin = 0, t_upload = 0, t_submit = 0, t_retire = 0;   // present() time breakdown, per frame

  bool ok() const { return pipe[0] != VK_NULL_HANDLE; }

  // kind 0 opaque view, 1 fading view, 2 overlay.
#if DSPERATE_PI4
  VkPipeline make_pipeline(u32 filter, int kind, bool merge = false, u32 feat = 255u, VkRenderPass pass = VK_NULL_HANDLE, bool own = false) {
#else
  VkPipeline make_pipeline(u32 filter, int kind, bool merge = false, u32 feat = 255u, VkRenderPass pass = VK_NULL_HANDLE) {
#endif
    VkPipelineShaderStageCreateInfo st[2]{};
    for (int i = 0; i < 2; ++i) { st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[i].pName = "main"; }
    const u32 consts[2] = {filter, feat};
    const VkSpecializationMapEntry me[2] = {{0, 0, sizeof(u32)}, {1, sizeof(u32), sizeof(u32)}};
    const VkSpecializationInfo spec{2, me, sizeof consts, consts};
#if DSPERATE_PI4
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = own ? vmod_v3d : vmod; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = own ? fmod_v3d : merge ? fmod_merge : fmod; st[1].pSpecializationInfo = &spec;
#else
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vmod; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = merge ? fmod_merge : fmod; st[1].pSpecializationInfo = &spec;
#endif
    VkPipelineVertexInputStateCreateInfo vin{}; vin.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo vs{}; vs.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO; vs.viewportCount = 1; vs.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{}; blend.colorWriteMask = 0xF;
    blend.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA; blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; blend.colorBlendOp = VK_BLEND_OP_ADD;
    blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO; blend.alphaBlendOp = VK_BLEND_OP_ADD;
    if (kind >= 1) blend.blendEnable = VK_TRUE;
    // The overlay's alpha goes "over" too, not in place of the frame's: a scanout layer with per-pixel alpha (the
    // TrimUI Smart Pro's disp2) showed black wherever a full-panel overlay (pause menu, notice) had left 0.
    if (kind == 2) { blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                     blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; }
    VkPipelineColorBlendStateCreateInfo cbs{}; cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO; cbs.attachmentCount = 1; cbs.pAttachments = &blend;
    const VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo ds{}; ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO; ds.dynamicStateCount = 3; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gp{}; gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO; gp.stageCount = 2; gp.pStages = st;
    gp.pVertexInputState = &vin; gp.pInputAssemblyState = &ia; gp.pViewportState = &vs; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cbs; gp.pDynamicState = &ds; gp.layout = layout; gp.renderPass = pass ? pass : rp;
    VkPipeline p = VK_NULL_HANDLE;
    if (a->vkCreateGraphicsPipelines(vk->dev, vk->pcache, 1, &gp, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    dev->save_pipeline_cache();
    return p;
  }
  VkPipeline view_pipeline(u32 filter, bool fade) {
    VkPipeline& p = fade ? pipe_fade[filter] : pipe[filter];
    if (!p) {
      p = make_pipeline(filter, fade ? 1 : 0);
      if (!p) { std::fprintf(stderr, "gpu present: the filter %u pipeline failed to compile; nearest instead\n", filter); p = fade ? pipe_fade[0] : pipe[0]; }
    }
    return p;
  }

  // The merge pipeline, or null (said once): the caller's frame then shows without its 3D layer.
  VkPipeline merge_pipeline(bool fade) {
    VkPipeline& p = pipe_merge[fade ? 1 : 0];
    if (p || merge_failed) return p;
    if (!fmod_merge) {
      VkShaderModuleCreateInfo si{}; si.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
      si.codeSize = static_cast<size_t>(ds_present_merge_end - ds_present_merge_data);
      si.pCode = reinterpret_cast<const u32*>(ds_present_merge_data);
      spv_override("present_merge_frag.spv", si);
      if (a->vkCreateShaderModule(vk->dev, &si, nullptr, &fmod_merge) != VK_SUCCESS) fmod_merge = VK_NULL_HANDLE;
    }
    if (fmod_merge) p = make_pipeline(0, fade ? 1 : 0, true);
    if (!p) { merge_failed = true; std::fprintf(stderr, "gpu present: the 3D merge pipeline failed to compile\n"); }
    return p;
  }

  // The pipeline for a view that uses `feat` alone; the full one if it does not compile.
  // `pre`: the merge's own pass (rp_pre); no other pipeline can stand in there, so null if it does not compile.
  VkPipeline feat_pipeline(u32 filter, bool fade, bool merge, u32 feat, bool pre = false) {
    VkPipeline full = merge ? merge_pipeline(fade) : view_pipeline(filter, fade);
    if (!full) return full;
    const u32 key = filter | (fade ? 16u : 0u) | (merge ? 32u : 0u) | (pre ? 64u : 0u) | (feat << 8);
    auto it = pipe_feat.find(key);
    if (it == pipe_feat.end()) {
      VkPipeline p = make_pipeline(filter, fade ? 1 : 0, merge, feat, pre ? rp_pre : VK_NULL_HANDLE);
      it = pipe_feat.emplace(key, p ? p : VK_NULL_HANDLE).first;
    }
    return it->second ? it->second : pre ? VK_NULL_HANDLE : full;
  }

  u32 find_mem(u32 bits, VkMemoryPropertyFlags want) const {
    for (u32 i = 0; i < memprops.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    for (u32 i = 0; i < memprops.memoryTypeCount; ++i) if (bits & (1u << i)) return i;
    return ~0u;
  }

  void drop_import(Imported& b) {
#if DSPERATE_PI4
    if (b.fb_srgb) a->vkDestroyFramebuffer(vk->dev, b.fb_srgb, nullptr);
    if (b.view_srgb) a->vkDestroyImageView(vk->dev, b.view_srgb, nullptr);
    b.fb_srgb = VK_NULL_HANDLE; b.view_srgb = VK_NULL_HANDLE;
#endif
    if (b.fb) a->vkDestroyFramebuffer(vk->dev, b.fb, nullptr);
    if (b.view) a->vkDestroyImageView(vk->dev, b.view, nullptr);
    if (b.img) a->vkDestroyImage(vk->dev, b.img, nullptr);
    if (b.mem) a->vkFreeMemory(vk->dev, b.mem, nullptr);
#if DSPERATE_PI4
    b.holds = 0; b.area[0] = b.area[1] = 0;
#endif
    b.fb = VK_NULL_HANDLE; b.view = VK_NULL_HANDLE; b.img = VK_NULL_HANDLE; b.mem = VK_NULL_HANDLE;
  }

  // Import a tier dma-buf as a LINEAR B8G8R8A8 image, the render pass's
  // colour attachment.
  bool import(const ScanoutOut::DmabufPlane& p, Imported& b, std::string* why) {
    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    const bool mod = dev->limits().drm_modifier;
    // A buffer at an offset in a larger dma-buf (fbdev: the panel buffers of fb0's one export) is bound at that
    // offset in the imported memory, not placed by the plane layout: the PowerVR driver reads the plane offset
    // as 0, so every image landed on buffer 0 and the others showed black.
    const VkDeviceSize at = p.offset;
    VkSubresourceLayout plane{}; plane.offset = 0; plane.rowPitch = p.stride_bytes;
    VkImageDrmFormatModifierExplicitCreateInfoEXT mex{};
    mex.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    mex.drmFormatModifier = 0;   // DRM_FORMAT_MOD_LINEAR
    mex.drmFormatModifierPlaneCount = 1;
    mex.pPlaneLayouts = &plane;
    VkExternalMemoryImageCreateInfo ext{};
    ext.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext.pNext = mod ? static_cast<const void*>(&mex) : nullptr;
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.pNext = &ext;
#if DSPERATE_PI4
    // V3D writes the screen filters through an sRGB view of the same memory.
    const VkFormat both[2] = {fmt, VK_FORMAT_B8G8R8A8_SRGB};
    VkImageFormatListCreateInfo fl{}; fl.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO; fl.viewFormatCount = 2; fl.pViewFormats = both;
    if (v3d) { fl.pNext = ext.pNext; ext.pNext = &fl; ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; }
#endif
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {p.width, p.height, 1};
    ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = mod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (a->vkCreateImage(vk->dev, &ii, nullptr, &b.img) != VK_SUCCESS) { if (why) *why = "vkCreateImage (imported) failed"; return false; }
    if (!mod) {
      // Without the modifier extension the driver picks the pitch; must match
      // the tier's or the picture shears.
      VkImageSubresource sr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0}; VkSubresourceLayout got{};
      a->vkGetImageSubresourceLayout(vk->dev, b.img, &sr, &got);
      if (got.rowPitch != p.stride_bytes) { if (why) *why = "LINEAR image pitch differs from the scanout pitch"; drop_import(b); return false; }
    }
    VkMemoryRequirements mr{}; a->vkGetImageMemoryRequirements(vk->dev, b.img, &mr);
    VkMemoryFdPropertiesKHR fp{}; fp.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    if (a->vkGetMemoryFdPropertiesKHR(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, p.fd, &fp) != VK_SUCCESS) { if (why) *why = "vkGetMemoryFdPropertiesKHR failed"; drop_import(b); return false; }
    const u32 type = find_mem(fp.memoryTypeBits & mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == ~0u) { if (why) *why = "no memory type for the imported dma-buf"; drop_import(b); return false; }
    const int dfd = dup(p.fd);   // the import takes ownership of the fd on success
    VkMemoryDedicatedAllocateInfo ded{}; ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO; ded.image = b.img;
    if (at && mr.alignment && at % mr.alignment) { close(dfd); if (why) *why = "scanout buffer offset not aligned for the image"; drop_import(b); return false; }
    VkImportMemoryFdInfoKHR imp{}; imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR; imp.pNext = at ? nullptr : &ded;   // a dedicated allocation binds at 0 only
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT; imp.fd = dfd;
    VkMemoryAllocateInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.pNext = &imp;
    ai.allocationSize = at + mr.size; ai.memoryTypeIndex = type;
    if (a->vkAllocateMemory(vk->dev, &ai, nullptr, &b.mem) != VK_SUCCESS) { close(dfd); if (why) *why = "vkAllocateMemory (import) failed"; drop_import(b); return false; }
    if (a->vkBindImageMemory(vk->dev, b.img, b.mem, at) != VK_SUCCESS) { if (why) *why = "vkBindImageMemory failed"; drop_import(b); return false; }
    VkImageViewCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = b.img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (a->vkCreateImageView(vk->dev, &vi, nullptr, &b.view) != VK_SUCCESS) { if (why) *why = "vkCreateImageView failed"; drop_import(b); return false; }
    VkFramebufferCreateInfo fci{}; fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO; fci.renderPass = rp;
    fci.attachmentCount = 1; fci.pAttachments = &b.view; fci.width = p.width; fci.height = p.height; fci.layers = 1;
    if (a->vkCreateFramebuffer(vk->dev, &fci, nullptr, &b.fb) != VK_SUCCESS) { if (why) *why = "vkCreateFramebuffer on the import failed"; drop_import(b); return false; }
#if DSPERATE_PI4
    if (v3d && rp_srgb) {   // without it the filters encode for themselves
      vi.format = VK_FORMAT_B8G8R8A8_SRGB; fci.renderPass = rp_srgb; fci.pAttachments = &b.view_srgb;
      if (a->vkCreateImageView(vk->dev, &vi, nullptr, &b.view_srgb) != VK_SUCCESS) b.view_srgb = VK_NULL_HANDLE;
      else if (a->vkCreateFramebuffer(vk->dev, &fci, nullptr, &b.fb_srgb) != VK_SUCCESS) b.fb_srgb = VK_NULL_HANDLE;
    }
#endif
    VkDescriptorBufferInfo dbi{}; dbi.buffer = gpu::vk::vk_buf(src); dbi.range = VK_WHOLE_SIZE;
    for (int s = 0; s < kSlots; ++s) for (int scr = 0; scr < 2; ++scr) {   // a set per screen: they differ in the 3D merge's layer (binding 6)
      VkDescriptorBufferInfo doi{}; doi.buffer = gpu::vk::vk_buf(over[s]); doi.range = VK_WHOLE_SIZE;
      VkDescriptorBufferInfo dti{}; dti.buffer = gpu::vk::vk_buf(tab[s]); dti.range = VK_WHOLE_SIZE;
      const VkDescriptorBufferInfo* bi[kBindings] = {&dbi, &doi, &dti};
      // Binding 6 names a valid image until a merge frame gives it the raster's (only the merge pipeline reads it).
#if DSPERATE_PI4
      const VkDescriptorImageInfo ii[kImageBindings] = {{fsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {fsamp, fview_srgb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
#else
      const VkDescriptorImageInfo ii[kImageBindings] = {{fsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {fsamp, fview_srgb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {lsamp, fview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
#endif
      VkWriteDescriptorSet w[kBindings + kImageBindings]{};
      for (u32 i = 0; i < kBindings + kImageBindings; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet = b.set[s][scr]; w[i].dstBinding = i + 1; w[i].descriptorCount = 1;
        if (i < kBindings) { w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[i].pBufferInfo = bi[i]; }
        else { w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[i].pImageInfo = &ii[i - kBindings]; }
      }
      a->vkUpdateDescriptorSets(vk->dev, kBindings + kImageBindings, w, 0, nullptr);
    }
    return true;
  }

  bool import_all(ScanoutOut& out, std::string* why) {
    for (int i = 0; i < nbufs; ++i) drop_import(bufs[i]);
    nbufs = 0;
    const int n = out.bufs();
    if (n <= 0 || n > kMaxBufs) { if (why) *why = "tier buffer count out of range"; return false; }
    // Overlays follow the tier's size; must precede the descriptor writes below.
    {
      ScanoutOut::DmabufPlane p0;
      if (!out.dmabuf_plane(0, p0)) { if (why) *why = "tier has no dma-buf"; return false; }
      const size_t need = sizeof(u32) * p0.width * p0.height;
      for (int s = 0; s < kSlots; ++s) {
        if (over[s] && over[s].size >= need) continue;
        if (over[s]) dev->free(over[s]);
        over[s] = dev->alloc(need, Access::CpuRead);
        if (!over[s]) { if (why) *why = "overlay allocation failed"; return false; }
        std::memset(over[s].ptr, 0, need);
        dev->flush(over[s], 0, need);
      }
      over_lw = over_lh = 0;   // overlay() starts each slot clean at new geometry
    }
    for (int i = 0; i < n; ++i) {
      ScanoutOut::DmabufPlane p;
      if (!out.dmabuf_plane(i, p)) { if (why) *why = "tier has no dma-buf for its buffer"; return false; }
      if (i == 0) { w = p.width; h = p.height; }
      bufs[i].fd = p.fd; bufs[i].stride = p.stride_bytes;
      if (!import(p, bufs[i], why)) return false;
      ++nbufs;
    }
    return true;
  }

  void retire(ScanoutOut& out) {
    if (pending_slot < 0) return;
    const auto t0 = std::chrono::steady_clock::now();
    const VkResult r = a->vkWaitForFences(vk->dev, 1, &fence[pending_slot], VK_TRUE, 100'000'000ull);
    const u64 ns = static_cast<u64>((std::chrono::steady_clock::now() - t0).count());
    wait_ns += ns; ++waits; if (ns > 1'000'000) ++late;
    if (r != VK_SUCCESS) std::fprintf(stderr, "gpu present: fence wait failed (%d); the frame is shown as it is\n", static_cast<int>(r));
    fence_live[pending_slot] = false;
    if (tl_pool) {
      u64 ts[2] = {}; const double tick = dev->limits().timestamp_period_ns;
      if (a->vkGetQueryPoolResults(vk->dev, tl_pool, 2u * static_cast<u32>(pending_slot), 2, sizeof ts, ts, sizeof(u64), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
        gpu::tl::ev("P_gpu", static_cast<u64>(static_cast<double>(ts[0]) * tick), static_cast<u64>(static_cast<double>(ts[1]) * tick), tl_id);
      gpu::tl::ev("P_retire", ns, 0, tl_id);
    }
    out.end_frame();
    gpu::tl::ev("P_commit", 0, 0, tl_id);
    pending_slot = -1; pending_buf = -1;
  }

  ~Impl() {
    if (!vk) return;
    a->vkDeviceWaitIdle(vk->dev);
    for (int i = 0; i < nbufs; ++i) drop_import(bufs[i]);
    for (int s = 0; s < kSlots; ++s) if (fence[s]) a->vkDestroyFence(vk->dev, fence[s], nullptr);
    if (cmdpool) a->vkDestroyCommandPool(vk->dev, cmdpool, nullptr);
    if (pool) a->vkDestroyDescriptorPool(vk->dev, pool, nullptr);
    for (u32 f = 0; f < kFilters; ++f) {
      if (pipe[f] && (f == 0 || pipe[f] != pipe[0])) a->vkDestroyPipeline(vk->dev, pipe[f], nullptr);
      if (pipe_fade[f] && (f == 0 || pipe_fade[f] != pipe_fade[0])) a->vkDestroyPipeline(vk->dev, pipe_fade[f], nullptr);
    }
    if (fsamp) a->vkDestroySampler(vk->dev, fsamp, nullptr);
    if (lsamp) a->vkDestroySampler(vk->dev, lsamp, nullptr);
    for (VkPipeline p : pipe_merge) if (p) a->vkDestroyPipeline(vk->dev, p, nullptr);
    for (auto& kv : pipe_feat) if (kv.second) a->vkDestroyPipeline(vk->dev, kv.second, nullptr);
    if (fmod_merge) a->vkDestroyShaderModule(vk->dev, fmod_merge, nullptr);
#if DSPERATE_PI4
    for (auto& kv : pre) drop_pre(kv.second);
#else
    drop_pre();
#endif
    if (rp_pre) a->vkDestroyRenderPass(vk->dev, rp_pre, nullptr);
    if (fview) a->vkDestroyImageView(vk->dev, fview, nullptr);
    if (fview_srgb) a->vkDestroyImageView(vk->dev, fview_srgb, nullptr);
    if (fimg) a->vkDestroyImage(vk->dev, fimg, nullptr);
    if (fmem) a->vkFreeMemory(vk->dev, fmem, nullptr);
    if (pipe_over) a->vkDestroyPipeline(vk->dev, pipe_over, nullptr);
    if (rp) a->vkDestroyRenderPass(vk->dev, rp, nullptr);
    for (int s = 0; s < kSlots; ++s) if (over[s]) dev->free(over[s]);
    for (int s = 0; s < kSlots; ++s) if (tab[s]) dev->free(tab[s]);
    if (layout) a->vkDestroyPipelineLayout(vk->dev, layout, nullptr);
    if (dsl) a->vkDestroyDescriptorSetLayout(vk->dev, dsl, nullptr);
    if (vmod) a->vkDestroyShaderModule(vk->dev, vmod, nullptr);
#if DSPERATE_PI4
    for (auto& q : pipe_2d) if (q.second) a->vkDestroyPipeline(vk->dev, q.second, nullptr);
    for (auto& q : pipe_screen) if (q.second) a->vkDestroyPipeline(vk->dev, q.second, nullptr);
    for (Pattern& p : patterns) drop_pattern(p);
    if (psamp) a->vkDestroySampler(vk->dev, psamp, nullptr);
    if (rp_pat) a->vkDestroyRenderPass(vk->dev, rp_pat, nullptr);
    if (rp_srgb) a->vkDestroyRenderPass(vk->dev, rp_srgb, nullptr);
    for (VkPipeline q : pipe_v3d) if (q) a->vkDestroyPipeline(vk->dev, q, nullptr);
    if (vmod_v3d) a->vkDestroyShaderModule(vk->dev, vmod_v3d, nullptr);
    if (fmod_v3d) a->vkDestroyShaderModule(vk->dev, fmod_v3d, nullptr);
#endif
    if (fmod) a->vkDestroyShaderModule(vk->dev, fmod, nullptr);
    if (src) dev->free(src);
    if (frames) {
      const double k = 1.0 / (static_cast<double>(frames) * 1e6);
      std::fprintf(stderr, "gpu present: %llu frames on %s; previous-frame fence wait %.3f ms mean, %llu waits over 1 ms\n",
                   static_cast<unsigned long long>(frames), dev->name().c_str(),
                   waits ? static_cast<double>(wait_ns) / static_cast<double>(waits) / 1e6 : 0.0, static_cast<unsigned long long>(late));
      std::fprintf(stderr, "gpu present: per frame -- retire %.3f ms (fence + end_frame), begin_frame %.3f, upload %.3f, record+submit %.3f\n",
                   static_cast<double>(t_retire) * k, static_cast<double>(t_begin) * k, static_cast<double>(t_upload) * k, static_cast<double>(t_submit) * k);
      if (dup_checked) std::fprintf(stderr, "gpu present: duplicate check: %llu duplicates presented and compared, %llu differed from the frame before\n", static_cast<unsigned long long>(dup_checked), static_cast<unsigned long long>(dup_bad));
      if (skipped) std::fprintf(stderr, "gpu present: %llu frames were the picture already shown and not presented\n", static_cast<unsigned long long>(skipped));
      if (merge_frames) std::fprintf(stderr, "gpu present: %llu frames with the 3D layer merged here, %llu of them at the layer's scale first\n", static_cast<unsigned long long>(merge_frames), static_cast<unsigned long long>(pre_frames));
      if (chk_frames) std::fprintf(stderr, "gpu present: 3D merge check -- %llu of %llu merged pixels differed from the CPU merge in %llu screens (%llu of their frame's 3D, %llu of a capture shown again)\n", static_cast<unsigned long long>(chk_bad), static_cast<unsigned long long>(chk_px), static_cast<unsigned long long>(chk_frames), static_cast<unsigned long long>(chk_live), static_cast<unsigned long long>(chk_cap));
      if (now_n) std::fprintf(stderr, "gpu present: submit-to-signal %.3f ms mean (DS_PRESENT_WAITNOW)\n", static_cast<double>(now_ns) / static_cast<double>(now_n) / 1e6);
    }
  }
};

std::unique_ptr<GpuPresent> GpuPresent::open(ScanoutOut& out, std::string* why) {
  auto fail = [&](const char* m) { if (why) *why = m; return nullptr; };
  std::unique_ptr<GpuPresent> self(new GpuPresent());
  self->d_ = std::make_unique<Impl>();
  Impl& d = *self->d_;
  // One Vulkan context for the process: both windows of a dual-window layout share it.
  d.dev = Device::shared(why);
  if (!d.dev) return nullptr;
  if (!d.dev->limits().dmabuf_import) return fail("driver has no dma-buf import");
  d.vk = d.dev->internal();
  if (!d.vk || !d.vk->api) return fail("no Vulkan context");
  d.a = d.vk->api;
  if (!d.a->vkCreateImage || !d.a->vkGetMemoryFdPropertiesKHR || !d.a->vkCreateGraphicsPipelines || !d.a->vkCmdSetBlendConstants) return fail("image or graphics entry points missing");
  if (!d.dev->limits().graphics) return fail("the queue does no graphics");
  d.a->vkGetPhysicalDeviceMemoryProperties(d.vk->phys, &d.memprops);

  d.src = d.dev->alloc(sizeof(u32) * (kSlotWords * kSlots + kLutWords), Access::CpuWrite);
  if (!d.src) return fail("source buffer allocation failed");
  for (int s = 0; s < kSlots; ++s) { d.tab[s] = d.dev->alloc(sizeof(u32) * kGridTabWords, Access::CpuWrite); if (!d.tab[s]) return fail("grid table allocation failed"); std::memset(d.tab[s].ptr, 0, sizeof(u32) * kGridTabWords); }
  {
    // The filters' image: 256x192, a layer per screen per slot, B8G8R8A8 as the
    // frame's 0xAARRGGBB words lie in memory, with an sRGB view beside the UNORM one.
    VkImageCreateInfo ii{}; ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO; ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_B8G8R8A8_UNORM; ii.extent = {256, 192, 1}; ii.mipLevels = 1; ii.arrayLayers = 2 * kSlots;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d.a->vkCreateImage(d.vk->dev, &ii, nullptr, &d.fimg) != VK_SUCCESS) return fail("filter image creation failed");
    VkMemoryRequirements mr{}; d.a->vkGetImageMemoryRequirements(d.vk->dev, d.fimg, &mr);
    VkMemoryAllocateInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize = mr.size;
    ai.memoryTypeIndex = d.find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == ~0u || d.a->vkAllocateMemory(d.vk->dev, &ai, nullptr, &d.fmem) != VK_SUCCESS ||
        d.a->vkBindImageMemory(d.vk->dev, d.fimg, d.fmem, 0) != VK_SUCCESS) return fail("filter image memory failed");
    VkImageViewCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = d.fimg; vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.format = VK_FORMAT_B8G8R8A8_UNORM; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2 * kSlots};
    if (d.a->vkCreateImageView(d.vk->dev, &vi, nullptr, &d.fview) != VK_SUCCESS) return fail("filter image view failed");
    vi.format = VK_FORMAT_B8G8R8A8_SRGB;
    if (d.a->vkCreateImageView(d.vk->dev, &vi, nullptr, &d.fview_srgb) != VK_SUCCESS) return fail("filter sRGB view failed");
    VkSamplerCreateInfo sci{}; sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO; sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (d.a->vkCreateSampler(d.vk->dev, &sci, nullptr, &d.fsamp) != VK_SUCCESS) return fail("filter sampler failed");
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    if (d.a->vkCreateSampler(d.vk->dev, &sci, nullptr, &d.lsamp) != VK_SUCCESS) return fail("layer sampler failed");
  }

#if DSPERATE_PI4
  { const char* e = std::getenv("DS_PRESENT_V3D"); d.v3d = d.dev->limits().vendor_id == 0x14E4u && !(e && std::atoi(e) == 0); }
#endif
  VkShaderModuleCreateInfo si{}; si.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  si.codeSize = static_cast<size_t>(ds_present_vert_end - ds_present_vert_data);
  si.pCode = reinterpret_cast<const u32*>(ds_present_vert_data);
  if (d.a->vkCreateShaderModule(d.vk->dev, &si, nullptr, &d.vmod) != VK_SUCCESS) return fail("present_vert.spv rejected by the driver");
  si.codeSize = static_cast<size_t>(ds_present_frag_end - ds_present_frag_data);
  si.pCode = reinterpret_cast<const u32*>(ds_present_frag_data);
  spv_override("present_frag.spv", si);
  if (d.a->vkCreateShaderModule(d.vk->dev, &si, nullptr, &d.fmod) != VK_SUCCESS) return fail("present_frag.spv rejected by the driver");

  VkDescriptorSetLayoutBinding b[kBindings + kImageBindings]{};
  for (u32 i = 0; i < kBindings + kImageBindings; ++i) {
    b[i].binding = i + 1; b[i].descriptorCount = 1; b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b[i].descriptorType = i < kBindings ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  }
  VkDescriptorSetLayoutCreateInfo dl{}; dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO; dl.bindingCount = kBindings + kImageBindings; dl.pBindings = b;
  if (d.a->vkCreateDescriptorSetLayout(d.vk->dev, &dl, nullptr, &d.dsl) != VK_SUCCESS) return fail("descriptor set layout failed");
  VkPushConstantRange pcr{}; pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT; pcr.size = sizeof(Push);
  VkPipelineLayoutCreateInfo pl{}; pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO; pl.setLayoutCount = 1; pl.pSetLayouts = &d.dsl;
  pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pcr;
  if (d.a->vkCreatePipelineLayout(d.vk->dev, &pl, nullptr, &d.layout) != VK_SUCCESS) return fail("pipeline layout failed");

  // The buffer is cleared in the tile (the letterbox, no load) and written
  // out once; the tier's reader comes after the fence.
  VkAttachmentDescription at{}; at.format = VK_FORMAT_B8G8R8A8_UNORM; at.samples = VK_SAMPLE_COUNT_1_BIT;
  at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
  VkSubpassDependency dep{}; dep.srcSubpass = 0; dep.dstSubpass = VK_SUBPASS_EXTERNAL;
  dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; dep.dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
  dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; dep.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
  VkRenderPassCreateInfo rci{}; rci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO; rci.attachmentCount = 1; rci.pAttachments = &at;
  rci.subpassCount = 1; rci.pSubpasses = &sp; rci.dependencyCount = 1; rci.pDependencies = &dep;
  if (d.a->vkCreateRenderPass(d.vk->dev, &rci, nullptr, &d.rp) != VK_SUCCESS) return fail("render pass failed");
#if DSPERATE_PI4
  if (d.v3d) {
    at.format = VK_FORMAT_B8G8R8A8_SRGB;
    if (d.a->vkCreateRenderPass(d.vk->dev, &rci, nullptr, &d.rp_srgb) != VK_SUCCESS) d.rp_srgb = VK_NULL_HANDLE;
  }
#endif

  // Nearest at open (the filters' variants on first use).
  d.pipe[0] = d.make_pipeline(0, 0);
  if (!d.pipe[0]) return fail("present pipeline failed to compile");
  d.pipe_fade[0] = d.make_pipeline(0, 1);
  if (!d.pipe_fade[0]) return fail("fade pipeline failed to compile");
  d.pipe_over = d.make_pipeline(0, 2, false, 4u);   // the overlay's branch alone
  if (!d.pipe_over) return fail("overlay pipeline failed to compile");

  const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxBufs * kSlots * 2 * kBindings}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxBufs * kSlots * 2 * kImageBindings}};
  VkDescriptorPoolCreateInfo dp{}; dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO; dp.maxSets = kMaxBufs * kSlots * 2; dp.poolSizeCount = 2; dp.pPoolSizes = ps;
  if (d.a->vkCreateDescriptorPool(d.vk->dev, &dp, nullptr, &d.pool) != VK_SUCCESS) return fail("descriptor pool failed");
  {
    VkDescriptorSetLayout layouts[kMaxBufs * kSlots * 2]; for (auto& l : layouts) l = d.dsl;
    VkDescriptorSet sets[kMaxBufs * kSlots * 2];
    VkDescriptorSetAllocateInfo da{}; da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO; da.descriptorPool = d.pool; da.descriptorSetCount = kMaxBufs * kSlots * 2; da.pSetLayouts = layouts;
    if (d.a->vkAllocateDescriptorSets(d.vk->dev, &da, sets) != VK_SUCCESS) return fail("descriptor sets failed");
    for (int i = 0; i < kMaxBufs; ++i) for (int s = 0; s < kSlots; ++s) for (int scr = 0; scr < 2; ++scr) d.bufs[i].set[s][scr] = sets[(i * kSlots + s) * 2 + scr];
  }

  VkCommandPoolCreateInfo cpi{}; cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; cpi.queueFamilyIndex = d.vk->qfam;
  if (d.a->vkCreateCommandPool(d.vk->dev, &cpi, nullptr, &d.cmdpool) != VK_SUCCESS) return fail("command pool failed");
  VkCommandBufferAllocateInfo cba{}; cba.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO; cba.commandPool = d.cmdpool;
  cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cba.commandBufferCount = kSlots;
  if (d.a->vkAllocateCommandBuffers(d.vk->dev, &cba, d.cmd) != VK_SUCCESS) return fail("command buffers failed");
  VkFenceCreateInfo fi{}; fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  for (int s = 0; s < kSlots; ++s) if (d.a->vkCreateFence(d.vk->dev, &fi, nullptr, &d.fence[s]) != VK_SUCCESS) return fail("fence creation failed");
  if (gpu::tl::on() && d.dev->limits().timestamp_period_ns > 0 && d.a->vkCreateQueryPool) {
    VkQueryPoolCreateInfo qi{}; qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO; qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2 * kSlots;
    if (d.a->vkCreateQueryPool(d.vk->dev, &qi, nullptr, &d.tl_pool) != VK_SUCCESS) d.tl_pool = VK_NULL_HANDLE;
  }
  {
    // Every layer readable once, so a nearest frame's descriptors name a valid layout.
    VkCommandBufferBeginInfo bi{}; bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    d.a->vkBeginCommandBuffer(d.cmd[0], &bi);
    VkImageMemoryBarrier ib{}; ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; ib.image = d.fimg; ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2 * kSlots};
    ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    d.a->vkCmdPipelineBarrier(d.cmd[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    d.a->vkEndCommandBuffer(d.cmd[0]);
    VkSubmitInfo sub{}; sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; sub.commandBufferCount = 1; sub.pCommandBuffers = &d.cmd[0];
    if (d.a->vkQueueSubmit(d.vk->queue, 1, &sub, d.fence[0]) != VK_SUCCESS) return fail("filter image setup failed");
    d.a->vkWaitForFences(d.vk->dev, 1, &d.fence[0], VK_TRUE, ~0ull);
    d.a->vkResetFences(d.vk->dev, 1, &d.fence[0]);
  }

  if (!d.import_all(out, why)) return nullptr;
  return self;
}

u32* GpuPresent::overlay(int lw, int lh) {
  Impl& d = *d_;
  const int slot = static_cast<int>(d.frame % kSlots);
  if (!d.over[slot]) return nullptr;
  u32* px = static_cast<u32*>(d.over[slot].ptr);
  if (lw != d.over_lw || lh != d.over_lh) {
    // New geometry: every slot starts clean.
    for (int s = 0; s < kSlots; ++s) { std::memset(d.over[s].ptr, 0, d.over[s].size); d.over_dirty[s] = SDL_Rect{0, 0, 0, 0}; }
    d.over_lw = lw; d.over_lh = lh;
  } else {
    const SDL_Rect r = d.over_dirty[slot];
    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y), x1 = std::min(lw, r.x + r.w), y1 = std::min(lh, r.y + r.h);
    for (int y = y0; y < y1; ++y) std::memset(px + static_cast<size_t>(y) * lw + x0, 0, static_cast<size_t>(x1 - x0) * sizeof(u32));
    d.over_dirty[slot] = SDL_Rect{0, 0, 0, 0};
  }
  return px;
}

GpuPresent::~GpuPresent() = default;

const std::string& GpuPresent::device_name() const { return d_->dev->name(); }

bool GpuPresent::reimport(ScanoutOut& out) {
  Impl& d = *d_;
  d.a->vkDeviceWaitIdle(d.vk->dev);
  d.pending_slot = -1; d.pending_buf = -1;
  d.fence_live[0] = d.fence_live[1] = false;
  d.key_ok = false; d.key_px = nullptr;   // new buffers: none of them holds the picture
  std::string why;
  if (d.import_all(out, &why)) return true;
  std::fprintf(stderr, "gpu present: re-import after resize failed (%s)\n", why.c_str());
  return false;
}

void GpuPresent::flush(ScanoutOut& out) { d_->retire(out); }

#if DSPERATE_PI4
void GpuPresent::set_filter_2d(u32 level) {
  static const bool env = std::getenv("DS_2D_FILTER") != nullptr;   // which then has the say
  if (!env) d_->filter_2d.store(std::min(level, 6u), std::memory_order_relaxed);
}
void GpuPresent::set_parts(const ScanoutOut::Part* p, int n) {
  d_->parts = std::clamp(n, 0, ScanoutOut::PARTS);
  for (int k = 0; k < d_->parts; ++k) d_->part[k] = p[k];
}
bool GpuPresent::filter_2d_supported() const { return d_->v3d; }

#endif
bool GpuPresent::present(ScanoutOut& out, const u32* const fb[2], const View* views, int nviews, int rot, int lw, int lh, u8 inset_alpha,
                         SDL_Rect drawn, u32 grid, const gpu::kern::ColourLut* colour, u32 filter, const Merge3D* merge) {
  Impl& d = *d_;
  const Api& a = *d.a;
  // The previous frame first: its fence, then its buffer to the tier. Only
  // then is a new buffer taken, so the tier's queue sees frames in order.
  auto now = [] { return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()); };
  u64 t0 = now();
  d.retire(out);
  // A layer handed over as a ticket: its frame's submit may still be on the raster's thread. Found here, off the emulation thread.
  Merge3D found;
  if (merge && (merge->s[0].later || merge->s[1].later)) {
    found = *merge;
    for (Merge3D::Screen& m : found.s) {
      if (!m.later) continue;
      gpu::Layer3D l; l.scale2 = m.scale2; l.gen = m.gen; l.later = m.later; l.job = m.job; l.from = m.from; l.live = m.live;
      const bool ok = l.resolve();
      m.later = nullptr; m.view = ok ? l.view : 0; m.scale2 = l.scale2; m.gen = l.gen; m.drawn = ok ? l.drawn : 0; m.wait = ok ? l.wait : nullptr;
    }
    merge = &found;
  }
  // A duplicate is not presented. A game that draws at 30 or 20 frames a second, a still bottom screen and a
  // menu give the frame that is already on the panel again; drawing it into another buffer costs the GPU the
  // whole pass (2-5 ms for two 4x views on the Mali-G52, and a place in the queue the 3D raster's frame waits
  // behind) to change nothing. The picture is the one last submitted when everything that decides it is: the
  // shown screens' frames, the views and how they are drawn, the merge's planes and the 3D image they take (the
  // frame that drew it: a frame the raster reused is the same image under a later number), and no overlay in
  // either. Then no buffer is taken: the tier goes on showing the last one. DS_PRESENT_SKIP=0: every frame.
  // DS_PRESENT_SKIP=check: a duplicate is presented all the same and its buffer compared with the one before
  // (what a skip would have left on the panel against what was due there); the count is reported at the end.
  // DS_PRESENT_DUP_STAT=1: per 600 presents of this window, how many were such duplicates, and how many more
  // had the same 2D with another 3D frame.
  u64 kh = 1469598103934665603ull, kg[2] = {0, 0};
#if DSPERATE_PI4
  u64 fb_h[2] = {0, 0};   // of a shown screen's frame and its colour correction
#endif
  bool any_merge = false;
  const bool overlay_busy = drawn.w > 0 && drawn.h > 0;
  {
    auto mix = [&](const void* data, size_t words) {   // `words` 32-bit words at `data`
      const unsigned char* w = static_cast<const unsigned char*>(data);
      u64 h0 = kh, h1 = kh ^ 0x9E3779B97F4A7C15ull, h2 = kh + 0xC2B2AE3D27D4EB4Full, h3 = ~kh;
      size_t i = 0;
      for (; i + 8 <= words; i += 8) {
        // Four loads of their own: as one 32-byte copy GCC took the words through a vector register and the stack.
        u64 x0, x1, x2, x3;
        std::memcpy(&x0, w + i * 4, 8); std::memcpy(&x1, w + i * 4 + 8, 8); std::memcpy(&x2, w + i * 4 + 16, 8); std::memcpy(&x3, w + i * 4 + 24, 8);
        h0 = (h0 ^ x0) * 0x9E3779B97F4A7C15ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ x1) * 0xC2B2AE3D27D4EB4Full; h1 ^= h1 >> 31;
        h2 = (h2 ^ x2) * 0x165667B19E3779F9ull; h2 ^= h2 >> 27;
        h3 = (h3 ^ x3) * 0xD6E8FEB86659FD93ull; h3 ^= h3 >> 32;
      }
      const unsigned char* const tail = w + i * 4;
      for (size_t j = 0, rem = words & 7; j < rem; ++j) { u32 x; std::memcpy(&x, tail + j * 4, 4); h0 = (h0 ^ x) * 0x9E3779B97F4A7C15ull; h0 ^= h0 >> 29; }
      kh = (h0 ^ (h1 << 1 | h1 >> 63) ^ (h2 << 2 | h2 >> 62) ^ (h3 << 3 | h3 >> 61)) * 1099511628211ull;
    };
    bool seen[2] = {false, false};
#if !DSPERATE_PI4
    const u32 frame_meta[8] = {static_cast<u32>(nviews), static_cast<u32>(rot), static_cast<u32>(lw), static_cast<u32>(lh), inset_alpha, grid, filter, colour ? 1u : 0u};
    mix(frame_meta, 8);
#endif
    if (colour) mix(colour, sizeof(*colour) / sizeof(u32));
#if DSPERATE_PI4
    const u64 colour_h = kh;
    const u32 frame_meta[8] = {static_cast<u32>(nviews), static_cast<u32>(rot), static_cast<u32>(lw), static_cast<u32>(lh), inset_alpha, grid, filter | (d.filter_2d.load(std::memory_order_relaxed) << 8), colour ? 1u : 0u};
    mix(frame_meta, 8);
    for (int k = 0; k < d.parts; ++k) {
      static_assert(sizeof(ScanoutOut::Part) == 8 * sizeof(u32));
      mix(&d.part[k], 8);
    }
#endif
    for (int v = 0; v < nviews; ++v) {
      const int k = views[v].screen & 1;
      const u32 meta[8] = {static_cast<u32>(views[v].screen), static_cast<u32>(views[v].rect.x), static_cast<u32>(views[v].rect.y), static_cast<u32>(views[v].rect.w), static_cast<u32>(views[v].rect.h),
                           (views[v].shown ? 1u : 0u) | (views[v].blends ? 2u : 0u) | (views[v].grid ? 4u : 0u) | (views[v].plain ? 8u : 0u), 0u, 0u};
      mix(meta, 8);
      if (!views[v].shown || seen[k]) continue;
      seen[k] = true;
#if DSPERATE_PI4
      const u64 before = kh;
      kh = colour_h; mix(fb[k], 49152); fb_h[k] = kh | 1u;
      kh = (before ^ kh) * 0x9E3779B97F4A7C15ull;
#else
      mix(fb[k], 49152);
#endif
      if (merge && merge->s[k].view && merge->s[k].words && merge->s[k].lines) {
        const Merge3D::Screen& m = merge->s[k];
        mix(m.words, 49152); mix(m.lines, 192); if (m.coords) mix(m.coords, 49152);
        const u32 mm[4] = {m.scale2, (m.live ? 1u : 0u) | (m.scrolled ? 2u : 0u) | (m.coords ? 4u : 0u), 0u, 0u};
        mix(mm, 4);
        kg[k] = (m.drawn ? m.drawn : m.gen) ^ (m.view << 20); any_merge = true;
      }
    }
  }
  const bool same_2d = d.key_ok && kh == d.key_h && !overlay_busy && !d.key_overlay;
  const bool duplicate = same_2d && kg[0] == d.key_g[0] && kg[1] == d.key_g[1];
  {
    static const bool on = std::getenv("DS_PRESENT_DUP_STAT") != nullptr;
    if (on) {
      struct St { u32 n = 0, same = 0, same2d = 0, ovl = 0, merged = 0; };
      static std::mutex sm; static std::unordered_map<const GpuPresent*, St> all;
      std::lock_guard<std::mutex> lk(sm);
      St& st = all[this];
      if (duplicate) ++st.same; else if (same_2d) ++st.same2d;
      st.ovl += overlay_busy; st.merged += any_merge;
      if (++st.n == 600) {
        std::fprintf(stderr, "present dup (%p): of 600 presents %u as the one before, %u more with the same 2D and another 3D frame; %u with a 3D merge, %u with the overlay drawing\n",
                     static_cast<const void*>(this), st.same, st.same2d, st.merged, st.ovl);
        st = St{};
      }
    }
  }
  {
    // (Not under DS_PRESENT_DUMP: its frame numbers count presents.)
    static const bool skip_on = !(std::getenv("DS_PRESENT_SKIP") && (std::getenv("DS_PRESENT_SKIP")[0] == '0' || std::getenv("DS_PRESENT_SKIP")[0] == 'c')) && !std::getenv("DS_PRESENT_DUMP");
    if (skip_on && duplicate) {
      // The frame before is with the tier (retired above); a tier that holds a frame back until the next one
      // is begun (DrmOut's queued flip) is told once that none follows.
      if (!d.skip_flushed) { out.flush(); d.skip_flushed = true; }
      out.note_duplicate();
      ++d.skipped;
      gpu::tl::ev("P_skip", 0, 0, d.tl_id);
      return true;
    }
  }
  d.key_ok = false;   // until this frame is submitted
  u64 t1 = now(); d.t_retire += t1 - t0;
  u32* px = out.begin_frame();
  if (!px) return false;
  u64 t2 = now(); d.t_begin += t2 - t1;
  const int buf = out.current();
#if DSPERATE_PI4
  out.set_parts(d.part, d.parts);
#endif
  if (buf < 0 || buf >= d.nbufs) { out.end_frame(); return false; }
  const int slot = static_cast<int>(d.frame % kSlots);
  if (d.fence_live[slot]) { a.vkWaitForFences(d.vk->dev, 1, &d.fence[slot], VK_TRUE, ~0ull); d.fence_live[slot] = false; }

  u32* dst = static_cast<u32*>(d.src.ptr) + static_cast<size_t>(slot) * kSlotWords;
  // Colour correction rides this copy, on the present thread: the core's
  // kernel line by line through a stack line (the buffer may be
  // write-combined: never read back), only for the screens this present
  // shows (one each under --dual-window). Per fragment in present.frag it
  // cost the Mali-G52 1.3-7 ms of GPU a frame, which the GPU 3D raster's
  // heavy frames could not spare.
  alignas(16) u32 line[256];
  bool shows[2] = {false, false};
  for (int v = 0; v < std::min(nviews, 2); ++v) if (views[v].shown) shows[views[v].screen & 1] = true;
  // A screen the merge shader will draw is corrected there, after its 3D layer is in: the table for it, once a
  // correction (no frame in flight reads it meanwhile: both slots are waited for).
  bool lut_on[2] = {false, false};
  if (colour && merge && d.merge_pipeline(false)) {
    for (int k = 0; k < 2; ++k) { const Merge3D::Screen& m = merge->s[k]; lut_on[k] = m.view && m.words && m.lines && shows[k]; }
    if ((lut_on[0] || lut_on[1]) && !(d.lut_valid && !std::memcmp(&d.lut_of, colour, sizeof d.lut_of))) {
      for (int s = 0; s < kSlots; ++s) if (d.fence_live[s]) { a.vkWaitForFences(d.vk->dev, 1, &d.fence[s], VK_TRUE, ~0ull); }
      u32* const t = static_cast<u32*>(d.src.ptr) + static_cast<size_t>(kSlots) * kSlotWords;
      for (u32 i = 0; i < kLutWords; ++i) {
        const u32 r = i & 63u, g = (i >> 6) & 63u, b = i >> 12;
        t[i] = gpu::kern::colour_pixel(*colour, 0xFF000000u | ((r << 2 | r >> 4) << 16) | ((g << 2 | g >> 4) << 8) | (b << 2 | b >> 4));
      }
      d.dev->flush(d.src, static_cast<size_t>(kSlots) * kSlotWords * sizeof(u32), kLutWords * sizeof(u32));
      std::memcpy(&d.lut_of, colour, sizeof d.lut_of); d.lut_valid = true;
    }
  }
  // A screen no view draws is not uploaded (each window's presenter under --dual-window has one): nothing samples it.
  // DS_PRESENT_COPY_ALL=1: both screens always, as before (for A/B).
  static const bool copy_all = std::getenv("DS_PRESENT_COPY_ALL") != nullptr;
  bool used[2] = {copy_all, copy_all};
  for (int v = 0; v < nviews; ++v) if (views[v].shown) used[views[v].screen & 1] = true;
  for (int s = 0; s < 2; ++s) {
    u32* const o = dst + static_cast<size_t>(s) * kFrameWords;
    if (!used[s]) continue;
    if (!colour || !shows[s] || lut_on[s]) { std::memcpy(o, fb[s], sizeof(u32) * kFrameWords); continue; }
    for (u32 y = 0; y < 192; ++y) {
      std::memcpy(line, fb[s] + y * 256, sizeof line);
      gpu::kern::active::colour_correct(*colour, line);
      std::memcpy(o + y * 256, line, sizeof line);
    }
  }
  // The 3D merge's planes, for each screen that has one and a view shown.
  bool merging[2] = {false, false}, bright[2] = {false, false};   // bright: some line of the screen has master brightness on
  for (int k = 0; k < 2; ++k) {
    if (!merge) break;
    const Merge3D::Screen& m = merge->s[k];
    if (!(m.view && m.words && m.lines && shows[k])) continue;
    merging[k] = true;
    if (m.wait) m.wait->layer_wait(m.gen);
    std::memcpy(dst + static_cast<size_t>(kMergePlane + k) * kFrameWords, m.words, sizeof(u32) * kFrameWords);
    if (m.coords) std::memcpy(dst + static_cast<size_t>(kMergePlane + 2 + k) * kFrameWords, m.coords, sizeof(u32) * kFrameWords);
    std::memcpy(dst + static_cast<size_t>(kLinePlane) * kFrameWords + k * 192, m.lines, sizeof(u32) * 192);
    for (int y = 0; y < 192 && !bright[k]; ++y) bright[k] = (m.lines[y] & 0xFFFFFu) != 16u;
  }
  d.dev->flush(d.src, static_cast<size_t>(slot) * kSlotWords * sizeof(u32), (merging[0] || merging[1] ? kSlotWords : kMergePlane * kFrameWords) * sizeof(u32));
  u64 t3 = now(); d.t_upload += t3 - t2;

  // LCD grid seam columns/rows per view, matching kern::scale_row_grid and
  // Gpu::emit_scaled: first panel pixel of a source run, for runs at least
  // ceil(scale) wide. Each axis decides independently. It was 1024 bits an
  // axis, which dropped the grid from 6x views (1536x1152) on 1600x1440 panels.
  if (grid < 256) {
    u32* t = static_cast<u32*>(d.tab[slot].ptr);
    std::memset(t, 0, sizeof(u32) * kGridTabWords);
    for (int v = 0; v < std::min(nviews, 2); ++v) {
      if (!views[v].grid) continue;
      const int dim[2] = {views[v].rect.w, views[v].rect.h}, srcn[2] = {256, 192};
      for (int axis = 0; axis < 2; ++axis) {
        const u32 n = static_cast<u32>(std::max(0, dim[axis])), sn = static_cast<u32>(srcn[axis]);
        if (n == 0 || n > kGridAxisPx) continue;
        const u32 min_run = std::max<u32>(2, (n + sn - 1) / sn), pitch = grid == 0 && n == 2 * sn ? 2 : 1;
        for (u32 s = 0; s < sn; ++s) {
          const u32 x0 = (s * n + sn - 1) / sn, x1 = ((s + 1) * n + sn - 1) / sn;
          if (x1 - x0 >= min_run && s % pitch == 0 && x0 < n) t[(v * 2 + axis) * kGridWords + (x0 >> 5)] |= 1u << (x0 & 31);
        }
      }
    }
    d.dev->flush(d.tab[slot], 0, sizeof(u32) * kGridTabWords);
  }
  const bool has_over = drawn.w > 0 && drawn.h > 0 && d.over[slot] && d.over_lw == lw && d.over_lh == lh;
  if (has_over) {
    d.over_dirty[slot] = drawn;
    const int y0 = std::max(0, drawn.y), y1 = std::min(lh, drawn.y + drawn.h);
    if (y1 > y0) d.dev->flush(d.over[slot], static_cast<size_t>(y0) * lw * sizeof(u32), static_cast<size_t>(y1 - y0) * lw * sizeof(u32));
  }

  VkCommandBuffer cb = d.cmd[slot];
  a.vkResetCommandBuffer(cb, 0);
  VkCommandBufferBeginInfo bi{}; bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (a.vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { out.end_frame(); return false; }
  if (d.tl_pool) { a.vkCmdResetQueryPool(cb, d.tl_pool, 2u * static_cast<u32>(slot), 2); a.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, d.tl_pool, 2u * static_cast<u32>(slot)); }
  // Each view's filter. Seams on a view at a whole-number scale (the RG DS
  // Plus' 4x), or one shorter than the screen, have nothing to blend: plain
  // nearest without the grid, no copy and no filter pipeline (those cost
  // ~0.8 ms of GPU a frame at 4x, enough to tip GS:DD's GPU-bound frames over).
  u32 vfilter[2] = {kNearest, kNearest};
  u32 mfilt[2] = {kNearest, kNearest};   // per view: the filter over a merged screen's picture (present.frag FEAT bits 13-14)
  bool cover[2] = {false, false};         // per view: the seams of that filter by coverage in the merge itself (FEAT bit 15)
  bool vgrid[2] = {false, false};
  bool need_image = false;
#if DSPERATE_PI4
  // The 2D filter: a screen on a view larger than itself is drawn first at 3x (its 3D layer's scale, if more; 2x for a
  // view under 1.5x, whose pixels the seams' two texels each way then still cover), filtered, and the view takes that
  // by the blended seams, as a merged one's. On a view of the picture's own size those are its texels as they are.
  // Its picture's scale in half units, by screen; 0: not filtered.
  u32 smooth2[2] = {0, 0};
  d.trim_patterns();
  Impl::Pattern* pattern[2] = {nullptr, nullptr};
  const u32 level2d = d.v3d ? d.filter_2d.load(std::memory_order_relaxed) : 0u;
  for (int v = 0; level2d && v < std::min(nviews, 2); ++v) {
    const SDL_Rect& r = views[v].rect;
    const int scr = views[v].screen & 1;
    if (!views[v].shown || views[v].plain || r.w <= 256 || r.h <= 192) continue;
    const u32 s2 = merging[scr] ? std::clamp(merge->s[scr].scale2, 6u, 8u) : level2d >= 3 ? 2u : r.w < 384 || r.h < 288 || (r.w == 512 && r.h == 384) ? 4u : 6u;
    if (d.ensure_pre(s2) && d.ensure_pre(Impl::kCorners) && d.filter_2d_pipeline(0) &&
        (level2d < 3 || (d.screen_filter(level2d, false, merging[scr], false) && (!Impl::glows(level2d) || (d.ensure_pre(Impl::kSmall) && d.screen_pipeline(10, level2d, false, d.rp_pre))) && (pattern[scr] = d.ensure_pattern(level2d, r.w, r.h))))) smooth2[scr] = s2;
  }
#endif
  for (int v = 0; v < std::min(nviews, 2); ++v) {
    const SDL_Rect& r = views[v].rect;
    vfilter[v] = views[v].plain ? kNearest : filter & 3u; vgrid[v] = views[v].grid && !views[v].plain;
    if (filter == kSeamBlend || filter == kSeamLinear) {
      vgrid[v] = false;   // the seams stand in for the grid
      if (r.h < 192 || (r.w % 256 == 0 && r.h % 192 == 0)) vfilter[v] = kNearest;
    }
    // A merged screen is filtered from its picture with the 3D in, the merge made first at the layer's scale
    // (below): bilinear by the sampler over that image, the seams between the layer's texels (a view at a whole
    // multiple of the layer, or smaller than it, has none to blend and is merged as a nearest view is). Where
    // that pass cannot be made the view goes without its filter and not without its 3D.
    // Seams on a view whose DS pixels do not fall on its pixels (2.5x), where the layer is the view's size or
    // finer, a whole fraction of it, or at a half step (its texels do not hold the DS pixels' edges either), are
    // made in the merge itself (present.frag merge3d_cover): the 3D by the panel pixel, the 2D's seams by coverage.
    const int scr = views[v].screen & 1;
#if DSPERATE_PI4
    if (smooth2[scr]) {
      vfilter[v] = kNearest; vgrid[v] = false; mfilt[v] = kSeamBlend;
      continue;
    }
#endif
    if (views[v].shown && r.w > 0 && r.h > 0 && merging[scr] && (filter & 3u) != kNearest && !views[v].plain) {
      const u32 s2 = merge->s[scr].scale2;
      const int lw3 = 128 * static_cast<int>(s2), lh3 = 96 * static_cast<int>(s2);
      const bool ds_whole = r.w % 256 == 0 && r.h % 192 == 0, finer = r.w <= lw3 && r.h <= lh3, multiple = r.w % lw3 == 0 && r.h % lh3 == 0;
      u32 mf = filter & 3u;
#if DSPERATE_PI4
      if (d.v3d) {
        // Reading every texel a pixel covers took V3D 100 ms a frame. The merge at the layer's scale and the seams over
        // it (present_v3d.frag KIND 1: a pixel's two nearest texels each way, by their part of it) are the box down to
        // half the layer's size; only a view at the layer's size or a multiple of it has nothing to filter.
        if (mf != kBilinear && multiple) mf = kNearest;
      } else if (mf != kBilinear) {
#else
      if (mf != kBilinear) {
#endif
        if (!ds_whole && r.w >= 256 && r.h >= 192 && (finer || multiple || (s2 & 1))) cover[v] = d.merge_pipeline(false) != VK_NULL_HANDLE;
        else if (finer || multiple || (s2 & 1)) mf = kNearest;
      }
      if (mf != kNearest && !cover[v] && !(s2 >= 2 && s2 <= 15 && d.merge_pipeline(false) && d.ensure_pre(s2))) mf = kNearest;
      mfilt[v] = mf; vfilter[v] = kNearest;
    }
    need_image |= views[v].shown && vfilter[v] != kNearest;
  }
  if (need_image) {
    // This slot's frames into its two layers of the filters' image (the
    // slot's fence has passed: nothing reads them).
    VkImageMemoryBarrier ib{}; ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; ib.image = d.fimg;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, static_cast<u32>(2 * slot), 2}; ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    a.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    VkBufferImageCopy rg[2]{};
    for (u32 s = 0; s < 2; ++s) {
      rg[s].bufferOffset = sizeof(u32) * (static_cast<VkDeviceSize>(slot) * kSlotWords + s * kFrameWords);
      rg[s].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, static_cast<u32>(2 * slot) + s, 1}; rg[s].imageExtent = {256, 192, 1};
    }
    a.vkCmdCopyBufferToImage(cb, gpu::vk::vk_buf(d.src), d.fimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, rg);
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    a.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
  }
  for (int k = 0; k < 2; ++k) {
    if (!merging[k]) continue;
    // The raster's image of the screen's 3D layer (its submit is on the queue before this one, or waited for).
    const VkDescriptorImageInfo li{d.lsamp, reinterpret_cast<VkImageView>(merge->s[k].view), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{}; w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w.dstSet = d.bufs[buf].set[slot][k]; w.dstBinding = 6; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &li;
    a.vkUpdateDescriptorSets(d.vk->dev, 1, &w, 0, nullptr);
  }
  const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  // What a merged view's pipeline uses of the merge (present.frag FEAT).
  auto merge_feat = [&](int scr, const SDL_Rect& r) {
    const Merge3D::Screen& ms = merge->s[scr];
    u32 feat = 0;
    if (128 * static_cast<int>(ms.scale2) > r.w || 96 * static_cast<int>(ms.scale2) > r.h) feat |= 8u;
    if (ms.coords) feat |= 16u;
    if (ms.scrolled) feat |= 32u;
    if (!ms.live || ms.coords) feat |= 64u;
    if (bright[scr]) feat |= 128u;
    if (lut_on[scr]) feat |= 0x1000u;
    if (ms.scale2 >= 2 && ms.scale2 <= 15) feat |= ms.scale2 << 16;
    return feat;
  };
  auto merge_words = [&](int scr) {
    return ((static_cast<u32>(slot) * kSlotPlanes + kMergePlane + static_cast<u32>(scr)) << 8) | (((static_cast<u32>(slot) * kSlotPlanes + kLinePlane) * 256 + static_cast<u32>(scr)) << 16) | (merge->s[scr].scrolled ? 0x80000000u : 0u);
  };
  // A merged screen on a view of at least twice its 3D layer's pixels: merged first at the layer's scale, in a
  // pass of its own (Impl::pre).
  bool premerged[2] = {false, false};
#if DSPERATE_PI4
  for (auto& q : d.direct) q.on = false;
  bool moved[2];
  for (int k = 0; k < 2; ++k) { moved[k] = fb_h[k] != d.last_h[k]; d.last_h[k] = fb_h[k]; }
  static const bool direct_ok = [] { const char* e = std::getenv("DS_2D_DIRECT"); return !e || std::atoi(e) != 0; }();
#endif
  for (int v = 0; v < std::min(nviews, 2); ++v) {
    const SDL_Rect& r = views[v].rect;
    const int scr = views[v].screen & 1;
#if DSPERATE_PI4
    if (!views[v].shown || r.w <= 0 || r.h <= 0 || !(merging[scr] || smooth2[scr]) || premerged[scr] || vfilter[v] != kNearest || cover[v]) continue;
    const u32 s2 = smooth2[scr] ? smooth2[scr] : merge->s[scr].scale2;
    if (mfilt[v] == kNearest && !smooth2[scr]) {   // a filtered view always takes the pass
#else
    if (!views[v].shown || r.w <= 0 || r.h <= 0 || !merging[scr] || premerged[scr] || vfilter[v] != kNearest || cover[v]) continue;
    const u32 s2 = merge->s[scr].scale2;
    if (mfilt[v] == kNearest) {   // a filtered view always takes the pass
#endif
      // Not at a half step: its texels do not hold the DS pixels' edges, so the view would show the 2D's edges moved.
      if ((s2 & 1) || s2 < 2 || s2 > 15 || 128 * static_cast<int>(s2) > r.w || 96 * static_cast<int>(s2) > r.h) continue;
      if (static_cast<s64>(r.w) * r.h < 2 * static_cast<s64>(128 * s2) * (96 * s2)) continue;
    }
#if DSPERATE_PI4
    if (!smooth2[scr] && (!d.merge_pipeline(false) || !d.ensure_pre(s2))) continue;
    const u32 pfeat = merging[scr] ? merge_feat(scr, SDL_Rect{0, 0, static_cast<int>(128 * s2), static_cast<int>(96 * s2)}) : 0u;
    const VkPipeline ps = !smooth2[scr] ? VK_NULL_HANDLE : level2d == 4 ? d.screen_pipeline(9, merging[scr] ? 1u | (pfeat & 0x10F0u) : 0u, false, d.rp_pre)
                                                         : d.filter_2d_pipeline(merging[scr] ? 1u | (pfeat & 0x10F0u) : 0u, level2d >= 3);
    const VkPipeline pn = ps && level2d >= 3 ? ps : ps ? d.filter_2d_pipeline(merging[scr] ? 1u | (pfeat & 0x10F0u) : 0u, true) : VK_NULL_HANDLE;
    if (smooth2[scr] && (!ps || !pn)) continue;
    const VkPipeline p3 = ps ? ps : (pfeat & (8u | 16u | 32u | 64u | 128u | 0x1000u)) == 0u ? d.v3d_pipeline(2) : VK_NULL_HANDLE;
    VkPipeline pp = p3 ? p3 : d.feat_pipeline(0, false, true, pfeat, true);
#else
    if (!d.merge_pipeline(false) || !d.ensure_pre(s2)) continue;
    VkPipeline pp = d.feat_pipeline(0, false, true, merge_feat(scr, SDL_Rect{0, 0, static_cast<int>(128 * s2), static_cast<int>(96 * s2)}), true);
#endif
    if (!pp) continue;
#if DSPERATE_PI4
    // The 2D filter's work that a frame before did: the picture of a screen without 3D, else its corners.
    const u64 ckey = (fb_h[scr] ^ level2d * 0xC2B2AE3D27D4EB4Full) | 1u, pkey = (ckey ^ s2 * 0x165667B19E3779F9ull) | 1u;
    int has = -1, hasc = -1;
    if (ps) for (int k = 0; k < kSlots; ++k) {
      if (!merging[scr] && d.picture_of[k][scr] == pkey) has = k;
      if (d.corners_of[k][scr] == ckey) hasc = k;
    }
    // Drawn in the output's pass (Impl::direct).
    Impl::Direct& dr = d.direct[scr];
    if (ps && level2d < 3 && has < 0 && direct_ok && (merging[scr] || moved[scr]) && r.w == static_cast<int>(128 * s2) && r.h == static_cast<int>(96 * s2) && !(views[v].blends && inset_alpha < 255)) {
      const u32 f = merging[scr] ? 1u | (pfeat & 0x10F0u) : 0u;
      dr.pipe[1] = d.filter_2d_pipeline(f, false, true); dr.pipe[0] = d.filter_2d_pipeline(f, true, true);
      dr.on = dr.pipe[0] && dr.pipe[1];
    }
    if (has < 0) d.picture_of[slot][scr] = ps && !merging[scr] && !dr.on ? pkey : 0;
    const Impl::Pre& pi = d.pre.at(s2).at[has < 0 ? slot : has][scr];
    const VkDescriptorImageInfo mi{mfilt[v] != kNearest && !(smooth2[scr] && level2d == 3) ? d.fsamp : d.lsamp, mfilt[v] == kSeamLinear || (smooth2[scr] && level2d >= 3) ? pi.view_srgb : pi.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
#else
    const Impl::Pre& pi = d.pre[slot][scr];
    const VkDescriptorImageInfo mi{mfilt[v] != kNearest ? d.fsamp : d.lsamp, mfilt[v] == kSeamLinear ? pi.view_srgb : pi.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
#endif
    VkWriteDescriptorSet w{}; w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w.dstSet = d.bufs[buf].set[slot][scr]; w.dstBinding = 7; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &mi;
    a.vkUpdateDescriptorSets(d.vk->dev, 1, &w, 0, nullptr);
#if DSPERATE_PI4
    const bool glow = smooth2[scr] && Impl::glows(level2d);
    if (smooth2[scr] && level2d >= 3) {
      Impl::Pattern& pt = *pattern[scr];
      const VkDescriptorImageInfo ni{d.psamp, pt.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      w.dstBinding = 9; w.pImageInfo = &ni;
      a.vkUpdateDescriptorSets(d.vk->dev, 1, &w, 0, nullptr);
      if (const VkPipeline pp11 = pt.drawn ? VK_NULL_HANDLE : d.screen_pipeline(11, level2d, false, d.rp_pat)) {
        const u32 tw = pt.cols * pt.levels;
        VkRenderPassBeginInfo tb{}; tb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; tb.renderPass = d.rp_pat; tb.framebuffer = pt.fb; tb.renderArea = {{0, 0}, {tw, pt.rows}};
        a.vkCmdBeginRenderPass(cb, &tb, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport tv{0, 0, static_cast<float>(tw), static_cast<float>(pt.rows), 0, 1};
        a.vkCmdSetViewport(cb, 0, 1, &tv);
        a.vkCmdSetScissor(cb, 0, 1, &tb.renderArea);
        a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp11);
        a.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1, &d.bufs[buf].set[slot][scr], 0, nullptr);
        Push pt2{};
        pt2.rect[2] = static_cast<s32>(tw); pt2.rect[3] = static_cast<s32>(pt.rows); pt2.a[0] = pt2.a[2] = tw; pt2.a[1] = pt2.a[3] = pt.rows;
        pt2.b[1] = pt.levels; pt2.s[0] = pt2.s[1] = 1.0f;
        pt2.s[2] = static_cast<float>(pt.w) / 256.0f; pt2.s[3] = static_cast<float>(pt.h) / 192.0f;
        a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pt2, &pt2);
        a.vkCmdDraw(cb, 4, 1, 0, 0);
        a.vkCmdEndRenderPass(cb);
        pt.drawn = true;
      }
    }
    if (glow) {
      const VkDescriptorImageInfo ni[2] = {{d.fsamp, d.pre.at(Impl::kCorners).at[slot][scr].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                           {d.fsamp, d.pre.at(Impl::kSmall).at[slot][scr].view_srgb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
      w.dstBinding = 8; w.pImageInfo = &ni[0];
      a.vkUpdateDescriptorSets(d.vk->dev, 1, &w, 0, nullptr);
      w.dstBinding = 10; w.pImageInfo = &ni[1];
      a.vkUpdateDescriptorSets(d.vk->dev, 1, &w, 0, nullptr);
    }
    if (has >= 0) { premerged[scr] = true; continue; }
    if (ps && level2d < 3) {
      const Impl::Pre& ci = d.pre.at(Impl::kCorners).at[hasc < 0 ? slot : hasc][scr];
      const VkDescriptorImageInfo ni{d.lsamp, ci.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      w.dstBinding = 8; w.pImageInfo = &ni;
      a.vkUpdateDescriptorSets(d.vk->dev, 1, &w, 0, nullptr);
    }
    if (ps && level2d < 3) d.find_blocks(fb[scr]);
    // Draws over the blocks of a kind, `cell` pixels each.
    const auto draw_blocks = [&](int k, int cell) {
      for (const SDL_Rect& q : d.blocks[k]) {
        const VkRect2D sc{{q.x * cell, q.y * cell}, {static_cast<u32>(q.w * cell), static_cast<u32>(q.h * cell)}};
        a.vkCmdSetScissor(cb, 0, 1, &sc);
        a.vkCmdDraw(cb, 4, 1, 0, 0);
      }
    };
    if (ps && level2d < 3 && hasc < 0) {   // the corners first, a pixel each; the plain blocks' are never read
      const Impl::Pre& ci = d.pre.at(Impl::kCorners).at[slot][scr];
      d.corners_of[slot][scr] = ckey;
      VkRenderPassBeginInfo cbi{}; cbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; cbi.renderPass = d.rp_pre; cbi.framebuffer = ci.fb; cbi.renderArea = {{0, 0}, {256, 192}};
      a.vkCmdBeginRenderPass(cb, &cbi, VK_SUBPASS_CONTENTS_INLINE);
      const VkViewport cvp{0, 0, 256, 192, 0, 1};
      a.vkCmdSetViewport(cb, 0, 1, &cvp);
      a.vkCmdSetScissor(cb, 0, 1, &cbi.renderArea);
      a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.v3d_pipeline(5));
      a.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1, &d.bufs[buf].set[slot][scr], 0, nullptr);
      Push pf{};
      pf.rect[2] = 256; pf.rect[3] = 192; pf.a[0] = pf.a[2] = 256; pf.a[1] = pf.a[3] = 192;
      pf.b[2] = static_cast<u32>(slot) * kSlotWords + static_cast<u32>(scr) * kFrameWords; pf.b[3] = level2d;
      pf.s[0] = pf.s[1] = 1.0f;
      a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pf, &pf);
      draw_blocks(1, 8);
      a.vkCmdEndRenderPass(cb);
    }
#endif
    const u32 pw = 128 * s2, ph = 96 * s2;
#if DSPERATE_PI4
    if (dr.on) {
      dr.blocks[0] = d.blocks[0]; dr.blocks[1] = d.blocks[1];
      dr.b[0] = (static_cast<u32>(slot) * kSlotPlanes + kMergePlane + static_cast<u32>(scr)) * kFrameWords;
      dr.b[1] = static_cast<u32>(slot) * kSlotWords + static_cast<u32>(scr) * kFrameWords;
      dr.b[2] = (static_cast<u32>(slot) * kSlotPlanes + kLinePlane) * kFrameWords + static_cast<u32>(scr) * 192;
      dr.s[0] = 256.0f / static_cast<float>(pw); dr.s[1] = 192.0f / static_cast<float>(ph);
      dr.s[2] = (merging[scr] ? static_cast<float>(merge->s[scr].scale2) : static_cast<float>(s2)) * 0.5f;
      continue;
    }
    if (ps && level2d >= 3) {
      // A screen filter's picture: with a glow, first at the screen's size, its glow from that, and the picture with it in.
      const u32 whole = merging[scr] ? 1u | (pfeat & 0x10F0u) : 0u;
      static const bool by_block = [] { const char* e = std::getenv("DS_MERGE_BLOCKS"); return !e || std::atoi(e) != 0; }();
      const bool blocks = merging[scr] && by_block && (pfeat & 0x1020u) == 0u;
      if (blocks) d.find_merge_blocks(merge->s[scr].words);
      const auto draw = [&](const Impl::Pre& to, u32 scale2, u32 more) {
        const u32 pw = 128 * scale2, ph = 96 * scale2;
        VkRenderPassBeginInfo pb{}; pb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; pb.renderPass = d.rp_pre; pb.framebuffer = to.fb; pb.renderArea = {{0, 0}, {pw, ph}};
        a.vkCmdBeginRenderPass(cb, &pb, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport pvp{0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1};
        a.vkCmdSetViewport(cb, 0, 1, &pvp);
        a.vkCmdSetScissor(cb, 0, 1, &pb.renderArea);
        a.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1, &d.bufs[buf].set[slot][scr], 0, nullptr);
        Push pq{};
        pq.rect[2] = static_cast<s32>(pw); pq.rect[3] = static_cast<s32>(ph);
        pq.a[0] = pq.a[2] = pw; pq.a[1] = pq.a[3] = ph;
        pq.b[1] = (static_cast<u32>(slot) * kSlotPlanes + kMergePlane + static_cast<u32>(scr)) * kFrameWords;
        pq.b[2] = static_cast<u32>(slot) * kSlotWords + static_cast<u32>(scr) * kFrameWords;
        pq.b[3] = (static_cast<u32>(slot) * kSlotPlanes + kLinePlane) * kFrameWords + static_cast<u32>(scr) * 192;
        pq.s[0] = pq.s[1] = 2.0f / static_cast<float>(scale2);
        pq.s[2] = (merging[scr] ? static_cast<float>(merge->s[scr].scale2) : static_cast<float>(scale2)) * 0.5f;
        a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pq, &pq);
        const u32 kind = level2d == 4 ? 9 : 7;
        if (!blocks) {
          const VkPipeline pk = d.screen_pipeline(kind, whole | more, false, d.rp_pre);
          a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pk ? pk : ps);
          a.vkCmdDraw(cb, 4, 1, 0, 0);
        } else for (int k = 0; k < 5; ++k) {
          if (d.merge_blocks[k].empty()) continue;
          const VkPipeline pk = d.screen_pipeline(kind, (k == 0 ? 0u : k == 1 ? 3u : k == 2 ? 5u : k == 3 && !bright[scr] ? 9u : whole) | more, false, d.rp_pre);
          a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pk ? pk : ps);
          const int cell = static_cast<int>(scale2) * 4;
          for (const SDL_Rect& q : d.merge_blocks[k]) {
            const VkRect2D sc{{q.x * cell, q.y * cell}, {static_cast<u32>(q.w * cell), static_cast<u32>(q.h * cell)}};
            a.vkCmdSetScissor(cb, 0, 1, &sc);
            a.vkCmdDraw(cb, 4, 1, 0, 0);
          }
        }
        a.vkCmdEndRenderPass(cb);
      };
      if (glow) {
        draw(d.pre.at(Impl::kSmall).at[slot][scr], 2, 0);
        d.corners_of[slot][scr] = 0;   // the corners' place
        VkRenderPassBeginInfo gbi{}; gbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; gbi.renderPass = d.rp_pre; gbi.framebuffer = d.pre.at(Impl::kCorners).at[slot][scr].fb; gbi.renderArea = {{0, 0}, {132, 100}};   // half the size, and a little past its edge for the sampler
        a.vkCmdBeginRenderPass(cb, &gbi, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport gvp{0, 0, 132, 100, 0, 1};
        a.vkCmdSetViewport(cb, 0, 1, &gvp);
        a.vkCmdSetScissor(cb, 0, 1, &gbi.renderArea);
        a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.screen_pipeline(10, level2d, false, d.rp_pre));
        Push pg{};
        pg.rect[2] = pg.a[0] = pg.a[2] = 132; pg.rect[3] = pg.a[1] = pg.a[3] = 100; pg.s[0] = pg.s[1] = 2.0f;
        a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pg, &pg);
        a.vkCmdDraw(cb, 4, 1, 0, 0);
        a.vkCmdEndRenderPass(cb);
      }
      draw(pi, s2, glow ? 0x2000u : 0u);
      premerged[scr] = true;
      continue;
    }
#endif
    VkRenderPassBeginInfo pb{}; pb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; pb.renderPass = d.rp_pre; pb.framebuffer = pi.fb; pb.renderArea = {{0, 0}, {pw, ph}};
    a.vkCmdBeginRenderPass(cb, &pb, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport pvp{0, 0, static_cast<float>(pw), static_cast<float>(ph), 0, 1};
    const VkRect2D psc{{0, 0}, {pw, ph}};
    a.vkCmdSetViewport(cb, 0, 1, &pvp);
    a.vkCmdSetScissor(cb, 0, 1, &psc);
    a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp);
    a.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1, &d.bufs[buf].set[slot][scr], 0, nullptr);
    Push pq{};
    pq.rect[2] = static_cast<s32>(pw); pq.rect[3] = static_cast<s32>(ph);
    pq.a[0] = pq.a[2] = pw; pq.a[1] = pq.a[3] = ph;
#if DSPERATE_PI4
    pq.b[1] = merging[scr] ? merge_words(scr) : 0u;
#else
    pq.b[1] = merge_words(scr);
#endif
    pq.b[2] = static_cast<u32>(slot) * kSlotWords + static_cast<u32>(scr) * kFrameWords;
    pq.b[3] = 256u << 16;
    pq.s[0] = 256.0f / static_cast<float>(pw); pq.s[1] = 192.0f / static_cast<float>(ph);
    pq.s[2] = 0.5f / static_cast<float>(pw);   pq.s[3] = 0.5f / static_cast<float>(ph);
#if DSPERATE_PI4
    if (p3) pq.s[2] = static_cast<float>(pw) / 256.0f, pq.b[1] = (static_cast<u32>(slot) * kSlotPlanes + kMergePlane + static_cast<u32>(scr)) * kFrameWords;
    if (ps) {
      pq.b[3] = (static_cast<u32>(slot) * kSlotPlanes + kLinePlane) * kFrameWords + static_cast<u32>(scr) * 192;
      if (merging[scr]) pq.s[2] = static_cast<float>(merge->s[scr].scale2) * 0.5f;
    }
#endif
    a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pq, &pq);
#if DSPERATE_PI4
    if (ps) {
      draw_blocks(1, static_cast<int>(s2) * 4);
      a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pn);
      draw_blocks(0, static_cast<int>(s2) * 4);
    } else a.vkCmdDraw(cb, 4, 1, 0, 0);
#else
    a.vkCmdDraw(cb, 4, 1, 0, 0);
#endif
    a.vkCmdEndRenderPass(cb);
    premerged[scr] = true;
  }
  if (premerged[0] || premerged[1]) ++d.pre_frames;
#if DSPERATE_PI4
  // Through the sRGB view where every view is a screen filter's and nothing goes over them.
  bool srgb = level2d >= 3 && d.bufs[buf].fb_srgb && !has_over;
  for (int v = 0; srgb && v < std::min(nviews, 2); ++v)
    if (views[v].shown && views[v].rect.w > 0 && views[v].rect.h > 0) srgb = smooth2[views[v].screen & 1] && premerged[views[v].screen & 1] && !(views[v].blends && inset_alpha < 255);
  if (srgb && !d.screen_filter(level2d, false, true, true)) srgb = false;
#endif
  // Cleared to black (the letterbox) in the tile; nothing is loaded.
  VkClearValue black{};
#if DSPERATE_PI4
  VkRenderPassBeginInfo rb{}; rb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; rb.renderPass = srgb ? d.rp_srgb : d.rp; rb.framebuffer = srgb ? d.bufs[buf].fb_srgb : d.bufs[buf].fb;
  rb.renderArea = {{0, 0}, {d.w, d.h}};
  if (d.parts) {
    // Only the tiles of the parts are drawn and stored (whole tiles: a clear of part of one would load it first).
    int x0 = static_cast<int>(d.w), y0 = static_cast<int>(d.h), x1 = 0, y1 = 0;
    for (int k = 0; k < d.parts; ++k) {
      const ScanoutOut::Part& q = d.part[k];
      x0 = std::min(x0, q.sx); y0 = std::min(y0, q.sy); x1 = std::max(x1, q.sx + q.sw); y1 = std::max(y1, q.sy + q.sh);
    }
    x0 = std::max(x0, 0) & ~63; y0 = std::max(y0, 0) & ~63;
    x1 = std::min((x1 + 63) & ~63, static_cast<int>(d.w)); y1 = std::min((y1 + 63) & ~63, static_cast<int>(d.h));
    if (x1 > x0 && y1 > y0) rb.renderArea = {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
  }
  rb.clearValueCount = 1; rb.pClearValues = &black;
  // A screen filter's output is most of the panel's pixels. Where the buffer was last drawn with the same views, only
  // they are drawn again, and not one whose picture the buffer has: a still screen, and the bars. By whole supertiles:
  // the driver (v3dv, job_compute_frame_tiling) renders and stores all of each that an area touches, so what of it lay
  // outside the area came out black. They are of 64x64 tiles, as many each way as leave under 256 of them.
  VkRect2D areas[2] = {rb.renderArea, {}};
  int nareas = 1;
  {
    Impl::Imported& b = d.bufs[buf];
    const u64 had = b.holds, had_area[2] = {b.area[0], b.area[1]};
    b.holds = 0;
    static const bool again = [] { const char* e = std::getenv("DS_PRESENT_AREAS"); return !e || std::atoi(e) != 0; }();
    if (srgb && !d.parts && again) {
      const u32 tw = (d.w + 63) / 64, th = (d.h + 63) / 64;
      u32 sw = 1, sh = 1;
      while (((tw + sw - 1) / sw) * ((th + sh - 1) / sh) >= 256) { if (sw < sh) ++sw; else ++sh; }
      const int gx = static_cast<int>(sw) * 64, gy = static_cast<int>(sh) * 64;
      const auto mix = [](u64 h, u64 x) { h = (h ^ x) * 0x9E3779B97F4A7C15ull; return h ^ h >> 29; };
      u64 key = mix(mix(level2d, static_cast<u64>(rot)), static_cast<u64>(lw) << 32 | static_cast<u32>(lh));
      int box[2][4] = {}, n = 0;   // the views' tiles on the output
      u64 has[2] = {};
      for (int v = 0; v < std::min(nviews, 2); ++v) {
        const SDL_Rect& r = views[v].rect;
        if (!views[v].shown || r.w <= 0 || r.h <= 0) continue;
        const int scr = views[v].screen & 1, x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
        key = mix(mix(mix(key, static_cast<u64>(scr)), static_cast<u64>(x0) << 32 | static_cast<u32>(y0)), static_cast<u64>(x1) << 32 | static_cast<u32>(y1));
        int o[4] = {x0, y0, x1, y1};
        if (rot == 90)       { o[0] = lh - y1; o[1] = x0;      o[2] = lh - y0; o[3] = x1; }
        else if (rot == 180) { o[0] = lw - x1; o[1] = lh - y1; o[2] = lw - x0; o[3] = lh - y0; }
        else if (rot == 270) { o[0] = y0;      o[1] = lw - x1; o[2] = y1;      o[3] = lw - x0; }
        box[n][0] = std::max(o[0], 0) / gx * gx; box[n][1] = std::max(o[1], 0) / gy * gy;
        box[n][2] = std::min((o[2] + gx - 1) / gx * gx, static_cast<int>(d.w)); box[n][3] = std::min((o[3] + gy - 1) / gy * gy, static_cast<int>(d.h));
        has[n++] = merging[scr] ? mix(d.frame, 0x3D) | 1u : mix(fb_h[scr], 0x2D) | 1u;
      }
      bool ok = n > 0;
      if (n == 2) {   // the second without the tiles the first has too, which draws both; so the first changes with either
        int* const p = box[0]; int* const q = box[1];
        if (p[0] < q[2] && q[0] < p[2] && p[1] < q[3] && q[1] < p[3]) {
          has[0] = mix(has[0], has[1]) | 1u;
          if (p[1] <= q[1] && p[3] >= q[3]) { if (p[0] <= q[0]) q[0] = p[2]; else if (p[2] >= q[2]) q[2] = p[0]; else ok = false; }
          else if (p[0] <= q[0] && p[2] >= q[2]) { if (p[1] <= q[1]) q[1] = p[3]; else if (p[3] >= q[3]) q[3] = p[1]; else ok = false; }
          else ok = false;
          if (q[0] >= q[2] || q[1] >= q[3]) ok = ok && (n = 1);
        }
      }
      key |= 1u;
      if (ok) {
        if (had == key) {
          nareas = 0;
          for (int k = 0; k < n; ++k)
            if (has[k] != had_area[k]) areas[nareas++] = {{box[k][0], box[k][1]}, {static_cast<u32>(box[k][2] - box[k][0]), static_cast<u32>(box[k][3] - box[k][1])}};
        }
        b.holds = key; b.area[0] = has[0]; b.area[1] = has[1];
      }
    }
  }
  int merged_view[2] = {-1, -1};   // per screen
  for (int area = 0; area < nareas; ++area) {   // to the pass's end
  rb.renderArea = areas[area];
#else
  VkRenderPassBeginInfo rb{}; rb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; rb.renderPass = d.rp; rb.framebuffer = d.bufs[buf].fb;
  rb.renderArea = {{0, 0}, {d.w, d.h}}; rb.clearValueCount = 1; rb.pClearValues = &black;
#endif
  a.vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
  const VkViewport vp{0, 0, static_cast<float>(d.w), static_cast<float>(d.h), 0, 1};
#if DSPERATE_PI4
  const VkRect2D sc = d.parts || nareas > 1 || areas[area].extent.width != d.w || areas[area].extent.height != d.h ? rb.renderArea : VkRect2D{{0, 0}, {d.w, d.h}};
#else
  const VkRect2D sc{{0, 0}, {d.w, d.h}};
#endif
  a.vkCmdSetViewport(cb, 0, 1, &vp);
  a.vkCmdSetScissor(cb, 0, 1, &sc);
  int bound_set = -1;
  auto bind_set = [&](int scr) {
    if (scr == bound_set) return;
    a.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1, &d.bufs[buf].set[slot][scr], 0, nullptr);
    bound_set = scr;
  };
  Push pc{};
  pc.a[0] = d.w; pc.a[1] = d.h; pc.a[2] = static_cast<u32>(lw); pc.a[3] = static_cast<u32>(lh);
  pc.b[0] = static_cast<u32>(rot);
  // The views in draw order; a fading inset blends over what is under it.
  VkPipeline bound = VK_NULL_HANDLE;
#if !DSPERATE_PI4
  int merged_view[2] = {-1, -1};   // per screen
#endif
  for (int v = 0; v < std::min(nviews, 2); ++v) {
    const SDL_Rect& r = views[v].rect;
    if (!views[v].shown || r.w <= 0 || r.h <= 0) continue;
    pc.rect[0] = r.x; pc.rect[1] = r.y; pc.rect[2] = r.w; pc.rect[3] = r.h;
    pc.b[1] = 0;
    pc.b[2] = static_cast<u32>(slot) * kSlotWords + static_cast<u32>(views[v].screen) * kFrameWords;
    pc.b[3] = static_cast<u32>(v) | (vgrid[v] ? 0x100u : 0u) | (std::min<u32>(grid, 256) << 16);
    pc.s[0] = 256.0f / static_cast<float>(r.w); pc.s[1] = 192.0f / static_cast<float>(r.h);
    pc.s[2] = 0.5f / static_cast<float>(r.w);   pc.s[3] = 0.5f / static_cast<float>(r.h);
    const bool fade = views[v].blends && inset_alpha < 255;
    VkPipeline mp = VK_NULL_HANDLE;
    const int scr = views[v].screen & 1;
#if DSPERATE_PI4
    if (const Impl::Direct& dr = d.direct[scr]; dr.on) {
      Push pf = pc;
      std::memcpy(&pf.b[1], dr.b, sizeof dr.b); std::memcpy(pf.s, dr.s, sizeof dr.s);
      bind_set(scr);
      if (merging[scr]) merged_view[scr] = v;
      for (int k = 0; k < 2; ++k) {
        if (dr.blocks[k].empty()) continue;
        a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr.pipe[k]); bound = dr.pipe[k];
        a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pf, &pf);
        for (const SDL_Rect& q : dr.blocks[k]) {
          // The block's place in the logical frame, turned as the vertex stage turns the quad, inside the output.
          const int x0 = r.x + q.x * r.w / 32, y0 = r.y + q.y * r.h / 24, x1 = r.x + (q.x + q.w) * r.w / 32, y1 = r.y + (q.y + q.h) * r.h / 24;
          int o[4] = {x0, y0, x1, y1};
          if (rot == 90)       { o[0] = lh - y1; o[1] = x0;      o[2] = lh - y0; o[3] = x1; }
          else if (rot == 180) { o[0] = lw - x1; o[1] = lh - y1; o[2] = lw - x0; o[3] = lh - y0; }
          else if (rot == 270) { o[0] = y0;      o[1] = lw - x1; o[2] = y1;      o[3] = lw - x0; }
          o[0] = std::max(o[0], 0); o[1] = std::max(o[1], 0); o[2] = std::min(o[2], static_cast<int>(d.w)); o[3] = std::min(o[3], static_cast<int>(d.h));
          if (o[2] <= o[0] || o[3] <= o[1]) continue;
          const VkRect2D bs{{o[0], o[1]}, {static_cast<u32>(o[2] - o[0]), static_cast<u32>(o[3] - o[1])}};
          a.vkCmdSetScissor(cb, 0, 1, &bs);
          a.vkCmdDraw(cb, 4, 1, 0, 0);
        }
      }
      a.vkCmdSetScissor(cb, 0, 1, &sc);
      continue;
    }
    const bool smooth = smooth2[scr] && premerged[scr];
    if ((merging[scr] || smooth) && vfilter[v] == kNearest) mp = d.merge_pipeline(fade);
    if (mp && merging[scr]) { pc.b[1] = merge_words(scr); merged_view[scr] = v; }
    const Impl::Pattern* const pt = smooth && level2d >= 3 ? pattern[scr] : nullptr;
    if (VkPipeline pf = pt && pt->w == r.w && pt->h == r.h ? d.screen_filter(level2d, fade, smooth2[scr] > 2, srgb) : VK_NULL_HANDLE) {
      bind_set(scr);
      Push q = pc;
      const float cols = static_cast<float>(pt->cols), lv = static_cast<float>(pt->levels), step = (lv - 1.0f) / (cols * lv), px = 1.0f / cols, row = 1.0f / static_cast<float>(pt->rows);
      std::memcpy(&q.b[1], &step, sizeof step); std::memcpy(&q.b[2], &px, sizeof px); std::memcpy(&q.b[3], &row, sizeof row);
      if (level2d == 3) {   // most of what the LCD's lines take (present_v3d.frag make_pattern), in linear light
        const float s = static_cast<float>(r.w) / 256.0f, k = 0.34f * std::clamp((s - 1.4f) / 1.6f, 0.0f, 1.0f), wide = std::max(1.0f / s, 0.2f);
        q.s[2] = std::pow(1.0f + (1.0f / (1.0f - k * (2.0f * wide - wide * wide)) - 1.0f) * 0.8f, 2.2f);
      }
      q.s[3] = 0.5f / (cols * lv);
      if (pf != bound) { a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pf); bound = pf; }
      if (fade) { const float k = static_cast<float>(inset_alpha) / 255.0f, bc[4] = {k, k, k, k}; a.vkCmdSetBlendConstants(cb, bc); }
      a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof q, &q);
      a.vkCmdDraw(cb, 4, 1, 0, 0);
      continue;
    }
    const u32 ps2 = smooth ? smooth2[scr] : merging[scr] ? merge->s[scr].scale2 : 0u;   // the picture's, or the layer's, scale
#else
    if (merging[scr] && vfilter[v] == kNearest) mp = d.merge_pipeline(fade);
    if (mp) { pc.b[1] = merge_words(scr); merged_view[scr] = v; }
#endif
    bind_set(scr);
    u32 feat = (pc.b[3] & 0x100u) ? 2u : 0u;
    if (mp) {
#if DSPERATE_PI4
      const u32 s2 = ps2;
#else
      const u32 s2 = merge->s[scr].scale2;
#endif
      // Merged already at the layer's scale, if this view is no smaller than the layer: its texels alone.
      if (cover[v]) feat = merge_feat(scr, r) | 0x8000u | (mfilt[v] << 13);   // the seams in the merge (no grid under a filter)
      else if (premerged[scr] && mfilt[v] != kNearest) feat = 0x800u | (s2 << 16) | (mfilt[v] << 13);   // no grid under a filter
      else if (premerged[scr] && !(s2 & 1) && 128 * static_cast<int>(s2) <= r.w && 96 * static_cast<int>(s2) <= r.h) feat |= 0x800u | (s2 << 16);
      else feat |= merge_feat(scr, r);
    }
#if DSPERATE_PI4
    // Blended seams, not fading: over the screen as it is, or over the picture merged above.
    const bool seam2d = !mp && vfilter[v] == kSeamBlend && r.h >= 192, seam3d = mp && premerged[scr] && mfilt[v] == kSeamBlend && !cover[v];
    if (VkPipeline p3 = !fade && (seam2d || seam3d) ? d.v3d_pipeline(seam3d ? 1 : 0) : VK_NULL_HANDLE) {
      const float sw = seam3d ? 128.0f * static_cast<float>(ps2) : 256.0f, sh = seam3d ? 96.0f * static_cast<float>(ps2) : 192.0f;
      pc.s[0] = sw / static_cast<float>(r.w); pc.s[1] = sh / static_cast<float>(r.h); pc.s[2] = 1.0f / sw; pc.s[3] = 1.0f / sh;
      const float fv[3] = {static_cast<float>(2 * slot + (views[v].screen & 1)), static_cast<float>(r.w) / sw, static_cast<float>(r.h) / sh};
      std::memcpy(&pc.b[1], fv, sizeof fv);
      if (p3 != bound) { a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p3); bound = p3; }
      a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pc, &pc);
      a.vkCmdDraw(cb, 4, 1, 0, 0);
      continue;
    }
    // By the nearest texel: the screen, or its merge here with a layer no finer than the view.
    const bool near = !fade && vfilter[v] == kNearest && !cover[v];
    const bool near3d = mp && mfilt[v] == kNearest && !premerged[scr] && (feat & (2u | 8u | 16u | 32u | 64u | 128u | 0x1000u)) == 0u;
    if (VkPipeline p3 = near && (mp ? near3d : feat == 0u) ? d.v3d_pipeline(mp ? 4 : 3) : VK_NULL_HANDLE) {
      Push pn = pc;
      if (mp) { pn.b[1] = (static_cast<u32>(slot) * kSlotPlanes + kMergePlane + static_cast<u32>(scr)) * kFrameWords; pn.s[2] = static_cast<float>(merge->s[scr].scale2) * 0.5f; }
      if (p3 != bound) { a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p3); bound = p3; }
      a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pn, &pn);
      a.vkCmdDraw(cb, 4, 1, 0, 0);
      continue;
    }
#endif
    if (VkPipeline want = d.feat_pipeline(mp ? 0u : vfilter[v], fade, mp != VK_NULL_HANDLE, feat); want != bound) { a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, want); bound = want; }
    if (fade) { const float k = static_cast<float>(inset_alpha) / 255.0f, bc[4] = {k, k, k, k}; a.vkCmdSetBlendConstants(cb, bc); }
    a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pc, &pc);
    a.vkCmdDraw(cb, 4, 1, 0, 0);
  }
  // The frontend overlay over its drawn rectangle; see Display::blend_row.
  if (has_over) {
    const int x0 = std::max(0, drawn.x), y0 = std::max(0, drawn.y), x1 = std::min(lw, drawn.x + drawn.w), y1 = std::min(lh, drawn.y + drawn.h);
    if (x1 > x0 && y1 > y0) {
      a.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pipe_over);
      bind_set(0);
      pc.rect[0] = x0; pc.rect[1] = y0; pc.rect[2] = x1 - x0; pc.rect[3] = y1 - y0;
      pc.b[1] = 1;
      a.vkCmdPushConstants(cb, d.layout, stages, 0, sizeof pc, &pc);
      a.vkCmdDraw(cb, 4, 1, 0, 0);
    }
  }
  a.vkCmdEndRenderPass(cb);
#if DSPERATE_PI4
  }
#endif
  if (d.tl_pool) a.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, d.tl_pool, 2u * static_cast<u32>(slot) + 1u);
#if DSPERATE_PI4
  if (a.vkEndCommandBuffer(cb) != VK_SUCCESS) { d.bufs[buf].holds = 0; out.end_frame(); return false; }
#else
  if (a.vkEndCommandBuffer(cb) != VK_SUCCESS) { out.end_frame(); return false; }
#endif
  VkSubmitInfo sub{}; sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; sub.commandBufferCount = 1; sub.pCommandBuffers = &cb;
  a.vkResetFences(d.vk->dev, 1, &d.fence[slot]);
  {
    std::lock_guard<std::mutex> lk(d.dev->queue_mutex());   // the 3D raster submits here too, from its own thread
#if DSPERATE_PI4
    if (a.vkQueueSubmit(d.vk->queue, 1, &sub, d.fence[slot]) != VK_SUCCESS) {
      for (int k = 0; k < 2; ++k) d.corners_of[slot][k] = d.picture_of[slot][k] = 0;
      d.bufs[buf].holds = 0;
      out.end_frame(); return false;
    }
#else
    if (a.vkQueueSubmit(d.vk->queue, 1, &sub, d.fence[slot]) != VK_SUCCESS) { out.end_frame(); return false; }
#endif
  }
  d.fence_live[slot] = true;
  {
    static const bool check = std::getenv("DS_PRESENT_SKIP") && std::getenv("DS_PRESENT_SKIP")[0] == 'c';
    if (check && duplicate && d.key_px && d.key_px != px) {
      a.vkWaitForFences(d.vk->dev, 1, &d.fence[slot], VK_TRUE, ~0ull);
      const u32 pitch = d.bufs[buf].stride / 4;
      u64 bad = 0; int bx = -1, by = -1;
      for (u32 y = 0; y < d.h; ++y) {
        const u32* const r0 = px + static_cast<size_t>(y) * pitch; const u32* const r1 = d.key_px + static_cast<size_t>(y) * pitch;
        if (std::memcmp(r0, r1, sizeof(u32) * d.w) == 0) continue;
        for (u32 x = 0; x < d.w; ++x) if ((r0[x] ^ r1[x]) & 0xFFFFFFu) { if (!bad) { bx = static_cast<int>(x); by = static_cast<int>(y); } ++bad; }
      }
      ++d.dup_checked;
      if (bad) { ++d.dup_bad; if (d.dup_bad <= 8) std::fprintf(stderr, "gpu present: duplicate check: frame %llu differs from the one before on %llu pixels, first at %d,%d\n", static_cast<unsigned long long>(d.frame), static_cast<unsigned long long>(bad), bx, by); }
    }
    d.key_px = px;
  }
  d.key_h = kh; d.key_g[0] = kg[0]; d.key_g[1] = kg[1]; d.key_overlay = overlay_busy; d.key_ok = true; d.skip_flushed = false;
  gpu::tl::ev("P_submit", static_cast<u64>(slot), (merged_view[0] >= 0 || merged_view[1] >= 0) ? 1u : 0u, d.tl_id);
  if (gpu::tl::on() && merge) for (int k = 0; k < 2; ++k) if (merged_view[k] >= 0) gpu::tl::ev("P_merge", merge->s[k].gen, (merge->s[k].live ? 1u : 0u) | static_cast<u64>(k) << 1, d.tl_id);
  if (merged_view[0] >= 0 || merged_view[1] >= 0) ++d.merge_frames;
  // DS_MERGE3D_CHECK=1: each merged view as presented against the CPU merge
  // of the same frame (Gpu::merge_split3d), where the view is unrotated, at a
  // whole scale without the grid; not where the overlay drew. Waits for the frame.
  for (int k = 0; k < 2; ++k) {
    if (!merging[k] || !merge->s[k].expect) continue;
    const Merge3D::Screen& m = merge->s[k];
    const int mv = merged_view[k];
    const bool fade = mv >= 0 && views[mv].blends && inset_alpha < 255;
    if (mv < 0 || mfilt[mv] != kNearest || rot != 0 || grid < 256 || fade || views[mv].rect.w % 256 != 0 || views[mv].rect.h != views[mv].rect.w / 256 * 192) {
      static bool said = false;
      if (!said) { said = true; std::fprintf(stderr, "gpu present: 3D merge check: a view is not checked (merged %d, rot %d, grid %u, fade %d)\n", mv >= 0 ? 1 : 0, rot, grid, fade ? 1 : 0); }
      continue;
    }
    const SDL_Rect& r = views[mv].rect;
    if (r.x < 0 || r.y < 0 || r.x + r.w > static_cast<int>(d.w) || r.y + r.h > static_cast<int>(d.h)) continue;
    a.vkWaitForFences(d.vk->dev, 1, &d.fence[slot], VK_TRUE, ~0ull);
    const u32 sc = static_cast<u32>(r.w) / 256, pitch = d.bufs[buf].stride / 4;
    const SDL_Rect ov = has_over ? drawn : SDL_Rect{0, 0, 0, 0};
    u64 bad = 0, n = 0;
    for (int y = 0; y < r.h; ++y) {
      const u32* const row = px + static_cast<size_t>(r.y + y) * pitch + r.x;
      const u32 sy = static_cast<u32>(y) / sc;
      const u32* const want = m.expect + sy * 256;
      const bool ov_row = r.y + y >= ov.y && r.y + y < ov.y + ov.h;
      for (int x = 0; x < r.w; ++x) {
        const u32 sx = static_cast<u32>(x) / sc;
        if (!m.words[sy * 256 + sx] || (ov_row && r.x + x >= ov.x && r.x + x < ov.x + ov.w)) continue;   // the merge's own pixels
        ++n;
        const u32 exp = lut_on[k] ? gpu::kern::colour_pixel(*colour, want[sx]) : want[sx];   // corrected after the merge, as the shader does
        if (((row[x] ^ exp) & 0xFFFFFFu) == 0) continue;
        if (d.chk_bad + bad < 16) std::fprintf(stderr, "gpu present: 3D merge check: frame %llu screen %d pixel %u,%u shows %06x, the CPU merge %06x (word %08x)\n", static_cast<unsigned long long>(d.frames), k, sx, sy,
                                               row[x] & 0xFFFFFFu, exp & 0xFFFFFFu, m.words[sy * 256 + sx]);
        ++bad;
      }
    }
    d.chk_bad += bad; d.chk_px += n; ++d.chk_frames;
    ++(m.live ? d.chk_live : d.chk_cap);
  }
  // DS_PRESENT_DUMP=PREFIX with DS_PRESENT_DUMP_AT=N[,N..]: the scanout buffer of
  // present N as it goes to the panel, raw 0xAARRGGBB, to PREFIX.win<i>.<w>x<h>.<N>.raw
  // (debug: what a merged or filtered frame looks like on a device). Waits for the frame.
  {
    static const char* const dump = std::getenv("DS_PRESENT_DUMP");
    static const char* const at = std::getenv("DS_PRESENT_DUMP_AT");
    if (dump && at) {
      bool hit = false;
      for (const char* q = at; *q && !hit;) { char* e = nullptr; const unsigned long long n = std::strtoull(q, &e, 10); if (e == q) break; hit = n == d.frames; q = *e ? e + 1 : e; }
      if (hit) {
        a.vkWaitForFences(d.vk->dev, 1, &d.fence[slot], VK_TRUE, ~0ull);
        static std::vector<const void*> wins;   // the present thread only
        size_t win = 0; while (win < wins.size() && wins[win] != &d) ++win;
        if (win == wins.size()) wins.push_back(&d);
        const std::string name = std::string(dump) + ".win" + std::to_string(win) + "." + std::to_string(d.w) + "x" + std::to_string(d.h) + "." + std::to_string(d.frames) + ".raw";
        if (std::FILE* f = std::fopen(name.c_str(), "wb")) {
          const u32 pitch = d.bufs[buf].stride / 4;
          for (u32 y = 0; y < d.h; ++y) std::fwrite(px + static_cast<size_t>(y) * pitch, 4, d.w, f);
          std::fclose(f);
          std::fprintf(stderr, "gpu present: wrote %s\n", name.c_str());
        }
      }
    }
  }
  static const bool waitnow = std::getenv("DS_PRESENT_WAITNOW") != nullptr;
  if (waitnow) { const u64 w0 = now(); a.vkWaitForFences(d.vk->dev, 1, &d.fence[slot], VK_TRUE, ~0ull); d.now_ns += now() - w0; ++d.now_n; }
  d.pending_slot = slot; d.pending_buf = buf;
  d.t_submit += now() - t3;
  ++d.frame; ++d.frames;
  return true;
}

} // namespace ds::sdl

#else  // no Vulkan in this build

namespace ds::sdl {
struct GpuPresent::Impl {};
std::unique_ptr<GpuPresent> GpuPresent::open(ScanoutOut&, std::string* why) { if (why) *why = "built without Vulkan"; return nullptr; }
GpuPresent::~GpuPresent() = default;
bool GpuPresent::reimport(ScanoutOut&) { return false; }
void GpuPresent::flush(ScanoutOut&) {}
bool GpuPresent::present(ScanoutOut&, const u32* const*, const View*, int, int, int, int, u8, SDL_Rect, u32, const gpu::kern::ColourLut*, u32, const Merge3D*) { return false; }
u32* GpuPresent::overlay(int, int) { return nullptr; }
const std::string& GpuPresent::device_name() const { static const std::string none; return none; }
} // namespace ds::sdl

#endif
