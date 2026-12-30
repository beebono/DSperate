// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "display_drm.h"
#include "dmaheap.h"
#include "drm_uapi.h"
#include "frontend/video/select.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace ds::sdl {

namespace {

// Every DrmOut on the same DRM fd, so completions can be routed by owner.
std::vector<DrmOut*> g_outs;

constexpr u32 FMT_XRGB8888 = 0x34325258;   // 'XR24'; the core writes 0xAARRGGBB and we are opaque

// The union member is gated on SDL_VIDEO_DRIVER_KMSDRM from our headers, not
// the runtime library, so fall back to the byte view: SDL's ABI layout is
// (int dev_index; int drm_fd; struct gbm_device*).
int sdl_drm_fd(SDL_Window* win) {
  SDL_SysWMinfo wm;
  SDL_VERSION(&wm.version);
  if (!SDL_GetWindowWMInfo(win, &wm)) { std::fprintf(stderr, "drm: SDL_GetWindowWMInfo: %s\n", SDL_GetError()); return -1; }
  if (wm.subsystem != SDL_SYSWM_KMSDRM) { std::fprintf(stderr, "drm: not a KMSDRM window\n"); return -1; }
#if defined(SDL_VIDEO_DRIVER_KMSDRM)
  return wm.info.kmsdrm.drm_fd;
#else
  int ints[2] = {0, -1};
  std::memcpy(ints, wm.info.dummy, sizeof ints);
  return ints[1];
#endif
}

} // namespace

bool DrmOut::alloc_buf(Buf& b) {
  // The import is the probe: a heap the display controller can't scan
  // (system memory without an IOMMU) fails ADDFB2, and dmaheap tries the next.
  const size_t bytes = static_cast<size_t>(w_) * h_ * 4;
  b.fd = dmaheap::alloc(bytes, [&](int fd) {
    drmu::prime_handle ph = {};
    ph.fd = fd;
    if (ioctl(fd_, drmu::IOCTL_PRIME_FD_TO_HANDLE, &ph) < 0) { std::perror("drm: PRIME_FD_TO_HANDLE"); return false; }
    drmu::mode_fb_cmd2 f = {};
    f.width = static_cast<u32>(w_);
    f.height = static_cast<u32>(h_);
    f.pixel_format = FMT_XRGB8888;
    f.handles[0] = ph.handle;
    f.pitches[0] = static_cast<u32>(w_) * 4;
    if (ioctl(fd_, drmu::IOCTL_MODE_ADDFB2, &f) < 0) {
      std::perror("drm: ADDFB2");
      drmu::gem_close gc = {}; gc.handle = ph.handle; ioctl(fd_, drmu::IOCTL_GEM_CLOSE, &gc);
      return false;
    }
    b.handle = ph.handle;
    b.fb = f.fb_id;
    return true;
  }, "drm");
  if (b.fd < 0) return false;
  b.bytes = bytes;
  void* m = mmap(nullptr, b.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, b.fd, 0);
  if (m == MAP_FAILED) { std::perror("drm: mmap"); return false; }
  b.px = static_cast<u32*>(m);
  std::memset(b.px, 0, b.bytes);
  return true;
}

void DrmOut::drop_buf(Buf& b) {
  if (b.fb) { unsigned int id = b.fb; ioctl(fd_, drmu::IOCTL_MODE_RMFB, &id); }
  if (b.handle) { drmu::gem_close gc = {}; gc.handle = b.handle; ioctl(fd_, drmu::IOCTL_GEM_CLOSE, &gc); }
  if (b.px) munmap(b.px, b.bytes);
  if (b.fd >= 0) ::close(b.fd);
  b = Buf{};
}

