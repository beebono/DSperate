#version 450
// The present's common cases on a TV for Broadcom's V3D (Raspberry Pi 4; gpu_present.cpp Impl::v3d), whose fragment
// cost is its instruction count: at 1080p present.frag cost it as much as the 3D scene. The same picture (a step of 8
// bits either way): blended seams, and the 3D merge at the layer's scale of a frame that is live, unscrolled and at full
// brightness. Everything else stays present.frag's.
layout(location = 0) noperspective in vec2 v;   // the pixel's centre, in texels of the source
layout(location = 0) out vec4 dst;
layout(std430, binding = 1) readonly buffer Src { uint src[]; };
layout(binding = 4) uniform sampler2DArray frame;
layout(binding = 6) uniform usampler2D layer3d;
layout(binding = 7) uniform sampler2D merged;
layout(push_constant) uniform P { ivec4 rect; uvec4 a; uvec4 b; vec4 s; } pc;
// 0: seams over a screen (b.y: its layer of `frame`), 1: seams over the merged picture; s.xy: texels a panel pixel,
// s.zw: 1 / the source's size, b.zw: panel pixels a texel (floats). 2: the merge, 3: the screen as it is, both by the
// nearest texel; s.xy: DS pixels a panel pixel, s.z: the layer's texels a DS pixel, b.y: the words' place in `src`,
// b.z: the screen's.
layout(constant_id = 0) const uint KIND = 0u;
// The 2D filter (video.filter_2d; gpu_present.cpp Impl::ensure_pre): the screen redrawn at a multiple of its size with its
// steps made into slopes, the way xBR does, in two stages.
// 5: over the screen at its own size, for each corner of a pixel (bottom right, bottom left, top left, top right: a
//    channel) whether an edge cuts it: 1 at 45 degrees, 2 and 4 the two flatter slopes, 8 which neighbour's side is
//    taken (set: the first). b.w: 1 only the 45 degrees.
// 6: over the larger picture: the pixel, or the neighbour across the edge by how much of the texel lies past it. What is
//    taken is the neighbour's screen pixel with its merge word, so a 2D edge over the 3D layer moves as one and
//    the layer itself is never filtered. FEAT (present.frag's): 1 there is a 3D layer, 16 a captured image's coordinates,
//    32 BG0's scroll, 64 a capture's 15 bits, 128 master brightness, 0x1000 colour correction. b.w: the lines' words in `src`.
// 7: 6 where no corner is cut: the pixel as it is.
layout(constant_id = 1) const uint FEAT = 255u;
layout(binding = 8) uniform sampler2D corners;
// The screen filters (video.filter_2d; gpu_present.cpp Impl::screen_filter): the picture 7 made, in linear light, times the
// screen's pattern. The pattern is what the filter makes of a flat grey, by the panel pixel and the grey's level, worked out
// once for a view's size (KIND 11) and read from then on: a pixel is two or three reads, whatever the filter.
layout(binding = 9) uniform sampler2D pattern;
layout(binding = 10) uniform sampler2D small_picture;   // a glow's source
layout(location = 1) noperspective in vec2 w;   // the pattern's place for the darkest level; b.y: from there to the brightest
layout(location = 2) noperspective in vec2 n;   // the picture's

float grey(int x, int y) { return dot(unpackUnorm4x8(src[pc.b.z + uint(y + x)]).bgr, vec3(76.0, 150.0, 29.0)); }

