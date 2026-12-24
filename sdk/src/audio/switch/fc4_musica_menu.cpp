// Music of the startup menu. See fc4_musica_menu.h.

#include <rex/audio/fc4_musica_menu.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <rex/audio/fc4_sbao.h>
#include <rex/logging.h>

#include <switch.h>

extern "C" {
#include "libavcodec/avcodec.h"
}

namespace rex::audio::fc4 {
namespace {

// The stream that the game itself plays from its title screen on: 179.2 s, two stereo layers at 32 kHz.
constexpr uint64_t kTemaMenu = 0x9CBB5166F9AFA07Cull;
constexpr int kFrecuencia = 32000;
constexpr size_t kTrama = 512;            // samples per XMA frame
constexpr size_t kMuestras = 1024;        // per audout buffer, 21.3 ms
constexpr size_t kBuffers = 4;
constexpr float kSubida = 1.2f, kBajada = 0.35f;  // seconds of fade
constexpr float kVolumen = 0.85f;

// The game's files: a folder, or the disc image itself.
class Juego {
 public:
  ~Juego() {
    if (f_) std::fclose(f_);
  }
  bool Abrir(const std::string& ruta, const char* nombre, uint64_t& inicio, uint32_t& bytes) {
    if (!iso_) {
      if (f_) std::fclose(f_);
      f_ = std::fopen((ruta + "/" + nombre).c_str(), "rb");
      if (f_) {
        inicio = 0;
        if (fseeko(f_, 0, SEEK_END) != 0) return false;
        const off_t t = ftello(f_);
        bytes = static_cast<uint32_t>(std::min<off_t>(t, 0xFFFFFFFF));
        return t > 0;
      }
      f_ = std::fopen(ruta.c_str(), "rb");
      iso_ = f_ != nullptr;
      if (!iso_) return false;
    }
    return BuscarEnIso([this](uint64_t o, size_t n, uint8_t* d) { return Leer(o, n, d, nullptr); }, nombre, inicio, bytes);
  }
  bool Leer(uint64_t inicio, size_t n, uint8_t* d, const std::atomic<bool>* parar) {
    if (!f_ || fseeko(f_, static_cast<off_t>(inicio), SEEK_SET) != 0) return false;
    for (size_t p = 0; p < n;) {
      if (parar && parar->load(std::memory_order_relaxed)) return false;
      const size_t k = std::fread(d + p, 1, std::min<size_t>(256 * 1024, n - p), f_);
      if (k == 0) return false;
      p += k;
    }
    return true;
  }

 private:
  std::FILE* f_ = nullptr;
  bool iso_ = false;
};

// One layer: XMA2 frames -> float stereo.
class Capa {
 public:
  explicit Capa(const std::vector<uint8_t>& s) : lector_(s) {}
  ~Capa() {
    if (paquete_) av_packet_free(&paquete_);
    if (cuadro_) av_frame_free(&cuadro_);
    if (ctx_) avcodec_free_context(&ctx_);
  }
  bool Abrir() {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
    if (!codec) return false;
    ctx_ = avcodec_alloc_context3(codec);
    paquete_ = av_packet_alloc();
    cuadro_ = av_frame_alloc();
    if (!ctx_ || !paquete_ || !cuadro_) return false;
    ctx_->sample_rate = kFrecuencia;
    ctx_->channels = 2;
    ctx_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
    return avcodec_open2(ctx_, codec, nullptr) >= 0;
  }
  void Reiniciar() { lector_.Reiniciar(); }
  // Adds kTrama stereo samples to `suma`. False at the end of the stream.
  bool Sumar(float* suma) {
    if (!lector_.Siguiente(trama_)) return false;
    const int n = static_cast<int>(trama_.size());
    trama_.resize(trama_.size() + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    paquete_->data = trama_.data();
    paquete_->size = n;
    if (avcodec_send_packet(ctx_, paquete_) >= 0 && avcodec_receive_frame(ctx_, cuadro_) >= 0) {
      const float* l = reinterpret_cast<const float*>(cuadro_->data[0]);
      const float* r = reinterpret_cast<const float*>(cuadro_->data[1]);
      const size_t m = std::min<size_t>(kTrama, static_cast<size_t>(cuadro_->nb_samples));
      for (size_t i = 0; l && r && i < m; ++i) {
        suma[i * 2] += l[i];
        suma[i * 2 + 1] += r[i];
      }
    } else {
      ++fallos;
    }
    return true;
  }
  uint32_t fallos = 0;

 private:
  LectorTramas lector_;
  std::vector<uint8_t> trama_;
  AVCodecContext* ctx_ = nullptr;
  AVPacket* paquete_ = nullptr;
  AVFrame* cuadro_ = nullptr;
};

// 32 kHz -> 48 kHz: three phases of a windowed sinc.
constexpr size_t kTaps = 16;
class Remuestreo {
 public:
  Remuestreo() {
    for (size_t f = 0; f < 3; ++f) {
      float total = 0.0f;
      for (size_t i = 0; i < kTaps; ++i) {
        const float x = static_cast<float>(i) - (static_cast<float>(kTaps) / 2 - 1) - static_cast<float>(f) / 3.0f;
        const float v = 0.5f + 0.5f * std::cos(3.14159265f * x / (static_cast<float>(kTaps) / 2));
        const float s = std::fabs(x) < 1e-5f ? 0.94f : std::sin(3.14159265f * 0.94f * x) / (3.14159265f * x);
        c_[f][i] = s * v;
        total += c_[f][i];
      }
      for (float& k : c_[f]) k /= total;
    }
  }
  // `in`: interleaved stereo with kTaps frames available from `i`.
  void Muestra(const float* in, size_t fase, float& l, float& r) const {
    l = r = 0.0f;
    for (size_t k = 0; k < kTaps; ++k) {
      l += in[k * 2] * c_[fase][k];
      r += in[k * 2 + 1] * c_[fase][k];
    }
  }

