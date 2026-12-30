// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// frame_bench ROM STATE FRAMES SCALE FILTER [DUMP]: a save state run at 60 frames a second with the GPU raster at
// SCALE and the real GpuPresent (the 3D merge included) into a 1920x1080 dma-heap tier shown by nobody, both screens
// 960x720 side by side: the whole GPU work of a frame on a TV, without a display to own. FILTER: 0 nearest, 1
// bilinear, 2 seams, 3 seams in linear light. Prints the frame times; DUMP takes the last buffer (XRGB words).
// The GPU's own time a frame: this process' drm-engine-* lines in /proc/PID/fdinfo. Device-only, not a test.
#include "core/cpu/jit/jit.h"
#include "core/gpu/gpu_raster.h"
#include "core/nds.h"
#include "core/state/state.h"
#include "core/cpu/timing_mode.h"
#include "frontend/sdl/dmaheap.h"
#include "frontend/sdl/gpu_present.h"
#include "frontend/sdl/video/presenter.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

using namespace ds;
using namespace ds::sdl;

namespace {
// A two-buffer tier over dma-heap buffers, presented by nobody: the last
// end_frame()'d buffer is what a panel would show.
class HeapOut final : public ScanoutOut {
public:
  HeapOut(int w, int h) : w_(w), h_(h) {
    for (Buf& b : buf_) {
      b.len = static_cast<size_t>(w) * h * 4;
      b.fd = dmaheap::alloc(b.len, [](int) { return true; }, "frame_bench");   // DS_DMA_HEAP picks the source
      if (b.fd < 0) continue;
      void* p = mmap(nullptr, b.len, PROT_READ | PROT_WRITE, MAP_SHARED, b.fd, 0);
      b.px = p == MAP_FAILED ? nullptr : static_cast<u32*>(p);
    }
  }
  ~HeapOut() override { for (Buf& b : buf_) { if (b.px) munmap(b.px, b.len); if (b.fd >= 0) ::close(b.fd); } }
  bool ok() const { return buf_[0].px && buf_[1].px; }
  bool reopen(SDL_Window*, int, int) override { return false; }
  void close() override {}
  int width() const override { return w_; }
  int height() const override { return h_; }
  int bufs() const override { return 2; }
  int current() const override { return cur_; }
  u32* begin_frame() override { cur_ = static_cast<int>(n_++ & 1); return buf_[cur_].px; }
  void end_frame() override { shown_ = cur_; cur_ = -1; }
  bool dmabuf_plane(int i, DmabufPlane& o) const override {
    if (i < 0 || i > 1 || buf_[i].fd < 0) return false;
    o.fd = buf_[i].fd; o.offset = 0; o.stride_bytes = static_cast<u32>(w_) * 4; o.width = static_cast<u32>(w_); o.height = static_cast<u32>(h_);
    o.fourcc = 0x34325258u;   // XR24
    return true;
  }
  // The shown buffer, read back through the cache.
  std::vector<u32> shown() const {
    const Buf& b = buf_[shown_ < 0 ? 0 : shown_];
    dma_buf_sync s{}; s.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ; ioctl(b.fd, DMA_BUF_IOCTL_SYNC, &s);
    std::vector<u32> v(b.px, b.px + b.len / 4);
    s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ; ioctl(b.fd, DMA_BUF_IOCTL_SYNC, &s);
    return v;
  }

private:
  struct Buf { int fd = -1; u32* px = nullptr; size_t len = 0; };
  Buf buf_[2];
  int w_, h_, cur_ = -1, shown_ = -1;
  u64 n_ = 0;
};

} // namespace

