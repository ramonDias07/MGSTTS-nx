// Fase 43: on-demand CPU clock boost, copied from the X-Men Origins: Wolverine port (xmow_cpu_clock.cpp, 0.1.35e, CPU part only).
// Fase 117 (2026-12-12): the CPU boost follows the CPU LOAD (gears2-nx gow2_clock.cpp).
// Fase 124 (2026-12-15): the full clock module of the ports, copied item by item from ds1-nx's ds1_clock.cpp (itself
// LP3's lp3::clock, XMOW's xmow_cpu_clock / xmow_gpu_boost), with LP3 t92's ~24 fps rule (modelo-menu-port LEIA-ME
// "CPU BOOST / GPU BOOST UP TO"). Plain libnx: no rex cvars (the menu calls mgs_clock_config), no REXLOG (stderr).
//
//  CPU BOOST UP TO (0 / 1224 / 1428 / 1581 / 1785 MHz, clkrst):
//   - the load is the busiest of the application's three cores: one tiny sampler thread pinned to each core reads that
//     core's idle ticks (svcGetInfo IdleTickCount answers only for the caller's own core) every 0.1 s;
//   - at the base clock, 1 s with the busiest core at >= 90 % starts the boost (up to the ceiling);
//  GPU BOOST UP TO (0 / 614 / 768 MHz, never above 768, clkrst):
//   - the load is the driver's own counter (nvhost-ctrl-gpu NVGPU_GPU_IOCTL_PMU_GET_GPU_LOAD, what status overlays show);
//   - at the base clock, 1 s at >= 99 % starts the boost;
//  Both:
//   - a frame-rate average below ~24 fps for 1 s also starts the boost when that unit is at >= 70 % (Fase 126; LP3 t92 had any load);
//   - every 3 s of boost the load is checked again by the rule of three: load at the ceiling x ceiling / base below the
//     start threshold = the base clock copes: back to the base; below ~24 fps it stays only while the unit is at >= 70 %;
//   - while the CPU boost is on the CPU rate is read (and set again when it moved) every 0.05 s; the GPU every 0.1 s;
//   - another clock tool (sys-clk / HorizonOC) seen 3 times in 30 s pauses that boost (it keeps its clock) until the
//     ceiling is changed in the menu;
//   - with no load measure the old MGS frame-rate rule is used: the presented-frame average above 40.8 ms (PAL 25 fps
//     gameplay) or the game's late rule of Fase 50 (4+ late of the last 16 game frames), 0.25 s to start, at least 5 s on,
//     off after 5 s without need;
//   - the base rates come back when the ceiling is set to 0, on focus loss (mgs_clock_focus(0)) and at exit.
//  OFFICIAL GPU BOOST: the official apm 460.8 MHz handheld profile (apm_nx.cpp), docked it does nothing (comes back on
//   undocking); applied / restored on its own pthread, never on the render thread. BOOST WITH RAM 1600: the profile with
//   EMC 1600 is tried first (fixes audio crackle at stock CPU); changing it while on restores and applies again.
//
// appletSetCpuBoostMode (FastLoad) is NOT used: it drops the GPU to 76.8 MHz. Every clkrst call is initialize / open /
// call / close / exit (no session is kept open: pcv session pool exhaustion, 2011-0102). The worker is a pthread
// (std::thread::detach fails with ENOSYS on this libnx). config/no_cpu_boost (sdmc:/switch/MGSTTS/config/no_cpu_boost)
// forces CPU BOOST to 0 (old test presets); it is read once, when the worker starts.
//
// ---- C API (extern "C"; declare these in the caller) ----
//   void mgs_clock_config(int cpu_mhz, int gpu_mhz, int official_gpu_boost, int ram1600);
//        Live; any thread, any time (before or after the worker starts). cpu_mhz: 0 / 1224 / 1428 / 1581 / 1785,
//        gpu_mhz: 0 / 614 / 768 (any other value becomes the nearest allowed one), official_gpu_boost and ram1600: 0 / 1.
//        Defaults when never called: 1785, 614, 1, 1.
//   int  mgs_clock_cpu_active(void);   1 while the CPU boost is on (menu "(ACTIVE)")
//   int  mgs_clock_gpu_active(void);   1 while the GPU boost (clkrst UP TO) is on
//   int  mgs_clock_cpu_paused(void);   1 while CPU BOOST is paused by another clock tool (optional, menu "(PAUSED)")
//   int  mgs_clock_gpu_paused(void);   same for GPU BOOST (optional)
//   int  mgs_clock_official_active(void);  1 while the official 460.8 MHz profile is applied (optional)
//   void mgs_clock_focus(int focused); optional: 0 on focus loss (HOME) gives the base rates back, 1 when back
//   void mgs_clock_note_present(void); once per presented game frame (menu_nx.cpp NotePresent); starts the worker
//   void mgs_clock_note_late(int late); once per game frame from the frame rule (hle_native.c, Fase 50)
//   void mgs_clock_shutdown(void);     at exit (also registered with atexit)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

#include <pthread.h>
#include <unistd.h>

#include <switch.h>

