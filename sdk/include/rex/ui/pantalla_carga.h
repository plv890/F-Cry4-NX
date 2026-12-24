// Portable startup loading screen & expanded 4-section menu renderer for FC4 on Switch.
// Renders into an RGBA8 buffer using the exact same code on Switch (deko3d) and PC (preview).
// Font: PT Sans Narrow Bold (ParaType, SIL Open Font License 1.1; see LICENSE-PT-Sans-Narrow.txt).
// Shared atmospheric background across initialization screen and all menu views.

#pragma once

#include <atomic>
#include <cstdint>
#include <rex/ui/fc4_startup_menu.h>

namespace rex::ui {

// Implemented in presentador.cpp (Switch build).
bool PantallaCargaActiva();
void OcultarPantallaCarga();

struct ConfigPantallaCarga {
  bool ruso = false;
  const char* version = "1.0";
};

// Renders the simple startup screen (legacy wrapper) into `rgba` (RGBA8, top-down).
void RenderizarPantallaCarga(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                             const ConfigPantallaCarga& cfg);

// Renders either the startup screen or the expanded 4-section menu / sub-panels / modals
// using the exact same atmospheric background.
// Optional helpers for the drawing: runs f(ctx, 0..n-1) on several threads and returns when all are done. Null: one
// thread. The Switch menu sets it while it is open.
using RepartirFn = void (*)(void (*f)(void*, uint32_t), void* ctx, uint32_t n);
inline RepartirFn g_repartir_pantalla = nullptr;
// Rasterizes the letters of the four sections, so that the first picture of the menu does not have to. Any thread.
void PrecalentarMenuFc4(uint32_t ancho, uint32_t alto, const EstadoMenuRender& st);
// How long the last picture took to draw and upload (ms).
inline std::atomic<float> g_ms_pantalla{0.0f};

void RenderizarMenuFc4(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                       const EstadoMenuRender& st);

// Releases the cached background buffer (called when the splash/menu finishes).
void LiberarCacheFondoPantallaCarga();

}  // namespace rex::ui

#if defined(REX_PANTALLA_CARGA_IMPLEMENTATION)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <imstb_truetype.h>

#include <rex/ui/pt_sans_narrow_bold_ttf.h>

namespace rex::ui {
namespace {

inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

inline float SmoothStep(float edge0, float edge1, float x) {
  const float t = Clamp01((x - edge0) / (edge1 - edge0));
  return t * t * (3.0f - 2.0f * t);
}

inline float EaseOutCubic(float t) {
  const float inv = 1.0f - Clamp01(t);
  return 1.0f - inv * inv * inv;
}

std::vector<int> DecodificarUtf8(const char* s) {
  std::vector<int> out;
  if (!s) return out;
  const auto* p = reinterpret_cast<const uint8_t*>(s);
  while (*p) {
    uint32_t cp = 0;
    if (*p < 0x80) {
      cp = *p++;
    } else if ((*p & 0xE0) == 0xC0 && p[1]) {
      cp = ((p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu);
      p += 2;
    } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
      cp = ((p[0] & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
      p += 3;
    } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
      cp = ((p[0] & 0x07u) << 18) | ((p[1] & 0x3Fu) << 12) | ((p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu);
      p += 4;
    } else {
      ++p;
      continue;
    }
    out.push_back(static_cast<int>(cp));
  }
  return out;
}

inline void MezclarPixel(uint8_t* px, float r, float g, float b, float a) {
  if (a <= 0.0f) return;
  if (a > 1.0f) a = 1.0f;
  const float inv = 1.0f - a;
  px[0] = static_cast<uint8_t>(std::min(255.0f, px[0] * inv + r * a + 0.5f));
  px[1] = static_cast<uint8_t>(std::min(255.0f, px[1] * inv + g * a + 0.5f));
  px[2] = static_cast<uint8_t>(std::min(255.0f, px[2] * inv + b * a + 0.5f));
  // On the interface layer (starts as 0,0,0,255) this leaves premultiplied colour + how much background shows.
  px[3] = static_cast<uint8_t>(px[3] * inv + 0.5f);
}

void RellenarRect(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                  int x0, int y0, int w, int h,
                  uint8_t r, uint8_t g, uint8_t b, float a) {
  if (w <= 0 || h <= 0 || a <= 0.0f) return;
  const int rx0 = std::max(0, x0);
  const int ry0 = std::max(0, y0);
  const int rx1 = std::min(static_cast<int>(ancho), x0 + w);
  const int ry1 = std::min(static_cast<int>(alto), y0 + h);
  uint32_t antes = 0, despues = 0;
  bool hay = false;
  for (int y = ry0; y < ry1; ++y) {
    uint8_t* row = rgba + static_cast<size_t>(y) * ancho * 4;
    for (int x = rx0; x < rx1; ++x) {
      uint8_t* px = row + static_cast<size_t>(x) * 4;
      uint32_t v = 0;
      std::memcpy(&v, px, 4);
      if (!hay || v != antes) {  // panels are flat: nearly every pixel is the same as the one before
        antes = v;
        MezclarPixel(px, r, g, b, a);
        std::memcpy(&despues, px, 4);
        hay = true;
      } else {
        std::memcpy(px, &despues, 4);
      }
    }
  }
}

void BordeRect(uint8_t* rgba, uint32_t ancho, uint32_t alto,
               int x0, int y0, int w, int h, int grosor,
               uint8_t r, uint8_t g, uint8_t b, float a) {
  if (grosor <= 0 || w <= 0 || h <= 0) return;
  RellenarRect(rgba, ancho, alto, x0, y0, w, grosor, r, g, b, a);
  RellenarRect(rgba, ancho, alto, x0, y0 + h - grosor, w, grosor, r, g, b, a);
  RellenarRect(rgba, ancho, alto, x0, y0 + grosor, grosor, h - 2 * grosor, r, g, b, a);
  RellenarRect(rgba, ancho, alto, x0 + w - grosor, y0 + grosor, grosor, h - 2 * grosor, r, g, b, a);
}

void RellenarCirculo(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                     float cx, float cy, float rad,
                     uint8_t r, uint8_t g, uint8_t b, float a) {
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad - 1.5f)));
  const int x1 = std::min(static_cast<int>(ancho) - 1, static_cast<int>(std::ceil(cx + rad + 1.5f)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad - 1.5f)));
  const int y1 = std::min(static_cast<int>(alto) - 1, static_cast<int>(std::ceil(cy + rad + 1.5f)));
  for (int y = y0; y <= y1; ++y) {
    const float dy = (static_cast<float>(y) + 0.5f) - cy;
    uint8_t* row = rgba + static_cast<size_t>(y) * ancho * 4;
    for (int x = x0; x <= x1; ++x) {
      const float dx = (static_cast<float>(x) + 0.5f) - cx;
      const float d = std::sqrt(dx * dx + dy * dy);
      const float cov = Clamp01(rad + 0.7f - d);
      if (cov > 0.0f) MezclarPixel(row + static_cast<size_t>(x) * 4, r, g, b, a * cov);
    }
  }
}

void BordeCirculo(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                  float cx, float cy, float rad, float grosor,
                  uint8_t r, uint8_t g, uint8_t b, float a) {
  const float half = grosor * 0.5f;
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad - half - 1.5f)));
  const int x1 = std::min(static_cast<int>(ancho) - 1, static_cast<int>(std::ceil(cx + rad + half + 1.5f)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad - half - 1.5f)));
  const int y1 = std::min(static_cast<int>(alto) - 1, static_cast<int>(std::ceil(cy + rad + half + 1.5f)));
  for (int y = y0; y <= y1; ++y) {
    const float dy = (static_cast<float>(y) + 0.5f) - cy;
    uint8_t* row = rgba + static_cast<size_t>(y) * ancho * 4;
    for (int x = x0; x <= x1; ++x) {
      const float dx = (static_cast<float>(x) + 0.5f) - cx;
      const float d = std::fabs(std::sqrt(dx * dx + dy * dy) - rad);
      const float cov = Clamp01(half + 0.7f - d);
      if (cov > 0.0f) MezclarPixel(row + static_cast<size_t>(x) * 4, r, g, b, a * cov);
    }
  }
}

void RellenarRombo(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                   float cx, float cy, float rad,
                   uint8_t r, uint8_t g, uint8_t b, float a) {
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad - 1.5f)));
  const int x1 = std::min(static_cast<int>(ancho) - 1, static_cast<int>(std::ceil(cx + rad + 1.5f)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad - 1.5f)));
  const int y1 = std::min(static_cast<int>(alto) - 1, static_cast<int>(std::ceil(cy + rad + 1.5f)));
  for (int y = y0; y <= y1; ++y) {
    const float dy = std::fabs((static_cast<float>(y) + 0.5f) - cy);
    uint8_t* row = rgba + static_cast<size_t>(y) * ancho * 4;
    for (int x = x0; x <= x1; ++x) {
      const float dx = std::fabs((static_cast<float>(x) + 0.5f) - cx);
      const float cov = Clamp01(rad + 0.7f - (dx + dy));
      if (cov > 0.0f) MezclarPixel(row + static_cast<size_t>(x) * 4, r, g, b, a * cov);
    }
  }
}

void BordeRombo(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                float cx, float cy, float rad, float grosor,
                uint8_t r, uint8_t g, uint8_t b, float a) {
  const float half = grosor * 0.5f;
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad - half - 1.5f)));
  const int x1 = std::min(static_cast<int>(ancho) - 1, static_cast<int>(std::ceil(cx + rad + half + 1.5f)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad - half - 1.5f)));
  const int y1 = std::min(static_cast<int>(alto) - 1, static_cast<int>(std::ceil(cy + rad + half + 1.5f)));
  for (int y = y0; y <= y1; ++y) {
    const float dy = std::fabs((static_cast<float>(y) + 0.5f) - cy);
    uint8_t* row = rgba + static_cast<size_t>(y) * ancho * 4;
    for (int x = x0; x <= x1; ++x) {
      const float dx = std::fabs((static_cast<float>(x) + 0.5f) - cx);
      const float d = std::fabs((dx + dy) - rad);
      const float cov = Clamp01(half + 0.7f - d);
      if (cov > 0.0f) MezclarPixel(row + static_cast<size_t>(x) * 4, r, g, b, a * cov);
    }
  }
}

enum class AlineacionTexto : uint8_t { kIzquierda = 0, kCentro = 1, kDerecha = 2 };

struct GlifoRaster {
  int w = 0, h = 0;
  int xoff = 0, yoff = 0;
  int advance = 0;
  std::vector<uint8_t> bmp;
};

float MedirTextoAncho(const stbtt_fontinfo& font, const char* utf8, float pixel_height, float tracking_px) {
  const std::vector<int> cps = DecodificarUtf8(utf8);
  if (cps.empty()) return 0.0f;
  const float scale = stbtt_ScaleForPixelHeight(&font, pixel_height);
  float total_w = 0.0f;
  for (size_t i = 0; i < cps.size(); ++i) {
    const int g = stbtt_FindGlyphIndex(&font, cps[i]);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&font, g, &adv, &lsb);
    total_w += static_cast<float>(adv) * scale;
    if (i + 1 < cps.size()) {
      total_w += tracking_px;
      const int g_next = stbtt_FindGlyphIndex(&font, cps[i + 1]);
      total_w += static_cast<float>(stbtt_GetGlyphKernAdvance(&font, g, g_next)) * scale;
    }
  }
  return total_w;
}

// Rasterized glyphs, kept: the panels slide in over several pictures and every one of them needs the same letters.
// The menu fills it ahead of time from another thread.
const GlifoRaster& GlifoGuardado(const stbtt_fontinfo& font, int g, float scale) {
  static std::mutex mtx;
  static std::unordered_map<uint64_t, GlifoRaster> guardados;  // references stay valid when it grows
  const std::lock_guard<std::mutex> lk(mtx);
  uint32_t bits = 0;
  std::memcpy(&bits, &scale, sizeof(bits));
  const auto [it, nuevo] = guardados.try_emplace(uint64_t(bits) << 32 | static_cast<uint32_t>(g));
  GlifoRaster& gr = it->second;
  if (nuevo) {
    int lsb = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphHMetrics(&font, g, &gr.advance, &lsb);
    stbtt_GetGlyphBitmapBox(&font, g, scale, scale, &x0, &y0, &x1, &y1);
    gr.w = x1 - x0;
    gr.h = y1 - y0;
    gr.xoff = x0;
    gr.yoff = y0;
    if (gr.w > 0 && gr.h > 0) {
      gr.bmp.resize(static_cast<size_t>(gr.w) * static_cast<size_t>(gr.h));
      stbtt_MakeGlyphBitmap(&font, gr.bmp.data(), gr.w, gr.h, gr.w, scale, scale, g);
    }
  }
  return gr;
}

void DibujarTextoAlineado(uint8_t* rgba, uint32_t ancho, uint32_t alto, const stbtt_fontinfo& font,
                          const char* utf8, float pixel_height, float tracking_px,
                          float anchor_x, float baseline_y, AlineacionTexto align,
                          uint8_t cr, uint8_t cg, uint8_t cb, float opacity, bool shadow) {
  const std::vector<int> cps = DecodificarUtf8(utf8);
  if (cps.empty()) return;

  const float scale = stbtt_ScaleForPixelHeight(&font, pixel_height);
  std::vector<const GlifoRaster*> glifos;
  glifos.reserve(cps.size());

  float total_w = 0.0f;
  for (size_t i = 0; i < cps.size(); ++i) {
    const int g = stbtt_FindGlyphIndex(&font, cps[i]);
    const GlifoRaster& gr = GlifoGuardado(font, g, scale);
    total_w += static_cast<float>(gr.advance) * scale;
    if (i + 1 < cps.size()) {
      total_w += tracking_px;
      const int g_next = stbtt_FindGlyphIndex(&font, cps[i + 1]);
      total_w += static_cast<float>(stbtt_GetGlyphKernAdvance(&font, g, g_next)) * scale;
    }
    glifos.push_back(&gr);
  }

  float pen_x = anchor_x;
  if (align == AlineacionTexto::kCentro) pen_x = anchor_x - total_w * 0.5f;
  else if (align == AlineacionTexto::kDerecha) pen_x = anchor_x - total_w;
  const int base_yi = static_cast<int>(std::lround(baseline_y));

  auto blit = [&](int dx_off, int dy_off, float tr, float tg, float tb, float op) {
    float x = pen_x;
    for (size_t i = 0; i < cps.size(); ++i) {
      const GlifoRaster& gr = *glifos[i];
      const int gx0 = static_cast<int>(std::lround(x)) + gr.xoff + dx_off;
      const int gy0 = base_yi + gr.yoff + dy_off;
      for (int row = 0; row < gr.h; ++row) {
        const int py = gy0 + row;
        if (py < 0 || py >= static_cast<int>(alto)) continue;
        uint8_t* dst_row = rgba + static_cast<size_t>(py) * ancho * 4;
        const uint8_t* src_row = gr.bmp.data() + static_cast<size_t>(row) * gr.w;
        for (int col = 0; col < gr.w; ++col) {
          const int px = gx0 + col;
          if (px < 0 || px >= static_cast<int>(ancho)) continue;
          const float a = (static_cast<float>(src_row[col]) / 255.0f) * op;
          if (a > 0.002f) {
            MezclarPixel(dst_row + static_cast<size_t>(px) * 4, tr, tg, tb, a);
          }
        }
      }
      x += static_cast<float>(gr.advance) * scale;
      if (i + 1 < cps.size()) {
        x += tracking_px;
        const int g = stbtt_FindGlyphIndex(&font, cps[i]);
        const int g_next = stbtt_FindGlyphIndex(&font, cps[i + 1]);
        x += static_cast<float>(stbtt_GetGlyphKernAdvance(&font, g, g_next)) * scale;
      }
    }
  };

  if (shadow) {
    const int sh = std::max(1, static_cast<int>(std::lround(pixel_height * 0.04f)));
    blit(0, sh, 0.0f, 0.0f, 0.0f, opacity * 0.45f);
  }
  blit(0, 0, static_cast<float>(cr), static_cast<float>(cg), static_cast<float>(cb), opacity);
}

