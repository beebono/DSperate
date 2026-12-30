// SPDX-License-Identifier: GPL-3.0-or-later
// Members of GpuPresent::Impl (gpu_present.cpp) under DSPERATE_PI4: the stages written for Broadcom's V3D, the 2D
// filter and the screen filters.
// Imported::holds, area: what the buffer was last drawn with by a screen filter alone (0: anything else), and the
// pictures in its areas (GpuPresent::present); the bars around them are then black still, and a still screen is there.
  // Broadcom's V3D: the seams and the plain merge by stages written for it (present_v3d.frag, KIND). DS_PRESENT_V3D=0: off.
  bool v3d = false;
  VkShaderModule vmod_v3d = VK_NULL_HANDLE, fmod_v3d = VK_NULL_HANDLE;
  VkPipeline pipe_v3d[6] = {};   // KIND 0-3, 5; 4: KIND 2 in a view
  // Null where it is off or does not compile (then off): present.frag's own stands in.
  VkPipeline v3d_pipeline(u32 kind) {
    if (!v3d) return VK_NULL_HANDLE;
    if (!vmod_v3d || !fmod_v3d) {
      VkShaderModuleCreateInfo si{}; si.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
      si.codeSize = static_cast<size_t>(ds_present_v3dv_end - ds_present_v3dv_data); si.pCode = reinterpret_cast<const u32*>(ds_present_v3dv_data);
      spv_override("present_v3d_vert.spv", si);
      if (a->vkCreateShaderModule(vk->dev, &si, nullptr, &vmod_v3d) != VK_SUCCESS) { vmod_v3d = VK_NULL_HANDLE; v3d = false; return VK_NULL_HANDLE; }
      si.codeSize = static_cast<size_t>(ds_present_v3df_end - ds_present_v3df_data); si.pCode = reinterpret_cast<const u32*>(ds_present_v3df_data);
      spv_override("present_v3d_frag.spv", si);
      if (a->vkCreateShaderModule(vk->dev, &si, nullptr, &fmod_v3d) != VK_SUCCESS) { fmod_v3d = VK_NULL_HANDLE; v3d = false; return VK_NULL_HANDLE; }
    }
    if (!pipe_v3d[kind]) {
      pipe_v3d[kind] = make_pipeline(kind == 4u ? 2u : kind, 0, false, 255u, kind == 2u || kind == 5u ? rp_pre : VK_NULL_HANDLE, true);
      if (!pipe_v3d[kind]) { v3d = false; std::fprintf(stderr, "gpu present: the V3D stage %u failed to compile; the common one instead\n", kind); }
    }
    return pipe_v3d[kind];
  }
  // The 2D filter's second stage (KIND 6) for what a screen's merge uses (FEAT); null if it does not compile, and the filter is then off.
  std::atomic<u32> filter_2d{[] { const char* e = std::getenv("DS_2D_FILTER"); return e ? static_cast<u32>(std::clamp(std::atoi(e), 0, 6)) : 0u; }()};
  bool filter_2d_failed = false;
  // What each slot's corners and, of a screen without 3D, its picture were made from (0: nothing to go by): the same
  // again is taken as it is, from either slot. No frame is in flight when present() records (retire()).
  u64 corners_of[kSlots][2] = {}, picture_of[kSlots][2] = {};
  std::unordered_map<u32, VkPipeline> pipe_2d;
  // `direct`: for the output's pass, not the picture's.
  VkPipeline filter_2d_pipeline(u32 feat, bool plain = false, bool direct = false) {
    if (filter_2d_failed || !v3d_pipeline(5)) return VK_NULL_HANDLE;
    const u32 key = feat | (plain ? 1u << 31 : 0u) | (direct ? 1u << 30 : 0u);
    auto it = pipe_2d.find(key);
    if (it == pipe_2d.end()) it = pipe_2d.emplace(key, make_pipeline(plain ? 7 : 6, 0, false, feat, direct ? VK_NULL_HANDLE : rp_pre, true)).first;
    if (!it->second) { filter_2d_failed = true; std::fprintf(stderr, "gpu present: the 2D filter failed to compile; off\n"); }
    return it->second;
  }
  // The screen filters (filter_2d 3 and up: present_v3d.frag KIND 8): the picture with nothing smoothed, then the view
  // from it at the panel's own pixels, times the filter's pattern. Null where it does not compile; the filters are then off.
  static bool glows(u32 level) { return level == 4 || level == 6; }
  std::unordered_map<u32, VkPipeline> pipe_screen;
  VkPipeline screen_pipeline(u32 kind, u32 feat, bool fade = false, VkRenderPass pass = VK_NULL_HANDLE) {
    const u32 key = kind << 16 | feat | (fade ? 0x8000u : 0u) | (pass == rp_srgb && pass ? 0x4000u : 0u);
    auto it = pipe_screen.find(key);
    if (it == pipe_screen.end()) {
      it = pipe_screen.emplace(key, make_pipeline(kind, fade ? 1 : 0, false, feat, pass, true)).first;
      if (!it->second) { filter_2d_failed = true; std::fprintf(stderr, "gpu present: a screen filter's stage %u failed to compile; off\n", kind); }
    }
    return it->second;
  }
  // fine: the picture has more than a texel to a DS pixel. srgb: the output is written through its sRGB view, whose
  // encoding the tile buffer does.
  VkPipeline screen_filter(u32 level, bool fade, bool fine, bool srgb) {
    if (filter_2d_failed) return VK_NULL_HANDLE;
    const u32 feat = (fine ? 1u : 0u) | (level == 3 ? 4u : 0u) | (level != 4 ? 8u : 0u) | (srgb ? 0u : 16u);
    return screen_pipeline(8, feat, fade, srgb ? rp_srgb : VK_NULL_HANDLE);
  }
  // A filter's pattern for a view of w x h: `cols` panel pixels (the pattern repeats after them) of `levels` texels
  // each, from black to white, by `rows`. Drawn by the first frame that needs it.
  struct Pattern { u32 level = 0; int w = 0, h = 0; u32 cols = 0, rows = 0, levels = 0; bool drawn = false; VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkFramebuffer fb = VK_NULL_HANDLE; };
  std::deque<Pattern> patterns;
  VkRenderPass rp_pat = VK_NULL_HANDLE, rp_srgb = VK_NULL_HANDLE;   // the pattern's; the output's, sRGB
  VkSampler psamp = VK_NULL_HANDLE;
  void drop_pattern(Pattern& p) {
    if (p.fb) a->vkDestroyFramebuffer(vk->dev, p.fb, nullptr);
    if (p.view) a->vkDestroyImageView(vk->dev, p.view, nullptr);
    if (p.img) a->vkDestroyImage(vk->dev, p.img, nullptr);
    if (p.mem) a->vkFreeMemory(vk->dev, p.mem, nullptr);
    p = Pattern{};
  }
  // Two a frame at most: called with room made for them, so neither goes while the frame is being recorded.
  void trim_patterns() {
    if (patterns.size() < 12) return;
    { std::lock_guard<std::mutex> lk(dev->queue_mutex()); a->vkDeviceWaitIdle(vk->dev); }
    for (Pattern& p : patterns) drop_pattern(p);
    patterns.clear();
  }
  Pattern* ensure_pattern(u32 level, int w, int h) {
    for (Pattern& p : patterns) if (p.level == level && p.w == w && p.h == h) return &p;
    if (filter_2d_failed || w <= 0 || h <= 0 || h > 4096) return nullptr;
    const VkFormat fmt = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    Pattern p; p.level = level; p.w = w; p.h = h;
    auto fail = [&](const char* what) { std::fprintf(stderr, "gpu present: the screen filters are off (%s)\n", what); drop_pattern(p); filter_2d_failed = true; return static_cast<Pattern*>(nullptr); };
    if (!rp_pat) {
      VkAttachmentDescription at{}; at.format = fmt; at.samples = VK_SAMPLE_COUNT_1_BIT;
      at.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; at.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
      VkSubpassDependency dep{}; dep.srcSubpass = 0; dep.dstSubpass = VK_SUBPASS_EXTERNAL;
      dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; dep.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; dep.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      VkRenderPassCreateInfo rci{}; rci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO; rci.attachmentCount = 1; rci.pAttachments = &at;
      rci.subpassCount = 1; rci.pSubpasses = &sp; rci.dependencyCount = 1; rci.pDependencies = &dep;
      if (a->vkCreateRenderPass(vk->dev, &rci, nullptr, &rp_pat) != VK_SUCCESS) { rp_pat = VK_NULL_HANDLE; return fail("render pass"); }
    }
    if (!psamp) {
      VkSamplerCreateInfo si{}; si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO; si.magFilter = si.minFilter = VK_FILTER_LINEAR;
      si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
      if (a->vkCreateSampler(vk->dev, &si, nullptr, &psamp) != VK_SUCCESS) { psamp = VK_NULL_HANDLE; return fail("sampler"); }
    }
    const u32 uw = static_cast<u32>(w), uh = static_cast<u32>(h);
    p.cols = level == 6 ? 6u : level == 5 ? 2u : uw / std::gcd(uw, 256u);
    p.rows = uh / std::gcd(uh, 192u);
    if (level == 6) p.rows = std::lcm(p.rows, 4u);   // the slots
    p.rows = std::min(p.rows, uh);
    p.levels = std::min(level == 4 ? 2u : level == 3 ? 4u : 16u, 4096u / p.cols);   // the DS Lite's is straight in the level
    if (p.levels < 2) return fail("size");
    VkImageCreateInfo ii{}; ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO; ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt;
    ii.extent = {p.cols * p.levels, p.rows, 1}; ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (a->vkCreateImage(vk->dev, &ii, nullptr, &p.img) != VK_SUCCESS) { p.img = VK_NULL_HANDLE; return fail("image"); }
    VkMemoryRequirements mr{}; a->vkGetImageMemoryRequirements(vk->dev, p.img, &mr);
    VkMemoryAllocateInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == ~0u || a->vkAllocateMemory(vk->dev, &ai, nullptr, &p.mem) != VK_SUCCESS) { p.mem = VK_NULL_HANDLE; return fail("memory"); }
    if (a->vkBindImageMemory(vk->dev, p.img, p.mem, 0) != VK_SUCCESS) return fail("memory");
    VkImageViewCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = p.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (a->vkCreateImageView(vk->dev, &vi, nullptr, &p.view) != VK_SUCCESS) { p.view = VK_NULL_HANDLE; return fail("image view"); }
    VkFramebufferCreateInfo fci{}; fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO; fci.renderPass = rp_pat;
    fci.attachmentCount = 1; fci.pAttachments = &p.view; fci.width = ii.extent.width; fci.height = p.rows; fci.layers = 1;
    if (a->vkCreateFramebuffer(vk->dev, &fci, nullptr, &p.fb) != VK_SUCCESS) { p.fb = VK_NULL_HANDLE; return fail("framebuffer"); }
    patterns.push_back(p);
    return &patterns.back();
  }
  // The blocks of 8x8 of a screen where the filter has anything to do: a pixel that differs from one beside it and
  // from one above or below. The rest (a flat area, a straight edge, the 3D alone) takes the plain stage. As
  // rectangles in blocks, [0] the plain ones and [1] the others.
  std::vector<SDL_Rect> blocks[2];
  // A view of the picture's own size takes the filter in the output's pass, without the picture: its blocks and what
  // it is drawn with, by screen. Not a screen without 3D that stands still, whose picture is made once and kept.
  struct Direct { VkPipeline pipe[2] = {}; std::vector<SDL_Rect> blocks[2]; u32 b[3] = {}; float s[4] = {}; bool on = false; } direct[2];
  u64 last_h[2] = {};
  void find_blocks(const u32* f) {
    u32 rows[24] = {};
    u32 across[256], up[256] = {}, down[256];   // the differences to the right; to the line above, and below
    for (int y = 0; y < 192; ++y) {
      const u32* r = f + y * 256;
      for (int x = 0; x < 255; ++x) across[x] = r[x] ^ r[x + 1];
      across[255] = 0;
      if (y < 191) for (int x = 0; x < 256; ++x) down[x] = r[x] ^ r[x + 256];
      else std::memset(down, 0, sizeof down);
      u32 bits = 0;
      for (int b = 0; b < 32; ++b) {
        u32 any = 0;
        for (int x = b * 8; x < b * 8 + 8; ++x) {
          const u32 h = across[x] | (x ? across[x - 1] : 0u), v = up[x] | down[x];
          any |= h && v ? 1u : 0u;
        }
        bits |= any << b;
      }
      rows[y >> 3] |= bits;
      std::memcpy(up, down, sizeof up);
    }
    blocks[0].clear(); blocks[1].clear();
    for (int y = 0; y < 24; ++y) {
      const u32 m = rows[y] | ((rows[y] << 1) & (rows[y] >> 1));   // a single plain block between two is not worth a draw
      const size_t start[2] = {blocks[0].size(), blocks[1].size()};
      for (int x = 0; x < 32;) {
        const u32 k = (m >> x) & 1u;
        int e = x + 1;
        while (e < 32 && ((m >> e) & 1u) == k) ++e;
        bool joined = false;
        for (size_t i = 0; i < start[k] && !joined; ++i) {
          SDL_Rect& q = blocks[k][i];
          if (q.x == x && q.w == e - x && q.y + q.h == y) { ++q.h; joined = true; }
        }
        if (!joined) blocks[k].push_back(SDL_Rect{x, y, e - x, 1});
        x = e;
      }
    }
  }
  // A merged screen's blocks of 8x8 by what their words ask of the merge: 0 the 2D alone, 1 the 3D wherever it has a
  // pixel, 2 either of those, 3 the 3D over the 2D by its own alpha, 4 the whole of it. The first four cost V3D from a
  // third to a half of the last.
  std::vector<SDL_Rect> merge_blocks[5];
  void find_merge_blocks(const u32* words) {
    u8 cls[24][32];
    for (int by = 0; by < 24; ++by) {
      u32 any[32] = {}, all[32], mixed[32] = {};
      std::memset(all, 0xFF, sizeof all);
      for (int y = by * 8; y < by * 8 + 8; ++y) for (int bx = 0; bx < 32; ++bx) {
        const u32* const q = words + y * 256 + bx * 8;
        u32 o = 0, n = ~0u, m = 0;
        for (int x = 0; x < 8; ++x) { o |= q[x]; n &= q[x]; m |= q[x] ^ (q[x] >> 1); }   // bit 28 of m: an Op of 1 or 2
        any[bx] |= o; all[bx] &= n; mixed[bx] |= m;
      }
      for (int bx = 0; bx < 32; ++bx) {
        namespace sp = gpu::split3d;
        const u32 o = any[bx] >> sp::OP_SHIFT & 3u, n = all[bx] >> sp::OP_SHIFT & 3u;
        const bool own = (any[bx] & (sp::Q15 | sp::XY)) == 0;
        cls[by][bx] = !own ? 4 : o == 0 ? 0 : n == 3 ? 1 : o == sp::ALPHA3D && n == sp::ALPHA3D ? 3 : (mixed[bx] >> sp::OP_SHIFT & 1u) ? 4 : 2;
      }
    }
    for (auto& b : merge_blocks) b.clear();
    for (int y = 0; y < 24; ++y) {
      size_t start[5]; for (int k = 0; k < 5; ++k) start[k] = merge_blocks[k].size();
      for (int x = 0, e; x < 32; x = e) {
        const u8 k = cls[y][x];
        for (e = x + 1; e < 32 && cls[y][e] == k; ++e) {}
        bool joined = false;
        for (size_t i = 0; i < start[k] && !joined; ++i) {
          SDL_Rect& q = merge_blocks[k][i];
          if (q.x == x && q.w == e - x && q.y + q.h == y) { ++q.h; joined = true; }
        }
        if (!joined) merge_blocks[k].push_back(SDL_Rect{x, y, e - x, 1});
      }
    }
  }
