// fc3-switch: FSR1 on deko3d. See fsr_deko.h and docs/FSR-DEKO3D.md.
//
// TODO(fsr) integration points (nothing here is wired in yet):
//  - Build: add this file to the Switch SDK sources (sdk/src/ui/CMakeLists or the deko3d source list) and run
//    generar_inl.py from CMake (or keep fsr_shaders.inl committed and check it with `generar_inl.py --comprobar`).
//  - Owner: RenderDk (sdk/src/x360/deko) creates one EscaladorFsr after its own shaders (same Compilador and Nucleo
//    as kFsColorAZ & co. in destinos.cpp) and reserves the 2 image + 1 sampler descriptor slots in its tables.
//  - Call site: where FC3's scene ends and the HUD begins (docs/DEKO3D-PLAN.md, "Resolution plan"), with the
//    scene's color target created at the reduced size; afterwards RenderDk::OlvidarEstado() (this rebinds the render
//    target, shaders and state) and its barrier flags (AntesDe3D's trabajo_3d_sin_barrera_ & co.) stay valid:
//    Escalar ends with ordinary draws into the HUD's target.
//  - Debug overrides: like fc3_debug_shader_overrides (destinos.cpp), Inicializar could read
//    debug-shaders/fsr_easu.frag / fsr_rcas.frag beside the NRO; not done here to keep the API small.

#include "fsr_deko.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rex::deko3d::fsr {
namespace {

#include "fsr_shaders.inl"

bool CompilarYCargar(Nucleo& nucleo, Compilador& compilador, DkShader& shader, bool vertices, const char* glsl,
                     const char* nombre) {
  Compilador::Resultado r = compilador.Compilar(vertices, glsl);
  if (!r.ok) {
    Registro("[fsr] el shader %s no compila: %s", nombre, r.log.c_str());
    return false;
  }
  return nucleo.CargarShader(shader, r.dksh, nombre);
}

// Pixel rectangle -> clip-space corners (x0, y0, x1, y1), y up (nucleo.h: clip-space y points up in deko3d 0.5.0).
void RectanguloClip(float out[4], uint32_t x, uint32_t y, uint32_t ancho, uint32_t alto, uint32_t destino_ancho,
                    uint32_t destino_alto) {
  out[0] = float(x) / float(destino_ancho) * 2.0f - 1.0f;
  out[1] = 1.0f - float(y) / float(destino_alto) * 2.0f;
  out[2] = float(x + ancho) / float(destino_ancho) * 2.0f - 1.0f;
  out[3] = 1.0f - float(y + alto) / float(destino_alto) * 2.0f;
}

void EstadoOpacoSinProfundidad(DkCmdBuf c) {
  DkRasterizerState rs;
  dkRasterizerStateDefaults(&rs);
  rs.cullMode = DkFace_None;
  DkColorState cs;
  dkColorStateDefaults(&cs);
  dkColorStateSetBlendEnable(&cs, 0, false);
  DkColorWriteState cws;
  dkColorWriteStateDefaults(&cws);
  DkDepthStencilState ds;
  dkDepthStencilStateDefaults(&ds);
  ds.depthTestEnable = false;
  ds.depthWriteEnable = false;
  dkCmdBufBindRasterizerState(c, &rs);
  dkCmdBufBindColorState(c, &cs);
  dkCmdBufBindColorWriteState(c, &cws);
  dkCmdBufBindDepthStencilState(c, &ds);
}

}  // namespace

void ConstantesEasu(float con[16], float entrada_ancho, float entrada_alto, float textura_ancho, float textura_alto,
                    float salida_ancho, float salida_alto) {
  const float rx = 1.0f / textura_ancho, ry = 1.0f / textura_alto;
  // con0: output pixel -> input position with texel centers at integers.
  con[0] = entrada_ancho / salida_ancho;
  con[1] = entrada_alto / salida_alto;
  con[2] = 0.5f * con[0] - 0.5f;
  con[3] = 0.5f * con[1] - 0.5f;
  // con1: the first gather (b c) from the input texel; con2/con3: the other three from it (fsr_easu.frag).
  con[4] = rx;
  con[5] = ry;
  con[6] = rx;
  con[7] = -ry;
  con[8] = -rx;
  con[9] = 2.0f * ry;
  con[10] = rx;
  con[11] = 2.0f * ry;
  con[12] = 0.0f;
  con[13] = 4.0f * ry;
  con[14] = 0.0f;
  con[15] = 0.0f;
}

float ConstanteRcas(float reduccion_paradas) { return std::exp2(-std::max(reduccion_paradas, 0.0f)); }

bool EscaladorFsr::Inicializar(Nucleo& nucleo, Compilador& compilador, const ConfigFsr& config) {
  Destruir();
  nucleo_ = &nucleo;
  config_ = config;
  valido_ = CompilarYCargar(nucleo, compilador, vs_, true, kFsrVs, "fsr: rectangulo") &&
            CompilarYCargar(nucleo, compilador, fs_easu_, false, kFsrEasuFs, "fsr: easu") &&
            CompilarYCargar(nucleo, compilador, fs_rcas_, false, kFsrRcasFs, "fsr: rcas");
  Registro("[fsr] %s", valido_ ? "EASU y RCAS listos" : "no disponible: se escala por otro camino");
  return valido_;
}

