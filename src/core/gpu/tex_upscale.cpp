// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "core/gpu/tex_upscale.h"

#include <algorithm>
#include <cstdlib>

#include "core/gpu/alpha_grid.h"
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ds::gpu {

namespace {
struct Lum { s16 y, u, v, a; };
// Brightness first, as the eye: 0 to about 48 * 31. A cut-out texel is far from any other and like its kind.
inline s32 dist(const Lum& p, const Lum& q) {
  if (!p.a || !q.a) return p.a == q.a ? 0 : 48 * 32 * 16;
  return (48 * std::abs(p.y - q.y) + 7 * std::abs(p.u - q.u) + 6 * std::abs(p.v - q.v)) + 24 * 16 * std::abs(p.a - q.a);   // y, u, v in 16ths
}
inline u32 half(u32 a, u32 b) {   // the mean of two words, field by field
  const u32 c = ((a & 0x1Fu) + (b & 0x1Fu) + 1) >> 1, g = (((a >> 5) & 0x1Fu) + ((b >> 5) & 0x1Fu) + 1) >> 1, r = (((a >> 10) & 0x1Fu) + ((b >> 10) & 0x1Fu) + 1) >> 1;
  const u32 al = (((a >> 16) & 0x1Fu) + ((b >> 16) & 0x1Fu) + 1) >> 1;
  return c | g << 5 | r << 10 | al << 16;
}
}

void upscale_texture_2x(const u32* src, u32 w, u32 h, u32* out) {
  constexpr s32 kLike = 48 * 16 * 4;   // colours a step of a gradient apart: four of 31 levels
  // Two texels of border on every side, the edge's repeated.
  const u32 bw = w + 4;
  std::vector<Lum> lum(size_t{bw} * (h + 4));
  std::vector<u32> px(lum.size());
  for (u32 y = 0; y < h + 4; ++y) {
    const u32 sy = std::min(y < 2 ? 0 : y - 2, h - 1);
    for (u32 x = 0; x < bw; ++x) {
      const u32 c = src[size_t{sy} * w + std::min(x < 2 ? 0 : x - 2, w - 1)];
      const s32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
      px[size_t{y} * bw + x] = c;
      lum[size_t{y} * bw + x] = Lum{static_cast<s16>((r * 77 + g * 150 + b * 29) >> 4), static_cast<s16>((-43 * r - 85 * g + 128 * b) >> 4), static_cast<s16>((128 * r - 107 * g - 21 * b) >> 4), static_cast<s16>((c >> 16) & 31)};
    }
  }
  const ptrdiff_t R = bw;
  for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x) {
    const size_t at = size_t{y + 2} * bw + x + 2;
    const Lum* const l = &lum[at]; const u32* const p = &px[at];
    u32* const o = out + (size_t{y} * 2) * (w * 2) + x * 2;
    const u32 e = p[0];
    // All eight around alike: the texel four times.
    if (p[-1] == e && p[1] == e && p[-R] == e && p[R] == e && p[-R - 1] == e && p[-R + 1] == e && p[R - 1] == e && p[R + 1] == e) { o[0] = o[1] = o[w * 2] = o[w * 2 + 1] = e; continue; }
    for (u32 q = 0; q < 4; ++q) {
      const ptrdiff_t i = q & 1 ? 1 : -1, j = q & 2 ? R : -R;   // towards the corner: along the row, along the column
      u32 c = e;
      const s32 ef = dist(l[0], l[i]), eh = dist(l[0], l[j]);
      bool drawn = false;
      if (ef && eh) {
        const s32 edge = dist(l[0], l[i - j]) + dist(l[0], l[j - i]) + dist(l[i + j], l[2 * i]) + dist(l[i + j], l[2 * j]) + 4 * dist(l[j], l[i]);
        const s32 over = dist(l[j], l[-i]) + dist(l[j], l[i + 2 * j]) + dist(l[i], l[2 * i + j]) + dist(l[i], l[-j]) + 4 * dist(l[0], l[i + j]);
        if (edge < over) {
          const u32 n = ef <= eh ? p[i] : p[j];
          c = ((n >> 16) & 31u) == 0 || (e >> 16 & 31u) == 0 ? n : half(e, n);
          drawn = true;
        }
      }
      if (!drawn && l[0].a) {   // nine parts of it, three of each side, one of the corner; its own where theirs is unlike
        const u32 f = ef < kLike ? p[i] : e, v = eh < kLike ? p[j] : e, d = dist(l[0], l[i + j]) < kLike ? p[i + j] : e;
        if ((f ^ e) | (v ^ e) | (d ^ e)) {
          c = 0;
          for (u32 s = 0; s < 21; s += s == 10 ? 6 : 5) c |= ((9 * ((e >> s) & 31u) + 3 * (((f >> s) & 31u) + ((v >> s) & 31u)) + ((d >> s) & 31u) + 8) >> 4) << s;
        }
      }
      o[(q & 2 ? w * 2 : 0) + (q & 1)] = c;
    }
  }
}