// Word-wraps UTF-8 text into lines fitting within max_w pixels and draws them.
float DibujarTextoEnvuelto(uint8_t* rgba, uint32_t ancho, uint32_t alto, const stbtt_fontinfo& font,
                           const std::string& text, float pixel_height, float max_w,
                           float x, float start_y, float line_h,
                           uint8_t cr, uint8_t cg, uint8_t cb, float opacity) {
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    std::string para = text.substr(pos, nl - pos);
    pos = (nl < text.size()) ? (nl + 1) : nl;

    std::string cur;
    size_t wpos = 0;
    while (wpos < para.size()) {
      while (wpos < para.size() && para[wpos] == ' ') ++wpos;
      if (wpos >= para.size()) break;
      size_t wend = para.find(' ', wpos);
      if (wend == std::string::npos) wend = para.size();
      std::string word = para.substr(wpos, wend - wpos);
      wpos = wend;
      std::string candidate = cur.empty() ? word : (cur + " " + word);
      if (!cur.empty() && MedirTextoAncho(font, candidate.c_str(), pixel_height, 0.4f) > max_w) {
        lines.push_back(cur);
        cur = word;
      } else {
        cur = candidate;
      }
    }
    if (!cur.empty()) lines.push_back(cur);
  }

  float y = start_y;
  for (const auto& l : lines) {
    DibujarTextoAlineado(rgba, ancho, alto, font, l.c_str(), pixel_height, 0.4f,
                         x, y, AlineacionTexto::kIzquierda, cr, cg, cb, opacity, false);
    y += line_h;
  }
  return y;
}

// ---- Shared atmospheric background (cached for fast menu redraws) ----

struct Bokeh {
  float x, y, r, alpha, cr, cg, cb;
};

struct CacheFondo {
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> rgba;
};

CacheFondo& ElCacheFondo() {
  static CacheFondo c;
  return c;
}

void GenerarFondoBase(uint8_t* rgba, uint32_t ancho, uint32_t alto) {
  const float inv_w = 1.0f / static_cast<float>(ancho);
  const float inv_h = 1.0f / static_cast<float>(alto);
  const float aspect = static_cast<float>(ancho) * inv_h;

  static constexpr float kBayer4[4][4] = {
      {-0.46875f,  0.03125f, -0.34375f,  0.15625f},
      { 0.28125f, -0.21875f,  0.40625f, -0.09375f},
      {-0.28125f,  0.21875f, -0.40625f,  0.09375f},
      { 0.46875f, -0.03125f,  0.34375f, -0.15625f},
  };

  for (uint32_t y = 0; y < alto; ++y) {
    const float v = (static_cast<float>(y) + 0.5f) * inv_h;
    uint8_t* row = rgba + static_cast<size_t>(y) * ancho * 4;
    const float* bayer_row = kBayer4[y & 3];
    for (uint32_t x = 0; x < ancho; ++x) {
      const float u = (static_cast<float>(x) + 0.5f) * inv_w;
      const float dx_b = (u - 0.04f) * aspect * 0.78f;
      const float dy_b = (v - 0.06f) * 1.15f;
      const float g_blue = std::exp(-(dx_b * dx_b + dy_b * dy_b) * 2.55f);

      const float dx_t = (u - 0.90f) * aspect * 0.72f;
      const float dy_t = (v - 0.06f) * 1.25f;
      const float g_teal = std::exp(-(dx_t * dx_t + dy_t * dy_t) * 2.80f);

      const float dx_r = (u - 0.95f) * aspect * 0.66f;
      const float dy_r = (v - 0.92f) * 0.98f;
      const float g_red = std::exp(-(dx_r * dx_r + dy_r * dy_r) * 2.25f);

      const float dx_c = (u - 0.56f) * aspect * 0.90f;
      const float dy_c = (v - 0.52f) * 1.30f;
      const float g_mid = std::exp(-(dx_c * dx_c + dy_c * dy_c) * 3.00f);

      float r = 1.0f + 13.0f * g_blue + 10.0f * g_teal + 132.0f * g_red + 16.0f * g_mid;
      float g = 1.0f + 33.0f * g_blue + 26.0f * g_teal + 30.0f * g_red + 6.0f * g_mid;
      float b = 5.0f + 124.0f * g_blue + 32.0f * g_teal + 5.0f * g_red + 10.0f * g_mid;

      const float dither = bayer_row[x & 3];
      row[x * 4 + 0] = static_cast<uint8_t>(std::clamp(r + dither, 0.0f, 255.0f));
      row[x * 4 + 1] = static_cast<uint8_t>(std::clamp(g + dither, 0.0f, 255.0f));
      row[x * 4 + 2] = static_cast<uint8_t>(std::clamp(b + dither, 0.0f, 255.0f));
      row[x * 4 + 3] = 0xFF;
    }
  }

  static constexpr Bokeh kBokehs[] = {
      {0.095f, 0.305f, 0.036f, 0.070f, 180.0f, 195.0f, 235.0f},
      {0.145f, 0.090f, 0.018f, 0.045f, 170.0f, 190.0f, 235.0f},
      {0.275f, 0.145f, 0.024f, 0.060f, 175.0f, 195.0f, 235.0f},
      {0.345f, 0.045f, 0.040f, 0.055f, 175.0f, 195.0f, 230.0f},
      {0.265f, 0.435f, 0.024f, 0.055f, 175.0f, 190.0f, 225.0f},
      {0.390f, 0.665f, 0.024f, 0.050f, 190.0f, 170.0f, 165.0f},
      {0.595f, 0.125f, 0.044f, 0.060f, 160.0f, 185.0f, 200.0f},
      {0.535f, 0.945f, 0.034f, 0.055f, 225.0f, 165.0f, 145.0f},
      {0.635f, 0.680f, 0.023f, 0.055f, 225.0f, 170.0f, 155.0f},
      {0.645f, 0.780f, 0.024f, 0.050f, 225.0f, 165.0f, 145.0f},
      {0.810f, 0.340f, 0.018f, 0.045f, 210.0f, 175.0f, 160.0f},
      {0.860f, 0.505f, 0.023f, 0.055f, 230.0f, 175.0f, 155.0f},
      {0.730f, 0.490f, 0.015f, 0.035f, 215.0f, 175.0f, 160.0f},
      {0.460f, 0.320f, 0.014f, 0.030f, 185.0f, 195.0f, 220.0f},
      {0.180f, 0.680f, 0.020f, 0.030f, 150.0f, 160.0f, 195.0f},
      {0.915f, 0.220f, 0.016f, 0.035f, 175.0f, 185.0f, 190.0f},
  };

  for (const Bokeh& bk : kBokehs) {
    const float cx = bk.x * static_cast<float>(ancho);
    const float cy = bk.y * static_cast<float>(alto);
    const float rad = bk.r * static_cast<float>(alto);
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad - 2.0f)));
    const int x1 = std::min(static_cast<int>(ancho) - 1, static_cast<int>(std::ceil(cx + rad + 2.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad - 2.0f)));
    const int y1 = std::min(static_cast<int>(alto) - 1, static_cast<int>(std::ceil(cy + rad + 2.0f)));
    const float inv_rad = 1.0f / std::max(1.0f, rad);
    for (int y = y0; y <= y1; ++y) {
      const float dy = (static_cast<float>(y) + 0.5f - cy) * inv_rad;
      uint8_t* row = rgba + static_cast<size_t>(y) * ancho * 4;
      for (int x = x0; x <= x1; ++x) {
        const float dx = (static_cast<float>(x) + 0.5f - cx) * inv_rad;
        const float d2 = dx * dx + dy * dy;
        if (d2 >= 1.0f) continue;
        const float falloff = 1.0f - SmoothStep(0.35f, 1.0f, std::sqrt(d2));
        MezclarPixel(row + static_cast<size_t>(x) * 4, bk.cr, bk.cg, bk.cb, bk.alpha * falloff);
      }
    }
  }
}

// ---- Moving backgrounds, 100% procedural ----
// Modelled on the Xbox 360 version. Its title screen: blue and red light behind drifting dark smoke, soft petals and
// flecks. Its option menus: black; powder thrown diagonally in three quick throws, which spreads into a haze over the
// whole screen, thins out and goes back to black. The owner asked for it slower and sparser than the original.

constexpr uint32_t kPolvoLado = 96;     // side of a puff sprite
constexpr uint32_t kPolvoFormas = 4;
constexpr uint32_t kPolvoReduccion = 4;  // the clouds are drawn at 1/4 size and enlarged

// f(first, last) over the rows 0..h-1 in strips.
template <typename F>
void PorTiras(uint32_t h, F&& f) {
  constexpr uint32_t kTiras = 12;
  if (!g_repartir_pantalla || h < kTiras) {
    f(0U, h);
    return;
  }
  struct Ctx { F* f; uint32_t h; } ctx{&f, h};
  g_repartir_pantalla(
      [](void* p, uint32_t i) {
        Ctx& c = *static_cast<Ctx*>(p);
        (*c.f)(c.h * i / kTiras, c.h * (i + 1) / kTiras);
      },
      &ctx, kTiras);
}

struct CachePolvo {
  std::vector<uint8_t> formas;  // kPolvoFormas sprites, 2 bytes per texel: opacity, light
  std::vector<uint8_t> nubes;   // reduced cloud layer: premultiplied RGB + transmittance
  std::vector<uint8_t> interfaz;
  std::vector<uint8_t> interfaz_salida;  // while leaving: what the last throw has not taken yet
  std::vector<uint8_t> ruido;
  std::vector<uint16_t> grano;  // 222..285 of 256: the texture of powder
  uint32_t interfaz_w = 0, interfaz_h = 0, interfaz_version = 0;
};

CachePolvo& ElCachePolvo() {
  static CachePolvo c;
  return c;
}

inline uint32_t Revolver(uint32_t v) {
  v ^= v >> 16; v *= 0x7feb352dU;
  v ^= v >> 15; v *= 0x846ca68bU;
  return v ^ (v >> 16);
}
inline float Azar(uint32_t semilla, uint32_t n) {
  return static_cast<float>(Revolver(semilla * 0x9E3779B9U + n * 0x85EBCA6BU + 1U) >> 8) * (1.0f / 16777216.0f);
}

float RuidoSuave(float x, float y, uint32_t semilla) {
  const float fx = std::floor(x), fy = std::floor(y);
  const int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
  float u = x - fx, v = y - fy;
  u = u * u * (3.0f - 2.0f * u);
  v = v * v * (3.0f - 2.0f * v);
  auto n = [&](int a, int b) { return Azar(semilla, static_cast<uint32_t>((a + 512) * 1024 + b + 512)); };
  const float s = n(ix, iy) * (1 - u) + n(ix + 1, iy) * u;
  const float t = n(ix, iy + 1) * (1 - u) + n(ix + 1, iy + 1) * u;
  return s * (1 - v) + t * v;
}

float RuidoNube(float x, float y, uint32_t semilla) {
  float s = 0.0f, a = 0.5f;
  for (uint32_t o = 0; o < 4; ++o) {
    s += a * RuidoSuave(x, y, semilla + o);
    x = x * 2.03f + 7.1f;
    y = y * 2.03f + 3.7f;
    a *= 0.5f;
  }
  return s;  // about 0..0.94, mean 0.47
}

void PrepararFormasPolvo(CachePolvo& c) {
  if (!c.formas.empty()) return;
  c.formas.resize(size_t(kPolvoFormas) * kPolvoLado * kPolvoLado * 2);
  const float inv = 2.0f / static_cast<float>(kPolvoLado);
  for (uint32_t f = 0; f < kPolvoFormas; ++f) {
    uint8_t* p = c.formas.data() + size_t(f) * kPolvoLado * kPolvoLado * 2;
    for (uint32_t y = 0; y < kPolvoLado; ++y) {
      for (uint32_t x = 0; x < kPolvoLado; ++x, p += 2) {
        const float dx = (static_cast<float>(x) + 0.5f) * inv - 1.0f;
        const float dy = (static_cast<float>(y) + 0.5f) * inv - 1.0f;
        const float r = std::sqrt(dx * dx + dy * dy);
        const float n = RuidoNube(dx * 2.6f + 5.0f, dy * 2.6f + 5.0f, 11U + f * 31U);
        // The noise eats the rim, so the puff has the ragged edge of thrown powder.
        const float op = SmoothStep(0.0f, 0.55f, 1.0f - r + (n - 0.47f) * 1.5f) * (1.0f - SmoothStep(0.78f, 1.0f, r));
        // Lit from the upper left: the noise a step towards the light against the noise here.
        const float n2 = RuidoNube(dx * 2.6f + 4.75f, dy * 2.6f + 4.70f, 11U + f * 31U);
        const float luz = Clamp01(0.58f + (n - n2) * 1.9f - dy * 0.14f);
        p[0] = static_cast<uint8_t>(op * 255.0f);
        p[1] = static_cast<uint8_t>(luz * 255.0f);
      }
    }
  }
}

struct ColorPolvo { float r, g, b; };
// Powder of the menus, one colour per cycle.
constexpr ColorPolvo kColoresPolvo[] = {
    {18.0f, 196.0f, 198.0f},   // turquoise
    {128.0f, 44.0f, 196.0f},   // violet
    {24.0f, 104.0f, 214.0f},   // blue
    {186.0f, 26.0f, 132.0f},   // magenta
};
constexpr uint32_t kNumColoresPolvo = 4;
constexpr float kCicloPolvo = 15.0f;   // three throws: one every 5 s
constexpr float kRitmo = 0.45f;        // slow motion of the powder, against the original

constexpr uint32_t kRuidoLado = 256;

// Tiling noise for the smoke and the haze (one byte per texel).
void PrepararRuido(CachePolvo& c) {
  if (!c.ruido.empty()) return;
  std::vector<float> suma(size_t(kRuidoLado) * kRuidoLado, 0.0f);
  float amp = 0.5f;
  for (uint32_t celdas = 4, o = 0; o < 5; ++o, celdas *= 2, amp *= 0.55f) {
    const float paso = static_cast<float>(celdas) / static_cast<float>(kRuidoLado);
    for (uint32_t y = 0; y < kRuidoLado; ++y) {
      const float fy = static_cast<float>(y) * paso;
      const uint32_t iy = static_cast<uint32_t>(fy);
      float v = fy - static_cast<float>(iy);
      v = v * v * (3.0f - 2.0f * v);
      for (uint32_t x = 0; x < kRuidoLado; ++x) {
        const float fx = static_cast<float>(x) * paso;
        const uint32_t ix = static_cast<uint32_t>(fx);
        float u = fx - static_cast<float>(ix);
        u = u * u * (3.0f - 2.0f * u);
        auto n = [&](uint32_t a, uint32_t b) { return Azar(900U + o, (a % celdas) * 1024U + (b % celdas)); };
        const float s = n(ix, iy) * (1 - u) + n(ix + 1, iy) * u;
        const float r = n(ix, iy + 1) * (1 - u) + n(ix + 1, iy + 1) * u;
        suma[size_t(y) * kRuidoLado + x] += amp * (s * (1 - v) + r * v);
      }
    }
  }
  const auto [menor, mayor] = std::minmax_element(suma.begin(), suma.end());
  const float base = *menor, escala = 255.0f / std::max(0.001f, *mayor - *menor);
  c.ruido.resize(suma.size());
  for (size_t i = 0; i < suma.size(); ++i) c.ruido[i] = static_cast<uint8_t>((suma[i] - base) * escala);
}

