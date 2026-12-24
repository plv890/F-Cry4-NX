#version 460
// fc3-switch FSR1 RCAS (robust contrast adaptive sharpening) for deko3d / uam. A plain GLSL re-implementation of the
// algorithm in AMD FidelityFX FSR 1.0 (MIT, see LICENSE-FSR1.txt beside this file), fp32 path.
//
// Input: EASU's output (same size as the output rectangle), read with texelFetch (no filtering; the coordinates are
// clamped to the image so the border pixels do not read outside it). Output alpha is 1.
//
// Uniforms (fragment UBO binding 0, std140), written by fsr_deko.cpp (FsrConstantesRcas):
//   p.x   exp2(-sharpness_in_stops): 1 = strongest, 0.25 = two stops softer
//   p.yz  the top-left pixel of the output rectangle in the render target
//   p.w   1 = RCAS's noise attenuation (FSR_RCAS_DENOISE), 0 = off
//
// Cross-shaped neighbourhood:
//     b
//   d e f
//     h
layout(std140, binding = 0) uniform FsrRcas { vec4 p; } u;
layout(binding = 0) uniform sampler2D origen;
layout(location = 0) out vec4 o;

// Largest negative lobe that keeps the 5-tap filter from going past the neighbourhood's range.
const float kLimite = 0.25 - (1.0 / 16.0);

float Luma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }

void main() {
  ivec2 ip = ivec2(gl_FragCoord.xy) - ivec2(u.p.yz);
  ivec2 limite = textureSize(origen, 0) - ivec2(1);
  vec3 b = texelFetch(origen, clamp(ip + ivec2(0, -1), ivec2(0), limite), 0).rgb;
  vec3 d = texelFetch(origen, clamp(ip + ivec2(-1, 0), ivec2(0), limite), 0).rgb;
  vec3 e = texelFetch(origen, clamp(ip, ivec2(0), limite), 0).rgb;
  vec3 f = texelFetch(origen, clamp(ip + ivec2(1, 0), ivec2(0), limite), 0).rgb;
  vec3 h = texelFetch(origen, clamp(ip + ivec2(0, 1), ivec2(0), limite), 0).rgb;

  vec3 min4 = min(min(b, d), min(f, h));
  vec3 max4 = max(max(b, d), max(f, h));
  // The lobe (per channel) that would take the center to 0 or to 1, whichever comes first; the weakest wins.
  vec3 hasta_min = min(min4, e) / max(4.0 * max4, vec3(1.0e-8));
  vec3 hasta_max = (1.0 - max(max4, e)) / min(4.0 * min4 - 4.0, vec3(-1.0e-8));
  vec3 lobulos = max(-hasta_min, hasta_max);
  float lobulo = max(-kLimite, min(max(max(lobulos.r, lobulos.g), lobulos.b), 0.0)) * u.p.x;

  // Noise attenuation: less sharpening where the center stands out of a flat neighbourhood.
  float lb = Luma(b), ld = Luma(d), le = Luma(e), lf = Luma(f), lh = Luma(h);
  float rango = max(max(max(lb, ld), max(le, lf)), lh) - min(min(min(lb, ld), min(le, lf)), lh);
  float ruido = clamp(abs(0.25 * (lb + ld + lf + lh) - le) / max(rango, 1.0e-8), 0.0, 1.0);
  lobulo *= mix(1.0, 1.0 - 0.5 * ruido, u.p.w);

  o = vec4((lobulo * (b + d + f + h) + e) / (4.0 * lobulo + 1.0), 1.0);
}