void EscaladorFsr::Destruir() {
  if (nucleo_ && memoria_intermedia_) {
    nucleo_->LiberarImagenLuego(memoria_intermedia_);
    // TODO(fsr): LiberarImagenLuego needs an open slot to know when the GPU is done; at shutdown the owner calls this
    // before Nucleo::Destruir, which frees the whole heap anyway.
  }
  memoria_intermedia_ = {};
  intermedia_ancho_ = intermedia_alto_ = 0;
  valido_ = false;
}

bool EscaladorFsr::AsegurarIntermedia(uint32_t ancho, uint32_t alto) {
  if (memoria_intermedia_ && intermedia_ancho_ == ancho && intermedia_alto_ == alto) {
    return true;
  }
  if (memoria_intermedia_) {
    nucleo_->LiberarImagenLuego(memoria_intermedia_);  // the GPU may still read the old one this slot
    memoria_intermedia_ = {};
  }
  DkImageLayoutMaker m;
  dkImageLayoutMakerDefaults(&m, nucleo_->dispositivo());
  m.flags = DkImageFlags_UsageRender | (config_.compresion_intermedia ? uint32_t(DkImageFlags_HwCompression) : 0u);
  m.format = config_.formato_intermedio;
  m.dimensions[0] = ancho;
  m.dimensions[1] = alto;
  ArreglarTamanoDeTesela(m, alto);
  DkImageLayout disposicion;
  dkImageLayoutInitialize(&disposicion, &m);
  const uint64_t bytes = dkImageLayoutGetSize(&disposicion);
  if (bytes >= (1ull << 31)) {
    return false;
  }
  memoria_intermedia_ = nucleo_->ReservarImagen(uint32_t(bytes), dkImageLayoutGetAlignment(&disposicion));
  if (!memoria_intermedia_) {
    return false;
  }
  dkImageInitialize(&intermedia_, &disposicion, memoria_intermedia_.bloque, memoria_intermedia_.offset);
  intermedia_ancho_ = ancho;
  intermedia_alto_ = alto;
  ++estadisticas_.recreaciones;
  Registro("[fsr] imagen intermedia %ux%u (%u KB)", ancho, alto, uint32_t(bytes >> 10));
  return true;
}

void EscaladorFsr::Pasada(DkCmdBuf c, const DkShader& fs, const float* constantes, uint32_t bytes_constantes,
                          uint32_t imagen, const DkImageView& destino, uint32_t destino_ancho, uint32_t destino_alto,
                          uint32_t x, uint32_t y, uint32_t ancho, uint32_t alto) {
  // Vertex UBO (the rectangle) and fragment UBO (the constants) in one reservation, each at the UBO alignment.
  const uint32_t desplazamiento_fs = DK_UNIFORM_BUF_ALIGNMENT;
  const Subida ubo = nucleo_->Reservar(desplazamiento_fs + bytes_constantes, DK_UNIFORM_BUF_ALIGNMENT);
  // (Escalar checked the ring has room for both passes before recording anything.)
  float rect[4];
  RectanguloClip(rect, x, y, ancho, alto, destino_ancho, destino_alto);
  std::memcpy(ubo.cpu, rect, sizeof(rect));
  std::memcpy(ubo.cpu + desplazamiento_fs, constantes, bytes_constantes);

  dkCmdBufBindRenderTarget(c, &destino, nullptr);
  const DkViewport vp = {0, 0, float(destino_ancho), float(destino_alto), 0, 1};
  const DkScissor tijera = {x, y, ancho, alto};
  dkCmdBufSetViewports(c, 0, &vp, 1);
  dkCmdBufSetScissors(c, 0, &tijera, 1);
  EstadoOpacoSinProfundidad(c);
  dkCmdBufBindVtxAttribState(c, nullptr, 0);
  dkCmdBufBindVtxBufferState(c, nullptr, 0);
  const DkShader* par[] = {&vs_, &fs};
  dkCmdBufBindShaders(c, DkStageFlag_GraphicsMask, par, 2);
  dkCmdBufBindUniformBuffer(c, DkStage_Vertex, 0, ubo.gpu, sizeof(rect));
  dkCmdBufBindUniformBuffer(c, DkStage_Fragment, 0, ubo.gpu + desplazamiento_fs, bytes_constantes);
  const DkResHandle h = dkMakeTextureHandle(imagen, config_.ranuras.sampler);
  dkCmdBufBindTextures(c, DkStage_Fragment, 0, &h, 1);
  dkCmdBufDraw(c, DkPrimitive_TriangleStrip, 4, 1, 0, 0);
}

