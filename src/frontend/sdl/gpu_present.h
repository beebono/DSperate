// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// GPU present stage: the scanout tier's CMA buffers are imported into Vulkan
// as LINEAR images, and one render pass per frame lays out, scales, rotates
// and blends the core's two 256x192 frames straight into the buffer the tier
// presents (a quad per view, the overlay over its rectangle, the letterbox
// the pass's clear), replacing the CPU scanline scaler.
//
// Frames are pipelined one deep: present() submits frame N and returns; the
// fence wait and tier end_frame() happen at the start of frame N+1 (or in
// flush()), so the emulation thread stalls only if more than a frame behind.
#pragma once

#include "core/types.h"
#include "frontend/sdl/scanout.h"

#include <SDL.h>
#include <memory>
#include <string>

namespace ds::gpu::kern { struct ColourLut; }

namespace ds::sdl {
struct Merge3D;

class GpuPresent {
public:
  // Imports every buffer of `out`; null (with a reason) if unavailable.
  static std::unique_ptr<GpuPresent> open(ScanoutOut& out, std::string* why);
  ~GpuPresent();
  GpuPresent(const GpuPresent&) = delete;
  GpuPresent& operator=(const GpuPresent&) = delete;

  // Tier reopened at a new size: drop and re-import its buffers.
  bool reimport(ScanoutOut& out);

  struct View { int screen; SDL_Rect rect; bool shown; bool blends; bool grid = false; bool plain = false; };   // grid: LCD grid applies to this view; plain: nearest, no filter or grid (video.small_screen_fx)
  // One frame: take a buffer from the tier, upload fb[0..1], draw,
  // submit. `lw`x`lh` is the logical (unrotated) frame the rects are laid
  // out in; `rot` maps it onto the presented buffer. False if nothing shown.
  // `drawn`: rectangle the frontend's overlay drew this frame (see overlay()).
  // `grid`: LCD grid brightness on a seam, 0..256 (256 = off).
  // `colour`: colour correction applied to the frames as they are uploaded,
  // by the core's own kernel; null: none.
  // `filter`: how a view samples its frame, as the CPU scanline scaler does
  // (core/gpu/gpu.cpp emit_scaled): nearest (with the grid), bilinear (no
  // grid), or box-filter seams that stand in for the grid.
  // `merge`: the 3D merge for one screen (video/presenter.h), or null. A
  // view that filters takes the merged picture through its filter. Its screen is colour-corrected in the shader, after the merge, and not as it is uploaded.
  enum Filter : u32 { kNearest = 0, kBilinear = 1, kSeamBlend = 2, kSeamLinear = 3 };
  // The LCD grid's seam table: a bit per panel column / row of each view, so
  // an axis up to kGridAxisPx long (the CPU scaler's SCALED_ROW_MAX) has its
  // seams; a longer one has none. present.frag's GRID_WORDS must match.
  static constexpr u32 kGridWords = 128;                    // per view per axis
  static constexpr u32 kGridAxisPx = kGridWords * 32;      // 4096
  static constexpr u32 kGridTabWords = 2 * 2 * kGridWords; // 2 views x columns, rows
  bool present(ScanoutOut& out, const u32* const fb[2], const View* views, int nviews, int rot, int lw, int lh, u8 inset_alpha,
               SDL_Rect drawn = SDL_Rect{0, 0, 0, 0}, u32 grid = 256,
               const gpu::kern::ColourLut* colour = nullptr, u32 filter = kNearest, const Merge3D* merge = nullptr);
#if DSPERATE_PI4
  // The 2D filter (present_v3d.frag KIND 5, 6): 0 off, 1 edges at 45 degrees, 2 the flatter slopes too. Every screen
  // is then drawn first at 3x (or its 3D layer's scale, if more), 2D and 3D, and the view takes that picture.
  // 3-6 instead of it, a screen's own pattern over the views at the panel's pixels: 3 an LCD's grid, 4 the DS Lite's
  // stripes and colours, 5 a television after crt-pi, 6 one after crt-royale (KIND 7-11).
  // On Broadcom's V3D alone; elsewhere it does nothing.
  void set_filter_2d(u32 level);
  // The coming frame's views go to the panel each at its own place (ScanoutOut::set_parts), and the rest of the
  // buffer is not shown nor drawn. n 0: the buffer is the panel's picture.
  void set_parts(const ScanoutOut::Part* p, int n);
  bool filter_2d_supported() const;
#endif
  // Canvas for the frontend's overlays (OSD, pause menu, notices) for the
  // coming frame: `lw`x`lh`, pitch `lw`, 0xAARRGGBB, alpha honoured,
  // host-cached. Pre-cleared where the frame before last drew.
  u32* overlay(int lw, int lh);
  // Wait for the frame in flight and hand its buffer to the tier.
  void flush(ScanoutOut& out);

  const std::string& device_name() const;

private:
  GpuPresent() = default;
  struct Impl;
  std::unique_ptr<Impl> d_;
};

} // namespace ds::sdl
