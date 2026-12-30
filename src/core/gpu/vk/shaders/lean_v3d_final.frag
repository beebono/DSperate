#version 450
// The record of a frame drawn by the V3D path (vk_lean.cpp Impl::lite): lean_resolve.frag (one sample) and
// lean_crack.frag in one pass over the stored attachments, where V3D would store and load the frame once more
// between them. The drawn pixel is a fetch and a few operations; the rest is behind branches it does not take.
#extension GL_GOOGLE_include_directive : require
#define DS_GLSL 1
#include "vk_layout.h"
layout(binding = 0) uniform usampler2D t_col;   // the colour's bytes as a word: 6-bit channels, (alpha + 1) * 8 on top (0: undrawn)
layout(binding = 1) uniform sampler2D t_fog;
layout(binding = 2) uniform sampler2D t_depth;
layout(std430, binding = 3) readonly buffer Post { GpuPost ps; };
layout(push_constant) uniform PC { GpuFrame f; } pc;
layout(location = 0) out uint o_word;
layout(constant_id = 2) const bool ds_crack = false;
layout(constant_id = 3) const bool ds_fog = false;   // DISP3DCNT bit 7 (a pipeline each)
uint c15_to_18(uint c, uint shift) { uint v = ((shift == 0u ? (c << 1) : (c >> shift)) & 0x3Eu); return v != 0u ? v + 1u : v; }
uint fog_density(uint z) {
  uint id, frac;
  if (z < ps.fog_offset) { id = 0u; frac = 0u; }
  else {
    z -= ps.fog_offset;
    z = (z >> 2) << ps.fog_shift;
    id = z >> 17;
    if (id >= 32u) { id = 32u; frac = 0u; } else frac = z & 0x1FFFFu;
  }
  uint d = ((ps.density[id] * (0x20000u - frac)) + (ps.density[id + 1u] * frac)) >> 17;
  return d >= 127u ? 128u : d;
}
uint fogged(uvec3 rgb, uint a5, uint z) {
  uint d = fog_density(z), fc = ps.fog_color;
  if ((pc.f.dispcnt & 64u) == 0u) rgb = (uvec3(c15_to_18(fc, 0u), c15_to_18(fc, 4u), c15_to_18(fc, 9u)) * d + rgb * (128u - d)) >> 7;
  a5 = (((fc >> 16) & 0x1Fu) * d + a5 * (128u - d)) >> 7;
  return rgb.r | (rgb.g << 8) | (rgb.b << 16) | (a5 << 24);
}
// A drawn pixel's word.
uint word_at(ivec2 p, uint c) {
  uint w = (c & 0x3F3F3Fu) | (min(31u, ((c >> 24) + 4u) / 8u - 1u) << 24);
  if (ds_fog && texelFetch(t_fog, p, 0).r > 0.5) {
    float dz = texelFetch(t_depth, p, 0).r;
    uint z = (pc.f.flags & DS_FF_WBUFFER) != 0u ? uint(clamp(uintBitsToFloat(pc.f.wscale) / max(dz, 5.96e-8), 0.0, 16777215.0)) : uint(clamp(dz * 16777215.0, 0.0, 16777215.0));
    w = fogged(uvec3(w, w >> 8, w >> 16) & 63u, w >> 24, z);
  }
  return w;
}
// The rear plane where nothing is drawn: fogged all the same when its fog bit is set (lean_resolve.frag rear_fog).
uint rear_word() {
  if (!ds_fog || (pc.f.clear_attr & 0x8000u) == 0u) return 0u;
  uint w = fogged(uvec3(pc.f.clear_color, pc.f.clear_color >> 8, pc.f.clear_color >> 16) & 63u, 0u, pc.f.clear_depth);
  return (w >> 24) != 0u ? w : 0u;
}
bool crack_in(ivec2 q) { return q.x >= 0 && q.y >= 0 && q.x < int(128u * max(pc.f.scale2, 2u)) && q.y < int(96u * max(pc.f.scale2, 2u)); }
bool crack_full(ivec2 q) { return !crack_in(q) || (texelFetch(t_col, q, 0).r >> 24) >= 252u; }
bool crack_cand(ivec2 q) { return crack_in(q) && (texelFetch(t_col, q, 0).r >> 24) == 0u; }
void crack_sides(ivec2 p, int ax, out ivec2 a, out ivec2 b) {
  ivec2 s = ax == 1 ? ivec2(1, 0) : ivec2(0, 1);
  a = p - s; b = p + s;
  if (!crack_in(a)) a = b;
  if (!crack_in(b)) b = a;
}
// ds_crack.glsl's crack_axis with its four walks (two axes, two ways each) as one loop: unrolled, the compiler gave
// the whole stage half the threads. st: axis << 1 | way; k 0: the pixel itself.
int crack_axis(ivec2 p, int longest) {
  int st = 0, k = 0, len = 1, res = 0;
  while (st < 4) {
    ivec2 d = st < 2 ? ivec2(0, 1) : ivec2(1, 0), s = ivec2(d.y, d.x), q = p + ((st & 1) != 0 ? k : -k) * d;
    bool ok = k <= longest && crack_full(q - s) && crack_full(q + s);
    if (ok && k > 0) {
      if (crack_full(q)) {
        if ((st & 1) != 0) { res = (st >> 1) + 1; st = 4; }
        ++st; k = 0;   // the other way
      } else ok = crack_cand(q) && ++len <= longest;
    }
    if (!ok) { st = (st | 1) + 1; k = 0; len = 1; } else ++k;
  }
  return res;
}
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  uint c = texelFetch(t_col, p, 0).r;
  if ((c >> 24) != 0u) { o_word = word_at(p, c); return; }
  uint w = rear_word();
  if (ds_crack) {
    int ax = crack_axis(p, pc.f.scale2 > 2u ? 16 * int(pc.f.scale2) : 8);
    if (ax != 0) {
      ivec2 sa, sb; crack_sides(p, ax, sa, sb);
      uint a = word_at(sa, texelFetch(t_col, sa, 0).r), b = word_at(sb, texelFetch(t_col, sb, 0).r);
      // The mean of the two, each byte halved upwards.
      w = ((a | b) - (((a ^ b) >> 1) & 0x7F7F7F7Fu)) & 0x1F3F3F3Fu;
    }
  }
  o_word = w;
}
