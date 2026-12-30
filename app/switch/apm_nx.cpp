// Fase 124 (2026-12-15): the official GPU boost (apm 460.8 MHz profile, handheld) and the clkrst helpers of the CPU / GPU
// "UP TO" boosts, copied from the ReXGlue SDK's src/ui/switch_apm.cpp as Dark Souls (ds1-nx sdk-novo) links it
// (lp3-nx t50 / XMOW 0.1.35d line). Plain libnx: no rex headers, no REXLOG (std::fprintf(stderr, "[apm] ...")).
// Differences from the SDK file:
//  - names MgsClk* / MgsApm* (extern "C") instead of RexSwitch*;
//  - docked / handheld = appletGetOperationMode() (the SDK's RexSwitchDockedEffective went through the SaltyNX Reverse-NX
//    block; not used here);
//  - apm calls are wrapped in apmInitialize / apmExit (reference counted: appletInitialize already holds apm, so this only
//    makes sure the service is up).
//
// Why 0x92220008 first: it is GPU 460.8 + EMC 1331.2 (what a commercial game uses); 0x92220007 is GPU 460.8 + EMC 1600.
// With RAM 1600 allowed (BOOST WITH RAM 1600) 0x92220007 is tried first. Each candidate is checked by polling the clocks
// for 1.5 s (the memory clock moves 0.25-1 s after the request). Every clkrst call is initialize / open / call / close /
// exit (a session kept open exhausted pcv's pool, 2011-0102).

#include <switch.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace {

std::atomic<int> g_request{0};
std::atomic<bool> g_done{false};
std::atomic<bool> g_applied{false};
std::atomic<uint32_t> g_saved_original_config{0};
std::atomic<bool> g_has_saved_original{false};
std::atomic<bool> g_allow_ram_1600{false};

// EMC watchdog (only armed when a profile was accepted without RAM 1600).
std::atomic<u32> g_emc_original{0};
std::atomic<int> g_ticks_emc{0};
std::atomic<int> g_fixes_emc{0};
std::atomic<bool> g_warning_emc{false};
std::atomic<bool> g_up_given_emc{false};

constexpr int kConsecutiveTicks = 20;
constexpr int kSpacedTicks = 30;
constexpr int kMaxFixesEmc = 3;
constexpr u64 kPollStepNs = 150000000ULL;
constexpr int kPollSteps = 10;        // 10 x 150 ms = 1.5 s
constexpr u32 kMarginHz = 20000000u;  // 20 MHz

bool ReadClocks(u32& gpu_hz, u32& emc_hz) {
  gpu_hz = 0;
  emc_hz = 0;
  if (R_FAILED(clkrstInitialize())) return false;
  bool ok = true;
  ClkrstSession ses_gpu{};
  ClkrstSession ses_emc{};
  if (R_SUCCEEDED(clkrstOpenSession(&ses_gpu, PcvModuleId_GPU, 3))) {
    if (R_FAILED(clkrstGetClockRate(&ses_gpu, &gpu_hz))) ok = false;
    clkrstCloseSession(&ses_gpu);
  } else {
    ok = false;
  }
  if (R_SUCCEEDED(clkrstOpenSession(&ses_emc, PcvModuleId_EMC, 3))) {
    if (R_FAILED(clkrstGetClockRate(&ses_emc, &emc_hz))) ok = false;
    clkrstCloseSession(&ses_emc);
  } else {
    ok = false;
  }
  clkrstExit();
  return ok;
}

// true = the memory clock stayed where it was for the whole 1.5 s poll.
bool StillMemoryDuring(u32 emc0, u32& gpu, u32& emc) {
  for (int i = 0; i < kPollSteps; ++i) {
    svcSleepThread(kPollStepNs);
    if (!ReadClocks(gpu, emc)) return false;
    if ((emc > emc0 ? emc - emc0 : emc0 - emc) > kMarginHz) return false;
  }
  return true;
}

bool PinMemory(u32 hz) {
  bool ok = false;
  if (R_SUCCEEDED(clkrstInitialize())) {
    ClkrstSession ses{};
    if (R_SUCCEEDED(clkrstOpenSession(&ses, PcvModuleId_EMC, 3))) {
      ok = R_SUCCEEDED(clkrstSetClockRate(&ses, hz));
      clkrstCloseSession(&ses);
    }
    clkrstExit();
  }
  return ok;
}

