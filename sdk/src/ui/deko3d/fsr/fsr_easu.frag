#version 460
// fc3-switch FSR1 EASU (edge adaptive spatial upsampling) for deko3d / uam. A plain GLSL re-implementation of the
// algorithm in AMD FidelityFX FSR 1.0 (MIT, see LICENSE-FSR1.txt beside this file), fp32 path.
//
// Input: an LDR, perceptual-space (gamma / sRGB-encoded) RGB image, sampled with a CLAMP-TO-EDGE sampler (gather
// ignores the filter). Output: one pixel of the upscaled image; alpha is 1.
//
// Uniforms (fragment UBO binding 0, std140), written by fsr_deko.cpp (FsrConstantesEasu):
//   con0.xy  input viewport / output size              con0.zw  0.5 * con0.xy - 0.5
//   con1.xy  1 / input texture size                    con1.zw  ( 1, -1) / input texture size
//   con2.xy  (-1, 2) / input texture size              con2.zw  ( 1,  2) / input texture size
//   con3.xy  ( 0, 4) / input texture size
//   salida.xy  the top-left pixel of the output rectangle in the render target (the pass may draw into a part of it)
//
// Neighbourhood of the resolve point (f = the input texel at floor(pp)), 12 taps from 4 gathers:
//         b c
//       e f g h
//       i j k l
//         n o
layout(std140, binding = 0) uniform FsrEasu {
  vec4 con0;
  vec4 con1;
  vec4 con2;
  vec4 con3;
  vec4 salida;
} u;
layout(binding = 0) uniform sampler2D origen;
layout(location = 0) out vec4 o;

// A cheap luma (2x the usual r/4 + g/2 + b/4): only its differences matter.
float Luma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }

// Edge direction and strength of one of the 4 bilinear quadrants around the resolve point, weighted by that
// quadrant's bilinear weight w. a, l, m, r, d: the lumas above, left of, at, right of and below its corner texel.
void Cuadrante(inout vec2 dir, inout float largo, float w, float a, float l, float m, float r, float d) {
  float dx = r - l;
  float maxx = max(abs(r - m), abs(m - l));
  float lx = clamp(abs(dx) / max(maxx, 1.0e-8), 0.0, 1.0);
  float dy = d - a;
  float maxy = max(abs(d - m), abs(m - a));
  float ly = clamp(abs(dy) / max(maxy, 1.0e-8), 0.0, 1.0);
  dir += vec2(dx, dy) * w;
  largo += (lx * lx + ly * ly) * w;
}

// The windowed, edge-rotated and stretched Lanczos-2 approximation for one tap.
void Tap(inout vec3 suma, inout float peso, vec2 desp, vec2 dir, vec2 escala, float lobulo, float corte, vec3 c) {
  vec2 v = vec2(dot(desp, dir), dot(desp, vec2(-dir.y, dir.x))) * escala;
  float d2 = min(dot(v, v), corte);
  float base = 0.4 * d2 - 1.0;  // window: (2/5 d2 - 1)^2, rescaled to 1 at 0
  base = (25.0 / 16.0) * (base * base) - (25.0 / 16.0 - 1.0);
  float lob = lobulo * d2 - 1.0;  // lobe: (lobulo d2 - 1)^2
  float w = base * (lob * lob);
  suma += c * w;
  peso += w;
}