bool EscaladorFsr::Escalar(DkCmdBuf c, const ParametrosFsr& entrada) {
  ParametrosFsr p = entrada;
  if (p.entrada_ancho == 0 || p.entrada_alto == 0) {
    p.entrada_ancho = p.textura_ancho;
    p.entrada_alto = p.textura_alto;
  }
  if (p.salida_ancho == 0 || p.salida_alto == 0) {
    p.salida_x = p.salida_y = 0;
    p.salida_ancho = p.destino_ancho;
    p.salida_alto = p.destino_alto;
  }
  const bool rcas = p.reduccion_nitidez >= 0.0f;
  const uint32_t ubo_por_pasada = 2 * DK_UNIFORM_BUF_ALIGNMENT;  // rectangle + constants (both <= 256 bytes)
  if (!valido_ || !p.origen || !p.destino || !p.textura_ancho || !p.textura_alto || !p.destino_ancho ||
      !p.destino_alto || p.entrada_ancho > p.textura_ancho || p.entrada_alto > p.textura_alto ||
      p.salida_x + p.salida_ancho > p.destino_ancho || p.salida_y + p.salida_alto > p.destino_alto ||
      nucleo_->SubidaLibre() < (rcas ? 2 : 1) * ubo_por_pasada + DK_UNIFORM_BUF_ALIGNMENT ||
      (rcas && !AsegurarIntermedia(p.salida_ancho, p.salida_alto))) {
    ++estadisticas_.omitidos;
    return false;
  }

  // Descriptors: the scene, the intermediate image, the sampler (gather reads 2x2 texels: clamp so the border
  // pixels repeat the edge instead of wrapping to the other side).
  DkImageDescriptor d;
  dkImageDescriptorInitialize(&d, p.origen, false, false);
  dkCmdBufPushData(c, nucleo_->DescriptoresImagen() + config_.ranuras.imagen_origen * sizeof(d), &d, sizeof(d));
  DkImageView vista_intermedia;
  if (rcas) {
    dkImageViewDefaults(&vista_intermedia, &intermedia_);
    DkImageDescriptor di;
    dkImageDescriptorInitialize(&di, &vista_intermedia, false, false);
    dkCmdBufPushData(c, nucleo_->DescriptoresImagen() + config_.ranuras.imagen_intermedia * sizeof(di), &di,
                     sizeof(di));
  }
  {
    DkSampler s;
    dkSamplerDefaults(&s);
    s.minFilter = s.magFilter = DkFilter_Linear;
    s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
    DkSamplerDescriptor sd;
    dkSamplerDescriptorInitialize(&sd, &s);
    dkCmdBufPushData(c, nucleo_->DescriptoresSampler() + config_.ranuras.sampler * sizeof(sd), &sd, sizeof(sd));
  }
  // The scene's draws end before it is sampled, and the texture units see the new descriptors.
  dkCmdBufBarrier(c, DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);

  float easu[20];
  ConstantesEasu(easu, float(p.entrada_ancho), float(p.entrada_alto), float(p.textura_ancho), float(p.textura_alto),
                 float(p.salida_ancho), float(p.salida_alto));
  if (rcas) {
    // EASU into the intermediate image (its own origin), RCAS from it into the target's rectangle.
    easu[16] = easu[17] = easu[18] = easu[19] = 0.0f;
    Pasada(c, fs_easu_, easu, sizeof(easu), config_.ranuras.imagen_origen, vista_intermedia, p.salida_ancho,
           p.salida_alto, 0, 0, p.salida_ancho, p.salida_alto);
    dkCmdBufBarrier(c, DkBarrier_Fragments, DkInvalidateFlags_Image);
    const float rcas_con[4] = {ConstanteRcas(p.reduccion_nitidez), float(p.salida_x), float(p.salida_y),
                               config_.reducir_ruido ? 1.0f : 0.0f};
    Pasada(c, fs_rcas_, rcas_con, sizeof(rcas_con), config_.ranuras.imagen_intermedia, *p.destino,
           p.destino_ancho, p.destino_alto, p.salida_x, p.salida_y, p.salida_ancho, p.salida_alto);
  } else {
    easu[16] = float(p.salida_x);
    easu[17] = float(p.salida_y);
    easu[18] = easu[19] = 0.0f;
    Pasada(c, fs_easu_, easu, sizeof(easu), config_.ranuras.imagen_origen, *p.destino, p.destino_ancho,
           p.destino_alto, p.salida_x, p.salida_y, p.salida_ancho, p.salida_alto);
  }
  ++estadisticas_.escalados;
  return true;
}

bool EscaladorFsr::Escalar(DkCmdBuf c, const DkImageView& origen, uint32_t ancho_entrada, uint32_t alto_entrada,
                           const DkImageView& destino, uint32_t ancho_salida, uint32_t alto_salida, float nitidez) {
  ParametrosFsr p;
  p.origen = &origen;
  p.textura_ancho = p.entrada_ancho = ancho_entrada;
  p.textura_alto = p.entrada_alto = alto_entrada;
  p.destino = &destino;
  p.destino_ancho = p.salida_ancho = ancho_salida;
  p.destino_alto = p.salida_alto = alto_salida;
  p.reduccion_nitidez = nitidez;
  return Escalar(c, p);
}

}  // namespace rex::deko3d::fsr
