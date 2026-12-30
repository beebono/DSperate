// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
#include "core/gpu/gpu_raster.h"
#include "core/gpu/vk/vk_device.h"
#include "core/gpu/vk/vk_layout.h"
#include "core/types.h"

#include <memory>
#include <string>

// The lean GPU 3D raster on Vulkan (gpu_raster.h has the interface): the
// frame's polygon list (vk_layout.h, the same conversion as the old raster)
// drawn as fans through the hardware rasteriser at 1x with 4x MSAA, on a
// plain depth buffer with the DS rules in the stencil (bit 7 drawn, bit 6
// shadow mask, bits 0-5 the translucent id), per-pixel shading with fog in
// the fragment stage, a custom resolve into the 3D layer record, one submit
// and one fence per frame. No DS edge-row emulation of coverage, no
// per-sample shading, no attribute planes: what the old triangle path paid
// for (see gpu-raster-todo.md, G0). Coverage and attributes are the hardware
// rasteriser's over the game's own triangles (shaders/lean.vert).
namespace ds::gpu::vk {

class Lean final : public Raster3D {
public:
  // `msaa`: 4x MSAA where the device has it (video.aa on the GPU raster); else 1 sample.
  // `scale2`: the attachments are 128 * scale2 x 96 * scale2 (half units, 2-8: 1x to 4x by halves); the record
  // the CPU reads stays 256x192 (one texel of each block), the image of
  // layer() is the whole. 0, the probes: DS_LEAN_SCALE, and the record read
  // back at that size.
  // The device is kept alive by the Lean.
  // `edge`: at 1x, the DS's own edge anti-aliasing in place of MSAA (video.aa = ds; Impl::edge).
  static std::unique_ptr<Lean> create(std::shared_ptr<Device> dev, bool msaa, std::string* why = nullptr, u32 scale2 = 0, bool edge = false);
  ~Lean() override;
  Lean(const Lean&) = delete;
  Lean& operator=(const Lean&) = delete;

  bool ready() const override { return ready_; }
  const char* api() const override { return "Vulkan"; }
  bool msaa() const override;
  u32 scale2() const override;   // the attachment scale in half units (see create)
  bool merge_at_1x() const override;   // Imagination
  GpuPoly* poly_buffer() override;
  GpuVert* vert_buffer() override;
  u32*     texel_buffer(u32* capacity) override;
#if DSPERATE_PI4
  bool     large_textures() const override;
#endif
  GpuPost* post_buffer() override;
  Scissor* scissor_buffer(u32* capacity) override;
  void     scissor_count(u32 n) override;
  bool submit(u32 npoly, u32 nvert, u32 ntexels, const GpuFrame& f) override;
  // Blocks until the pipelines create() leaves to a thread exist (the set without mode-2 shading); probes call it before timing.
  void wait_pipelines();
  bool takes_streams() const override { return true; }
  void wait() override;
  void wait_all() override;
  const u32* output() override;
  const u32* frame_ready(u64 gen, bool allow_lag) override;
  const u32* fine_for(const u32* out) const override;
  bool has_frame() const override;
  bool layer(u64 gen, Layer3D* out) override;
  bool has_layers() const override;
  void layer_wait(u64 gen) override;
  void pin(u64 a, u64 b) override;
  u64 gpu_ns() const override;
  u32 draws() const override;
  Stats stats(bool reset) override;

  struct Impl;   // public for the file-local helpers
private:
  Lean() = default;
  std::unique_ptr<Impl> d_;
  bool ready_ = false;
};

} // namespace ds::gpu::vk