// apm_nx.cpp (copied from the SDK's switch_apm.cpp).
extern "C" {
int MgsClkRead(uint32_t* cpu_hz, uint32_t* gpu_hz, uint32_t* emc_hz);  // emc_hz may be null
int MgsClkSet(int which, uint32_t hz);                                  // 0 CPU, 1 GPU, 2 EMC; 1 = accepted
void MgsApmRequestGpuMhz(int mhz);
void MgsApmAllowRam1600(int allow);
void MgsApmApply(void);
void MgsApmWatch(void);
int MgsApmRestore(void);
int MgsApmActive(void);
int MgsDocked(void);
int mgs_game_interval(void) __attribute__((weak));   // Fase 130 (hle_native.c): 1 = the game wants 50 fps
}

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kAllowed[] = {0, 1224, 1428, 1581, 1785};
constexpr int kAllowedGpu[] = {0, 614, 768};
constexpr uint32_t kTolHz = 5000000u;              // 5 MHz: the clock tables round differently
constexpr int64_t kOtherWindowNs = 30000000000LL;  // 30 s
constexpr size_t kOthersToPause = 3;               // another tool seen this many times in the window: pause
// appletSetCpuBoostMode(FastLoad) (deko3d while a draw waits on a shader compile, in other ports) drops the GPU to
// 76.8 MHz: below this the reading is the system's temporary one: no boost starts from it, never counts as a tool.
constexpr uint32_t kGpuFloorHz = 300000000u;
constexpr int64_t kTickActiveNs = 250000000LL;     // 0.25 s while a ceiling is on (load check)
constexpr int64_t kTickBoostNs = 100000000LL;      // 0.1 s while only the GPU boost is on
constexpr int64_t kTickCpuBoostNs = 50000000LL;    // 0.05 s while the CPU boost is on (CPU-only read)
constexpr int64_t kTickOffNs = 1000000000LL;       // 1 s with both ceilings off (official GPU boost probe only)
constexpr int64_t kGpuCheckNs = 100000000LL;       // the GPU rate is read at most every 0.1 s
constexpr int64_t kProbeNs = 1000000000LL;         // official GPU boost / EMC watchdog checked every 1 s
constexpr int64_t kBetweenLogsNs = 5000000000LL;   // at most one change line per 5 s
constexpr int64_t kGapNs = 3000000000LL;           // ticks further apart than this: the console slept (resume)
// The load rule.
constexpr double kLoadPct = 99.0;                  // GPU: saturated
constexpr double kGpuHoldPct = 75.0;               // Fase 135: a GPU boost ends below this (scaled to the base clock), not at 99 %
constexpr int64_t kFastNs = 1500000000LL;          // Fase 135: after a GPU rate change the CPU rate is checked every 10 ms for 1.5 s
constexpr int64_t kTickFastNs = 10000000LL;
constexpr int64_t kRealNs = 250000000LL;           // Fase 135: real CPU rate measured every 0.25 s while boosted
constexpr double kRealLow = 0.97;                  // below 97 % of what was set = low
constexpr double kCpuLoadPct = 90.0;               // CPU: busiest core at 90 % (ports' rule since 12/12)
// Fase 151: once on, the CPU boost only goes off below this load (at the base clock), same as kGpuHoldPct.
constexpr double kCpuHoldPct = 75.0;
constexpr int64_t kStartWinNs = 1000000000LL;      // 1 s at the load starts a boost
constexpr int64_t kCheckNs = 3000000000LL;         // a boost is checked again every 3 s
constexpr int kCores = 3;                          // the cores an application runs on
constexpr int64_t kSamplerNs = 100000000LL;        // each core's idle ticks read every 0.1 s
// Frame rate.
constexpr float kAlpha = 0.2f;                     // ~8 frames
constexpr float kBudgetMs = 40.0f;                 // MGS PAL gameplay: 25 fps
constexpr float kLimitMs = kBudgetMs * 1.02f;      // fase44: 40.8 ms (below ~24.5 fps): the no-measure fallback
constexpr float kLowMs = 1000.0f / 24.0f;          // LP3 t92: below ~24 fps starts a boost whatever the load
// Fase 126 (MGS, 16/12 test: GPU boosted at 0-3% load, boost on 53% of the time in the Ocelot fight): below ~24 fps only
// starts or holds the boost of a unit that is really loaded (>= 70%, scaled to the base clock); a slow frame caused by the
// other unit, or by the game itself, no longer keeps both clocks up.
constexpr double kLowNeedPct = 70.0;
// Fase 130 (16/12, user: a scene at ~32 fps on the base clock runs a locked 50 fps at 1785 MHz, yet the busiest core
// read only 60-77 %: the game thread and the draw thread wait on each other, so no core reaches 90 %). While the game
// asks for 50 fps (interval 1) and the frame average stays above kShortMs for 1 s, a CPU load of kCpuShortPct is
// enough to start the CPU boost; once started that way it holds while the load scaled to the base clock stays at
// kCpuShortHoldPct (no on/off cycle when 50 fps brings the measured load down).
constexpr float kShortMs = 22.0f;                  // below ~45 fps
constexpr double kCpuShortPct = 50.0;
constexpr double kCpuShortHoldPct = 55.0;
// FASE 171 (23/12, user: after the boost goes off in a light scene the fps drops before it comes back). The game's
// own steps running late (logic2x.c: 5 % slower than a field) for kQuickNs, with the busiest core at kCpuShortPct,
// starts the CPU boost without waiting the whole second; and a boost never ends while the steps are late.
constexpr int64_t kQuickNs = 300000000LL;
extern "C" __attribute__((weak)) int mgs_logic2x_late_ms(void) { return 0; }
// Fase 143/144 (18/12): the ninja explosions ran 38-43 fps with the GPU at 97 % on 460 MHz and no boost (start needed
// 99 % for a whole second). Fase 144 (user): GPU load >= kGpuShortPct for 1 s starts it, no fps condition.
// The end rule is unchanged (kGpuHoldPct 75 % scaled to the base clock).
constexpr double kGpuShortPct = 85.0;
constexpr float kMaxSampleMs = 250.0f;             // one stall (loading, sleep) must not swamp the average
constexpr int64_t kNeedNs = 250000000LL;           // fallback: need must last this long to start a boost
constexpr int64_t kBoostMinNs = 5000000000LL;      // fase44: a fallback boost stays at least 5 s
constexpr int64_t kNoNeedNs = 5000000000LL;        // fase44: and ends after 5 s without need
constexpr int64_t kSummaryNs = 5000000000LL;       // counters line every 5 s

// Config (mgs_clock_config), already normalized.
std::atomic<int> g_cfg_cpu{1785};
std::atomic<int> g_cfg_gpu{614};
std::atomic<int> g_cfg_official{1};
std::atomic<int> g_cfg_ram1600{1};
std::atomic<bool> g_no_cpu_file{false};  // config/no_cpu_boost present: CPU BOOST forced to 0

std::atomic<int> g_state{0};  // 0 = not started, 1 = starting, 2 = running, 3 = failed (no worker)
std::atomic<bool> g_exit{false};
std::atomic<bool> g_atexit{false};
std::atomic<bool> g_released{false};  // focus away: the worker sets nothing
std::atomic<bool> g_active_pub{false};
std::atomic<bool> g_paused_pub{false};
std::atomic<bool> g_gpu_active_pub{false};
std::atomic<bool> g_gpu_paused_pub{false};
std::atomic<uint32_t> g_resets_cpu{0};  // times the CPU rate was found moved and set again
std::atomic<uint32_t> g_resets_gpu{0};

// Frame-rate inputs (presenting thread / guest thread), read by the worker.
std::atomic<int64_t> g_last_present_ns{0};
std::atomic<float> g_avg_ms{0.0f};
std::atomic<int64_t> g_need_since{0};  // average above kLimitMs since, 0 = no need (fallback)
bool g_cpu_short_boost = false;          // Fase 130: the CPU boost was started by the short rule
std::atomic<int64_t> g_short_since{0};   // Fase 130: game at interval 1 and average above kShortMs since, 0 = no
std::atomic<int64_t> g_low_since{0};   // average above kLowMs (below ~24 fps) since, 0 = not low
// Fase 50: the game's own late rule (frame rule at 0x7F12804C: late = fields counted >= interval). Gameplay targets 1 field
// (60/50 fps), so a 30 fps frame is half speed while the 40 ms average never fires. Need = 4+ late of the last 16 frames.
std::atomic<int64_t> g_late_since{0};

int64_t NowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }

int WantCpu() { return g_no_cpu_file.load(std::memory_order_relaxed) ? 0 : g_cfg_cpu.load(std::memory_order_relaxed); }
int WantGpu() { return g_cfg_gpu.load(std::memory_order_relaxed); }

// The frame-rate need of the fallback: the 40.8 ms average or the late rule, whichever started first; 0 = no need.
int64_t NeedSince() {
  const int64_t a = g_need_since.load(std::memory_order_relaxed);
  const int64_t b = g_late_since.load(std::memory_order_relaxed);
  return a == 0 ? b : (b == 0 ? a : std::min(a, b));
}

// Time-weighted average of a load (%).
struct LoadAcc {
  double sum = 0.0;
  int64_t t = 0;
  void Add(double v, int64_t dt) {
    sum += v * double(dt);
    t += dt;
  }
  double Avg() const { return t > 0 ? sum / double(t) : -1.0; }
  void Reset() {
    sum = 0.0;
    t = 0;
  }
};