// Bilinear, x and y in 24.8 texels, wraps.
inline int LeerRuido(const uint8_t* n, uint32_t x, uint32_t y) {
  const uint32_t x0 = (x >> 8) & 255U, y0 = ((y >> 8) & 255U) * kRuidoLado;
  const uint32_t x1 = (x0 + 1) & 255U, y1 = (y0 + kRuidoLado) & (kRuidoLado * kRuidoLado - 1);
  const int fx = static_cast<int>(x & 255U), fy = static_cast<int>(y & 255U);
  return ((n[y0 + x0] * (256 - fx) + n[y0 + x1] * fx) * (256 - fy) + (n[y1 + x0] * (256 - fx) + n[y1 + x1] * fx) * fy) >> 16;
}

// One puff on the reduced layer, stretched along (cs, sn); everything in reduced pixels.
void DibujarBocanada(CachePolvo& c, uint32_t w, uint32_t ya, uint32_t yb, float cx, float cy, float largo, float ancho, float cs, float sn,
                     uint32_t forma, const ColorPolvo& col, float opacidad) {
  if (ancho < 0.6f || opacidad <= 0.004f) return;
  const float ex = std::sqrt(largo * largo * cs * cs + ancho * ancho * sn * sn);
  const float ey = std::sqrt(largo * largo * sn * sn + ancho * ancho * cs * cs);
  const int x0 = std::max(0, static_cast<int>(cx - ex)), x1 = std::min(static_cast<int>(w) - 1, static_cast<int>(cx + ex));
  const int y0 = std::max(static_cast<int>(ya), static_cast<int>(cy - ey)), y1 = std::min(static_cast<int>(yb) - 1, static_cast<int>(cy + ey));
  if (x0 > x1 || y0 > y1) return;
  const uint8_t* s = c.formas.data() + size_t(forma % kPolvoFormas) * kPolvoLado * kPolvoLado * 2;
  constexpr float kMedio = static_cast<float>(kPolvoLado - 2) * 32768.0f;  // half a sprite in 16.16 texels
  const int limite = static_cast<int>((kPolvoLado - 2) << 16);
  const int op = static_cast<int>(Clamp01(opacidad) * 256.0f);
  const int cr = static_cast<int>(col.r), cg = static_cast<int>(col.g), cb = static_cast<int>(col.b);
  const int ux = static_cast<int>(cs / largo * kMedio), vx = static_cast<int>(-sn / ancho * kMedio);
  for (int y = y0; y <= y1; ++y) {
    const float dx = static_cast<float>(x0) + 0.5f - cx, dy = static_cast<float>(y) + 0.5f - cy;
    int u = static_cast<int>(((dx * cs + dy * sn) / largo + 1.0f) * kMedio);
    int v = static_cast<int>(((dy * cs - dx * sn) / ancho + 1.0f) * kMedio);
    uint8_t* d = c.nubes.data() + (size_t(y) * w + size_t(x0)) * 4;
    for (int x = x0; x <= x1; ++x, u += ux, v += vx, d += 4) {
      if (u < 0 || v < 0 || u >= limite || v >= limite) continue;
      const uint8_t* f0 = s + (size_t(v >> 16) * kPolvoLado + size_t(u >> 16)) * 2;
      const uint8_t* f1 = f0 + kPolvoLado * 2;
      const int fu = (u >> 8) & 255, fv = (v >> 8) & 255;
      const int a = ((((f0[0] * (256 - fu) + f0[2] * fu) * (256 - fv) + (f1[0] * (256 - fu) + f1[2] * fu) * fv) >> 16) * op) >> 8;
      if (a <= 0) continue;
      const int luz = 70 + ((((f0[1] * (256 - fu) + f0[3] * fu) * (256 - fv) + (f1[1] * (256 - fu) + f1[3] * fu) * fv) >> 16) * 210 >> 8);
      const int ia = 255 - a, k = (a * luz) >> 8;
      d[0] = static_cast<uint8_t>(std::min(255, (d[0] * ia + cr * k) / 255));
      d[1] = static_cast<uint8_t>(std::min(255, (d[1] * ia + cg * k) / 255));
      d[2] = static_cast<uint8_t>(std::min(255, (d[2] * ia + cb * k) / 255));
      d[3] = static_cast<uint8_t>(d[3] * ia / 255);
    }
  }
}

// The three throws of a cycle, like comets from outside the screen: from, to (x in screen widths, y in heights), start
// in seconds, size.
struct Lanzamiento { float x0, y0, x1, y1, t0, escala; };
constexpr Lanzamiento kLanzamientos[3] = {
    {0.26f, -0.16f, 0.97f, 0.90f, 0.0f, 1.00f},
    {-0.10f, 0.12f, 0.40f, 1.02f, 4.2f, 0.95f},
    {0.10f, -0.18f, 0.66f, 0.80f, 8.4f, 0.90f},
};
constexpr float kVuelo = 0.62f;  // of the slowed time, from edge to edge
// Leaving the menu: one last throw wipes the interface away, then everything sinks into black (kSalidaMenu seconds). The
// startup screen only sinks into black (kSalidaInicio). The black stays until the game draws its first picture.
constexpr Lanzamiento kLanzamientoSalida = {-0.12f, -0.20f, 1.06f, 1.06f, 0.0f, 1.55f};
constexpr float kRitmoSalida = 0.95f;
inline float LuzSalida(const EstadoMenuRender& st) {
  if (st.salida < 0.0f) return 1.0f;
  return st.modo == ModoPantalla::kInicio ? 1.0f - SmoothStep(0.0f, kSalidaInicio, st.salida)
                                          : 1.0f - SmoothStep(0.62f, kSalidaMenu - 0.03f, st.salida);
}

// 0..1: how far the head of a throw got. Fast, then braked by the air.
inline float AvanceLanzamiento(float edad) {
  const float p = Clamp01(edad / kVuelo);
  return 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - 0.35f * p);
}

struct CicloPolvo { float t; uint32_t color, semilla; bool espejo; };
inline CicloPolvo CicloActual(const EstadoMenuRender& st) {
  const float t = std::max(0.0f, st.anim_tiempo - st.polvo_t0);
  const uint32_t n = static_cast<uint32_t>(t / kCicloPolvo);
  return {t - static_cast<float>(n) * kCicloPolvo, n % kNumColoresPolvo, 300U + n * 17U, (n & 1U) != 0U};
}

inline Lanzamiento ElLanzamiento(const CicloPolvo& c, uint32_t i) {
  Lanzamiento z = kLanzamientos[i];
  if (c.espejo) {
    z.x0 = 1.0f - z.x0;
    z.x1 = 1.0f - z.x1;
  }
  return z;
}

// Title screen: dark smoke drifting in front of the blue and red light.
void DibujarHumo(CachePolvo& c, uint32_t w, uint32_t ya, uint32_t yb, float t) {
  const uint8_t* n = c.ruido.data();
  const uint32_t dx1 = static_cast<uint32_t>(t * 1500.0f), dy1 = static_cast<uint32_t>(t * 420.0f);
  const uint32_t dx2 = static_cast<uint32_t>(t * 2600.0f), dy2 = static_cast<uint32_t>(t * 800.0f);
  const uint32_t esc = 320U * 256U / w;
  for (uint32_t y = ya; y < yb; ++y) {
    uint8_t* d = c.nubes.data() + size_t(y) * w * 4;
    for (uint32_t x = 0; x < w; ++x, d += 4) {
      const int a = LeerRuido(n, x * esc * 3U / 8U + dx1, y * esc * 6U / 8U + dy1);
      const int b = LeerRuido(n, x * esc * 7U / 8U + 9000U - dx2 + (1U << 24), y * esc * 13U / 8U + dy2 + 4000U);
      d[0] = d[1] = d[2] = 0;
      d[3] = static_cast<uint8_t>(std::clamp(96 + ((a * 5 + b * 3) >> 3) * 5 / 4 - 32, 70, 255));
    }
  }
}

// Menus: haze + throws. `presencia` 0..1 fades everything in one go.
// Only the rows ya..yb-1.
void DibujarNubesPolvo(CachePolvo& c, uint32_t w, uint32_t h, uint32_t ya, uint32_t yb, const EstadoMenuRender& st) {
  const CicloPolvo ciclo = CicloActual(st);
  const float t = ciclo.t, fw = static_cast<float>(w), fh = static_cast<float>(h);
  const ColorPolvo& col = kColoresPolvo[ciclo.color];
  const float fin = (1.0f - SmoothStep(11.6f, 14.7f, t)) * (st.salida < 0.0f ? 1.0f : 1.0f - 0.75f * SmoothStep(0.05f, 0.7f, st.salida));

  // The haze starts where the powder passed and closes over the screen; dark at the bottom edge.
  const float bruma = SmoothStep(0.8f, 7.0f, t) * (1.0f - 0.35f * SmoothStep(9.0f, 12.5f, t)) * fin;
  const uint8_t* n = c.ruido.data();
  const uint32_t dx1 = static_cast<uint32_t>(st.anim_tiempo * 1900.0f), dx2 = static_cast<uint32_t>(st.anim_tiempo * 900.0f);
  const uint32_t esc = 320U * 256U / w;
  const int cierre = static_cast<int>(SmoothStep(2.0f, 9.0f, t) * 256.0f);  // 0: only next to the throws
  const int fuerza = static_cast<int>(bruma * 256.0f);
  for (uint32_t y = ya; y < yb; ++y) {
    uint8_t* d = c.nubes.data() + size_t(y) * w * 4;
    const float v = (static_cast<float>(y) + 0.5f) / fh;
    const int borde = static_cast<int>((1.0f - SmoothStep(0.70f, 1.0f, v)) * (0.70f + 0.30f * SmoothStep(0.0f, 0.14f, v)) * 256.0f);
    for (uint32_t x = 0; x < w; ++x, d += 4) {
      if (fuerza <= 0) {
        d[0] = d[1] = d[2] = 0;
        d[3] = 255;
        continue;
      }
      const int a = LeerRuido(n, x * esc * 3U / 8U - dx1 + (1U << 24), y * esc * 7U / 8U + dx2);
      const int b = LeerRuido(n, x * esc * 9U / 8U + dx2, y * esc * 15U / 8U + 7000U);
      // Distance to the band of the throws (from the top left to the bottom right).
      const int ux = static_cast<int>((ciclo.espejo ? w - 1 - x : x) * 256U / w), uy = static_cast<int>(y * 256U / h);
      const int banda = std::clamp(330 - std::abs(ux - uy + 10) * 2, 0, 256);
      const int zona = std::max(banda, cierre);
      int m = 26 + ((a * 5 + b * 3) >> 3) * 5 / 8;                          // 26..185: how bright the haze is here
      m = (((m * borde) >> 8) * ((zona * fuerza) >> 8)) >> 8;
      d[0] = static_cast<uint8_t>((static_cast<int>(col.r) * m) >> 8);
      d[1] = static_cast<uint8_t>((static_cast<int>(col.g) * m) >> 8);
      d[2] = static_cast<uint8_t>((static_cast<int>(col.b) * m) >> 8);
      d[3] = static_cast<uint8_t>(255 - std::min(200, m));
    }
  }

  // Each throw is a chain of stretched puffs: broad behind, a thin tip in front. Behind the head they swell and thin out.
  const auto lanzar = [&](uint32_t l, const Lanzamiento& z, float edad, const ColorPolvo& col, float fin) {
    if (edad <= 0.0f || edad > 3.6f || fin <= 0.0f) return;
    const float ax = z.x0 * fw, bx = z.x1 * fw;
    const float ay = z.y0 * fh, by = z.y1 * fh;
    const float dx = bx - ax, dy = by - ay, largo = std::sqrt(dx * dx + dy * dy);
    const float cs = dx / largo, sn = dy / largo;
    const float cabeza = AvanceLanzamiento(edad);
    constexpr uint32_t kTramos = 22;
    for (uint32_t i = 0; i < kTramos; ++i) {
      const float s = (static_cast<float>(i) + 0.5f) / static_cast<float>(kTramos);
      if (s > cabeza) break;
      const uint32_t sem = ciclo.semilla + l * 97U;
      // Time since the head went by (inverse of AvanceLanzamiento, close enough).
      const float paso = std::max(0.0f, edad - kVuelo * (1.0f - std::sqrt(1.0f - s * 0.97f)));
      const float cola = 1.0f - s;
      const float grosor = fh * z.escala * (0.016f + 0.165f * cola * std::sqrt(cola)) * (0.75f + 0.5f * Azar(sem, i * 3)) *
                           (0.55f + 0.45f * std::min(1.0f, paso * 5.0f) + 0.42f * paso);
      const float lado = (Azar(sem, i * 3 + 1) - 0.5f) * grosor * 1.1f;
      const float estira = largo * 0.075f + grosor * (1.25f + 0.25f * paso);
      const float op = std::min(1.0f, paso * 16.0f) * (0.92f - 0.25f * s) * std::exp(-0.62f * paso) *
                       (1.0f - SmoothStep(1.9f, 3.6f, edad)) * fin;
      const float deriva = paso * fh * 0.022f;
      DibujarBocanada(c, w, ya, yb, ax + dx * s - sn * lado + cs * deriva, ay + dy * s + cs * lado + sn * deriva, estira, grosor,
                      cs, sn, i + l * 5U + ciclo.semilla, col, op);
      // A brighter vein inside.
      if (i % 2U == 0U) {
        const ColorPolvo claro = {std::min(255.0f, col.r * 1.15f + 26.0f), std::min(255.0f, col.g * 1.15f + 26.0f),
                                  std::min(255.0f, col.b * 1.15f + 26.0f)};
        DibujarBocanada(c, w, ya, yb, ax + dx * s - sn * lado * 0.4f, ay + dy * s + cs * lado * 0.4f, estira * 1.1f, grosor * 0.42f,
                        cs, sn, i + 1U + l, claro, op * 0.75f);
      }
    }
  };
  for (uint32_t l = 0; l < 3; ++l) {
    const Lanzamiento z = ElLanzamiento(ciclo, l);
    lanzar(l, z, (t - z.t0) * kRitmo, col, fin);
  }
  if (st.salida >= 0.0f) {
    lanzar(7, kLanzamientoSalida, st.salida * kRitmoSalida, kColoresPolvo[(ciclo.color + 1U) % kNumColoresPolvo], 1.0f);
  }
}

// Small solid things at full size, drawn between the background and the interface.
struct Lienzo { uint8_t* rgba; uint32_t w, h; const uint8_t* interfaz; };

