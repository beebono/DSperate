// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// Direct KMS scanout: the KMSDRM counterpart of the Wayland dmabuf tier.
// SDL2's KMSDRM backend has no window framebuffer -- every SDL presentation
// path there secretly routes through a hidden GLES renderer and a blocking
// eglSwapBuffers. Instead we write scanline frames straight into CMA
// dma-heap buffers, import them as DRM framebuffers, and page-flip onto the
// CRTC directly (SDL keeps the window/input/DRM master; we borrow its fd via
// SDL_SysWMinfo). No libdrm/kernel DRM headers needed: ioctls go through
// drm_uapi.h. open() fails cleanly if unsupported, and Display falls back to
// SDL's window surface.
#pragma once

#include "core/types.h"
#include "scanout.h"

#if DSPERATE_PI4
#include <atomic>
#endif
#include <cstddef>

namespace ds::sdl {

class DrmOut : public ScanoutOut {
public:
  // One on screen, one flip pending (only one outstanding per CRTC), one
  // queued behind it. begin_frame() blocks only when all three are taken.
  static constexpr int BUFS = 4;   // array size; nbufs_ is the count in use (default 3, 4 under GPU present)
  static constexpr int DEFAULT_BUFS = 3;

  // False if any precondition is missing (wrong video driver, no usable
  // connector, window size doesn't match a panel mode, allocation failed).
  // `display_index` is SDL's: KMSDRM enumerates one display per connected
  // connector in DRM resource order.
  // `turned`: where no mode is w x h but one is h x w (an SDL that reports the panel turned), open at h x w and
  // set it; width() and height() are then the panel's. Null: only an exact mode.
  bool open(SDL_Window* win, int w, int h, int display_index, bool* turned = nullptr);

#if DSPERATE_PI4
  // w x h: the panel's size, or (scales()) any other: buffers of that size on the CRTC's primary plane, scaled to the
  // panel by the display controller. Where it refuses, back at the panel's size with scales() false.
  bool reopen(SDL_Window* win, int w, int h) override;
  bool scales() const override { return scales_; }
  bool scales_down() const override { return scales_ && down_; }
#else
  bool reopen(SDL_Window* win, int w, int h) override { const int d = display_; close(); return open(win, w, h, d); }
#endif
  void close() override;

#if DSPERATE_PI4
  bool takes_parts() const override { return parts_ok_; }
  void set_parts(const Part* p, int n) override;

#endif
  int width() const override { return w_; }
  int height() const override { return h_; }
  int bufs() const override { return nbufs_; }
  void set_bufs(int n) { nbufs_ = n < 2 ? 2 : n > BUFS ? BUFS : n; }
  int current() const override { return cur_; }

  // Waits for a flip to retire only when no buffer is free; taken here
  // rather than end_frame() so the wait overlaps emulation, not the present.
  u32* begin_frame() override;
  bool dmabuf_plane(int buf, DmabufPlane& out) const override;
  void set_gpu_writes(bool on) override { gpu_writes_ = on; }
  void end_frame() override;      // flip now, or queue behind the pending flip; does not wait
  void flush() override;          // wait until no flip is queued behind a pending one

private:
  struct Buf {
    int fd = -1;                  // dma-heap buffer
    u32* px = nullptr;
    size_t bytes = 0;
    u32 handle = 0;               // GEM handle from the PRIME import
    u32 fb = 0;                   // DRM framebuffer id
    bool busy = false;            // on screen, flip pending, or queued
#if DSPERATE_PI4
    Part part[PARTS] = {};
    int parts = 0;                // 0: the whole buffer over the panel
#endif
  };
  bool flip(int i);               // issue the page flip for bufs_[i]; false = driver error
  bool alloc_buf(Buf& b);
#if DSPERATE_PI4
  bool scale_from(int w, int h);  // buffers of w x h on the primary plane, over the whole panel
#endif
  void drop_buf(Buf& b);
#if DSPERATE_PI4
  // Two planes of the CRTC changed as one (an atomic commit), each with a part of the buffer.
  struct Plane { u32 id = 0, fb = 0, crtc = 0, src[4] = {}, dst[4] = {}; };   // property ids
  bool find_planes(u32 crtc_bit); // plane_[0] the primary, [1] a free overlay; false: no parts
  bool commit(int i);             // flip() with parts, and the first flips without after one with
#endif
  // Reads events on the shared DRM fd and routes each to its owning DrmOut
  // (a dual-window layout has one instance per panel). `block` waits for one.
  static bool pump(int fd, bool block);
  void retire();                  // our flip completed

  int fd_ = -1;                   // SDL's DRM fd; not ours to close
  u32 crtc_ = 0, conn_ = 0;
  int display_ = 0;
#if DSPERATE_PI4
  int w_ = 0, h_ = 0;             // the buffers'
  int panel_w_ = 0, panel_h_ = 0;
  bool scales_ = true;            // DS_KMS_SCALE=0, or a plane that does not scale: false
  bool down_ = true;              // until the plane refuses a size larger than the panel
#else
  int w_ = 0, h_ = 0;
#endif
  Buf bufs_[BUFS];
  int nbufs_ = DEFAULT_BUFS;
#if DSPERATE_PI4
  Plane plane_[PARTS];
  std::atomic<bool> parts_ok_{false};         // DS_KMS_PARTS=0, no atomic driver, no plane to spare or a commit refused: false
  bool whole_again(int i);
  bool parts_refused_ = false, parts_said_ = false, parts_flip_ = false;
  int parts_on_ = 0;              // how the last commit left the planes: 0 the whole buffer on the primary
#endif
  bool gpu_writes_ = false;
  int cur_ = -1;                  // buffer handed out by begin_frame()
  int on_screen_ = -1;            // buffer the CRTC is scanning out
  int pending_ = -1;              // buffer whose flip has not completed
  int queued_ = -1;               // buffer drawn while a flip was pending; flipped on its retire
  bool dead_ = false;             // driver error; stop submitting
};

} // namespace ds::sdl
