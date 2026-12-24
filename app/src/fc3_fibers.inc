// Guest fibers on host fibers: the hook of the statically linked XAPI SwitchToFiber (fc4-switch: moved here from
// fc3_debug_hooks.cpp unchanged, with the guest addresses as parameters so the same code serves FC3 and FC4).
// Before including, define:
//   FC3_FIBER_SWITCH       sub_<SwitchToFiber body>   (no prologue, copies 128 VMX registers)
//   FC3_FIBER_SWITCH_IMP   __imp__sub_<same>
//   FC3_FIBER_START        sub_<fiber start thunk>     (CreateFiber stores it in the fiber's LR slot +28)
//   FC3_FIBER_START_ADDR   0x<same>
// FC3 (default.xex v0.0.0.4): 8363CE50 / 8363CE40. FC4 (game.xex v0.0.0.3): 83F4EAC0 / 83F4EAB0, found by masked
// byte match of FC3's routines (tools/match/match_fc3_functions.py, work/image/match-1.txt: one hit each, same
// +0x10 distance, CreateFiber 83F46000 and the call thunk 83F46140 at the same +0x140 as in FC3).
// The fiber layout (+28 LR, +48 r1, +152 r14..r31, [KTHREAD+356] = current fiber, KTHREAD = [r13+256]) is the
// XAPI's; the matched FC4 code is the same instruction stream, so the offsets are the same.
namespace {
inline uint32_t Fc3FiberLoad32(uint8_t* base, uint32_t addr) {
#if defined(_WIN32) || (defined(__APPLE__) && defined(__aarch64__))
  const uint32_t host_off = addr >= 0xE0000000u ? 0x1000u : 0u;
#else
  const uint32_t host_off = 0u;
#endif
  uint32_t v;
  __builtin_memcpy(&v, base + addr + host_off, sizeof(v));
  return __builtin_bswap32(v);
}
}  // namespace

REX_EXTERN(FC3_FIBER_SWITCH_IMP);
#if defined(_WIN32)
extern "C" REX_FUNC(FC3_FIBER_START);
void Fc3ArmAvBacktrace(uint8_t* host_base);  // fc3_crash_log.cpp (diagnostic)
namespace {
struct Fc3Fiber {
  void* host = nullptr;          // host fiber running this guest fiber
  PPCContext* ctx = nullptr;     // the context its frames use
  std::atomic<bool> running{false};
  uint8_t* base = nullptr;
  uint32_t last_os = 0;          // OS thread it last ran on (statistics)
};
std::mutex g_fiber_mutex;
std::unordered_map<uint32_t, Fc3Fiber*> g_fibers;  // guest fiber address -> host fiber
std::atomic<int> g_fiber_creates{0};
thread_local Fc3Fiber* t_switched_from = nullptr;  // marked not running by whoever runs next on this thread

void Fc3FiberArrived() {
  if (Fc3Fiber* prev = t_switched_from) {
    t_switched_from = nullptr;
    prev->running.store(false, std::memory_order_release);
  }
}

void WINAPI Fc3FiberStart(void* param) {
  auto* f = static_cast<Fc3Fiber*>(param);
  Fc3FiberArrived();
  FC3_FIBER_START(*f->ctx, f->base);  // never returns on the console (KeBugCheck after the start routine)
  REXLOG_ERROR("[fiber] start routine of a guest fiber returned; parking the host fiber");
  for (;;) ::Sleep(1000);
}

Fc3Fiber* Fc3FiberFor(uint32_t guest, PPCContext* ctx) {
  std::lock_guard lock(g_fiber_mutex);
  Fc3Fiber*& f = g_fibers[guest];
  if (!f) {
    f = new Fc3Fiber();
    f->ctx = ctx;
  }
  return f;
}
}  // namespace