bool DrmOut::open(SDL_Window* win, int w, int h, int display_index, bool* turned) {
  if (turned) *turned = false;
  fd_ = sdl_drm_fd(win);
  if (fd_ < 0) return false;
  display_ = display_index;
  w_ = w; h_ = h;

  drmu::mode_card_res res = {};
  if (ioctl(fd_, drmu::IOCTL_MODE_GETRESOURCES, &res) < 0) { std::perror("drm: GETRESOURCES"); return false; }
  std::vector<u32> conns(res.count_connectors), crtcs(res.count_crtcs), encs(res.count_encoders);
  res.connector_id_ptr = reinterpret_cast<uint64_t>(conns.data());
  res.crtc_id_ptr = reinterpret_cast<uint64_t>(crtcs.data());
  res.encoder_id_ptr = reinterpret_cast<uint64_t>(encs.data());
  res.count_fbs = 0; res.fb_id_ptr = 0;
  if (ioctl(fd_, drmu::IOCTL_MODE_GETRESOURCES, &res) < 0) { std::perror("drm: GETRESOURCES"); return false; }

  drmu::mode_modeinfo mode = {};
  bool found = false;
  int seen = 0;
  for (u32 c : conns) {
#if DSPERATE_PI4
    // With no room for modes this asks the driver to probe, and HDMI then reads the EDID again and rebuilds the audio
    // description under an open stream (sound lost now and then on a Pi): one mode's room takes the list it has.
    drmu::mode_modeinfo one = {};
#endif
    drmu::mode_get_connector gc = {};
    gc.connector_id = c;
#if DSPERATE_PI4
    gc.modes_ptr = reinterpret_cast<uint64_t>(&one); gc.count_modes = 1;
#endif
    if (ioctl(fd_, drmu::IOCTL_MODE_GETCONNECTOR, &gc) < 0) continue;
#if DSPERATE_PI4
    if (gc.count_modes == 0) {
      gc = {}; gc.connector_id = c;
      if (ioctl(fd_, drmu::IOCTL_MODE_GETCONNECTOR, &gc) < 0) continue;
    }
#endif
    std::vector<drmu::mode_modeinfo> modes(gc.count_modes);
    std::vector<u32> cencs(gc.count_encoders);
    gc.modes_ptr = reinterpret_cast<uint64_t>(modes.data());
    gc.encoders_ptr = reinterpret_cast<uint64_t>(cencs.data());
    gc.count_props = 0; gc.props_ptr = 0; gc.prop_values_ptr = 0;
    if (ioctl(fd_, drmu::IOCTL_MODE_GETCONNECTOR, &gc) < 0) continue;
    if (gc.connection != drmu::CONNECTOR_CONNECTED || gc.count_modes == 0) continue;
    if (seen++ != display_index) continue;

    conn_ = c;
    // A page flip's framebuffer must cover the CRTC, so only a mode matching
    // the window's exact size works -- no windowed (sub-panel) use here.
    // Or the panel's own shape under an SDL that reports it turned (frontend::pick_kms_mode).
    {
      std::vector<frontend::ModeSize> sizes;
      for (const drmu::mode_modeinfo& m : modes) sizes.push_back({m.hdisplay, m.vdisplay});
      bool t = false;
      const int pick = frontend::pick_kms_mode(sizes, w, h, turned ? &t : nullptr);
      if (pick >= 0) { mode = modes[static_cast<size_t>(pick)]; found = true; }
      if (t) { *turned = true; std::swap(w_, h_); }
    }
    if (!found) {
      std::fprintf(stderr, "drm: display %d has no %dx%d mode (panel is %ux%u); scanout needs a fullscreen window\n",
                   display_index, w, h, modes[0].hdisplay, modes[0].vdisplay);
      return false;
    }
    drmu::mode_get_encoder ge = {};
    ge.encoder_id = gc.encoder_id ? gc.encoder_id : (gc.count_encoders ? cencs[0] : 0);
    if (ge.encoder_id && ioctl(fd_, drmu::IOCTL_MODE_GETENCODER, &ge) == 0 && ge.crtc_id) crtc_ = ge.crtc_id;
    if (!crtc_ && !crtcs.empty()) crtc_ = crtcs[display_index < static_cast<int>(crtcs.size()) ? display_index : 0];
    break;
  }
  if (!conn_ || !crtc_) { std::fprintf(stderr, "drm: no connector/crtc for display %d\n", display_index); return false; }

  for (int i = 0; i < nbufs_; ++i)
    if (!alloc_buf(bufs_[i])) { close(); return false; }

  // A modeset, not a flip: SDL's KMSDRM only modesets on its first GL swap,
  // which never happens in scanline mode.
  drmu::mode_crtc sc = {};
  sc.crtc_id = crtc_;
  sc.fb_id = bufs_[0].fb;
  sc.mode = mode;
  sc.mode_valid = 1;
  sc.set_connectors_ptr = reinterpret_cast<uint64_t>(&conn_);
  sc.count_connectors = 1;
  if (ioctl(fd_, drmu::IOCTL_MODE_SETCRTC, &sc) < 0) { std::perror("drm: SETCRTC"); close(); return false; }
  bufs_[0].busy = true;
  on_screen_ = 0;
#if DSPERATE_PI4
  panel_w_ = w_; panel_h_ = h_;
  if (const char* e = std::getenv("DS_KMS_SCALE"); e && std::atoi(e) == 0) scales_ = false;
#endif
  pending_ = -1;
  queued_ = -1;
  dead_ = false;
  g_outs.push_back(this);
  std::fprintf(stderr, "drm: display %d on connector %u crtc %u, %dx%d@%u\n",
               display_index, conn_, crtc_, w_, h_, mode.vrefresh);
#if DSPERATE_PI4
  parts_on_ = 0;
  u32 bit = 0;
  for (size_t i = 0; i < crtcs.size(); ++i) if (crtcs[i] == crtc_) bit = 1u << i;
  static const bool parts_env = [] { const char* e = std::getenv("DS_KMS_PARTS"); return !e || std::atoi(e) != 0; }();
  parts_ok_ = parts_env && scales_ && !parts_refused_ && find_planes(bit);
#endif
  return true;
}

