// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
// Translucent polygons behind opaque ones, left out by blocks of 8x8 DS pixels (vk_lean.cpp Impl::lite).
//
// PROVISIONAL, for the Raspberry Pi 4's driver: V3DV (Mesa 26.2) tests no depth ahead of a fragment stage that discards or
// a draw that compares the stencil, and the translucent passes do both, so a plane of water under the hills was shaded
// whole, twice, to be dropped by the depth test (NSMB's map: half of the 3x frame's GPU time). A driver that tests
// early there makes this redundant, never wrong: DS_LEAN_HIDE=0 leaves it out, to compare.
//
// It drops only what cannot be seen. A block counts as covered when the frame's opaque polygons reach every one of its
// raster samples (a sample on an edge left out), and as deep as the deepest of the polygons it took. What is
// left of a translucent polygon draws as it did, block by block, in the same order.
#include "core/gpu/vk/vk_layout.h"
#include <algorithm>
#include <cstdlib>
#include <vector>

namespace ds::gpu::vk {

class LeanHide {
 public:
  static constexpr u32 kCols = 32, kRows = 24;
  struct Rect { u8 x0, y0, x1, y1; };   // blocks, the last two exclusive
  // Where it may be seen; of that, where a pixel may have nothing under it; how many blocks the two passes were spared.
  struct Poly { std::vector<Rect> seen, open; u32 spared = 0; };