REX_HOOK_RAW(FC3_FIBER_SWITCH) {
  const uint32_t in = ctx.r3.u32;
  const uint32_t out = Fc3FiberLoad32(base, Fc3FiberLoad32(base, ctx.r13.u32 + 256) + 356);
  if (!in || !out || in == out) {
    FC3_FIBER_SWITCH_IMP(ctx, base);
    return;
  }
  // The current host fiber is the outgoing guest fiber (a thread root becomes a host fiber on first use).
  if (!::IsThreadAFiber()) ::ConvertThreadToFiber(nullptr);
  Fc3ArmAvBacktrace(base);
  Fc3Fiber* self = Fc3FiberFor(out, &ctx);
  self->host = ::GetCurrentFiber();
  self->ctx = &ctx;
  self->base = base;
  self->running.store(true, std::memory_order_relaxed);

  // Saves the outgoing registers to [out], loads lr/cr/fpr/vmx of [in], sets [KTHREAD+356] = in and the
  // kernel stack pointers. The SDK's KeSetCurrentStackPointers keeps r1/r14..r31 (it assumes the switch never
  // happens), so take those from the incoming fiber's save area.
  FC3_FIBER_SWITCH_IMP(ctx, base);
  ctx.r1.u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + in + 48));
  for (int i = 0; i < 18; ++i) {
    (&ctx.r14)[i].u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + in + 152 + 8 * i));
  }

  Fc3Fiber* target;
  {
    std::lock_guard lock(g_fiber_mutex);
    auto it = g_fibers.find(in);
    target = it == g_fibers.end() ? nullptr : it->second;
  }
  if (!target || !target->host) {
    if (static_cast<uint32_t>(ctx.lr) != FC3_FIBER_START_ADDR) {
      REXLOG_ERROR("[fiber] switch to unknown guest fiber {:08X} with lr {:08X}: not started (no-op switch)",
                   in, static_cast<uint32_t>(ctx.lr));
      self->running.store(false, std::memory_order_relaxed);
      // Behave like the old workaround: stay on the outgoing fiber.
      for (int i = 0; i < 18; ++i) {
        (&ctx.r14)[i].u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + out + 152 + 8 * i));
      }
      ctx.r1.u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + out + 48));
      return;
    }
    target = Fc3FiberFor(in, nullptr);
    target->ctx = new PPCContext(ctx);
    target->base = base;
    target->running.store(true, std::memory_order_relaxed);
    // Recompiled guest code is stack hungry: reserve 16 MB, commit on demand.
    target->host = ::CreateFiberEx(256 * 1024, 16 * 1024 * 1024, 0, &Fc3FiberStart, target);
    const int n = g_fiber_creates.fetch_add(1) + 1;
    if (n <= 64) REXLOG_INFO("[fiber] #{} host fiber for guest fiber {:08X} (from {:08X})", n, in, out);
    if (!target->host) {
      REXLOG_ERROR("[fiber] CreateFiberEx failed ({})", ::GetLastError());
      std::abort();
    }
  } else {
    // A fiber that is still on its way out on another thread cannot be entered yet.
    bool expected = false;
    while (!target->running.compare_exchange_weak(expected, true, std::memory_order_acquire)) {
      expected = false;
      ::SwitchToThread();
    }
    if (target->ctx != &ctx) *target->ctx = ctx;
  }
  {
    // Statistics: switches, and resumes on another OS thread than the one the fiber last ran on.
    static std::atomic<uint64_t> switches{0}, migrations{0};
    static thread_local uint32_t t_os = ::GetCurrentThreadId();
    const uint64_t n = switches.fetch_add(1) + 1;
    if (target->last_os && target->last_os != t_os) migrations.fetch_add(1);
    target->last_os = t_os;
    if ((n & (n - 1)) == 0 && n >= 64)
      REXLOG_INFO("[fiber] {} switches, {} resumes on another thread", n, migrations.load());
  }
  t_switched_from = self;
  ::SwitchToFiber(target->host);
  // Back on this fiber: whoever switched here loaded our saved registers into our context.
  Fc3FiberArrived();
}
#else
// PROTOTYPE (2026-11-01, Switch): the same guest-fiber scheme as the _WIN32 block above, on the SDK's
// rex::thread::Fiber (sdk/src/core/fiber_switch.cpp: hand-written AArch64 context switch, no ucontext on Horizon).
// Differences from Windows: the host stack is a plain heap block (no reserve/commit split, no guard page), so its
// size is a fixed guess (kFiberStack) and an overflow would corrupt the heap silently; the number of fibers is
// logged to size it from evidence. Resuming a fiber on another OS thread keeps that thread's TLS (TPIDR is not
// swapped), as Windows fibers do.
#include <chrono>
#include <thread>
#include <rex/thread/fiber.h>
extern "C" REX_FUNC(FC3_FIBER_START);
namespace {
constexpr size_t kFiberStack = 4u << 20;
struct Fc3Fiber {
  rex::thread::Fiber* host = nullptr;  // host fiber running this guest fiber
  PPCContext* ctx = nullptr;           // the context its frames use
  std::atomic<bool> running{false};
  uint8_t* base = nullptr;
};
std::mutex g_fiber_mutex;
std::unordered_map<uint32_t, Fc3Fiber*> g_fibers;  // guest fiber address -> host fiber
std::atomic<int> g_fiber_creates{0};
thread_local Fc3Fiber* t_switched_from = nullptr;  // marked not running by whoever runs next on this thread

void Fc3FiberArrived() {
  if (Fc3Fiber* prev = t_switched_from) {
    t_switched_from = nullptr;
    prev->running.store(false, std::memory_order_release);
  }
}

void Fc3FiberStart(void* param) {
  auto* f = static_cast<Fc3Fiber*>(param);
  Fc3FiberArrived();
  FC3_FIBER_START(*f->ctx, f->base);  // never returns on the console (KeBugCheck after the start routine)
  REXLOG_ERROR("[fiber] start routine of a guest fiber returned; parking the host fiber");
  for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}

Fc3Fiber* Fc3FiberFor(uint32_t guest, PPCContext* ctx) {
  std::lock_guard lock(g_fiber_mutex);
  Fc3Fiber*& f = g_fibers[guest];
  if (!f) {
    f = new Fc3Fiber();
    f->ctx = ctx;
  }
  return f;
}
}  // namespace