 private:
  float c_[3][kTaps];
};

}  // namespace

struct MusicaMenu::Interno {
  std::string carpeta;
  Thread hilo{};
  bool creado = false;
  std::atomic<bool> parar{false};
};

MusicaMenu::MusicaMenu(const std::filesystem::path& juego) : d_(std::make_unique<Interno>()) {
  d_->carpeta = juego.string();
  // Loads on another core than the thread that draws the menu and below it; Hilo raises itself once it plays, so that a
  // slow picture never cuts the sound.
  Result rc = threadCreate(&d_->hilo, [](void* yo) { static_cast<MusicaMenu*>(yo)->Hilo(); }, this, nullptr, 0x20000,
                           0x30, (static_cast<int>(svcGetCurrentProcessorNumber()) + 1) % 3);
  if (R_SUCCEEDED(rc)) {
    d_->creado = true;
    rc = threadStart(&d_->hilo);
    if (R_FAILED(rc)) {
      threadClose(&d_->hilo);
      d_->creado = false;
    }
  }
  if (!d_->creado) REXLOG_WARN("[menu music] no thread: 0x{:08X}", rc);
}

void MusicaMenu::Apagar() { d_->parar.store(true, std::memory_order_relaxed); }

MusicaMenu::~MusicaMenu() {
  Apagar();
  if (d_->creado) {
    threadWaitForExit(&d_->hilo);
    threadClose(&d_->hilo);
  }
}

void MusicaMenu::Hilo() {
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<uint8_t> capas[2];
  {
    Juego juego;
    std::vector<uint8_t> datos;
    EntradaSonido e;
    uint64_t inicio = 0;
    uint32_t bytes = 0;
    bool ok = juego.Abrir(d_->carpeta, "sound.fat", inicio, bytes) && bytes < (4u << 20);
    if (ok) {
      datos.resize(bytes);
      ok = juego.Leer(inicio, bytes, datos.data(), &d_->parar) && BuscarSonido(datos, kTemaMenu, e) && e.bytes <= (16u << 20);
    }
    ok = ok && juego.Abrir(d_->carpeta, "sound.dat", inicio, bytes) && e.inicio + e.bytes <= bytes;
    if (!ok) {
      REXLOG_INFO("[menu music] theme not found in '{}'; the menu stays silent", d_->carpeta);
      return;
    }
    datos.resize(e.bytes);
    if (!juego.Leer(inicio + e.inicio, e.bytes, datos.data(), &d_->parar) || !SepararCapas(datos, capas)) {
      REXLOG_INFO("[menu music] could not read the theme; the menu stays silent");
      return;
    }
  }
  Capa a(capas[0]), b(capas[1]);
  if (!a.Abrir() || !b.Abrir()) {
    REXLOG_WARN("[menu music] could not open the XMA decoder");
    return;
  }

  Result rc = audoutInitialize();
  if (R_FAILED(rc)) {
    REXLOG_WARN("[menu music] audoutInitialize failed: 0x{:08X}", rc);
    return;
  }
  constexpr size_t kBytes = kMuestras * 2 * sizeof(s16);
  constexpr size_t kReserva = (kBytes + 0xFFF) & ~size_t{0xFFF};
  std::array<s16*, kBuffers> pcm{};
  std::array<AudioOutBuffer, kBuffers> buffers{};
  bool listo = audoutGetSampleRate() == 48000 && audoutGetChannelCount() == 2 &&
               audoutGetPcmFormat() == PcmFormat_Int16;
  for (s16*& p : pcm) {
    p = static_cast<s16*>(std::aligned_alloc(0x1000, kReserva));
    listo = listo && p;
  }
  listo = listo && R_SUCCEEDED(audoutStartAudioOut());

  if (listo) {
    const Remuestreo filtro;
    std::vector<float> cola(kTaps * 2, 0.0f);  // decoded, 32 kHz
    size_t pos = 0, fase = 0;
    float ganancia = 0.0f;
    bool fin = false;
    std::array<float, kTrama * 2> suma;
    uint64_t ticks_max = 0, ticks = 0;
    uint32_t bloques = 0, vueltas = 0;
    float pico = 0.0f;

    const auto llenar = [&](size_t n) {
      const u64 desde = armGetSystemTick();
      const float paso = d_->parar.load(std::memory_order_relaxed) ? -1.0f / (kBajada * 48000.0f) : 1.0f / (kSubida * 48000.0f);
      for (size_t i = 0; i < kMuestras; ++i) {
        while (cola.size() < (pos + kTaps) * 2) {
          cola.erase(cola.begin(), cola.begin() + static_cast<ptrdiff_t>(pos * 2));
          pos = 0;
          suma.fill(0.0f);
          const bool va = a.Sumar(suma.data());
          const bool vb = b.Sumar(suma.data());
          if (!va || !vb) {  // both last the same; it fades out and in by itself
            a.Reiniciar();
            b.Reiniciar();
            ++vueltas;
          }
          cola.insert(cola.end(), suma.begin(), suma.end());
        }
        float l, r;
        filtro.Muestra(cola.data() + pos * 2, fase, l, r);
        fase += 2;
        if (fase >= 3) {
          fase -= 3;
          ++pos;
        }
        ganancia = std::clamp(ganancia + paso, 0.0f, 1.0f);
        const float g = ganancia * ganancia * kVolumen * 32767.0f;
        pico = std::max({pico, std::fabs(l), std::fabs(r)});
        pcm[n][i * 2] = static_cast<s16>(std::clamp(l * g, -32767.0f, 32767.0f));
        pcm[n][i * 2 + 1] = static_cast<s16>(std::clamp(r * g, -32767.0f, 32767.0f));
      }
      if (paso < 0.0f && ganancia <= 0.0f) fin = true;
      buffers[n].next = nullptr;
      buffers[n].buffer = pcm[n];
      buffers[n].buffer_size = kReserva;
      buffers[n].data_size = kBytes;
      buffers[n].data_offset = 0;
      if (R_FAILED(audoutAppendAudioOutBuffer(&buffers[n]))) fin = true;
      const u64 usados = armGetSystemTick() - desde;
      ticks += usados;
      ticks_max = std::max<uint64_t>(ticks_max, usados);
      ++bloques;
    };

    for (size_t n = 0; n < kBuffers; ++n) llenar(n);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2B);
    REXLOG_INFO("[menu music] playing {:.0f} ms after opening",
                std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count());
    uint32_t esperas = 0;
    while (!fin && esperas < 20) {
      AudioOutBuffer* libre = nullptr;
      u32 cuantos = 0;
      rc = audoutWaitPlayFinish(&libre, &cuantos, 100'000'000);
      if (R_FAILED(rc) || !libre || !cuantos) {
        ++esperas;  // 2 s without the device moving: give up
        continue;
      }
      esperas = 0;
      while (libre && cuantos && !fin) {
        const ptrdiff_t n = libre - buffers.data();
        if (n >= 0 && n < static_cast<ptrdiff_t>(kBuffers)) llenar(static_cast<size_t>(n));
        libre = nullptr;
        cuantos = 0;
        if (R_FAILED(audoutGetReleasedAudioOutBuffer(&libre, &cuantos))) break;
      }
    }
    svcSleepThread(static_cast<s64>(kBuffers) * 22'000'000);  // the end of the fade is still queued
    audoutStopAudioOut();
    REXLOG_INFO("[menu music] closed: {} blocks of 21.3 ms, {:.2f} ms each (max {:.2f}), {} loops, peak {:.2f}, {} bad frames",
                bloques, static_cast<double>(armTicksToNs(ticks)) / 1e6 / std::max(1u, bloques),
                static_cast<double>(armTicksToNs(ticks_max)) / 1e6, vueltas, pico, a.fallos + b.fallos);
  } else {
    REXLOG_WARN("[menu music] audout is not 48 kHz stereo or there is no memory");
  }
  audoutExit();
  for (s16* p : pcm) std::free(p);
}

}  // namespace rex::audio::fc4
