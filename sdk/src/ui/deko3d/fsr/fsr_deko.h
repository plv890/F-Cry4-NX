// fc3-switch: AMD FidelityFX Super Resolution 1 (EASU upscale + RCAS sharpen) on deko3d. Switch only.
// docs/FSR-DEKO3D.md. The shader algorithms are AMD's (MIT, LICENSE-FSR1.txt beside this file).
//
// Standalone: nothing in the renderer uses it yet (see the TODO(fsr) notes in fsr_deko.cpp and the doc). The
// intended use is RenderDk drawing the 3D scene into a smaller color target and calling Escalar at the point where
// the scene ends and the HUD/menus begin, into the native-size (1280x720 / 1920x1080) target the HUD is drawn on.
//
// Threads: an EscaladorFsr belongs to the thread that records with its Nucleo (as everything recorded with it).
// Inicializar waits for the compile worker (Compilador::Compilar), so call it at start, not in the middle of a frame.

#pragma once

#include <rex/ui/deko3d/compilador.h>
#include <rex/ui/deko3d/nucleo.h>

#include <deko3d.h>

#include <cstdint>

namespace rex::deko3d::fsr {

// ---- Constants (CPU side of FsrEasuCon / FsrRcasCon), exposed for tests and for callers that build their own UBO.

// EASU: 16 floats, the std140 layout of fsr_easu.frag's con0..con3. `entrada_*` is the part of the input texture
// that holds the image (its top-left corner is the texture's), `textura_*` the whole texture, `salida_*` the output
// rectangle.
void ConstantesEasu(float con[16], float entrada_ancho, float entrada_alto, float textura_ancho, float textura_alto,
                    float salida_ancho, float salida_alto);
// RCAS: the multiplier of the sharpening lobe from a sharpness REDUCTION in stops (0 = strongest, each +1 halves it;
// the PC presenter's present_fsr_sharpness_reduction, default 0.2).
float ConstanteRcas(float reduccion_paradas);

// Descriptor slots this pass writes in the Nucleo's tables (dkCmdBufPushData, ordered with the commands). The owner
// of the tables (RenderDk or the presenter) reserves them; nothing else may use them while a frame that uses FSR is
// being recorded.
struct RanurasFsr {
  uint32_t imagen_origen = 0;      // EASU's input (the low-resolution scene)
  uint32_t imagen_intermedia = 0;  // RCAS's input (EASU's output)
  uint32_t sampler = 0;            // linear, clamp to edge (rewritten by every Escalar)
};

struct ConfigFsr {
  RanurasFsr ranuras;
  // EASU's output / RCAS's input. RGBA8 is enough for an LDR, gamma-encoded scene (what FSR1 expects);
  // RGB10A2 halves the banding on skies at the same bandwidth.
  DkImageFormat formato_intermedio = DkImageFormat_RGBA8_Unorm;
  bool compresion_intermedia = true;  // DkImageFlags_HwCompression on the intermediate image
  bool reducir_ruido = false;         // RCAS's FSR_RCAS_DENOISE
};

struct ParametrosFsr {
  const DkImageView* origen = nullptr;  // the low-resolution scene, already written (see the barrier note below)
  uint32_t textura_ancho = 0, textura_alto = 0;  // the whole input texture
  uint32_t entrada_ancho = 0, entrada_alto = 0;  // the scene inside it, from (0, 0); 0 = the whole texture
  const DkImageView* destino = nullptr;          // the native-resolution color target
  uint32_t destino_ancho = 0, destino_alto = 0;  // its size
  uint32_t salida_x = 0, salida_y = 0;           // the output rectangle inside it
  uint32_t salida_ancho = 0, salida_alto = 0;    // 0 = the whole target
  // Sharpness reduction in stops (ConstanteRcas). Negative: no RCAS, EASU writes the target directly (one pass).
  float reduccion_nitidez = 0.2f;
};

struct EstadisticasFsr {
  uint64_t escalados = 0;     // Escalar calls that recorded the passes
  uint64_t omitidos = 0;      // that did not (not initialized, bad parameters, upload ring full)
  uint64_t recreaciones = 0;  // intermediate image (re)allocations
};

class EscaladorFsr {
 public:
  EscaladorFsr() = default;
  EscaladorFsr(const EscaladorFsr&) = delete;
  EscaladorFsr& operator=(const EscaladorFsr&) = delete;
  ~EscaladorFsr() { Destruir(); }

  // Compiles the 3 shaders (waiting for the worker) and loads them into the Nucleo's code memory. false (logged) if
  // any of them fails; Escalar then does nothing and the caller keeps its own (bilinear) path.
  bool Inicializar(Nucleo& nucleo, Compilador& compilador, const ConfigFsr& config);
  // Returns the intermediate image to the Nucleo's heap (after the slot being recorded). Safe to call twice.
  void Destruir();
  bool valido() const { return valido_; }

  // Records EASU (+ RCAS) on `c`, which must be nucleo.comandos() of an open work slot (constants come from its upload
  // ring). Changes the bound render target, viewport, scissor, shaders, rasterizer/blend/depth state, vertex
  // state and the fragment UBO/texture bindings: the caller rebinds what it needs afterwards (RenderDk:
  // OlvidarEstado). Barriers: one before EASU (the scene's writes, and the descriptors this pushes), one between
  // the passes. The HUD drawn afterwards into the same target needs none (render target writes are ordered).
  // false if nothing was recorded (counted in estadisticas()).
  bool Escalar(DkCmdBuf c, const ParametrosFsr& p);
  // The short form: the whole input texture to the whole target. `nitidez` = sharpness reduction in stops
  // (negative = EASU only).
  bool Escalar(DkCmdBuf c, const DkImageView& origen, uint32_t ancho_entrada, uint32_t alto_entrada,
               const DkImageView& destino, uint32_t ancho_salida, uint32_t alto_salida, float nitidez);

  EstadisticasFsr estadisticas() const { return estadisticas_; }

 private:
  bool AsegurarIntermedia(uint32_t ancho, uint32_t alto);
  void Pasada(DkCmdBuf c, const DkShader& fs, const float* constantes, uint32_t bytes_constantes, uint32_t imagen,
              const DkImageView& destino, uint32_t destino_ancho, uint32_t destino_alto, uint32_t x, uint32_t y,
              uint32_t ancho, uint32_t alto);

  Nucleo* nucleo_ = nullptr;
  ConfigFsr config_;
  bool valido_ = false;
  DkShader vs_{}, fs_easu_{}, fs_rcas_{};
  BloqueImagen memoria_intermedia_;
  DkImage intermedia_{};
  uint32_t intermedia_ancho_ = 0, intermedia_alto_ = 0;
  EstadisticasFsr estadisticas_;
};

}  // namespace rex::deko3d::fsr