REX_HOOK_RAW(FC3_FIBER_SWITCH) {
  const uint32_t in = ctx.r3.u32;
  const uint32_t out = Fc3FiberLoad32(base, Fc3FiberLoad32(base, ctx.r13.u32 + 256) + 356);
  if (!in || !out || in == out) {
    FC3_FIBER_SWITCH_IMP(ctx, base);
    return;
  }
  // The current host fiber is the outgoing guest fiber (a thread root becomes a host fiber on first use).
  if (!rex::thread::Fiber::Current()) rex::thread::Fiber::ConvertCurrentThread();
  Fc3Fiber* self = Fc3FiberFor(out, &ctx);
  self->host = rex::thread::Fiber::Current();
  self->ctx = &ctx;
  self->base = base;
  self->running.store(true, std::memory_order_relaxed);

  // Saves the outgoing registers to [out], loads lr/cr/fpr/vmx of [in]; r1/r14..r31 from [in]'s save area
  // (see the _WIN32 block).
  FC3_FIBER_SWITCH_IMP(ctx, base);
  ctx.r1.u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + in + 48));
  for (int i = 0; i < 18; ++i) {
    (&ctx.r14)[i].u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + in + 152 + 8 * i));
  }

  Fc3Fiber* target;
  {
    std::lock_guard lock(g_fiber_mutex);
    auto it = g_fibers.find(in);
    target = it == g_fibers.end() ? nullptr : it->second;
  }
  if (!target || !target->host) {
    if (static_cast<uint32_t>(ctx.lr) != FC3_FIBER_START_ADDR) {
      REXLOG_ERROR("[fiber] switch to unknown guest fiber {:08X} with lr {:08X}: not started (no-op switch)",
                   in, static_cast<uint32_t>(ctx.lr));
      self->running.store(false, std::memory_order_relaxed);
      for (int i = 0; i < 18; ++i) {
        (&ctx.r14)[i].u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + out + 152 + 8 * i));
      }
      ctx.r1.u64 = __builtin_bswap64(*reinterpret_cast<uint64_t*>(base + out + 48));
      return;
    }
    target = Fc3FiberFor(in, nullptr);
    target->ctx = new PPCContext(ctx);
    target->base = base;
    target->running.store(true, std::memory_order_relaxed);
    target->host = rex::thread::Fiber::Create(kFiberStack, &Fc3FiberStart, target);
    const int n = g_fiber_creates.fetch_add(1) + 1;
    if (n <= 64 || (n & (n - 1)) == 0)
      REXLOG_INFO("[fiber] #{} host fiber ({} KiB stack) for guest fiber {:08X} (from {:08X})", n,
                  kFiberStack >> 10, in, out);
  } else {
    // A fiber that is still on its way out on another thread cannot be entered yet.
    bool expected = false;
    while (!target->running.compare_exchange_weak(expected, true, std::memory_order_acquire)) {
      expected = false;
      std::this_thread::yield();
    }
    if (target->ctx != &ctx) *target->ctx = ctx;
  }
  {
    static std::atomic<uint64_t> switches{0};
    const uint64_t n = switches.fetch_add(1) + 1;
    if ((n & (n - 1)) == 0 && n >= 64) REXLOG_INFO("[fiber] {} switches", n);
  }
  t_switched_from = self;
  rex::thread::Fiber::SwitchTo(target->host);
  // Back on this fiber: whoever switched here loaded our saved registers into our context.
  Fc3FiberArrived();
}
#endif