struct Candidate {
  int mhz;
  uint32_t config;
  int emc;  // log only
};
constexpr Candidate kCandidate[] = {
    {460, 0x92220008u, 1331},  // GPU 460.8 + EMC 1331.2: the right one
    {460, 0x92220007u, 1600},  // GPU 460.8 + EMC 1600: raises the RAM clock
    {384, 0x00020004u, 1331},  // GPU 384 + EMC 1331.2
    {384, 0x00010000u, 1600},  // GPU 384 + EMC 1600
};
constexpr size_t kCandidates = sizeof(kCandidate) / sizeof(kCandidate[0]);

}  // namespace

extern "C" void MgsApmRequestGpuMhz(int mhz) { g_request.store(mhz, std::memory_order_relaxed); }

extern "C" void MgsApmAllowRam1600(int allow) { g_allow_ram_1600.store(allow != 0, std::memory_order_relaxed); }

// Blocks up to ~6 s (1.5 s poll per candidate): call it from a worker thread, never the render / game thread.
extern "C" void MgsApmApply(void) {
  const int mhz = g_request.load(std::memory_order_relaxed);
  if (mhz <= 0 || g_done.exchange(true)) return;

  if (R_FAILED(apmInitialize())) {
    std::fprintf(stderr, "[apm] apm service not available; nothing is touched\n");
    return;
  }
  ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
  if (R_FAILED(apmGetPerformanceMode(&mode))) {
    std::fprintf(stderr, "[apm] could not read the performance mode; nothing is touched\n");
    apmExit();
    return;
  }
  if (mode != ApmPerformanceMode_Normal) {
    std::fprintf(stderr, "[apm] the console is docked (mode %d): nothing is requested\n", int(mode));
    apmExit();
    return;
  }

  uint32_t config_original = 0;
  const bool has_original = R_SUCCEEDED(apmGetPerformanceConfiguration(mode, &config_original));

  u32 gpu0 = 0, emc0 = 0;
  if (!ReadClocks(gpu0, emc0)) {
    std::fprintf(stderr, "[apm] cannot read the real clocks (clkrst): NOTHING is changed\n");
    apmExit();
    return;
  }
  if (gpu0 == 0 || emc0 == 0) {
    std::fprintf(stderr, "[apm] the clocks read 0 (GPU %u Hz, memory %u Hz; an emulator?): NOTHING is changed\n",
                 unsigned(gpu0), unsigned(emc0));
    apmExit();
    return;
  }
  std::fprintf(stderr, "[apm] starting point: config 0x%08X, GPU %.1f MHz, memory %.1f MHz\n",
               has_original ? config_original : 0u, double(gpu0) / 1e6, double(emc0) / 1e6);

  const u32 goal_gpu_hz = u32(mhz) * 1000000u;

  // What to give back on restore; a leftover boost from an earlier apply is never saved as the original.
  auto save_original = [&]() {
    uint32_t to_save = config_original;
    if (has_original) {
      for (const Candidate& k : kCandidate) {
        if (k.config == config_original) {
          to_save = 0x00020003u;
          std::fprintf(stderr,
                       "[apm] the starting config 0x%08X was an earlier boost: 0x00020003 (GPU 307.2 + EMC 1331.2) is "
                       "kept as the original\n",
                       config_original);
          break;
        }
      }
    }
    g_saved_original_config.store(to_save);
    g_has_saved_original.store(has_original);
  };

  // With RAM 1600 allowed, the official 0x92220007 (GPU 460.8 + EMC 1600) is tried first.
  Candidate order[kCandidates];
  size_t n_order = 0;
  const bool ram1600 = g_allow_ram_1600.load(std::memory_order_relaxed);
  if (ram1600) {
    for (const Candidate& k : kCandidate) {
      if (k.config == 0x92220007u) order[n_order++] = k;
    }
  }
  for (const Candidate& k : kCandidate) {
    if (!(ram1600 && k.config == 0x92220007u)) order[n_order++] = k;
  }

  for (size_t idx = 0; idx < n_order; ++idx) {
    const Candidate& c = order[idx];
    if (c.mhz != mhz) continue;
    if (R_FAILED(apmSetPerformanceConfiguration(mode, c.config))) continue;  // not on this firmware
    u32 gpu1 = 0, emc1 = 0;
    const bool still_of_truth = StillMemoryDuring(emc0, gpu1, emc1);
    const bool still_memory = still_of_truth || g_allow_ram_1600.load(std::memory_order_relaxed);
    const bool gpu_rose = gpu1 + kMarginHz >= goal_gpu_hz;
    if (gpu_rose && still_memory) {
      if (!still_of_truth) {
        std::fprintf(stderr,
                     "[apm] 0x%08X raises the memory to %.1f MHz, but RAM 1600 is allowed (BOOST WITH RAM 1600): it is "
                     "accepted and the memory is NOT watched\n",
                     c.config, double(emc1) / 1e6);
        std::fprintf(stderr, "[apm] SET 0x%08X: GPU %.1f MHz (was %.1f), memory %.1f MHz\n", c.config,
                     double(gpu1) / 1e6, double(gpu0) / 1e6, double(emc1) / 1e6);
        save_original();
        g_applied.store(true);
        apmExit();
        return;  // watchdog not armed: lowering the memory would fight what the option asks for
      }
      g_emc_original.store(emc0, std::memory_order_relaxed);
      save_original();
      g_applied.store(true);
      std::fprintf(stderr,
                   "[apm] SET configuration 0x%08X (table: GPU %d, EMC %d): GPU %.1f MHz (was %.1f) and the memory stays "
                   "at %.1f MHz, checked for %.1f s in a row; it stays watched\n",
                   c.config, c.mhz, c.emc, double(gpu1) / 1e6, double(gpu0) / 1e6, double(emc1) / 1e6,
                   double(kPollStepNs) * kPollSteps / 1e9);
      apmExit();
      return;
    }
    std::fprintf(stderr, "[apm] discarded 0x%08X: GPU %.1f MHz, memory %.1f MHz (%s)\n", c.config, double(gpu1) / 1e6,
                 double(emc1) / 1e6, !gpu_rose ? "the GPU does not reach the requested clock" : "IT MOVES THE MEMORY");
  }

  // None worked: the console is left as it was (clkrst cannot fight the EMC that pcv reimposes).
  if (has_original && R_SUCCEEDED(apmSetPerformanceConfiguration(mode, config_original))) {
    u32 gpu2 = 0, emc2 = 0;
    StillMemoryDuring(emc0, gpu2, emc2);
    std::fprintf(stderr,
                 "[apm] this firmware has NO %d MHz configuration that leaves the memory at %.1f MHz; going back to the "
                 "original 0x%08X (GPU %.1f MHz, memory %.1f MHz). BOOST WITH RAM 1600 allows the RAM 1600 one\n",
                 mhz, double(emc0) / 1e6, config_original, double(gpu2) / 1e6, double(emc2) / 1e6);
  } else {
    std::fprintf(stderr, "[apm] no %d MHz configuration worked and the original could NOT be restored: check the clocks "
                         "in the overlay\n",
                 mhz);
  }
  apmExit();
}

