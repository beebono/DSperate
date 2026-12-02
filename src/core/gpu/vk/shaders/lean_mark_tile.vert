#version 450
// Edge marking by tile, second step (after melonds-nano's 3DEdgeTileVS, GPLv3): the marking pass drawn as one quad
// per tile of 4x4 DS pixels (64x48 instances of a 4-vertex strip) in place of the whole frame. `blk` is
// lean_blk.frag's picture: the id of each DS pixel's block, 255 for a block of several. A tile whose 16 blocks and
// the ring of blocks around them all hold the same id has no pixel to mark (lean_mark.frag marks against a
// neighbour of another id, a DS pixel away at most): its quad goes outside the clip volume and the fragment stage
// never runs there. Past the frame's edge the neighbour is the rear plane, whose id the frame's border tiles are
// held against; the gathers clamp there.
layout(binding = 2) uniform highp usampler2D blk;
layout(push_constant) uniform PC { uint clear_word; uint width; uint dispcnt; uint size; uint image; } pc;   // size: the frame's, image: the attachment's (a frame at a lower scale fills its corner)
const int TILE = 4, TILES_W = 256 / TILE, TILES_H = 192 / TILE;
void main() {
  ivec2 tile = ivec2(gl_InstanceIndex % TILES_W, gl_InstanceIndex / TILES_W);
  ivec2 org = tile * TILE;
  uint ref = texelFetch(blk, org, 0).r;
  bool edge = ref == 255u;
  if (tile.x == 0 || tile.y == 0 || tile.x == TILES_W - 1 || tile.y == TILES_H - 1) edge = edge || ref != (pc.clear_word & 0x3Fu);
  // The blocks from org - 1 to org + TILE: each gather reads the 2x2 around the corner it is given.
  const vec2 inv = vec2(1.0 / 256.0, 1.0 / 192.0);
  for (int y = 0; y < TILE + 2; y += 2)
    for (int x = 0; x < TILE + 2; x += 2) edge = edge || any(notEqual(textureGather(blk, vec2(org + ivec2(x, y)) * inv, 0), uvec4(ref)));
  if (!edge) { gl_Position = vec4(2.0, 2.0, 2.0, 1.0); return; }
  ivec2 c = ivec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
  vec2 frame = vec2(float(pc.size & 0xFFFFu), float(pc.size >> 16)), image = vec2(float(pc.image & 0xFFFFu), float(pc.image >> 16));
  vec2 p = vec2(tile + c) / vec2(float(TILES_W), float(TILES_H)) * frame / image;
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
