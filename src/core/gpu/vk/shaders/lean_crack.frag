#version 450
// The crack fill of a frame the hardware does not resolve (vk_lean.cpp, Impl::crack; lean_msdec.frag has the rule
// and why): the frame's record is drawn into a scratch image first (the resolve subpass's output, or the direct
// output's tile) and this pass writes the record from it, a crack's pixel (ds_crack.glsl) taking the mean word of
// the two beside it (their alpha with its own colour where some of its samples were drawn). The resolve subpass says what was drawn in the word's top bits (ds_flags;
// lean_resolve.frag), from the samples before the fog; the direct output's word is the record's own, and drawn
// there is its alpha (so a crack under fog whose alpha is short of 31 stays).
#extension GL_GOOGLE_include_directive : require
#define DS_GLSL 1
#include "vk_layout.h"
layout(binding = 0) uniform usampler2D t_pre;
layout(push_constant) uniform PC { GpuFrame f; } pc;
layout(location = 0) out uint o_word;
layout(constant_id = 2) const bool ds_flags = false;
// The DS's edge anti-aliasing (video.aa = ds; lean.frag ds_eaa has the code, lean_resolve.frag where it rides in
// the word). An opaque pixel under half a pixel inside its polygon's outline is the polygon's for half a pixel and
// that distance more, and takes the pixel across the edge for the rest: its colour, or where nothing is drawn there
// the coverage as its alpha, so the 2D behind shows through as with the DS's own. Not across an edge two polygons
// share (the DS draws such a pixel from both and blends the surface with itself): the pixel across then lies
// within a pixel of the same edge from its own side, facing back, the two distances a pixel together.
layout(constant_id = 3) const bool ds_eaa = false;
uint edge_of(uint w) { return ((w >> 6) & 3u) | (((w >> 14) & 3u) << 2) | (((w >> 22) & 3u) << 4); }
const uint F_FULL = 0x20000000u, F_ALL = 0x40000000u, F_ANY = 0x80000000u;   // every sample at alpha 31; every sample drawn; any
bool crack_in(ivec2 q) { return q.x >= 0 && q.y >= 0 && q.x < int(128u * max(pc.f.scale2, 2u)) && q.y < int(96u * max(pc.f.scale2, 2u)); }
bool full_at(ivec2 q) {
  if (!crack_in(q)) return true;
  uint w = texelFetch(t_pre, q, 0).r;
  return ds_flags ? (w & F_FULL) != 0u : ((w >> 24) & 31u) == 31u;
}
bool all_at(uint w) { return ds_flags ? (w & F_ALL) != 0u : ((w >> 24) & 31u) != 0u; }
bool crack_full(ivec2 q) { return full_at(q); }
bool crack_cand(ivec2 q) { return crack_in(q) && !all_at(texelFetch(t_pre, q, 0).r); }
#include "ds_crack.glsl"
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  uint w = texelFetch(t_pre, p, 0).r;
  int ax = all_at(w) ? 0 : crack_axis(p, crack_longest(int(max(pc.f.scale2, 2u)), ds_flags && (w & F_ANY) != 0u));
  if (ax != 0) {
    ivec2 sa, sb; crack_sides(p, ax, sa, sb);
    uint q[2] = uint[2](texelFetch(t_pre, sa, 0).r, texelFetch(t_pre, sb, 0).r);
    vec4 m = vec4(0.0);
    for (int k = 0; k < 2; ++k) m += vec4(float(q[k] & 63u), float((q[k] >> 8) & 63u), float((q[k] >> 16) & 63u), float((q[k] >> 24) & 31u));
    m = floor(m * 0.5 + 0.5);
    uvec3 rgb = (ds_flags && (w & F_ANY) != 0u) ? uvec3(w & 63u, (w >> 8) & 63u, (w >> 16) & 63u) : uvec3(m.rgb);
    w = rgb.r | (rgb.g << 8) | (rgb.b << 16) | (uint(m.a) << 24);
  }
  uint ec = ds_eaa ? edge_of(w) : 0u, el = ec & 15u;
  if (el != 0u && el <= 7u && all_at(w)) {
    uint dir = ec >> 4;
    ivec2 n = p + ivec2(dir == 0u ? 1 : dir == 1u ? -1 : 0, dir == 2u ? 1 : dir == 3u ? -1 : 0);
    if (crack_in(n)) {
      uint nw = texelFetch(t_pre, n, 0).r, ne = edge_of(nw);
      float cov = 0.5 + (float(el) - 0.5) * (1.0 / 14.0);
      if (!all_at(nw)) {   // nothing drawn across the edge (a crack that is filled is no edge)
        if (crack_axis(n, crack_longest(int(max(pc.f.scale2, 2u)), ds_flags && (nw & F_ANY) != 0u)) == 0) {
          uint a5 = max(uint(float((w >> 24) & 31u) * cov + 0.5), 1u);
          w = (w & ~0x1F000000u) | (a5 << 24);
        }
      } else if (!((ne & 15u) != 0u && (ne >> 4) == (dir ^ 1u) && abs(int(el) + int(ne & 15u) - 15) <= 1)) {
        vec3 c = mix(vec3(float(nw & 63u), float((nw >> 8) & 63u), float((nw >> 16) & 63u)), vec3(float(w & 63u), float((w >> 8) & 63u), float((w >> 16) & 63u)), cov);
        uvec3 m = uvec3(c + 0.5);
        w = (w & ~0x003F3F3Fu) | m.r | (m.g << 8) | (m.b << 16);
      }
    }
  }
  o_word = w & 0x1F3F3F3Fu;
}