// EMC watchdog: call about once per second (clock_nx.cpp worker). Does nothing unless a profile was accepted with the
// memory unchanged (not armed with RAM 1600).
extern "C" void MgsApmWatch(void) {
  const u32 emc0 = g_emc_original.load(std::memory_order_relaxed);
  if (emc0 == 0 || g_up_given_emc.load(std::memory_order_relaxed)) return;

  const int tic = g_ticks_emc.fetch_add(1, std::memory_order_relaxed);
  if (tic >= kConsecutiveTicks && (tic % kSpacedTicks) != 0) return;

  u32 gpu = 0, emc = 0;
  if (!ReadClocks(gpu, emc) || emc <= emc0 + kMarginHz) return;

  const bool drop = PinMemory(emc0);
  const int n = g_fixes_emc.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!g_warning_emc.exchange(true)) {
    std::fprintf(stderr, "[apm] the memory had gone up by itself to %.1f MHz (t=%d s): lowering it to %.1f with clkrst (%s)\n",
                 double(emc) / 1e6, tic, double(emc0) / 1e6, drop ? "accepted" : "REJECTED");
  }
  if (!drop || n >= kMaxFixesEmc) {
    g_up_given_emc.store(true, std::memory_order_relaxed);
    std::fprintf(stderr,
                 "[apm] giving up on the memory after %d attempt(s): this firmware reimposes it. The GPU stays at the "
                 "requested clock; the RAM at whatever the system dictates\n",
                 n);
  }
}

