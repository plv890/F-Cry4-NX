#version 460
// fc3-switch FSR1 for deko3d: the rectangle both FSR passes draw, a 4-vertex triangle strip from gl_VertexID (no
// vertex buffer). destino = its corners in clip space (x0, y0, x1, y1; y up, as every deko3d pass here).
layout(std140, binding = 0) uniform FsrRect { vec4 destino; } r;
void main() {
  vec2 t = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));
  gl_Position = vec4(mix(r.destino.xy, r.destino.zw, t), 0.0, 1.0);
}
