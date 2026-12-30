// SPDX-License-Identifier: GPL-3.0-or-later
// GpuPoly::flags of the V3D path alone (DSPERATE_PI4), for C++ and the GLSL built with DS_V3D. Apart from vk_layout.h, whose
// text the OpenGL ES raster links in as it is. There GpuPoly::span_base is the vertex slot of the fan's centre (vk_lean.cpp Impl::lite).
#ifndef DS_PI4_LAYOUT_H
#define DS_PI4_LAYOUT_H
// The texture at tex_offset is at twice, or four times, tex_w x tex_h (tex_upscale.h).
#define DS_PF_TEX2X       0x0800u
#define DS_PF_TEX4X       0x1000u
#endif