#if DSPERATE_PI4
bool DrmOut::find_planes(u32 crtc_bit) {
  for (Plane& p : plane_) p = Plane{};
  for (const uint64_t c : {drmu::CLIENT_CAP_UNIVERSAL_PLANES, drmu::CLIENT_CAP_ATOMIC}) {
    drmu::set_client_cap cap = {c, 1};
    if (ioctl(fd_, drmu::IOCTL_SET_CLIENT_CAP, &cap) < 0) return false;
  }
  u32 ids[64];
  drmu::mode_get_plane_res pr = {};
  pr.plane_id_ptr = reinterpret_cast<uint64_t>(ids); pr.count_planes = 64;
  if (ioctl(fd_, drmu::IOCTL_MODE_GETPLANERESOURCES, &pr) < 0) return false;
  for (u32 i = 0; i < std::min<u32>(pr.count_planes, 64); ++i) {
    u32 fmts[128];
    drmu::mode_get_plane gp = {};
    gp.plane_id = ids[i];
    gp.format_type_ptr = reinterpret_cast<uint64_t>(fmts); gp.count_format_types = 128;
    if (ioctl(fd_, drmu::IOCTL_MODE_GETPLANE, &gp) < 0 || !(gp.possible_crtcs & crtc_bit)) continue;
    const bool primary = gp.crtc_id == crtc_ && gp.fb_id == bufs_[0].fb;
    if (!primary && (gp.crtc_id || gp.fb_id || plane_[1].id)) continue;
    if (std::find(fmts, fmts + std::min<u32>(gp.count_format_types, 128), FMT_XRGB8888) == fmts + std::min<u32>(gp.count_format_types, 128)) continue;
    u32 props[64]; uint64_t vals[64];
    drmu::mode_obj_get_properties op = {};
    op.props_ptr = reinterpret_cast<uint64_t>(props); op.prop_values_ptr = reinterpret_cast<uint64_t>(vals);
    op.count_props = 64; op.obj_id = ids[i]; op.obj_type = drmu::OBJECT_PLANE;
    if (ioctl(fd_, drmu::IOCTL_MODE_OBJ_GETPROPERTIES, &op) < 0) continue;
    Plane p;
    p.id = ids[i];
    bool overlay = false;
    for (u32 k = 0; k < std::min<u32>(op.count_props, 64); ++k) {
      drmu::mode_get_property g = {};
      g.prop_id = props[k];
      if (ioctl(fd_, drmu::IOCTL_MODE_GETPROPERTY, &g) < 0) continue;
      static const char* const src[4] = {"SRC_X", "SRC_Y", "SRC_W", "SRC_H"};
      static const char* const dst[4] = {"CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
      if (!std::strcmp(g.name, "FB_ID")) p.fb = props[k];
      else if (!std::strcmp(g.name, "CRTC_ID")) p.crtc = props[k];
      else if (!std::strcmp(g.name, "type")) overlay = vals[k] == 0;
      for (int n = 0; n < 4; ++n) {
        if (!std::strcmp(g.name, src[n])) p.src[n] = props[k];
        if (!std::strcmp(g.name, dst[n])) p.dst[n] = props[k];
      }
    }
    bool all = p.fb && p.crtc;
    for (int n = 0; n < 4; ++n) all = all && p.src[n] && p.dst[n];
    if (all && (primary || overlay)) plane_[primary ? 0 : 1] = p;
  }
  return plane_[0].id && plane_[1].id;
}

void DrmOut::set_parts(const Part* p, int n) {
  if (cur_ < 0) return;
  bufs_[cur_].parts = std::min(n, PARTS);
  for (int k = 0; k < bufs_[cur_].parts; ++k) bufs_[cur_].part[k] = p[k];
}

bool DrmOut::commit(int i) {
  const Buf& b = bufs_[i];
  const int n = std::max(b.parts, 1);
  const Part whole{0, 0, w_, h_, 0, 0, panel_w_, panel_h_};
  u32 objs[PARTS], counts[PARTS], props[PARTS * 10];
  uint64_t vals[PARTS * 10];
  u32 at = 0;
  for (int k = 0; k < PARTS; ++k) {
    const Plane& pl = plane_[k];
    const bool on = k < n;
    const Part& q = b.parts ? b.part[k] : whole;
    objs[k] = pl.id; counts[k] = 10;
    const auto put = [&](u32 id, uint64_t v) { props[at] = id; vals[at++] = v; };
    put(pl.fb, on ? b.fb : 0); put(pl.crtc, on ? crtc_ : 0);
    const int src[4] = {q.sx, q.sy, q.sw, q.sh}, dst[4] = {q.dx, q.dy, q.dw, q.dh};
    for (int c = 0; c < 4; ++c) put(pl.src[c], on ? static_cast<uint64_t>(src[c]) << 16 : 0);
    for (int c = 0; c < 4; ++c) put(pl.dst[c], on ? static_cast<uint64_t>(static_cast<int64_t>(dst[c])) : 0);
  }
  drmu::mode_atomic a = {};
  a.flags = drmu::PAGE_FLIP_EVENT | drmu::ATOMIC_NONBLOCK;
  a.count_objs = PARTS;
  a.objs_ptr = reinterpret_cast<uint64_t>(objs); a.count_props_ptr = reinterpret_cast<uint64_t>(counts);
  a.props_ptr = reinterpret_cast<uint64_t>(props); a.prop_values_ptr = reinterpret_cast<uint64_t>(vals);
  a.user_data = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this));
  if (ioctl(fd_, drmu::IOCTL_MODE_ATOMIC, &a) < 0) { if (!parts_refused_) std::perror("drm: atomic commit"); return false; }
  if ((parts_on_ != 0) != (b.parts != 0) && !parts_said_ && b.parts) {
    parts_said_ = true;
    std::fprintf(stderr, "drm: each screen scaled to its place by the display controller (%dx%d -> %dx%d, %dx%d -> %dx%d)\n", b.part[0].sw, b.part[0].sh, b.part[0].dw, b.part[0].dh,
                 b.part[1].sw, b.part[1].sh, b.part[1].dw, b.part[1].dh);
  }
  parts_on_ = b.parts;
  return true;
}