std::mutex g_lock;  // guards `g`, `gg` and every clkrst call of the worker and of the shutdown / release
struct State {
  bool held = false;     // we took the CPU rate (orig is the one to give back)
  uint32_t orig_hz = 0;
  int set_mhz = 0;       // the rate we asked for last (MHz), 0 = none
  int last_want = -1;    // CPU ceiling at the last tick
  bool paused = false;
  std::vector<int64_t> others;  // ns of the changes to a value that is not the base
  std::vector<int64_t> all;     // ns of every change away from what we set
  bool dock_known = false;
  bool dock = false;
  int64_t last_tick_ns = 0;
  int64_t last_log_ns = 0;
  bool boost = false;    // false = IDLE: the base rate, the port touches nothing
  int64_t boost_since_ns = 0;
  int64_t last_need_ns = 0;
  LoadAcc acc;           // the load since the last decision
  LoadAcc win;           // the load over the 5 s summary window
  int64_t boost_acc_ns = 0;  // time in BOOST in the current window
  int64_t window_start_ns = 0;
  uint32_t transitions = 0;  // CPU and GPU boost on / off in the current window
  uint32_t resets_cpu_start = 0;
  uint32_t resets_gpu_start = 0;
} g;

// The GPU boost state, independent of the CPU one (own base, timers and pause). Guarded by g_lock.
struct GpuState {
  bool boost = false;
  uint32_t base_hz = 0;  // the GPU rate read when the boost started (given back at the end)
  int set_mhz = 0;       // ceiling asked for
  int last_want = -1;
  bool paused = false;
  std::vector<int64_t> others;
  std::vector<int64_t> all;
  bool dock_known = false;
  bool dock = false;
  int64_t boost_since_ns = 0;
  int64_t last_need_ns = 0;
  int64_t last_read_ns = 0;
  LoadAcc acc;
  LoadAcc win;
  int64_t boost_acc_ns = 0;
} gg;

// ---- load measures ----
struct CoreSample {
  std::atomic<uint64_t> tick{0};
  std::atomic<uint64_t> idle{0};
};
CoreSample g_core[kCores];
struct CoreLast {
  uint64_t tick = 0, idle = 0;
};
CoreLast g_core_last[kCores];     // worker only
int g_cpu_measure = 0;            // 0 not known yet, 1 ok, -1 none (worker only)
int64_t g_cpu_measure_since = 0;
int g_gpu_measure = 0;            // 0 not opened yet, 1 ok, -1 none (worker only)
Thread g_sampler[kCores];
u32 g_nv_fd = 0;

void SamplerMain(void* arg) {
  const int c = int(reinterpret_cast<intptr_t>(arg));
  while (!g_exit.load(std::memory_order_relaxed)) {
    u64 idle = 0;
    if (R_SUCCEEDED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE, UINT64_MAX))) {
      g_core[c].idle.store(idle, std::memory_order_relaxed);
      g_core[c].tick.store(svcGetSystemTick(), std::memory_order_release);
    }
    svcSleepThread(kSamplerNs);
  }
}

void StartSamplers() {
  for (int c = 0; c < kCores; ++c) {
    // Priority 0x20 (above the game's 0x2A / 0x2C): a few microseconds every 0.1 s, so a busy core still gets its reading.
    Result rc = threadCreate(&g_sampler[c], SamplerMain, reinterpret_cast<void*>(intptr_t(c)), nullptr, 0x4000, 0x20, c);
    if (R_SUCCEEDED(rc)) rc = threadStart(&g_sampler[c]);
    if (R_FAILED(rc)) std::fprintf(stderr, "[clock] CPU load sampler on core %d did not start (0x%X)\n", c, unsigned(rc));
  }
}

// The busiest core's busy share (%) since the previous call; -2 = measured, but no new reading since the previous call
// (counts as measured: LP3 t91); -1 = no measure (the frame-rate fallback).
double SampleCpuLoad(int64_t now) {
  if (g_cpu_measure < 0) return -1.0;
  double best = -1.0;
  for (int c = 0; c < kCores; ++c) {
    uint64_t t = g_core[c].tick.load(std::memory_order_acquire);
    uint64_t i = g_core[c].idle.load(std::memory_order_relaxed);
    if (g_core[c].tick.load(std::memory_order_acquire) != t) {  // written in between: read again
      t = g_core[c].tick.load(std::memory_order_acquire);
      i = g_core[c].idle.load(std::memory_order_relaxed);
    }
    if (t == 0) continue;
    CoreLast& last = g_core_last[c];
    if (last.tick == 0 || t < last.tick || i < last.idle) {
      last.tick = t;
      last.idle = i;
      continue;
    }
    if (t == last.tick) continue;  // no new reading yet
    const double busy = 100.0 * (1.0 - double(i - last.idle) / double(t - last.tick));
    best = std::max(best, std::clamp(busy, 0.0, 100.0));
    last.tick = t;
    last.idle = i;
  }
  if (g_cpu_measure == 0) {
    if (g_cpu_measure_since == 0) g_cpu_measure_since = now;
    if (best >= 0.0) {
      g_cpu_measure = 1;
      std::fprintf(stderr, "[clock] CPU load measure: per-core idle ticks OK (busiest core %.0f%%)\n", best);
    } else if (now - g_cpu_measure_since > 3000000000LL) {
      g_cpu_measure = -1;
      std::fprintf(stderr, "[clock] CPU load measure: NONE (no idle ticks in 3 s): CPU BOOST follows the frame rate\n");
    }
  }
  if (best < 0.0 && g_cpu_measure >= 0) return -2.0;
  return best;
}

// NVGPU_GPU_IOCTL_PMU_GET_GPU_LOAD. FASE 196: written in two halves because the PAL -> US converter took the whole number for a
// game address and changed it, so the US version never had a GPU load and its GPU boost followed the frame rate.
constexpr u32 kNvGpuGetLoad = (0x8004u << 16) | 0x4715u;

// The GPU load (%) from the driver; -1 = no measure.
double SampleGpuLoad() {
  if (g_gpu_measure < 0) return -1.0;
  if (g_gpu_measure == 0) {
    Result rc = nvInitialize();  // reference counted: deko3d holds it already
    if (R_SUCCEEDED(rc)) {
      rc = nvOpen(&g_nv_fd, "/dev/nvhost-ctrl-gpu");
      if (R_FAILED(rc)) nvExit();
    }
    if (R_FAILED(rc)) {
      g_gpu_measure = -1;
      std::fprintf(stderr, "[clock] GPU load measure: NONE (nvhost-ctrl-gpu 0x%X): GPU BOOST follows the frame rate\n",
                   unsigned(rc));
      return -1.0;
    }
    g_gpu_measure = 1;
  }
  u32 load = 0;  // per mille
  const Result rc = nvIoctl(g_nv_fd, kNvGpuGetLoad, &load);
  if (R_FAILED(rc)) {
    std::fprintf(stderr, "[clock] GPU load measure: NONE (PMU_GET_GPU_LOAD 0x%X): GPU BOOST follows the frame rate\n",
                 unsigned(rc));
    nvClose(g_nv_fd);
    nvExit();
    g_gpu_measure = -1;
    return -1.0;
  }
  static bool said = false;
  if (!said) {
    said = true;
    std::fprintf(stderr, "[clock] GPU load measure: driver counter OK (%.1f%%)\n", load / 10.0);
  }
  return std::min(100.0, load / 10.0);
}

// A value that is not allowed becomes the nearest allowed one.
template <size_t N>
int NearestOf(const int (&list)[N], int asked) {
  int best = 0;
  int64_t dist = INT64_MAX;
  for (const int p : list) {
    const int64_t d = std::llabs(int64_t(asked) - int64_t(p));
    if (d < dist) {
      dist = d;
      best = p;
    }
  }
  return best;
}

bool SetCpu(uint32_t hz) { return MgsClkSet(0, hz) != 0; }
// Fase 135: on the console the system puts the CPU back to its base rate whenever the GPU rate changes (fase133 log: every CPU
// re-set sits next to a GPU boost on / off). The time of the change makes the worker re-set the CPU at once and look often.
int64_t g_gpu_set_ns = 0;  // worker / g_lock
bool SetGpu(uint32_t hz) {
  g_gpu_set_ns = NowNs();
  return MgsClkSet(1, hz) != 0;
}

