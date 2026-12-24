// nfsmw - deko3d renderer: the game's textures, samplers and image descriptors. See nfsmw_dk_render.h.
//
// The texture cache is the Vulkan backend's (nfsmw_nativo_dibujos.cpp, PrepararTextura), with the same keys, mip
// rules, untiling and check intervals: a texture's guest bytes are fingerprinted, and only untiled and uploaded
// when the fingerprint changes; textures that do not change are checked less and less often, down to once every
// 32-39 frames. What deko3d removes: an image is a layout over the image heap (no allocation, no bind thread), and
// the upload is a copy recorded in the slot's pre-list.
//
// Not yet: the sampled re-check of stable textures, the per-frame check budget and the fingerprint thread (P4), and
// cubemaps made of resolved faces (P3).

#include <rex/cvar.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/filesystem.h>
#include <cstdio>

#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <unordered_map>
#include <cmath>
#include <cstring>

#include <rex/x360/deko/render.h>
#include <rex/x360/deko/huellas_teselas.h>
#include <rex/x360/deko/texture_bias.h>
#include <rex/x360/xenos.h>

// fc3-switch 2026-11-09 DIAGNOSTIC: comma-separated hex base addresses whose guest bytes (base level and mips) are
// written once each to sdmc:/switch/fc3-nx/texcruda_<base>_{base,mips}.bin, to decode them on the PC.
// fc3-switch 2026-11-12 EXPERIMENT (default off): pass the biased-channel mask (TextureSign 2 = 2x - 1) of every
// regular 2D texture without a signed host view to the shaders, not only of BC1. Needs a library whose PS apply
// fc3Bias to their fetches (fc3_biased_texture_experiment must be on too).
REXCVAR_DEFINE_BOOL(fc3_sesgo_todos_formatos, false, "FC3",
                    "EXPERIMENT: biased-channel mask for every 2D texture format, not only BC1")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(fc3_texcruda_bases, "", "FC3", "DIAGNOSTIC: hex texture bases whose guest bytes are dumped once");
REXCVAR_DECLARE(bool, fc3_graphics_state_trace);
// fc3-switch 2026-11-09: resolved 8_8_8_8 textures fetched with exp_adjust != 0 are read through a copy scaled by
// 2^exp_adjust (FC3's FXAA 360 taps; off = as before).
REXCVAR_DEFINE_BOOL(fc3_dk_exp_adjust_float16, false, "FC3",
                    "Apply exp_adjust to resolved 16_16_16_16_FLOAT textures (half-res HDR read with -14)");
REXCVAR_DEFINE_BOOL(fc3_dk_exp_adjust_rgba8, false, "FC3", "Apply exp_adjust to resolved 8_8_8_8 textures (FXAA 360)");
// fc3-switch 2026-11-13 EXPERIMENT (Track C, copies): those scaled copies of an 8_8_8_8 resolve (FXAA 360, PS 2382:
// exp_adjust -1 and -2, two 1280x704 copies per frame, ~0.53 ms each) as RGBA8 instead of RGBA16_Float: half the bytes
// written by the copy and read by the FXAA taps. x0.5 and x0.25 of an 8-bit value lose 1 or 2 low bits (at most half an
// 8-bit step after rounding). Only negative exp_adjust (the result stays in 0..1) and unsigned plain copies.
REXCVAR_DEFINE_BOOL(fc3_dk_exp_adjust_rgba8_8bits, false, "fc3 enhancements",
                    "deko3d EXPERIMENT: exp_adjust copies of 8_8_8_8 resolves (FXAA) as RGBA8 instead of RGBA16_Float");
REXCVAR_DEFINE_BOOL(fc3_trace_texture_reuploads, false, "FC3",
                    "Measure whether changed guest texture ranges produce identical uploaded pixels")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// fc3-switch CPU track 2026-11-13 (docs/perf/CPU-20261112.md, step 1 of "early repeat check"): where the guest bytes of a
// texture change while its untiled bytes do not. On each raw-hash mismatch it also hashes the base level and the mips
// separately and, for tiled textures with blocks of 4+ bytes (each 32x32-block macro tile is one contiguous run then),
// only the macro tiles the untiling reads; when the untiled bytes turn out identical it counts which part changed.
// Summary every 256 such events: "[texruido]". Answers whether hashing only the read tiles would skip the untiling.
REXCVAR_DEFINE_BOOL(fc3_tex_hash_teselas, false, "FC3",
                    "EXPERIMENT (CPU): the raw fingerprint of a tiled single-layer texture with 4+ byte blocks hashes "
                    "only the 32x32-block macro tiles the untiling reads (not the tail of the range nor the pitch "
                    "padding tiles); unchanged read tiles skip the untiling, the second hash and the upload. "
                    "false = whole range (as before)");
REXCVAR_DEFINE_BOOL(fc3_tex_hash_mips_teselas, false, "FC3",
                    "EXPERIMENT (CPU): fingerprint only macro tiles read by uploaded mip levels of tiled single-layer "
                    "textures with 4+ byte blocks; unsupported layouts keep the full mip fingerprint");
REXCVAR_DEFINE_BOOL(fc3_tex_gpu_untile, false, "FC3",
                    "EXPERIMENT: compute untiling of large nonempty tiled 2D base levels; requires deko3d_compute_queue")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(fc3_tex_gpu_untile_verify, 0, "FC3",
                     "DIAGNOSTIC: synchronously compare this many distinct compute texture uploads after image readback")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(fc3_tex_cpu_perfil, false, "FC3", "Detailed CPU texture preparation stage timers")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(fc3_tex_gpu_reuse_base, false, "FC3",
                    "EXPERIMENT: retain a compute-uploaded base level when only its mip input changed")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(fc3_tex_gpu_reuse_base_verify, 0, "FC3",
                     "DIAGNOSTIC: compare retained base images against CPU decoding for this many unique textures")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(fc3_tex_ruido_diag, false, "FC3",
                    "DIAGNOSTIC (CPU): classify texture re-uploads whose untiled bytes did not change (base / mips / "
                    "read tiles); net.log [texruido]");
extern uint32_t g_fc4_traza_tamano;  // destinos.cpp: frames left of the size-change trace
namespace {
struct DiagRuido {
  uint64_t base = 0, mips = 0, teselas = 0;
};
std::unordered_map<uint32_t, DiagRuido> g_diag_ruido;
bool g_diag_activo = false;
bool g_diag_cambio_base = false, g_diag_cambio_mips = false, g_diag_cambio_teselas = false, g_diag_teselas_ok = false;
uint64_t g_ruido_eventos = 0, g_ruido_base = 0, g_ruido_mips = 0, g_ruido_teselas = 0, g_ruido_sin_teselas = 0,
         g_ruido_bytes_crudos = 0;
}  // namespace
REXCVAR_DEFINE_BOOL(fc3_skip_identical_texture_uploads, false, "FC3",
                    "Skip texture uploads when all decoded bytes match the previous upload")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(nfsmw_dk_16_16_fijo, false, "NFSMW",
                    "deko3d: un destino k_16_16 (coma fija, -32..32) leido como textura k_16_16 da los bits como entero "
                    "normalizado (o el valor / 32 con signo), por 2^exp_adjust de la constante de la textura, en vez del "
                    "valor tal cual. Apagado: Gears of War 2 y Dead Space 3 leen el valor escrito (Dead Space 3 lo "
                    "escala al resolver, copy_dest_exp_bias -5, que la copia aplica)");
#if defined(FC3_GAME_FC4)
REXCVAR_DEFINE_BOOL(fc4_fix_terrain_shadow, true, "FC4",
                    "Terrain shadow height map (768x768 k_16_16, updated in 64x64 tiles): tiles of every row land in the "
                    "whole map, and its exp_adjust (-16) is applied when it is read");
REXCVAR_DEFINE_INT32(fc4_dk_tex_opt, 0, "FC4",
                     "FC3 1.5 upload paths: cached tile check (1), skip compute base fill (2), 16 KiB threshold (4)")
    .range(0, 7)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(fc4_dk_fixed_resolve_keep_frames, 0, "FC4",
                     "Evict unused fixed-point resolve conversions after this many swaps (0 disables)")
    .range(0, 300)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif
// fc3-switch 2026-11-09 (EXPERIMENT, default off): a texture whose base level is already in the packed mip tail
// (short side <= 16 texels, packed_mips set) is read at the tail's origin instead of at its level-0 offset inside the
// tail. Candidate for Jason's black arm (PS 467 multiplies the albedo by a 4x4 DXT1 texture).
REXCVAR_DEFINE_BOOL(fc3_dk_pequenas_blancas, false, "fc3 enhancements",
                    "deko3d DIAGNOSTIC: textures of 4x4 texels or less are replaced by a white texture (black arm A/B)");
REXCVAR_DEFINE_BOOL(fc3_dk_cola_base_en_origen, false, "fc3 enhancements",
                    "deko3d EXPERIMENT: packed-tail base level read at the tail origin (no level-0 offset)");
REXCVAR_DEFINE_BOOL(nfsmw_nativo_mipmaps, true, "NFSMW",
                    "Renderizador nativo: sube los niveles de mip que trae el juego (como en la Xbox 360). false: solo "
                    "el nivel base, como antes de la build 136")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(nfsmw_nativo_anisotropico, 0, "NFSMW",
                     "Renderizador nativo (25/09, build 179): filtrado anisotropico de las texturas del mundo "
                     "(samplers lineales con mips). 0 = como la Xbox 360 (trilineal, borroso de lado y a lo lejos); "
                     "2, 4, 8 o 16 = mas nitido de lado, algo mas de GPU")
    .range(0, 16)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(nfsmw_nativo_texturas_mb_max, 512, "NFSMW",
                     "Renderizador nativo: MB de la cache de texturas antes de soltar las que no se usan desde hace "
                     "120 fotogramas (hasta quedar en el 75 %)")
    .range(64, 2048);
REXCVAR_DEFINE_INT32(fc4_dk_mem_reserve_mb, 160, "NFSMW",
                     "deko3d (fc4-switch): with less heap than this left, and few holes in the image chunks, the longest "
                     "unused textures are released early. 0 = only when an allocation fails")
    .range(0, 1024);
// The Vulkan path's texture checks, same names and defaults (nfsmw_nativo_dibujos.cpp is not in the deko3d build).
// fc3-switch 2026-11-12 EXPERIMENT (default off): 3D textures re-read and re-hashed every frame (no interval doubling).
// FC3's volumetric ambient probes (PS 760) are toroidal REPEAT volumes the game rewrites slice by slice as the camera
// moves; a check every up to 32 frames could leave stale slices.
REXCVAR_DEFINE_BOOL(fc3_volumen_cada_fotograma, false, "FC3", "EXPERIMENT: re-check 3D textures every frame");
REXCVAR_DEFINE_INT32(fc4_dk_tex_max_interval, 32, "FC4",
                     "deko3d PERF: max frame interval between re-hashing stable textures (default 32)")
    .range(16, 256);
REXCVAR_DEFINE_INT32(nfsmw_nativo_huellas_muestreo, 8, "NFSMW",
                     "Renderizador nativo: las texturas ESTABLES se recomprueban con la huella de una muestra (primer y "
                     "ultimo bloque de 4 KB y 1 de cada 8, base y mips) en vez de con todos sus bytes; si la muestra "
                     "cambia se sigue por el camino completo. N = 1 de cada N recomprobaciones de cada textura sigue "
                     "siendo completa, y las 3000 primeras hacen las dos huellas: con un solo desacuerdo se apaga solo. "
                     "0 = siempre la huella completa")
    .range(0, 64);
REXCVAR_DEFINE_INT32(nfsmw_nativo_huellas_kb_fotograma, 6144, "NFSMW",
                     "Renderizador nativo: KB de memoria del invitado que las comprobaciones de texturas estables "
                     "pueden leer en un fotograma; las que no caben esperan 1-2 fotogramas (8 veces seguidas como "
                     "mucho). Reparte las comprobaciones que coincidian en el mismo fotograma. 0 = sin limite");

REXCVAR_DECLARE(bool, fc3_dk_medir_espera_cpu);

namespace rex::x360 {
#if defined(FC3_GAME_FC4)
extern std::atomic<uint64_t> g_fc4_mapa_terreno;  // destinos.cpp
#endif
// fc3-switch CPU track 2026-11-13: CPU time of untiling + zero-level scan + byte order of uploaded textures (the part a
// compute shader could take, docs/perf/CPU-20261112.md 9b (i)). Ring thread only.
uint64_t g_cpu_ns_desenmosaicar = 0, g_cpu_bytes_desenmosaicar = 0;
// Ring-thread counters. Total includes all early returns; measured stages are disjoint.
uint64_t g_cpu_tex_ns[10]{};
uint64_t g_cpu_tex_calls = 0;
uint64_t g_gpu_untile_count = 0, g_gpu_untile_raw = 0, g_gpu_untile_out = 0;
uint64_t g_gpu_untile_verified = 0, g_gpu_untile_failed = 0, g_gpu_untile_zero = 0;
uint64_t g_base_reuse_count = 0, g_base_reuse_bytes = 0;
uint64_t g_base_reuse_verified = 0, g_base_reuse_failed = 0, g_base_reuse_races = 0;
uint64_t g_base_reuse_mips_verified = 0, g_base_reuse_mips_failed = 0;
namespace {

enum TextureProfileStage : unsigned {
  kTexResolveLookup = 6,
  kTexResolveBind,
  kTexGuestLayout,
  kTexGuestImageView,
};

#include <rex/x360/deko/untile_shader.inl>

bool PerfilTexturasActivo() {
  static const bool enabled = REXCVAR_GET(fc3_tex_cpu_perfil);
  return enabled;
}
class MedirTexturas {
 public:
  explicit MedirTexturas(unsigned stage) : stage_(stage), enabled_(PerfilTexturasActivo()),
      start_(enabled_ ? deko::AhoraNs() : 0) {
    if (enabled_ && stage == 0) ++g_cpu_tex_calls;
  }
  ~MedirTexturas() { Stop(); }
  void Stop() {
    if (enabled_) { g_cpu_tex_ns[stage_] += deko::AhoraNs() - start_; enabled_ = false; }
  }
 private:
  unsigned stage_;
  bool enabled_;
  uint64_t start_;
};

namespace xenos = rex::graphics::xenos;

constexpr uint16_t kSwizzleRRRR = 0;
constexpr uint16_t kSwizzleRGGG = (1 << 3) | (1 << 6) | (1 << 9);
constexpr uint16_t kSwizzleRGBA = (1 << 3) | (2 << 6) | (3 << 9);
constexpr uint16_t kSwizzleBGRA = 2 | (1 << 3) | (0 << 6) | (3 << 9);
constexpr uint64_t kFotogramasSinUsoParaSoltar = 120;
constexpr uint32_t kDescriptoresReservados = 8;  // 0-2 empty textures, the rest free for the renderer

// The sampler's type in the constant table (D3DXPARAMETER_TYPE): what the translator declared the texture as.
bool TipoVolumen(uint16_t tipo) { return tipo == 8 || tipo == 13; }  // Texture3D, Sampler3D
bool TipoCubo(uint16_t tipo) { return tipo == 9 || tipo == 14; }     // TextureCube, SamplerCube

uint32_t Log2Bytes(uint32_t bytes) { return bytes >= 16 ? 4 : bytes >= 8 ? 3 : bytes >= 4 ? 2 : bytes >= 2 ? 1 : 0; }

// The fetch constant's swizzle through the channels the host format has (GuestToHostSwizzle; MapeoComponentes in
// the Vulkan backend). DkImageSwizzle is VkComponentSwizzle minus one.
void Swizzle(uint32_t swizzle_guest, uint16_t swizzle_host, DkImageSwizzle salida[4]) {
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t valor = (swizzle_guest >> (i * 3)) & 0x7;
    if (valor <= 3) {
      salida[i] = DkImageSwizzle(DkImageSwizzle_Red + ((swizzle_host >> (valor * 3)) & 0x7));
    } else if (valor == 4) {
      salida[i] = DkImageSwizzle_Zero;
    } else {
      salida[i] = DkImageSwizzle_One;
    }
  }
}

// The original untiling, block by block (when the block is not a power of two bytes, which no format here has).
void LeerNivelMosaicoDeSiempre(const uint8_t* origen, uint32_t pitch_bloques, uint32_t log2, uint32_t bytes, uint32_t ox,
                               uint32_t oy, uint32_t bx, uint32_t by, uint32_t bx_host, uint8_t* destino) {
  for (uint32_t y = 0; y < by; ++y) {
    for (uint32_t x = 0; x < bx; ++x) {
      const int32_t desplazamiento = DesplazamientoMosaico2D(int32_t(ox + x), int32_t(oy + y), pitch_bloques, log2);
      std::memcpy(destino + (size_t(y) * bx_host + x) * bytes, origen + desplazamiento, bytes);
    }
  }
}

// The view format for a fetch constant's TextureSign (bits 2-9 of its first word, two per component), or None to keep
// the image's. All four components signed: the Snorm form. Red, green and blue gamma (alpha gamma or unsigned): the
// sRGB form (the Xbox 360's piecewise curve, approximated by sRGB). Anything else: None (read unsigned).
DkImageFormat FormatoVistaSigno(DkImageFormat formato, uint32_t signos) {
  if (signos == 0x55) {  // 1, 1, 1, 1
    switch (formato) {
      case DkImageFormat_R8_Unorm: return DkImageFormat_R8_Snorm;
      case DkImageFormat_RG8_Unorm: return DkImageFormat_RG8_Snorm;
      case DkImageFormat_RGBA8_Unorm: return DkImageFormat_RGBA8_Snorm;
      case DkImageFormat_R16_Unorm: return DkImageFormat_R16_Snorm;
      case DkImageFormat_RG16_Unorm: return DkImageFormat_RG16_Snorm;
      case DkImageFormat_RGBA16_Unorm: return DkImageFormat_RGBA16_Snorm;
      case DkImageFormat_R_BC4_Unorm: return DkImageFormat_R_BC4_Snorm;
      case DkImageFormat_RG_BC5_Unorm: return DkImageFormat_RG_BC5_Snorm;
      default: return DkImageFormat_None;
    }
  }
  if ((signos & 0x3F) == 0x3F && ((signos >> 6) == 0 || (signos >> 6) == 3)) {
    switch (formato) {
      case DkImageFormat_RGBA8_Unorm: return DkImageFormat_RGBA8_Unorm_sRGB;
      case DkImageFormat_RGBA_BC1: return DkImageFormat_RGBA_BC1_sRGB;
      case DkImageFormat_RGBA_BC2: return DkImageFormat_RGBA_BC2_sRGB;
      case DkImageFormat_RGBA_BC3: return DkImageFormat_RGBA_BC3_sRGB;
      default: return DkImageFormat_None;
    }
  }
  return DkImageFormat_None;
}

}  // namespace