// An ellipse with a soft rim (`suave` pixels), turned by `giro`.
void DibujarMota(const Lienzo& l, float cx, float cy, float a, float b, float giro, float suave, const ColorPolvo& col, float op) {
  if (op <= 0.01f || a <= 0.0f || b <= 0.0f) return;
  const float cs = std::cos(giro), sn = std::sin(giro), r = std::max(a, b) + suave + 1.0f;
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - r))), x1 = std::min(static_cast<int>(l.w) - 1, static_cast<int>(cx + r));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - r))), y1 = std::min(static_cast<int>(l.h) - 1, static_cast<int>(cy + r));
  const float menor = std::min(a, b), inv = 1.0f / (suave + 1.0f);
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      const float dx = static_cast<float>(x) + 0.5f - cx, dy = static_cast<float>(y) + 0.5f - cy;
      const float u = (dx * cs + dy * sn) / a, v = (dy * cs - dx * sn) / b;
      const float d = (1.0f - std::sqrt(u * u + v * v)) * menor;  // pixels inside the rim, about
      const float cob = Clamp01((d + suave * 0.5f + 0.5f) * inv);
      if (cob <= 0.0f) continue;
      const size_t i = (size_t(y) * l.w + size_t(x)) * 4;
      MezclarPixel(l.rgba + i, col.r, col.g, col.b, op * cob * static_cast<float>(l.interfaz[i + 3]) * (1.0f / 255.0f));
      l.rgba[i + 3] = 255;
    }
  }
}

// Title screen: flecks of colour and out-of-focus orange petals crossing slowly.
void DibujarPetalos(const Lienzo& l, float t, float presencia) {
  static constexpr ColorPolvo kMotas[] = {{236.0f, 140.0f, 34.0f}, {40.0f, 60.0f, 240.0f}, {214.0f, 40.0f, 24.0f}, {30.0f, 160.0f, 190.0f}};
  const float fw = static_cast<float>(l.w), fh = static_cast<float>(l.h), k = fh / 720.0f;
  for (uint32_t i = 0; i < 26; ++i) {
    const bool cerca = i < 4;  // close to the lens: big and blurred
    const float vida = cerca ? 5.5f + 2.0f * Azar(61, i) : 7.0f + 6.0f * Azar(61, i);
    const float reloj = t / vida + Azar(62, i);
    const uint32_t vuelta = static_cast<uint32_t>(reloj);
    const float p = reloj - static_cast<float>(vuelta);
    const uint32_t sem = 6000U + i * 131U + vuelta * 17U;
    const float vel = cerca ? 0.34f : 0.16f;
    const float x = Azar(sem, 1) * 1.1f - 0.05f + (Azar(sem, 2) - 0.35f) * vel * p + 0.012f * std::sin(t * 1.3f + static_cast<float>(i));
    const float y = Azar(sem, 3) * 1.1f - 0.05f + (Azar(sem, 4) - 0.65f) * vel * 1.4f * p + 0.012f * std::cos(t * 1.1f + static_cast<float>(i) * 2.0f);
    const float a = (cerca ? 9.0f + 6.0f * Azar(sem, 5) : 1.4f + 2.6f * Azar(sem, 5)) * k;
    const float voltea = 0.35f + 0.55f * std::fabs(std::sin(t * (0.8f + Azar(sem, 6)) + static_cast<float>(i)));
    const float op = SmoothStep(0.0f, 0.18f, p) * (1.0f - SmoothStep(0.75f, 1.0f, p)) * (cerca ? 0.50f : 0.80f) * presencia;
    DibujarMota(l, x * fw, y * fh, a, a * voltea, t * (0.5f + Azar(sem, 7)) + static_cast<float>(i), cerca ? 7.0f * k : 0.8f * k,
                kMotas[cerca ? 0U : Revolver(sem) % 4U], op);
  }
}

// Menus: the ragged crumbs that fly at the front of each throw, and a little dust afterwards.
void DibujarMigas(const Lienzo& l, const EstadoMenuRender& st) {
  const CicloPolvo ciclo = CicloActual(st);
  const float fw = static_cast<float>(l.w), fh = static_cast<float>(l.h), k = fh / 720.0f;
  const ColorPolvo& col = kColoresPolvo[ciclo.color];
  const float fin = 1.0f - SmoothStep(11.6f, 14.7f, ciclo.t);
  for (uint32_t n = 0; n < 3; ++n) {
    const Lanzamiento z = ElLanzamiento(ciclo, n);
    const float edad = (ciclo.t - z.t0) * kRitmo;
    if (edad <= 0.0f || edad > kVuelo + 1.6f) continue;
    const float ax = z.x0 * fw, bx = z.x1 * fw;
    const float dx = bx - ax, dy = (z.y1 - z.y0) * fh, largo = std::sqrt(dx * dx + dy * dy);
    const float cs = dx / largo, sn = dy / largo;
    for (uint32_t i = 0; i < 130; ++i) {
      const uint32_t sem = ciclo.semilla * 7U + n * 1009U + i * 5U;
      const float suelta = kVuelo * Azar(sem, 1);  // leaves the head at this moment
      const float e = edad - suelta;
      const float vida = 0.18f + 0.55f * Azar(sem, 2) * Azar(sem, 2) + (i % 9U == 0U ? 0.9f : 0.0f);
      if (e <= 0.0f || e > vida) continue;
      const float s = AvanceLanzamiento(suelta);
      const float tiro = largo * 0.10f * (1.0f - std::exp(-5.0f * e)) * (0.4f + Azar(sem, 3));
      const float ancho = fh * (0.030f + 0.085f * (1.0f - s));
      const float lado = (Azar(sem, 4) + Azar(sem, 5) - 1.0f) * ancho * (1.0f + 1.1f * e);
      const float x = ax + dx * s + cs * tiro - sn * lado, y = z.y0 * fh + dy * s + sn * tiro + cs * lado + fh * 0.10f * e * e;
      const float a = (1.1f + 4.2f * Azar(sem, 6) * Azar(sem, 6) * Azar(sem, 6)) * k;
      const float osc = 0.55f + 0.6f * Azar(sem, 7);  // some crumbs are in shadow
      const ColorPolvo c2 = {col.r * osc, col.g * osc, col.b * osc};
      DibujarMota(l, x, y, a, a * (0.4f + 0.5f * Azar(sem, 8)), Azar(sem, 9) * 6.0f + e * 5.0f, 0.3f, c2, Clamp01((vida - e) * 9.0f));
    }
  }
  for (uint32_t i = 0; i < 46; ++i) {
    const float x = Azar(71, i) + 0.02f * std::sin(st.anim_tiempo * 0.5f + static_cast<float>(i));
    float y = Azar(72, i) + st.anim_tiempo * (0.006f + 0.014f * Azar(73, i));
    y -= std::floor(y);
    const float brillo = 0.5f + 0.5f * std::sin(st.anim_tiempo * (0.6f + Azar(74, i)) + static_cast<float>(i) * 1.7f);
    const float a = (0.7f + 1.1f * Azar(75, i)) * k;
    DibujarMota(l, x * fw, y * fh, a, a, 0.0f, 0.4f, i % 11U == 0U ? ColorPolvo{230.0f, 140.0f, 40.0f} : col,
                0.55f * brillo * SmoothStep(0.6f, 1.6f, ciclo.t) * fin);
  }
}

// background + clouds (enlarged from the reduced layer) + interface -> rgba.
// Planar rows of 16-bit values and shifts instead of divisions, so the compiler can vectorize both loops.
void ComponerPantalla(uint8_t* __restrict rgba, uint32_t w, uint32_t h, const uint8_t* __restrict fondo, CachePolvo& c,
                      const uint8_t* interfaz,
                      uint32_t nw, uint32_t nh, uint32_t fondo_visible, uint32_t ya, uint32_t yb) {
  constexpr uint32_t R = kPolvoReduccion;
  const uint32_t largo = (nw + 1) * R;
  std::vector<uint16_t> fila(size_t(largo) * 4);  // of this strip: several run at once
  const uint16_t* grano = c.grano.data();
  uint16_t* __restrict pr = fila.data();
  uint16_t* __restrict pg = pr + largo;
  uint16_t* __restrict pb = pg + largo;
  uint16_t* __restrict pt = pb + largo;
  for (uint32_t y = ya; y < yb; ++y) {
    // Vertical then horizontal linear interpolation; the reduced layer has one extra row and column.
    const uint32_t ny = std::min(y / R, nh - 2);
    const uint32_t fy = y - ny * R;
    const uint8_t* n0 = c.nubes.data() + size_t(ny) * nw * 4;
    const uint8_t* n1 = n0 + size_t(nw) * 4;
    for (uint32_t i = 0; i < 4; ++i) {
      uint16_t* plano = fila.data() + size_t(largo) * i;
      uint32_t a = n0[i] * (R - fy) + n1[i] * fy;
      for (uint32_t x = 0; x + 1 < nw; ++x) {
        const uint32_t b = n0[x * 4 + 4 + i] * (R - fy) + n1[x * 4 + 4 + i] * fy;
        for (uint32_t s = 0; s < R; ++s) plano[x * R + s] = static_cast<uint16_t>((a * (R - s) + b * s) / R);
        a = b;
      }
    }
    const uint8_t* __restrict f = fondo + size_t(y) * w * 4;
    const uint8_t* __restrict u = interfaz + size_t(y) * w * 4;
    uint8_t* __restrict d = rgba + size_t(y) * w * 4;
    const uint16_t* __restrict g = grano + (Revolver(y + 5U) & 4095U);
    for (uint32_t x = 0; x < w; ++x) {
      const uint32_t t = ((pt[x] + (pt[x] >> 7)) * fondo_visible) >> 8;  // 0..1027 of 1024: background that shows
      const uint32_t v = u[x * 4 + 3] + (u[x * 4 + 3] >> 7);      // 0..256: scene that shows under the interface
      const uint32_t r0 = std::min(255U, (f[x * 4 + 0] * t + pr[x] * uint32_t(g[x])) >> 10);
      const uint32_t g0 = std::min(255U, (f[x * 4 + 1] * t + pg[x] * uint32_t(g[x])) >> 10);
      const uint32_t b0 = std::min(255U, (f[x * 4 + 2] * t + pb[x] * uint32_t(g[x])) >> 10);
      d[x * 4 + 0] = static_cast<uint8_t>(std::min(255U, u[x * 4 + 0] + ((r0 * v) >> 8)));
      d[x * 4 + 1] = static_cast<uint8_t>(std::min(255U, u[x * 4 + 1] + ((g0 * v) >> 8)));
      d[x * 4 + 2] = static_cast<uint8_t>(std::min(255U, u[x * 4 + 2] + ((b0 * v) >> 8)));
      d[x * 4 + 3] = 255;
    }
  }
}

// ---- Localization helpers ----

std::string NombreIdiomaUi(const std::string& code, bool ru) {
  if (code == "auto") return ru ? "Авто" : "Auto";
  if (code == "russian") return "Русский";
  if (code == "english") return "English";
  if (code == "polish") return "Polski";
  if (code == "german") return "Deutsch";
  if (code == "french") return "Français";
  if (code == "spanish") return "Español";
  if (code == "italian") return "Italiano";
  if (code == "portuguese") return "Português";
  if (code == "japanese") return "日本語";
  return code;
}

std::string NombreEscala(int32_t q) {
  if (q <= 2) return "360p";
  if (q == 3) return "540p";
  return "720p";
}

struct FilaUi {
  std::string etiqueta;
  std::string valor;
  std::string descripcion;
  bool es_accion = false;
  bool atenuada = false;
};

