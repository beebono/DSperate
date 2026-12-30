// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#ifndef DS_VK_SHADERS_H
#define DS_VK_SHADERS_H
#include "core/types.h"
#include <cstddef>

// GPU raster's SPIR-V, linked in from the tracked blobs beside the .comp sources.

namespace ds::gpu::vk {

struct Spirv {
  const u32* code = nullptr;
  size_t     bytes = 0;      // vkCreateShaderModule wants a byte count
};

Spirv shader_lean_null();    // a fragment stage with no output (lean_null.frag)
Spirv shader_tri_fs();       // a fullscreen triangle (the resolve subpass)
#if DSPERATE_PI4
// The V3D path (vk_lean.cpp Impl::lite): lean.vert under DS_V3D, lean_v3d.frag as the four draw stages below, lean_v3d_final.frag.
Spirv shader_v3d_vert();
Spirv shader_v3d_frag();
Spirv shader_v3d_frag_early();
Spirv shader_v3d_frag_opq();
Spirv shader_v3d_frag_trans();
Spirv shader_v3d_final();
#endif
Spirv shader_lean_vert();    // lean path (vk_lean.cpp): each polygon a fan
Spirv shader_lean_frag();    // ... its one fragment stage
Spirv shader_lean_frag_early();   // ... without the alpha test (early depth test) for polygons that cannot fail it
Spirv shader_lean_frag_opq();     // ... a translucent polygon's alpha-31 pixels only (drawn as opaque)
Spirv shader_lean_frag_trans();   // ... its other pixels only (the translucent passes)
Spirv shader_lean_frag_fetch(bool ds_blend);   // a translucent run in one pass, the tile read back (-DDS_ALPHA_SEL=2 -DDS_FETCH=1, or =2: the DS blend)
Spirv shader_lean_frag_fetch_nd();   // ... the same (DS blend) for polygons that discard nothing: tests before shading (-DDS_NODISCARD=1)
Spirv shader_lean_resolve(); // ... and the resolve into the 3D layer record
Spirv shader_lean_resolve_1x();   // ... the same over single-sample attachments (aa off)
Spirv shader_lean_mark();         // ... edge marking over the finished record (lean_mark.frag)
Spirv shader_lean_blk();          // ... edge marking by tile: the id each DS pixel's block holds (lean_blk.frag)
Spirv shader_lean_mark_tile();    // ... and the marking pass's quads, a tile each, dropped where ids do not change (lean_mark_tile.vert)
Spirv shader_lean_down();         // ... the 1x record of a frame drawn above 1x (lean_down.frag)
Spirv shader_lean_crack();        // ... the record of any other frame from its scratch image, cracks filled (lean_crack.frag)
Spirv shader_lean_msdec();        // ... the record of a multisampled frame from the hardware's resolve (lean_msdec.frag)
Spirv shader_lean_fog();          // ... the fog as the draw subpass's last draw (the direct output)

} // namespace ds::gpu::vk

#endif // DS_VK_SHADERS_H