bool DrmOut::reopen(SDL_Window* win, int w, int h) {
  const int d = display_, pw = panel_w_, ph = panel_h_;
  close();
  if (!open(win, pw > 0 ? pw : w, ph > 0 ? ph : h, d)) return false;
  if ((w == w_ && h == h_) || !scales_) return true;
  if (scale_from(w, h)) {
    std::fprintf(stderr, "drm: %dx%d scaled to %dx%d by the display controller\n", w_, h_, panel_w_, panel_h_);
    return true;
  }
  std::fprintf(stderr, "drm: the display controller does not scale %dx%d to the panel; drawing at its size\n", w, h);
  if (w > pw || h > ph) down_ = false; else scales_ = false;
  close();
  return open(win, pw > 0 ? pw : w, ph > 0 ? ph : h, d);
}

// The mode was set with a buffer that covers it, as SETCRTC asks. SETPLANE then puts a smaller one over the whole
// panel; the page flips after it change the buffer alone, on an atomic driver, and the plane goes on scaling.
bool DrmOut::scale_from(int w, int h) {
  drmu::set_client_cap cap = {drmu::CLIENT_CAP_UNIVERSAL_PLANES, 1};
  if (ioctl(fd_, drmu::IOCTL_SET_CLIENT_CAP, &cap) < 0) { std::perror("drm: universal planes"); return false; }
  u32 ids[64];
  drmu::mode_get_plane_res pr = {};
  pr.plane_id_ptr = reinterpret_cast<uint64_t>(ids); pr.count_planes = 64;
  if (ioctl(fd_, drmu::IOCTL_MODE_GETPLANERESOURCES, &pr) < 0) { std::perror("drm: GETPLANERESOURCES"); return false; }
  u32 plane = 0;   // the primary: the one the modeset put our buffer on
  for (u32 i = 0; i < std::min<u32>(pr.count_planes, 64) && !plane; ++i) {
    drmu::mode_get_plane gp = {};
    gp.plane_id = ids[i];
    if (ioctl(fd_, drmu::IOCTL_MODE_GETPLANE, &gp) == 0 && gp.crtc_id == crtc_ && gp.fb_id == bufs_[0].fb) plane = ids[i];
  }
  if (!plane) { std::fprintf(stderr, "drm: no primary plane on crtc %u\n", crtc_); return false; }
  Buf full[BUFS];
  for (int i = 0; i < BUFS; ++i) std::swap(full[i], bufs_[i]);
  w_ = w; h_ = h;
  bool ok = true;
  for (int i = 0; i < nbufs_ && ok; ++i) ok = alloc_buf(bufs_[i]);
  if (ok) {
    drmu::mode_set_plane sp = {};
    sp.plane_id = plane; sp.crtc_id = crtc_; sp.fb_id = bufs_[0].fb;
    sp.crtc_w = static_cast<u32>(panel_w_); sp.crtc_h = static_cast<u32>(panel_h_);
    sp.src_w = static_cast<u32>(w_) << 16; sp.src_h = static_cast<u32>(h_) << 16;
    ok = ioctl(fd_, drmu::IOCTL_MODE_SETPLANE, &sp) == 0;
    if (!ok) std::perror("drm: SETPLANE");
  }
  if (ok) bufs_[0].busy = true;
  for (Buf& b : full) drop_buf(b);
  return ok;
}