std::vector<FilaUi> ConstruirFilasSeccion(const EstadoMenuRender& st) {
  const bool ru = st.ruso;
  const auto& a = st.ajustes;
  std::vector<FilaUi> f;

  if (st.seccion == SeccionMenu::kGrafica) {
    f.push_back({
        ru ? "FSR 1.0" : "FSR 1.0",
        a.fsr1 ? (ru ? "Вкл" : "On") : (ru ? "Выкл" : "Off"),
        ru ? "Пространственное масштабирование AMD FSR 1.0 (EASU + RCAS). Сглаживает и повышает чёткость при сниженном разрешении рендера."
           : "AMD FSR 1.0 spatial upscaling (EASU + RCAS). Sharpens and smooths the 3D scene when rendering below native 720p.",
        false, false});
    f.push_back({
        ru ? "Резкость RCAS" : "RCAS Sharpness",
        std::to_string(a.rcas_sharpness_pct) + "%",
        ru ? "Сила фильтра резкости FSR 1.0 (0% — мягче, 100% — максимально резко). Работает, когда FSR 1.0 включён."
           : "FSR 1.0 sharpening strength (0% = softest, 100% = sharpest). Active when FSR 1.0 is enabled.",
        false, !a.fsr1});
    f.push_back({
        ru ? "Анизотропия" : "Anisotropic Filtering",
        a.anisotropy == 0 ? (ru ? "Выкл" : "Off") : (std::to_string(a.anisotropy) + "x"),
        ru ? "Улучшает чёткость земли и поверхностей под углом. 4x — хороший баланс между качеством и нагрузкой на GPU."
           : "Improves ground and angled surface sharpness. 4x offers a strong balance of clarity and GPU cost.",
        false, false});
    f.push_back({
        ru ? "Разрешение (Портатив)" : "Resolution (Handheld)",
        NombreEscala(a.scale_handheld),
        ru ? "Внутреннее разрешение 3D-сцены в портативном режиме. Интерфейс и карта всегда рисуются в нативном 720p."
           : "Internal 3D scene resolution in handheld mode. HUD and world map always render at native 720p.",
        false, false});
    f.push_back({
        ru ? "Разрешение (Док)" : "Resolution (Docked)",
        NombreEscala(a.scale_docked),
        ru ? "Внутреннее разрешение 3D-сцены при игре на ТВ (в док-станции). 540p + FSR ускоряет тяжёлые сцены."
           : "Internal 3D scene resolution when docked on TV. 540p + FSR boosts headroom in heavy scenes.",
        false, false});
    f.push_back({
        ru ? "Лимит кадров" : "Frame Rate Limit",
        a.fps_limit >= 30 ? "30 FPS" : (ru ? "Без лимита" : "Unlimited"),
        ru ? "30 FPS фиксирует плавный ритм кадров (swap interval 2). \"Без лимита\" снимает ожидание VSync для минимальной задержки."
           : "30 FPS locks steady frame pacing (swap interval 2). Unlimited removes swap-interval wait for lowest latency.",
        false, false});
  } else if (st.seccion == SeccionMenu::kControl) {
    const char* gyro_val = (a.gyro_mode == 0) ? (ru ? "Выкл" : "Off")
                           : (a.gyro_mode == 1 ? (ru ? "При зажатом ZL" : "While ZL Held")
                                               : (ru ? "Всегда" : "Always"));
    f.push_back({
        ru ? "Гироскоп" : "Gyro Aiming",
        gyro_val,
        ru ? "Доцеливание движением консоли или контроллера через эмуляцию правого стика. Рекомендуется режим \"При зажатом ZL\"."
           : "Motion aiming injected into the right stick. 'While ZL Held' activates fine aim only when aiming down sights.",
        false, false});
    f.push_back({
        ru ? "Чувствительность" : "Gyro Sensitivity",
        std::to_string(a.gyro_sensitivity) + "%",
        ru ? "Множитель скорости поворота камеры от гироскопа (от 20% до 200%)."
           : "Gyroscope camera turn speed multiplier (20% to 200%).",
        false, a.gyro_mode == 0});
    f.push_back({
        ru ? "Инверсия X" : "Invert Gyro X",
        a.gyro_invert_x ? (ru ? "Вкл" : "On") : (ru ? "Выкл" : "Off"),
        ru ? "Инвертирует горизонтальное движение прицела от гироскопа."
           : "Inverts horizontal gyroscope aiming.",
        false, a.gyro_mode == 0});
    f.push_back({
        ru ? "Инверсия Y" : "Invert Gyro Y",
        a.gyro_invert_y ? (ru ? "Вкл" : "On") : (ru ? "Выкл" : "Off"),
        ru ? "Инвертирует вертикальное движение прицела от гироскопа."
           : "Inverts vertical gyroscope aiming.",
        false, a.gyro_mode == 0});
    f.push_back({
        ru ? "Раскладка кнопок" : "Button Layout",
        a.xbox_layout ? "Xbox" : "Nintendo",
        ru ? "Xbox: кнопки по расположению (нижняя B = A). Nintendo: по буквам на геймпаде. В этом меню A всегда выбор, B — назад."
           : "Xbox: face buttons by position (bottom B = A). Nintendo: by printed letter. In this menu A is always Select, B is Back.",
        false, false});
    f.push_back({
        ru ? "Мёртвая зона стиков" : "Stick Deadzone",
        std::to_string(a.deadzone_left) + "% / " + std::to_string(a.deadzone_right) + "%",
        ru ? "Нажмите A для настройки мёртвой зоны левого и правого стиков с живым индикатором отклонения."
           : "Press A to calibrate left and right stick deadzones with a live deflection preview.",
        true, false});
    f.push_back({
        ru ? "Вибрация HD Rumble" : "HD Rumble",
        a.rumble ? (ru ? "Вкл" : "On") : (ru ? "Выкл" : "Off"),
        ru ? "Включает тактильную отдачу контроллера от игровых событий. При включении подаётся короткий тестовый импульс."
           : "Enables controller vibration from game events. Fires a short test pulse when switched on.",
        false, false});
    f.push_back({
        ru ? "Сбросить управление" : "Reset Controls",
        "",
        ru ? "Нажмите A чтобы вернуть параметры гироскопа, раскладки и мёртвых зон к значениям по умолчанию."
           : "Press A to restore gyro, button layout, and stick deadzones to defaults.",
        true, false});
  } else if (st.seccion == SeccionMenu::kServicio) {
    std::string lang_desc;
    if (a.language == "auto") {
      lang_desc = ru ? ("Язык текста и озвучки. Сейчас \"Авто\" выберет язык системы Switch: " + st.idioma_sistema + ".")
                     : ("Game text & voice language. 'Auto' follows Switch OS language: " + st.idioma_sistema + ".");
    } else {
      lang_desc = ru ? "Принудительно задаёт язык игры при запуске (зависит от языков на вашем диске)."
                     : "Forces the game language at startup (subject to languages present on your disc).";
    }
    f.push_back({
        ru ? "Язык игры" : "Game Language",
        NombreIdiomaUi(a.language, ru),
        lang_desc,
        false, false});
    f.push_back({
        ru ? "Обновление" : "Check for Updates",
        "",
        ru ? ("Проверка и установка обновлений с GitHub (" + st.upd_repo + "). Сохранения и fc4.toml не затрагиваются.")
           : ("Check & install updates from GitHub (" + st.upd_repo + "). Saves and fc4.toml are never modified."),
        true, false});
    f.push_back({
        ru ? "Копия сохранений на SD" : "Backup Saves to SD",
        "",
        ru ? "Копирует сохранения из /switch/fc4-nx/fc4/ в /switch/fc4-nx/backups/saves-<дата>/ с проверкой свободного места."
           : "Copies saves from /switch/fc4-nx/fc4/ to /switch/fc4-nx/backups/saves-<date>/ with free-space check.",
        true, false});
    f.push_back({
        ru ? "Очистка кеша шейдеров" : "Clear Shader Cache",
        "",
        ru ? "Удаляет только пересобираемый кеш cache/nfsmw_dksh.bin. Прекомпилированная библиотека fc4dk_shaders.dslib сохраняется."
           : "Deletes only rebuildable cache/nfsmw_dksh.bin. The precompiled fc4dk_shaders.dslib library is preserved.",
        true, false});
    std::string rb_desc;
    if (st.tiene_respaldo_nro) {
      char mb_buf[32];
      std::snprintf(mb_buf, sizeof(mb_buf), "%.1f", static_cast<double>(st.respaldo_nro_bytes) / (1024.0 * 1024.0));
      rb_desc = ru ? ("Восстановит предыдущую сборку " + st.respaldo_nro_nombre + " (" + mb_buf + " МБ) и перезапустит приложение.")
                   : ("Restores previous build " + st.respaldo_nro_nombre + " (" + mb_buf + " MB) and restarts the app.");
    } else {
      rb_desc = ru ? "Резервная копия NRO не найдена. Откат станет доступен после первого обновления или создания копии."
                   : "No backup NRO found. Rollback becomes available after an update or backup copy exists.";
    }
    f.push_back({
        ru ? "Откат версии NRO" : "Rollback NRO",
        st.tiene_respaldo_nro ? "" : (ru ? "Нет копии" : "Unavailable"),
        rb_desc,
        true, !st.tiene_respaldo_nro});
  } else {
    f.push_back({
        ru ? "Счётчик FPS" : "FPS Counter",
        a.fps_overlay ? (ru ? "Вкл" : "On") : (ru ? "Выкл" : "Off"),
        ru ? "Лёгкий встроенный счётчик FPS и времени кадра в левом верхнем углу. Не нагружает процессор и не использует ImGui."
           : "Lightweight built-in FPS and frame-time overlay in the top-left corner. Zero ImGui overhead.",
        false, false});
    f.push_back({
        ru ? "Телеметрия (CSV)" : "Telemetry (CSV)",
        a.telemetry_csv ? (ru ? "Локально" : "Local") : (ru ? "Выкл" : "Off"),
        ru ? "Записывает локальный журнал FPS и времени кадров на SD-карту для анализа производительности."
           : "Writes a local FPS and frametime CSV log to the SD card for performance analysis.",
        false, false});
    const char* log_val = (a.log_mode == 0) ? (ru ? "Выкл" : "Off")
                          : (a.log_mode == 1 ? (ru ? "Ошибки" : "Errors")
                                             : (ru ? "Подробно (1 запуск)" : "Verbose (1 launch)"));
    f.push_back({
        ru ? "Журнал событий" : "Event Log",
        log_val,
        ru ? "\"Ошибки\" — рекомендуемый режим без потерь FPS. \"Подробно\" включает расширенный лог на один запуск и сам сбрасывается."
           : "'Errors' is recommended with zero FPS cost. 'Verbose' enables detailed logging for one launch and auto-resets.",
        false, false});
    f.push_back({
        ru ? "Отчёты о сбоях" : "Crash Reports",
        a.crash_reports ? (ru ? "Вкл" : "On") : (ru ? "Выкл" : "Off"),
        ru ? "Записывает диагностический отчёт rex_crash.log при критическом сбое для анализа причины вылета."
           : "Writes a diagnostic rex_crash.log on fatal errors to help identify crash causes.",
        false, false});
    f.push_back({
        ru ? "Папка отчётов" : "Reports Folder",
        "",
        ru ? "Нажмите A чтобы проверить папку /switch/fc4-nx/logs/rex/ и увидеть количество и дату последних отчётов."
           : "Press A to inspect /switch/fc4-nx/logs/rex/ and see the count and latest report filename.",
        true, false});
  }
  return f;
}

// Crisp minimalist geometric icon inside each category tile.
void DibujarIconoTile(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                      SeccionMenu s, int cx, int cy, float k,
                      uint8_t r, uint8_t g, uint8_t b, float a) {
  const int u = std::max(1, static_cast<int>(std::lround(k)));
  if (s == SeccionMenu::kGrafica) {
    // Stylized monitor / display frame + inner diamond
    BordeRect(rgba, ancho, alto, cx - 22 * u, cy - 15 * u, 44 * u, 28 * u, 2 * u, r, g, b, a);
    RellenarRect(rgba, ancho, alto, cx - 8 * u, cy + 15 * u, 16 * u, 3 * u, r, g, b, a);
    BordeRombo(rgba, ancho, alto, static_cast<float>(cx), static_cast<float>(cy - 1 * u), 7.5f * k, 2.0f * k, r, g, b, a);
  } else if (s == SeccionMenu::kControl) {
    // Stylized gamepad silhouette
    BordeRect(rgba, ancho, alto, cx - 22 * u, cy - 12 * u, 44 * u, 24 * u, 2 * u, r, g, b, a);
    RellenarRect(rgba, ancho, alto, cx - 15 * u, cy - 1 * u, 10 * u, 2 * u, r, g, b, a);
    RellenarRect(rgba, ancho, alto, cx - 11 * u, cy - 5 * u, 2 * u, 10 * u, r, g, b, a);
    RellenarCirculo(rgba, ancho, alto, cx + 10.0f * k, cy - 3.5f * k, 2.5f * k, r, g, b, a);
    RellenarCirculo(rgba, ancho, alto, cx + 15.0f * k, cy + 2.0f * k, 2.5f * k, r, g, b, a);
  } else if (s == SeccionMenu::kServicio) {
    // Stylized shield / diamond gear
    BordeRombo(rgba, ancho, alto, static_cast<float>(cx), static_cast<float>(cy), 18.0f * k, 2.5f * k, r, g, b, a);
    RellenarRombo(rgba, ancho, alto, static_cast<float>(cx), static_cast<float>(cy), 6.5f * k, r, g, b, a);
  } else {
    // Stylized diagnostic pulse / bars
    RellenarRect(rgba, ancho, alto, cx - 16 * u, cy + 4 * u, 6 * u, 12 * u, r, g, b, a);
    RellenarRect(rgba, ancho, alto, cx - 5 * u, cy - 4 * u, 6 * u, 20 * u, r, g, b, a);
    RellenarRect(rgba, ancho, alto, cx + 6 * u, cy - 12 * u, 6 * u, 28 * u, r, g, b, a);
    RellenarRect(rgba, ancho, alto, cx + 17 * u, cy - 2 * u, 6 * u, 18 * u, r, g, b, a);
  }
}

// Far Cry 4 loading-screen style angular Kyrat progress bar.
void DibujarBarraProgresoFc4(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                             int x, int y, int w, int h,
                             float progreso, float anim_fase, bool indeterminado) {
  const float k = static_cast<float>(alto) / 720.0f;
  // Dark translucent track with crisp angular white/gold frame
  RellenarRect(rgba, ancho, alto, x, y, w, h, 8, 6, 14, 0.85f);
  BordeRect(rgba, ancho, alto, x, y, w, h, std::max(1, static_cast<int>(std::lround(1.5f * k))),
            255, 255, 255, 0.38f);

  const int pad = std::max(2, static_cast<int>(std::lround(3.0f * k)));
  const int iw = w - 2 * pad;
  const int ih = h - 2 * pad;
  if (iw > 0 && ih > 0) {
    if (indeterminado) {
      const int seg_w = std::max(24, iw / 4);
      const float travel = static_cast<float>(iw - seg_w);
      const float ping = 0.5f - 0.5f * std::cos(anim_fase * 6.2831853f);
      const int sx = x + pad + static_cast<int>(std::lround(travel * ping));
      RellenarRect(rgba, ancho, alto, sx, y + pad, seg_w, ih, 255, 220, 54, 0.92f);
    } else {
      const int fw = static_cast<int>(std::lround(static_cast<float>(iw) * Clamp01(progreso)));
      for (int px = 0; px < fw; ++px) {
        const float t = static_cast<float>(px) / std::max(1.0f, static_cast<float>(iw));
        const uint8_t cr = 255;
        const uint8_t cg = static_cast<uint8_t>(220.0f - 58.0f * t);
        const uint8_t cb = static_cast<uint8_t>(54.0f - 20.0f * t);
        RellenarRect(rgba, ancho, alto, x + pad + px, y + pad, 1, ih, cr, cg, cb, 0.96f);
      }
    }
    // Subtle Kyrat geometric segment ticks across the bar
    for (int i = 1; i < 10; ++i) {
      const int tx = x + pad + (iw * i) / 10;
      RellenarRect(rgba, ancho, alto, tx, y + pad, 1, ih, 8, 6, 14, 0.45f);
    }
  }

  // Angular Kyrat diamond end-caps (left & right)
  const float cy = static_cast<float>(y) + static_cast<float>(h) * 0.5f;
  const float dr = static_cast<float>(h) * 0.58f;
  RellenarRombo(rgba, ancho, alto, static_cast<float>(x), cy, dr, 255, 220, 54, 0.95f);
  RellenarRombo(rgba, ancho, alto, static_cast<float>(x + w), cy, dr,
                (!indeterminado && progreso >= 0.99f) ? 255 : 220,
                (!indeterminado && progreso >= 0.99f) ? 220 : 220,
                (!indeterminado && progreso >= 0.99f) ? 54 : 230,
                (!indeterminado && progreso >= 0.99f) ? 0.95f : 0.45f);
}

void DibujarBotonInsignia(uint8_t* rgba, uint32_t ancho, uint32_t alto, const stbtt_fontinfo& font,
                          float x, float cy, float k, const char* letra, const char* etiqueta) {
  const float rad = 11.0f * k;
  RellenarCirculo(rgba, ancho, alto, x + rad, cy, rad, 255, 220, 54, 0.95f);
  DibujarTextoAlineado(rgba, ancho, alto, font, letra, 16.0f * k, 0.0f,
                       x + rad, cy + 5.5f * k, AlineacionTexto::kCentro, 16, 12, 20, 1.0f, false);
  DibujarTextoAlineado(rgba, ancho, alto, font, etiqueta, 18.0f * k, 0.5f * k,
                       x + rad * 2.0f + 8.0f * k, cy + 6.0f * k, AlineacionTexto::kIzquierda,
                       235, 238, 244, 0.92f, false);
}

// The "hold Y" button with its ring.
void DibujarBotonY(uint8_t* rgba, uint32_t ancho, uint32_t alto, const stbtt_fontinfo& font, float cx, float cy,
                   float k, float progreso, float tiempo, bool presionado) {
  const float p = Clamp01(progreso);
  // Idle: a slow pulse invites the press. Held: the button grows and trembles while the ring closes.
  const float pulso = presionado ? 0.0f : 0.5f + 0.5f * std::sin(tiempo * 3.6f);
  const float tiembla = p * p * 1.6f * k;
  cx += std::sin(tiempo * 61.0f) * tiembla;
  cy += std::cos(tiempo * 53.0f) * tiembla;
  const float rad = (17.0f + 1.0f * pulso + 4.0f * p) * k;
  const float anillo = rad + 8.0f * k;
  const float grosor = (3.0f + 2.0f * p) * k;
  RellenarCirculo(rgba, ancho, alto, cx, cy, anillo + 5.0f * k, 8, 5, 14, 0.55f);
  BordeCirculo(rgba, ancho, alto, cx, cy, anillo, 2.0f * k, 255, 255, 255, 0.22f + 0.16f * pulso);
  if (p > 0.0f) {
    const int x0 = std::max(0, static_cast<int>(cx - anillo - grosor)), x1 = std::min(static_cast<int>(ancho) - 1, static_cast<int>(cx + anillo + grosor + 1.0f));
    const int y0 = std::max(0, static_cast<int>(cy - anillo - grosor)), y1 = std::min(static_cast<int>(alto) - 1, static_cast<int>(cy + anillo + grosor + 1.0f));
    for (int y = y0; y <= y1; ++y) {
      for (int x = x0; x <= x1; ++x) {
        const float dx = static_cast<float>(x) + 0.5f - cx, dy = static_cast<float>(y) + 0.5f - cy;
        const float cob = Clamp01(grosor * 0.5f + 0.7f - std::fabs(std::sqrt(dx * dx + dy * dy) - anillo));
        if (cob <= 0.0f) continue;
        float giro = std::atan2(dx, -dy) * (1.0f / 6.28318f);  // 0 at the top, clockwise
        if (giro < 0.0f) giro += 1.0f;
        if (giro > p) continue;
        // The ring goes from the blue of the title screen to its red.
        const ColorPolvo a = {52.0f, 120.0f, 255.0f}, b = {255.0f, 74.0f, 40.0f};
        const float m = giro;
        MezclarPixel(rgba + (size_t(y) * ancho + size_t(x)) * 4, a.r + (b.r - a.r) * m, a.g + (b.g - a.g) * m,
                     a.b + (b.b - a.b) * m, cob);
      }
    }
  }
  RellenarCirculo(rgba, ancho, alto, cx, cy, rad, 255, static_cast<uint8_t>(220 + 30 * p), static_cast<uint8_t>(54 + 150 * p), 0.98f);
  DibujarTextoAlineado(rgba, ancho, alto, font, "Y", rad * 1.45f, 0.0f, cx, cy + rad * 0.48f, AlineacionTexto::kCentro,
                       16, 12, 20, 1.0f, false);
}