// Same host formats as the Vulkan backend (FormatoTexturaDe), as deko3d formats.
bool RenderDk::FormatoDe(uint32_t formato, FormatoDk& f) {
  switch (formato) {
    case 2:  // k_8
    case 8:  // k_8_A
      f = {DkImageFormat_R8_Unorm, 1, 1, 0, kSwizzleRRRR};
      return true;
    case 10:  // k_8_8
      f = {DkImageFormat_RG8_Unorm, 1, 2, 2, kSwizzleRGGG};
      return true;
    case 4:  // k_5_6_5 (red in the high bits, as the host's)
      f = {DkImageFormat_RGB565_Unorm, 1, 2, 2, kSwizzleRGBA};
      return true;
    case 6:   // k_8_8_8_8
    case 50:  // k_8_8_8_8_AS_16_16_16_16
      f = {DkImageFormat_RGBA8_Unorm, 1, 4, 4, kSwizzleRGBA};
      return true;
    case 7:   // k_2_10_10_10
    case 54:  // k_2_10_10_10_AS_16_16_16_16
      f = {DkImageFormat_RGB10A2_Unorm, 1, 4, 4, kSwizzleRGBA};
      return true;
    case 18:  // k_DXT1
    case 51:
      f = {DkImageFormat_RGBA_BC1, 4, 8, 2, kSwizzleRGBA};
      return true;
    case 19:  // k_DXT2_3
    case 52:
      f = {DkImageFormat_RGBA_BC2, 4, 16, 2, kSwizzleRGBA};
      return true;
    case 20:  // k_DXT4_5
    case 53:
      f = {DkImageFormat_RGBA_BC3, 4, 16, 2, kSwizzleRGBA};
      return true;
    case 49:  // k_DXN
      f = {DkImageFormat_RG_BC5_Unorm, 4, 16, 2, kSwizzleRGGG};
      return true;
    case 59:  // k_DXT5A
      f = {DkImageFormat_R_BC4_Unorm, 4, 8, 2, kSwizzleRRRR};
      return true;
    case 24:  // k_16
      f = {DkImageFormat_R16_Unorm, 1, 2, 2, kSwizzleRRRR};
      return true;
    case 25:  // k_16_16
      f = {DkImageFormat_RG16_Unorm, 1, 4, 2, kSwizzleRGGG};
      return true;
    case 26:  // k_16_16_16_16
      f = {DkImageFormat_RGBA16_Unorm, 1, 8, 2, kSwizzleRGBA};
      return true;
    case 30:  // k_16_FLOAT
      f = {DkImageFormat_R16_Float, 1, 2, 2, kSwizzleRRRR};
      return true;
    case 31:  // k_16_16_FLOAT
      f = {DkImageFormat_RG16_Float, 1, 4, 2, kSwizzleRGGG};
      return true;
    case 32:  // k_16_16_16_16_FLOAT
      f = {DkImageFormat_RGBA16_Float, 1, 8, 2, kSwizzleRGBA};
      return true;
    case 36:  // k_32_FLOAT
      f = {DkImageFormat_R32_Float, 1, 4, 4, kSwizzleRRRR};
      return true;
    case 37:  // k_32_32_FLOAT
      f = {DkImageFormat_RG32_Float, 1, 8, 4, kSwizzleRGGG};
      return true;
    case 38:  // k_32_32_32_32_FLOAT
      f = {DkImageFormat_RGBA32_Float, 1, 16, 4, kSwizzleRGBA};
      return true;
    default:
      return false;
  }
}

// ---- Descriptors

uint32_t RenderDk::ReservarDescriptorImagen() {
  if (!descriptores_libres_.empty()) {
    const uint32_t r = descriptores_libres_.back();
    descriptores_libres_.pop_back();
    return r;
  }
  if (siguiente_descriptor_ < nucleo_.config().descriptores_imagen) {
    return siguiente_descriptor_++;
  }
  return 0;
}

void RenderDk::LiberarDescriptoresDe(uint64_t serie) {
  const auto it = vistas_por_serie_.find(serie);
  if (it == vistas_por_serie_.end()) {
    return;
  }
  auto& por_liberar = descriptores_por_liberar_[trabajo_ % descriptores_por_liberar_.size()];
  for (uint64_t clave : it->second) {
    if (const auto v = vistas_.find(clave); v != vistas_.end()) {
      por_liberar.push_back(v->second);
      vistas_.erase(v);
    }
  }
  vistas_por_serie_.erase(it);
}

void RenderDk::EscribirDescriptorImagen(uint32_t ranura, const DkImageView& vista) {
  AsegurarTrabajo();
  DkImageDescriptor d;
  dkImageDescriptorInitialize(&d, &vista, false, false);
  // In the pre-list: ordered before every draw of this submission, never under a draw that reads it (a freed slot is
  // only reused after its fence).
  dkCmdBufPushData(nucleo_.ComandosPrevios(false), nucleo_.DescriptoresImagen() + DkGpuAddr(ranura) * sizeof(d), &d,
                   sizeof(d));
}

uint32_t RenderDk::VistaDe(const ImagenDk& imagen, uint32_t swizzle_guest, uint16_t swizzle_host,
                           DkImageFormat formato_vista, bool estencil) {
  const uint64_t clave = (imagen.serie << 24) ^ (uint64_t(swizzle_guest & 0xFFF) << 12) ^ swizzle_host ^
                         (uint64_t(formato_vista) << 56) ^ (estencil ? uint64_t(1) << 55 : 0);
  if (const auto it = vistas_.find(clave); it != vistas_.end()) {
    return it->second;
  }
  const uint32_t ranura = ReservarDescriptorImagen();
  if (!ranura) {
    Avisar(35, "tabla de descriptores de imagenes llena");
    return 0;
  }
  DkImageView v;
  dkImageViewDefaults(&v, &imagen.imagen);
  Swizzle(swizzle_guest, swizzle_host, v.swizzle);
  if (formato_vista != DkImageFormat_None) {
    v.format = formato_vista;
  }
  if (imagen.profundidad) {
    v.dsSource = estencil ? DkDsSource_Stencil : DkDsSource_Depth;
  }
  EscribirDescriptorImagen(ranura, v);
  vistas_.emplace(clave, ranura);
  vistas_por_serie_[imagen.serie].push_back(clave);
  return ranura;
}

const ImagenDk* RenderDk::ResueltaConSigno(const ImagenDk& resuelta, uint32_t signos) {
  // Per host channel: the guest's X..W are R..A, or B, G, R, A with the red/blue swap of the resolve.
  int32_t modos[4] = {};
  bool alguno = false, firmado = false;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t modo = (signos >> (2 * i)) & 0x3;
    if (modo != 1 && modo != 2) continue;
    const uint32_t h = resuelta.intercambio_rb && (i == 0 || i == 2) ? 2 - i : i;
    modos[h] = int32_t(modo);
    alguno = true;
    firmado |= modo == 1;
  }
  if (!alguno || (firmado && resuelta.formato != DkImageFormat_RGBA8_Unorm)) {
    return nullptr;
  }
  if (convertidas_signo_.size() > 64) {  // resolves recreated at other sizes leave theirs behind
    for (auto& [clave, c] : convertidas_signo_) {
      DestruirImagen(c.imagen);
    }
    convertidas_signo_.clear();
  }
  ConvertidaSigno& c = convertidas_signo_[(resuelta.serie << 8) | (signos & 0xFF)];
  if (!c.imagen.viva) {
    if (!CrearImagen(c.imagen, DkImageType_2D, DkImageFormat_RGBA16_Float, resuelta.ancho, resuelta.alto, 1, 1,
                     DkImageFlags_UsageRender, "resuelta con signo")) {
      return nullptr;
    }
    REXLOG_INFO("[deko3d] resuelta {}x{} leida con signo {:02X}: copia convertida", resuelta.ancho, resuelta.alto,
                signos);
  }
  if (c.version != resuelta.version) {
    tipo_copia_ = "resuelta con signo";
    if (!Copiar3D(resuelta, 0, 0, resuelta.ancho, resuelta.alto, c.imagen, 0, 0, modos)) {
      return nullptr;
    }
    OlvidarEstado();  // the copy bound its own target and shaders; the draw binds its pass again
    c.version = resuelta.version;
    ++c.imagen.version;
  }
  return &c.imagen;
}

const ImagenDk* RenderDk::ResueltaFija16(const ImagenDk& resuelta, uint32_t signos, uint32_t canales,
                                         int32_t exp_adjust) {
  // Per channel: 4 signed (value / 32), 3 unsigned (the fixed-point bits as a normalized integer).
  int32_t modos[4] = {};
  for (uint32_t i = 0; i < canales; ++i) {
    modos[i] = ((signos >> (2 * i)) & 0x3) == 1 ? 4 : 3;
  }
  if (convertidas_fijas_.size() > 64) {
    for (auto& [clave, c] : convertidas_fijas_) {
      DestruirImagen(c.imagen);
    }
    convertidas_fijas_.clear();
  }
  // fc3_dk_exp_adjust_rgba8_8bits: an 8-bit copy where the scaled values fit in 0..1 at about 8-bit precision.
  const bool copia_8 = REXCVAR_GET(fc3_dk_exp_adjust_rgba8_8bits) && canales == 0 && !signos && exp_adjust < 0 &&
                       resuelta.formato == DkImageFormat_RGBA8_Unorm;
  auto& c = convertidas_fijas_[(resuelta.serie << 20) | (uint64_t(copia_8) << 18) |
                              (uint64_t(exp_adjust & 0x3F) << 12) | (uint64_t(canales) << 8) |
                              (signos & 0xFF)];
#if defined(FC3_GAME_FC4)
  c.ultimo_uso = fotograma_;
#endif
  if (!c.imagen.viva) {
    if (!CrearImagen(c.imagen, DkImageType_2D, copia_8 ? DkImageFormat_RGBA8_Unorm : DkImageFormat_RGBA16_Float,
                     resuelta.ancho, resuelta.alto, 1, 1, DkImageFlags_UsageRender, "resuelta 16_16 fija")) {
      return nullptr;
    }
    REXLOG_INFO("[deko3d] resuelta {} {}x{} leida como textura de punto fijo (signos {:02X}, exp_adjust {}): copia "
                "convertida", canales == 4 ? "16_16_16_16" : "16_16", resuelta.ancho, resuelta.alto, signos, exp_adjust);
  }
  if (c.version != resuelta.version) {
    tipo_copia_ = "resuelta fija16";
    if (!Copiar3D(resuelta, 0, 0, resuelta.ancho, resuelta.alto, c.imagen, 0, 0, modos, false,
                  std::ldexp(1.0f, exp_adjust))) {
      return nullptr;
    }
    OlvidarEstado();
    c.version = resuelta.version;
    ++c.imagen.version;
  }
  return &c.imagen;
}

#if defined(FC3_GAME_FC4)
void RenderDk::ExpulsarConversionesFijas() {
  static const uint32_t retener = REXCVAR_GET(fc4_dk_fixed_resolve_keep_frames);
  if (!retener) return;
  uint64_t bytes = 0;
  for (auto it = convertidas_fijas_.begin(); it != convertidas_fijas_.end();) {
    if (fotograma_ - it->second.ultimo_uso <= retener) {
      ++it;
      continue;
    }
    bytes += it->second.imagen.memoria.bytes;
    DestruirImagen(it->second.imagen);  // Reuse only after the work slot's fence.
    it = convertidas_fijas_.erase(it);
    ++generacion_resueltas_;
  }
  bytes_conversiones_fijas_expulsadas_ += bytes;
  if (fotograma_ % 300 == 0 && bytes_conversiones_fijas_expulsadas_) {
    REXLOG_INFO("[fc4-resolve-cache] frame {} live conversions {} retired total {} KiB",
                fotograma_, convertidas_fijas_.size(), bytes_conversiones_fijas_expulsadas_ >> 10);
  }
}
#endif

const ImagenDk* RenderDk::ResueltaRecortada(const ImagenDk& resuelta, uint32_t ancho, uint32_t alto) {
  if (recortadas_.size() > 64) {  // resolves recreated at other sizes leave theirs behind
    for (auto& [clave, c] : recortadas_) {
      DestruirImagen(c.imagen);
    }
    recortadas_.clear();
  }
  ConvertidaSigno& c = recortadas_[(resuelta.serie << 28) | (uint64_t(ancho) << 14) | alto];
  if (!c.imagen.viva) {
    // A depth one is copied on the 3D engine as depth (gl_FragDepth, Copiar3D): no 2D engine use.
    const uint32_t flags =
        resuelta.profundidad ? DkImageFlags_UsageRender : DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    if (!CrearImagen(c.imagen, DkImageType_2D, resuelta.formato, ancho, alto, 1, 1, flags, "resuelta recortada")) {
      return nullptr;
    }
    REXLOG_INFO("[deko3d] resuelta {}x{} leida como {}x{}: copia de su esquina", resuelta.ancho, resuelta.alto, ancho,
                alto);
  }
  c.imagen.intercambio_rb = resuelta.intercambio_rb;
  if (c.version != resuelta.version) {
    tipo_copia_ = "resuelta recortada";
    if (!Copiar3D(resuelta, 0, 0, ancho, alto, c.imagen, 0, 0)) {
      return nullptr;
    }
    OlvidarEstado();  // the copy bound its own target and shaders; the draw binds its pass again
    c.version = resuelta.version;
    ++c.imagen.version;
  }
  return &c.imagen;
}

const ImagenDk* RenderDk::ResueltaApilada(uint32_t base, const ImagenDk& primera, uint32_t alto) {
  const uint32_t ancho = primera.ancho, alto_corte = primera.alto, cortes = alto / alto_corte;
  // A 32-bit depth resolve of ancho x alto_corte texels: the next one starts right after it (tiled or not, the
  // macro tiles of 32 rows end with it when alto_corte is a multiple of 32).
  const uint32_t bytes_corte = ancho * alto_corte * 4;
  if (apiladas_.size() > 16) {
    for (auto& [clave, a] : apiladas_) {
      DestruirImagen(a.imagen);
    }
    apiladas_.clear();
  }
  ApiladaDk& a = apiladas_[(uint64_t(base) << 28) | (uint64_t(ancho) << 14) | alto];
  if (!a.imagen.viva) {
    if (!CrearImagen(a.imagen, DkImageType_2D, primera.formato, ancho, alto, 1, 1, DkImageFlags_UsageRender,
                     "resueltas apiladas")) {
      return nullptr;
    }
    // Slices not resolved yet read as the far plane, as a new resolved texture does.
    a.imagen.borrado_z = 1.0f;
    a.imagen.borrado_estencil = 0;
    a.imagen.borrado_solo_estencil = false;
    a.imagen.borrado_pendiente = true;
    HacerBorradoPendiente(a.imagen);
    std::fill(std::begin(a.series), std::end(a.series), 0);
    REXLOG_INFO("[deko3d] resueltas de profundidad {}x{} en {:08X} leidas como {}x{}: {} apiladas", ancho, alto_corte,
                base, ancho, alto, cortes);
  }
  bool copiada = false;
  for (uint32_t k = 0; k < cortes; ++k) {
    const ImagenDk* corte = k ? TexturaResuelta(base + k * bytes_corte, ancho, alto_corte) : &primera;
    if (!corte || !corte->profundidad || corte->ancho != ancho || corte->alto != alto_corte) {
      continue;
    }
    if (a.series[k] == corte->serie && a.versiones[k] == corte->version) {
      continue;
    }
    tipo_copia_ = "corte";
    if (!Copiar3D(*corte, 0, 0, ancho, alto_corte, a.imagen, 0, k * alto_corte)) {
      return nullptr;
    }
    a.series[k] = corte->serie;
    a.versiones[k] = corte->version;
    copiada = true;
  }
  if (copiada) {
    OlvidarEstado();  // the copies bound their own target and shaders; the draw binds its pass again
    ++a.imagen.version;
  }
  return &a.imagen;
}

