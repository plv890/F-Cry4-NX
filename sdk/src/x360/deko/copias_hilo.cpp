// fc3-switch perf 2026-11-15 (docs/perf-ring-split-design.md, variant B): the byte-order copies of draw data
// (CopiarVertices) leave the GPU ring thread for 1-2 worker threads. The ring thread still decides everything
// (cache hit/miss, upload-ring space, GPU addresses); only the copy is deferred. Ordering guarantees:
//  - CopiasBarrera() before every GPU submission (deko3d Dispositivo::Enviar, via g_barrera_envio), so the GPU never
//    reads a destination that is not written yet;
//  - CopiasBarrera() before every guest-visible write of the ring (WriteMemory, scratch mirror, EVENT_WRITE_EXT), so
//    the guest cannot reuse a source buffer before its copy is done.
// fc3_dk_hilo_copias = 0 (default, everything inline as before), 1 or 2 worker threads. Copies under
// kMinimoBytes stay inline. fc3_dk_hilo_copias_check = N: the first N deferred jobs hash their source when queued
// and again when copied; a difference (the guest changed the source in between) is logged.
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/x360/xenos.h>

#include <switch.h>
#include <xxhash.h>

#include <atomic>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <vector>

REXCVAR_DEFINE_INT32(fc3_dk_hilo_copias, 0, "fc3 enhancements",
                     "deko3d PERF: 0 = draw-data byte-order copies on the ring thread; 1-2 = on that many workers")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(fc3_dk_hilo_copias_nucleo, -2, "fc3 enhancements",
                     "deko3d PERF: core of the copy workers (-2 = default, 0-3)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(fc3_dk_hilo_marcas, false, "fc3 enhancements",
                    "deko3d PERF: with fc3_dk_hilo_copias, guest-visible progress writes (fences, scratch) go into the copy "
                    "queue after the copies before them instead of waiting for them (forces one worker)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(fc3_dk_hilo_copias_check, 0, "fc3 enhancements",
                     "deko3d DIAGNOSTIC: the first N deferred copies re-hash their source when copied")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::deko3d {
extern void (*g_barrera_envio)();
}