#endif
void DrmOut::close() {
  if (fd_ >= 0) {
    // Let an outstanding flip retire before its buffer is unmapped.
    while (pending_ >= 0 && !dead_)
      if (!pump(fd_, true)) break;
    for (Buf& b : bufs_) drop_buf(b);
  }
  g_outs.erase(std::remove(g_outs.begin(), g_outs.end(), this), g_outs.end());
  fd_ = -1; crtc_ = 0; conn_ = 0;
  cur_ = on_screen_ = pending_ = queued_ = -1;
#if DSPERATE_PI4
  w_ = h_ = panel_w_ = panel_h_ = 0;
#else
  w_ = h_ = 0;
#endif
  dead_ = false;
}

void DrmOut::retire() {
  if (pending_ < 0) return;
  if (on_screen_ >= 0) bufs_[on_screen_].busy = false;
  on_screen_ = pending_;
  pending_ = -1;
  if (queued_ >= 0) { const int q = queued_; queued_ = -1; if (!flip(q)) dead_ = true; }
}

#if DSPERATE_PI4
// The planes back to one, by the calls of before atomic; a page flip follows.
bool DrmOut::whole_again(int i) {
  drmu::mode_set_plane off = {};
  off.plane_id = plane_[1].id;
  drmu::mode_set_plane sp = {};
  sp.plane_id = plane_[0].id; sp.crtc_id = crtc_; sp.fb_id = bufs_[i].fb;
  sp.crtc_w = static_cast<u32>(panel_w_); sp.crtc_h = static_cast<u32>(panel_h_);
  sp.src_w = static_cast<u32>(w_) << 16; sp.src_h = static_cast<u32>(h_) << 16;
  if (ioctl(fd_, drmu::IOCTL_MODE_SETPLANE, &off) < 0 || ioctl(fd_, drmu::IOCTL_MODE_SETPLANE, &sp) < 0) { std::perror("drm: SETPLANE"); return false; }
  parts_on_ = 0;
  return true;
}