// Fase 135: the rate the cores really run at (clkrst answers with the rate that was ASKED for). 32768 dependent adds take
// 32768 cycles; the best of 5 runs drops the ones that were interrupted. ~0.1 ms in all.
double RealCpuMhz() {
  double best = 0.0;
  for (int r = 0; r < 5; ++r) {
    uint64_t x = 0, n = 512, t0, t1;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0\n\tisb" : "=r"(t0));
    __asm__ volatile("1:\n\t.rept 64\n\tadd %0, %0, #1\n\t.endr\n\tsubs %1, %1, #1\n\tb.ne 1b" : "+r"(x), "+r"(n) : : "cc");
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t1));
    if (t1 > t0) best = std::max(best, 32768.0 * 19.2 / double(t1 - t0));
  }
  return best;
}
struct RealStat {
  int64_t last_ns = 0, kick_ns = 0;
  double mn = 0, mx = 0, sum = 0;
  unsigned n = 0, low = 0, run = 0, kicks = 0, useless = 0;
  bool judge = false;
  double before = 0;
} g_real;
bool Docked() { return MgsDocked() != 0; }

// The CPU rate alone: one clkrst session instead of two (the 0.05 s check while the CPU boost is on).
uint32_t ReadCpuOnly() {
  if (R_FAILED(clkrstInitialize())) return 0;
  u32 hz = 0;
  ClkrstSession ses{};
  if (R_SUCCEEDED(clkrstOpenSession(&ses, PcvModuleId_CpuBus, 3))) {
    if (R_FAILED(clkrstGetClockRate(&ses, &hz))) hz = 0;
    clkrstCloseSession(&ses);
  }
  clkrstExit();
  return hz;
}

// Clocks read at most once per tick, only when a path needs them.
struct Reads {
  bool done = false, cpu_done = false;
  uint32_t cpu = 0, gpu = 0;
  void Read() {  // both (2 sessions)
    if (done) return;
    done = cpu_done = true;
    MgsClkRead(&cpu, &gpu, nullptr);
  }
  void ReadCpu() {  // the CPU only (1 session)
    if (cpu_done) return;
    cpu_done = true;
    cpu = ReadCpuOnly();
  }
};

bool Near(uint32_t a, uint32_t b) { return (a > b ? a - b : b - a) <= kTolHz; }

void Prune(std::vector<int64_t>& v, int64_t now) {
  v.erase(std::remove_if(v.begin(), v.end(), [now](int64_t t) { return now - t > kOtherWindowNs; }), v.end());
}

// A line for a real CPU change, at most one per 5 s (the pause line does not use this).
void LogChange(int64_t now, uint32_t before_hz, int new_mhz, const char* why, bool ok) {
  if (g.last_log_ns != 0 && now - g.last_log_ns < kBetweenLogsNs) return;
  g.last_log_ns = now;
  if (ok) {
    std::fprintf(stderr, "[clock] cpu %u -> %d MHz (%s; %u re-sets so far)\n", before_hz / 1000000u, new_mhz, why,
                 g_resets_cpu.load(std::memory_order_relaxed));
  } else {
    std::fprintf(stderr, "[clock] cpu %u -> %d MHz (%s): clkrst REFUSED the rate\n", before_hz / 1000000u, new_mhz, why);
  }
}

// The CPU part of a tick. Holds g_lock. `load`: the busiest core's load over `dt`, -2 = no new reading this tick,
// -1 = no measure.
void TickCpu(int want, int64_t now, int64_t dt, bool gap, Reads& reads, double load) {
  if (want != g.last_want) {
    g.last_want = want;
    g.paused = false;  // the pause ends only when the ceiling changes
    g_paused_pub.store(false);
    g.others.clear();
    g.all.clear();
    g.acc.Reset();
  }

  if (want == 0) {
    if (g.held) {
      if (!g.paused && g.orig_hz != 0) {
        const bool ok = SetCpu(g.orig_hz);
        std::fprintf(stderr, "[clock] cpu boost off (set to 0) -> %u MHz%s\n", g.orig_hz / 1000000u, ok ? "" : " REFUSED");
      }
      g.held = false;
      g.set_mhz = 0;
      if (g.boost) ++g.transitions;
    }
    g.boost = false;
    g_active_pub.store(false);
    return;
  }
  if (g.paused) return;

  const bool measured = load >= 0.0 || load < -1.5;   // Fase 133: -2 = measured, no new reading this tick (was read as "no measure": the old frame rule ended the boost every ~5 s)
  if (gap) {
    g.acc.Reset();
  } else if (load >= 0.0) {
    g.acc.Add(load, dt);
    g.win.Add(load, dt);
  }

  if (!g.boost) {
    // IDLE -> BOOST: 1 s at the load on the base clock, or 1 s below ~24 fps (or, with no measure, the old frame rule).
    double avg = -1.0;
    bool low_start = false;
    if (measured) {
      const bool quick = g.acc.t >= kQuickNs && mgs_logic2x_late_ms() * 1000000LL >= kQuickNs && g.acc.Avg() >= kCpuShortPct;   // FASE 171
      if (!quick && g.acc.t < kStartWinNs) return;
      avg = g.acc.Avg();
      g.acc.Reset();
      const int64_t low = g_low_since.load(std::memory_order_relaxed);
      low_start = low != 0 && now - low >= kStartWinNs;
      const int64_t sh = g_short_since.load(std::memory_order_relaxed);   // Fase 130
      const bool short_start = sh != 0 && now - sh >= kStartWinNs && avg >= kCpuShortPct;
      if (avg < kCpuLoadPct && !(low_start && avg >= kLowNeedPct) && !short_start && !quick) return;   // Fase 126
      g_cpu_short_boost = (short_start || quick) && avg < kCpuLoadPct;
      if (quick && !short_start && avg < kCpuLoadPct) std::fprintf(stderr, "[clock] FASE 171 quick start: game steps late for %d ms\n", mgs_logic2x_late_ms());
    } else {
      const int64_t since = NeedSince();
      if (since == 0 || now - since < kNeedNs) return;
    }
    reads.ReadCpu();
    const uint32_t cpu = reads.cpu;
    if (cpu == 0 || cpu + kTolHz >= uint32_t(want) * 1000000u) return;  // nothing to do at or above the ceiling
    g.boost = true;
    g.boost_since_ns = now;
    g.last_need_ns = now;
    g.held = true;
    g.orig_hz = cpu;
    g.set_mhz = 0;
    g.acc.Reset();
    ++g.transitions;
    g_active_pub.store(true);
    if (avg >= 0.0) {
      std::fprintf(stderr, "[clock] cpu boost on (busiest core %.1f%% at %u MHz for 1 s%s; avg frame %.1f ms) -> %d MHz\n",
                   avg, cpu / 1000000u, low_start ? ", below ~24 fps" : g_cpu_short_boost ? ", game wants 50 fps and is below ~45" : "", g_avg_ms.load(std::memory_order_relaxed),
                   want);
    } else {
      std::fprintf(stderr, "[clock] cpu boost on (no load measure; avg frame %.1f ms) -> %d MHz (base %u MHz)\n",
                   g_avg_ms.load(std::memory_order_relaxed), want, cpu / 1000000u);
    }
  } else {
    // BOOST: checked every 3 s. The load at the ceiling scaled to the base clock still saturated, or below ~24 fps = stay.
    bool end = false;
    double avg = -1.0, eq = -1.0;
    if (measured) {
      if (g.acc.t >= kCheckNs) {
        avg = g.acc.Avg();
        g.acc.Reset();
        const double base_mhz = double(g.orig_hz) / 1e6;
        eq = base_mhz > 0.0 ? avg * double(want) / base_mhz : 0.0;
        end = eq < kCpuHoldPct && !(g_low_since.load(std::memory_order_relaxed) != 0 && eq >= kLowNeedPct)   // Fase 126
              && !(g_cpu_short_boost && eq >= kCpuShortHoldPct)                                            // Fase 130
              && !(g_short_since.load(std::memory_order_relaxed) != 0 && eq >= kCpuShortPct)
              && mgs_logic2x_late_ms() == 0;   // FASE 171
      }
    } else {
      if (NeedSince() != 0) g.last_need_ns = now;
      end = now - g.boost_since_ns >= kBoostMinNs && now - g.last_need_ns >= kNoNeedNs;
    }
    if (end) {
      const bool ok = g.orig_hz != 0 ? SetCpu(g.orig_hz) : true;
      if (avg >= 0.0) {
        std::fprintf(stderr, "[clock] cpu boost off after %.1f s (busiest core %.1f%% at %d MHz = %.0f%% at %u MHz) -> %u MHz%s\n",
                     double(now - g.boost_since_ns) / 1e9, avg, want, eq, g.orig_hz / 1000000u, g.orig_hz / 1000000u,
                     ok ? "" : " REFUSED");
      } else {
        std::fprintf(stderr, "[clock] cpu boost off after %.1f s (avg frame %.1f ms) -> %u MHz%s\n",
                     double(now - g.boost_since_ns) / 1e9, g_avg_ms.load(std::memory_order_relaxed), g.orig_hz / 1000000u,
                     ok ? "" : " REFUSED");
      }
      g.boost = false;
      g.held = false;
      g.set_mhz = 0;
      g.acc.Reset();
      ++g.transitions;
      g_active_pub.store(false);
      return;
    }
    reads.ReadCpu();
  }

  const bool dock = Docked();
  const bool dock_change = g.dock_known && dock != g.dock;
  g.dock_known = true;
  g.dock = dock;
  const uint32_t cpu = reads.cpu;
  if (cpu == 0) return;  // no read: nothing to compare

  const uint32_t want_hz = uint32_t(want) * 1000000u;
  const char* why = nullptr;
  bool just_on = false;
  if (g.set_mhz == 0) {
    why = "boost";  // just entered BOOST (logged by the boost on line)
    just_on = true;
  } else if (g.set_mhz != want) {
    why = "menu";
  } else if (!Near(cpu, want_hz)) {
    // Moved away from what we set. Back to the base or right after a dock change or a resume = the system put its own
    // rate back: set it again. Any other value = another tool; 3 times in 30 s = pause and keep that clock.
    const bool system = Near(cpu, g.orig_hz) || dock_change || gap;
    g.all.push_back(now);
    if (!system) g.others.push_back(now);
    Prune(g.all, now);
    Prune(g.others, now);
    if (g.others.size() >= kOthersToPause) {
      g.paused = true;
      g_paused_pub.store(true);
      std::fprintf(stderr, "[clock] another clock tool (sys-clk / HorizonOC) is setting the CPU: CPU BOOST paused, it keeps "
                           "its clock\n");
      return;
    }
    why = dock_change ? "docked change" : gap ? "resumed" : system ? "reset to the base rate" : "changed by another tool";
    g_resets_cpu.fetch_add(1, std::memory_order_relaxed);
  }
  if (!why) return;
  if (Near(cpu, want_hz)) {
    g.set_mhz = want;  // already there: nothing to set
    return;
  }
  const bool ok = SetCpu(want_hz);
  g.set_mhz = want;  // asked (a refusal shows up as another change at the next tick and is counted)
  if (ok && just_on) return;  // the "boost on" line already says it
  LogChange(now, cpu, want, why, ok);
}