vec4 find_corners() {
  ivec2 q = ivec2(v);
  int x0 = q.x, xl = max(x0 - 1, 0), xr = min(x0 + 1, 255), y0 = q.y * 256, yt = max(q.y - 1, 0) * 256, yb = min(q.y + 1, 191) * 256;
  float E = grey(x0, y0);
  // Named from the bottom right corner: F beside, H below, I across; the other corners' in the next channels.
  vec4 F = vec4(grey(xr, y0), grey(x0, yb), grey(xl, y0), grey(x0, yt)), dEF = abs(F - E);
  if (all(lessThan(min(dEF, dEF.yzwx), vec4(0.5)))) return vec4(0.0);   // no two sides that differ: no corner
  vec4 I = vec4(grey(xr, yb), grey(xl, yb), grey(xl, yt), grey(xr, yt));
  int xll = max(x0 - 2, 0), xrr = min(x0 + 2, 255), ytt = max(q.y - 2, 0) * 256, ybb = min(q.y + 2, 191) * 256;
  vec4 F4 = vec4(grey(xrr, y0), grey(x0, ybb), grey(xll, y0), grey(x0, ytt));
  vec4 I4 = vec4(grey(xrr, yb), grey(xl, ybb), grey(xll, yt), grey(xr, ytt));
  vec4 I5 = vec4(grey(xr, ybb), grey(xll, yb), grey(xl, ytt), grey(xrr, yt));
  vec4 H = F.yzwx, H5 = F4.yzwx, G = I.yzwx, C = I.wxyz;
  vec4 dEI = abs(I - E), dHF = abs(H - F), dFI = abs(F - I);
  vec4 dFI4 = abs(F - I4), dHI5 = abs(H - I5), dFC = abs(F - C), dFF4 = abs(F - F4), dHH5 = abs(H - H5);
  vec4 along = dEI.wxyz + dEI.yzwx + abs(I - H5) + abs(I - F4) + 4.0 * dHF;
  vec4 across = dHF.yzwx + dHI5 + dFI4 + dHF.wxyz + 4.0 * dEI;
  const float T = 12.0;
  vec4 dHG = dFI.yzwx;
  vec4 keep = max(max(step(T, min(dHF.wxyz, dFC)), step(T, min(dHF.yzwx, dHG))),
                  max((1.0 - step(T, dEI)) * max(step(T, min(dFF4, dFI4)), step(T, min(dHH5, dHI5))), 1.0 - step(T, min(dEI.yzwx, dEI.wxyz))));
  vec4 edge = keep * vec4(lessThan(along, across)) * step(0.5, min(dEF, dEF.yzwx));
  vec4 kf = abs(F - G), kh = abs(H - C);
  vec4 flat_ = step(2.0 * kf, kh) * step(0.5, min(dEI.yzwx, abs(F.zwxy - G))), steep = step(2.0 * kh, kf) * step(0.5, min(dEI.wxyz, dFI.wxyz));
  if (pc.b.w == 1u) { flat_ = vec4(0.0); steep = vec4(0.0); }
  return edge * (1.0 + 2.0 * flat_ + 4.0 * steep + 8.0 * step(dEF, dEF.yzwx)) * (1.0 / 255.0);
}

