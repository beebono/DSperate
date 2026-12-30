// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
// core/gpu/vk/lean_hide.h against every sample of random scenes: no block it leaves out holds a sample the raster
// would draw, and no block it calls covered holds one nothing opaque reaches.
#include "check.h"
#include "core/gpu/vk/lean_hide.h"
#include <cstring>
#include <random>
using namespace ds::gpu::vk;
using ds::u8; using ds::u16; using ds::u32; using ds::s32; using ds::s64; using ds::u64;
namespace {
struct Shape { GpuVert v[4]; u32 n; };
// The depth of a fan's plane at a sample strictly inside it; false outside or on a side.
bool at(const Shape& p, double x, double y, bool wbuf, double wscale, double& d) {
  auto dep = [&](const GpuVert& q) { return wbuf ? wscale / q.z : q.z / 16777215.0; };
  int turn = 0;
  for (u32 k = 0; k < p.n; ++k) {
    const GpuVert &a = p.v[k], &b = p.v[(k + 1) % p.n];
    const double c = (b.fx - a.fx) * (y - a.fy) - (b.fy - a.fy) * (x - a.fx);
    if (a.fx == b.fx && a.fy == b.fy) continue;
    if (c == 0) return false;
    const int t = c > 0 ? 1 : -1; if (turn && t != turn) return false; turn = t;
  }
  const GpuVert &a = p.v[0], &b = p.v[1], &c = p.v[2];
  const double den = double(b.fx - a.fx) * (c.fy - a.fy) - double(b.fy - a.fy) * (c.fx - a.fx);
  if (den == 0) return false;
  const double w1 = ((x - a.fx) * (c.fy - a.fy) - (y - a.fy) * (c.fx - a.fx)) / den, w2 = (double(b.fx - a.fx) * (y - a.fy) - double(b.fy - a.fy) * (x - a.fx)) / den;
  d = (1 - w1 - w2) * dep(a) + w1 * dep(b) + w2 * dep(c); return true;
}
} // namespace
int main() {
  std::mt19937 rng(20261226);
  auto pick = [&](s32 a, s32 b) { return std::uniform_int_distribution<s32>(a, b)(rng); };
  LeanHide h; LeanHide::Poly out;
  u64 cut = 0, wrong_seen = 0, wrong_open = 0, left = 0;
  for (u32 scene = 0; scene < 50; ++scene) {
    const u32 s2 = scene % 5 == 0 ? 3 : scene % 5 == 1 ? 4 : scene % 5 == 2 ? 8 : 6; const bool wbuf = scene & 1; const double wscale = wbuf ? pick(900, 200000) : 1;
    std::vector<Shape> op;
    // A sheet of quads and triangles that share their vertices, some of them missing, at depths of their own; and loose ones.
    const s32 cw = pick(200, 900), ch = pick(200, 900), nx = 4096 / cw + 2, ny = 3072 / ch + 2, base = pick(300000, 9000000);
    std::vector<GpuVert> grid(size_t(nx + 1) * (ny + 1));
    for (s32 y = 0; y <= ny; ++y) for (s32 x = 0; x <= nx; ++x) { GpuVert& g = grid[y * (nx + 1) + x]; g = {}; g.fx = x * cw + (x && x < nx ? pick(-60, 60) : 0); g.fy = y * ch + (y && y < ny ? pick(-60, 60) : 0); g.z = base + pick(-200000, 200000); }
    for (s32 y = 0; y < ny; ++y) for (s32 x = 0; x < nx; ++x) {
      if (pick(0, 9) == 0) continue;
      const GpuVert &a = grid[y * (nx + 1) + x], &b = grid[y * (nx + 1) + x + 1], &c = grid[(y + 1) * (nx + 1) + x + 1], &e = grid[(y + 1) * (nx + 1) + x];
      op.push_back({{a, b, c, {}}, 3}); op.push_back({{a, c, e, {}}, 3});
    }
    std::vector<Shape> tr;
    for (u32 k = 0; k < 6; ++k) {
      Shape q{}; q.n = 4; const s32 x0 = pick(-400, 2500), y0 = pick(-300, 2000), w = pick(700, 4200), t = pick(500, 3000), zc = base + pick(-700000, 1500000), sk = pick(-500, 500);
      const s32 px[4] = {x0, x0 + w, x0 + w + sk, x0 + sk}, py[4] = {y0, y0, y0 + t, y0 + t};
      const double d0 = wbuf ? wscale / std::max(zc, 1000) : zc / 16777215.0, gx = d0 * pick(-30, 30) / 100.0 / 4096, gy = d0 * pick(-30, 30) / 100.0 / 3072;
      for (u32 n = 0; n < 4; ++n) { q.v[n].fx = px[n]; q.v[n].fy = py[n]; const double d = d0 + gx * (px[n] - x0) + gy * (py[n] - y0); q.v[n].z = std::max(1, s32(wbuf ? wscale / d : d * 16777215.0)); }
      tr.push_back(q);
    }
    h.begin(s2, wbuf, float(wscale)); CHECK(h.ok());
    for (const Shape& q : tr) h.want(q.v, q.n);
    for (const Shape& q : op) h.opaque(q.v, q.n);
    // The scene's own depth buffer, a sample at a time.
    const u32 W = 128 * s2, H = 96 * s2; const double step = 32.0 / s2, none = wbuf ? 0.0 : 2.0;
    std::vector<double> zb(size_t(W) * H, none);
    auto over = [&](const Shape& q, auto&& f) {
      s32 x0 = 1 << 30, x1 = -x0, y0 = x0, y1 = -x0; for (u32 n = 0; n < q.n; ++n) { x0 = std::min(x0, q.v[n].fx); x1 = std::max(x1, q.v[n].fx); y0 = std::min(y0, q.v[n].fy); y1 = std::max(y1, q.v[n].fy); }
      for (s32 j = std::max(0, s32(y0 / step) - 1); j < std::min<s32>(H, s32(y1 / step) + 2); ++j) for (s32 i = std::max(0, s32(x0 / step) - 1); i < std::min<s32>(W, s32(x1 / step) + 2); ++i) { double d; if (at(q, (i + .5) * step, (j + .5) * step, wbuf, wscale, d)) f(size_t(j) * W + i, i, j, d); }
    };
    for (const Shape& q : op) over(q, [&](size_t p, s32, s32, double d) { if (wbuf ? d > zb[p] : d < zb[p]) zb[p] = d; });
    for (const Shape& q : tr) {
      if (!h.cut(q.v, q.n, out)) { ++left; continue; }
      ++cut;
      auto in = [&](const std::vector<LeanHide::Rect>& r, u32 x, u32 y) { u32 n = 0; for (const auto& c : r) n += x >= c.x0 && x < c.x1 && y >= c.y0 && y < c.y1; CHECK(n <= 1); return n != 0; };
      over(q, [&](size_t p, s32 i, s32 j, double d) {
        const u32 bx = i / (4 * s2), by = j / (4 * s2);
        if (zb[p] == none && !in(out.open, bx, by)) ++wrong_open;
        if ((wbuf ? d > zb[p] : d < zb[p]) && !in(out.seen, bx, by)) ++wrong_seen;
      });
    }
  }
  std::printf("lean_hide: %llu polygons cut, %llu whole\n", (unsigned long long)cut, (unsigned long long)left);
  CHECK(wrong_seen == 0); CHECK(wrong_open == 0); CHECK(cut > 100);
  std::puts("lean_hide tests passed");
  return 0;
}
