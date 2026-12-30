#version 450
// The lean path's draw stage for Broadcom's V3D (Raspberry Pi 4; vk_lean.cpp Impl::lite). The same picture as
// lean.frag over the same pipelines, written for a GPU whose fragment cost is its instruction count: what is one
// value a polygon comes ready from the vertex stage (lean.vert under DS_V3D), and one modulate covers the common cases:
// ((tm * (vc + 1)) - 1) >> 5 with tm = 32 (an untextured polygon) is vc itself, and with vc = 63 (an opaque decal
// texel) the texel itself. No fog by vertex, tile read-back, edge blend or multisampling here: those are other paths'.
#extension GL_GOOGLE_include_directive : require
#define DS_GLSL 1
#include "vk_layout.h"
layout(binding = 2) uniform usamplerBuffer texels_tb;
layout(std430, binding = 3) readonly buffer Post { GpuPost ps; };
layout(push_constant) uniform PC { GpuFrame f; } pc;
layout(location = 1) in vec3 v_rgb;                  // the 6-bit vertex colour + 1 (and a 64th, against the interpolation's error)
layout(location = 2) in vec2 v_st;                   // in texels, a 32nd of a 12.4 step up (lean.frag's floor)
layout(location = 3) noperspective in float v_z;
layout(location = 4) in float v_zp;
layout(location = 6) flat in ivec4 v_pb;             // the texel range: s and t min, s and t max
layout(location = 7) flat in ivec4 v_wrap;
layout(location = 8) flat in ivec4 v_tex;            // as lean.vert's
layout(location = 9) noperspective in vec3 v_edge;
layout(location = 11) flat in uint v_or;             // an untextured polygon's texel: white, alpha 31 (0: textured)
layout(location = 12) flat in float v_fogb;          // the polygon's fog bit
layout(location = 0) out vec4 o_col;
layout(location = 1) out vec2 o_fog;
layout(location = 2) out uvec4 o_id;
#ifdef DS_EARLY
layout(early_fragment_tests) in;
#endif
layout(constant_id = 2) const bool ds_toon = true;
layout(constant_id = 6) const bool ds_mark = true;   // false: a frame that marks no edges, whose pass has no id attachment
layout(constant_id = 8) const bool ds_wdepth = false;
void main() {
  ivec2 st = clamp(ivec2(floor(v_st)), v_pb.xy, v_pb.zw) & v_wrap.xy;
  st = min(st, v_wrap.zw - st);
  uint texw = texelFetch(texels_tb, v_tex.x + st.y * v_tex.y + st.x).r | v_or;
  uint mode = uint(v_tex.z) & 3u;
#ifndef DS_EARLY
  uint pa = (uint(v_tex.z) >> 2) & 31u;
  uint alpha = (mode & 1u) != 0u ? pa : ((((texw >> 16) & 0x1Fu) + 1u) * (pa + 1u) - 1u) >> 5;
  bool live = alpha > pc.f.alpha_ref;
#if DS_ALPHA_SEL == 1
  live = live && alpha == 31u;
#elif DS_ALPHA_SEL == 2
  live = live && alpha != 31u;
#endif
  if (!live) discard; else {   // a block of its own: V3D jumps over it where nothing around is drawn (most of a translucent polygon, often)
#endif
  vec3 t5 = vec3(float(texw & 31u), float((texw >> 5) & 31u), float((texw >> 10) & 31u));
  vec3 tm = t5 + min(t5, vec3(1.0)), vc1 = floor(v_rgb);   // tm: the texel's 5 bits + 1, 0 for a channel at 0
  vec3 col, add = vec3(0.0);
  if (ds_toon && mode == 2u) {
    uint tw = ps.toon[uint(clamp((v_rgb.r - 1.0) * 8.0 + 0.375, 0.0, 511.0)) >> 4];
    vec3 c5 = vec3(uvec3(tw, tw >> 5, tw >> 10) & 31u), toon = c5 * 2.0 + min(c5, vec3(1.0));
    if ((pc.f.dispcnt & 2u) != 0u) { vc1 = vc1.rrr; add = toon; } else vc1 = toon + 1.0;
  }
  col = max(floor((tm * vc1 - 1.0) * 0.03125), vec3(0.0));
  if ((mode & 1u) != 0u) {   // decal: the texel over the vertex colour by the texel's alpha (an untextured polygon's is white: excluded)
    float ta = float((texw >> 16) & 31u);
    if (v_or == 0u) col = ta == 31.0 ? t5 + tm : floor(mix(vc1 - 1.0, t5 + tm, ta * 0.03125) + 1e-3);
  }
  if (ds_toon) col = min(col + add, vec3(63.0));
#ifdef DS_EARLY
  o_col = vec4(col * (1.0 / 255.0), 1.0);   // opaque, and no texel of alpha 0 within reach: 31 throughout
#else
  o_col = vec4(vec4(col, float(min(255u, (alpha + 1u) * 8u))) * (1.0 / 255.0));
#endif
  o_fog = vec2(v_fogb, 0.0);
  if (ds_mark) {
    uint dq = uint(clamp(ds_wdepth ? v_zp : v_z, 0.0, 16777215.0)) >> 1;
#ifdef DS_EARLY
    const uint edge_bit = 0x80u;
#else
    uint edge_bit = ((v_tex.w & 0x100) == 0 || any(lessThan(v_edge, vec3(1.0)))) ? 0x80u : 0u;
#endif
    o_id = uvec4((uint(v_tex.w) & 0x7Fu) | edge_bit, dq & 255u, (dq >> 8) & 255u, dq >> 16);
  }
#ifndef DS_EARLY
  }
#endif
}