vec3 seen(ivec2 q, uvec4 p) {
  uint at = uint(q.y * 256 + q.x);
  if ((FEAT & 15u) == 9u) {   // blocks of the 3D over the 2D by its alpha: 31 is the 3D as it is, 0 the 2D
    vec3 t = vec3(p.rgb) * (1.0 / 63.0);
    if (p.a != 31u) {
      uint w = src[pc.b.y + at];
      t = p.a == 0u ? unpackUnorm4x8(src[pc.b.z + at]).bgr : mix(vec3(uvec3(w, w >> 6, w >> 12) & 63u) * (1.0 / 63.0), t, float(p.a + 1u) * 0.03125);
    }
    return t;
  }
  uint s = src[pc.b.z + at];
  vec3 u = unpackUnorm4x8(s).bgr;
  if ((FEAT & 1u) == 0u) return u;
  if ((FEAT & 6u) != 0u) {   // blocks without a colour effect: 2 the 3D wherever it has a pixel, 4 where the word says so too
    bool on = p.a != 0u;
    if ((FEAT & 4u) != 0u) on = on && (src[pc.b.y + at] & 0x30000000u) != 0u;
    return on ? vec3(p.rgb) * (1.0 / 63.0) : u;
  }
  uint w = src[pc.b.y + at], op = (w >> 28) & 3u, lt = 0u;
  if ((FEAT & 160u) != 0u) lt = src[pc.b.w + uint(q.y)];
  if ((FEAT & 48u) != 0u) {   // the layer's pixel is not the one here (merge3d_at)
    vec2 away = vec2(0.0);
    if ((FEAT & 16u) != 0u && (w & 0x80000000u) != 0u) { uint xy = src[pc.b.y + 2u * 49152u + at]; away = vec2(float(int(xy & 255u) - q.x), float(int(xy >> 8) - q.y)); }
    else if ((FEAT & 32u) != 0u) away.x = float(int(lt << 3) >> 23);
    vec2 t = v + away;
    p = (t.x < 0.0 || t.x >= 256.0) ? uvec4(0u) : texelFetch(layer3d, clamp(ivec2(t * pc.s.z), ivec2(0), textureSize(layer3d, 0) - 1), 0);
  }
  uint a3 = p.a & 31u;
  vec3 c6 = vec3(p.rgb);
  float low = ((FEAT & 64u) != 0u && (w & 0x40000000u) != 0u) ? 2.0 : 1.0;
  if (op != 3u) {
    bool by = op == 2u;
    vec3 c = vec3(uvec3(w, w >> 6, w >> 12) & 63u);
    float ka = by ? float(a3 + 1u) : float((w >> 18) & 31u), kb = by ? float(31u - a3) : float((w >> 23) & 31u);
    c6 = min(floor((c6 * ka + c * kb) * (by ? 0.03125 : 0.0625) + 0.5), 63.0);
  }
  if ((FEAT & 64u) != 0u) c6 = floor(c6 / low) * low;
  if ((FEAT & 128u) != 0u && op != 3u) c6 = floor((c6 * float(lt & 255u) + float((lt >> 8) & 4095u)) * 0.0625);
  vec3 o = (op == 0u || a3 == 0u) ? u : (c6 * 4.0 + floor(c6 * 0.0625)) * (1.0 / 255.0);
  if ((FEAT & 0x1000u) != 0u) {
    uvec3 k = uvec3(clamp(o * 255.0, 0.0, 255.0) + 0.5) >> 2u;
    o = unpackUnorm4x8(src[2u * 9u * 49152u + (k.r | (k.g << 6) | (k.b << 12))]).bgr;
  }
  return o;
}

vec4 smoothed() {
  ivec2 q = ivec2(v), o = q;
  uvec4 p = (FEAT & 49u) == 1u ? texelFetch(layer3d, ivec2(v * pc.s.z), 0) : uvec4(0u);
  vec4 t = texelFetch(corners, q, 0) * 255.0;
  float m = 0.0;
  if (t != vec4(0.0)) {
    uvec4 c = uvec4(t + 0.5);
    vec2 f = v - vec2(q);
    vec4 X = vec4(f, 1.0 - f), Y = X.yzwx;
    float n = 1.0 / pc.s.x;
    // How much of the texel lies past each corner's edge.
    vec4 k = max(vec4(c & 1u) * ((X + Y - 1.5) * n + 0.5),
             max(vec4((c >> 1) & 1u) * ((0.5 * X + Y - 1.0) * n + 0.5), vec4((c >> 2) & 1u) * ((X + 0.5 * Y - 1.0) * n + 0.5)));
    m = max(max(k.x, k.y), max(k.z, k.w));
    // Its neighbour across: a step right, down, left or up, the first of the corner's two by bit 8.
    uint r = m == k.x ? 0u : m == k.y ? 1u : m == k.z ? 2u : 3u;
    r = (r + 1u - ((c[r] >> 3) & 1u)) & 3u;
    if (m > 0.01) o = clamp(q + ivec2(r == 0u ? 1 : r == 2u ? -1 : 0, r == 1u ? 1 : r == 3u ? -1 : 0), ivec2(0), ivec2(255, 191));
  }
  vec3 a = seen(m >= 0.99 ? o : q, p);
  if (m > 0.01 && m < 0.99) a = mix(a, seen(o, p), m);
  return vec4(a, 1.0);
}

