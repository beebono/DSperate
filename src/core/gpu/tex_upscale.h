// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
// Decoded textures at twice or four times their size, made once each on a thread of its own and kept for the session: the GPU
// raster above 1x reads them in place of the game's where a polygon shows a texel larger than a pixel. Any game's:
// nothing is prepared per title. Known by content, so a texture the game loads again elsewhere is there already.
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include "core/types.h"

namespace ds::gpu {

struct UpTexture {
  std::vector<u32> texels;   // 2w * 2h or 4w * 4h, TextureCache's word: BGR555 | alpha << 16
  bool transparent = false;
  u64 alpha_grid = 0, grid31 = ~u64{0}, grid_part = 0;   // as TextureCache::Ref's, of these texels
};

// `out`: 4 * w * h words. Edges by xBR's test (Hyllian), redrawn at their slope; between like colours, bilinear;
// elsewhere the texel as it is. Opaque and cut-out texels stay one or the other.
void upscale_texture_2x(const u32* src, u32 w, u32 h, u32* out);

class TexUpscaler {
public:
  static constexpr u32 MAX_TEXELS = 1u << 18;   // of the game's: 512 x 512
  explicit TexUpscaler(bool sync);
  ~TexUpscaler();
  static u64 key(const u32* texels, u32 w, u32 h);
  // The texture at 1 << `level` times its size (1, 2), or null while it is being made (asked for here the first time: *asked).
  std::shared_ptr<const UpTexture> get(u64 key, const u32* texels, u32 w, u32 h, u32 level, bool split_alpha, bool* asked = nullptr);
  bool sync() const { return sync_; }
  u32 made() const { return made_.load(std::memory_order_acquire); }   // changes when one is ready
  size_t bytes() const { return bytes_.load(std::memory_order_relaxed); }

private:
  struct Job { u64 key; u32 w, h, level; bool split; std::vector<u32> texels; };
  static std::shared_ptr<const UpTexture> make(const u32* texels, u32 w, u32 h, u32 level, bool split_alpha);
  void put(u64 key, std::shared_ptr<const UpTexture> t);
  void run();
  size_t budget_;              // bytes kept: a quarter of the machine's memory, 512 MB at most
  const bool sync_;            // made in get() itself: repeatable pictures, for comparisons
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Job> jobs_;
  std::unordered_map<u64, std::shared_ptr<const UpTexture>> store_;   // null: asked for
  std::atomic<u32> made_{0};
  std::atomic<size_t> bytes_{0};
  bool quit_ = false;
  std::thread th_;
};

} // namespace ds::gpu
