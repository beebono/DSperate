#version 450
// present.vert for Broadcom's V3D (present_v3d.frag): the same quad, with the source position in texels, so the
// fragment stage does not work it out from the panel pixel.
layout(push_constant) uniform P { ivec4 rect; uvec4 a; uvec4 b; vec4 s; } pc;   // as present.vert's, but s.xy: texels a panel pixel
layout(location = 0) noperspective out vec2 v;
layout(location = 1) noperspective out vec2 w;   // a screen filter's place in its pattern (KIND 8), and in the picture
layout(location = 2) noperspective out vec2 n;

void main() {
  vec2 c = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
  vec2 d = c * vec2(pc.rect.zw);
  v = d * pc.s.xy;
  w = vec2((d.x - 0.5) * uintBitsToFloat(pc.b.z) + pc.s.w, d.y * uintBitsToFloat(pc.b.w));
  n = v * (1.0 / vec2(256.0, 192.0));
  vec2 l = vec2(pc.rect.xy) + d;
  float lw = float(pc.a.z), lh = float(pc.a.w);
  vec2 p;
  if (pc.b.x == 90u)       p = vec2(lh - l.y, l.x);
  else if (pc.b.x == 180u) p = vec2(lw - l.x, lh - l.y);
  else if (pc.b.x == 270u) p = vec2(l.y, lw - l.x);
  else                     p = l;
  gl_Position = vec4(p / vec2(pc.a.xy) * 2.0 - 1.0, 0.0, 1.0);
}