vec3 filtered() {   // FEAT 1: the picture has more than a texel to a DS pixel, 4: brighter by s.z first, 8: levels by their root, 16: the output is not sRGB
  vec2 p = n;
  if ((FEAT & 1u) == 0u) {   // blended over a third of a DS pixel, as they come out of a picture at 3x
    vec2 i = floor(v - 0.5);
    p = (i + 0.5 + clamp((v - i) * 3.0 - 2.5, 0.0, 1.0)) * (1.0 / vec2(256.0, 192.0));
  }
  vec3 c = texture(merged, p).rgb;
  float q = max(c.r, max(c.g, c.b));
  if ((FEAT & 4u) != 0u) c *= min(pc.s.z, 1.0 / max(q, 0.001));   // as far as the brightest of the three goes: each on its own, a light colour turned to another
  if ((FEAT & 8u) != 0u) q = sqrt(q);
  c *= texture(pattern, vec2(w.x + q * uintBitsToFloat(pc.b.y), w.y)).rgb;
  if ((FEAT & 16u) != 0u) { c = sqrt(min(c, 1.0)); c *= 1.13 - 0.13 * c; }   // near enough to sRGB's curve
  return c;
}

float line(float t, float s, float wide) { return clamp((wide * 0.5 - abs(t - round(t))) * s + 0.5, 0.0, 1.0); }   // of a pixel, on the line between two of the DS's
// What filter FEAT makes of a grey: its light over the grey's. s.zw: panel pixels to a DS pixel, b.y: how many levels.
// 3: a portable's LCD, a dark line round each pixel. 4: the DS Lite's, its red, green and blue stripes. 5: a television
// after crt-pi, soft scanlines and a faint mask, as bright as without. 6: one after crt-royale, beams that widen with the
// brightness and a slot mask. Each fades out where a view is too small to show it.
vec3 make_pattern() {
  uvec2 t = uvec2(v);
  uint px = t.x / pc.b.y;
  float q = float(t.x - px * pc.b.y) / float(pc.b.y - 1u), s = pc.s.z, sv = pc.s.w;
  float x = (float(px) + 0.5) / s, y = (float(t.y) + 0.5) / sv;
  if (FEAT == 3u) {
    float k = 0.34 * clamp((s - 1.4) / 1.6, 0.0, 1.0), wide = max(1.0 / s, 0.2);
    float f = 1.0 - k * max(line(x, s, wide), line(y, sv, wide));
    return vec3(pow(f + (1.0 - f) * 0.15 * q, 2.2));   // filtered() makes up for the lines' light
  }
  if (FEAT == 4u) {
    float k = clamp((s - 1.5) / 2.0, 0.0, 1.0), wide = max(1.2 / sv, 0.24);
    vec3 m = 0.725 + 0.275 * cos(6.2831853 * (fract(x) - vec3(0.5, 1.5, 2.5) / 3.0));
    m = 1.0 - k + k * m * (1.0 - 0.62 * line(y, sv, wide));
    m /= 1.0 - k + k * 0.725 * (1.0 - 0.62 * wide);
    return (m * (1.0 - 0.30 * q) + 0.30 * q) * 1.005 + 0.02;   // and the glow, which the picture has in where it is not the pixel's own
  }
  float k = clamp((s - 1.6) / 1.4, 0.0, 1.0), z = floor(y) + 0.5, d = y - z;
  if (FEAT == 5u) {
    vec3 m = (px & 1u) == 0u ? vec3(1.0, 0.9, 1.0) : vec3(0.9, 1.0, 0.9);
    m *= (1.0 - 2.3 * k * d * d) / ((1.0 - 2.3 * k / 12.0) * 0.95);
    return m * (1.0 - 0.4 * q * q) + 0.4 * q * q;
  }
  float a = max(q * q, 0.0001), wide = 0.21 + 0.17 * sqrt(a), e = 1.0 - abs(d);   // the two beams nearest
  float o = mix(1.0, (exp(-0.5 * d * d / (wide * wide)) + exp(-0.5 * e * e / (wide * wide))) / (wide * 2.5066), k);
  uint tri = px / 3u, c = px - tri * 3u;
  vec3 m = vec3(c == 0u ? 1.0 : 0.45, c == 1u ? 1.0 : 0.45, c == 2u ? 1.0 : 0.45);
  m *= (((t.y + (tri & 1u) * 2u) & 3u) == 0u ? 0.8 : 1.0) / (0.6333333 * 0.95);
  float l = 0.35 * min(a * o, 1.0);
  return o * (m * (1.0 - l) + l) * 1.04 + 0.05;   // and the glow
}