namespace rex::x360 {
namespace {
constexpr uint32_t kMinimoBytes = 2048;
constexpr uint64_t kLoteBytes = 64 * 1024;

struct Trabajo {
  TrabajoCopia t;
  uint64_t huella = 0;  // check mode only
  uint32_t* marca = nullptr;  // fc3_dk_hilo_marcas: a guest-visible 32-bit write (value already in guest order)
  uint32_t valor = 0;
};

struct Estado {
  std::mutex m;
  std::condition_variable hay;    // workers wait for a batch
  std::condition_variable vacio;  // the barrier waits for all done
  std::deque<std::vector<Trabajo>> cola;  // FIFO: marks must follow the copies queued before them
  bool marcas = false;
  std::atomic<uint32_t> marcas_pendientes{0};
  std::atomic<uint64_t> marcas_total{0};
  std::vector<Trabajo> lote;  // being filled by the ring thread (under m)
  uint64_t lote_bytes = 0;
  uint32_t en_curso = 0;
  bool parar = false;
  Thread hilos[2]{};
  int n = 0;
  int revisar = 0;
  std::atomic<int> revisados{0};
  std::atomic<uint64_t> diferencias{0};
  // Report counters.
  std::atomic<uint64_t> encolados{0}, bytes_encolados{0}, barreras{0}, ns_barrera{0};
};
Estado* g = nullptr;

void Bucle(void*) {
  for (;;) {
    std::vector<Trabajo> mio;
    {
      std::unique_lock<std::mutex> l(g->m);
      g->hay.wait(l, [] { return g->parar || !g->cola.empty(); });
      if (g->cola.empty()) return;
      mio = std::move(g->cola.front());
      g->cola.pop_front();
      ++g->en_curso;
    }
    for (Trabajo& w : mio) {
      if (w.marca) {
        std::atomic_thread_fence(std::memory_order_release);  // the copies before it are visible first
        __atomic_store_n(w.marca, w.valor, __ATOMIC_RELEASE);
        g->marcas_pendientes.fetch_sub(1, std::memory_order_release);
        continue;
      }
      if (w.huella && XXH3_64bits(w.t.origen, size_t(w.t.palabras) * 4) != w.huella) {
        if (g->diferencias.fetch_add(1) < 8) {
          REXLOG_WARN("[hilo-copias] source changed between queue and copy ({} bytes)", w.t.palabras * 4);
        }
      }
      CopiarVertices(w.t);
    }
    {
      std::lock_guard<std::mutex> l(g->m);
      if (--g->en_curso == 0 && g->cola.empty()) g->vacio.notify_all();
    }
  }
}

// Under g->m: hands the batch being filled to the workers (split in two for two workers).
void PublicarLote() {
  if (g->lote.empty()) return;
  if (g->n == 2 && g->lote.size() > 1) {
    const size_t mitad = g->lote.size() / 2;
    g->cola.emplace_back(g->lote.begin() + std::ptrdiff_t(mitad), g->lote.end());
    g->lote.resize(mitad);
  }
  g->cola.push_back(std::move(g->lote));
  g->lote.clear();
  g->lote_bytes = 0;
  g->hay.notify_all();
}
}  // namespace

bool CopiasHiloActivo() {
  static const bool activo = [] {
    const int n = REXCVAR_GET(fc3_dk_hilo_copias);
    if (n <= 0) return false;
    g = new Estado();
    g->n = n;
    g->marcas = REXCVAR_GET(fc3_dk_hilo_marcas);
    if (g->marcas && g->n > 1) g->n = 1;  // one worker keeps the queue order
    g->revisar = REXCVAR_GET(fc3_dk_hilo_copias_check);
    const int nucleo = REXCVAR_GET(fc3_dk_hilo_copias_nucleo);
    for (int i = 0; i < g->n; ++i) {
      if (R_FAILED(threadCreate(&g->hilos[i], Bucle, nullptr, nullptr, 64 * 1024, 0x2C, nucleo)) ||
          R_FAILED(threadStart(&g->hilos[i]))) {
        REXLOG_ERROR("[hilo-copias] could not start worker {} on core {}: copies stay inline", i, nucleo);
        g->n = i;
        break;
      }
    }
    if (g->n == 0) return false;
    rex::deko3d::g_barrera_envio = &CopiasBarrera;
    REXLOG_INFO("[hilo-copias] {} worker(s), core {}, inline below {} bytes, check {}, marks queued {}", g->n, nucleo,
                kMinimoBytes, g->revisar, g->marcas);
    return true;
  }();
  return activo;
}

bool CopiasEncolar(const TrabajoCopia& t) {
  if (!CopiasHiloActivo() || size_t(t.palabras) * 4 < kMinimoBytes) return false;
  Trabajo w{t, 0};
  if (g->revisar > 0 && g->revisados.load(std::memory_order_relaxed) < g->revisar) {
    g->revisados.fetch_add(1);
    w.huella = XXH3_64bits(t.origen, size_t(t.palabras) * 4);
  }
  std::lock_guard<std::mutex> l(g->m);
  g->lote.push_back(w);
  g->lote_bytes += uint64_t(t.palabras) * 4;
  g->encolados.fetch_add(1, std::memory_order_relaxed);
  g->bytes_encolados.fetch_add(uint64_t(t.palabras) * 4, std::memory_order_relaxed);
  if (g->lote_bytes >= kLoteBytes) PublicarLote();
  return true;
}

bool CopiasMarca(uint8_t* destino_host, uint32_t valor_guest) {
  if (!CopiasHiloActivo() || !g->marcas) return false;
  std::lock_guard<std::mutex> l(g->m);
  Trabajo w{};
  w.marca = reinterpret_cast<uint32_t*>(destino_host);
  w.valor = valor_guest;
  g->lote.push_back(w);
  g->marcas_pendientes.fetch_add(1, std::memory_order_relaxed);
  g->marcas_total.fetch_add(1, std::memory_order_relaxed);
  PublicarLote();
  return true;
}

bool CopiasMarcasPendientes() { return g && g->marcas_pendientes.load(std::memory_order_acquire) != 0; }

void CopiasBarrera() {
  if (!g || g->n == 0) return;
  const uint64_t t0 = armGetSystemTick();
  std::unique_lock<std::mutex> l(g->m);
  PublicarLote();
  g->vacio.wait(l, [] { return g->cola.empty() && g->en_curso == 0; });
  g->barreras.fetch_add(1, std::memory_order_relaxed);
  g->ns_barrera.fetch_add(armTicksToNs(armGetSystemTick() - t0), std::memory_order_relaxed);
}

std::atomic<uint64_t> g_barreras_sitio[3]{};
void CopiasBarreraSitio(int sitio) {
  if (!g || g->n == 0) return;
  g_barreras_sitio[sitio < 3 ? sitio : 0].fetch_add(1, std::memory_order_relaxed);
  CopiasBarrera();
}

void CopiasInforme(double fotogramas) {
  if (!g || g->n == 0 || fotogramas <= 0) return;
  static uint64_t prev[4]{};
  const uint64_t now[4] = {g->encolados.load(), g->bytes_encolados.load(), g->barreras.load(), g->ns_barrera.load()};
  REXLOG_INFO("[hilo-copias] per frame: {:.1f} jobs, {:.2f} MB, {:.1f} barriers, {:.3f} ms waiting at barriers; "
              "source changes seen {}",
              double(now[0] - prev[0]) / fotogramas, double(now[1] - prev[1]) / 1048576.0 / fotogramas,
              double(now[2] - prev[2]) / fotogramas, double(now[3] - prev[3]) / 1e6 / fotogramas,
              g->diferencias.load());
  static uint64_t prev_sitio[3]{};
  REXLOG_INFO("[hilo-copias] barriers per frame by site: WriteMemory {:.1f}, scratch {:.1f}",
              double(g_barreras_sitio[1].load() - prev_sitio[1]) / fotogramas,
              double(g_barreras_sitio[2].load() - prev_sitio[2]) / fotogramas);
  for (int i = 0; i < 3; ++i) prev_sitio[i] = g_barreras_sitio[i].load();
  for (int i = 0; i < 4; ++i) prev[i] = now[i];
}
}  // namespace rex::x360