// The GPU part of a tick. Holds g_lock. `load`: the GPU load over this tick, -1 = no measure.
void TickGpu(int want, int64_t now, int64_t dt, bool gap, Reads& reads, double load) {
  if (want != gg.last_want) {
    gg.last_want = want;
    gg.paused = false;  // the pause ends only when the ceiling changes
    g_gpu_paused_pub.store(false);
    gg.others.clear();
    gg.all.clear();
    gg.acc.Reset();
  }
  if (want == 0) {
    if (gg.boost) {
      if (!gg.paused && gg.base_hz != 0) {
        const bool ok = SetGpu(gg.base_hz);
        std::fprintf(stderr, "[clock] gpu boost off (set to 0) -> %u MHz%s\n", gg.base_hz / 1000000u, ok ? "" : " REFUSED");
      }
      gg.boost = false;
      ++g.transitions;
      g_gpu_active_pub.store(false);
    }
    return;
  }
  if (gg.paused) return;
  const uint32_t want_hz = uint32_t(want) * 1000000u;
  const bool measured = load >= 0.0;
  if (gap) {
    gg.acc.Reset();
  } else if (measured) {
    gg.acc.Add(load, dt);
    gg.win.Add(load, dt);
  }

  if (!gg.boost) {
    double avg = -1.0;
    bool low_start = false, gshort = false;
    if (measured) {
      if (gg.acc.t < kStartWinNs) return;
      avg = gg.acc.Avg();
      gg.acc.Reset();
      gshort = avg >= kGpuShortPct;   // Fase 144: GPU load only (user: no fps link)
      if (avg < kGpuShortPct) return;   // Fase 144: only the GPU load (no fps rule)
    } else {
      const int64_t since = NeedSince();
      if (since == 0 || now - since < kNeedNs) return;
    }
    reads.Read();
    if (reads.gpu == 0 || reads.gpu + kTolHz >= want_hz) return;  // nothing to do at or above the ceiling
    if (reads.gpu < kGpuFloorHz) return;  // FastLoad's temporary rate: wait for the real base
    gg.base_hz = reads.gpu;
    gg.boost = true;
    gg.boost_since_ns = now;
    gg.last_need_ns = now;
    gg.last_read_ns = now;
    gg.acc.Reset();
    gg.others.clear();
    gg.all.clear();
    gg.dock = Docked();
    gg.dock_known = true;
    const bool ok = SetGpu(want_hz);
    gg.set_mhz = want;
    ++g.transitions;
    g_gpu_active_pub.store(true);
    if (avg >= 0.0) {
      std::fprintf(stderr, "[clock] gpu boost on (load %.1f%% at %u MHz for 1 s%s) -> %d MHz%s\n", avg,
                   gg.base_hz / 1000000u, (gshort && avg < kLoadPct ? ", >= 85 % load" : ""), want, ok ? "" : " (clkrst REFUSED)");
    } else {
      std::fprintf(stderr, "[clock] gpu boost on (no load measure; avg frame %.1f ms) -> %d MHz (base %u MHz)%s\n",
                   g_avg_ms.load(std::memory_order_relaxed), want, gg.base_hz / 1000000u, ok ? "" : " (clkrst REFUSED)");
    }
    return;
  }

  // BOOST
  const bool dock = Docked();
  if (gg.dock_known && dock != gg.dock) {
    // Docked <-> handheld: the system sets its own GPU rate; the base is no longer valid. End without writing anything.
    gg.dock = dock;
    gg.boost = false;
    gg.acc.Reset();
    ++g.transitions;
    g_gpu_active_pub.store(false);
    std::fprintf(stderr, "[clock] gpu boost off (dock change after %.1f s)\n", double(now - gg.boost_since_ns) / 1e9);
    return;
  }
  bool end = false;
  double avg = -1.0, eq = -1.0;
  if (measured) {
    if (gg.acc.t >= kCheckNs) {
      avg = gg.acc.Avg();
      gg.acc.Reset();
      const double base_mhz = double(gg.base_hz) / 1e6;
      eq = base_mhz > 0.0 ? avg * double(want) / base_mhz : 0.0;
      end = eq < kGpuHoldPct;   // Fase 144: only the GPU load
    }
  } else {
    if (NeedSince() != 0) gg.last_need_ns = now;
    end = now - gg.boost_since_ns >= kBoostMinNs && now - gg.last_need_ns >= kNoNeedNs;
  }
  if (end) {
    // FASE 202: the base was read when the boost began; if that was before the official profile came back (out of the
    // dock the GPU returns to ~307 MHz for a moment), the end of the boost left 307 MHz with the profile "active".
    if (MgsApmActive() && gg.base_hz != 0 && gg.base_hz < 460800000u) gg.base_hz = 460800000u;
    const bool ok = gg.base_hz != 0 ? SetGpu(gg.base_hz) : true;
    if (avg >= 0.0) {
      std::fprintf(stderr, "[clock] gpu boost off after %.1f s (load %.1f%% at %d MHz = %.0f%% at %u MHz) -> %u MHz%s\n",
                   double(now - gg.boost_since_ns) / 1e9, avg, want, eq, gg.base_hz / 1000000u, gg.base_hz / 1000000u,
                   ok ? "" : " REFUSED");
    } else {
      std::fprintf(stderr, "[clock] gpu boost off after %.1f s (avg frame %.1f ms) -> %u MHz%s\n",
                   double(now - gg.boost_since_ns) / 1e9, g_avg_ms.load(std::memory_order_relaxed), gg.base_hz / 1000000u,
                   ok ? "" : " REFUSED");
    }
    gg.boost = false;
    gg.acc.Reset();
    ++g.transitions;
    g_gpu_active_pub.store(false);
    return;
  }
  if (now - gg.last_read_ns < kGpuCheckNs && gg.set_mhz == want) return;  // the GPU rate is read every 0.1 s
  gg.last_read_ns = now;
  reads.Read();
  if (reads.gpu == 0) return;
  if (gg.set_mhz != want) {  // the ceiling was changed in the menu while boosting
    if (gg.base_hz + kTolHz >= want_hz) {
      if (gg.base_hz != 0) SetGpu(gg.base_hz);
      gg.boost = false;
      gg.acc.Reset();
      ++g.transitions;
      g_gpu_active_pub.store(false);
      return;
    }
    SetGpu(want_hz);
    gg.set_mhz = want;
    return;
  }
  if (!Near(reads.gpu, want_hz)) {
    // Back to the base = the system / a tool reset it: set it again at once. Any other value = another tool.
    const bool system = Near(reads.gpu, gg.base_hz) || gap || reads.gpu < kGpuFloorHz;
    gg.all.push_back(now);
    if (!system) gg.others.push_back(now);
    Prune(gg.all, now);
    Prune(gg.others, now);
    if (gg.others.size() >= kOthersToPause) {
      gg.paused = true;
      g_gpu_paused_pub.store(true);
      std::fprintf(stderr, "[clock] another clock tool (sys-clk / HorizonOC) is setting the GPU: GPU BOOST paused, it keeps "
                           "its clock\n");
      return;
    }
    g_resets_gpu.fetch_add(1, std::memory_order_relaxed);
    if (!SetGpu(want_hz)) std::fprintf(stderr, "[clock] gpu -> %d MHz: clkrst REFUSED the rate\n", want);
  }
}