vec3 at(float x, float y) { return texture(small_picture, (v + vec2(x, y)) * (1.0 / vec2(256.0, 192.0))).rgb; }
vec3 make_glow() {   // 4: near alone, 6: near and wide
  vec3 a = at(0.0, 0.0), b = at(-2.6, -1.0) + at(1.0, -2.6) + at(2.6, 1.0) + at(-1.0, 2.6);
  if (FEAT == 4u) return sqrt((a * 0.2 + b * 0.2) * 0.4);
  vec3 c = at(-3.5, 4.5) + at(-4.5, -3.5) + at(3.5, -4.5) + at(4.5, 3.5), d = at(-10.0, 0.0) + at(10.0, 0.0) + at(0.0, -10.0) + at(0.0, 10.0);
  return sqrt(a * 0.14 + b * 0.125 + c * 0.055 + d * 0.035);
}
vec3 picture(vec3 c) {   // KIND 9: the DS Lite's own colours, in linear light. FEAT 0x2000: with the glow
  if (KIND == 7u && (FEAT & 0x2000u) == 0u) return c;
  c *= c;
  if (KIND == 9u) c = vec3(dot(c, vec3(0.9235, 0.06975, 0.00675)), dot(c, vec3(0.045, 0.892, 0.063)), dot(c, vec3(0.045, 0.0585, 0.8965)));
  if ((FEAT & 0x2000u) != 0u) { vec3 g = texture(corners, v * (0.5 / vec2(256.0, 192.0))).rgb; c = mix(c, g * g, KIND == 9u ? 0.0196 : 0.0476); }
  return sqrt(c);
}

void main() {
  if (KIND == 8u) { dst = vec4(filtered(), 1.0); return; }
  if (KIND == 10u) { dst = vec4(make_glow(), 1.0); return; }
  if (KIND == 11u) { dst = vec4(make_pattern(), 1.0); return; }
  if (KIND == 5u) { dst = find_corners(); return; }
  if (KIND == 6u) { dst = smoothed(); return; }
  if (KIND == 7u || KIND == 9u) { vec3 c = seen(ivec2(v), (FEAT & 49u) == 1u ? texelFetch(layer3d, ivec2(v * pc.s.z), 0) : uvec4(0u)); dst = vec4(picture(c), 1.0); return; }
  if (KIND < 2u) {
    // seam_px / seam_merged: the texel under the pixel's first corner, and past its edge the next one by the part of
    // the pixel that lies there; the sampler weighs the two.
    vec2 a = v - pc.s.xy * 0.5, f = floor(a);
    vec2 w = clamp((a - f - 1.0) * uintBitsToFloat(pc.b.zw) + 1.0, 0.0, 1.0);
    vec2 t = (f + 0.5 + w) * pc.s.zw;
    dst = KIND == 0u ? texture(frame, vec3(t, uintBitsToFloat(pc.b.y))) : texture(merged, t);
    return;
  }
  ivec2 q = ivec2(v);
  uint at = uint(q.y * 256 + q.x);
  if (KIND == 3u) { dst = unpackUnorm4x8(src[pc.b.z + at]).bgra; return; }
  // merge_texel: the three reads at once, then min((T * ka + C * kb + round) >> shift, 63).
  uvec4 p = texelFetch(layer3d, ivec2(v * pc.s.z), 0);
  uint w = src[pc.b.y + at], s = src[pc.b.z + at];
  uint a3 = p.a & 31u, op = (w >> 28) & 3u;
  vec3 c6 = vec3(p.rgb);
  if (op != 3u) {
    bool by = op == 2u;
    vec3 c = vec3(uvec3(w, w >> 6, w >> 12) & 63u);
    float ka = by ? float(a3 + 1u) : float((w >> 18) & 31u), kb = by ? float(31u - a3) : float((w >> 23) & 31u);
    c6 = min(floor((c6 * ka + c * kb) * (by ? 0.03125 : 0.0625) + 0.5), 63.0);
  }
  vec4 u = unpackUnorm4x8(s).bgra;
  dst = (op == 0u || a3 == 0u) ? u : vec4((c6 * 4.0 + floor(c6 * 0.0625)) * (1.0 / 255.0), 1.0);
}