// Draws the interface alone over a transparent layer (defined below).
void RasterizarInterfazFc4(uint8_t* rgba, uint32_t ancho, uint32_t alto, const EstadoMenuRender& st,
                           const stbtt_fontinfo& font);

std::string TextoAvisoActualizacion(const EstadoMenuRender& st) {
  return st.ruso ? ("ДОСТУПНО ОБНОВЛЕНИЕ v" + st.upd_version_nueva + "  -  УДЕРЖИВАЙТЕ Y")
                 : ("UPDATE v" + st.upd_version_nueva + " AVAILABLE  -  HOLD Y");
}
float AnchoAvisoActualizacion(const stbtt_fontinfo& font, const EstadoMenuRender& st, float k) {
  return std::max(460.0f * k, MedirTextoAncho(font, TextoAvisoActualizacion(st).c_str(), 23.0f * k, 1.0f * k) + 64.0f * k);
}

const char* TextoPistaY(bool ru) { return ru ? "УДЕРЖИВАЙТЕ  -  МЕНЮ НАСТРОЕК" : "HOLD  -  SETTINGS MENU"; }

}  // namespace

void LiberarCacheFondoPantallaCarga() {
  ElCachePolvo() = CachePolvo{};
  auto& c = ElCacheFondo();
  c.w = c.h = 0;
  c.rgba.clear();
  c.rgba.shrink_to_fit();
}

void RenderizarPantallaCarga(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                             const ConfigPantallaCarga& cfg) {
  EstadoMenuRender st;
  st.ruso = cfg.ruso;
  st.version_actual = cfg.version ? cfg.version : "1.0";
  st.modo = ModoPantalla::kInicio;
  RenderizarMenuFc4(rgba, ancho, alto, st);
}

void PrecalentarMenuFc4(uint32_t ancho, uint32_t alto, const EstadoMenuRender& estado) {
  stbtt_fontinfo font{};
  if (!ancho || !alto || !stbtt_InitFont(&font, kPtSansNarrowBoldTtf, stbtt_GetFontOffsetForIndex(kPtSansNarrowBoldTtf, 0))) {
    return;
  }
  std::vector<uint8_t> capa(static_cast<size_t>(ancho) * alto * 4);
  EstadoMenuRender st = estado;
  st.modo = ModoPantalla::kMenu;
  st.anim_panel = 1.0f;
  for (const SeccionMenu s : {SeccionMenu::kGrafica, SeccionMenu::kControl, SeccionMenu::kServicio, SeccionMenu::kDiagnostico}) {
    st.seccion = s;
    RasterizarInterfazFc4(capa.data(), ancho, alto, st, font);
  }
}

void RenderizarMenuFc4(uint8_t* rgba, uint32_t ancho, uint32_t alto,
                       const EstadoMenuRender& st) {
  if (!rgba || !ancho || !alto) return;

  stbtt_fontinfo font{};
  if (!stbtt_InitFont(&font, kPtSansNarrowBoldTtf,
                      stbtt_GetFontOffsetForIndex(kPtSansNarrowBoldTtf, 0))) {
    return;
  }

  // Background (kept) + powder (redrawn) + interface (kept while ui_version does not change).
  CachePolvo& polvo = ElCachePolvo();
  const size_t bytes = static_cast<size_t>(ancho) * alto * 4;
  if (polvo.interfaz.size() != bytes || polvo.interfaz_w != ancho || polvo.interfaz_h != alto ||
      st.ui_version == 0 || polvo.interfaz_version != st.ui_version) {
    polvo.interfaz.resize(bytes);
    for (size_t i = 0; i < bytes; i += 4) {
      polvo.interfaz[i] = polvo.interfaz[i + 1] = polvo.interfaz[i + 2] = 0;
      polvo.interfaz[i + 3] = 255;
    }
    RasterizarInterfazFc4(polvo.interfaz.data(), ancho, alto, st, font);
    polvo.interfaz_w = ancho;
    polvo.interfaz_h = alto;
    polvo.interfaz_version = st.ui_version;
  }
  CacheFondo& fondo = ElCacheFondo();
  if (fondo.w != ancho || fondo.h != alto || fondo.rgba.size() != bytes) {
    fondo.w = ancho;
    fondo.h = alto;
    fondo.rgba.resize(bytes);
    GenerarFondoBase(fondo.rgba.data(), ancho, alto);
  }
  PrepararFormasPolvo(polvo);
  const uint32_t nw = (ancho + kPolvoReduccion - 1) / kPolvoReduccion + 1;
  const uint32_t nh = (alto + kPolvoReduccion - 1) / kPolvoReduccion + 1;
  polvo.nubes.resize(static_cast<size_t>(nw) * nh * 4);
  PrepararRuido(polvo);
  if (polvo.grano.empty()) {
    polvo.grano.resize(8192);
    for (uint32_t i = 0; i < 8192; ++i) polvo.grano[i] = static_cast<uint16_t>(222U + (Revolver(i + 77U) >> 26));
  }
  // The menus are black behind the powder. When Y completes on the title screen its light goes out while the first
  // throw crosses it.
  const bool lanzado = st.polvo_t0 >= 0.0f;
  float luz = 1.0f;
  if (st.modo != ModoPantalla::kInicio) luz = 0.0f;
  else if (lanzado) luz = 1.0f - SmoothStep(0.10f, 0.70f, st.anim_tiempo - st.polvo_t0);
  PorTiras(nh, [&](uint32_t ya, uint32_t yb) {
    if (lanzado) DibujarNubesPolvo(polvo, nw, nh, ya, yb, st);
    else DibujarHumo(polvo, nw, ya, yb, st.anim_tiempo);
  });
  const uint8_t* interfaz = polvo.interfaz.data();
  if (st.salida >= 0.0f && lanzado) {
    // The throw takes the interface with it: a soft, ragged front runs from the top left to the bottom right.
    polvo.interfaz_salida.resize(bytes);
    const float frente = -0.16f + 1.36f * AvanceLanzamiento(st.salida * kRitmoSalida * 0.92f);
    PorTiras(alto, [&](uint32_t ya, uint32_t yb) {
      const int paso = static_cast<int>(65536.0f * 0.5f / static_cast<float>(ancho));
      for (uint32_t y = ya; y < yb; ++y) {
        const uint8_t* s = interfaz + size_t(y) * ancho * 4;
        uint8_t* d = polvo.interfaz_salida.data() + size_t(y) * ancho * 4;
        int p = static_cast<int>((0.5f * static_cast<float>(y) / static_cast<float>(alto) - frente) * 65536.0f);
        for (uint32_t x = 0; x < ancho; ++x, p += paso, s += 4, d += 4) {
          const int raido = LeerRuido(polvo.ruido.data(), x * 90U, y * 90U) * 52;  // 0..13260: up to a fifth of the way
          const int m = std::clamp((p + raido) >> 4, 0, 256);
          d[0] = static_cast<uint8_t>((s[0] * m) >> 8);
          d[1] = static_cast<uint8_t>((s[1] * m) >> 8);
          d[2] = static_cast<uint8_t>((s[2] * m) >> 8);
          d[3] = static_cast<uint8_t>(255 - (((255 - s[3]) * m) >> 8));
        }
      }
    });
    interfaz = polvo.interfaz_salida.data();
  }
  PorTiras(alto, [&](uint32_t ya, uint32_t yb) {
    ComponerPantalla(rgba, ancho, alto, fondo.rgba.data(), polvo, interfaz, nw, nh, static_cast<uint32_t>(luz * 256.0f), ya, yb);
  });
  const Lienzo lienzo = {rgba, ancho, alto, interfaz};
  if (luz > 0.0f) DibujarPetalos(lienzo, st.anim_tiempo, luz);
  if (lanzado) DibujarMigas(lienzo, st);

  if (st.modo == ModoPantalla::kInicio) {
    const float k = static_cast<float>(alto) / 720.0f;
    const float cx = static_cast<float>(ancho) * 0.5f;
    if (st.upd_estado == EstadoActualizacion::kDisponible && !st.upd_version_nueva.empty()) {
      // The update banner has its own frame: it fills from left to right instead.
      const float bw = AnchoAvisoActualizacion(font, st, k);
      RellenarRect(rgba, ancho, alto, static_cast<int>(cx - bw * 0.5f), static_cast<int>(static_cast<float>(alto) * 0.525f),
                   static_cast<int>(bw * Clamp01(st.y_progreso)), static_cast<int>(46.0f * k), 255, 170, 30, 0.42f);
    } else {
      const float tw = MedirTextoAncho(font, TextoPistaY(st.ruso), 22.0f * k, 1.6f * k);
      DibujarBotonY(rgba, ancho, alto, font, cx - tw * 0.5f - 6.0f * k, static_cast<float>(alto) * 0.565f, k,
                    st.y_progreso, st.anim_tiempo, st.y_presionado);
    }
    for (size_t i = 3; i < bytes; i += 4) rgba[i] = 255;
  }
  const uint32_t queda = static_cast<uint32_t>(LuzSalida(st) * 256.0f);
  if (queda < 256U) {
    PorTiras(alto, [&](uint32_t ya, uint32_t yb) {
      for (size_t i = size_t(ya) * ancho * 4; i < size_t(yb) * ancho * 4; ++i) {
        rgba[i] = (i & 3U) == 3U ? uint8_t{255} : static_cast<uint8_t>((rgba[i] * queda) >> 8);
      }
    });
  }
}