// One tick of the worker. Holds g_lock while it works.
void Tick() {
  const int want = WantCpu();
  const int want_gpu = WantGpu();
  std::lock_guard<std::mutex> lock(g_lock);
  if (g_exit.load() || g_released.load()) return;  // released: nothing is read or set until the focus is back
  const int64_t now = NowNs();
  const bool gap = g.last_tick_ns != 0 && now - g.last_tick_ns > kGapNs;
  const int64_t dt_ns = g.last_tick_ns != 0 && !gap ? now - g.last_tick_ns : 0;
  g.last_tick_ns = now;

  // The loads are sampled every tick while their ceiling is on (the CPU one also keeps its last readings fresh).
  const double cpu_load = want > 0 && !g.paused ? SampleCpuLoad(now) : -1.0;
  // A CPU reading covers every tick since the previous one: its weight is all that time.
  static int64_t cpu_dt_pending = 0;
  int64_t cpu_dt = 0;
  if (cpu_load >= 0.0) {
    cpu_dt = cpu_dt_pending + dt_ns;
    cpu_dt_pending = 0;
  } else {
    cpu_dt_pending = cpu_load < -1.5 && !gap /* Fase 133: -2 keeps the time (was reset) */ ? cpu_dt_pending + dt_ns : 0;
  }
  const double gpu_load = want_gpu > 0 && !gg.paused ? SampleGpuLoad() : -1.0;
  if (g.boost) g.boost_acc_ns += dt_ns;
  if (gg.boost) gg.boost_acc_ns += dt_ns;

  Reads reads;
  TickCpu(want, now, cpu_dt, gap, reads, cpu_load);
  const int64_t gpu_set_before = g_gpu_set_ns;
  TickGpu(want_gpu, now, dt_ns, gap, reads, gpu_load);
  const bool cpu_up = want > 0 && g.boost && !g.paused && g.set_mhz == want;
  if (cpu_up && g_gpu_set_ns != gpu_set_before) SetCpu(uint32_t(want) * 1000000u);   // Fase 135
  if (!cpu_up) {
    g_real.run = 0;
    g_real.judge = false;
  } else if (now - g_real.last_ns >= kRealNs) {   // Fase 135: what the cores really run at
    g_real.last_ns = now;
    const double real = RealCpuMhz();
    const bool low = real < kRealLow * want;
    g_real.mn = g_real.n ? std::min(g_real.mn, real) : real;
    g_real.mx = std::max(g_real.mx, real);
    g_real.sum += real;
    ++g_real.n;
    g_real.low += low;
    g_real.run = low ? g_real.run + 1 : 0;
    if (g_real.judge) {
      g_real.judge = false;
      g_real.useless = low ? g_real.useless + 1 : 0;
      std::fprintf(stderr, "[clock] real cpu after the re-lock: %.0f -> %.0f MHz (%d set)%s\n", g_real.before, real, want,
                   low ? (g_real.useless >= 3 ? ", no effect 3 times: not tried again" : ", no effect") : ", fixed");
    } else if (g_real.run >= 4 && g_real.useless < 3 && now - g_real.kick_ns >= kCheckNs) {
      // 1 s in a row below what was set: ask for the step below and for the ceiling again, so the system programs the rate anew
      // (asking for the same rate twice changes nothing).
      g_real.kick_ns = now;
      g_real.before = real;
      g_real.judge = true;
      g_real.run = 0;
      ++g_real.kicks;
      SetCpu(want > 1700 ? 1683000000u : g.orig_hz);
      SetCpu(uint32_t(want) * 1000000u);
    }
  }

  // 5 s counters of both boosts.
  if (want == 0 && want_gpu == 0) {
    g.window_start_ns = 0;
    g.boost_acc_ns = 0;
    gg.boost_acc_ns = 0;
    g.transitions = 0;
    g.win.Reset();
    gg.win.Reset();
    return;
  }
  if (g.window_start_ns == 0) {
    g.window_start_ns = now;
    g.resets_cpu_start = g_resets_cpu.load();
    g.resets_gpu_start = g_resets_gpu.load();
  }
  if (now - g.window_start_ns >= kSummaryNs) {
    std::fprintf(stderr,
                 "[clock] 5s cpu-boosted-ms=%u gpu-boosted-ms=%u transitions=%u busiest-core-load=%.0f%% gpu-load=%.0f%% "
                 "avg-frame=%.1fms re-sets cpu=%u gpu=%u%s%s\n",
                 unsigned(g.boost_acc_ns / 1000000), unsigned(gg.boost_acc_ns / 1000000), g.transitions, g.win.Avg(),
                 gg.win.Avg(), g_avg_ms.load(std::memory_order_relaxed), g_resets_cpu.load() - g.resets_cpu_start,
                 g_resets_gpu.load() - g.resets_gpu_start, g.paused ? " cpu-PAUSED" : "", gg.paused ? " gpu-PAUSED" : "");
    if (g_real.n)
      std::fprintf(stderr, "[clock] 5s real cpu MHz min=%.0f avg=%.0f max=%.0f below-97%%=%u of %u re-locks=%u\n", g_real.mn,
                   g_real.sum / g_real.n, g_real.mx, g_real.low, g_real.n, g_real.kicks);
    g_real.mn = g_real.mx = g_real.sum = 0.0;
    g_real.n = g_real.low = 0;
    g.window_start_ns = now;
    g.resets_cpu_start = g_resets_cpu.load();
    g.resets_gpu_start = g_resets_gpu.load();
    g.boost_acc_ns = 0;
    gg.boost_acc_ns = 0;
    g.transitions = 0;
    g.win.Reset();
    gg.win.Reset();
  }
}