#endif
bool DrmOut::flip(int i) {
#if DSPERATE_PI4
  parts_flip_ = false;
  if (bufs_[i].parts || parts_on_) {
    parts_flip_ = commit(i);
    if (!parts_flip_) {
      if (bufs_[i].parts) {
        // Refused (the display controller's room for two scaled planes): this frame is not shown, the next are whole.
        if (!parts_refused_) std::fprintf(stderr, "drm: the screens go to the panel as one picture\n");
        parts_ok_ = false; parts_refused_ = true;
        bufs_[i].busy = false;
        return true;
      }
      if (!whole_again(i)) { bufs_[i].busy = false; return false; }
    }
  }
  if (!bufs_[i].parts && !parts_flip_) {
    drmu::mode_crtc_page_flip pf = {};
    pf.crtc_id = crtc_;
    pf.fb_id = bufs_[i].fb;
    pf.flags = drmu::PAGE_FLIP_EVENT;
    pf.user_data = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this));
    if (ioctl(fd_, drmu::IOCTL_MODE_PAGE_FLIP, &pf) < 0) { std::perror("drm: PAGE_FLIP"); bufs_[i].busy = false; return false; }
  }
#else
  drmu::mode_crtc_page_flip pf = {};
  pf.crtc_id = crtc_;
  pf.fb_id = bufs_[i].fb;
  pf.flags = drmu::PAGE_FLIP_EVENT;
  pf.user_data = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this));
  if (ioctl(fd_, drmu::IOCTL_MODE_PAGE_FLIP, &pf) < 0) { std::perror("drm: PAGE_FLIP"); bufs_[i].busy = false; return false; }