namespace {

void RasterizarInterfazFc4(uint8_t* rgba, uint32_t ancho, uint32_t alto, const EstadoMenuRender& st,
                           const stbtt_fontinfo& font) {
  const float k = static_cast<float>(alto) / 720.0f;
  const bool ru = st.ruso;

  // ---- Screen 1: Startup splash ----
  if (st.modo == ModoPantalla::kInicio) {
    const char* titulo = ru ? "ЗАПУСК" : "STARTING";
    const float title_px = static_cast<float>(alto) * 0.098f;
    DibujarTextoAlineado(rgba, ancho, alto, font, titulo, title_px, title_px * 0.30f,
                         static_cast<float>(ancho) * 0.5f, static_cast<float>(alto) * 0.445f,
                         AlineacionTexto::kCentro, 245, 246, 250, 0.98f, true);

    if (st.upd_estado == EstadoActualizacion::kDisponible && !st.upd_version_nueva.empty()) {
      // Prominent Kyrat gold notification banner with smooth ease-out fade & slight upward glide
      const float ba = EaseOutCubic(st.anim_banner);
      const float slide_y = (1.0f - ba) * 10.0f * k;
      const std::string banner = TextoAvisoActualizacion(st);
      const float bw = AnchoAvisoActualizacion(font, st, k);
      const int bx = static_cast<int>(std::lround((static_cast<float>(ancho) - bw) * 0.5f));
      const int by = static_cast<int>(std::lround(static_cast<float>(alto) * 0.525f + slide_y));
      const int bh = static_cast<int>(std::lround(46.0f * k));
      RellenarRect(rgba, ancho, alto, bx, by, static_cast<int>(std::lround(bw)), bh, 20, 14, 6, 0.84f * ba);
      RellenarRect(rgba, ancho, alto, bx, by, static_cast<int>(std::lround(bw)), bh, 255, 220, 54,
                   (st.y_presionado ? 0.28f : 0.16f) * ba);
      BordeRect(rgba, ancho, alto, bx, by, static_cast<int>(std::lround(bw)), bh,
                std::max(2, static_cast<int>(std::lround(2.0f * k))), 255, 220, 54, 0.98f * ba);
      RellenarRombo(rgba, ancho, alto, static_cast<float>(bx), static_cast<float>(by) + static_cast<float>(bh) * 0.5f,
                    7.0f * k, 255, 220, 54, 0.98f * ba);
      RellenarRombo(rgba, ancho, alto, static_cast<float>(bx) + bw, static_cast<float>(by) + static_cast<float>(bh) * 0.5f,
                    7.0f * k, 255, 220, 54, 0.98f * ba);
      DibujarTextoAlineado(rgba, ancho, alto, font, banner.c_str(), 23.0f * k, 1.0f * k,
                           static_cast<float>(ancho) * 0.5f, static_cast<float>(by) + 31.0f * k,
                           AlineacionTexto::kCentro, 255, 220, 54, 1.0f * ba, true);
    } else {
      // Subtle yellow hint for holding Y
      const float hint_op = st.y_presionado ? 1.0f : 0.85f;
      DibujarTextoAlineado(rgba, ancho, alto, font, TextoPistaY(ru), 22.0f * k, 1.6f * k,
                           static_cast<float>(ancho) * 0.5f + 36.0f * k, static_cast<float>(alto) * 0.565f + 7.5f * k,
                           AlineacionTexto::kCentro, 255, st.y_presionado ? 246 : 220, st.y_presionado ? 214 : 54,
                           hint_op, true);
    }

    if (!st.version_actual.empty()) {
      const float ver_px = static_cast<float>(alto) * 0.030f;
      DibujarTextoAlineado(rgba, ancho, alto, font, st.version_actual.c_str(), ver_px, ver_px * 0.04f,
                           static_cast<float>(ancho) * (1.0f - 0.062f),
                           static_cast<float>(alto) * (1.0f - 0.068f),
                           AlineacionTexto::kDerecha, 215, 218, 224, 0.80f, false);
    }
    return;
  }

  // ---- Screen 2+: Expanded 4-section menu on the exact same atmospheric background ----
  const int mid_x = static_cast<int>(ancho / 2);

  // Right panel translucent dark veil + crisp vertical divider
  RellenarRect(rgba, ancho, alto, mid_x, 0, static_cast<int>(ancho) - mid_x, static_cast<int>(alto), 6, 4, 10, 0.62f);
  RellenarRect(rgba, ancho, alto, mid_x, 0, std::max(1, static_cast<int>(std::lround(1.5f * k))),
               static_cast<int>(alto), 255, 255, 255, 0.22f);

  // Left half header
  const float lx0 = 48.0f * k;
  DibujarTextoAlineado(rgba, ancho, alto, font, "FAR CRY 4", 44.0f * k, 5.0f * k,
                       lx0, 82.0f * k, AlineacionTexto::kIzquierda, 248, 249, 252, 0.98f, true);
  const std::string sub_hdr = (ru ? "НАСТРОЙКИ ЗАПУСКА  |  v" : "STARTUP MENU  |  v") + st.version_actual;
  DibujarTextoAlineado(rgba, ancho, alto, font, sub_hdr.c_str(), 19.0f * k, 1.8f * k,
                       lx0, 112.0f * k, AlineacionTexto::kIzquierda, 255, 220, 54, 0.88f, false);

  // Left half: 4 category tiles (2x2 grid)
  const bool dim_tiles = st.foco_panel || (st.modo != ModoPantalla::kMenu);
  const char* tile_titles[4] = {
      ru ? "ГРАФИКА" : "GRAPHICS",
      ru ? "УПРАВЛЕНИЕ" : "CONTROLS",
      ru ? "СЕРВИС" : "SERVICE",
      ru ? "ДИАГНОСТИКА" : "DIAGNOSTICS",
  };
  const std::string tile_subs[4] = {
      (st.ajustes.fsr1 ? "FSR / " : "") + NombreEscala(st.modo_docked ? st.ajustes.scale_docked : st.ajustes.scale_handheld),
      st.ajustes.gyro_mode == 0 ? (st.ajustes.xbox_layout ? "Xbox" : "Nintendo")
                                : (ru ? "Гироскоп вкл." : "Gyro active"),
      NombreIdiomaUi(st.ajustes.language, ru),
      st.ajustes.fps_overlay ? "FPS: On" : (ru ? "Лог и отчёты" : "Logs & reports"),
  };

  const int tile_w = static_cast<int>(std::lround(256.0f * k));
  const int tile_h = static_cast<int>(std::lround(176.0f * k));
  const int tile_gap = static_cast<int>(std::lround(22.0f * k));
  const int grid_x = static_cast<int>(std::lround(48.0f * k));
  const int grid_y = static_cast<int>(std::lround(166.0f * k));

  for (int i = 0; i < 4; ++i) {
    const int col = i % 2;
    const int row = i / 2;
    const int tx = grid_x + col * (tile_w + tile_gap);
    const int ty = grid_y + row * (tile_h + tile_gap);
    const bool sel = (static_cast<int>(st.seccion) == i);

    const float bg_a = dim_tiles ? (sel ? 0.44f : 0.25f) : (sel ? 0.62f : 0.36f);
    RellenarRect(rgba, ancho, alto, tx, ty, tile_w, tile_h, 10, 8, 16, bg_a);
    if (sel) {
      RellenarRect(rgba, ancho, alto, tx, ty, tile_w, tile_h, 255, 220, 54, dim_tiles ? 0.06f : 0.13f);
      BordeRect(rgba, ancho, alto, tx, ty, tile_w, tile_h,
                std::max(2, static_cast<int>(std::lround((dim_tiles ? 2.0f : 3.0f) * k))),
                255, 220, 54, dim_tiles ? 0.60f : 0.98f);
    } else {
      BordeRect(rgba, ancho, alto, tx, ty, tile_w, tile_h, std::max(1, static_cast<int>(std::lround(1.0f * k))),
                255, 255, 255, dim_tiles ? 0.12f : 0.24f);
    }

    const float fg_a = dim_tiles ? (sel ? 0.72f : 0.35f) : (sel ? 1.0f : 0.85f);
    const uint8_t tr = sel ? 255 : 240;
    const uint8_t tg = sel ? 220 : 242;
    const uint8_t tb = sel ? 54 : 248;

    DibujarIconoTile(rgba, ancho, alto, static_cast<SeccionMenu>(i),
                     tx + tile_w / 2, ty + static_cast<int>(std::lround(66.0f * k)), k, tr, tg, tb, fg_a);
    DibujarTextoAlineado(rgba, ancho, alto, font, tile_titles[i], 26.0f * k, 2.0f * k,
                         static_cast<float>(tx + tile_w / 2), static_cast<float>(ty) + 124.0f * k,
                         AlineacionTexto::kCentro, tr, tg, tb, fg_a, !dim_tiles);
    DibujarTextoAlineado(rgba, ancho, alto, font, tile_subs[i].c_str(), 17.0f * k, 0.5f * k,
                         static_cast<float>(tx + tile_w / 2), static_cast<float>(ty) + 150.0f * k,
                         AlineacionTexto::kCentro, 210, 214, 222, fg_a * 0.75f, false);
  }

  // Left-bottom status badge (unsaved indicator + dock mode)
  const std::string mode_lbl = st.modo_docked ? (ru ? "Режим: Док (ТВ)" : "Mode: Docked (TV)")
                                              : (ru ? "Режим: Портатив" : "Mode: Handheld");
  DibujarTextoAlineado(rgba, ancho, alto, font, mode_lbl.c_str(), 18.0f * k, 0.5f * k,
                       lx0, 668.0f * k, AlineacionTexto::kIzquierda, 210, 214, 224, 0.72f, false);
  if (st.hay_cambios) {
    RellenarRombo(rgba, ancho, alto, lx0 + 5.0f * k, 630.0f * k, 4.5f * k, 255, 220, 54, 0.96f);
    const char* chg = ru ? "Есть несохранённые изменения" : "Unsaved changes";
    DibujarTextoAlineado(rgba, ancho, alto, font, chg, 18.0f * k, 0.5f * k,
                         lx0 + 16.0f * k, 636.0f * k, AlineacionTexto::kIzquierda, 255, 220, 54, 0.95f, false);
  }

  // ---- Right panel ----
  const float pa = (st.modo == ModoPantalla::kModalSalida || st.modo == ModoPantalla::kModalConfirmar)
                       ? 1.0f
                       : EaseOutCubic(st.anim_panel);
  const int slide_rx = static_cast<int>(std::lround((1.0f - pa) * 14.0f * k));
  const int rx = mid_x + static_cast<int>(std::lround(40.0f * k)) + slide_rx;
  const int rw = static_cast<int>(ancho) - (mid_x + static_cast<int>(std::lround(40.0f * k))) - static_cast<int>(std::lround(44.0f * k));

  const char* sec_headers[4] = {
      ru ? "ГРАФИКА И ПРОИЗВОДИТЕЛЬНОСТЬ" : "GRAPHICS & PERFORMANCE",
      ru ? "УПРАВЛЕНИЕ И ГИРОСКОП" : "CONTROLS & GYRO",
      ru ? "СЕРВИС И ВОССТАНОВЛЕНИЕ" : "SERVICE & RECOVERY",
      ru ? "ДИАГНОСТИКА И ОТЧЁТЫ" : "DIAGNOSTICS & REPORTS",
  };
  const char* hdr_txt = sec_headers[static_cast<int>(st.seccion)];
  if (st.modo == ModoPantalla::kZonaMuerta) hdr_txt = ru ? "МЁРТВАЯ ЗОНА СТИКОВ" : "STICK DEADZONE CALIBRATION";
  else if (st.modo == ModoPantalla::kActualizacion) hdr_txt = ru ? "ОБНОВЛЕНИЕ С GITHUB" : "GITHUB UPDATE";

  // Yellow section title bar (y = 24..72)
  const int title_y = static_cast<int>(std::lround(24.0f * k));
  const int title_h = static_cast<int>(std::lround(46.0f * k));
  RellenarRect(rgba, ancho, alto, rx, title_y, rw, title_h, 255, 220, 54, 0.96f * pa);
  DibujarTextoAlineado(rgba, ancho, alto, font, hdr_txt, 25.0f * k, 1.5f * k,
                       static_cast<float>(rx) + 16.0f * k, static_cast<float>(title_y) + 32.0f * k,
                       AlineacionTexto::kIzquierda, 14, 10, 18, 1.0f * pa, false);

  if (st.modo == ModoPantalla::kZonaMuerta) {
    // Deadzone sub-panel with 2 rows + live circular stick indicators
    const int box_y = static_cast<int>(std::lround(92.0f * k));
    const int box_h = static_cast<int>(std::lround(92.0f * k));
    RellenarRect(rgba, ancho, alto, rx, box_y, rw, box_h, 0, 0, 0, 0.38f);
    BordeRect(rgba, ancho, alto, rx, box_y, rw, box_h, 1, 255, 255, 255, 0.22f);
    const std::string dz_help = ru ? "Отклоняйте стики чтобы проверить дрейф. Жёлтый круг — текущая мёртвая зона; точка загорается жёлтым, когда ввод передаётся в игру."
                                   : "Move sticks to check for drift. The yellow ring shows the deadzone; the dot lights up yellow once input reaches the game.";
    DibujarTextoEnvuelto(rgba, ancho, alto, font, dz_help, 19.0f * k, static_cast<float>(rw) - 28.0f * k,
                         static_cast<float>(rx) + 14.0f * k, static_cast<float>(box_y) + 28.0f * k, 24.0f * k,
                         226, 230, 238, 0.90f);

    const char* dz_lbls[2] = {ru ? "Левый стик" : "Left Stick", ru ? "Правый стик" : "Right Stick"};
    const int32_t dz_vals[2] = {st.ajustes.deadzone_left, st.ajustes.deadzone_right};
    for (int i = 0; i < 2; ++i) {
      const int ry = static_cast<int>(std::lround((208.0f + i * 48.0f) * k));
      const int rh = static_cast<int>(std::lround(40.0f * k));
      const bool sel = (st.sub_fila == i);
      if (sel) {
        RellenarRect(rgba, ancho, alto, rx, ry, rw, rh, 255, 220, 54, 0.14f);
        BordeRect(rgba, ancho, alto, rx, ry, rw, rh, std::max(2, static_cast<int>(std::lround(2.0f * k))), 255, 220, 54, 0.98f);
      } else {
        RellenarRect(rgba, ancho, alto, rx, ry, rw, rh, 255, 255, 255, 0.04f);
      }
      const uint8_t cr = sel ? 255 : 240, cg = sel ? 220 : 242, cb = sel ? 54 : 248;
      DibujarTextoAlineado(rgba, ancho, alto, font, dz_lbls[i], 22.0f * k, 0.5f * k,
                           static_cast<float>(rx) + 16.0f * k, static_cast<float>(ry) + 27.0f * k,
                           AlineacionTexto::kIzquierda, cr, cg, cb, 0.96f, false);
      const std::string vs = "< " + std::to_string(dz_vals[i]) + "% >";
      DibujarTextoAlineado(rgba, ancho, alto, font, vs.c_str(), 22.0f * k, 0.5f * k,
                           static_cast<float>(rx + rw) - 16.0f * k, static_cast<float>(ry) + 27.0f * k,
                           AlineacionTexto::kDerecha, cr, cg, cb, 0.96f, false);
    }

    // Two live stick deflection circles
    const float rad = 92.0f * k;
    const float cy = 468.0f * k;
    const float cxs[2] = {static_cast<float>(rx) + static_cast<float>(rw) * 0.27f,
                          static_cast<float>(rx) + static_cast<float>(rw) * 0.73f};
    const float sx[2] = {st.stick_lx, st.stick_rx};
    const float sy[2] = {st.stick_ly, st.stick_ry};

    for (int i = 0; i < 2; ++i) {
      RellenarCirculo(rgba, ancho, alto, cxs[i], cy, rad, 8, 6, 14, 0.65f);
      BordeCirculo(rgba, ancho, alto, cxs[i], cy, rad, 2.0f * k, 255, 255, 255, 0.32f);
      // Crosshair
      RellenarRect(rgba, ancho, alto, static_cast<int>(cxs[i] - rad), static_cast<int>(cy),
                   static_cast<int>(rad * 2.0f), 1, 255, 255, 255, 0.14f);
      RellenarRect(rgba, ancho, alto, static_cast<int>(cxs[i]), static_cast<int>(cy - rad),
                   1, static_cast<int>(rad * 2.0f), 255, 255, 255, 0.14f);
      // Deadzone circle
      const float dz_r = rad * (static_cast<float>(dz_vals[i]) / 100.0f);
      if (dz_r > 1.0f) {
        RellenarCirculo(rgba, ancho, alto, cxs[i], cy, dz_r, 255, 220, 54, 0.14f);
        BordeCirculo(rgba, ancho, alto, cxs[i], cy, dz_r, 1.8f * k, 255, 220, 54, 0.80f);
      }
      // Live stick dot
      const float mag = std::sqrt(sx[i] * sx[i] + sy[i] * sy[i]);
      const bool active = mag > (static_cast<float>(dz_vals[i]) / 100.0f);
      const float px = cxs[i] + std::clamp(sx[i], -1.0f, 1.0f) * rad;
      const float py = cy - std::clamp(sy[i], -1.0f, 1.0f) * rad;
      RellenarCirculo(rgba, ancho, alto, px, py, 7.5f * k,
                      active ? 255 : 185, active ? 220 : 190, active ? 54 : 205, 0.98f);
      char pct_buf[32];
      std::snprintf(pct_buf, sizeof(pct_buf), "%s: %.0f%%", dz_lbls[i], std::min(100.0f, mag * 100.0f));
      DibujarTextoAlineado(rgba, ancho, alto, font, pct_buf, 18.0f * k, 0.5f * k,
                           cxs[i], cy + rad + 28.0f * k, AlineacionTexto::kCentro,
                           225, 228, 236, 0.90f, false);
    }

    DibujarBotonInsignia(rgba, ancho, alto, font, static_cast<float>(rx), 664.0f * k, k, "B",
                         ru ? "Готово" : "Done");
  } else if (st.modo == ModoPantalla::kActualizacion) {
    // GitHub Updater sub-panel with Far Cry 4 loading-screen style progress bar
    const int box_y = static_cast<int>(std::lround(104.0f * k));
    const int box_h = static_cast<int>(std::lround(420.0f * k));
    RellenarRect(rgba, ancho, alto, rx, box_y, rw, box_h, 0, 0, 0, 0.42f);
    BordeRect(rgba, ancho, alto, rx, box_y, rw, box_h, 1, 255, 255, 255, 0.24f);

    const float ix = static_cast<float>(rx) + 24.0f * k;
    const float iw = static_cast<float>(rw) - 48.0f * k;

    const std::string repo_line = (ru ? "Репозиторий: github.com/" : "Repository: github.com/") + st.upd_repo;
    const std::string ver_line = (ru ? "Текущая версия: v" : "Current version: v") + st.version_actual;
    DibujarTextoAlineado(rgba, ancho, alto, font, repo_line.c_str(), 20.0f * k, 0.5f * k,
                         ix, static_cast<float>(box_y) + 42.0f * k, AlineacionTexto::kIzquierda,
                         210, 214, 224, 0.85f, false);
    DibujarTextoAlineado(rgba, ancho, alto, font, ver_line.c_str(), 20.0f * k, 0.5f * k,
                         ix, static_cast<float>(box_y) + 72.0f * k, AlineacionTexto::kIzquierda,
                         210, 214, 224, 0.85f, false);

    // Status heading & details
    std::string status_title;
    std::string status_detail;
    uint8_t sr = 255, sg = 220, sb = 54;
    bool show_bar = false;
    bool bar_indet = false;

    switch (st.upd_estado) {
      case EstadoActualizacion::kComprobando:
        status_title = ru ? "ПРОВЕРКА ОБНОВЛЕНИЙ..." : "CHECKING FOR UPDATES...";
        status_detail = ru ? "Подключение к GitHub Releases..." : "Connecting to GitHub Releases...";
        show_bar = true;
        bar_indet = true;
        break;
      case EstadoActualizacion::kDisponible: {
        char mb_buf[32];
        std::snprintf(mb_buf, sizeof(mb_buf), "%.1f", static_cast<double>(st.upd_total_bytes) / (1024.0 * 1024.0));
        status_title = (ru ? "ДОСТУПНО ОБНОВЛЕНИЕ v" : "UPDATE AVAILABLE v") + st.upd_version_nueva;
        status_detail = ru ? ("Размер загрузки: " + std::string(mb_buf) + " МБ. Нажмите A чтобы скачать и установить. Сохранения и fc4.toml не изменятся.")
                           : ("Download size: " + std::string(mb_buf) + " MB. Press A to download and install. Saves and fc4.toml stay intact.");
        break;
      }
      case EstadoActualizacion::kActualizado:
        status_title = ru ? "УСТАНОВЛЕНА ПОСЛЕДНЯЯ ВЕРСИЯ" : "UP TO DATE";
        status_detail = ru ? "Новых релизов не найдено." : "No newer releases found.";
        sr = 120; sg = 232; sb = 150;
        break;
      case EstadoActualizacion::kSinRed:
        status_title = ru ? "НЕТ ПОДКЛЮЧЕНИЯ К СЕТИ" : "NO INTERNET CONNECTION";
        status_detail = ru ? "Проверьте Wi-Fi в настройках Switch. Остальные пункты меню работают автономно."
                           : "Check Wi-Fi in Switch settings. All other menu options work offline.";
        sr = 235; sg = 180; sb = 95;
        break;
      case EstadoActualizacion::kSinRelanzos:
        status_title = ru ? "РЕЛИЗЫ НЕ НАЙДЕНЫ" : "NO RELEASES FOUND";
        status_detail = ru ? "В репозитории ещё нет опубликованных релизов. Вы сможете обновиться, как только выйдет релиз."
                           : "No published releases exist in this repository yet. Updates will appear once a release is published.";
        sr = 220; sg = 224; sb = 234;
        break;
      case EstadoActualizacion::kDescargando: {
        char pbuf[96];
        const double dl = static_cast<double>(st.upd_descargado_bytes) / (1024.0 * 1024.0);
        const double tot = static_cast<double>(st.upd_total_bytes) / (1024.0 * 1024.0);
        std::snprintf(pbuf, sizeof(pbuf), "%.1f / %.1f %s  (%d%%)", dl, tot, ru ? "МБ" : "MB",
                      static_cast<int>(std::lround(Clamp01(st.upd_progreso) * 100.0f)));
        status_title = ru ? "ЗАГРУЗКА ОБНОВЛЕНИЯ..." : "DOWNLOADING UPDATE...";
        status_detail = pbuf;
        show_bar = true;
        break;
      }
      case EstadoActualizacion::kExtrayendo: {
        char pbuf[64];
        std::snprintf(pbuf, sizeof(pbuf), "%s  (%d%%)",
                      ru ? "Распаковка и проверка SHA-256..." : "Extracting & verifying SHA-256...",
                      static_cast<int>(std::lround(Clamp01(st.upd_progreso) * 100.0f)));
        status_title = ru ? "УСТАНОВКА ОБНОВЛЕНИЯ..." : "INSTALLING UPDATE...";
        status_detail = pbuf;
        show_bar = true;
        break;
      }
      case EstadoActualizacion::kCompletado:
        status_title = ru ? "ОБНОВЛЕНИЕ УСТАНОВЛЕНО" : "UPDATE INSTALLED";
        status_detail = ru ? "Предыдущая версия сохранена в fc4.nro.prev. Нажмите A чтобы перезапустить приложение."
                           : "Previous build backed up as fc4.nro.prev. Press A to restart the application.";
        sr = 120; sg = 232; sb = 150;
        show_bar = true;
        break;
      default:
        status_title = ru ? "ОШИБКА ОБНОВЛЕНИЯ" : "UPDATE ERROR";
        status_detail = st.upd_error.empty() ? (ru ? "Не удалось связаться с GitHub." : "Could not reach GitHub.") : st.upd_error;
        sr = 245; sg = 110; sb = 110;
        break;
    }

    // Kyrat diamond accent next to status title
    const float dcx = ix + 8.0f * k;
    const float dcy = static_cast<float>(box_y) + 150.0f * k;
    const float pulse = show_bar ? (0.75f + 0.25f * std::sin(st.upd_anim_fase * 6.2831853f)) : 1.0f;
    RellenarRombo(rgba, ancho, alto, dcx, dcy, 7.0f * k * pulse, sr, sg, sb, 0.96f);
    DibujarTextoAlineado(rgba, ancho, alto, font, status_title.c_str(), 28.0f * k, 1.2f * k,
                         ix + 24.0f * k, static_cast<float>(box_y) + 160.0f * k,
                         AlineacionTexto::kIzquierda, sr, sg, sb, 0.98f, false);

    DibujarTextoEnvuelto(rgba, ancho, alto, font, status_detail, 20.0f * k, iw,
                         ix, static_cast<float>(box_y) + 204.0f * k, 26.0f * k,
                         232, 236, 244, 0.92f);

    if (show_bar) {
      DibujarBarraProgresoFc4(rgba, ancho, alto,
                              static_cast<int>(std::lround(ix)),
                              box_y + static_cast<int>(std::lround(310.0f * k)),
                              static_cast<int>(std::lround(iw)),
                              static_cast<int>(std::lround(22.0f * k)),
                              st.upd_progreso, st.upd_anim_fase, bar_indet);
    }

    // Bottom legend for updater
    if (st.upd_estado == EstadoActualizacion::kDisponible) {
      DibujarBotonInsignia(rgba, ancho, alto, font, static_cast<float>(rx), 664.0f * k, k, "A",
                           ru ? "Установить" : "Install");
      DibujarBotonInsignia(rgba, ancho, alto, font, static_cast<float>(rx) + 165.0f * k, 664.0f * k, k, "B",
                           ru ? "Назад" : "Back");
    } else if (st.upd_estado == EstadoActualizacion::kCompletado) {
      DibujarBotonInsignia(rgba, ancho, alto, font, static_cast<float>(rx), 664.0f * k, k, "A",
                           ru ? "Перезапустить" : "Restart");
    } else if (st.upd_estado != EstadoActualizacion::kDescargando &&
               st.upd_estado != EstadoActualizacion::kExtrayendo) {
      DibujarBotonInsignia(rgba, ancho, alto, font, static_cast<float>(rx), 664.0f * k, k, "B",
                           ru ? "Назад" : "Back");
    }
  } else {
    // Standard 4-section options list
    const std::vector<FilaUi> filas = ConstruirFilasSeccion(st);
    const int fila_idx = std::clamp(static_cast<int>(st.fila), 0, std::max(0, static_cast<int>(filas.size()) - 1));

    // Description / status box (y = 88..238)
    const int box_y = static_cast<int>(std::lround(88.0f * k));
    const int box_h = static_cast<int>(std::lround(146.0f * k));
    RellenarRect(rgba, ancho, alto, rx, box_y, rw, box_h, 0, 0, 0, 0.38f);
    BordeRect(rgba, ancho, alto, rx, box_y, rw, box_h, 1, 255, 255, 255, 0.22f);

    if (!filas.empty()) {
      const float next_y = DibujarTextoEnvuelto(
          rgba, ancho, alto, font, filas[fila_idx].descripcion, 19.0f * k, static_cast<float>(rw) - 28.0f * k,
          static_cast<float>(rx) + 14.0f * k, static_cast<float>(box_y) + 28.0f * k, 24.0f * k,
          226, 230, 238, 0.90f);
      if (!st.mensaje_estado.empty()) {
        const float msg_y = std::min(static_cast<float>(box_y + box_h) - 18.0f * k, next_y + 8.0f * k);
        DibujarTextoAlineado(rgba, ancho, alto, font, st.mensaje_estado.c_str(), 18.0f * k, 0.4f * k,
                             static_cast<float>(rx) + 14.0f * k, msg_y, AlineacionTexto::kIzquierda,
                             st.mensaje_error ? 250 : 255,
                             st.mensaje_error ? 110 : 220,
                             st.mensaje_error ? 110 : 54, 0.98f, false);
      }
    }

    // Option rows (starting at y = 256, 38 px height + 6 px gap -> fits up to 8 rows cleanly above y = 635)
    const int start_y = static_cast<int>(std::lround(256.0f * k));
    const int row_h = static_cast<int>(std::lround(38.0f * k));
    const int row_step = static_cast<int>(std::lround(44.0f * k));

    for (size_t i = 0; i < filas.size(); ++i) {
      const int ry = start_y + static_cast<int>(i) * row_step;
      const bool sel = st.foco_panel && (static_cast<int>(i) == fila_idx);
      const bool dim = filas[i].atenuada;

      if (sel) {
        RellenarRect(rgba, ancho, alto, rx, ry, rw, row_h, 255, 220, 54, 0.14f);
        BordeRect(rgba, ancho, alto, rx, ry, rw, row_h,
                  std::max(2, static_cast<int>(std::lround(2.0f * k))), 255, 220, 54, 0.98f);
      } else {
        RellenarRect(rgba, ancho, alto, rx, ry, rw, row_h, 255, 255, 255, dim ? 0.02f : 0.045f);
      }

      const float op = dim ? 0.36f : (st.foco_panel ? (sel ? 1.0f : 0.88f) : 0.66f);
      const uint8_t cr = sel ? 255 : 244;
      const uint8_t cg = sel ? 220 : 246;
      const uint8_t cb = sel ? 54 : 250;

      DibujarTextoAlineado(rgba, ancho, alto, font, filas[i].etiqueta.c_str(), 21.0f * k, 0.5f * k,
                           static_cast<float>(rx) + 14.0f * k, static_cast<float>(ry) + 26.0f * k,
                           AlineacionTexto::kIzquierda, cr, cg, cb, op, false);

      std::string val_str;
      if (filas[i].es_accion) {
        val_str = filas[i].valor.empty() ? ">" : (filas[i].valor + "  >");
      } else {
        val_str = "< " + filas[i].valor + " >";
      }
      DibujarTextoAlineado(rgba, ancho, alto, font, val_str.c_str(), 21.0f * k, 0.5f * k,
                           static_cast<float>(rx + rw) - 14.0f * k, static_cast<float>(ry) + 26.0f * k,
                           AlineacionTexto::kDerecha, cr, cg, cb, op, false);
    }

    // Bottom legend
    DibujarBotonInsignia(rgba, ancho, alto, font, static_cast<float>(rx), 664.0f * k, k, "A",
                         st.foco_panel ? (ru ? "Выбрать" : "Select") : (ru ? "Открыть" : "Open"));
    DibujarBotonInsignia(rgba, ancho, alto, font, static_cast<float>(rx) + 150.0f * k, 664.0f * k, k, "B",
                         st.foco_panel ? (ru ? "К разделам" : "Categories") : (ru ? "Запустить игру" : "Launch Game"));
  }

  // ---- Modal overlay (Unsaved changes or Confirmation) ----
  if (st.modo == ModoPantalla::kModalSalida || st.modo == ModoPantalla::kModalConfirmar) {
    const float ma = EaseOutCubic(st.anim_panel);
    RellenarRect(rgba, ancho, alto, 0, 0, static_cast<int>(ancho), static_cast<int>(alto), 4, 3, 8, 0.72f * ma);

    const int mw = static_cast<int>(std::lround(560.0f * k));
    const int mh = static_cast<int>(std::lround((st.modo == ModoPantalla::kModalSalida ? 310.0f : 260.0f) * k));
    const int mx = (static_cast<int>(ancho) - mw) / 2;
    const int my = (static_cast<int>(alto) - mh) / 2 + static_cast<int>(std::lround((1.0f - ma) * 10.0f * k));

    RellenarRect(rgba, ancho, alto, mx, my, mw, mh, 14, 10, 22, 0.96f * ma);
    BordeRect(rgba, ancho, alto, mx, my, mw, mh, std::max(2, static_cast<int>(std::lround(2.0f * k))),
              255, 220, 54, 0.96f * ma);

    std::string mtitle, mdesc;
    std::vector<std::string> btns;
    if (st.modo == ModoPantalla::kModalSalida) {
      mtitle = ru ? "СОХРАНИТЬ ИЗМЕНЕНИЯ?" : "SAVE CHANGES?";
      mdesc = ru ? "Настройки будут записаны в fc4.toml и применены сразу к этому запуску."
                 : "Settings will be saved to fc4.toml and applied immediately to this launch.";
      btns = {
          ru ? "Применить и запустить" : "Apply & Launch",
          ru ? "Продолжить настройку" : "Continue Editing",
          ru ? "Не сохранять" : "Discard & Launch",
      };
    } else if (st.confirmacion == TipoConfirmacion::kLimpiarCache) {
      mtitle = ru ? "ОЧИСТИТЬ КЕШ ШЕЙДЕРОВ?" : "CLEAR SHADER CACHE?";
      mdesc = ru ? "Будет удалён только пересобираемый кеш cache/nfsmw_dksh.bin. Библиотека .dslib останется."
                 : "Only rebuildable cache/nfsmw_dksh.bin will be removed. The .dslib library stays intact.";
      btns = {ru ? "Очистить кеш" : "Clear Cache", ru ? "Отмена" : "Cancel"};
    } else {
      mtitle = ru ? "ВЫПОЛНИТЬ ОТКАТ NRO?" : "ROLLBACK NRO VERSION?";
      mdesc = ru ? ("Заменит fc4.nro резервной копией " + st.respaldo_nro_nombre + " и перезапустит приложение.")
                 : ("Replaces fc4.nro with backup " + st.respaldo_nro_nombre + " and restarts the app.");
      btns = {ru ? "Откатить и перезапустить" : "Rollback & Restart", ru ? "Отмена" : "Cancel"};
    }

    DibujarTextoAlineado(rgba, ancho, alto, font, mtitle.c_str(), 28.0f * k, 1.5f * k,
                         static_cast<float>(mx + mw / 2), static_cast<float>(my) + 46.0f * k,
                         AlineacionTexto::kCentro, 255, 220, 54, 0.98f, false);
    DibujarTextoEnvuelto(rgba, ancho, alto, font, mdesc, 19.0f * k, static_cast<float>(mw) - 56.0f * k,
                         static_cast<float>(mx) + 28.0f * k, static_cast<float>(my) + 84.0f * k, 24.0f * k,
                         224, 228, 236, 0.90f);

    const int by0 = my + static_cast<int>(std::lround(146.0f * k));
    const int bh = static_cast<int>(std::lround(40.0f * k));
    const int bstep = static_cast<int>(std::lround(48.0f * k));
    for (size_t i = 0; i < btns.size(); ++i) {
      const int by = by0 + static_cast<int>(i) * bstep;
      const bool sel = (st.sub_fila == static_cast<int>(i));
      RellenarRect(rgba, ancho, alto, mx + static_cast<int>(28 * k), by, mw - static_cast<int>(56 * k), bh,
                   sel ? 255 : 255, sel ? 220 : 255, sel ? 54 : 255, sel ? 0.95f : 0.07f);
      DibujarTextoAlineado(rgba, ancho, alto, font, btns[i].c_str(), 21.0f * k, 0.8f * k,
                           static_cast<float>(mx + mw / 2), static_cast<float>(by) + 27.0f * k,
                           AlineacionTexto::kCentro, sel ? 14 : 240, sel ? 10 : 242, sel ? 18 : 248, 0.98f, false);
    }
  }
}

}  // namespace

}  // namespace rex::ui

#endif  // REX_PANTALLA_CARGA_IMPLEMENTATION