// The official GPU boost off: the profile the console had before MgsApmApply comes back. Sleeps 0.5 s and reads clkrst:
// call it from a worker thread. 1 = restored or nothing to do, 0 = rejected / could not restore.
extern "C" int MgsApmRestore(void) {
  int result = 1;
  if (g_applied.exchange(false)) {
    if (R_FAILED(apmInitialize())) {
      std::fprintf(stderr, "[apm] restore: apm service not available\n");
      result = 0;
    } else {
      ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
      if (R_FAILED(apmGetPerformanceMode(&mode))) {
        std::fprintf(stderr, "[apm] restore: could not read the performance mode\n");
        result = 0;
      } else if (mode != ApmPerformanceMode_Normal) {
        std::fprintf(stderr, "[apm] restore: the console is docked (mode %d), nothing to do\n", int(mode));
      } else {
        uint32_t config = 0x00020003u;  // stock handheld: GPU 307.2 + EMC 1331.2
        if (g_has_saved_original.load()) {
          config = g_saved_original_config.load();
        } else {
          std::fprintf(stderr, "[apm] restore: no original config was saved, 0x00020003 is used\n");
        }
        const bool ok = R_SUCCEEDED(apmSetPerformanceConfiguration(mode, config));
        std::fprintf(stderr, "[apm] original profile 0x%08X restored (%s)\n", config, ok ? "ok" : "REJECTED");
        if (!ok) result = 0;
        svcSleepThread(500000000ULL);  // let the clocks settle, then log what the hardware runs at
        u32 gpu = 0, emc = 0;
        if (ReadClocks(gpu, emc)) {
          std::fprintf(stderr, "[apm] after the restore: GPU %.1f MHz, memory %.1f MHz\n", double(gpu) / 1e6,
                       double(emc) / 1e6);
        }
      }
      apmExit();
    }
  } else {
    std::fprintf(stderr, "[apm] restore: nothing was applied, nothing to do\n");
  }
  g_has_saved_original.store(false);
  g_emc_original.store(0, std::memory_order_relaxed);  // the watchdog has nothing left to guard
  g_done.store(false);
  return result;
}

// 1 while the official GPU boost profile is applied.
extern "C" int MgsApmActive(void) { return g_applied.load() ? 1 : 0; }

// 1 = docked (the applet's real operation mode; no Reverse-NX override).
extern "C" int MgsDocked(void) { return appletGetOperationMode() == AppletOperationMode_Console ? 1 : 0; }

// The clocks in Hz (0 = not read), one clkrst session at a time, opened, read and closed at once. emc_hz may be null:
// then only the CPU and the GPU are read (2 sessions). Returns how many were read.
extern "C" int MgsClkRead(uint32_t* cpu_hz, uint32_t* gpu_hz, uint32_t* emc_hz) {
  *cpu_hz = 0;
  *gpu_hz = 0;
  if (emc_hz) *emc_hz = 0;
  if (R_FAILED(clkrstInitialize())) return 0;
  static const PcvModuleId modules[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
  uint32_t* outs[3] = {cpu_hz, gpu_hz, emc_hz};
  int n = 0;
  for (unsigned i = 0; i < (emc_hz ? 3u : 2u); ++i) {
    ClkrstSession ses{};
    if (R_SUCCEEDED(clkrstOpenSession(&ses, modules[i], 3))) {
      u32 hz = 0;
      if (R_SUCCEEDED(clkrstGetClockRate(&ses, &hz))) {
        *outs[i] = hz;
        ++n;
      }
      clkrstCloseSession(&ses);
    }
  }
  clkrstExit();
  return n;
}

// which: 0 CPU, 1 GPU, 2 EMC. Initialize, open, set, close, exit. Returns 1 when clkrst accepted the rate.
extern "C" int MgsClkSet(int which, uint32_t hz) {
  static const PcvModuleId modules[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
  if (which < 0 || which > 2 || R_FAILED(clkrstInitialize())) return 0;
  int ok = 0;
  ClkrstSession ses{};
  if (R_SUCCEEDED(clkrstOpenSession(&ses, modules[which], 3))) {
    ok = R_SUCCEEDED(clkrstSetClockRate(&ses, hz)) ? 1 : 0;
    clkrstCloseSession(&ses);
  }
  clkrstExit();
  return ok;
}