// A detached background thread: a pthread with pthread_detach, its result ignored (std::thread::detach throws ENOSYS on
// libnx). Returns 0 or the error.
int StartDetached(void* (*fn)(void*)) {
  pthread_t thread;
  const int rc = pthread_create(&thread, nullptr, fn, nullptr);
  if (rc == 0) (void)pthread_detach(thread);
  return rc;
}

// ---- OFFICIAL GPU BOOST + BOOST WITH RAM 1600 (XMOW xmow_gpu_boost.cpp via ds1_clock.cpp) ----
std::atomic<bool> g_factory_busy{false};  // an apply or a restore is running on its thread
bool g_factory_state = false;             // what ProbeFactory believes is applied (the worker thread only)
bool g_ram_applied = false;               // ram1600 at the time of the last apply

bool FactoryWanted() { return g_cfg_official.load(std::memory_order_relaxed) != 0; }

// true = the request was taken (or there was nothing to do); false = try again at the next ProbeFactory.
bool FactoryApply(bool on) {
  const bool dock = Docked();
  if (!on) {
    // A request to turn it on is still being applied in the background: "off" now would find nothing to restore and the
    // thread would turn it on afterwards. Return false so ProbeFactory tries again later.
    if (g_factory_busy.load()) return false;
    if (!MgsApmActive()) return true;  // nothing to restore
    if (g_factory_busy.exchange(true)) return false;
    // Restore sleeps ~0.5 s and reads clkrst: its own thread.
    const int rc_off = StartDetached([](void*) -> void* {
      if (MgsApmRestore() == 1) {
        std::fprintf(stderr, "[gpu boost] off: previous profile restored\n");
      } else {
        std::fprintf(stderr, "[gpu boost] off, but apm REJECTED the previous profile (see [apm])\n");
      }
      g_factory_busy.store(false);
      return nullptr;
    });
    if (rc_off != 0) {
      std::fprintf(stderr, "[gpu boost] thread start failed (%d): boost not restored\n", rc_off);
      g_factory_busy.store(false);
      return false;
    }
    return true;
  }
  if (dock) return false;  // handheld only (ProbeFactory does not ask while docked)
  if (g_factory_busy.load()) return false;  // an apply or a restore is still running in the background
  if (MgsApmActive()) return true;
  if (g_factory_busy.exchange(true)) return false;
  // Its own thread: MgsApmApply waits for the clocks (up to a few seconds) and checks the memory clock did not move.
  MgsApmAllowRam1600(g_cfg_ram1600.load(std::memory_order_relaxed) != 0 ? 1 : 0);
  const int rc = StartDetached([](void*) -> void* {
    MgsApmRequestGpuMhz(460);
    MgsApmApply();
    std::fprintf(stderr, "[gpu boost] on: %s\n",
                 MgsApmActive() ? "GPU 460.8 MHz active" : "not applied (see [apm]: no safe profile)");
    if (!FactoryWanted() && MgsApmActive()) {
      // Turned off from the menu while this was being applied.
      MgsApmRestore();
      std::fprintf(stderr, "[gpu boost] turned off right after applying (asked during the apply): previous profile "
                           "restored\n");
    }
    g_factory_busy.store(false);
    return nullptr;
  });
  if (rc != 0) {
    std::fprintf(stderr, "[gpu boost] thread start failed (%d): boost not applied\n", rc);
    g_factory_busy.store(false);
    return false;
  }
  return true;
}

// Every second from the worker (XMOW: gpu_boost::Sondear every 30 swaps): docked it turns itself off and returns on
// undocking; a RAM 1600 change while on restores now and applies again on the next cycle.
void ProbeFactory() {
  const bool dock = Docked();
  const bool want = FactoryWanted() && !dock;
  const bool ram = g_cfg_ram1600.load(std::memory_order_relaxed) != 0;
  if (want && g_factory_state && MgsApmActive() && ram != g_ram_applied) {
    if (FactoryApply(false)) {
      std::fprintf(stderr, "[gpu boost] ram1600 changed (%d): boost reapplied on the next cycle\n", ram ? 1 : 0);
      g_factory_state = false;
    }
    return;
  }
  if (want == g_factory_state) return;
  if (FactoryApply(want)) {
    g_factory_state = want;
    if (want) g_ram_applied = ram;
  }
}

void* Worker(void*) {
  StartSamplers();
  int64_t last_probe_ns = 0;
  while (!g_exit.load()) {
    Tick();
    const int64_t now = NowNs();
    if (!g_exit.load() && !g_released.load() && now - last_probe_ns >= kProbeNs) {
      last_probe_ns = now;
      ProbeFactory();
      MgsApmWatch();
    }
    const bool active = (WantCpu() > 0 && !g_paused_pub.load(std::memory_order_relaxed)) ||
                        (WantGpu() > 0 && !g_gpu_paused_pub.load(std::memory_order_relaxed));
    const bool cpu_boosted = g_active_pub.load(std::memory_order_relaxed);
    const int64_t sleep_ns = cpu_boosted && g_gpu_set_ns != 0 && now - g_gpu_set_ns < kFastNs ? kTickFastNs   // Fase 135
                             : cpu_boosted                                      ? kTickCpuBoostNs
                             : g_gpu_active_pub.load(std::memory_order_relaxed) ? kTickBoostNs
                             : active                                           ? kTickActiveNs
                                                                                : kTickOffNs;
    svcSleepThread(sleep_ns);
  }
  return nullptr;
}