  // `scale2` as GpuFrame's. A depth is compared as the raster has it: wscale / z (nearer is larger), or z / 2^24.
  void begin(u32 scale2, bool wbuf, float wscale) {
    s2_ = scale2; side_ = 4 * scale2; wbuf_ = wbuf; wscale_ = wscale;
    ok_ = side_ >= 8 && side_ <= 32;
    std::fill_n(full_, kRows, 0u); std::fill_n(&deep_[0][0], kRows * kCols, 0);
    std::fill_n(&left_[0][0], kRows * kCols, static_cast<u16>(side_ * side_));
    cov_.assign(size_t{kRows} * side_ * kCols, 0u);
    want_ = 0;
  }
  bool ok() const { return ok_; }
  // A translucent polygon's blocks (its bounds): the opaque ones are walked over these rows alone. How many; 0: too few to look at.
  u32 want(const GpuVert* v, u32 n) {
    s32 x0, y0, x1, y1; bounds(v, n, x0, y0, x1, y1);
    if ((x1 - x0) * (y1 - y0) < 12) return 0;
    for (s32 y = y0; y < y1; ++y) want_ |= 1u << y;
    return static_cast<u32>((x1 - x0) * (y1 - y0));
  }
  // An opaque polygon that tests no alpha. Nearest first is best: a covered block takes no more.
  void opaque(const GpuVert* v, u32 n) {
    if (n < 3 || n > 16) return;
    s32 y0 = v[0].fy, y1 = y0, zmax = v[0].z;
    for (u32 k = 1; k < n; ++k) { y0 = std::min(y0, v[k].fy); y1 = std::max(y1, v[k].fy); zmax = std::max(zmax, v[k].z); }
    // In 256ths of a raster pixel, whole: 28.4 times scale2 / 2 * 16. The rows of samples between the two ends.
    const s32 f = 8 * static_cast<s32>(s2_), H = static_cast<s32>(kRows * side_), W = static_cast<s32>(kCols * side_);
    const s32 j0 = std::max((y0 * f - 128 + 256) >> 8, 0), j1 = std::min((y1 * f - 128 + 255) >> 8, H);   // [j0, j1): above y0, below y1
    if (j0 >= j1) return;
    const u32 r0 = static_cast<u32>(j0) / side_, r1 = static_cast<u32>(j1 - 1) / side_;
    bool any = false; for (u32 r = r0; r <= r1; ++r) any = any || (((want_ >> r) & 1u) && full_[r] != ~0u);
    if (!any || !convex(v, n)) return;
    for (s32 j = j0; j < j1; ++j) { lo_[j] = W; hi_[j] = -1; }
    // Each side over its rows: the first sample to its right and the last to its left; a row's two sides bound it. A sample
    // within a 10^-6th of a pixel of a side is on it, and out: the positions are whole, so the doubles err far less.
    for (u32 a = n - 1, b = 0; b < n; a = b++) {
      const GpuVert &p = v[a].fy < v[b].fy ? v[a] : v[b], &q = v[a].fy < v[b].fy ? v[b] : v[a];
      if (p.fy == q.fy) continue;
      const s32 e0 = std::max((p.fy * f - 128 + 255) >> 8, j0), e1 = std::min((q.fy * f - 128 + 255) >> 8, j1);
      const double dx = double(q.fx - p.fx) / double(q.fy - p.fy), x0 = (p.fx * f - 128) / 256.0 - dx * ((p.fy * f - 128) / 256.0);
      for (s32 j = e0; j < e1; ++j) {
        const double x = std::clamp(x0 + dx * j, -2.0, W + 2.0);
        const s32 right = static_cast<s32>(x + 1e-6 + 4.0) - 3, l = static_cast<s32>(x - 1e-6 + 4.0) - 4, left = x - 1e-6 + 4.0 == double(l + 4) ? l - 1 : l;
        if (right < lo_[j]) lo_[j] = right;
        if (left > hi_[j]) hi_[j] = left;
      }
    }
    for (s32 j = j0; j < j1; ++j) {
      const u32 r = static_cast<u32>(j) / side_;
      if (!((want_ >> r) & 1u) || full_[r] == ~0u) { j = static_cast<s32>((r + 1) * side_) - 1; continue; }
      const s32 i0 = std::max(lo_[j], 0), i1 = std::min(hi_[j], W - 1);
      if (i0 > i1) continue;
      u32* const row = &cov_[size_t(j) * kCols];
      for (u32 t = static_cast<u32>(i0) / side_, te = static_cast<u32>(i1) / side_; t <= te; ++t) {
        if ((full_[r] >> t) & 1u) continue;
        const u32 a = std::max<s32>(i0 - static_cast<s32>(t * side_), 0), b = std::min<s32>(i1 - static_cast<s32>(t * side_), side_ - 1);
        const u32 add = (~0u >> (31 - b)) & (~0u << a) & ~row[t];
        if (!add) continue;
        row[t] |= add; deep_[r][t] = std::max(deep_[r][t], zmax);
        left_[r][t] = static_cast<u16>(left_[r][t] - __builtin_popcount(add));
        if (!left_[r][t]) full_[r] |= 1u << t;
      }
    }
  }
  // Where a translucent polygon is to be drawn. False: everywhere, as it is.
  bool cut(const GpuVert* v, u32 n, Poly& out) const {
    s32 x0, y0, x1, y1; bounds(v, n, x0, y0, x1, y1);
    s32 zmin = v[0].z; for (u32 k = 1; k < n; ++k) zmin = std::min(zmin, v[k].z);
    double c[3]; const bool flat = plane(v, n, c);
    u32 seen[kRows] = {}, open[kRows] = {}; bool any = false;
    for (s32 y = y0; y < y1; ++y) for (s32 x = x0; x < x1; ++x) {
      if (!((full_[y] >> x) & 1u)) { seen[y] |= 1u << x; open[y] |= 1u << x; continue; }
      double z = zmin;
      if (flat) {   // the nearest it can be over the block: at a corner
        const double p = c[0] * (x * 8.0 + ((c[0] > 0) == wbuf_ ? 8.0 : 0.0)) + c[1] * (y * 8.0 + ((c[1] > 0) == wbuf_ ? 8.0 : 0.0)) + c[2];
        z = std::max(z, wbuf_ ? (p > 1e-12 ? wscale_ / p : 1e12) : p * 16777215.0);
      }
      // A depth-equal polygon is drawn up to 512 nearer (lean.vert); the rest is for the interpolation and the 24 bits.
      z = std::max(z - 513.0, 1.0);
      const double deep = std::max(deep_[y][x], 1);
      const bool hidden = wbuf_ ? wscale_ / z < wscale_ / deep - 2e-6 : z / 16777215.0 > deep / 16777215.0 + 2e-6;
      if (hidden) any = true; else seen[y] |= 1u << x;
    }
    bool less = any;
    for (s32 y = y0; y < y1 && !less; ++y) less = open[y] != seen[y];
    if (!less) return false;
    out.spared = 0;
    for (s32 y = y0; y < y1; ++y) out.spared += 2 * (x1 - x0) - __builtin_popcount(seen[y]) - __builtin_popcount(open[y]);
    rects(seen, out.seen); rects(open, out.open);
    return true;
  }

