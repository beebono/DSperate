#version 450
// The lean path: polygons as fans through the hardware rasteriser, one
// instance per polygon. Each is the game's own triangles: the vertices on their
// 28.4 sub-pixel positions (the DS's own, before it drops the fraction) with
// their own attributes, nothing moved, grown or redrawn. That is what
// DeSmuME's OpenGL renderer does, the picture taken as right for a hardware
// raster (dsperate-research/tools/desmume, ref3d --gl: NSMB's attract mode at
// 1x differs from it on 1-2 pixels a frame), with and without MSAA.
// What was tried to bring one sample at the pixel's centre nearer the DS's
// fill, and moved the picture away instead: a quarter-pixel pull towards the
// pixel the DS lights, 1/16 px of growth from the polygon's centre, the
// attributes read from whole-pixel planes, a polygon inside one pixel row or
// column redrawn as a line, vertices on whole pixels, and the DS's fill itself
// from a table of rows (exact, and at 1x the dearer).
// The one exception is a sprite at 1x (DS_PF_SPRITE, vk_layout.h; below): there the DS's whole-pixel vertices
// decide which texel row is dropped, and DeSmuME's renderer drops the wrong one as this did.
#extension GL_GOOGLE_include_directive : require
#define DS_GLSL 1
#include "vk_layout.h"
#ifdef DS_V3D
#include "pi4_layout.h"
#endif
layout(std430, binding = 0) readonly buffer Polys { GpuPoly polys[]; };
layout(std430, binding = 1) readonly buffer Verts { GpuVert verts[]; };
layout(std430, binding = 3) readonly buffer Post { GpuPost ps; };
layout(push_constant) uniform PC { GpuFrame f; } pc;
layout(location = 0) flat out uint v_poly;   // the polygon
// The vertex's 9-bit colour and 12.4 texture coordinates, perspective-correct.
layout(location = 1) out mediump vec3 v_rgb;
layout(location = 2) out vec2 v_st;
layout(location = 3) noperspective out float v_z;    // DS z, linear across the screen (Z-buffer mode)
layout(location = 4) out float v_zp;                 // DS depth, perspective-correct (W-buffer mode)
// How much of the polygon's colour the fog leaves at the vertex, 1 to 0, in a frame fogged by vertex (DS_FF2_VFOG;
// below), interpolated as the frame's depth is: read by that frame's fragment stages alone (lean.frag ds_vfog).
layout(location = 5) noperspective out mediump float v_fogn;   // Z-buffer mode
layout(location = 10) out mediump float v_fogp;                // W-buffer mode
// The polygon's words the fragment stage shades by, so it loads nothing of the polygon itself (the G52's fragment stage is bound by its load/store unit, and the record's fields were six of its ten cycles).
layout(location = 6) flat out ivec4 v_pb;   // the texcoord range: s and t min, s and t max (a clamped axis: within the texture)
layout(location = 7) flat out ivec4 v_wrap; // texel = min(c & mask, fold - (c & mask)): mask.st, fold.st
// One varying fewer is 0.4 of the fragment stage's 3.6 varying cycles on the G52, which bound the opaque stages: the
// polygon's small fields share v_tex's two free words.
layout(location = 8) flat out ivec4 v_tex;  // arena offset, width, blend mode | alpha << 2 (a wireframe's 0 as 31) | fog bit << 7 | textured << 8, the edge-marking word's low bits
// (and above them: bit 8 a texture that cuts texels out; in a frame that blends edges, DS_FF2_EDGE_AA, bits 9-14 the
// way across each of the triangle's sides, edge_dir, and bits 15-17 which of the three are the polygon's outline)
// Edge marking on a fan: how far the pixel is from the polygon's own outline, as the triangle's barycentric
// coordinate against each side that is one (0 on the side, 1 at the vertex across; a side inside the polygon
// holds 1 throughout). The DS marks a polygon's edge pixels alone, not where its texture cuts texels out.
layout(location = 9) noperspective out vec3 v_edge;
#ifdef DS_V3D   // lean_v3d.frag
layout(location = 11) flat out uint v_or;     // or'ed to the texel: an untextured polygon's is white, alpha 31
layout(location = 12) flat out float v_fogb;  // the fog bit
#endif
// The DS's fog density at a depth (lean_fog.frag's): the table's two entries around it, 0-128.
float fog_density(uint z) {
  uint id, frac;
  if (z < ps.fog_offset) { id = 0u; frac = 0u; }
  else {
    z -= ps.fog_offset;
    z = (z >> 2) << ps.fog_shift;
    id = z >> 17;
    if (id >= 32u) { id = 32u; frac = 0u; } else frac = z & 0x1FFFFu;
  }
  uint d = ((ps.density[id] * (0x20000u - frac)) + (ps.density[id + 1u] * frac)) >> 17;
  return d >= 127u ? 128.0 : float(d);
}
// The neighbour across the side pa-pb of a triangle that has `inside`: 0 x + 1, 1 x - 1, 2 y + 1, 3 y - 1, along the
// axis the side's distance is measured on (gl_lean.vert's).
uint edge_dir(vec2 pa, vec2 pb, vec2 inside) {
  vec2 s = pb - pa, n = vec2(-s.y, s.x);
  if (dot(n, inside - pa) < 0.0) n = -n;   // towards the triangle
  return abs(s.x) >= abs(s.y) ? (n.y < 0.0 ? 2u : 3u) : (n.x < 0.0 ? 0u : 1u);
}
#ifdef DS_V3D
int up_shift(uint flags) { return (flags & DS_PF_TEX4X) != 0u ? 2 : (flags & DS_PF_TEX2X) != 0u ? 1 : 0; }
#endif
void poly_out(GpuPoly p) {
  uint pa = (p.attr >> 16) & 0x1Fu;
  uint fogbit = ((pc.f.dispcnt & 128u) != 0u && (p.attr & 0x8000u) != 0u) ? 1u : 0u;
  ivec2 wh = ivec2(int(p.tex_w), int(p.tex_h));
  bvec2 rep = notEqual(ivec2(p.texparam) & ivec2(0x10000, 0x20000), ivec2(0));
  bvec2 flp = bvec2(rep.x && (p.texparam & 0x40000u) != 0u, rep.y && (p.texparam & 0x80000u) != 0u);
  ivec2 lo = ivec2(int(p.row_base & 0xFFFFu), int(p.pad_ & 0xFFFFu)) - 32768, hi = ivec2(int(p.row_base >> 16), int(p.pad_ >> 16)) - 32768;
  // The DS reads no pixel at a span's far end: a coordinate never reaches the polygon's largest. Reached here by a
  // sixteenth's rounding at the last raster pixel, on a repeating texture it wrapped to the texture's other side
  // (a sprite ending on s = width: a column of its atlas's first texels down its edge, Solatorobo's cockpit).
  hi = max(hi - 1, lo);
  v_pb = ivec4(mix(clamp(lo, ivec2(0), wh * 16 - 1), lo, rep), mix(clamp(hi, ivec2(0), wh * 16 - 1), hi, rep));
#ifdef DS_V3D   // a texture kept larger than the game's: from here on in its own texels
  wh <<= up_shift(p.flags);
#endif
  v_wrap = ivec4(mix(ivec2(0xFFFF), mix(wh - 1, 2 * wh - 1, flp), rep), mix(ivec2(0xFFFFF), 2 * wh - 1, flp));
  v_tex = ivec4(int(p.tex_offset), wh.x, int(((p.attr >> 4) & 3u) | ((pa == 0u ? 31u : pa) << 2) | (fogbit << 7) | ((p.flags & DS_PF_TEXTURED) != 0u ? 256u : 0u)),
               int(((p.attr >> 24) & 0x3Fu) | (fogbit << 6) | 0x80u));
}
void main() {
  uint pi = uint(gl_InstanceIndex);
  GpuPoly p = polys[pi];
  uint tri = uint(gl_VertexIndex) / 3u, k = uint(gl_VertexIndex) % 3u;
  // A polygon of four or more vertices is a fan around its centre (melonDS's "improved polygon
  // splitting", GPU3D_OpenGL.cpp, adapted): the centre takes the vertices' mean position and the mean
  // of their attributes over w. The DS walks a polygon's edges and then the row between them, and a
  // quad whose texcoords are not on one plane (a rectangle of texture on a quad that is no
  // parallelogram) is a smooth warp there; from its first vertex it is two planes and a crease, the
  // texture up to a dozen texels off. Around the centre the error is spread over four triangles:
  // Phantom Hourglass's sea and clouds. A polygon inside one column or row of the raster's pixels
  // keeps the fan from its first vertex.
  // A wireframe polygon (alpha 0) is left out (the DS draws its outline only).
  if (((p.attr >> 16) & 0x1Fu) == 0u && (p.flags & (DS_PF_SHADOW | DS_PF_SHADOW_MASK)) == 0u) { gl_Position = vec4(2.0, 2.0, 0.0, 1.0); v_poly = 0u; v_rgb = vec3(0); v_st = vec2(0); v_z = 0.0; v_zp = 0.0; v_fogn = 1.0; v_fogp = 1.0; return; }
#ifdef DS_V3D   // the centre made by the CPU (vk_lean.cpp Impl::lite)
  bool cfan = p.span_base != DS_SPAN_NONE;
#else
  bool cfan = (pc.f.flags2 & DS_FF2_CENTRE) != 0u && p.nverts >= 4u;
  if (cfan) {
    float gs0 = float(max(pc.f.scale2, 2u)) * 0.5;
    vec2 lo = vec2(1e9), hi = vec2(-1e9);
    for (uint j = 0u; j < p.nverts; ++j) { vec2 gp = floor(vec2(float(verts[p.first_vert + j].fx), float(verts[p.first_vert + j].fy)) * gs0 / 16.0); lo = min(lo, gp); hi = max(hi, gp); }
    if (lo.x == hi.x || lo.y == hi.y) cfan = false;
  }
#endif
  if (cfan ? tri >= p.nverts : tri + 2u >= p.nverts) { gl_Position = vec4(2.0, 2.0, 0.0, 1.0); v_poly = 0u; v_rgb = vec3(0); v_st = vec2(0); v_z = 0.0; v_zp = 0.0; v_fogn = 1.0; v_fogp = 1.0; return; }
  // The fan triangle's three vertices; this one is vt.
  GpuVert ta = verts[p.first_vert], tb = verts[p.first_vert + tri + 1u], tc = verts[p.first_vert + tri + 2u];
  if (cfan) {
    tb = verts[p.first_vert + tri]; tc = verts[p.first_vert + (tri + 1u == p.nverts ? 0u : tri + 1u)];
#ifdef DS_V3D
    ta = verts[p.span_base];
#else
    float n = float(p.nverts), iw = 0.0, zs = 0.0;
    vec2 cp = vec2(0.0), cst = vec2(0.0); vec3 crgb = vec3(0.0);
    bool wb = (pc.f.flags & DS_FF_WBUFFER) != 0u;
    for (uint j = 0u; j < p.nverts; ++j) {
      GpuVert q = verts[p.first_vert + j];
      float qw = 1.0 / max(float(q.w), 1.0);
      cp += vec2(float(q.fx), float(q.fy)); iw += qw;
      cst += vec2(float(q.s), float(q.t)) * qw; crgb += vec3(float(q.r), float(q.g), float(q.b)) * qw;
      zs += wb ? float(q.z) * qw : float(q.z);
    }
    float cw = 1.0 / iw;   // n / sum(1 / w) is the centre's w; the attributes' sums over w times cw are their means
    ta.fx = int(cp.x / n); ta.fy = int(cp.y / n); ta.sx = ta.fx >> 4; ta.sy = ta.fy >> 4;
    ta.w = int(n * cw + 0.5);
    ta.s = int(floor(cst.x * cw + 0.5)); ta.t = int(floor(cst.y * cw + 0.5));
    ta.r = int(crgb.r * cw + 0.5); ta.g = int(crgb.g * cw + 0.5); ta.b = int(crgb.b * cw + 0.5);
    // To the nearest: cut off, a flat polygon's centre came out one nearer than its vertices on the G52 (5028.9997
    // for 5029), and a shadow drawn at its sprite's own depth, which the DS's test refuses, showed through the
    // sprite between the fan's seams (SM64's file select, the arrow).
    ta.z = int(floor((wb ? zs * cw : zs / n) + 0.5));
#endif
  }
  // A sprite at 1x (DS_PF_SPRITE, vk_layout.h): its vertices on whole pixels, and the texture read half a pixel
  // up and left, at the pixel's corner (a 128th short of it, so a coordinate on a texel's edge stays in the texel).
  vec2 st_off = vec2(0.0);
  if ((p.flags & DS_PF_SPRITE) != 0u && pc.f.scale2 <= 2u) {
    GpuVert q0 = verts[p.first_vert], q1 = verts[p.first_vert + 1u], q2 = verts[p.first_vert + 2u];
    float l1 = float((q1.sx - q0.sx) + (q1.sy - q0.sy)), l2 = float((q2.sx - q1.sx) + (q2.sy - q1.sy));
    st_off = (0.5 - 1.0 / 128.0) * (vec2(float(q1.s - q0.s), float(q1.t - q0.t)) / l1 + vec2(float(q2.s - q1.s), float(q2.t - q1.t)) / l2);
    if (cfan) { ta.fx = (q0.sx + q2.sx) * 8; ta.fy = (q0.sy + q2.sy) * 8; } else { ta.fx = ta.sx * 16; ta.fy = ta.sy * 16; }
    tb.fx = tb.sx * 16; tb.fy = tb.sy * 16; tc.fx = tc.sx * 16; tc.fy = tc.sy * 16;
  }
  GpuVert vt = ta; if (k == 1u) vt = tb; else if (k == 2u) vt = tc;
  float w = max(float(vt.w), 1.0);
  // The vertex on its 28.4 position: an edge at x covers [x, x1) exactly, whatever the sample pattern.
  float sxf = float(vt.fx) / 16.0, syf = float(vt.fy) / 16.0;
  float x = sxf / 256.0 * 2.0 - 1.0, y = syf / 192.0 * 2.0 - 1.0;
  float z = clamp(float(vt.z), 0.0, 16777215.0);
  // Z-buffer: z/2^24 linear in screen space. W-buffer: vt.z is already the
  // per-polygon normalised depth the DS compares; 1/z interpolated
  // perspective-correct reproduces it, and the test runs GREATER.
  bool wbuf = (pc.f.flags & DS_FF_WBUFFER) != 0u;
  // Depth-equal polygons (POLYGON_ATTR bit 14: decals on a surface) pass
  // within a tolerance of the pixel's depth, +-0x200 Z-buffered, +-0xFF
  // W-buffered. Here: the polygon sits that much nearer and its pipeline
  // tests less-or-equal, so a decal at, or slightly behind, its surface
  // draws. (A decal well in front would pass too; the DS fails it. Rare.)
  float zd = z;
  if ((p.attr & 0x4000u) != 0u) zd = max(z - (wbuf ? 255.0 : 512.0), 0.0);
  // One w at every vertex (a sprite, anything drawn flat on): nothing to correct for, and the position goes out
  // with w 1. The depth is then the value itself, not the value times w over w, whose last bit differs from one
  // triangle to the next at the same depth: with the centre's depth right (above), slivers of that shadow were left.
  if (ta.w == tb.w && tb.w == tc.w) w = 1.0;
#ifdef DS_V3D
  float zc = wbuf ? (uintBitsToFloat(pc.f.wscale) / max(zd, 1.0)) * w : (zd / 16777215.0) * w;   // a 24-bit depth (vk_lean.cpp)
#else
  float zc = wbuf ? (1.0 / max(zd, 1.0)) * w : (zd / 16777215.0) * w;
#endif
  gl_Position = vec4(x * w, y * w, zc, w);
  v_poly = pi; poly_out(p);
  {
    const uint last = p.nverts - 3u;
    v_edge = vec3(k == 0u ? 1.0 : 0.0, (!cfan && tri == last) ? (k == 1u ? 1.0 : 0.0) : 1.0, (!cfan && tri == 0u) ? (k == 2u ? 1.0 : 0.0) : 1.0);
    // A barycentric coordinate's gradient is the side across, turned, over twice the area: one value a triangle.
    vec2 ea = vec2(float(ta.fx), float(ta.fy)) / 16.0, eb = vec2(float(tb.fx), float(tb.fy)) / 16.0, ec = vec2(float(tc.fx), float(tc.fy)) / 16.0;
    float den = max(abs((eb.x - ea.x) * (ec.y - ea.y) - (eb.y - ea.y) * (ec.x - ea.x)), 1e-6);
    vec2 sa = abs(ec - eb), sb = abs(ec - ea), sc2 = abs(eb - ea);
    // Over the coordinate's change across one DS pixel (along x or y, whichever is more): under 1, an edge pixel. One
    // value a triangle, so the quotient interpolates as the coordinate does and the fragment stage needs no second varying.
    v_edge /= max(vec3(max(sa.x, sa.y), max(sb.x, sb.y), max(sc2.x, sc2.y)) / den, vec3(1e-9));
    // The test is there for a texture that cuts texels out (the hole's rim is not the polygon's edge). It goes by
    // the fan's triangle, and a polygon seen nearly edge-on has silhouette pixels in a triangle that does not own
    // the outline side: two and three pixels "inside", and the outline had gaps (the left of every sphere in
    // BlocksDS's edge-marking example). A polygon whose texture cuts nothing out: every pixel may be marked.
    // A frame that blends edges (DS_FF2_EDGE_AA) keeps the distances of every polygon, and says which sides are the
    // outline and which neighbour lies across each; lean.frag's marking then goes by the texture's bit instead.
    uint ew = (p.flags & DS_PF_TEX_ALPHA) != 0u ? 0x100u : 0u;
    // Not a side that runs along a row or a column: the DS's vertices are on whole pixels and such a side covers
    // its pixels whole, where this one, at a fraction, would cover part of them (a sprite's quad, a line of text).
    if ((pc.f.flags2 & DS_FF2_EDGE_AA) != 0u)
      ew |= (edge_dir(eb, ec, ea) << 9) | (edge_dir(ea, ec, eb) << 11) | (edge_dir(ea, eb, ec) << 13) |
            ((sa.x != 0.0 && sa.y != 0.0) ? 0x8000u : 0u) | ((!cfan && tri == last && sb.x != 0.0 && sb.y != 0.0) ? 0x10000u : 0u) | ((!cfan && tri == 0u && sc2.x != 0.0 && sc2.y != 0.0) ? 0x20000u : 0u);
    else if ((p.flags & DS_PF_TEX_ALPHA) == 0u) v_edge = vec3(0.0);
    v_tex.w |= int(ew);
  }
  v_rgb = vec3(float(vt.r), float(vt.g), float(vt.b));
  v_st = vec2(float(vt.s), float(vt.t)) - st_off;
  // Fog by vertex (DS_FF2_VFOG, vk_lean.cpp Impl::vfog): the density at the vertex's own depth (a fan's centre: at
  // its mean), interpolated as the depth is. The table is linear between entries, so a polygon that lies within one
  // step of it is fogged as the DS fogs it; a large one that runs across steps where the slope changes (water to the
  // horizon) takes the fog in a straight line between its vertices, up to 8 of 63 levels early on Legend of Kay's sea.
  float fk = ((pc.f.flags2 & DS_FF2_VFOG) != 0u && (p.attr & 0x8000u) != 0u) ? 1.0 - fog_density(uint(z)) * 0.0078125 : 1.0;
  v_z = z;
  v_zp = z;
  v_fogn = fk;
  v_fogp = fk;
#ifdef DS_V3D
  v_rgb = v_rgb * 0.125 + (1.0 + 1.0 / 64.0);
  const int up = up_shift(p.flags);
  v_st = (v_st + 0.03125) * (0.0625 * float(1 << up));
  const bool tex = (p.flags & DS_PF_TEXTURED) != 0u;
  v_or = tex ? 0u : 0x1F7FFFu;
  v_fogb = float((v_tex.z >> 7) & 1);
  if (tex) v_pb >>= 4 - up; else { v_pb = ivec4(0); v_wrap = ivec4(0); v_tex.xy = ivec2(0); }   // the arena's first texel, read for nothing
#endif
}