// The base CPU and GPU rates back (once; nothing when not set or paused). Holds g_lock.
void RestoreLocked(const char* when) {
  if (g.held && !g.paused && g.orig_hz != 0) {
    const bool ok = SetCpu(g.orig_hz);
    std::fprintf(stderr, "[clock] cpu %u MHz (restored %s%s)\n", g.orig_hz / 1000000u, when, ok ? "" : ", REFUSED");
  }
  g.held = false;
  g.set_mhz = 0;
  g.boost = false;
  g.acc.Reset();
  gg.acc.Reset();
  g_active_pub.store(false);
  if (gg.boost && !gg.paused && gg.base_hz != 0) {
    const bool ok = SetGpu(gg.base_hz);
    std::fprintf(stderr, "[clock] gpu %u MHz (restored %s%s)\n", gg.base_hz / 1000000u, when, ok ? "" : ", REFUSED");
  }
  gg.boost = false;
  g_gpu_active_pub.store(false);
}

void AtExitHandler();

void StartOnce() {
  int expected = 0;
  if (!g_state.compare_exchange_strong(expected, 1)) return;
  const bool no_cpu = ::access("sdmc:/switch/MGSTTS/config/no_cpu_boost", F_OK) == 0;
  g_no_cpu_file.store(no_cpu);
  std::fprintf(stderr, "[clock] start: cpu up to %d MHz%s, gpu up to %d MHz, official gpu boost %d, ram1600 %d\n",
               g_cfg_cpu.load(), no_cpu ? " (forced 0 by config/no_cpu_boost)" : "", g_cfg_gpu.load(),
               g_cfg_official.load(), g_cfg_ram1600.load());
  if (!g_atexit.exchange(true)) std::atexit(AtExitHandler);
  const int rc = StartDetached(Worker);
  if (rc != 0) {
    std::fprintf(stderr, "[clock] pthread_create failed (%d): CPU / GPU boost not active\n", rc);
    g_state.store(3);
    return;
  }
  g_state.store(2);
}

// Feeds the frame-rate averages; called by the presenting thread. Only atomics.
void NoteFrameMs(float sample, int64_t now) {
  if (!(sample > 0.0f)) return;
  if (sample > kMaxSampleMs) sample = kMaxSampleMs;
  const float before = g_avg_ms.load(std::memory_order_relaxed);
  const float avg = before <= 0.0f ? sample : before + kAlpha * (sample - before);
  g_avg_ms.store(avg, std::memory_order_relaxed);
  if (avg > kLimitMs) {
    if (g_need_since.load(std::memory_order_relaxed) == 0) g_need_since.store(now, std::memory_order_relaxed);
  } else if (g_need_since.load(std::memory_order_relaxed) != 0) {
    g_need_since.store(0, std::memory_order_relaxed);
  }
  if (avg > kShortMs && mgs_game_interval && mgs_game_interval() == 1) {   // Fase 130
    if (g_short_since.load(std::memory_order_relaxed) == 0) g_short_since.store(now, std::memory_order_relaxed);
  } else if (g_short_since.load(std::memory_order_relaxed) != 0) {
    g_short_since.store(0, std::memory_order_relaxed);
  }
  if (avg > kLowMs) {
    if (g_low_since.load(std::memory_order_relaxed) == 0) g_low_since.store(now, std::memory_order_relaxed);
  } else if (g_low_since.load(std::memory_order_relaxed) != 0) {
    g_low_since.store(0, std::memory_order_relaxed);
  }
}

}  // namespace

// Base rates back and the worker stopped (atexit and the port's exit path). The official apm profile is not restored
// here (as in ds1/LP3/XMOW): the system drops an application's apm configuration when it exits.
extern "C" void mgs_clock_shutdown(void) {
  std::lock_guard<std::mutex> guard(g_lock);
  g_exit.store(true);  // the worker does not set anything after this
  RestoreLocked("at exit");
}

namespace {
void AtExitHandler() { mgs_clock_shutdown(); }
}  // namespace

extern "C" void mgs_clock_config(int cpu_mhz, int gpu_mhz, int official_gpu_boost, int ram1600) {
  const int cpu = NearestOf(kAllowed, cpu_mhz);
  const int gpu = NearestOf(kAllowedGpu, gpu_mhz);
  const int off = official_gpu_boost != 0 ? 1 : 0;
  const int ram = ram1600 != 0 ? 1 : 0;
  const bool changed = g_cfg_cpu.exchange(cpu) != cpu;
  const bool changed_gpu = g_cfg_gpu.exchange(gpu) != gpu;
  const bool changed_off = g_cfg_official.exchange(off) != off;
  const bool changed_ram = g_cfg_ram1600.exchange(ram) != ram;
  if (changed || changed_gpu || changed_off || changed_ram) {
    std::fprintf(stderr, "[clock] config: cpu up to %d MHz%s (asked %d), gpu up to %d MHz (asked %d), official gpu boost %d, "
                         "ram1600 %d\n",
                 cpu, g_no_cpu_file.load() ? " (forced 0 by config/no_cpu_boost)" : "", cpu_mhz, gpu, gpu_mhz, off, ram);
  }
}

extern "C" int mgs_clock_cpu_active(void) { return g_active_pub.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" int mgs_clock_gpu_active(void) { return g_gpu_active_pub.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" int mgs_clock_cpu_paused(void) { return g_paused_pub.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" int mgs_clock_gpu_paused(void) { return g_gpu_paused_pub.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" int mgs_clock_official_active(void) { return MgsApmActive(); }

// Optional (ds1 Release / Resume): the game lost the focus (HOME, a system dialog): the process may be suspended or closed
// from there, and clkrst's rates are the console's. The base rates come back now; the worker boosts again from a fresh
// need when the focus is back.
extern "C" void mgs_clock_focus(int focused) {
  if (focused) {
    g_need_since.store(0, std::memory_order_relaxed);
    g_low_since.store(0, std::memory_order_relaxed);
    g_late_since.store(0, std::memory_order_relaxed);
    g_released.store(false);
    return;
  }
  std::lock_guard<std::mutex> lock(g_lock);
  if (g_exit.load()) return;
  g_released.store(true);  // a tick before the suspension would see the old need and boost again
  g_need_since.store(0, std::memory_order_relaxed);
  g_low_since.store(0, std::memory_order_relaxed);
  g_late_since.store(0, std::memory_order_relaxed);
  RestoreLocked("on focus loss");
}

// Fase 50: called once per game frame from the frame rule (guest thread). Only atomics. Feeds the frame-rate fallback.
extern "C" void mgs_clock_note_late(int late) {
  static uint32_t bits;  // guest thread only
  const int st = g_state.load(std::memory_order_relaxed);
  if (st == 3) return;
  if (st == 0) StartOnce();
  if (g_state.load(std::memory_order_relaxed) != 2) return;
  bits = ((bits << 1) | (late ? 1u : 0u)) & 0xFFFFu;
  const bool need = __builtin_popcount(bits) >= 4;
  if (need) {
    if (g_late_since.load(std::memory_order_relaxed) == 0) g_late_since.store(NowNs(), std::memory_order_relaxed);
  } else if (g_late_since.load(std::memory_order_relaxed) != 0) {
    g_late_since.store(0, std::memory_order_relaxed);
  }
}

// Called once per presented game frame (menu_nx.cpp NotePresent). Only atomics after the first call: no IPC, no locks.
extern "C" void mgs_clock_note_present(void) {
  const int st = g_state.load(std::memory_order_relaxed);
  if (st == 3) return;
  if (st == 0) StartOnce();
  if (g_state.load(std::memory_order_relaxed) != 2) return;
  const int64_t now = NowNs();
  const int64_t prev = g_last_present_ns.exchange(now, std::memory_order_relaxed);
  if (prev == 0) return;
  NoteFrameMs(float(now - prev) / 1e6f, now);
}