int main(int argc, char** argv) {
  if (argc < 6) { std::fprintf(stderr, "frame_bench ROM STATE FRAMES SCALE FILTER [DUMP]\n"); return 2; }
  const int frames = std::atoi(argv[3]);
  const u32 scale2 = std::clamp(static_cast<u32>(std::atof(argv[4]) * 2.0 + 0.25), 2u, 8u), filter = static_cast<u32>(std::atoi(argv[5]));
  ds::set_timing("exact");
  auto np = std::make_unique<NDS>(); NDS& nds = *np;
  std::string err;
  if (!nds.load_bios("", "", "", {}, &err)) { std::fprintf(stderr, "bios: %s\n", err.c_str()); return 1; }
  if (!nds.load_rom(argv[1])) { std::fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
  nds.reset();
  nds.gpu3d.renderer().set_aa(false, false);
  nds.setup_direct_boot();
  if (!ds::jit::attach(nds, true, true)) return 1;
  nds.gpu3d.renderer().set_gpu_scale2(scale2);
  std::string why;
  if (!nds.gpu3d.renderer().set_gpu(true, &why)) { std::fprintf(stderr, "gpu3d: %s\n", why.c_str()); return 1; }
  {
    std::vector<u8> b;
    if (FILE* f = std::fopen(argv[2], "rb")) { u8 t[65536]; for (size_t g; (g = std::fread(t, 1, sizeof t, f)) > 0;) b.insert(b.end(), t, t + g); std::fclose(f); }
    ds::state::Reader r(b.data(), b.size());
    if (b.empty() || !nds.load_state(r, err)) { std::fprintf(stderr, "state: %s\n", err.c_str()); return 1; }
  }
  // FB_CANVAS=1: at the size a sink that scales is given (Display::scale_canvas), the screens SCALE times the DS's.
  const bool canvas = std::getenv("FB_CANVAS") && std::atoi(std::getenv("FB_CANVAS"));
  const int vw = canvas ? static_cast<int>(scale2) * 128 : 960, vh = vw * 3 / 4, ow = vw * 2, oh = ow * 9 / 16;
  // FB_ROT=90|270: one over the other on a panel mounted on its side, at the canvas' size.
  const int rot = std::getenv("FB_ROT") ? std::atoi(std::getenv("FB_ROT")) : 0;
  const int lw = rot ? vw : ow, lh = rot ? vw * 16 / 9 : oh;
  // FB_LAYOUT=W,H,X0,Y0,W0,X1,Y1,W1: an output of W x H with the screens at those places and that wide (unturned).
  int fl[8] = {};
  const char* fe = std::getenv("FB_LAYOUT");
  const bool own = fe && std::sscanf(fe, "%d,%d,%d,%d,%d,%d,%d,%d", fl, fl + 1, fl + 2, fl + 3, fl + 4, fl + 5, fl + 6, fl + 7) == 8;
  HeapOut out(own ? fl[0] : rot ? lh : ow, own ? fl[1] : rot ? lw : oh);
  if (!out.ok()) { std::fprintf(stderr, "no dma-heap buffers\n"); return 1; }
  auto gp = GpuPresent::open(out, &why);
  if (!gp) { std::fprintf(stderr, "present: %s\n", why.c_str()); return 1; }
  const GpuPresent::View views[2] = {{0, {0, (oh - vh) / 2, vw, vh}, true, false}, {1, {vw, (oh - vh) / 2, vw, vh}, true, false}};
  const int top = (lh - 2 * vh) / 2;
  const GpuPresent::View tall[2] = {{0, {0, top, vw, vh}, true, false}, {1, {0, top + vh, vw, vh}, true, false}};
  // FB_ROWS=N: no more than N rows to a screen, as a screen filter's are drawn.
  const int most = std::getenv("FB_ROWS") ? std::atoi(std::getenv("FB_ROWS")) : 0;
  const auto rows = [most](int w) { return most ? std::min(most, w * 3 / 4) : w * 3 / 4; };
  const GpuPresent::View placed[2] = {{0, {fl[2], fl[3], fl[4], rows(fl[4])}, true, false}, {1, {fl[5], fl[6], fl[7], rows(fl[7])}, true, false}};
  // FB_PARTS=1: only the screens of FB_LAYOUT go to the panel, each at its own place (Display::split_views).
  if (own && std::getenv("FB_PARTS") && std::atoi(std::getenv("FB_PARTS"))) {
    const ScanoutOut::Part q[2] = {{fl[2], fl[3], fl[4], rows(fl[4]), 0, 0, fl[4], fl[4] * 3 / 4}, {fl[5], fl[6], fl[7], rows(fl[7]), 0, 0, fl[7], fl[7] * 3 / 4}};
    gp->set_parts(q, 2);
  }
  std::vector<double> ms;
  int merged = 0, gone = 0;
  using clk = std::chrono::steady_clock;
  const auto t0 = clk::now();
  auto last = t0;
  for (int i = 0; i < frames; ++i) {
    // FB_FREE=1: as fast as it goes, which keeps the GPU at its full clock (at the DS's pace it may drop, and a frame's time grow).
    static const bool pace = !std::getenv("FB_FREE");
    if (pace) std::this_thread::sleep_until(t0 + std::chrono::nanoseconds(static_cast<long long>(i * 1e9 / 59.8261)));
    nds.gpu.set_split3d_present(true);
    nds.run_frame();
    nds.spu.drain();
    Merge3D merge; bool resolve = false;
    for (int s = 0; s < 2; ++s) {
      gpu::Gpu::Split3DScreen sf; gpu::Layer3D l;
      if (!nds.gpu.split3d_screen(s, &sf)) continue;
      if (!nds.gpu3d.renderer().gpu_layer(sf.gen, &l)) { resolve |= sf.live; ++gone; continue; }
      Merge3D::Screen& m = merge.s[s];
      m.words = sf.words; m.coords = sf.coords; m.lines = sf.lines; m.scrolled = sf.scrolled; m.live = sf.live;
      m.view = l.view; m.scale2 = l.scale2; m.wait = l.wait; m.gen = l.gen; m.drawn = l.drawn; m.later = l.later; m.job = l.job; m.from = l.from;
      ++merged;
    }
    if (resolve) nds.gpu.resolve_split3d();
    const u32* fb[2] = {nds.gpu.framebuffer(0), nds.gpu.framebuffer(1)};
    gp->present(out, fb, own ? placed : rot ? tall : views, 2, own ? 0 : rot, own ? fl[0] : lw, own ? fl[1] : lh, 255, SDL_Rect{0, 0, 0, 0}, 256, nullptr, filter, merge.any() ? &merge : nullptr);
    const auto now = clk::now();
    if (i > 20) ms.push_back(std::chrono::duration<double, std::milli>(now - last).count());
    last = now;
  }
  const double total = std::chrono::duration<double>(clk::now() - t0).count();
  gp->flush(out);
  std::sort(ms.begin(), ms.end());
  if (!ms.empty()) std::printf("frames %d in %.2f s: %.1f fps; interval median %.2f p95 %.2f p99 %.2f max %.2f; merged screens %d, layer gone %d\n", frames, total, frames / total,
                               ms[ms.size() / 2], ms[ms.size() * 95 / 100], ms[ms.size() * 99 / 100], ms.back(), merged, gone);
  if (argc > 6) if (FILE* f = std::fopen(argv[6], "wb")) { const auto px = out.shown(); std::fwrite(px.data(), 4, px.size(), f); std::fclose(f); }
  return 0;
}