 private:
  static void bounds(const GpuVert* v, u32 n, s32& x0, s32& y0, s32& x1, s32& y1) {   // blocks, a pixel wider each way
    s32 a = v[0].fx, b = a, c = v[0].fy, d = c;
    for (u32 k = 1; k < n; ++k) { a = std::min(a, v[k].fx); b = std::max(b, v[k].fx); c = std::min(c, v[k].fy); d = std::max(d, v[k].fy); }
    x0 = std::clamp((a - 16) >> 7, 0, s32{kCols}); x1 = std::clamp(((b + 16) >> 7) + 1, 0, s32{kCols});
    y0 = std::clamp((c - 16) >> 7, 0, s32{kRows}); y1 = std::clamp(((d + 16) >> 7) + 1, 0, s32{kRows});
  }
  // Which way a convex polygon turns, 1 or -1; 0: not convex, no area, or its vertices' mean (the fan's centre) too near a side.
  static int convex(const GpuVert* v, u32 n) {
    if (n == 3) { const s64 c = s64{v[1].fx - v[0].fx} * (v[2].fy - v[0].fy) - s64{v[1].fy - v[0].fy} * (v[2].fx - v[0].fx); return c > 0 ? 1 : c < 0 ? -1 : 0; }
    int turn = 0; s64 mx = 0, my = 0;
    for (u32 i = 0; i < n; ++i) { mx += v[i].fx; my += v[i].fy; }
    for (u32 i = 0; i < n; ++i) {
      const GpuVert &p = v[i], &q = v[i + 1 == n ? 0 : i + 1];
      const s64 dx = q.fx - p.fx, dy = q.fy - p.fy;
      if (!dx && !dy) continue;
      // Every vertex on one side of every side: convex, and once round.
      for (u32 k = 0; k < n; ++k) { const s64 c = dx * (v[k].fy - p.fy) - dy * (v[k].fx - p.fx); if (c) { const int t = c > 0 ? 1 : -1; if (turn && t != turn) return 0; turn = t; } }
      if (n > 3) { const s64 c = dx * (my - s64{p.fy} * n) - dy * (mx - s64{p.fx} * n); if ((c < 0 ? -c : c) <= s64{n} * (std::abs(dx) + std::abs(dy))) return 0; }
    }
    return turn;
  }
  // The depth over the screen, in DS pixels, where all the vertices lie on one plane of it.
  bool plane(const GpuVert* v, u32 n, double (&c)[3]) const {
    auto d = [&](const GpuVert& q) { return wbuf_ ? wscale_ / std::max(double(q.z), 1.0) : q.z / 16777215.0; };
    const double x0 = v[0].fx / 16.0, y0 = v[0].fy / 16.0, d0 = d(v[0]);
    double best = 0; u32 bi = 0;
    for (u32 i = 1; i + 1 < n; ++i) { const double a = (v[i].fx / 16.0 - x0) * (v[i + 1].fy / 16.0 - y0) - (v[i].fy / 16.0 - y0) * (v[i + 1].fx / 16.0 - x0); if (std::abs(a) > std::abs(best)) { best = a; bi = i; } }
    if (std::abs(best) < 64.0) return false;
    const double ax = v[bi].fx / 16.0 - x0, ay = v[bi].fy / 16.0 - y0, bx = v[bi + 1].fx / 16.0 - x0, by = v[bi + 1].fy / 16.0 - y0, ad = d(v[bi]) - d0, bd = d(v[bi + 1]) - d0;
    c[0] = (ad * by - bd * ay) / best; c[1] = (ax * bd - bx * ad) / best; c[2] = d0 - c[0] * x0 - c[1] * y0;
    for (u32 i = 0; i < n; ++i) if (std::abs(c[0] * v[i].fx / 16.0 + c[1] * v[i].fy / 16.0 + c[2] - d(v[i])) > 5e-7) return false;
    return true;
  }
  static void rects(const u32 (&m)[kRows], std::vector<Rect>& out) {
    out.clear();
    for (u32 y = 0; y < kRows; ++y) {
      const size_t from = out.size();
      for (u32 x = 0; x < kCols;) {
        if (!((m[y] >> x) & 1u)) { ++x; continue; }
        u32 e = x; while (e < kCols && ((m[y] >> e) & 1u)) ++e;
        bool grown = false;
        for (size_t k = 0; k < from && !grown; ++k) if (out[k].y1 == y && out[k].x0 == x && out[k].x1 == e) { out[k].y1 = static_cast<u8>(y + 1); grown = true; }
        if (!grown) out.push_back({static_cast<u8>(x), static_cast<u8>(y), static_cast<u8>(e), static_cast<u8>(y + 1)});
        x = e;
      }
    }
  }
  u32 s2_ = 2, side_ = 8, want_ = 0, full_[kRows] = {};
  bool wbuf_ = false, ok_ = false;
  double wscale_ = 1.0;
  s32 deep_[kRows][kCols] = {};
  u16 left_[kRows][kCols] = {};
  s32 lo_[kRows * 32], hi_[kRows * 32];   // a polygon's span on each raster row
  std::vector<u32> cov_;   // a raster row of a block: its samples covered
};

} // namespace ds::gpu::vk
