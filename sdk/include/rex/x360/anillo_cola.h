// fc3-switch ring split (docs/perf-ring-split-plan-20261117.md, steps 2-3): the SPSC byte ring between
// P (the "GPU ring" thread: PM4 parse, register mirror, binning, waits) and R (draw recording). Plain
// CPU-cached memory; records are a header plus payload, 8-byte aligned, contiguous (the tail is padded
// with kRelleno so a record never wraps). One producer, one consumer. Overflow blocks P on a condvar
// (never a busy-wait); R is woken once per batch, not once per record (the bloodborne_pc lesson: one
// wakeup per copy cost 25 % FPS). Mode 1 uses the same queue with P and R on one thread (drain per
// packet); mode 0 never creates it.
#pragma once

#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <mutex>

namespace rex::x360::anillo {

// P -> R. The payload words are described at each push site in fc3dk_gpu.cpp.
enum class Tipo : uint32_t {
  kRelleno = 0,   // tail padding up to the wrap
  kRegDelta,      // {base, count, values[count]}: apply to the R mirror (mode 2 only)
  kImLoad,        // {type, physical, words, microcode[words]}: a copy, the guest may rewrite the source
  kDraw,          // {fusion_mosaico0}: classification + PeticionDibujo + Dibujar, on the R mirror
  kCopy,          // {fusion_mosaico0}: Copiar(LeerRegistrosCopia(R mirror))
  kEventShd,      // {address, value, use_counter}: WriteMemory after the draws before it
  kEventExt,      // {address}: the screen extent words
  kEventZpd,      // OcclusionQuery(R mirror's RB_SAMPLE_COUNT_ADDR)
  kMemWrite,      // {address, count, values[count]}: WriteMemory each, address += 4
  kScratch,       // {address, value}: the scratch register's memory mirror
  kSwap,          // FrameTraceSwap + present + captures
  kReport,        // the periodic report (reads the renderer's statistics: R owns them)
  kFlush,         // EsperarSubidas at the end of a ring batch
  kVerify,        // {snapshot[words]} (words = payload bytes / 4): full P mirror, compared against R's
};

struct Cabecera {
  uint32_t tipo;   // Tipo
  uint32_t bytes;  // payload bytes (the record is padded to 8)
};

struct Vista {
  const Cabecera* cab = nullptr;
  const uint8_t* datos = nullptr;  // into the ring: valid until Soltar()
  uint32_t bytes = 0;
};

// Why P drained R (a barrier: the guest must not see progress before R recorded the draws before it).
enum RazonDrenaje : int {
  kDrenWaitRegMem = 0,  // WAIT_REG_MEM polls memory/registers R writes
  kDrenCondWrite,       // COND_WRITE's condition reads that memory too
  kDrenInterrupt,       // PM4_INTERRUPT tells the guest the GPU reached this point
  kDrenRingReset,       // InitializeRingBuffer: finish the old ring's work first
  // fc3_dk_anillo_espera_selectiva (Claude 2026-11-21, P2 of the FPS plan): a WAIT_REG_MEM / COND_WRITE on
  // memory drains R only up to the last queued record that writes that word; with none queued (or a
  // register poll, which P's own mirror answers) it does not drain at all (counted, 0 ms).
  kDrenEsperaParcial,   // drained up to the last pending write of the polled word
  kDrenEsperaSaltada,   // no pending write to the polled word: no drain
  kDrenRazones,
};

class Cola {
 public:
  Cola() = default;
  Cola(const Cola&) = delete;
  Cola& operator=(const Cola&) = delete;
  ~Cola();

  bool Crear(uint32_t mb);  // power-of-two capacity; false (logged) on allocation failure

  // P side. Blocks while the record does not fit (backpressure). urgente wakes R at once (swap, report,
  // a barrier follows); otherwise R is woken when it sleeps or every 64 KB published.
  bool Empujar(Tipo tipo, const void* datos, uint32_t bytes, bool urgente = false);

  // R side. false on stop or timeout with nothing queued. The view lives until Soltar().
  bool Sacar(Vista& v, uint32_t espera_ms);
  void Soltar();
  bool Vacia() const;

  // P side: waits until R consumed everything queued (R keeps recording; this is not a GPU wait).
  // false if `seguir` went false or the queue was stopped. Counted per reason.
  bool Drenar(int razon, const std::atomic<bool>& seguir);
  // P side: waits until R consumed the queue up to byte position `pos` (a value of Escrito()).
  bool DrenarHasta(uint64_t pos, int razon, const std::atomic<bool>& seguir);
  // P side: the producer position after the last record pushed (the end of that record).
  uint64_t Escrito() const { return w_.load(std::memory_order_relaxed); }
  bool Consumido(uint64_t pos) const { return r_.load(std::memory_order_acquire) >= pos; }
  void ContarDrenaje(int razon);  // a drain decision that did not wait (kDrenEsperaSaltada)

  void Parar();      // shutdown: Empujar fails, Sacar still drains what is queued, waiters wake
  void Despertar();  // re-check the wait predicates (the verification fallback handshake)

  void AcumularEjecucion(uint64_t ns);  // R busy time, for the report
  void Informe(double fotogramas);

 private:
  void AvisarVacio();  // under no lock: wakes P if it waits for space or a drain

  uint8_t* buf_ = nullptr;
  uint64_t cap_ = 0;  // power of two
  // Monotonic byte counters; the ring offset is counter & (cap_ - 1). Separate cache lines: P writes w_,
  // R writes r_, each reads the other's.
  alignas(64) std::atomic<uint64_t> w_{0};
  alignas(64) std::atomic<uint64_t> r_{0};
  uint64_t actual_ = 0;      // consumer only: total bytes of the record last handed out
  uint64_t desde_aviso_ = 0; // producer only: w_ at the last wakeup of R

  std::mutex m_;
  std::condition_variable hay_, vacio_;
  std::atomic<bool> r_duerme_{false}, p_espera_{false}, drenando_{false}, parada_{false};
  std::atomic<uint64_t> objetivo_{0};  // the position a drain waits for (valid while drenando_)

  // Telemetry (relaxed: read by the report, written by the owning side).
  std::atomic<uint64_t> registros_{0}, bytes_{0}, prof_max_{0};
  std::atomic<uint64_t> esperas_p_{0}, ns_p_{0};        // P blocked on a full queue
  std::atomic<uint64_t> esperas_r_{0}, ns_r_{0};        // R idle, nothing queued
  std::atomic<uint64_t> ns_r_trabajo_{0};               // R executing records
  std::atomic<uint64_t> drenajes_[kDrenRazones]{};
  std::atomic<uint64_t> ns_drenajes_[kDrenRazones]{};
};

}  // namespace rex::x360::anillo