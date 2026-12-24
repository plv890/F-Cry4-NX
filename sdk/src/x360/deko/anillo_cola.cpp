// fc3-switch ring split (docs/perf-ring-split-plan-20261117.md, steps 2-3): the SPSC queue P -> R and
// the experiment's cvars. See anillo_cola.h for the record format and the wakeup batching. The dispatch
// of the records (what each one executes) lives in the app's fc3dk_gpu.cpp: this file knows nothing
// about the renderer, as copias_hilo.cpp knows nothing about the draws.
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/x360/anillo_cola.h>

#include <switch.h>

#include <chrono>
#include <cstring>
#include <new>
#include <string>

REXCVAR_DEFINE_INT32(fc3_dk_anillo_partido, 0, "fc3 enhancements",
                     "deko3d PERF: split the GPU ring thread into P (PM4 parse) and R (draw recording); "
                     "0 = off (the old single thread), 1 = queue + R loop on the same thread, 2 = R on its own thread")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(fc3_dk_anillo_verificar, 0, "fc3 enhancements",
                     "deko3d DIAGNOSTIC: with fc3_dk_anillo_partido, every Nth draw carries a full snapshot of P's "
                     "register mirror; R compares it against its own (0 = off; a difference logs and falls back to 0)")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Claude 2026-11-21 (FPS plan P2, v2 after Codex review: COND_WRITE keeps the full drain; only fence words
// written by MEM_WRITE/REG_TO_MEM/EVENT_WRITE_SHD/scratch take the selective path). ASSUMPTION, marked: a polled fence word can only be
// changed by the guest CPU or by the explicit-write records (EVENT_WRITE_SHD/EXT/ZPD, MEM_WRITE, REG_TO_MEM,
// COND_WRITE's write, scratch mirror) - not by a resolve's or a draw's (memexport) output - and register
// polls are answered by P's mirror, which R never writes.
REXCVAR_DEFINE_BOOL(fc3_dk_anillo_espera_selectiva, false, "fc3 enhancements",
                    "deko3d PERF (mode 2): a WAIT_REG_MEM/COND_WRITE drains R only up to the last queued write of "
                    "the polled word (none queued or a register poll: no drain); false = drain everything")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(fc3_dk_anillo_mb, 8, "fc3 enhancements",
                     "deko3d PERF: size of the P -> R queue in MB (power of two, 4-16)")
    .range(4, 16)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::x360::anillo {
namespace {
constexpr uint64_t kLoteAviso = 64 * 1024;  // wake R at most once per this many bytes (unless it sleeps)
constexpr const char* kNombresDrenaje[kDrenRazones] = {"WAIT_REG_MEM", "COND_WRITE", "INTERRUPT", "ring reset",
                                                       "WAIT partial", "WAIT skipped"};

inline uint32_t Total(uint32_t bytes) { return 8 + ((bytes + 7) & ~uint32_t(7)); }
}  // namespace

Cola::~Cola() {
  Parar();
  delete[] buf_;
}

bool Cola::Crear(uint32_t mb) {
  uint64_t cap = 4u << 20;  // largest power of two <= mb, within the cvar's 4-16 range
  while ((cap << 1) <= (uint64_t(mb) << 20) && (cap << 1) <= (16u << 20)) cap <<= 1;
  buf_ = new (std::nothrow) uint8_t[cap];
  if (!buf_) {
    REXLOG_ERROR("[anillo] could not allocate {} MB for the P -> R queue", mb);
    return false;
  }
  cap_ = cap;
  return true;
}

bool Cola::Empujar(Tipo tipo, const void* datos, uint32_t bytes, bool urgente) {
  if (!buf_ || parada_.load(std::memory_order_relaxed)) return false;
  const uint32_t total = Total(bytes);
  if (total > cap_ / 4) {
    REXLOG_ERROR("[anillo] record of {} bytes does not fit the queue (type {})", total, uint32_t(tipo));
    return false;
  }
  // A wrapped record consumes the padded tail too: reserve both, or P overwrites records R has not read.
  // w_ only moves here (single producer), so the wrap geometry is fixed for the whole wait.
  uint64_t w = w_.load(std::memory_order_relaxed);
  const uint64_t off0 = w & (cap_ - 1);
  const uint64_t tail = cap_ - off0;
  const uint64_t need = total + (tail < total ? tail : 0);
  for (;;) {
    if (cap_ - (w - r_.load(std::memory_order_acquire)) >= need) break;
    if (parada_.load(std::memory_order_relaxed)) return false;
    // Backpressure: the guest's ring keeps its write pointer ahead; P sleeps until R frees room.
    const uint64_t t0 = armGetSystemTick();
    std::unique_lock<std::mutex> l(m_);
    p_espera_.store(true, std::memory_order_release);
    vacio_.wait_for(l, std::chrono::milliseconds(2), [&] {
      return parada_.load(std::memory_order_relaxed) ||
             cap_ - (w - r_.load(std::memory_order_acquire)) >= need;
    });
    p_espera_.store(false, std::memory_order_release);
    ns_p_.fetch_add(armTicksToNs(armGetSystemTick() - t0), std::memory_order_relaxed);
    esperas_p_.fetch_add(1, std::memory_order_relaxed);
  }
  uint64_t off = off0;
  if (tail < total) {
    // Pad the tail so the record is contiguous for R (both are multiples of 8; tail >= 8 here).
    const Cabecera pad{uint32_t(Tipo::kRelleno), uint32_t(tail - 8)};
    std::memcpy(buf_ + off, &pad, sizeof(pad));
    w += tail;
    off = 0;
  }
  const Cabecera cab{uint32_t(tipo), bytes};
  std::memcpy(buf_ + off, &cab, sizeof(cab));
  if (bytes) std::memcpy(buf_ + off + 8, datos, bytes);
  const uint64_t w2 = w + total;
  w_.store(w2, std::memory_order_release);
  registros_.fetch_add(1, std::memory_order_relaxed);
  bytes_.fetch_add(total, std::memory_order_relaxed);
  const uint64_t prof = w2 - r_.load(std::memory_order_acquire);
  if (prof > prof_max_.load(std::memory_order_relaxed)) prof_max_.store(prof, std::memory_order_relaxed);
  // One wakeup per batch: R stays awake while the queue is not empty, so only the first record of a
  // batch (R asleep), an urgent one, or each 64 KB takes the mutex and notifies.
  if (urgente || r_duerme_.load(std::memory_order_acquire) || w2 - desde_aviso_ >= kLoteAviso) {
    std::lock_guard<std::mutex> l(m_);
    hay_.notify_one();
    desde_aviso_ = w2;
  }
  return true;
}

bool Cola::Sacar(Vista& v, uint32_t espera_ms) {
  for (;;) {
    const uint64_t r = r_.load(std::memory_order_relaxed);
    if (r != w_.load(std::memory_order_acquire)) {
      const uint64_t off = r & (cap_ - 1);
      const Cabecera* cab = reinterpret_cast<const Cabecera*>(buf_ + off);
      const uint32_t total = Total(cab->bytes);
      if (Tipo(cab->tipo) == Tipo::kRelleno) {
        r_.store(r + total, std::memory_order_release);
        AvisarVacio();
        continue;
      }
      v.cab = cab;
      v.datos = buf_ + off + 8;
      v.bytes = cab->bytes;
      actual_ = total;
      return true;
    }
    if (parada_.load(std::memory_order_relaxed) || espera_ms == 0) return false;
    std::unique_lock<std::mutex> l(m_);
    if (parada_.load(std::memory_order_relaxed) || w_.load(std::memory_order_acquire) != r_.load(std::memory_order_relaxed)) {
      continue;  // something arrived (or stopped) between the check and the lock
    }
    const uint64_t t0 = armGetSystemTick();
    r_duerme_.store(true, std::memory_order_release);
    const bool hay = hay_.wait_for(l, std::chrono::milliseconds(espera_ms), [&] {
      return parada_.load(std::memory_order_relaxed) ||
             w_.load(std::memory_order_acquire) != r_.load(std::memory_order_relaxed);
    });
    r_duerme_.store(false, std::memory_order_release);
    ns_r_.fetch_add(armTicksToNs(armGetSystemTick() - t0), std::memory_order_relaxed);
    esperas_r_.fetch_add(1, std::memory_order_relaxed);
    // Timeout with nothing queued: return false so the caller re-checks its exit conditions (the R
    // loop's shutdown / VERIFY-fallback checks must run even while the queue stays empty).
    if (!hay) return false;
  }
}

void Cola::Soltar() {
  const uint64_t r2 = r_.load(std::memory_order_relaxed) + actual_;
  r_.store(r2, std::memory_order_release);
  if (p_espera_.load(std::memory_order_acquire) ||
      (drenando_.load(std::memory_order_acquire) && r2 >= objetivo_.load(std::memory_order_acquire))) {
    AvisarVacio();
  }
}

bool Cola::Vacia() const {
  return w_.load(std::memory_order_acquire) == r_.load(std::memory_order_acquire);
}

void Cola::AvisarVacio() {
  std::lock_guard<std::mutex> l(m_);
  vacio_.notify_all();
}

bool Cola::Drenar(int razon, const std::atomic<bool>& seguir) {
  return DrenarHasta(w_.load(std::memory_order_relaxed), razon, seguir);  // P is the only writer of w_
}

void Cola::ContarDrenaje(int razon) {
  if (razon >= 0 && razon < kDrenRazones) drenajes_[razon].fetch_add(1, std::memory_order_relaxed);
}

bool Cola::DrenarHasta(uint64_t pos, int razon, const std::atomic<bool>& seguir) {
  const uint64_t t0 = armGetSystemTick();
  bool ok = true;
  if (r_.load(std::memory_order_acquire) < pos) {
    std::unique_lock<std::mutex> l(m_);
    objetivo_.store(pos, std::memory_order_release);
    drenando_.store(true, std::memory_order_release);
    hay_.notify_one();  // R may be between batches: make sure it picks the queued records up
    while (r_.load(std::memory_order_acquire) < pos) {
      if (!seguir.load(std::memory_order_acquire) || parada_.load(std::memory_order_relaxed)) {
        ok = false;
        break;
      }
      vacio_.wait_for(l, std::chrono::milliseconds(2));
    }
    drenando_.store(false, std::memory_order_release);
  }
  if (razon >= 0 && razon < kDrenRazones) {
    drenajes_[razon].fetch_add(1, std::memory_order_relaxed);
    ns_drenajes_[razon].fetch_add(armTicksToNs(armGetSystemTick() - t0), std::memory_order_relaxed);
  }
  return ok;
}

void Cola::Parar() {
  parada_.store(true, std::memory_order_release);
  Despertar();
}

void Cola::Despertar() {
  std::lock_guard<std::mutex> l(m_);
  hay_.notify_all();
  vacio_.notify_all();
}

void Cola::AcumularEjecucion(uint64_t ns) { ns_r_trabajo_.fetch_add(ns, std::memory_order_relaxed); }

void Cola::Informe(double fotogramas) {
  if (fotogramas <= 0) return;
  static uint64_t prev[8]{};
  static uint64_t prev_dren[kDrenRazones][2]{};
  const uint64_t now[8] = {registros_.load(std::memory_order_relaxed), bytes_.load(std::memory_order_relaxed),
                           esperas_p_.load(std::memory_order_relaxed), ns_p_.load(std::memory_order_relaxed),
                           esperas_r_.load(std::memory_order_relaxed), ns_r_.load(std::memory_order_relaxed),
                           ns_r_trabajo_.load(std::memory_order_relaxed), 0};
  REXLOG_INFO("[anillo] per frame: {:.1f} records, {:.2f} MB, max depth {:.0f} KB; P full-queue waits {:.1f} "
              "({:.3f} ms), R idle {:.1f} ({:.3f} ms), R recording {:.3f} ms",
              double(now[0] - prev[0]) / fotogramas, double(now[1] - prev[1]) / 1048576.0 / fotogramas,
              double(prof_max_.load(std::memory_order_relaxed)) / 1024.0,
              double(now[2] - prev[2]) / fotogramas, double(now[3] - prev[3]) / 1e6 / fotogramas,
              double(now[4] - prev[4]) / fotogramas, double(now[5] - prev[5]) / 1e6 / fotogramas,
              double(now[6] - prev[6]) / 1e6 / fotogramas);
  prof_max_.store(0, std::memory_order_relaxed);
  for (int i = 0; i < 7; ++i) prev[i] = now[i];
  std::string dren;
  for (int i = 0; i < kDrenRazones; ++i) {
    const uint64_t n = drenajes_[i].load(std::memory_order_relaxed);
    const uint64_t ns = ns_drenajes_[i].load(std::memory_order_relaxed);
    if (n != prev_dren[i][0] || ns != prev_dren[i][1]) {
      dren += fmt::format(" {} {:.1f} ({:.3f} ms)", kNombresDrenaje[i], double(n - prev_dren[i][0]) / fotogramas,
                          double(ns - prev_dren[i][1]) / 1e6 / fotogramas);
    }
    prev_dren[i][0] = n;
    prev_dren[i][1] = ns;
  }
  if (!dren.empty()) REXLOG_INFO("[anillo] P drains of R per frame:{}", dren);
}

}  // namespace rex::x360::anillo