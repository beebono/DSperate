#version 450
// The 1x record of a frame drawn above 1x (vk_lean.cpp, Impl::down): of the
// texels each DS pixel covers, the one under its centre, whole (no filter:
// the record is packed colour and alpha). `scale2` is the frame's scale in
// half units, so a DS pixel's centre (x + 1/2) lands on texel
// floor((2x + 1) * scale2 / 4): 2x + 1 at 2x, 4x + 2 at 4x, 1, 3, 6, 8 ... at 2.5x.
layout(binding = 0) uniform usampler2D rec;
layout(push_constant) uniform PC { uint scale2; } pc;
layout(location = 0) out uint o;
void main() { o = texelFetch(rec, (ivec2(gl_FragCoord.xy) * 2 + 1) * int(pc.scale2) / 4, 0).r; }