void main() {
  vec2 ip = floor(gl_FragCoord.xy) - u.salida.xy;
  vec2 pp = ip * u.con0.xy + u.con0.zw;  // input position, texel centers at integers
  vec2 fp = floor(pp);
  pp -= fp;

  // Gather corners (texture coordinates). textureGather returns x = (left, bottom), y = (right, bottom),
  // z = (right, top), w = (left, top) of the 2x2 texels around the point; row 0 is the top (OriginUpperLeft).
  vec2 p0 = fp * u.con1.xy + u.con1.zw;  // rows f-2..f-1, columns f..f+1: b c on the bottom row
  vec2 p1 = p0 + u.con2.xy;              // e f / i j
  vec2 p2 = p0 + u.con2.zw;              // g h / k l
  vec2 p3 = p0 + u.con3.xy;              // rows f+2..f+3: n o on the top row
  vec4 r0 = textureGather(origen, p0, 0), g0 = textureGather(origen, p0, 1), b0 = textureGather(origen, p0, 2);
  vec4 r1 = textureGather(origen, p1, 0), g1 = textureGather(origen, p1, 1), b1 = textureGather(origen, p1, 2);
  vec4 r2 = textureGather(origen, p2, 0), g2 = textureGather(origen, p2, 1), b2 = textureGather(origen, p2, 2);
  vec4 r3 = textureGather(origen, p3, 0), g3 = textureGather(origen, p3, 1), b3 = textureGather(origen, p3, 2);

  vec3 cb = vec3(r0.x, g0.x, b0.x), cc = vec3(r0.y, g0.y, b0.y);
  vec3 ci = vec3(r1.x, g1.x, b1.x), cj = vec3(r1.y, g1.y, b1.y), cf = vec3(r1.z, g1.z, b1.z), ce = vec3(r1.w, g1.w, b1.w);
  vec3 ck = vec3(r2.x, g2.x, b2.x), cl = vec3(r2.y, g2.y, b2.y), ch = vec3(r2.z, g2.z, b2.z), cg = vec3(r2.w, g2.w, b2.w);
  vec3 co = vec3(r3.z, g3.z, b3.z), cn = vec3(r3.w, g3.w, b3.w);

  float lb = Luma(cb), lc = Luma(cc), le = Luma(ce), lf = Luma(cf), lg = Luma(cg), lh = Luma(ch);
  float li = Luma(ci), lj = Luma(cj), lk = Luma(ck), ll = Luma(cl), ln = Luma(cn), lo = Luma(co);

  // Edge direction and length, bilinearly mixed from the 4 quadrants (corner texels f, g, j, k).
  vec2 dir = vec2(0.0);
  float largo = 0.0;
  Cuadrante(dir, largo, (1.0 - pp.x) * (1.0 - pp.y), lb, le, lf, lg, lj);
  Cuadrante(dir, largo, pp.x * (1.0 - pp.y), lc, lf, lg, lh, lk);
  Cuadrante(dir, largo, (1.0 - pp.x) * pp.y, lf, li, lj, lk, ln);
  Cuadrante(dir, largo, pp.x * pp.y, lg, lj, lk, ll, lo);

  float dir2 = dot(dir, dir);
  dir = dir2 < (1.0 / 32768.0) ? vec2(1.0, 0.0) : dir * inversesqrt(dir2);
  largo *= 0.5;
  largo *= largo;  // 0 = no edge, 1 = strong edge
  // Stretch along the edge (1 on axis, sqrt(2) on diagonals) and shrink across it, by edge strength.
  float estiramiento = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
  vec2 escala = vec2(1.0 + (estiramiento - 1.0) * largo, 1.0 - 0.5 * largo);
  // Negative lobe: 0.5 (soft) without edges, 0.21 on strong edges; the kernel is cut at its first zero.
  float lobulo = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * largo;
  float corte = 1.0 / lobulo;

  vec3 suma = vec3(0.0);
  float peso = 0.0;
  Tap(suma, peso, vec2(0.0, -1.0) - pp, dir, escala, lobulo, corte, cb);
  Tap(suma, peso, vec2(1.0, -1.0) - pp, dir, escala, lobulo, corte, cc);
  Tap(suma, peso, vec2(-1.0, 0.0) - pp, dir, escala, lobulo, corte, ce);
  Tap(suma, peso, vec2(0.0, 0.0) - pp, dir, escala, lobulo, corte, cf);
  Tap(suma, peso, vec2(1.0, 0.0) - pp, dir, escala, lobulo, corte, cg);
  Tap(suma, peso, vec2(2.0, 0.0) - pp, dir, escala, lobulo, corte, ch);
  Tap(suma, peso, vec2(-1.0, 1.0) - pp, dir, escala, lobulo, corte, ci);
  Tap(suma, peso, vec2(0.0, 1.0) - pp, dir, escala, lobulo, corte, cj);
  Tap(suma, peso, vec2(1.0, 1.0) - pp, dir, escala, lobulo, corte, ck);
  Tap(suma, peso, vec2(2.0, 1.0) - pp, dir, escala, lobulo, corte, cl);
  Tap(suma, peso, vec2(0.0, 2.0) - pp, dir, escala, lobulo, corte, cn);
  Tap(suma, peso, vec2(1.0, 2.0) - pp, dir, escala, lobulo, corte, co);

  // Deringing: clamp to the 2x2 around the resolve point.
  vec3 minimo = min(min(cf, cg), min(cj, ck));
  vec3 maximo = max(max(cf, cg), max(cj, ck));
  o = vec4(clamp(suma / peso, minimo, maximo), 1.0);
}