uint32_t RenderDk::VaciaDe(uint16_t tipo_shader) const {
  return TipoVolumen(tipo_shader) ? 1 : TipoCubo(tipo_shader) ? 2 : 0;
}

bool RenderDk::CrearVacias() {
  static constexpr DkImageType kTipos[3] = {DkImageType_2D, DkImageType_3D, DkImageType_Cubemap};
  for (uint32_t i = 0; i < 3; ++i) {
    ImagenDk& v = vacias_[i];
    if (!CrearImagen(v, kTipos[i], DkImageFormat_RGBA8_Unorm, 1, 1, 1, 1, 0, "textura vacia")) {
      return false;
    }
    const deko::Subida s = Reservar(4 * 6, 256);
    if (!s) {
      return false;
    }
    std::memset(s.cpu, 0, 4 * 6);
    DkImageView vista;
    dkImageViewDefaults(&vista, &v.imagen);
    const DkCopyBuf origen = {s.gpu, 4, 4};
    const DkImageRect rect = {0, 0, 0, 1, 1, i == 2 ? 6u : 1u};
    dkCmdBufCopyBufferToImage(nucleo_.ComandosPrevios(), &origen, &vista, &rect, 0);
    EscribirDescriptorImagen(i, vista);
  }
  // fc3-switch 2026-11-09 DIAGNOSTIC: a white 1x1 2D texture in its own descriptor (slot 3 is the output pass's).
  {
    ranura_blanca_ = ReservarDescriptorImagen();
    if (!CrearImagen(blanca_, DkImageType_2D, DkImageFormat_RGBA8_Unorm, 1, 1, 1, 1, 0, "textura blanca")) {
      return false;
    }
    const deko::Subida s = Reservar(4, 256);
    if (!s) {
      return false;
    }
    std::memset(s.cpu, 0xFF, 4);
    DkImageView vista;
    dkImageViewDefaults(&vista, &blanca_.imagen);
    const DkCopyBuf origen = {s.gpu, 4, 4};
    const DkImageRect rect = {0, 0, 0, 1, 1, 1};
    dkCmdBufCopyBufferToImage(nucleo_.ComandosPrevios(), &origen, &vista, &rect, 0);
    EscribirDescriptorImagen(ranura_blanca_, vista);
  }
  // Sampler 0: bilinear, clamped (the output pass).
  DkSampler s;
  dkSamplerDefaults(&s);
  s.minFilter = s.magFilter = DkFilter_Linear;
  s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
  DkSamplerDescriptor d;
  dkSamplerDescriptorInitialize(&d, &s);
  dkCmdBufPushData(nucleo_.ComandosPrevios(false), nucleo_.DescriptoresSampler(), &d, sizeof(d));
  siguiente_descriptor_ = kDescriptoresReservados;
  return true;
}

// The sampler of a fetch constant, as the Vulkan backend builds it (RanuraSampler), without its measurement tests.
// `puntual`: no filtering (depth textures).
uint32_t RenderDk::SamplerDe(const uint32_t* f, bool puntual) {
  const uint32_t campo_filtros = (f[3] >> 19) & 0xFFF;  // mag in 0-1, min in 2-3, mip in 4-5
  const uint32_t campo_mips = (f[4] >> 2) & 0xFF;       // minimum in 0-3, maximum in 4-7
  // With the fetch constant's LOD bias (dword 4 bits 12-21, signed, in 1/32: Gears of War 2's level-2 materials).
  const uint32_t sesgo_lod = (f[4] >> 12) & 0x3FF;
  const uint64_t clave = ((f[0] >> 10) & 0x1FF) | (uint64_t(campo_filtros) << 9) | (uint64_t(campo_mips) << 21) |
                         (uint64_t(f[5] & 0x3) << 29) | (puntual ? 0x80000000ull : 0ull) | (uint64_t(sesgo_lod) << 32);
  if (const auto it = samplers_.find(clave); it != samplers_.end()) {
    return it->second;
  }
  if (siguiente_sampler_ >= nucleo_.config().descriptores_sampler) {
    Avisar(37, "tabla de samplers llena");
    return 0;
  }
  // The Vulkan backend's address modes: the halfway clamps as edge clamps, the mirrored ones as mirror-to-edge.
  static constexpr DkWrapMode kModos[8] = {
      DkWrapMode_Repeat,      DkWrapMode_MirroredRepeat,    DkWrapMode_ClampToEdge,   DkWrapMode_MirrorClampToEdge,
      DkWrapMode_ClampToEdge, DkWrapMode_MirrorClampToEdge, DkWrapMode_ClampToBorder, DkWrapMode_MirrorClampToEdge};
  DkSampler s;
  dkSamplerDefaults(&s);
  s.magFilter = ((f[3] >> 19) & 0x3) == 1 && !puntual ? DkFilter_Linear : DkFilter_Nearest;
  s.minFilter = ((f[3] >> 21) & 0x3) == 1 && !puntual ? DkFilter_Linear : DkFilter_Nearest;
  const uint32_t mip = (campo_filtros >> 4) & 0x3;
  s.mipFilter = mip == 1 && !puntual ? DkMipFilter_Linear : DkMipFilter_Nearest;
  s.wrapMode[0] = kModos[(f[0] >> 10) & 0x7];
  s.wrapMode[1] = kModos[(f[0] >> 13) & 0x7];
  s.wrapMode[2] = kModos[(f[0] >> 16) & 0x7];
  s.lodClampMin = float(campo_mips & 0xF);
  // With real mips, the fetch constant's maximum level limits too; a basemap filter stays on the base level.
  s.lodClampMax = mip == 2 ? s.lodClampMin + 0.25f : std::max(s.lodClampMin, float((f[4] >> 6) & 0xF));
  s.lodBias = float(int32_t(sesgo_lod << 22) >> 22) / 32.0f;
  if ((f[5] & 0x3) == 1) {  // opaque white; otherwise transparent black
    for (auto& c : s.borderColor) {
      c.value_f = 1.0f;
    }
  }
  static const uint32_t aniso = uint32_t(std::max(0, int32_t(REXCVAR_GET(nfsmw_nativo_anisotropico))));
  if (aniso > 1 && s.minFilter == DkFilter_Linear && s.mipFilter == DkMipFilter_Linear &&
      s.lodClampMax > s.lodClampMin) {
    s.maxAnisotropy = float(std::min(aniso, 16u));
  }
  const uint32_t ranura = siguiente_sampler_++;
  DkSamplerDescriptor d;
  dkSamplerDescriptorInitialize(&d, &s);
  AsegurarTrabajo();
  dkCmdBufPushData(nucleo_.ComandosPrevios(false), nucleo_.DescriptoresSampler() + DkGpuAddr(ranura) * sizeof(d), &d,
                   sizeof(d));
  samplers_.emplace(clave, ranura);
  return ranura;
}

// ---- Untiling (the Vulkan backend's LeerNivel and LeerVolumen, with the fast untiling always on: it was checked
// against the block-by-block one on the PC and the console)

bool RenderDk::LeerNivel(uint64_t direccion, bool mosaico, uint32_t pitch_bloques, uint64_t fila_bytes,
                         const FormatoDk& tf, uint32_t ox, uint32_t oy, uint32_t bx, uint32_t by, uint32_t bx_host,
                         uint8_t* destino) {
  if (!bx || !by) {
    return true;
  }
  const uint32_t log2 = Log2Bytes(tf.bytes);
  const uint64_t extremo =
      mosaico ? uint64_t(std::max<int64_t>(DesplazamientoMosaico2D(int32_t((ox + bx + 31) & ~31u),
                                                                   int32_t((oy + by + 31) & ~31u), pitch_bloques, log2),
                                           0))
              : fila_bytes * (oy + by - 1) + uint64_t(ox + bx) * tf.bytes;
  if (direccion + extremo > kMemoriaFisica) {
    return false;
  }
  const uint8_t* origen = memoria_->TranslatePhysical(uint32_t(direccion));
  if (!mosaico) {
    for (uint32_t y = 0; y < by; ++y) {
      std::memcpy(destino + size_t(y) * bx_host * tf.bytes,
                  origen + uint64_t(oy + y) * fila_bytes + uint64_t(ox) * tf.bytes, size_t(bx) * tf.bytes);
    }
    return true;
  }
  if (tf.bytes == (1u << log2)) {
    switch (log2) {
      case 0: DesenmosaicarNivel<0>(origen, pitch_bloques, ox, oy, bx, by, bx_host, destino); break;
      case 1: DesenmosaicarNivel<1>(origen, pitch_bloques, ox, oy, bx, by, bx_host, destino); break;
      case 2: DesenmosaicarNivel<2>(origen, pitch_bloques, ox, oy, bx, by, bx_host, destino); break;
      case 3: DesenmosaicarNivel<3>(origen, pitch_bloques, ox, oy, bx, by, bx_host, destino); break;
      default: DesenmosaicarNivel<4>(origen, pitch_bloques, ox, oy, bx, by, bx_host, destino); break;
    }
    return true;
  }
  LeerNivelMosaicoDeSiempre(origen, pitch_bloques, log2, tf.bytes, ox, oy, bx, by, bx_host, destino);
  return true;
}

#if defined(FC3_GAME_FC4)
static bool EsCuadriculaAmbientalFc4(const uint32_t* f) {
  constexpr uint32_t lado_menos_uno = 31;
  return (f[0] & 3) == uint32_t(xenos::FetchConstantType::kTexture) && !(f[0] >> 31) &&
         ((f[0] >> 22) & 0x1FF) != 0 && (f[1] & 0x1FFFF000u) && (f[1] & 0x3F) == 25 &&
         (f[2] & 0x03FFFFFFu) == ((lado_menos_uno << 13) | lado_menos_uno) &&
         ((f[5] >> 9) & 3) == uint32_t(xenos::DataDimension::k2DOrStacked) && !(f[5] >> 12);
}

static bool CoeficienteEndian32Fc4(const uint32_t* f) {
  return ((f[1] >> 6) & 3) == uint32_t(xenos::Endian::k8in32) && EsCuadriculaAmbientalFc4(f);
}

void RenderDk::SondearCoeficientesFc4(const uint32_t* r, bool omitido, bool endian32) {
  constexpr uint32_t lado = 32;
  constexpr uint32_t bytes = lado * lado * 4;
  FormatoDk formato;
  if (!FormatoDe(25, formato)) return;

  volcado_coeficientes_meta_fc4_ = fmt::format("frame {} draw {} skipped {}\n", fotograma_, dibujados_, omitido);
  volcado_coeficientes_fc4_.reserve(6 * bytes);
  std::array<uint8_t, bytes> texeles{};
  for (uint32_t s = 0; s < 8; ++s) {
    const uint32_t* f = r + kRegFetch + s * 6;
    const uint32_t base = f[1] & 0x1FFFF000u;
    const uint32_t pitch = ((f[0] >> 22) & 0x1FF) << 5;
    const bool coeficiente = s < 6 && EsCuadriculaAmbientalFc4(f);
    const bool capturado = coeficiente && LeerNivel(base, false, pitch, uint64_t(pitch) * 4, formato,
                                                    0, 0, lado, lado, lado, texeles.data());
    const size_t offset = volcado_coeficientes_fc4_.size();
    if (capturado) {
      const uint32_t unidad = endian32 && CoeficienteEndian32Fc4(f) ? 4 : formato.unidad_orden;
      CambiarOrdenBytes(texeles.data(), texeles.size(), unidad, (f[1] >> 6) & 3);
      volcado_coeficientes_fc4_.insert(volcado_coeficientes_fc4_.end(), texeles.begin(), texeles.end());
    }
    volcado_coeficientes_meta_fc4_ += fmt::format(
        "s{} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} offset {} bytes {}\n",
        s, f[0], f[1], f[2], f[3], f[4], f[5], offset, capturado ? bytes : 0);
  }
  for (uint32_t c : {34u, 65u, 66u, 67u, 68u, 69u, 70u}) {
    const uint32_t* v = r + kRegConstantesPs + c * 4;
    volcado_coeficientes_meta_fc4_ += fmt::format("c{} {:08X} {:08X} {:08X} {:08X}\n", c, v[0], v[1], v[2], v[3]);
  }
}
#endif

bool RenderDk::LeerVolumen(const uint32_t* f, const FormatoDk& tf, uint32_t bloques_x, uint32_t bloques_y,
                           uint32_t fondo, uint32_t bloques_x_host, uint32_t bloques_y_host, uint32_t pitch_bloques,
                           bool mosaico, uint8_t* datos) {
  const uint64_t direccion = uint64_t((f[1] >> 12) << 12) & 0x1FFFFFFF;
  const uint32_t log2 = Log2Bytes(tf.bytes);
  const uint64_t fila = uint64_t((pitch_bloques + 31) & ~uint32_t(31)) * tf.bytes;
  const uint64_t corte = fila * ((bloques_y + 31) & ~uint32_t(31));
  const uint64_t extremo =
      mosaico ? uint64_t(std::max<int64_t>(DesplazamientoMosaico3D(int32_t((bloques_x + 31) & ~31u),
                                                                   int32_t((bloques_y + 31) & ~31u),
                                                                   int32_t((fondo + 3) & ~3u), pitch_bloques, bloques_y,
                                                                   log2),
                                           0))
              : corte * fondo;
  if (direccion + extremo > kMemoriaFisica) {
    return false;
  }
  const uint8_t* origen = memoria_->TranslatePhysical(uint32_t(direccion));
  const size_t bytes_corte = size_t(bloques_x_host) * bloques_y_host * tf.bytes;
  for (uint32_t z = 0; z < fondo; ++z) {
    for (uint32_t y = 0; y < bloques_y; ++y) {
      for (uint32_t x = 0; x < bloques_x; ++x) {
        const uint64_t desplazamiento =
            mosaico ? uint64_t(DesplazamientoMosaico3D(int32_t(x), int32_t(y), int32_t(z), pitch_bloques, bloques_y, log2))
                    : z * corte + y * fila + uint64_t(x) * tf.bytes;
        std::memcpy(datos + bytes_corte * z + (size_t(y) * bloques_x_host + x) * tf.bytes, origen + desplazamiento,
                    tf.bytes);
      }
    }
  }
  return true;
}

// ---- The texture of a fetch constant