#endif
  pending_ = i;
  // The flip is applied by a kernel worker queued on this core. Under a real-time thread that keeps the core
  // for the whole frame (a title over budget) it does not run before the next vblank, and every flip then
  // takes two refreshes: 30 fps for a frame of 17-33 ms. One yield as a normal task lets it write the flip now.
  static const bool no_yield = std::getenv("DS_DRM_FLIP_YIELD") && std::atoi(std::getenv("DS_DRM_FLIP_YIELD")) == 0;
  int pol = 0; sched_param sp{};
  if (!no_yield && pthread_getschedparam(pthread_self(), &pol, &sp) == 0 && (pol == SCHED_RR || pol == SCHED_FIFO)) {
    sched_param z{};
    if (pthread_setschedparam(pthread_self(), SCHED_OTHER, &z) == 0) { sched_yield(); pthread_setschedparam(pthread_self(), pol, &sp); }
  }
  return true;
}

// Each flip-complete event carries its submitting DrmOut as user_data.
bool DrmOut::pump(int fd, bool block) {
  pollfd p = {fd, POLLIN, 0};
  const int r = poll(&p, 1, block ? 1000 : 0);
  if (r < 0) return errno == EINTR;
  if (r == 0) {
    if (!block) return true;
    std::fprintf(stderr, "drm: no flip completion in 1s\n");
    return false;
  }
  alignas(8) char buf[512];
  const ssize_t n = read(fd, buf, sizeof buf);
  if (n <= 0) return true;
  for (ssize_t off = 0; off + static_cast<ssize_t>(sizeof(drmu::event)) <= n;) {
    drmu::event e;
    std::memcpy(&e, buf + off, sizeof e);
    if (e.length < sizeof(drmu::event) || off + static_cast<ssize_t>(e.length) > n) break;
    if (e.type == drmu::EVENT_FLIP_COMPLETE && e.length >= sizeof(drmu::event_vblank)) {
      drmu::event_vblank v;
      std::memcpy(&v, buf + off, sizeof v);
      for (DrmOut* o : g_outs)
        if (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(o)) == v.user_data) { o->retire(); break; }
    }
    off += static_cast<ssize_t>(e.length);
  }
  return true;
}

bool DrmOut::dmabuf_plane(int buf, DmabufPlane& out) const {
  if (buf < 0 || buf >= nbufs_ || bufs_[buf].fd < 0) return false;
  out.fd = bufs_[buf].fd; out.offset = 0; out.stride_bytes = static_cast<u32>(w_) * 4;
  out.width = static_cast<u32>(w_); out.height = static_cast<u32>(h_); out.fourcc = FMT_XRGB8888;
  return true;
}

u32* DrmOut::begin_frame() {
  if (dead_ || fd_ < 0) return nullptr;
  pump(fd_, false);
  for (;;) {
    for (int i = 0; i < nbufs_; ++i)
      if (!bufs_[i].busy) {
        cur_ = i;
#if DSPERATE_PI4
        bufs_[i].parts = 0;
#endif
        if (!gpu_writes_) dmaheap::sync_begin_write(bufs_[i].fd);
        return bufs_[i].px;
      }
    // All three taken: this wait is the vsync.
    if (pending_ < 0) { std::fprintf(stderr, "drm: no free buffer\n"); dead_ = true; return nullptr; }
    if (!pump(fd_, true) || dead_) { dead_ = true; return nullptr; }
  }
}

void DrmOut::end_frame() {
  if (dead_ || cur_ < 0) return;
  const int i = cur_;
  cur_ = -1;
  if (!gpu_writes_) dmaheap::sync_end_write(bufs_[i].fd);
  bufs_[i].busy = true;
  if (pending_ >= 0) { queued_ = i; return; }   // one flip per CRTC at a time; retire() issues this one
  if (!flip(i)) dead_ = true;
}

// A queued flip only issues when the pending one retires, which is only
// noticed from begin_frame(); wait it out here so a one-off present isn't
// left stranded with no next frame to notice the retire.
void DrmOut::flush() {
  while (queued_ >= 0 && pending_ >= 0 && !dead_)
    if (!pump(fd_, true)) { dead_ = true; return; }
}

} // namespace ds::sdl