TexUpscaler::TexUpscaler(bool sync) : budget_(size_t{128} << 20), sync_(sync) {
#if defined(__linux__)
  const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
  if (pages > 0 && page > 0) budget_ = std::clamp(static_cast<size_t>(pages) / 4 * static_cast<size_t>(page), size_t{64} << 20, size_t{512} << 20);
#endif
}

TexUpscaler::~TexUpscaler() {
  { std::lock_guard<std::mutex> g(mu_); quit_ = true; }
  cv_.notify_all();
  if (th_.joinable()) th_.join();
}

u64 TexUpscaler::key(const u32* t, u32 w, u32 h) {
  u64 a = 0x9E3779B97F4A7C15ull ^ (u64{w} << 32 | h), b = 0xC2B2AE3D27D4EB4Full;
  const size_t n = size_t{w} * h;
  for (size_t i = 0; i + 1 < n; i += 2) {
    a = (a ^ (u64{t[i]} | u64{t[i + 1]} << 32)) * 0x9FB21C651E98DF25ull; a ^= a >> 32; b += a;
  }
  a ^= b; a = (a ^ (a >> 29)) * 0xBF58476D1CE4E5B9ull;
  return a ^ (a >> 32);
}

std::shared_ptr<const UpTexture> TexUpscaler::make(const u32* t, u32 w, u32 h, u32 level, bool split_alpha) {
  auto up = std::make_shared<UpTexture>();
  up->texels.resize(size_t{w} * h * 4);
  upscale_texture_2x(t, w, h, up->texels.data());
  w *= 2; h *= 2;
  if (level > 1) {
    std::vector<u32> twice(size_t{w} * h * 4);
    upscale_texture_2x(up->texels.data(), w, h, twice.data());
    up->texels.swap(twice);
    w *= 2; h *= 2;
  }
  const u32* const o = up->texels.data();
  if (w < 8 || h < 8 || (w & (w - 1)) || (h & (h - 1))) {   // a cell of any size: the grids say all or nothing
    bool none = false, full = false, part = false;
    for (const u32 v : up->texels) { const u32 a = (v >> 16) & 31u; none |= a == 0; full |= a == 31; part |= a != 0 && a != 31; }
    up->transparent = none; up->alpha_grid = none ? ~u64{0} : 0;
    if (split_alpha) { up->grid31 = full ? ~u64{0} : 0; up->grid_part = part ? ~u64{0} : 0; }
    return up;
  }
  up->alpha_grid = alpha_grid_of(o, w, h);
  up->transparent = up->alpha_grid != 0;
  if (split_alpha) { up->grid31 = alpha_grid_of(o, w, h, 31, 31); up->grid_part = alpha_grid_of(o, w, h, 1, 30); }
  return up;
}

void TexUpscaler::put(u64 k, std::shared_ptr<const UpTexture> t) {
  const size_t n = t->texels.size() * sizeof(u32);
  if (bytes_.load(std::memory_order_relaxed) + n > budget_) {   // a long session of many places: from the start (those in use hold theirs)
    for (auto it = store_.begin(); it != store_.end();) it = it->second ? store_.erase(it) : std::next(it);
    bytes_.store(0, std::memory_order_relaxed);
  }
  store_[k] = std::move(t);
  bytes_.fetch_add(n, std::memory_order_relaxed);
  made_.fetch_add(1, std::memory_order_release);
}

std::shared_ptr<const UpTexture> TexUpscaler::get(u64 k, const u32* t, u32 w, u32 h, u32 level, bool split_alpha, bool* asked) {
  k += level * 0xD6E8FEB86659FD93ull;
  std::unique_lock<std::mutex> g(mu_);
  const auto it = store_.find(k);
  if (it != store_.end()) return it->second;
  if (asked) *asked = true;
  if (sync_) { auto up = make(t, w, h, level, split_alpha); put(k, up); return up; }
  store_[k] = nullptr;
  jobs_.push_back(Job{k, w, h, level, split_alpha, std::vector<u32>(t, t + size_t{w} * h)});
  if (!th_.joinable()) th_ = std::thread([this] { run(); });
  g.unlock();
  cv_.notify_one();
  return nullptr;
}

void TexUpscaler::run() {
#if defined(__linux__)
  setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 15);   // behind the emulation: a texture can wait
#endif
  std::unique_lock<std::mutex> g(mu_);
  for (;;) {
    cv_.wait(g, [this] { return quit_ || !jobs_.empty(); });
    if (quit_) return;
    Job j = std::move(jobs_.front()); jobs_.pop_front();
    g.unlock();
    auto up = make(j.texels.data(), j.w, j.h, j.level, j.split);
    g.lock();
    put(j.key, std::move(up));
  }
}

} // namespace ds::gpu