// fc3-switch G20 DIAGNOSTIC: every empty-texture fallback, with its fetch words, to the SD trace (bounded).
static void TrazaTexturaVacia(const uint32_t* f, uint32_t sitio) {
  static const bool enabled = REXCVAR_GET(fc3_graphics_state_trace);
  if (!enabled) return;
  static uint32_t n = 0;
  if (n >= 128) return;
  FILE* out = std::fopen((rex::filesystem::GetExecutableFolder() / "graphics-state-G20.log").string().c_str(), "ab");
  if (!out) return;
  if (std::ftell(out) > 8 * 1024 * 1024) {
    std::fclose(out);
    return;
  }
  ++n;
  std::fprintf(out, "texempty %u sitio %u f %08X %08X %08X %08X %08X %08X\n", n, sitio, f[0], f[1], f[2], f[3], f[4], f[5]);
  std::fclose(out);
}
uint32_t RenderDk::PrepararTextura(const uint32_t* f, uint16_t tipo_shader, uint32_t& ancho_out, uint32_t& alto_out,
                                   bool& puntual, uint64_t& valido_hasta, uint32_t& sesgo_sin_convertir,
                                   int32_t* exp_en_shader, [[maybe_unused]] bool coeficiente_fc4) {
  MedirTexturas perfil_total(0);
  ultima_dep_fase_ = false;  // fc3_dk_tex_fase_separada: set below when the answer depends on fase_escena_
  ultima_dep_resuelta_ = false;
  sesgo_sin_convertir = 0;
  ancho_out = 0;  // 0 = unknown (1/size is not written)
  alto_out = 0;
  puntual = false;
  valido_hasta = fotograma_;
  if ((f[0] & 0x3) != uint32_t(xenos::FetchConstantType::kTexture)) {
    TrazaTexturaVacia(f, 742);
    return VaciaDe(tipo_shader);
  }
  const uint32_t dimension = (f[5] >> 9) & 0x3;
  bool cubo = dimension == uint32_t(xenos::DataDimension::kCube);
  const bool volumen = dimension == uint32_t(xenos::DataDimension::k3D);
  // A cube read by a 2D fetch: on the Xenos that reads the first face (it starts at the base address with a 2D
  // texture's layout). Dead Space 2 does it; an empty texture made what it draws invisible. Base level only (the
  // faces' mips are laid out differently), and its own cache key.
  bool cara0 = false;
  if (cubo && !TipoCubo(tipo_shader) && !TipoVolumen(tipo_shader)) {
    cubo = false;
    cara0 = true;
    Avisar(39, "cubo leido como 2D: se usa su primera cara");
  }
  if (dimension != uint32_t(xenos::DataDimension::k2DOrStacked) && !cubo && !volumen) {
    Avisar(30, "texturas 1D todavia no soportadas: se usa una vacia");
    TrazaTexturaVacia(f, 758);
    return VaciaDe(tipo_shader);
  }
  if (TipoVolumen(tipo_shader) != volumen || TipoCubo(tipo_shader) != cubo) {
    Avisar(29, "la dimension de la textura no es la que declara el shader: se usa una vacia");
    // Which ones (the warning above is once): a few distinct ones with what the texture and the shader say.
    static uint32_t detalles = 0;
    if (detalles < 16) {
      ++detalles;
      REXLOG_WARN("[deko3d] causa 29: textura {:08X} dimension {} ({}x{}, formato {}), el shader declara tipo {}",
                  (f[1] >> 12) << 12, dimension, (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1, f[1] & 0x3F,
                  tipo_shader);
    }
    TrazaTexturaVacia(f, 770);
    return VaciaDe(tipo_shader);
  }
  // TextureSign of each component (x, y, z, w at bits 2, 4, 6, 8): 0 unsigned, 1 signed, 2 unsigned biased (2x - 1),
  // 3 gamma. All signed, or all gamma, is done with a view in the matching host format (FormatoVistaSigno); other mixes
  // are read unsigned, as before.
  const uint32_t signos = (f[0] >> 2) & 0xFF;
  const uint32_t swizzle = (f[3] >> 1) & 0xFFF;
  const uint32_t base = (f[1] >> 12) << 12;
  if (!cubo && !volumen && REXCVAR_GET(fc3_dk_pequenas_blancas) && ((f[2] & 0x1FFF) + 1) <= 4 &&
      (((f[2] >> 13) & 0x1FFF) + 1) <= 4) {
    return ranura_blanca_;  // DIAGNOSTIC: every texture of 4x4 texels or less reads white
  }
  // Xbox 360 EDRAM resolve cannot produce block-compressed formats (DXT1/3/5, DXN, DXT5A, CTX1).
  // Skip resolved-target lookup for compressed fetches so stale EDRAM resolves at reused physical
  // addresses never hijack newly streamed DXT textures (shared FC3/Blood Dragon/FC4 world-map bug).
  const uint32_t formato_fetch_0 = f[1] & 0x3F;
  const bool formato_comprimido =
      formato_fetch_0 == 18 || formato_fetch_0 == 19 || formato_fetch_0 == 20 || formato_fetch_0 == 49 ||
      formato_fetch_0 == 51 || formato_fetch_0 == 52 || formato_fetch_0 == 53 || formato_fetch_0 == 58 ||
      formato_fetch_0 == 59;
  if (!cubo && !volumen && !formato_comprimido) {
    const uint32_t ancho_fetch = (f[2] & 0x1FFF) + 1, alto_fetch = ((f[2] >> 13) & 0x1FFF) + 1;
#if defined(FC3_GAME_FC4)
    // The terrain shadow map (k_16_16, exp_adjust -16): its base and size, for the tiles resolved into it.
    if ((f[1] & 0x3F) == 25 && ancho_fetch >= 256 && (int32_t(f[3] << 13) >> 26) == -16) {
      g_fc4_mapa_terreno.store((uint64_t(base & 0x1FFFFFFF) << 32) | (ancho_fetch << 16) | alto_fetch,
                               std::memory_order_relaxed);
    }
#endif
    MedirTexturas perfil_buscar_resuelta(kTexResolveLookup);
    const ImagenDk* resuelta = TexturaResuelta(base & 0x1FFFFFFF, ancho_fetch, alto_fetch);
    perfil_buscar_resuelta.Stop();
#if defined(FC3_GAME_FC4)
    if (g_fc4_traza_tamano && ancho_fetch >= 64 && (resuelta || (ancho_fetch % 80 == 0 && alto_fetch >= 40))) {
      static uint64_t fotograma_traza = 0;
      static std::unordered_set<uint64_t> vistas;
      if (fotograma_traza != fotograma_) {
        fotograma_traza = fotograma_;
        vistas.clear();
      }
      if (vistas.insert((uint64_t(base) << 32) ^ (uint64_t(f[1] & 0x3F) << 26) ^ (ancho_fetch << 13) ^ alto_fetch).second) {
        REXLOG_INFO("[fc4-size] frame {} draw {} reads {:08X} fmt {} {}x{}: {} image {} v{} {}x{}", fotograma_, dibujados_,
                    base, f[1] & 0x3F, ancho_fetch, alto_fetch,
                    !resuelta ? "GUEST MEMORY" : resuelta->profundidad ? "depth" : "color", resuelta ? resuelta->serie : 0,
                    resuelta ? resuelta->version : 0, resuelta ? resuelta->ancho : 0, resuelta ? resuelta->alto : 0);
      }
    }
#endif
    if (resuelta) {
      MedirTexturas perfil_preparar_resuelta(kTexResolveBind);
      // Conservative: any scaled resolved texture (only the twin branch below reads fase_escena_).
      ultima_dep_fase_ = resuelta->q != kCuartosNativos;
      ultima_dep_resuelta_ = true;
      // fc3_dk_escala_3d H1: outside the scene phase (the composite, the HUD) a scaled color texture is sampled
      // through its native twin, upscaled once per version (RenderDk::Escalar: bilinear now, FSR later). In the scene
      // phase the native passes (half-res, bloom) sample the scaled texture itself: normalized UVs, guest 1/size.
      if (resuelta->q != kCuartosNativos && !fase_escena_ && !resuelta->profundidad) {
        if (const ImagenDk* nativa = GemelaNativaDe(*resuelta)) {
          resuelta = nativa;
        }
        valido_hasta = fotograma_ ? fotograma_ - 1 : 0;  // looked at again on every draw: the twin follows versions
      }
      // Read taller than it is, at its own width: depth resolves stacked in memory (Dead Space 3's shadow cascades).
      // Sampled alone, the first cascade was stretched over all of them: wrong sun shadows everywhere.
      if (resuelta->q == kCuartosNativos && resuelta->profundidad && ancho_fetch == resuelta->ancho &&
          alto_fetch > resuelta->alto &&
          alto_fetch % resuelta->alto == 0 && alto_fetch / resuelta->alto <= 4) {
        if (const ImagenDk* apilada = ResueltaApilada(base & 0x1FFFFFFF, *resuelta, alto_fetch)) {
          resuelta = apilada;
          valido_hasta = fotograma_ ? fotograma_ - 1 : 0;  // looked at again on every draw, as the corners below
        }
      }
      // Read smaller than it is: its corner of the fetch's size (Dead Space 2's 320x180 blur levels live in
      // 640-wide textures; sampled whole, the final image came out in stretched vertical strips). Depth too: Dead
      // Space 3's half-size depth is resolved 640 wide and read as 576x360; sampled whole, its ambient occlusion and
      // depth of field were squeezed to 0.9 of the screen (outlines of the characters beside them).
      // (fc3_dk_escala_3d: not for a scaled texture, whose crop would be in host texels: sampled whole.)
      if (resuelta->q == kCuartosNativos && ancho_fetch <= resuelta->ancho && alto_fetch <= resuelta->alto &&
          (ancho_fetch < resuelta->ancho || alto_fetch < resuelta->alto)) {
        if (const ImagenDk* recortada = ResueltaRecortada(*resuelta, ancho_fetch, alto_fetch)) {
          resuelta = recortada;
          // Looked at again on every draw: a resolve later in the frame must reach the copy.
          valido_hasta = fotograma_ ? fotograma_ - 1 : 0;
        }
      }
      // Resolved textures report their size like any other (without it the shadow PCF taps collapse).
      // fc3_dk_escala_3d: the GUEST size (plan 2.5), so texel offsets span the same screen footprint as at native.
      ancho_out = AnchoGuest(*resuelta);
      alto_out = AltoGuest(*resuelta);
      if (resuelta->profundidad) {
        // fc3-switch (PROTOTYPE): fetched as a color format (k_8_8_8_8): the hardware returns the D24S8 word's bytes,
        // stencil in X. Far Cry 3's pre-lighting passes classify pixels by that stencil (.z after the ARGB swizzle);
        // with depth in every channel no light was drawn. Asking here makes the next resolves fill the RGBA8 copy.
        const uint32_t formato_fetch = f[1] & 0x3F;
        if (formato_fetch != 22 && formato_fetch != 23) {
          ZComoColor& c = z_como_color_[base & 0x1FFFFFFF];
          if (c.escrita && ancho_fetch <= AnchoGuest(c.imagen) && alto_fetch <= AltoGuest(c.imagen)) {
            if (AnchoGuest(c.imagen) == ancho_fetch && AltoGuest(c.imagen) == alto_fetch) {
              puntual = true;
              return VistaDe(c.imagen, swizzle, kSwizzleRGBA);
            }
            if (c.imagen.q == kCuartosNativos) {
              if (const ImagenDk* recortada = ResueltaRecortada(c.imagen, ancho_fetch, alto_fetch)) {
                valido_hasta = fotograma_ ? fotograma_ - 1 : 0;
                puntual = true;
                return VistaDe(*recortada, swizzle, kSwizzleRGBA);
              }
            }
          }
          if (g_fc4_traza_tamano) {
            REXLOG_WARN("[fc4-size] frame {} draw {}: {:08X} {}x{} read as colour WITHOUT its stencil copy (copy {} {}x{})",
                        fotograma_, dibujados_, base, ancho_fetch, alto_fetch, c.escrita, c.imagen.ancho, c.imagen.alto);
          }
          Avisar(42, "profundidad resuelta leida como color sin su copia con estencil todavia: se lee la profundidad");
        }
        // A depth copy (k_24_8): depth in R, which the fetch swizzle distributes; read unfiltered.
        puntual = true;
        return VistaDe(*resuelta, swizzle, kSwizzleRRRR);
      }
      // The emulation's copy swaps channels in memory (copy_dest_swap) and the fetch swizzle undoes it; here the copy
      // is image to image, so the swap goes into the host channels.
      const uint16_t host = resuelta->intercambio_rb ? kSwizzleBGRA : kSwizzleRGBA;
      // A k_16_16 target (fixed point, -32..32) read back as a k_16_16 texture, as the hardware's bits would read
      // (unsigned: about value / 64; signed: value / 32) times 2^exp_adjust of the fetch constant (dword 3, bits 13-18).
      // Off by default: Gears of War 2 and Dead Space 3 read the value they wrote. (Dead Space 3's deferred lighting
      // buffer, k_16_16_16_16, is scaled by its resolve's copy_dest_exp_bias of -5 instead, which the copy applies;
      // converting it here as well made the scene black.)
      const int32_t exp_adjust = int32_t(f[3] << 13) >> 26;  // bits 13-18, signed
      // The 10:10:10:2 HDR resolve is sampled with exp_adjust +2/+3 by FC3's post shaders.
      // Zero fixed-point channels leaves the normalized components intact; the float copy applies the fetch scale.
      if ((f[1] & 0x3F) == 54 && resuelta->formato == DkImageFormat_RGB10A2_Unorm && !signos && exp_adjust) {
#if defined(FC3_GAME_FC4)
        if (exp_en_shader && exp_adjust >= -7 && exp_adjust <= 7) {
          *exp_en_shader = exp_adjust;
          return VistaDe(*resuelta, swizzle, host);
        }
#endif
        if (const ImagenDk* scaled = ResueltaFija16(*resuelta, 0, 0, exp_adjust)) {
          valido_hasta = fotograma_ ? fotograma_ - 1 : 0;
          return VistaDe(*scaled, swizzle, host);
        }
      }
      // fc3-switch 2026-11-09 (fc3_dk_exp_adjust_rgba8): FC3's FXAA 360 pass (PS 2382) reads its 8_8_8_8 input through
      // three fetch constants with exp_adjust 0, -1 and -2 (x1, x0.5, x0.25) and adds the scaled taps as averages;
      // ignored, the edge taps came out 2-4x too bright: outlines on every edge. A scaled copy, as for the HDR above.
      // fc3_dk_exp_adjust_float16 (2026-11-09): the same for 16_16_16_16_FLOAT resolves: FC3 resolves its half-res HDR
      // (640x352) with copy_dest_exp_bias +11 and reads it with exp_adjust -14; only the +11 was applied (x16384).
      const bool escalar_float16 = (f[1] & 0x3F) == 26 && resuelta->formato == DkImageFormat_RGBA16_Float && !signos &&
                                   exp_adjust && REXCVAR_GET(fc3_dk_exp_adjust_float16);
      if (escalar_float16) {
        if (const ImagenDk* scaled = ResueltaFija16(*resuelta, 0, 0, exp_adjust)) {
          valido_hasta = fotograma_ ? fotograma_ - 1 : 0;
          return VistaDe(*scaled, swizzle, host);
        }
      }
      if ((f[1] & 0x3F) == 6 && resuelta->formato == DkImageFormat_RGBA8_Unorm && !signos && exp_adjust &&
          REXCVAR_GET(fc3_dk_exp_adjust_rgba8)) {
#if defined(FC3_GAME_FC4)
        if (exp_en_shader && exp_adjust >= -7 && exp_adjust <= 7 &&
            !REXCVAR_GET(fc3_dk_exp_adjust_rgba8_8bits)) {
          *exp_en_shader = exp_adjust;
          return VistaDe(*resuelta, swizzle, host);
        }
#endif
        if (const ImagenDk* scaled = ResueltaFija16(*resuelta, 0, 0, exp_adjust)) {
          valido_hasta = fotograma_ ? fotograma_ - 1 : 0;
          return VistaDe(*scaled, swizzle, host);
        }
      }
#if defined(FC3_GAME_FC4)
      // FC4's terrain shadow heights: resolved with copy_dest_exp_bias +11 as integers and read with exp_adjust -16.
      // The float image holds the integer's value; without the -16 every height saturated (fully shadowed ground).
      if ((f[1] & 0x3F) == 25 && resuelta->formato == DkImageFormat_RG16_Float && !signos && exp_adjust &&
          REXCVAR_GET(fc4_fix_terrain_shadow)) {
        if (const ImagenDk* scaled = ResueltaFija16(*resuelta, 0, 0, exp_adjust)) {
          valido_hasta = fotograma_ ? fotograma_ - 1 : 0;
          return VistaDe(*scaled, swizzle, host);
        }
      }
#endif
      if ((f[1] & 0x3F) == 25 && resuelta->formato == DkImageFormat_RG16_Float && REXCVAR_GET(nfsmw_dk_16_16_fijo)) {
        if (const ImagenDk* convertida = ResueltaFija16(*resuelta, signos, 2, exp_adjust)) {
          return VistaDe(*convertida, swizzle, host);
        }
      }
      if (signos) {
        // Signed or biased channels: a converted copy (Dead Space 2's normal buffer is written as n * 0.5 + 0.5 into an
        // 8_8_8_8 target and read back biased, so its lights had every normal positive). All gamma: an sRGB view.
        if (const ImagenDk* convertida = ResueltaConSigno(*resuelta, signos)) {
          return VistaDe(*convertida, swizzle, host);
        }
        return VistaDe(*resuelta, swizzle, host, FormatoVistaSigno(resuelta->formato, signos));
      }
      return VistaDe(*resuelta, swizzle, host);
    }
  }
  MedirTexturas perfil_layout(kTexGuestLayout);
  const uint32_t formato = f[1] & 0x3F;
  FormatoDk tf;
  if (!FormatoDe(formato, tf)) {
    Avisar(400 + formato, "formato de textura todavia no soportado: se usa una vacia");
    TrazaTexturaVacia(f, 897);
    return VaciaDe(tipo_shader);
  }
#if defined(FC3_GAME_FC4)
  // The light-probe fetch uses 8-in-32 on a packed RG16 texel. The generic 16-bit path ignores that mode.
  const bool endian32 = coeficiente_fc4 && CoeficienteEndian32Fc4(f);
  if (endian32) {
    tf.unidad_orden = 4;
  }
#else
  constexpr bool endian32 = false;
#endif
  const DkImageFormat formato_vista = FormatoVistaSigno(tf.formato, signos);
  if (signos && formato_vista == DkImageFormat_None) {
    Avisar(31, "texturas con signo o gamma mezclados o sesgados: se leen sin signo");
    // Record the actual fetch, not only the once-per-cause warning, so that a
    // reference capture can identify which material and channels are affected.
    static uint32_t detalles_signo = 0;
    if (detalles_signo < 16) {
      ++detalles_signo;
      REXLOG_WARN("[deko3d] causa 31: base {:08X} formato {} signos {:02X} swizzle {:03X} fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                  base, formato, signos, swizzle, f[0], f[1], f[2], f[3], f[4], f[5]);
    }
  }
  // size_2d: 13 + 13 bits; size_3d: 11 + 11 + 10 bits (xenos.h).
  const uint32_t ancho = volumen ? (f[2] & 0x7FF) + 1 : (f[2] & 0x1FFF) + 1;
  const uint32_t alto = volumen ? ((f[2] >> 11) & 0x7FF) + 1 : ((f[2] >> 13) & 0x1FFF) + 1;
  const uint32_t fondo = volumen ? ((f[2] >> 22) & 0x3FF) + 1 : 0;
  if (volumen && tf.bloque > 1) {
    Avisar(38, "textura 3D comprimida: se usa una vacia");
    TrazaTexturaVacia(f, 917);
    return VaciaDe(tipo_shader);
  }
  const uint32_t capas = cubo ? 6 : 1;
  const uint32_t bloques_x = (ancho + tf.bloque - 1) / tf.bloque;
  const uint32_t bloques_y = (alto + tf.bloque - 1) / tf.bloque;
  const uint32_t pitch_bloques = std::max<uint32_t>((((f[0] >> 22) & 0x1FF) << 5) / tf.bloque, 1);
  // Cubemap faces are consecutive: each takes its base level with rows and columns aligned to 32 blocks and the
  // total to 4 KB (GetGuestTextureLayout).
  const uint64_t zancada_cara =
      (uint64_t((pitch_bloques + 31) & ~uint32_t(31)) * tf.bytes * ((bloques_y + 31) & ~uint32_t(31)) + 4095) &
      ~uint64_t(4095);
  const uint32_t claves[5] = {f[0] & 0xFFC003FC, f[1], f[2], (f[4] >> 2) & 0xFF,
                            (f[5] >> 9) | (uint32_t(endian32) << 30) | (uint32_t(cara0) << 31)};
  const uint64_t clave = XXH3_64bits(claves, sizeof(claves));

  // Mip levels with the rules of GetSubresourcesFromFetchConstant: no mip address, no mips; the maximum clamped to the
  // size; without the base or with a minimum above 0, the base is not read. 3D textures: base only.
  static const bool mipmaps = REXCVAR_GET(nfsmw_nativo_mipmaps);
  const bool mosaico = (f[0] >> 31) & 0x1;
  const uint64_t dir_base = uint64_t(base) & 0x1FFFFFFF;
  const uint64_t dir_mips = cara0 ? 0 : uint64_t((f[5] >> 12) & 0x1FFFF) << 12;
  const uint32_t nivel_empaquetado =
      mipmaps && !volumen && ((f[5] >> 11) & 0x1) ? NivelEmpaquetado(ancho, alto) : UINT32_MAX;
  uint32_t nivel_max = 0;
  bool leer_base = true;
  if (mipmaps && !volumen && dir_mips != 0) {
    const uint32_t tam_max = Log2Suelo(std::max(ancho, alto));
    uint32_t nivel_min = std::min((f[4] >> 2) & 0xFu, tam_max);
    nivel_max = std::max(std::min((f[4] >> 6) & 0xFu, tam_max), nivel_min);
    if (nivel_max != 0) {
      if (dir_base == 0) {
        nivel_min = std::max(nivel_min, 1u);
      }
      leer_base = nivel_min == 0;
    }
  }
  // Mip regions from dir_mips (GetGuestTextureLayout): rows of 32 blocks from the size rounded up to a power of 2
  // (and 256-byte rows if linear), layers aligned to 4 KB; the packed tail's levels share its first region.
  struct RegionMip {
    uint64_t desplazamiento = 0;
    uint64_t fila_bytes = 0;
    uint64_t zancada = 0;
    uint32_t pitch_bloques = 0;
  };
  std::array<RegionMip, 16> regiones{};
  uint64_t extension_mips = 0;
  if (nivel_max != 0) {
    const uint32_t ultima = nivel_empaquetado == 0 ? 0 : std::min(nivel_max, nivel_empaquetado);
    for (uint32_t s = nivel_empaquetado == 0 ? 0 : 1; s <= ultima; ++s) {
      RegionMip& region = regiones[s];
      const uint32_t fila_texels = std::max(std::bit_ceil(ancho) >> s, 1u);
      const uint32_t filas_texels = std::max(std::bit_ceil(alto) >> s, 1u);
      region.pitch_bloques = ((fila_texels + tf.bloque - 1) / tf.bloque + 31) & ~31u;
      region.fila_bytes = uint64_t(region.pitch_bloques) * tf.bytes;
      if (!mosaico) {
        region.fila_bytes = (region.fila_bytes + 255) & ~uint64_t(255);
      }
      const uint64_t filas_bloques = uint64_t(((filas_texels + tf.bloque - 1) / tf.bloque + 31) & ~31u);
      region.zancada = (region.fila_bytes * filas_bloques + 4095) & ~uint64_t(4095);
      region.desplazamiento = extension_mips;
      extension_mips += region.zancada * capas;
    }
    if (dir_mips + extension_mips > kMemoriaFisica) {
      nivel_max = 0;  // the mips would go past memory: base only
      extension_mips = 0;
      leer_base = true;
    }
  }
  // With the packed tail from level 0 (short side of 16 texels or less), the base does not start at its address
  // either.
  uint32_t base_ox = 0;
  uint32_t base_oy = 0;
  if (nivel_empaquetado == 0 && !REXCVAR_GET(fc3_dk_cola_base_en_origen)) {
    DesplazamientoEmpaquetado(ancho, alto, tf.bloque, 0, base_ox, base_oy);
  }

  // The game's dynamic cubemaps (the car's environment, the rear-view mirror's face): their faces are resolves to
  // consecutive addresses, so the guest memory never holds them. Each face is copied from its resolved texture into
  // the cube's layer once per frame, at the first draw that samples it (the Vulkan path does the same in its upload
  // command buffer, a frame later).
  if (cubo) {
    std::array<const ImagenDk*, 6> caras{};
    bool resueltas = true;
    for (uint32_t c = 0; c < 6 && resueltas; ++c) {
      caras[c] = TexturaResuelta(uint32_t((dir_base + c * zancada_cara) & 0x1FFFFFFF));
      resueltas = caras[c] && !caras[c]->profundidad && caras[c]->formato == DkImageFormat_RGBA8_Unorm &&
                  caras[c]->ancho >= ancho && caras[c]->alto >= alto;
    }
    if (resueltas) {
      ultima_dep_resuelta_ = true;
      TexturaDk& cubo_resuelto = texturas_[clave ^ 0x9E3779B97F4A7C15ull];
      if (!cubo_resuelto.imagen.viva) {
        if (!CrearImagen(cubo_resuelto.imagen, DkImageType_Cubemap, DkImageFormat_RGBA8_Unorm, ancho, alto, 1, 1, 0,
                         "cubo de caras resueltas")) {
          texturas_.erase(clave ^ 0x9E3779B97F4A7C15ull);
          Avisar(32, "no se pudo crear una textura");
          TrazaTexturaVacia(f, 1011);
          return VaciaDe(tipo_shader);
        }
        cubo_resuelto.bytes = uint64_t(ancho) * alto * 4 * 6;
        bytes_texturas_ += cubo_resuelto.bytes;
        ++texturas_creadas_;
        REXLOG_INFO("[deko3d] cubo {:08X} {}x{} con sus caras resueltas", base, ancho, alto);
      }
      if (cubo_resuelto.fotograma != fotograma_) {
        cubo_resuelto.fotograma = fotograma_;
        // Only the faces resolved since the last refresh (the game redraws one face per frame or fewer). Transfers
        // on the copy engine: no 3D state changes, so the pass and a deferred sky stay as they are.
        bool alguna = false;
        DkImageView destino;
        dkImageViewDefaults(&destino, &cubo_resuelto.imagen.imagen);
        for (uint32_t c = 0; c < 6; ++c) {
          if (cubo_resuelto.caras_version[c] == caras[c]->version + 1) {
            continue;  // stored as version + 1, so a new cube (all 0) copies every face
          }
          cubo_resuelto.caras_version[c] = caras[c]->version + 1;
          if (!alguna) {
            alguna = true;
            MarcarGpu(kGpuCopias);
            AntesDeTransferir();
          }
          DkImageView origen;
          dkImageViewDefaults(&origen, &caras[c]->imagen);
          const DkImageRect a = {0, 0, 0, ancho, alto, 1};
          const DkImageRect b = {0, 0, c, ancho, alto, 1};
          dkCmdBufCopyImage(nucleo_.comandos(), &origen, &a, &destino, &b, 0);
        }
        if (alguna) {
          ++cubos_refrescados_;
          if (g_.pase_valido) {
            MarcarGpu(categoria_pase_);
          }
        }
      }
      ancho_out = cubo_resuelto.imagen.ancho;
      alto_out = cubo_resuelto.imagen.alto;
      return VistaDe(cubo_resuelto.imagen, swizzle, caras[0]->intercambio_rb ? kSwizzleBGRA : kSwizzleRGBA);
    }
  }

  // A volume whose slices were resolved (Copiar keeps slice z at base + z * width * height * 4): its 3D image is made
  // from them, each changed slice copied into its layer once per frame, as the cubemaps of resolved faces above.
  if (volumen) {
    // What the 3D fetches look like, a few distinct ones: to see whether they are the volumes resolved by slices.
    static std::vector<uint64_t> vistos;
    const uint64_t firma = dir_base ^ (uint64_t(ancho) << 32) ^ (uint64_t(alto) << 44) ^ (uint64_t(fondo) << 54);
    if (vistos.size() < 16 && std::find(vistos.begin(), vistos.end(), firma) == vistos.end()) {
      vistos.push_back(firma);
      uint32_t encontradas = 0;
      for (uint32_t z = 0; z < fondo && z < 64; ++z) {
        encontradas += TexturaResuelta(uint32_t((dir_base + uint64_t(z) * ancho * alto * 4) & 0x1FFFFFFF)) != nullptr;
      }
      REXLOG_INFO("[deko3d] volumen muestreado {:08X} {}x{}x{} formato {} {}, mips {:08X}; capas resueltas en "
                  "base + z * {}: {} de {}",
                  base, ancho, alto, fondo, formato, mosaico ? "en mosaico" : "lineal", uint32_t(dir_mips),
                  ancho * alto * 4, encontradas, fondo);
    }
  }
  if (volumen && fondo > 1 && fondo <= 64) {
    std::vector<const ImagenDk*> capas(fondo);
    bool resueltas = true;
    for (uint32_t z = 0; z < fondo && resueltas; ++z) {
      capas[z] = TexturaResuelta(uint32_t((dir_base + uint64_t(z) * ancho * alto * 4) & 0x1FFFFFFF));
      resueltas = capas[z] && !capas[z]->profundidad && capas[z]->formato == DkImageFormat_RGBA8_Unorm &&
                  capas[z]->ancho >= ancho && capas[z]->alto >= alto;
    }
    if (resueltas) {
      ultima_dep_resuelta_ = true;
      VolumenResuelto& v = volumenes_resueltos_[clave];
      if (!v.imagen.viva) {
        if (!CrearImagen(v.imagen, DkImageType_3D, DkImageFormat_RGBA8_Unorm, ancho, alto, fondo, 1, 0,
                         "volumen de capas resueltas")) {
          volumenes_resueltos_.erase(clave);
          Avisar(32, "no se pudo crear una textura");
          TrazaTexturaVacia(f, 1087);
          return VaciaDe(tipo_shader);
        }
        v.versiones.assign(fondo, 0);
        REXLOG_INFO("[deko3d] volumen {:08X} {}x{}x{} con sus capas resueltas", base, ancho, alto, fondo);
      }
      if (v.fotograma != fotograma_) {
        v.fotograma = fotograma_;
        bool alguna = false;
        DkImageView destino;
        dkImageViewDefaults(&destino, &v.imagen.imagen);
        for (uint32_t z = 0; z < fondo; ++z) {
          if (v.versiones[z] == capas[z]->version + 1) {
            continue;  // stored as version + 1, so a new volume copies every slice
          }
          v.versiones[z] = capas[z]->version + 1;
          if (!alguna) {
            alguna = true;
            MarcarGpu(kGpuCopias);
            AntesDeTransferir();
          }
          DkImageView origen;
          dkImageViewDefaults(&origen, &capas[z]->imagen);
          const DkImageRect a = {0, 0, 0, ancho, alto, 1};
          const DkImageRect b = {0, 0, z, ancho, alto, 1};
          dkCmdBufCopyImage(nucleo_.comandos(), &origen, &a, &destino, &b, 0);
        }
        if (alguna && g_.pase_valido) {
          MarcarGpu(categoria_pase_);
        }
      }
      ancho_out = ancho;
      alto_out = alto;
      return VistaDe(v.imagen, swizzle, capas[0]->intercambio_rb ? kSwizzleBGRA : kSwizzleRGBA);
    }
  }

  perfil_layout.Stop();
  MedirTexturas perfil_imagen(kTexGuestImageView);
  TexturaDk& textura = texturas_[clave];
  if (!textura.imagen.viva) {
    // BC: the size in whole blocks, as the Vulkan backend (the shaders' 1/size is the host size).
    const uint32_t ancho_host = tf.bloque > 1 ? (ancho + 3) & ~uint32_t(3) : ancho;
    const uint32_t alto_host = tf.bloque > 1 ? (alto + 3) & ~uint32_t(3) : alto;
    const uint32_t niveles = std::min(nivel_max + 1, Log2Suelo(std::max(ancho_host, alto_host)) + 1);
    if (!CrearImagen(textura.imagen, cubo ? DkImageType_Cubemap : volumen ? DkImageType_3D : DkImageType_2D,
                     tf.formato, ancho_host, alto_host, volumen ? fondo : 1, niveles, 0, "textura")) {
      texturas_.erase(clave);
      Avisar(32, "no se pudo crear una textura");
      TrazaTexturaVacia(f, 1133);
      return VaciaDe(tipo_shader);
    }
    for (uint32_t n = 0; n < niveles; ++n) {
      textura.bytes += uint64_t((std::max(ancho_host >> n, 1u) + tf.bloque - 1) / tf.bloque) *
                       ((std::max(alto_host >> n, 1u) + tf.bloque - 1) / tf.bloque) * tf.bytes * capas *
                       (fondo ? fondo : 1);
    }
    bytes_texturas_ += textura.bytes;
    ++texturas_creadas_;
    // fc3-switch 2026-11-08 DIAGNOSTIC: big textures and their mip fields (owner: shimmering / "stretched" textures).
    static uint32_t grandes = 0;
    if (std::max(ancho, alto) >= 256 && grandes < 300) {
      ++grandes;
      REXLOG_INFO("[mips] {:08X} {}x{} fmt {} niveles {} f4 min {} max {} dir_mips {:08X} empaquetado {} leer_base {}",
                  base, ancho, alto, formato, niveles, (f[4] >> 2) & 0xF, (f[4] >> 6) & 0xF, uint32_t(dir_mips),
                  (f[5] >> 11) & 0x1, leer_base);
    }
    if (texturas_creadas_ <= 48) {
      REXLOG_INFO("[deko3d] textura {:08X} {}x{} formato {} {} orden {} pitch {} swizzle {:03X}{}; niveles {}", base,
                  ancho, alto, formato, mosaico ? "en mosaico" : "lineal", (f[1] >> 6) & 0x3,
                  ((f[0] >> 22) & 0x1FF) << 5, swizzle, cubo ? " (cubo)" : volumen ? " (3D)" : "", niveles);
    }
  }
  const uint32_t ranura = VistaDe(textura.imagen, swizzle, tf.swizzle_host, formato_vista);
  perfil_imagen.Stop();
  // Until its next check nothing about it changes: the draws' per-fetch cache keeps the answer that long.
  auto listo = [&]() {
    valido_hasta = textura.siguiente > fotograma_ ? textura.siguiente - 1 : fotograma_;
    // Experiment: regular 2D BC1 only. Resolved images returned above may
    // already have had their signs applied and must not be transformed twice.
    // fc3_sesgo_todos_formatos (EXPERIMENT, BX3): every regular (not resolved) COMPRESSED 2D texture: DXT2/3, DXT4/5, DXN,
    // DXT5A and their AS_16 forms (BX1 also biased uncompressed formats and broke the image). BC1 as before.
    static const bool todos = REXCVAR_GET(fc3_sesgo_todos_formatos);
    if (ranura && (formato == 18 || (todos && (formato == 19 || formato == 20 || formato == 49 || formato == 51 ||
                                                formato == 52 || formato == 53 || formato == 59))) && !cubo && !cara0 && !volumen && formato_vista == DkImageFormat_None) {
      sesgo_sin_convertir = MascaraSesgoTextura(signos, swizzle);
    }
    return ranura;
  };
  ancho_out = textura.imagen.ancho;
  alto_out = textura.imagen.alto;
  if (textura.fotograma == fotograma_) {
    return listo();  // already checked this frame
  }
  if (textura.con_contenido && fotograma_ < textura.siguiente) {
    return listo();
  }
  textura.fotograma = fotograma_;
  g_diag_activo = false;  // fc3_tex_ruido_diag: set again below only by this texture's raw hash
  uint64_t huella_base_actual = 0;
  uint32_t extension_base_actual = 0;
  bool huella_base_lista = false;
  // 2D and cubemaps: the guest bytes are fingerprinted before untiling; unchanged, nothing to do.
  if (!volumen) {
    MedirTexturas perfil_hash(1);
    const uint32_t log2_bloque = Log2Bytes(tf.bytes);
    const uint32_t bloques_x_leidos = bloques_x + base_ox;
    const uint32_t bloques_y_leidos = bloques_y + base_oy;
    const uint64_t extension_capa =
        mosaico ? uint64_t(std::max<int64_t>(DesplazamientoMosaico2D(int32_t((bloques_x_leidos - 1) & ~31u),
                                                                     int32_t((bloques_y_leidos - 1) & ~31u),
                                                                     pitch_bloques, log2_bloque),
                                             0)) +
                      (log2_bloque == 0 ? 0xA00u : log2_bloque == 1 ? 0xC00u : (0x400u << log2_bloque))
                : uint64_t(std::max(pitch_bloques, bloques_x_leidos)) * tf.bytes * (bloques_y_leidos - 1) +
                      uint64_t(bloques_x_leidos) * tf.bytes;
    const uint64_t extension = (capas - 1) * zancada_cara + extension_capa;
    if (dir_base + extension <= kMemoriaFisica) {
      // At the maximum interval, from 32 to 39 depending on the texture, so they do not coincide.
      auto sin_cambios = [&] {
        static const uint32_t max_iv = uint32_t(std::clamp(REXCVAR_GET(fc4_dk_tex_max_interval), 16, 256));
        textura.intervalo = textura.nivel_vacio ? 1 : std::min<uint32_t>(textura.intervalo * 2, max_iv);
        textura.siguiente = fotograma_ + textura.intervalo + (textura.intervalo == max_iv ? (clave >> 7) & 7 : 0);
        return listo();
      };
      if (muestreo_huellas_ < 0) {
        const int32_t cada = REXCVAR_GET(nfsmw_nativo_huellas_muestreo);
        muestreo_huellas_ = cada >= 2 ? std::min<int32_t>(cada, 64) : 0;
        presupuesto_huellas_ = uint64_t(std::max(REXCVAR_GET(nfsmw_nativo_huellas_kb_fotograma), 0)) * 1024;
        REXLOG_INFO("[deko3d] texturas estables: recomprobacion por muestreo {}; presupuesto {} KB por fotograma",
                    muestreo_huellas_ ? fmt::format("SI, 1 de cada {} completa, las {} primeras con las dos huellas",
                                                    muestreo_huellas_, kMuestrasAComprobar)
                                      : std::string("no"),
                    presupuesto_huellas_ >> 10);
      }
      // The sampled recheck (the Vulkan path's C3, nfsmw_nativo_huellas_muestreo): a stable texture (interval 8 or
      // more) whose sample matches is taken as unchanged; 1 in N of its rechecks is still whole, and the first
      // kMuestrasAComprobar compute both hashes (one disagreement switches sampling off). Not for textures whose
      // sample would read more than half of their bytes.
      const uint64_t bytes_completa = extension + extension_mips;
      const uint64_t bytes_de_muestra = BytesMuestra(extension) + BytesMuestra(extension_mips);
      const bool con_muestra = muestreo_huellas_ > 0 && textura.con_contenido && textura.intervalo >= 4 &&
                               !textura.nivel_vacio &&
                               bytes_de_muestra * 2 <= bytes_completa &&
                               (bases_sin_muestra_.empty() || !bases_sin_muestra_.count(uint32_t(base)));
      const bool muestra_util = con_muestra && textura.intervalo >= 8 && textura.muestra_valida;
      const bool solo_muestra = muestra_util && muestras_comprobadas_ >= kMuestrasAComprobar &&
                                textura.muestras_seguidas + 1u < uint32_t(muestreo_huellas_);
      const uint64_t bytes_huella = solo_muestra ? bytes_de_muestra : bytes_completa + (con_muestra ? bytes_de_muestra : 0);
      // The per-frame budget: textures that doubled their interval together (one zone) are rechecked in the same
      // frame; a stable one that does not fit waits 1-2 frames (kAplazamientoMax times in a row at most). New and
      // changing textures never wait.
      if (fotograma_huellas_ != fotograma_) {
        fotograma_huellas_ = fotograma_;
        bytes_huella_fotograma_ = 0;
      }
      if (presupuesto_huellas_ && textura.con_contenido && textura.intervalo >= 8 && !textura.nivel_vacio &&
          textura.aplazamientos < kAplazamientoMax && bytes_huella_fotograma_ > 0 &&
          bytes_huella_fotograma_ + bytes_huella > presupuesto_huellas_) {
        ++textura.aplazamientos;
        ++huellas_aplazadas_;
        textura.siguiente = fotograma_ + 1 + (clave & 1);
        return listo();
      }
      textura.aplazamientos = 0;
      bytes_huella_fotograma_ += bytes_huella;
      bytes_huella_ += bytes_huella;
      const uint8_t* const crudo_base = memoria_->TranslatePhysical(uint32_t(dir_base));
      const uint8_t* const crudo_mips = extension_mips ? memoria_->TranslatePhysical(uint32_t(dir_mips)) : nullptr;
      uint64_t muestra = 0;
      if (con_muestra) {
        muestra = HuellaMuestra(crudo_base, extension, 0);
        if (extension_mips) {
          muestra = HuellaMuestra(crudo_mips, extension_mips, muestra);
        }
      }
      const bool muestra_igual = muestra_util && muestra == textura.huella_muestra;
      if (solo_muestra && muestra_igual) {
        ++textura.muestras_seguidas;
        ++muestras_aciertos_;
        bytes_ahorrados_muestra_ += bytes_completa - bytes_de_muestra;
        return sin_cambios();
      }
      if (solo_muestra) {
        ++muestras_distintas_;  // the sample changed: now the whole hash
        bytes_huella_fotograma_ += bytes_completa;
        bytes_huella_ += bytes_completa;
      }
      // The macro tiles the untiling reads (first layer): for 4+ byte blocks each 32x32-block macro tile is one
      // contiguous run of 1024 blocks (xenos.h DesplazamientoMosaico2D), at index tx + ty * macros per row.
      const bool teselas_posibles = mosaico && log2_bloque >= 2;
      auto huella_teselas = [&]() {
        const uint32_t macros_fila = ((pitch_bloques + 31) & ~31u) >> 5;
        const uint32_t tx_n = (bloques_x_leidos + 31) >> 5, ty_n = (bloques_y_leidos + 31) >> 5;
        const size_t tam = size_t(1024) << log2_bloque;
        uint64_t h = 0;
        for (uint32_t ty = 0; ty < ty_n; ++ty) {
          for (uint32_t tx = 0; tx < tx_n; ++tx) {
            const size_t desp = size_t(tx + ty * macros_fila) * tam;
            if (desp + tam > extension) continue;  // outside the range: never read
            h = XXH3_64bits_withSeed(crudo_base + desp, tam, h);
          }
        }
        return h;
      };
      const bool hash_teselas = REXCVAR_GET(fc3_tex_hash_teselas);  // live (cpu_ab_*): a switch re-uploads once
      uint64_t huella = (hash_teselas && teselas_posibles && capas == 1) ? huella_teselas() ^ 0x7E5E1A5ull
                                                                          : XXH3_64bits(crudo_base, size_t(extension));
      if (!hash_teselas && capas == 1 && leer_base && extension <= (2u << 20)) {
        huella_base_actual = huella;
        extension_base_actual = uint32_t(extension);
        huella_base_lista = true;
      }
      static const bool diag_ruido = REXCVAR_GET(fc3_tex_ruido_diag);
      g_diag_activo = false;
      if (diag_ruido) {
        DiagRuido ahora;
        ahora.base = huella;
        ahora.mips = extension_mips ? XXH3_64bits(crudo_mips, size_t(extension_mips)) : 0;
        // The macro tiles the untiling reads (first layer): contiguous runs of 1024 blocks for 4+ byte blocks.
        g_diag_teselas_ok = teselas_posibles;
        if (g_diag_teselas_ok) {
          ahora.teselas = huella_teselas();
        }
        DiagRuido& antes = g_diag_ruido[uint32_t(base)];
        g_diag_activo = textura.con_contenido;
        g_diag_cambio_base = antes.base != ahora.base;
        g_diag_cambio_mips = antes.mips != ahora.mips;
        g_diag_cambio_teselas = antes.teselas != ahora.teselas;
        antes = ahora;
      }
      // fc3_texcruda_bases (DIAGNOSTIC): the guest bytes of the listed bases, once each.
      if (const std::string lista = REXCVAR_GET(fc3_texcruda_bases); !lista.empty()) {
        static std::unordered_map<uint32_t, bool> volcadas;
        static std::vector<uint32_t> pedidas;
        static bool leidas = false;
        if (!leidas) {
          leidas = true;
          size_t i = 0;
          while (i < lista.size()) {
            const size_t j = lista.find(',', i);
            const std::string t = lista.substr(i, j == std::string::npos ? std::string::npos : j - i);
            if (!t.empty()) pedidas.push_back(uint32_t(std::strtoul(t.c_str(), nullptr, 16)) & 0x1FFFF000u);
            if (j == std::string::npos) break;
            i = j + 1;
          }
        }
        const uint32_t b = uint32_t(base) & 0x1FFFF000u;
        // fc3-switch 2026-11-11 DIAGNOSTIC (AO specks): every hash of a listed base (does the AO's 4x4 rotation
        // texture change from frame to frame?), 400 lines at most.
        if (std::find(pedidas.begin(), pedidas.end(), b) != pedidas.end()) {
          static uint32_t lineas_hash = 0;
          if (lineas_hash < 400) {
            ++lineas_hash;
            REXLOG_INFO("[texhash] frame {} {:08X} {}x{} fmt {}: hash {:016X} (previous {:016X}) first bytes {:08X} {:08X}",
                        fotograma_, b, ancho, alto, formato, huella, textura.huella_cruda,
                        extension >= 4 ? *reinterpret_cast<const uint32_t*>(crudo_base) : 0u,
                        extension >= 8 ? *reinterpret_cast<const uint32_t*>(crudo_base + 4) : 0u);
          }
        }
        if (std::find(pedidas.begin(), pedidas.end(), b) != pedidas.end() && !volcadas[b]) {
          volcadas[b] = true;
          for (int parte = 0; parte < 2; ++parte) {
            const uint8_t* datos = parte ? crudo_mips : crudo_base;
            const uint64_t n = parte ? extension_mips : extension;
            if (!datos || !n) continue;
            const std::string ruta =
                fmt::format("sdmc:/switch/fc3-nx/texcruda_{:08X}_{}.bin", b, parte ? "mips" : "base");
            if (FILE* fh = std::fopen(ruta.c_str(), "wb")) {
              std::fwrite(datos, 1, size_t(n), fh);
              std::fclose(fh);
            }
          }
          REXLOG_INFO("[texcruda] frame {} {:08X}: base {} bytes at {:08X}, mips {} bytes at {:08X}, {}x{} fmt {}, fetch "
                      "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                      fotograma_, b, extension, uint32_t(dir_base), extension_mips, uint32_t(dir_mips), ancho, alto,
                      formato, f[0], f[1], f[2], f[3], f[4], f[5]);
        }
      }
      // fc3-switch 2026-11-09 DIAGNOSTIC (black arm): zero share of the guest bytes of 512x1024 DXT1 textures, on
      // every full hash (each change or recheck), 200 lines at most.
      if (formato == 18 && ancho == 512 && alto == 1024) {
        static uint32_t lineas = 0;
        if (lineas < 200) {
          ++lineas;
          uint64_t ceros = 0;
          for (uint64_t i = 0; i < extension; ++i) ceros += crudo_base[i] == 0;
          REXLOG_INFO("[texceros] frame {} {:08X} 512x1024 dxt1: {} bytes, {:.1f}% zero, hash {:016X} (previous {:016X})",
                      fotograma_, base, extension, 100.0 * double(ceros) / double(std::max<uint64_t>(extension, 1)),
                      huella, textura.huella_cruda);
          // and the guest bytes of the first 3 such textures, once each, to the SD (decoded on the PC).
          static uint32_t escritas = 0;
          if (escritas < 3 && fotograma_ > 4500) {
            ++escritas;
            const std::string ruta = fmt::format("sdmc:/switch/fc3-nx/texcruda_{:08X}_f{}_w{}.bin", base, fotograma_,
                                                 f[0]);
            if (FILE* fh = std::fopen(ruta.c_str(), "wb")) {
              std::fwrite(crudo_base, 1, size_t(extension), fh);
              std::fclose(fh);
              REXLOG_INFO("[texceros] wrote {} ({} bytes, fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})", ruta,
                          extension, f[0], f[1], f[2], f[3], f[4], f[5]);
            }
          }
        }
      }
      if (extension_mips) {
        bool mips_por_teselas = REXCVAR_GET(fc3_tex_hash_mips_teselas) && teselas_posibles && capas == 1 &&
                                log2_bloque <= 4;
        uint64_t huella_mips = huella ^ 0x4D495054494C4553ull;  // separate fingerprint domains on A/B switches
        if (mips_por_teselas) {
          // Same source rectangles, packed offsets and region selection as the
          // LeerNivel loop below. Include partial tiles in full, and fall back
          // to the original hash if any complete tile exceeds the mapped range.
          for (uint32_t n = 1; n < textura.imagen.niveles && mips_por_teselas; ++n) {
            const uint32_t s = nivel_empaquetado == 0 ? 0 : std::min(n, nivel_empaquetado);
            uint32_t ox = 0, oy = 0;
            if (n >= nivel_empaquetado) {
              DesplazamientoEmpaquetado(ancho, alto, tf.bloque, n, ox, oy);
            }
            const uint32_t bx = (std::max(ancho >> n, 1u) + tf.bloque - 1) / tf.bloque;
            const uint32_t by = (std::max(alto >> n, 1u) + tf.bloque - 1) / tf.bloque;
            const uint32_t bx_host = (std::max(textura.imagen.ancho >> n, 1u) + tf.bloque - 1) / tf.bloque;
            const uint32_t by_host = (std::max(textura.imagen.alto >> n, 1u) + tf.bloque - 1) / tf.bloque;
            const uint64_t offset = regiones[s].desplazamiento;
            mips_por_teselas = offset <= extension_mips && teselas::VisitarTeselas2D(
                regiones[s].pitch_bloques, log2_bloque, ox, oy, std::min(bx, bx_host), std::min(by, by_host),
                extension_mips - offset, [&](uint64_t inicio, uint64_t bytes) {
                  huella_mips = XXH3_64bits_withSeed(crudo_mips + offset + inicio, size_t(bytes), huella_mips);
                });
          }
        }
        huella = mips_por_teselas ? huella_mips : XXH3_64bits_withSeed(crudo_mips, size_t(extension_mips), huella);
      }
      const bool completa_igual = textura.con_contenido && huella == textura.huella_cruda;
      if (muestra_util && !solo_muestra) {
        // The guard: this stable recheck computed both hashes.
        ++muestras_comprobadas_;
        if (muestra_igual && !completa_igual) {
          // A texture the game changes where the sample does not look (runs 9 and 10: the same 1024x1024 DXT1 at
          // 0CB7D000). That address is rechecked whole from now on and the guard starts again for the rest; a
          // fifth such texture switches sampling off for all.
          const bool apagar = bases_sin_muestra_.size() >= kBasesSinMuestraMax;
          REXLOG_WARN("[deko3d] la MUESTRA de la textura {:08X} {}x{} formato {} ({} KB de base y {} KB de mips) no "
                      "vio un cambio que la huella completa si (tras {} recomprobaciones con las dos): {}",
                      base, ancho, alto, formato, extension >> 10, extension_mips >> 10, muestras_comprobadas_,
                      apagar ? "se APAGA el muestreo de huellas"
                             : "esa direccion se comprueba siempre entera y la guardia vuelve a empezar");
          if (apagar) {
            muestreo_huellas_ = 0;
          } else {
            bases_sin_muestra_.insert(uint32_t(base));
            muestras_comprobadas_ = 0;
          }
          textura.muestra_valida = false;
        } else if (muestras_comprobadas_ == kMuestrasAComprobar) {
          REXLOG_INFO("[deko3d] muestreo de huellas: {} recomprobaciones con las dos huellas, ningun desacuerdo; sigue "
                      "con 1 de cada {} completa",
                      muestras_comprobadas_, muestreo_huellas_);
        }
      }
      if (completa_igual) {
        if (con_muestra && muestreo_huellas_ > 0) {
          textura.huella_muestra = muestra;
          textura.muestra_valida = true;
        }
        textura.muestras_seguidas = 0;
        return sin_cambios();
      }
      textura.muestra_valida = false;  // new content: its sample is taken at the next whole check
      textura.muestras_seguidas = 0;
      textura.huella_cruda = huella;
    }
  }
  // Every level, layer after layer, untiled and in host byte order.
  const ImagenDk& img = textura.imagen;
  std::array<size_t, 16> desplazamiento_nivel{};
  std::array<size_t, 16> bytes_capa_nivel{};
  size_t bytes_datos = 0;
  for (uint32_t n = 0; n < img.niveles; ++n) {
    const uint32_t bx_host = (std::max(img.ancho >> n, 1u) + tf.bloque - 1) / tf.bloque;
    const uint32_t by_host = (std::max(img.alto >> n, 1u) + tf.bloque - 1) / tf.bloque;
    desplazamiento_nivel[n] = bytes_datos;
    bytes_capa_nivel[n] = size_t(bx_host) * by_host * tf.bytes;
    bytes_datos += bytes_capa_nivel[n] * capas * (fondo ? fondo : 1);
  }

  // The first integration offloads only the base level. Mips retain the CPU
  // path; decoded-content diagnostics retain the whole original CPU path.
  const bool requiere_hash_cpu = REXCVAR_GET(fc3_trace_texture_reuploads) ||
                                 REXCVAR_GET(fc3_skip_identical_texture_uploads) || g_diag_activo;
  static const bool usar_compute = REXCVAR_GET(fc3_tex_gpu_untile);
  static const int limite_verificacion = std::clamp(REXCVAR_GET(fc3_tex_gpu_untile_verify), 0, 128);
  static const bool reusar_base = REXCVAR_GET(fc3_tex_gpu_reuse_base);
  static const int verificar_bases = std::clamp(REXCVAR_GET(fc3_tex_gpu_reuse_base_verify), 0, 128);
  bool base_reutilizada = reusar_base && usar_compute && !reutilizar_base_roto_ && !requiere_hash_cpu &&
      !volumen && !cubo && capas == 1 && leer_base && mosaico && img.niveles > 1 &&
      textura.con_contenido && !textura.nivel_vacio && huella_base_lista &&
      textura.huella_base_compute_valida && huella_base_actual == textura.huella_base_compute;
  // A base fingerprint is committed only after its upload is recorded, and is
  // computed from the exact frozen source that produced the GPU image.
  uint64_t huella_base_subida = 0;
  bool huella_base_subida_valida = false;
  bool verificar_mips_reutilizados = false;
  if (base_reutilizada && int(bases_reutilizadas_verificadas_.size()) < verificar_bases &&
      !bases_reutilizadas_verificadas_.count(clave)) {
    MedirTexturas perfil_verificacion(5);
    const uint32_t offset_lectura = (extension_base_actual + 255u) & ~255u;
    const uint64_t total = uint64_t(offset_lectura) + bytes_capa_nivel[0];
    const deko::Subida prueba = total <= (uint64_t(nucleo_.config().mb_subida) << 20) && total <= UINT32_MAX
        ? Reservar(uint32_t(total), 256) : deko::Subida{};
    if (!prueba) {
      base_reutilizada = false;  // failed diagnostic allocation: retain the full upload path
    } else {
      std::memcpy(prueba.cpu, memoria_->TranslatePhysical(uint32_t(dir_base)), extension_base_actual);
      if (XXH3_64bits(prueba.cpu, extension_base_actual) != textura.huella_base_compute) {
        // Guest data changed after the raw hash; this is a cache miss, not a failed image comparison.
        ++g_base_reuse_races;
        base_reutilizada = false;
      } else {
        std::vector<uint8_t> referencia(bytes_capa_nivel[0], 0);
        const uint32_t l2 = Log2Bytes(tf.bytes);
        const uint32_t bx_host = (img.ancho + tf.bloque - 1) / tf.bloque;
        if (l2 == 2) DesenmosaicarNivel<2>(prueba.cpu,pitch_bloques,base_ox,base_oy,bloques_x,bloques_y,bx_host,referencia.data());
        if (l2 == 3) DesenmosaicarNivel<3>(prueba.cpu,pitch_bloques,base_ox,base_oy,bloques_x,bloques_y,bx_host,referencia.data());
        if (l2 == 4) DesenmosaicarNivel<4>(prueba.cpu,pitch_bloques,base_ox,base_oy,bloques_x,bloques_y,bx_host,referencia.data());
        CambiarOrdenBytes(referencia.data(), referencia.size(), tf.unidad_orden, (f[1] >> 6) & 3);
        DkCmdBuf previos = nucleo_.ComandosPrevios();
        DkImageView view; dkImageViewDefaults(&view, &img.imagen);
        const uint32_t fila = bx_host * tf.bytes;
        const uint32_t by_host = (img.alto + tf.bloque - 1) / tf.bloque;
        const DkImageRect rect = {0, 0, 0, img.ancho, img.alto, 1};
        const DkCopyBuf lectura = {prueba.gpu + offset_lectura, fila, fila * by_host};
        dkCmdBufBarrier(previos, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        dkCmdBufCopyImageToBuffer(previos, &view, &rect, &lectura, 0);
        dkCmdBufBarrier(previos, DkBarrier_Full, DkInvalidateFlags_L2Cache);
        nucleo_.EnviarParcial(); nucleo_.EsperarGpu(); OlvidarEstado();
        const bool igual = std::memcmp(prueba.cpu + offset_lectura, referencia.data(), referencia.size()) == 0;
        bases_reutilizadas_verificadas_.insert(clave);
        if (igual) { ++g_base_reuse_verified; verificar_mips_reutilizados = true; }
        else {
          ++g_base_reuse_failed;
          reutilizar_base_roto_ = true;
          base_reutilizada = false;  // the normal full upload below repairs this image before any draw
          textura.huella_base_compute_valida = false;
        }
        REXLOG_INFO("[base-reuse] verify {} base {:08X} {}x{} fmt {} bytes {} verified {} failed {}",
                    igual ? "PASS" : "FAIL (disabled)", uint32_t(dir_base), img.ancho, img.alto, formato,
                    referencia.size(), g_base_reuse_verified, g_base_reuse_failed);
      }
    }
  }
  deko::Subida subida_compute{};
  bool base_compute = false, verificar_compute = false;
  uint32_t bytes_fuente_compute = 0, offset_parametros_compute = 0, offset_lectura_compute = 0;
  std::vector<uint8_t> referencia_compute;
  {
    MedirTexturas perfil_gpu_setup(5);
    const uint32_t l2 = Log2Bytes(tf.bytes);
#if defined(FC3_GAME_FC4)
    static const auto tex_opt = REXCVAR_GET(fc4_dk_tex_opt);
#else
    constexpr int tex_opt = 0;
#endif
    if (!base_reutilizada && usar_compute && !untile_roto_ && nucleo_.disp().ComputeHabilitado() && nucleo_.config().kb_previos &&
        !requiere_hash_cpu && !volumen && !cubo && capas == 1 && leer_base && mosaico &&
        textura.con_contenido && !textura.nivel_vacio && l2 >= 2 && l2 <= 4 && tf.bytes == (1u << l2) &&
        bytes_capa_nivel[0] >= ((tex_opt & 4 ? 16u : 64u) << 10)) {
      uint64_t extension = 0;
      const bool valido = teselas::VisitarTeselas2D(pitch_bloques, l2, base_ox, base_oy, bloques_x, bloques_y,
          kMemoriaFisica - dir_base, [&](uint64_t off, uint64_t n) { extension = std::max(extension, off + n); });
      if (valido && extension && extension <= (2u << 20) && extension <= bytes_capa_nivel[0] * 2) {
        if (untile_shader_estado_ == 0) {
          untile_shader_estado_ = nucleo_.CargarShader(untile_shader_, kUntileDksh, "FC3 compute untile") ? 1 : -1;
        }
        if (untile_shader_estado_ == 1) {
          verificar_compute = int(untile_verificadas_claves_.size()) < limite_verificacion &&
                              !untile_verificadas_claves_.count(clave);
          bytes_fuente_compute = uint32_t(extension); // complete macro tiles: 4 KiB aligned or better
          const uint64_t parametros = (extension + bytes_datos + 255) & ~uint64_t(255);
          const uint64_t lectura = parametros + 256;
          const uint64_t total = lectura + (verificar_compute ? bytes_capa_nivel[0] : 0);
          if (total <= (uint64_t(nucleo_.config().mb_subida) << 20) && total <= UINT32_MAX) {
            subida_compute = Reservar(uint32_t(total), 256);
            if (subida_compute) {
              // One reservation owns input, output, constants and optional readback
              // through the same work-slot fence; no asynchronous read of guest RAM.
              const uint8_t* guest = memoria_->TranslatePhysical(uint32_t(dir_base));
              const bool hash_snapshot = reusar_base && huella_base_lista && extension_base_actual == extension;
              if (hash_snapshot || (tex_opt & 1)) {
                // Hash a CPU-cached frozen snapshot, not the CPU-uncached upload
                // ring. Reuse the temporary storage before the mip decode below.
                temporal_.assign(guest, guest + size_t(extension));
                if (hash_snapshot) {
                  huella_base_subida = XXH3_64bits(temporal_.data(), extension_base_actual);
                  huella_base_subida_valida = true;
                }
                std::memcpy(subida_compute.cpu, temporal_.data(), size_t(extension));
              } else std::memcpy(subida_compute.cpu, guest, size_t(extension));
              base_compute = teselas::MosaicoTieneDatos((tex_opt & 1) ? temporal_.data() : subida_compute.cpu, pitch_bloques, l2,
                  base_ox, base_oy, bloques_x, bloques_y, DesplazamientoMosaico2D);
              if (!base_compute) ++g_gpu_untile_zero; // CPU fallback preserves the streaming zero-level policy
              if (base_compute) {
                offset_parametros_compute = uint32_t(parametros);
                offset_lectura_compute = uint32_t(lectura);
                if (verificar_compute) {
                  referencia_compute.assign(bytes_capa_nivel[0], 0);
                  const uint32_t bx_host = (img.ancho + tf.bloque - 1) / tf.bloque;
                  if (l2 == 2) DesenmosaicarNivel<2>(subida_compute.cpu,pitch_bloques,base_ox,base_oy,bloques_x,bloques_y,bx_host,referencia_compute.data());
                  if (l2 == 3) DesenmosaicarNivel<3>(subida_compute.cpu,pitch_bloques,base_ox,base_oy,bloques_x,bloques_y,bx_host,referencia_compute.data());
                  if (l2 == 4) DesenmosaicarNivel<4>(subida_compute.cpu,pitch_bloques,base_ox,base_oy,bloques_x,bloques_y,bx_host,referencia_compute.data());
                  CambiarOrdenBytes(referencia_compute.data(), referencia_compute.size(), tf.unidad_orden, (f[1] >> 6) & 3);
                }
              }
            }
          }
        }
      }
    }
  }
  MedirTexturas perfil_desempaquetar(2);

  static const bool medir_preparacion = REXCVAR_GET(fc3_dk_medir_espera_cpu);
  const uint64_t t0_desenmosaicar = medir_preparacion ? deko::AhoraNs() : 0;
  const auto contar_preparacion = [&] {
    if (medir_preparacion) {
      g_cpu_ns_desenmosaicar += deko::AhoraNs() - t0_desenmosaicar;
      g_cpu_bytes_desenmosaicar += bytes_datos;
    }
  };
  if (base_reutilizada
#if defined(FC3_GAME_FC4)
      || (base_compute && (REXCVAR_GET(fc4_dk_tex_opt) & 2))
#endif
  ) {
    temporal_.resize(bytes_datos);
    std::fill(temporal_.begin() + bytes_capa_nivel[0], temporal_.end(), 0);
  } else temporal_.assign(bytes_datos, 0);
  const uint32_t bloques_x_host = (img.ancho + tf.bloque - 1) / tf.bloque;
  const uint32_t bloques_y_host = (img.alto + tf.bloque - 1) / tf.bloque;
  if (volumen) {
    if (!LeerVolumen(f, tf, bloques_x, bloques_y, fondo, bloques_x_host, bloques_y_host, pitch_bloques, mosaico,
                     temporal_.data())) {
      Avisar(33, "textura fuera de la memoria");
      TrazaTexturaVacia(f, 1612);
      return textura.con_contenido ? ranura : VaciaDe(tipo_shader);
    }
    // 3D textures have no raw fingerprint: the untiled data decides.
    const uint64_t huella = XXH3_64bits(temporal_.data(), temporal_.size());
    if (textura.con_contenido && huella == textura.huella_cruda) {
      // Unchanged 3D textures have still paid for untiling and their full hash.
      contar_preparacion();
      textura.intervalo = REXCVAR_GET(fc3_volumen_cada_fotograma) ? 1 : std::min<uint32_t>(textura.intervalo * 2, 32);
      textura.siguiente = fotograma_ + textura.intervalo;
      return listo();
    }
    textura.huella_cruda = huella;
  } else {
    for (uint32_t c = 0; c < (leer_base && !base_compute && !base_reutilizada ? capas : 0u); ++c) {
      if (!LeerNivel(dir_base + c * zancada_cara, mosaico, pitch_bloques,
                     uint64_t(std::max(pitch_bloques, bloques_x)) * tf.bytes, tf, base_ox, base_oy, bloques_x, bloques_y,
                     bloques_x_host, temporal_.data() + bytes_capa_nivel[0] * c)) {
        Avisar(33, "textura fuera de la memoria");
        TrazaTexturaVacia(f, 1630);
        return textura.con_contenido ? ranura : VaciaDe(tipo_shader);
      }
    }
    for (uint32_t n = 1; n < img.niveles; ++n) {
      const uint32_t s = nivel_empaquetado == 0 ? 0 : std::min(n, nivel_empaquetado);
      uint32_t ox = 0;
      uint32_t oy = 0;
      if (n >= nivel_empaquetado) {
        DesplazamientoEmpaquetado(ancho, alto, tf.bloque, n, ox, oy);
      }
      const uint32_t bx_invitado = (std::max(ancho >> n, 1u) + tf.bloque - 1) / tf.bloque;
      const uint32_t by_invitado = (std::max(alto >> n, 1u) + tf.bloque - 1) / tf.bloque;
      const uint32_t bx_host = (std::max(img.ancho >> n, 1u) + tf.bloque - 1) / tf.bloque;
      const uint32_t by_host = (std::max(img.alto >> n, 1u) + tf.bloque - 1) / tf.bloque;
      bool fuera = false;
      for (uint32_t c = 0; c < capas && !fuera; ++c) {
        fuera = !LeerNivel(dir_mips + regiones[s].desplazamiento + c * regiones[s].zancada, mosaico,
                           regiones[s].pitch_bloques, regiones[s].fila_bytes, tf, ox, oy, std::min(bx_invitado, bx_host),
                           std::min(by_invitado, by_host), bx_host,
                           temporal_.data() + desplazamiento_nivel[n] + bytes_capa_nivel[n] * c);
      }
      if (fuera) {
        Avisar(39, "nivel de mip fuera de la memoria: se queda a cero");
        break;
      }
    }
  }
  // A whole level of zero bytes: not streamed in yet (Gears of War 2's second level drew big structures flat brown
  // from textures uploaded while still empty, and stable textures are only rechecked every 32-39 frames).
  if (!volumen) {
    textura.nivel_vacio = false;
    for (uint32_t n = 0; n < img.niveles && !textura.nivel_vacio; ++n) {
      if (n == 0 && (!leer_base || base_compute || base_reutilizada)) continue;
      const uint8_t* p = temporal_.data() + desplazamiento_nivel[n];
      const size_t b = bytes_capa_nivel[n] * capas;
      textura.nivel_vacio = b >= 64 && std::all_of(p, p + b, [](uint8_t x) { return x == 0; });
    }
    if (textura.nivel_vacio && avisos_nivel_vacio_++ < 32) {
      REXLOG_WARN("[deko3d] textura {:08X} {}x{} formato {}: un nivel entero a cero (aun sin cargar?); se recomprueba "
                  "cada fotograma",
                  base, ancho, alto, formato);
    }
  }
  const uint32_t orden = (f[1] >> 6) & 0x3;
  if (orden && (tf.unidad_orden == 2 || tf.unidad_orden == 4)) {
    const size_t inicio_cpu = base_compute || base_reutilizada ? bytes_capa_nivel[0] : 0;
    CambiarOrdenBytes(temporal_.data() + inicio_cpu, temporal_.size() - inicio_cpu, tf.unidad_orden, orden);
  }
  contar_preparacion();
  perfil_desempaquetar.Stop();
  // Diagnostic only: a tiled source range includes padding and may overlap
  // unrelated data. Compare the bytes actually sent to the GPU before
  // proposing any upload-elision optimization. The separately gated experiment
  // may skip a copy only after hashing all bytes including every mip/layer.
  uint64_t huella_desempacada = 0;
  const bool comprobar_desempacada = REXCVAR_GET(fc3_trace_texture_reuploads) ||
                                     REXCVAR_GET(fc3_skip_identical_texture_uploads) || g_diag_activo;
  if (comprobar_desempacada) {
    MedirTexturas perfil_hash_decodificado(3);
    huella_desempacada = XXH3_64bits(temporal_.data(), temporal_.size());
    static uint64_t comparadas = 0, identicas = 0, bytes_identicos = 0;
    if (textura.con_contenido && textura.huella_desempacada_valida) {
      ++comparadas;
      const bool identica = huella_desempacada == textura.huella_desempacada;
      if (identica && g_diag_activo) {
        ++g_ruido_eventos;
        g_ruido_bytes_crudos += bytes_datos;
        g_ruido_base += g_diag_cambio_base;
        g_ruido_mips += g_diag_cambio_mips;
        if (!g_diag_teselas_ok) ++g_ruido_sin_teselas;
        else g_ruido_teselas += g_diag_cambio_teselas;
        if ((g_ruido_eventos & 255) == 0) {
          REXLOG_INFO("[texruido] {} re-uploads with identical untiled bytes ({} MB): raw base changed {}, mips "
                      "changed {}; of the tiled 4+ byte ones the READ tiles changed in {} (the rest only outside the "
                      "read tiles: skippable before untiling); {} not tiled or under 4 bytes per block",
                      g_ruido_eventos, g_ruido_bytes_crudos >> 20, g_ruido_base, g_ruido_mips, g_ruido_teselas,
                      g_ruido_sin_teselas);
        }
      }
      if (identica) {
        ++identicas;
        bytes_identicos += bytes_datos;
        if (identicas <= 16) {
          REXLOG_INFO("[fc3-reupload] same bytes base={:08X} size={}x{} format={} bytes={}",
                      base, ancho, alto, formato, bytes_datos);
        }
      }
      if ((comparadas & 255) == 0) {
        REXLOG_INFO("[fc3-reupload] compared={} identical={} identical_bytes={}", comparadas, identicas,
                    bytes_identicos);
      }
      if (identica && REXCVAR_GET(fc3_skip_identical_texture_uploads)) {
        // Keep checking each frame: guest memory changed even though the
        // decoded bytes did not. The prior GPU image remains valid.
        textura.intervalo = 1;
        textura.siguiente = fotograma_ + 1;
        return listo();
      }
    }
  }
  // To the upload ring (it may move on to the next slot: the copies and the descriptors go with the slot they were
  // recorded in, and this texture's draws come after).
  MedirTexturas perfil_subida(4);
  const size_t bytes_omitidos = base_reutilizada ? bytes_capa_nivel[0] : 0;
  const deko::Subida subida = base_compute
      ? deko::Subida{subida_compute.cpu + bytes_fuente_compute, subida_compute.gpu + bytes_fuente_compute}
      : Reservar(uint32_t(bytes_datos - bytes_omitidos), 256);
  if (!subida) {
    Avisar(13, "textura mayor que el anillo de subida");
    TrazaTexturaVacia(f, 1739);
    return textura.con_contenido ? ranura : VaciaDe(tipo_shader);
  }
  const size_t inicio_cpu = base_compute || base_reutilizada ? bytes_capa_nivel[0] : 0;
  std::memcpy(subida.cpu + inicio_cpu - bytes_omitidos, temporal_.data() + inicio_cpu, bytes_datos - inicio_cpu);
  DkCmdBuf previos = nucleo_.ComandosPrevios();
  const int32_t marca_subida = PerfilCopiaInicio(previos);

  if (base_compute) {
    struct Parametros { uint32_t extent[4], tiled[4], options[4]; };
    const Parametros p = {{bloques_x, bloques_y, bloques_x_host, bloques_y_host},
                          {pitch_bloques, base_ox, base_oy, Log2Bytes(tf.bytes)},
                          {0, 0, tf.unidad_orden, orden}};
    std::memcpy(subida_compute.cpu + offset_parametros_compute, &p, sizeof(p));
    dkCmdBufBarrier(previos, DkBarrier_Full, DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
    const DkShader* shaders[] = {&untile_shader_};
    dkCmdBufBindShaders(previos, DkStageFlag_Compute, shaders, 1);
    dkCmdBufBindUniformBuffer(previos, DkStage_Compute, 0, subida_compute.gpu + offset_parametros_compute, 256);
    dkCmdBufBindStorageBuffer(previos, DkStage_Compute, 0, subida_compute.gpu, bytes_fuente_compute);
    dkCmdBufBindStorageBuffer(previos, DkStage_Compute, 1, subida.gpu, uint32_t(bytes_datos));
    const uint32_t palabras_fila = bloques_x_host * (tf.bytes / 4);
    dkCmdBufDispatchCompute(previos, (palabras_fila + 127) / 128, bloques_y_host, 1);
    // Conservative tested dependency: compute stores are visible to the copy engine.
    dkCmdBufBarrier(previos, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    ++g_gpu_untile_count;
    g_gpu_untile_raw += bytes_fuente_compute;
    g_gpu_untile_out += bytes_capa_nivel[0];
  }

  for (uint32_t n = base_reutilizada ? 1u : 0u; n < img.niveles; ++n) {
    const uint32_t bx_host = (std::max(img.ancho >> n, 1u) + tf.bloque - 1) / tf.bloque;
    const uint32_t by_host = (std::max(img.alto >> n, 1u) + tf.bloque - 1) / tf.bloque;
    DkImageView vista;
    dkImageViewDefaults(&vista, &img.imagen);
    vista.mipLevelOffset = uint8_t(n);
    // Layers (cube faces, 3D slices) by the rectangle's z; rows and layers in bytes of the upload.
    const uint32_t fila = bx_host * tf.bytes;
    const DkCopyBuf origen = {subida.gpu + desplazamiento_nivel[n] - bytes_omitidos, fila, fila * by_host};
    const DkImageRect rect = {0, 0, 0, std::max(img.ancho >> n, 1u), std::max(img.alto >> n, 1u),
                              volumen ? fondo : capas};
    dkCmdBufCopyBufferToImage(previos, &origen, &vista, &rect, 0);
  }
  PerfilCopiaFin(previos, marca_subida,
                 {base_compute ? "subida_compute" : base_reutilizada ? "subida_mips" : "subida", 0, 0, 0, img.ancho, img.alto, uint32_t(img.formato), uint32_t(bytes_datos - bytes_omitidos)});

  if (base_reutilizada && verificar_mips_reutilizados) {
    const uint32_t bytes_mips = uint32_t(bytes_datos - bytes_omitidos);
    const deko::Subida lectura = Reservar(bytes_mips, 256);
    if (lectura) {
      DkCmdBuf verificar = nucleo_.ComandosPrevios();
      auto copiar_mips = [&](DkCmdBuf cmd, DkGpuAddr buffer, bool a_imagen) {
        for (uint32_t n = 1; n < img.niveles; ++n) {
          const uint32_t bx = (std::max(img.ancho >> n, 1u) + tf.bloque - 1) / tf.bloque;
          const uint32_t by = (std::max(img.alto >> n, 1u) + tf.bloque - 1) / tf.bloque;
          DkImageView view; dkImageViewDefaults(&view, &img.imagen); view.mipLevelOffset = uint8_t(n);
          const uint32_t fila = bx * tf.bytes;
          const DkCopyBuf datos = {buffer + desplazamiento_nivel[n] - bytes_omitidos, fila, fila * by};
          const DkImageRect rect = {0, 0, 0, std::max(img.ancho >> n, 1u), std::max(img.alto >> n, 1u), 1};
          if (a_imagen) dkCmdBufCopyBufferToImage(cmd, &datos, &view, &rect, 0);
          else dkCmdBufCopyImageToBuffer(cmd, &view, &rect, &datos, 0);
        }
      };
      dkCmdBufBarrier(verificar, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
      copiar_mips(verificar, lectura.gpu, false);
      dkCmdBufBarrier(verificar, DkBarrier_Full, DkInvalidateFlags_L2Cache);
      nucleo_.EnviarParcial(); nucleo_.EsperarGpu(); OlvidarEstado();
      const bool igual = std::memcmp(lectura.cpu, temporal_.data() + bytes_omitidos, bytes_mips) == 0;
      if (igual) ++g_base_reuse_mips_verified;
      else {
        ++g_base_reuse_mips_failed; reutilizar_base_roto_ = true;
        textura.huella_base_compute_valida = false;
        // Correct the mip tail before drawing, using a fresh owned allocation.
        const deko::Subida reparar = Reservar(bytes_mips, 256);
        if (!reparar) {
          textura.con_contenido = false;  // force a full retry, not a hash hit on the failed image
          REXLOG_ERROR("[base-reuse] cannot repair mip verification failure");
          TrazaTexturaVacia(f, 1814);
          return VaciaDe(tipo_shader);
        }
        std::memcpy(reparar.cpu, temporal_.data() + bytes_omitidos, bytes_mips);
        DkCmdBuf cmd = nucleo_.ComandosPrevios();
        dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
        copiar_mips(cmd, reparar.gpu, true);
      }
      REXLOG_INFO("[base-reuse] mip verify {} base {:08X} levels {} bytes {} verified {} failed {}",
                  igual ? "PASS" : "FAIL (disabled)", uint32_t(dir_base), img.niveles - 1, bytes_mips,
                  g_base_reuse_mips_verified, g_base_reuse_mips_failed);
    } else REXLOG_WARN("[base-reuse] mip verification allocation unavailable");
  }

  if (base_compute && verificar_compute) {
    DkImageView view; dkImageViewDefaults(&view, &img.imagen);
    const uint32_t fila = bloques_x_host * tf.bytes;
    const DkImageRect rect = {0, 0, 0, img.ancho, img.alto, 1};
    const DkCopyBuf lectura = {subida_compute.gpu + offset_lectura_compute, fila, fila * bloques_y_host};
    dkCmdBufBarrier(previos, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    dkCmdBufCopyImageToBuffer(previos, &view, &rect, &lectura, 0);
    dkCmdBufBarrier(previos, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    nucleo_.EnviarParcial();
    nucleo_.EsperarGpu(); // diagnostic only; never enabled during performance trials
    OlvidarEstado();
    const uint8_t* leido = subida_compute.cpu + offset_lectura_compute;
    const bool igual = std::memcmp(leido, referencia_compute.data(), referencia_compute.size()) == 0;
    untile_verificadas_claves_.insert(clave);
    if (igual) ++g_gpu_untile_verified;
    else {
      ++g_gpu_untile_failed;
      untile_roto_ = true;
      // Repair this image from the same frozen source before any draw uses it.
      std::memcpy(subida.cpu, referencia_compute.data(), referencia_compute.size());
      DkCmdBuf reparar = nucleo_.ComandosPrevios();
      dkCmdBufBarrier(reparar, DkBarrier_Full, DkInvalidateFlags_L2Cache);
      const DkCopyBuf fuente = {subida.gpu, fila, fila * bloques_y_host};
      dkCmdBufCopyBufferToImage(reparar, &fuente, &view, &rect, 0);
    }
    REXLOG_INFO("[gpu-untile] verify {} base {:08X} {}x{} fmt {} bytes {} expected {:016X} actual {:016X} verified {} failed {}",
                igual ? "PASS" : "FAIL (disabled)", uint32_t(dir_base), img.ancho, img.alto, formato,
                referencia_compute.size(), XXH3_64bits(referencia_compute.data(), referencia_compute.size()),
                XXH3_64bits(leido, referencia_compute.size()), g_gpu_untile_verified, g_gpu_untile_failed);
  }
  if (base_compute || base_reutilizada) textura.huella_desempacada_valida = false;
  if (base_reutilizada) {
    ++g_base_reuse_count; g_base_reuse_bytes += bytes_capa_nivel[0];
    if (textura.nivel_vacio) textura.huella_base_compute_valida = false;
  } else {
    textura.huella_base_compute_valida = base_compute && huella_base_subida_valida && !textura.nivel_vacio;
    if (textura.huella_base_compute_valida) textura.huella_base_compute = huella_base_subida;
  }

  if (comprobar_desempacada) {
    textura.huella_desempacada = huella_desempacada;
    textura.huella_desempacada_valida = true;
  }
  textura.con_contenido = true;
  textura.intervalo = 1;
  textura.siguiente = fotograma_ + 1;
  ++texturas_subidas_;
  bytes_subidos_ += bytes_datos;
  return listo();
}

// Above the limit, textures not checked for kFotogramasSinUsoParaSoltar frames are released until the cache is
// back under 75 % (a texture in use is checked at least every 39 frames). The game streams the city into new
// addresses: without a limit the cache grew ~20 MB every 40 s of racing (docs/native-renderer.md).
void RenderDk::SoltarTexturasSiHaceFalta() {
  const uint64_t limite = uint64_t(REXCVAR_GET(nfsmw_nativo_texturas_mb_max)) << 20;
  if (bytes_texturas_ <= limite) {
    return;
  }
  const uint64_t objetivo = limite / 4 * 3;
  uint64_t soltadas = 0, bytes = 0;
  for (auto it = texturas_.begin(); it != texturas_.end() && bytes_texturas_ > objetivo;) {
    TexturaDk& t = it->second;
    if (t.fotograma != UINT64_MAX && t.fotograma + kFotogramasSinUsoParaSoltar < fotograma_) {
      bytes_texturas_ -= t.bytes;
      bytes += t.bytes;
      ++soltadas;
      DestruirImagen(t.imagen);
      it = texturas_.erase(it);
    } else {
      ++it;
    }
  }
  if (soltadas) {
    ++generacion_texturas_;  // the per-fetch cache may name them
    REXLOG_INFO("[deko3d] texturas: {} soltadas ({} MB); quedan {} ({} MB)", soltadas, bytes >> 20, texturas_.size(),
                bytes_texturas_ >> 20);
  }
}

uint64_t RenderDk::SoltarTexturasViejas(uint64_t bytes) {
  std::vector<std::pair<uint64_t, uint64_t>> viejas;  // last frame checked, key
  for (const auto& [clave, t] : texturas_) {
    if (t.imagen.viva && t.fotograma != UINT64_MAX && t.fotograma + kFotogramasSinUsoParaSoltar < fotograma_) {
      viejas.emplace_back(t.fotograma, clave);
    }
  }
  std::sort(viejas.begin(), viejas.end());
  uint64_t soltados = 0;
  for (const auto& [uso, clave] : viejas) {
    if (soltados >= bytes) break;
    auto it = texturas_.find(clave);
    soltados += it->second.imagen.memoria.bytes;
    bytes_texturas_ -= it->second.bytes;
    DestruirImagen(it->second.imagen);
    texturas_.erase(it);
  }
  if (soltados) {
    ++generacion_texturas_;  // the per-fetch cache may name them
  }
  return soltados;
}

// The budgets of the caches add up to more than the console has (512 MB of textures + 512 of resolves + 256 of
// targets + the conversions): the texture limit was never reached, the heap ran out first. The image chunks are never
// given back, so what counts is the heap left plus the holes in the chunks.
void RenderDk::VigilarMemoria() {
  const uint64_t reserva = uint64_t(REXCVAR_GET(fc4_dk_mem_reserve_mb)) << 20;
  if (fotograma_ % 60 != 0) return;
  uint64_t huecos = 0, mayor = 0;
  nucleo_.HuecosDeImagenes(huecos, mayor);
  const uint64_t libre = deko::Nucleo::MontonLibre();
  constexpr uint64_t kHuecosMin = uint64_t(64) << 20;
  static uint64_t ultimo_alivio = 0;
  if (reserva && libre < reserva && huecos < kHuecosMin && fotograma_ >= ultimo_alivio + 180) {
    ultimo_alivio = fotograma_;
    const uint64_t soltados = SoltarTexturasViejas(2 * kHuecosMin - huecos);
    if (soltados) {
      REXLOG_INFO("[fc4-mem] low memory (heap {} MB, holes {} MB): {} MB of old textures released, {} left ({} MB)",
                  libre >> 20, huecos >> 20, soltados >> 20, texturas_.size(), bytes_texturas_ >> 20);
    }
  }
  if (fotograma_ % 300 != 0) return;
  auto suma = [](const auto& mapa) {
    uint64_t b = 0;
    for (const auto& par : mapa) b += par.second.imagen.memoria.bytes;
    return b >> 20;
  };
  auto suma_destinos = [](const auto& mapa) {
    uint64_t b = 0;
    for (const auto& par : mapa) b += par.second.memoria.bytes;
    return b >> 20;
  };
  REXLOG_INFO("[fc4-mem] frame {} heap free {} MB, holes {} MB (largest {} KB); MB (count): textures {} ({}), resolves "
              "{} ({}), others {} ({}), color {} ({}), depth {} ({}), signed {} ({}), fixed {} ({}), cropped {} ({}), "
              "stacked {} ({}), volumes {} ({})",
              fotograma_, libre >> 20, huecos >> 20, mayor >> 10, suma(texturas_), texturas_.size(), suma(resueltas_),
              resueltas_.size(), suma(resueltas_otras_), resueltas_otras_.size(), suma_destinos(destinos_),
              destinos_.size(), suma_destinos(profundidades_), profundidades_.size(), suma(convertidas_signo_),
              convertidas_signo_.size(), suma(convertidas_fijas_), convertidas_fijas_.size(), suma(recortadas_),
              recortadas_.size(), suma(apiladas_), apiladas_.size(), suma(volumenes_resueltos_),
              volumenes_resueltos_.size());
}

}  // namespace rex::x360
