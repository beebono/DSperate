// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// Interface the scanline path presents through when not writing into SDL's
// window surface (DmabufOut/display_wl.h, DrmOut/display_drm.h): both hand
// out a dma-heap buffer per frame and present it without a copy.
// begin_frame() blocks (buffer release / previous flip); end_frame() does not
// -- so display pacing is felt before emulation, where the loop has slack.
#pragma once

#include "core/types.h"

struct SDL_Window;

namespace ds::sdl {

class ScanoutOut {
public:
  virtual ~ScanoutOut() = default;

  // Re-establish at a new size after a configure/mode change. False: object
  // stays closed and the caller drops the tier.
  virtual bool reopen(SDL_Window* win, int w, int h) = 0;
  virtual void close() = 0;

#if DSPERATE_PI4
  // True where reopen() may be given a size other than the panel's, which the display controller then scales to the
  // panel as it scans out (DrmOut): what is drawn is smaller, and nobody draws the enlargement.
  virtual bool scales() const { return false; }
  virtual bool scales_down() const { return false; }   // and from a size larger than the panel

  // True where a buffer may be shown in parts, each a rectangle of it scaled to its own place on the panel, black
  // around them: every screen drawn at the size that suits it, whatever its size on the panel. set_parts() after
  // begin_frame(), of that buffer; without it (or n 0) the whole buffer covers the panel.
  static constexpr int PARTS = 2;
  struct Part { int sx, sy, sw, sh, dx, dy, dw, dh; };   // of the buffer; on the panel. Later ones on top
  virtual bool takes_parts() const { return false; }
  virtual void set_parts(const Part* p, int n) { (void)p; (void)n; }

#endif
  virtual int width() const = 0;
  virtual int height() const = 0;
  virtual int stride() const { return width(); }   // pixels; > width if padded (fbdev)
  // Buffer count, and index begin_frame() last handed out (0..bufs()-1, -1
  // outside a frame). Buffers are not round-robin -- lowest free is taken --
  // so a caller touching every buffer once keys off the index, not a frame count.
  virtual int bufs() const = 0;
  virtual int current() const = 0;

  virtual u32* begin_frame() = 0;   // free buffer's pixels, or null on protocol/driver error (caller falls back)
  virtual void end_frame() = 0;
  // Block until the last end_frame() is on its way to the panel. Needed by a
  // caller that presents once and stops (pause menu), since a tier may defer
  // its work to the next begin_frame() (DrmOut queues a flip). No-op elsewhere.
  virtual void flush() {}

  // dma-buf behind buffer `buf`, for a GPU present stage that imports and
  // writes the tier's buffers directly (no sync ioctl needed on read). Fd
  // stays owned by the tier; importer dup()s it. False if the tier has no dma-buf (fbdev).
  struct DmabufPlane { int fd = -1; u32 offset = 0, stride_bytes = 0, width = 0, height = 0; u32 fourcc = 0; };
  virtual bool dmabuf_plane(int buf, DmabufPlane& out) const { (void)buf; (void)out; return false; }
  virtual void set_gpu_writes(bool on) { (void)on; }   // skip the CPU-write cache sync once the GPU owns writes

  // What reached the panel (DS_FRAME_STATS), where the tier is told: frames shown, frames given to the tier and
  // never shown, and refreshes that showed a frame again because no new one was ready. `known` false: the tier
  // has no such report. Counted from panel_shown_reset() on.
  // `skipped`: presents not made because the picture was the one already on the panel (note_duplicate()); the
  // refreshes that showed it again are not repeats.
  struct Shown { bool known = false; u64 shown = 0, dropped = 0, repeats = 0, skipped = 0; double refresh_hz = 0; };
  virtual Shown panel_shown() const { return {}; }
  virtual void panel_shown_reset() {}
  // A frame equal to the one last given was not given again (GpuPresent): the panel goes on showing that one.
  virtual void note_duplicate() {}
};

} // namespace ds::sdl
