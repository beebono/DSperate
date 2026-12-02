#version 450
// Edge marking by tile, first step (vk_lean.cpp, Impl::mark_tiles; after melonds-nano's 3DEdgeBlockFS, GPLv3):
// one fragment a DS pixel, giving the polygon id its block of the id image holds (lean.frag's o_id, bits 0-5), or
// 255 where the block holds more than one. lean_mark_tile.vert reads these and draws the marking pass on the
// tiles where ids change alone: a pixel is marked against a neighbour of another id, one DS pixel away at most,
// so a tile whose blocks and the blocks around it all hold one id marks nothing.
layout(binding = 0) uniform highp usampler2D ids;
layout(push_constant) uniform PC { uint clear_word; uint width; uint dispcnt; uint size; uint image; } pc;   // lean_mark.frag's, and the image's size
layout(location = 0) out uint o_blk;
void main() {
  int s = int(pc.size & 0xFFFFu) / 256;   // raster pixels a DS pixel in this frame
  ivec2 org = ivec2(gl_FragCoord.xy) * s;
  uint ref = texelFetch(ids, org, 0).r & 0x3Fu;
  bool mixed = false;
  if ((s & 1) == 0) {
    // Each gather reads the 2x2 texels around the corner it is given: a quarter of the fetches.
    vec2 inv = 1.0 / vec2(float(pc.image & 0xFFFFu), float(pc.image >> 16));
    for (int y = 0; y < s; y += 2)
      for (int x = 0; x < s; x += 2) {
        uvec4 g = textureGather(ids, (vec2(org + ivec2(x, y)) + 1.0) * inv, 0) & 0x3Fu;
        mixed = mixed || any(notEqual(g, uvec4(ref)));
      }
  } else {
    for (int y = 0; y < s; ++y)
      for (int x = 0; x < s; ++x) mixed = mixed || (texelFetch(ids, org + ivec2(x, y), 0).r & 0x3Fu) != ref;
  }
  o_blk = mixed ? 255u : ref;
}
