/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Peridot (SM8635) standalone dynamic EPSS CPUFreq + L3 governor + thermal capping + touch boost.
 *
 * Extracted from CheeseMashiro-UniXNU-peridot kits/peridot/PeridotGpuProbe.cpp (lines 580-1460)
 * so mainline can adopt load-based DVFS and 450 ms touch boost without replacing
 * package/GpuPowerProbe.cpp or package/PeridotPower.cpp.
 *
 * All external consumers/producers (TouchProbe, PeridotThermal, PeridotBacklight,
 * PeridotBattery, GpuPowerProbe, scheduler processor_cpu_load_info, PSCI hotplug)
 * are bound via weak_import so this object compiles and links standalone.
 */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "PeridotThermal.h"

extern "C" {
extern int assert_wait_timeout(void *event, int interruptible, uint32_t interval, uint32_t scale_factor);
extern int thread_block(void (*continuation)(void *, int));
extern int thread_wakeup_prim(void *event, int one_thread, int result);
extern kern_return_t clear_wait(thread_t thread, wait_result_t result);
int gov_snprintf(char *, size_t, const char *, ...) __asm("_snprintf");

/* Telemetry exported for diagnostics / serial console */
volatile uint32_t peridot_pm_stats[16] = {};
volatile uint32_t peridot_sched_util[4] = {};
volatile uint32_t peridot_orient_boost_active = 0u;
volatile uint32_t peridot_psci_info[2] = {};
volatile uint32_t peridot_cpu_hp_stats[6] = {};

/* Optional weak imports from XNU & other board subsystems */
extern void *processor_array[] __attribute__((weak_import));
extern unsigned int processor_count __attribute__((weak_import));
extern void processor_cpu_load_info(void *processor, uint32_t ticks[4]) __attribute__((weak_import));

extern void peridot_thermal_sample(void) __attribute__((weak_import));
extern int peridot_thermal_get_snapshot(PeridotThermalSnapshot *out) __attribute__((weak_import));

extern volatile uint32_t peridot_display_off __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_mode __attribute__((weak_import));
extern volatile int32_t native_battery_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_touch_seq __attribute__((weak_import));
extern volatile uint32_t native_touch_count __attribute__((weak_import));
extern volatile int32_t native_audio_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_bt_stats[16] __attribute__((weak_import));
extern int peridot_cpu_set_online(int cpu_id, int online) __attribute__((weak_import));

/* Optional GPU hooks: wired later when GpuPowerProbe opts into dynamic OPP/BW */
extern bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) __attribute__((weak_import));
extern bool native_adreno_exec_if_idle(bool (*cb)(void *), void *arg) __attribute__((weak_import));
extern int peridot_gpu_hfi_vote_idle(uint32_t opp_idx, uint32_t bw_idx, uint32_t *out_mhz) __attribute__((weak_import));
extern volatile uint32_t native_gpu_opp_info[4] __attribute__((weak_import));
}

namespace {

/* ---- SM8635 EPSS CPUFreq + L3 Boost (verified from stock peridot.dts) ---- */
constexpr uint64_t kEpssDomainBase[3] = { 0x17d91000ULL, 0x17d92000ULL, 0x17d93000ULL };
constexpr unsigned kEpssDomainCpus[3] = { 3u, 4u, 1u }; /* A520 x3, A720 x4, X4 x1 */
constexpr uint32_t kEpssCapKHz[3]     = { 0u, 0u, 0u };
constexpr uint64_t kEpssL3Base        = 0x17d90000ULL;
constexpr uint32_t kEpssL3CapKHz      = 1600000u;
constexpr uint64_t kEpssWinSize       = 0x1000ULL;
constexpr uint32_t kEpssRegEnable     = 0x0u;
constexpr uint32_t kEpssRegDomainSt   = 0x20u;
constexpr uint32_t kEpssRegL3Vote     = 0x90u;
constexpr uint32_t kEpssRegDcvsCtrl   = 0xb0u;
constexpr uint32_t kEpssRegFreqLut    = 0x100u;
constexpr uint32_t kEpssRegPerfState  = 0x320u;
constexpr unsigned kEpssLutEntries    = 40u;
constexpr uint32_t kEpssXoKHz         = 19200u;
constexpr uint32_t kEpssGpllHalfKHz   = 300000u;

struct EpssWin {
    IOMemoryMap *map;
    uintptr_t va;
    uint32_t enabled;
    uint32_t rows;
    uint32_t preKHz;
    int32_t voted;
    uint32_t votedKHz;
    uint32_t maxNonTurboKHz;
    int32_t activeLvl;
    uint32_t activeKHz;
    int32_t idleLvl;
    uint32_t idleKHz;
    int32_t standbyLvl;
    uint32_t standbyKHz;
};

constexpr uint32_t kEpssIdleCapKHz[3] = { 1190400u, 1324800u, 1363200u };
constexpr uint32_t kEpssL3IdleCapKHz  = 806400u;

EpssWin g_epss_dom[3]{};
EpssWin g_epss_l3{};
uint32_t g_epss_mode = 0;
uint32_t g_epss_inited = 0;

static inline uint32_t epss_r32(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void epss_w32(uintptr_t base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t epss_lut_khz(uint32_t row) {
    return (row >> 30) ? (kEpssXoKHz * (row & 0xffu)) : kEpssGpllHalfKHz;
}

static int32_t epss_pick_level(uintptr_t va, bool skip_turbo, uint32_t cap_khz,
                               uint32_t *out_khz, uint32_t *out_rows, uint32_t *out_max_khz) {
    int32_t best = -1;
    uint32_t best_khz = 0, prev_khz = 0, rows = 0, max_khz = 0;
    for (unsigned i = 0; i < kEpssLutEntries; ++i) {
        uint32_t row = epss_r32(va, kEpssRegFreqLut + i * 4u);
        uint32_t khz = epss_lut_khz(row);
        if (i > 0u && khz == prev_khz) break;
        rows = i + 1u;
        prev_khz = khz;
        if (skip_turbo && (((row >> 16) & 7u) == 1u)) continue;
        if (khz > max_khz) max_khz = khz;
        if (cap_khz && khz > cap_khz) continue;
        if (khz >= best_khz) {
            best = static_cast<int32_t>(i);
            best_khz = khz;
        }
    }
    if (out_khz) *out_khz = best_khz;
    if (out_rows) *out_rows = rows;
    if (out_max_khz) *out_max_khz = max_khz;
    return best;
}

static bool epss_map(EpssWin &w, uint64_t phys) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, kEpssWinSize);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0u;
    w.voted = -1;
    return w.va != 0u;
}

static void cpufreq_hw_init(void) {
    if (g_epss_inited) return;
    g_epss_inited = 1u;
    uint32_t mode = 3u; /* 0=off, 1=read-only, 2/3=vote safe non-turbo caps */
    (void)PE_parse_boot_argn("peridot-cpufreq", &mode, sizeof(mode));
    uint32_t cap_override = 0u;
    (void)PE_parse_boot_argn("peridot-cpufreq-cap", &cap_override, sizeof(cap_override));
    g_epss_mode = mode;
    if (mode == 0u) return;

    for (unsigned d = 0; d < 3u; ++d) {
        EpssWin &w = g_epss_dom[d];
        if (!epss_map(w, kEpssDomainBase[d])) continue;
        const uint32_t rawEn = epss_r32(w.va, kEpssRegEnable);
        const uint32_t rawSt = epss_r32(w.va, kEpssRegDomainSt);
        const uint32_t rawPs = epss_r32(w.va, kEpssRegPerfState);
        const uint32_t rawDcvs = epss_r32(w.va, kEpssRegDcvsCtrl);
        w.enabled = rawEn & 1u;
        w.preKHz = (rawSt & 0xffu) * kEpssXoKHz;
        uint32_t pick_khz = 0, rows = 0, max_khz = 0;
        const uint32_t cap_khz = cap_override ? cap_override : kEpssCapKHz[d];
        int32_t lvl = epss_pick_level(w.va, true, cap_khz, &pick_khz, &rows, &max_khz);
        w.rows = rows;
        w.maxNonTurboKHz = max_khz;
        w.activeLvl = lvl;
        w.activeKHz = pick_khz;
        uint32_t idle_khz = 0;
        int32_t ilvl = epss_pick_level(w.va, true, kEpssIdleCapKHz[d], &idle_khz, nullptr, nullptr);
        if (ilvl < 0) {
            ilvl = 0;
            idle_khz = epss_lut_khz(epss_r32(w.va, kEpssRegFreqLut));
        }
        w.idleLvl = ilvl;
        w.idleKHz = idle_khz;
        w.standbyLvl = 0;
        w.standbyKHz = epss_lut_khz(epss_r32(w.va, kEpssRegFreqLut));
        if (mode >= 2u && w.enabled == 1u && rows >= 2u && lvl >= 0 &&
            pick_khz >= 500000u && pick_khz <= 3200000u) {
            epss_w32(w.va, kEpssRegPerfState, static_cast<uint32_t>(lvl));
            if (epss_r32(w.va, kEpssRegDcvsCtrl) & 1u) {
                for (unsigned c = 1u; c < kEpssDomainCpus[d]; ++c) {
                    epss_w32(w.va, kEpssRegPerfState + c * 4u, static_cast<uint32_t>(lvl));
                }
            }
            w.voted = lvl;
            w.votedKHz = pick_khz;
        }
        IOLog("peridot-gov: d%u rawEn=0x%x en=%u st=0x%x ps=0x%x dcvs=0x%x rows=%u pre=%uMHz max=%uMHz voted=%d@%uMHz\n",
              d, rawEn, w.enabled, rawSt, rawPs, rawDcvs, w.rows, w.preKHz / 1000u, w.maxNonTurboKHz / 1000u,
              w.voted, w.votedKHz / 1000u);
    }

    if (epss_map(g_epss_l3, kEpssL3Base)) {
        g_epss_l3.enabled = epss_r32(g_epss_l3.va, kEpssRegEnable) & 1u;
        uint32_t l3_khz = 0, l3_rows = 0, l3_max = 0;
        int32_t lvl = epss_pick_level(g_epss_l3.va, false, kEpssL3CapKHz, &l3_khz, &l3_rows, &l3_max);
        g_epss_l3.rows = l3_rows;
        g_epss_l3.maxNonTurboKHz = l3_max;
        g_epss_l3.activeLvl = lvl;
        g_epss_l3.activeKHz = l3_khz;
        uint32_t l3_idle_khz = 0;
        int32_t l3_ilvl = epss_pick_level(g_epss_l3.va, false, kEpssL3IdleCapKHz, &l3_idle_khz, nullptr, nullptr);
        if (l3_ilvl < 0) {
            l3_ilvl = 0;
            l3_idle_khz = epss_lut_khz(epss_r32(g_epss_l3.va, kEpssRegFreqLut));
        }
        g_epss_l3.idleLvl = l3_ilvl;
        g_epss_l3.idleKHz = l3_idle_khz;
        g_epss_l3.standbyLvl = 0;
        g_epss_l3.standbyKHz = epss_lut_khz(epss_r32(g_epss_l3.va, kEpssRegFreqLut));
        if (mode >= 2u && g_epss_l3.enabled == 1u && l3_rows >= 2u && lvl >= 0 &&
            l3_khz >= 300000u && l3_khz <= 2400000u) {
            epss_w32(g_epss_l3.va, kEpssRegL3Vote, static_cast<uint32_t>(lvl));
            g_epss_l3.voted = lvl;
            g_epss_l3.votedKHz = l3_khz;
        }
        IOLog("peridot-gov: L3 en=%u rows=%u max=%uMHz voted=%d@%uMHz\n",
              g_epss_l3.enabled, g_epss_l3.rows, g_epss_l3.maxNonTurboKHz / 1000u,
              g_epss_l3.voted, g_epss_l3.votedKHz / 1000u);
    }
}

/* ---- Stock-aligned 3+4+1 Load-Based EPSS DVFS + TSENS Thermal Mitigation ---- */
enum PeridotPmState : uint32_t {
    kPmStandby = 0u,
    kPmIdle    = 1u,
    kPmActive  = 2u,
};

static constexpr uint32_t kStockMinKHz[3]     = {  595200u,  633600u,  633600u };
static constexpr uint32_t kStockMidLowKHz[3]  = {  902400u, 1056000u, 1094400u };
static constexpr uint32_t kStockHispeedKHz[3] = { 1113600u, 1190400u, 1459200u };
static constexpr uint32_t kStockHighKHz[3]    = { 1593600u, 1900800u, 2112000u };
static constexpr uint32_t kStockFmaxCapKHz[3] = { 2016000u, 2611200u, 2803200u };
static constexpr uint32_t kStockPwrKeyKHz[3]  = { 1804800u, 2572800u, 2457600u };
static constexpr uint32_t kStockInputBoost[3] = { 1593600u, 1900800u, 2112000u };

static volatile uint32_t g_pm_enabled = 0u;      /* Opt-in via peridot-pm=1 or peridot-cpufreq=3 */
static volatile uint32_t g_pm_gpu_enabled = 0u;  /* Opt-in with the governor (peridot-pm-gpu) */
static volatile uint32_t g_pm_started = 0u;
static volatile uint32_t g_pm_state = kPmActive;
static volatile uint32_t g_pm_cpu_state = kPmActive;
static volatile uint32_t g_pm_gpu_state = kPmActive;
static volatile uint32_t g_pm_wake_seq = 0u;
static volatile uint64_t g_pm_last_act_ms = 0ULL;
static volatile uint64_t g_pm_last_gpu_ms = 0ULL;
static volatile uint64_t g_pm_touch_boost_until = 0ULL;
static volatile uint64_t g_pm_orient_boost_until = 0ULL;
static volatile uint64_t g_pm_pwrkey_boost_until = 0ULL;
static volatile uint64_t g_pm_disp_off_ms = 0ULL;
static volatile uint32_t g_pm_cpu_hp_en = 0u; /* Opt-in via peridot-cpu-hotplug=1 */
static volatile uint32_t g_pm_cpu_off_mask = 0u;

static uint32_t g_pm_gpu_active_opp = 11u;
static uint32_t g_pm_gpu_active_bw  = 6u;
static volatile uint32_t g_pm_gpu_cur_opp = 11u;
static volatile uint32_t g_pm_gpu_cur_bw  = 6u;
static volatile uint32_t g_pm_gpu_th_opp  = 11u;
static volatile uint32_t g_pm_gpu_th_bw   = 6u;
static IOLock *g_pm_hfi_lock = nullptr;

static inline uint64_t pm_now_ms(void) {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void epss_vote_domain_khz(unsigned d, uint32_t target_khz, bool force_min) {
    if (g_epss_mode < 2u || d >= 3u) return;
    EpssWin &w = g_epss_dom[d];
    if (!w.va || w.enabled != 1u || w.rows < 2u) return;

    int32_t lvl = 0;
    uint32_t pick_khz = w.standbyKHz;
    if (!force_min) {
        lvl = epss_pick_level(w.va, true, target_khz, &pick_khz, nullptr, nullptr);
        if (lvl < 0) {
            lvl = 0;
            pick_khz = w.standbyKHz;
        }
    }
    if (lvl == w.voted) return;

    epss_w32(w.va, kEpssRegPerfState, static_cast<uint32_t>(lvl));
    if (epss_r32(w.va, kEpssRegDcvsCtrl) & 1u) {
        for (unsigned c = 1u; c < kEpssDomainCpus[d]; ++c) {
            epss_w32(w.va, kEpssRegPerfState + c * 4u, static_cast<uint32_t>(lvl));
        }
    }
    w.voted = lvl;
    w.votedKHz = pick_khz;
}

static void epss_vote_l3_khz(uint32_t target_khz, bool force_min) {
    if (g_epss_mode < 2u) return;
    if (!g_epss_l3.va || g_epss_l3.enabled != 1u || g_epss_l3.rows < 2u) return;

    int32_t lvl = 0;
    uint32_t pick_khz = g_epss_l3.standbyKHz;
    if (!force_min) {
        lvl = epss_pick_level(g_epss_l3.va, false, target_khz, &pick_khz, nullptr, nullptr);
        if (lvl < 0) {
            lvl = 0;
            pick_khz = g_epss_l3.standbyKHz;
        }
    }
    if (lvl == g_epss_l3.voted) return;

    epss_w32(g_epss_l3.va, kEpssRegL3Vote, static_cast<uint32_t>(lvl));
    g_epss_l3.voted = lvl;
    g_epss_l3.votedKHz = pick_khz;
}

struct GpuVoteReqCtx {
    uint32_t want_opp;
    uint32_t want_bw;
    uint32_t logical_state;
};

static bool pm_hfi_vote_under_gpu_idle_cb(void *arg) {
    const auto *req = static_cast<const GpuVoteReqCtx *>(arg);
    if (!req || !g_pm_hfi_lock || !peridot_gpu_hfi_vote_idle) return false;

    IOLockLock(g_pm_hfi_lock);
    const uint32_t cur_opp = __atomic_load_n(&g_pm_gpu_cur_opp, __ATOMIC_ACQUIRE);
    const uint32_t cur_bw  = __atomic_load_n(&g_pm_gpu_cur_bw,  __ATOMIC_ACQUIRE);
    if (req->want_opp == cur_opp && req->want_bw == cur_bw) {
        __atomic_store_n(&g_pm_gpu_state, req->logical_state, __ATOMIC_RELEASE);
        IOLockUnlock(g_pm_hfi_lock);
        return true;
    }

    uint32_t mhz = 0u;
    const int rc = peridot_gpu_hfi_vote_idle(req->want_opp, req->want_bw, &mhz);
    const bool ok = (rc == 0);
    if (ok) {
        __atomic_store_n(&g_pm_gpu_cur_opp, req->want_opp, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_gpu_cur_bw,  req->want_bw,  __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_gpu_state,   req->logical_state, __ATOMIC_RELEASE);
        if (&native_gpu_opp_info) {
            native_gpu_opp_info[0] = req->want_opp;
            native_gpu_opp_info[1] = req->want_bw;
            native_gpu_opp_info[2] = mhz;
            native_gpu_opp_info[3] = 0u;
        }
        __atomic_fetch_add(&peridot_pm_stats[5], 1u, __ATOMIC_RELAXED);
    } else {
        if (&native_gpu_opp_info) native_gpu_opp_info[3] = static_cast<uint32_t>(rc);
        __atomic_fetch_add(&peridot_pm_stats[6], 1u, __ATOMIC_RELAXED);
    }
    IOLockUnlock(g_pm_hfi_lock);
    return ok;
}

static bool pm_apply_gpu_opp_bw(uint32_t want_opp, uint32_t want_bw, uint32_t logical_state,
                                bool caller_holds_gpu_idle_lock = false) {
    if (!__atomic_load_n(&g_pm_gpu_enabled, __ATOMIC_ACQUIRE) ||
        !peridot_gpu_hfi_vote_idle || !g_pm_hfi_lock) {
        return false;
    }
    if (want_opp < 1u) want_opp = 1u;
    if (want_opp > g_pm_gpu_active_opp) want_opp = g_pm_gpu_active_opp;
    if (want_bw < 1u) want_bw = 1u;
    if (want_bw > g_pm_gpu_active_bw) want_bw = g_pm_gpu_active_bw;

    if (want_opp == __atomic_load_n(&g_pm_gpu_cur_opp, __ATOMIC_ACQUIRE) &&
        want_bw  == __atomic_load_n(&g_pm_gpu_cur_bw,  __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_pm_gpu_state, logical_state, __ATOMIC_RELEASE);
        return true;
    }

    GpuVoteReqCtx ctx{ want_opp, want_bw, logical_state };
    if (caller_holds_gpu_idle_lock) {
        return pm_hfi_vote_under_gpu_idle_cb(&ctx);
    }
    if (!native_adreno_exec_if_idle) return false;
    return native_adreno_exec_if_idle(pm_hfi_vote_under_gpu_idle_cb, &ctx);
}

static inline void pm_wake_worker(void) {
    __atomic_fetch_add(&g_pm_wake_seq, 1u, __ATOMIC_RELEASE);
    thread_wakeup_prim(const_cast<uint32_t *>(&g_pm_wake_seq), 0, 0);
}

static inline uint32_t sched_pick_cluster_khz(unsigned d, uint32_t util_pct) {
    if (util_pct >= 65u) return kStockFmaxCapKHz[d];
    if (util_pct >= 40u) return kStockHighKHz[d];
    if (util_pct >= 20u) return (d == 0u) ? kStockHispeedKHz[0] : (d == 1u ? 1593600u : 1804800u);
    if (util_pct >= 8u)  return kStockMidLowKHz[d];
    return kStockMinKHz[d];
}

struct CpuTickSnap {
    uint32_t busy[8];
    uint32_t total[8];
    bool valid;
};

static void sample_cluster_utils(CpuTickSnap &prev, uint32_t out_util[3]) {
    out_util[0] = out_util[1] = out_util[2] = 0u;
    if (!(&processor_array) || !(&processor_count) || !processor_cpu_load_info) return;
    uint32_t ncpu = processor_count;
    if (ncpu > 8u) ncpu = 8u;
    uint32_t curBusy[8]{}, curTot[8]{}, ucpu[8]{};
    for (uint32_t c = 0u; c < ncpu; ++c) {
        void *pr = processor_array[c];
        if (!pr) continue;
        uint32_t tk[4] = { 0u, 0u, 0u, 0u };
        processor_cpu_load_info(pr, tk);
        uint32_t busy = tk[0] + tk[1] + tk[3];
        uint32_t tot  = busy + tk[2];
        curBusy[c] = busy;
        curTot[c]  = tot;
        if (prev.valid) {
            uint32_t db = busy - prev.busy[c];
            uint32_t dt = tot  - prev.total[c];
            if (dt > 0u) {
                uint32_t pct = (db * 100u) / dt;
                if (pct > 100u) pct = 100u;
                ucpu[c] = pct;
            }
        }
    }
    for (uint32_t c = 0u; c < 8u; ++c) {
        prev.busy[c]  = curBusy[c];
        prev.total[c] = curTot[c];
    }
    prev.valid = true;

    /* SM8635 3+4+1: d0=CPU0..2 (A520), d1=CPU3..6 (A720), d2=CPU7 (X4) */
    uint32_t u0 = ucpu[0];
    if (ucpu[1] > u0) u0 = ucpu[1];
    if (ucpu[2] > u0) u0 = ucpu[2];

    uint32_t u1 = ucpu[3];
    if (ucpu[4] > u1) u1 = ucpu[4];
    if (ucpu[5] > u1) u1 = ucpu[5];
    if (ucpu[6] > u1) u1 = ucpu[6];

    out_util[0] = u0;
    out_util[1] = u1;
    out_util[2] = ucpu[7];
    peridot_sched_util[0] = u0;
    peridot_sched_util[1] = u1;
    peridot_sched_util[2] = ucpu[7];
}

static void pm_worker_thread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "peridot-pm-gov");
    uint32_t lastTouchSeq = (&native_touch_seq) ? native_touch_seq : 0u;
    uint32_t lastGpuSub = 0u, lastGpuRet = 0u;
    if (native_adreno_fences) (void)native_adreno_fences(&lastGpuSub, &lastGpuRet);
    uint64_t lastTickMs = pm_now_ms();
    __atomic_store_n(&g_pm_last_act_ms, lastTickMs, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pm_last_gpu_ms, lastTickMs, __ATOMIC_RELEASE);
    uint64_t accStandbyMs = 0ULL, accIdleMs = 0ULL, accActiveMs = 0ULL;
    CpuTickSnap cpuSnap{};
    uint32_t prevBtBytes = 0u;
    bool prevBtValid = false;
    uint64_t btAudioHoldUntilMs = 0ULL;

    for (;;) {
        const uint32_t seenWake = __atomic_load_n(&g_pm_wake_seq, __ATOMIC_ACQUIRE);
        const uint64_t now = pm_now_ms();
        const uint64_t dt = (now >= lastTickMs) ? (now - lastTickMs) : 0ULL;
        lastTickMs = now;

        if (peridot_thermal_sample) peridot_thermal_sample();
        PeridotThermalSnapshot th{};
        bool hasTh = (peridot_thermal_get_snapshot != nullptr) && (peridot_thermal_get_snapshot(&th) != 0);
        if (!hasTh) {
            th.cpu_cap_khz[0] = kStockFmaxCapKHz[0];
            th.cpu_cap_khz[1] = kStockFmaxCapKHz[1];
            th.cpu_cap_khz[2] = kStockFmaxCapKHz[2];
            th.l3_cap_khz     = 1593600u;
            th.gpu_max_opp    = g_pm_gpu_active_opp;
            th.gpu_max_bw     = g_pm_gpu_active_bw;
        }
        __atomic_store_n(&g_pm_gpu_th_opp, th.gpu_max_opp, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_gpu_th_bw,  th.gpu_max_bw,  __ATOMIC_RELEASE);

        uint32_t util[3] = { 0u, 0u, 0u };
        sample_cluster_utils(cpuSnap, util);

        const uint32_t curSt = __atomic_load_n(&g_pm_state, __ATOMIC_ACQUIRE);
        if (curSt == kPmStandby) accStandbyMs += dt;
        else if (curSt == kPmIdle) accIdleMs += dt;
        else accActiveMs += dt;
        peridot_pm_stats[11] = static_cast<uint32_t>(accStandbyMs / 1000ULL);
        peridot_pm_stats[12] = static_cast<uint32_t>(accIdleMs / 1000ULL);
        peridot_pm_stats[13] = static_cast<uint32_t>(accActiveMs / 1000ULL);

        if (!__atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE)) {
            if (curSt != kPmActive) {
                __atomic_store_n(&g_pm_state, kPmActive, __ATOMIC_RELEASE);
                peridot_pm_stats[1] = kPmActive;
            }
            for (unsigned d = 0u; d < 3u; ++d) {
                uint32_t cap = g_epss_dom[d].activeKHz;
                if (cap > th.cpu_cap_khz[d]) cap = th.cpu_cap_khz[d];
                epss_vote_domain_khz(d, cap, false);
            }
            uint32_t l3c = g_epss_l3.activeKHz;
            if (l3c > th.l3_cap_khz) l3c = th.l3_cap_khz;
            epss_vote_l3_khz(l3c, false);
            __atomic_store_n(&g_pm_cpu_state, kPmActive, __ATOMIC_RELEASE);
            (void)pm_apply_gpu_opp_bw(th.gpu_max_opp, th.gpu_max_bw, kPmActive);
            peridot_pm_stats[0] = 0u;
            (void)assert_wait_timeout(const_cast<uint32_t *>(&g_pm_wake_seq), 0, 500u, 1000000u);
            if (__atomic_load_n(&g_pm_wake_seq, __ATOMIC_ACQUIRE) == seenWake) {
                (void)thread_block(nullptr);
            } else {
                /* Woken between assert_wait_timeout and the recheck: must clear the waitq. */
                (void)clear_wait(current_thread(), THREAD_AWAKENED);
            }
            continue;
        }
        peridot_pm_stats[0] = peridot_gpu_hfi_vote_idle ? 2u : 1u;

        if (&native_touch_seq) {
            uint32_t tseq = native_touch_seq;
            if (tseq != lastTouchSeq || (&native_touch_count && native_touch_count > 0u)) {
                lastTouchSeq = tseq;
                __atomic_store_n(&g_pm_last_act_ms, now, __ATOMIC_RELEASE);
                __atomic_store_n(&g_pm_touch_boost_until, now + 450ULL, __ATOMIC_RELEASE);
            }
        }
        bool gpuBusy = false;
        uint32_t gpuSubPerSec = 0u;
        if (native_adreno_fences) {
            uint32_t sub = 0u, ret = 0u;
            if (native_adreno_fences(&sub, &ret)) {
                uint32_t dSub = sub - lastGpuSub;
                lastGpuSub = sub;
                if (dSub > 0u && dt > 0u) {
                    gpuSubPerSec = static_cast<uint32_t>((static_cast<uint64_t>(dSub) * 1000ULL) / dt);
                    __atomic_store_n(&g_pm_last_gpu_ms, now, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_pm_last_act_ms, now, __ATOMIC_RELEASE);
                }
                gpuBusy = (sub != ret);
            }
        }
        peridot_sched_util[3] = gpuSubPerSec;

        bool btAudioActive = false;
        if (&native_bt_stats) {
            const uint32_t curBtBytes = native_bt_stats[8] + native_bt_stats[9];
            if (prevBtValid && (curBtBytes - prevBtBytes) >= 256u) {
                btAudioHoldUntilMs = now + 4000ULL;
            }
            prevBtBytes = curBtBytes;
            prevBtValid = true;
            btAudioActive = (now < btAudioHoldUntilMs);
        }
        const bool dispOff = (&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
        const bool audioActive = (&native_audio_stats) && (native_audio_stats[3] != 0);
        const bool inCallActive = audioActive || ((&native_hid_prx_mode) && (__atomic_load_n(&native_hid_prx_mode, __ATOMIC_RELAXED) >= 2u));
        const bool rtAudioActive = btAudioActive || inCallActive;

        if (!dispOff || rtAudioActive || __atomic_load_n(&g_pm_cpu_hp_en, __ATOMIC_ACQUIRE) == 0u) {
            uint32_t curOff = __atomic_load_n(&g_pm_cpu_off_mask, __ATOMIC_ACQUIRE);
            if (curOff != 0u && peridot_cpu_set_online) {
                int lastRc = 0;
                for (int cpu = 3; cpu <= 7; ++cpu) {
                    if (curOff & (1u << cpu)) {
                        int rc = peridot_cpu_set_online(cpu, 1);
                        lastRc = rc;
                        if (rc == 0 || rc == 5) curOff &= ~(1u << cpu);
                    }
                }
                __atomic_store_n(&g_pm_cpu_off_mask, curOff, __ATOMIC_RELEASE);
                peridot_cpu_hp_stats[1] = curOff;
                peridot_cpu_hp_stats[5] = static_cast<uint32_t>(lastRc);
                __atomic_fetch_add(&peridot_cpu_hp_stats[3], 1u, __ATOMIC_RELAXED);
            }
        }

        if (dispOff) {
            __atomic_store_n(&peridot_orient_boost_active, 0u, __ATOMIC_RELEASE);
            uint64_t offAt = __atomic_load_n(&g_pm_disp_off_ms, __ATOMIC_ACQUIRE);
            if (offAt == 0ULL) {
                offAt = now;
                __atomic_store_n(&g_pm_disp_off_ms, offAt, __ATOMIC_RELEASE);
            }
            if ((now >= offAt + 300ULL) && !gpuBusy) {
                if (curSt != kPmStandby) {
                    __atomic_store_n(&g_pm_state, kPmStandby, __ATOMIC_RELEASE);
                    peridot_pm_stats[1] = kPmStandby;
                    __atomic_fetch_add(&peridot_pm_stats[2], 1u, __ATOMIC_RELAXED);
                }
                if (rtAudioActive) {
                    uint32_t a520 = kStockHispeedKHz[0];
                    uint32_t a720 = kStockHighKHz[1];
                    uint32_t x4   = kStockHighKHz[2];
                    uint32_t l3bt = 1209600u;
                    if (a520 > th.cpu_cap_khz[0]) a520 = th.cpu_cap_khz[0];
                    if (a720 > th.cpu_cap_khz[1]) a720 = th.cpu_cap_khz[1];
                    if (x4   > th.cpu_cap_khz[2]) x4   = th.cpu_cap_khz[2];
                    if (l3bt > th.l3_cap_khz) l3bt = th.l3_cap_khz;
                    epss_vote_domain_khz(0u, a520, false);
                    epss_vote_domain_khz(1u, a720, false);
                    epss_vote_domain_khz(2u, x4,   false);
                    epss_vote_l3_khz(l3bt, false);
                } else if (audioActive) {
                    uint32_t a520 = kStockHispeedKHz[0];
                    if (a520 > th.cpu_cap_khz[0]) a520 = th.cpu_cap_khz[0];
                    epss_vote_domain_khz(0u, a520, false);
                    epss_vote_domain_khz(1u, 0u, true);
                    epss_vote_domain_khz(2u, 0u, true);
                    epss_vote_l3_khz(0u, true);
                } else {
                    epss_vote_domain_khz(0u, 0u, true);
                    epss_vote_domain_khz(1u, 0u, true);
                    epss_vote_domain_khz(2u, 0u, true);
                    epss_vote_l3_khz(0u, true);
                }
                __atomic_store_n(&g_pm_cpu_state, kPmStandby, __ATOMIC_RELEASE);
                (void)pm_apply_gpu_opp_bw(1u, 1u, kPmStandby);

                if (!rtAudioActive &&
                    __atomic_load_n(&g_pm_cpu_hp_en, __ATOMIC_ACQUIRE) != 0u &&
                    peridot_cpu_set_online &&
                    (now >= offAt + 2000ULL)) {
                    uint32_t curOff = __atomic_load_n(&g_pm_cpu_off_mask, __ATOMIC_ACQUIRE);
                    const uint32_t wantOff = 0xF8u;
                    if ((curOff & wantOff) != wantOff) {
                        int lastRc = 0;
                        bool anyChanged = false;
                        for (int cpu = 7; cpu >= 3; --cpu) {
                            if ((curOff & (1u << cpu)) == 0u) {
                                if ((&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) == 0u)) break;
                                int rc = peridot_cpu_set_online(cpu, 0);
                                lastRc = rc;
                                if (rc == 0) {
                                    curOff |= (1u << cpu);
                                    anyChanged = true;
                                }
                            }
                        }
                        __atomic_store_n(&g_pm_cpu_off_mask, curOff, __ATOMIC_RELEASE);
                        peridot_cpu_hp_stats[1] = curOff;
                        peridot_cpu_hp_stats[4] = static_cast<uint32_t>(lastRc);
                        if (anyChanged) __atomic_fetch_add(&peridot_cpu_hp_stats[2], 1u, __ATOMIC_RELAXED);
                    }
                }
                if (&native_battery_stats && native_battery_stats[0] >= 4) {
                    int32_t ma = native_battery_stats[3];
                    peridot_pm_stats[15] = static_cast<uint32_t>(ma);
                    if (ma < 0) {
                        uint32_t absMa = static_cast<uint32_t>(-ma);
                        uint32_t curMin = peridot_pm_stats[14];
                        if (curMin == 0u || absMa < curMin) peridot_pm_stats[14] = absMa;
                    }
                }
            }
        } else {
            __atomic_store_n(&g_pm_disp_off_ms, 0ULL, __ATOMIC_RELEASE);
            const bool pwrKeyBoost = (now < __atomic_load_n(&g_pm_pwrkey_boost_until, __ATOMIC_ACQUIRE));
            const bool touchBoost  = (now < __atomic_load_n(&g_pm_touch_boost_until, __ATOMIC_ACQUIRE));
            const bool orientBoost = (now < __atomic_load_n(&g_pm_orient_boost_until, __ATOMIC_ACQUIRE));
            __atomic_store_n(&peridot_orient_boost_active, orientBoost ? 1u : 0u, __ATOMIC_RELEASE);

            const bool a520High = (util[0] >= 75u);
            for (unsigned d = 0u; d < 3u; ++d) {
                uint32_t f = sched_pick_cluster_khz(d, util[d]);
                if (d == 2u && (util[1] >= 40u || gpuSubPerSec >= 15u) && f < kStockHispeedKHz[2]) f = kStockHispeedKHz[2];
                if (a520High && d >= 1u && f < kStockHighKHz[d]) f = kStockHighKHz[d];
                if (btAudioActive && d >= 1u && f < kStockHighKHz[d]) f = kStockHighKHz[d];
                if (orientBoost && d >= 1u && f < kStockFmaxCapKHz[d]) f = kStockFmaxCapKHz[d];
                if (touchBoost && f < kStockInputBoost[d]) f = kStockInputBoost[d];
                if (pwrKeyBoost && f < kStockPwrKeyKHz[d]) f = kStockPwrKeyKHz[d];
                if (f > th.cpu_cap_khz[d]) f = th.cpu_cap_khz[d];
                epss_vote_domain_khz(d, f, false);
            }

            uint32_t maxU = util[0];
            if (util[1] > maxU) maxU = util[1];
            if (util[2] > maxU) maxU = util[2];
            uint32_t l3Tgt = (maxU >= 65u || orientBoost) ? 1593600u :
                             (maxU >= 40u || pwrKeyBoost || btAudioActive || touchBoost) ? 1209600u :
                             (maxU >= 20u)  ?  806400u : 403200u;
            if (l3Tgt > th.l3_cap_khz) l3Tgt = th.l3_cap_khz;
            epss_vote_l3_khz(l3Tgt, false);

            const uint64_t lastGpuMs = __atomic_load_n(&g_pm_last_gpu_ms, __ATOMIC_ACQUIRE);
            const bool gpuIdleLong = (!gpuBusy && !touchBoost && !pwrKeyBoost && (now >= lastGpuMs + 2500ULL));
            uint32_t wantOpp = gpuIdleLong ? 3u : g_pm_gpu_active_opp;
            uint32_t wantBw  = gpuIdleLong ? 3u : g_pm_gpu_active_bw;
            uint32_t gpuSt   = gpuIdleLong ? kPmIdle : kPmActive;
            if (wantOpp > th.gpu_max_opp) wantOpp = th.gpu_max_opp;
            if (wantBw  > th.gpu_max_bw)  wantBw  = th.gpu_max_bw;
            (void)pm_apply_gpu_opp_bw(wantOpp, wantBw, gpuSt, false);

            const bool isActive = pwrKeyBoost || touchBoost || (maxU >= 50u) || (gpuSubPerSec > 25u);
            const uint32_t wantSt = isActive ? kPmActive : kPmIdle;
            __atomic_store_n(&g_pm_cpu_state, wantSt, __ATOMIC_RELEASE);
            if (wantSt != curSt) {
                __atomic_store_n(&g_pm_state, wantSt, __ATOMIC_RELEASE);
                peridot_pm_stats[1] = wantSt;
                __atomic_fetch_add(&peridot_pm_stats[(wantSt == kPmIdle) ? 3u : 4u], 1u, __ATOMIC_RELAXED);
            }
        }

        const bool activeBurst = !dispOff && (
            now < __atomic_load_n(&g_pm_touch_boost_until, __ATOMIC_ACQUIRE) ||
            now < __atomic_load_n(&g_pm_pwrkey_boost_until, __ATOMIC_ACQUIRE) ||
            now < __atomic_load_n(&g_pm_orient_boost_until, __ATOMIC_ACQUIRE) ||
            gpuBusy || gpuSubPerSec > 0u);
        const uint32_t sleepMs = (dispOff && __atomic_load_n(&g_pm_state, __ATOMIC_ACQUIRE) == kPmStandby)
            ? 1000u : (activeBurst ? 50u : 100u);
        if (__atomic_load_n(&g_pm_wake_seq, __ATOMIC_ACQUIRE) == seenWake) {
            (void)assert_wait_timeout(const_cast<uint32_t *>(&g_pm_wake_seq), 0, sleepMs, 1000000u);
            if (__atomic_load_n(&g_pm_wake_seq, __ATOMIC_ACQUIRE) == seenWake) {
                (void)thread_block(nullptr);
            } else {
                /* Woken between assert_wait_timeout and the recheck: must clear the waitq. */
                (void)clear_wait(current_thread(), THREAD_AWAKENED);
            }
        }
    }
}

}  // namespace

extern "C" void peridot_power_gov_probe(void) {
    if (__atomic_exchange_n(&g_pm_started, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    /* Default OFF. PeridotPower.cpp owns the EPSS registers whenever
     * sheng-pmgr=2 with peridot-cpufreq=1/2/<MHz> (mainline board.toml);
     * this governor must be explicitly opted in and never co-owns EPSS. */
    uint32_t pmArg = 0u;
    const bool pmExplicit = PE_parse_boot_argn("peridot-pm", &pmArg, sizeof(pmArg)) != 0;
    uint32_t cfArg = 0u;
    const bool cfExplicit = PE_parse_boot_argn("peridot-cpufreq", &cfArg, sizeof(cfArg)) != 0;
    uint32_t shengPmgr = 0u;
    const bool shengPmgr2 = PE_parse_boot_argn("sheng-pmgr", &shengPmgr, sizeof(shengPmgr)) != 0 && shengPmgr == 2u;
    const bool peridotPowerOwnsEpss = shengPmgr2 && cfExplicit && cfArg != 0u && cfArg != 3u;
    const bool optIn = pmExplicit ? (pmArg != 0u) : (cfExplicit && cfArg == 3u);
    if (!optIn || peridotPowerOwnsEpss) {
        __atomic_store_n(&g_pm_enabled, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_gpu_enabled, 0u, __ATOMIC_RELEASE);
        peridot_pm_stats[0] = 0u;
        if (optIn && peridotPowerOwnsEpss) {
            IOLog("peridot-gov: disabled (PeridotPower owns EPSS: sheng-pmgr=2 peridot-cpufreq=%u)\n", cfArg);
        }
        return;
    }
    __atomic_store_n(&g_pm_enabled, 1u, __ATOMIC_RELEASE);

    uint32_t pmGpuArg = 1u;
    if (PE_parse_boot_argn("peridot-pm-gpu", &pmGpuArg, sizeof(pmGpuArg))) {
        __atomic_store_n(&g_pm_gpu_enabled, pmGpuArg ? 1u : 0u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&g_pm_gpu_enabled, 1u, __ATOMIC_RELEASE);
    }
    uint32_t hpArg = 0u; /* Default off until PSCI hotplug is enabled on mainline */
    (void)PE_parse_boot_argn("peridot-cpu-hotplug", &hpArg, sizeof(hpArg));
    __atomic_store_n(&g_pm_cpu_hp_en, hpArg ? 1u : 0u, __ATOMIC_RELEASE);
    peridot_cpu_hp_stats[0] = hpArg ? 1u : 0u;

    cpufreq_hw_init();
    g_pm_hfi_lock = IOLockAlloc();
    peridot_pm_stats[0] = __atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE) ? 1u : 0u;
    peridot_pm_stats[1] = kPmActive;

    {
        register uint64_t x0 __asm__("x0") = 0x84000000ULL;
        register uint64_t x1 __asm__("x1") = 0ULL;
        register uint64_t x2 __asm__("x2") = 0ULL;
        register uint64_t x3 __asm__("x3") = 0ULL;
        __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                         :: "x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
        peridot_psci_info[0] = static_cast<uint32_t>(x0);
        x0 = 0x8400000AULL; x1 = 0xC4000001ULL; x2 = 0ULL; x3 = 0ULL;
        __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                         :: "x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
        peridot_psci_info[1] = static_cast<uint32_t>(x0);
    }

    thread_t th = nullptr;
    if (kernel_thread_start(pm_worker_thread, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
        IOLog("peridot-gov: dynamic EPSS governor started (en=%u gpu_pm=%u hp=%u)\n",
              g_pm_enabled, g_pm_gpu_enabled, hpArg);
    }
}

extern "C" uint32_t peridot_cpu_hotplug_toggle(void) {
    uint32_t prev = __atomic_load_n(&g_pm_cpu_hp_en, __ATOMIC_ACQUIRE);
    uint32_t next = prev ? 0u : 1u;
    __atomic_store_n(&g_pm_cpu_hp_en, next, __ATOMIC_RELEASE);
    peridot_cpu_hp_stats[0] = next;
    __atomic_fetch_add(&g_pm_wake_seq, 1u, __ATOMIC_ACQ_REL);
    thread_wakeup(const_cast<uint32_t *>(&g_pm_wake_seq));
    return next;
}

extern "C" void peridot_power_on_display_change(uint32_t displayOn) {
    const uint64_t now = pm_now_ms();
    if (displayOn) {
        __atomic_fetch_add(&peridot_pm_stats[9], 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_pm_disp_off_ms, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_last_act_ms, now, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_pwrkey_boost_until, now + 400ULL, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_pm_state, kPmActive, __ATOMIC_RELEASE);
            peridot_pm_stats[1] = kPmActive;
            __atomic_fetch_add(&peridot_pm_stats[4], 1u, __ATOMIC_RELAXED);
            for (unsigned d = 0u; d < 3u; ++d) {
                epss_vote_domain_khz(d, kStockPwrKeyKHz[d], false);
            }
            epss_vote_l3_khz(1209600u, false);
            __atomic_store_n(&g_pm_cpu_state, kPmActive, __ATOMIC_RELEASE);
        }
    } else {
        __atomic_fetch_add(&peridot_pm_stats[10], 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_pm_disp_off_ms, now, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_pwrkey_boost_until, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pm_touch_boost_until, 0ULL, __ATOMIC_RELEASE);
    }
    pm_wake_worker();
}

extern "C" void peridot_power_prepare_gpu_submit(void) {
    if (!__atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = pm_now_ms();
    __atomic_store_n(&g_pm_last_gpu_ms, now, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pm_last_act_ms, now, __ATOMIC_RELEASE);
    uint32_t wantOpp = g_pm_gpu_active_opp;
    uint32_t wantBw  = g_pm_gpu_active_bw;
    const uint32_t thOpp = __atomic_load_n(&g_pm_gpu_th_opp, __ATOMIC_ACQUIRE);
    const uint32_t thBw  = __atomic_load_n(&g_pm_gpu_th_bw,  __ATOMIC_ACQUIRE);
    if (thOpp >= 1u && wantOpp > thOpp) wantOpp = thOpp;
    if (thBw  >= 1u && wantBw  > thBw)  wantBw  = thBw;
    if (__atomic_load_n(&g_pm_gpu_cur_opp, __ATOMIC_ACQUIRE) != wantOpp ||
        __atomic_load_n(&g_pm_gpu_cur_bw,  __ATOMIC_ACQUIRE) != wantBw) {
        __atomic_fetch_add(&peridot_pm_stats[7], 1u, __ATOMIC_RELAXED);
        (void)pm_apply_gpu_opp_bw(wantOpp, wantBw, kPmActive, true);
    }
}

extern "C" void peridot_power_note_gpu_submit(void) {
    if (!__atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = pm_now_ms();
    __atomic_store_n(&g_pm_last_gpu_ms, now, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pm_last_act_ms, now, __ATOMIC_RELEASE);
}

extern "C" void peridot_power_note_orient_change(void) {
    if (!__atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE)) return;
    if ((&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u)) return;
    const uint64_t now = pm_now_ms();
    __atomic_store_n(&g_pm_last_act_ms, now, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pm_orient_boost_until, now + 1500ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&peridot_orient_boost_active, 1u, __ATOMIC_RELEASE);
    PeridotThermalSnapshot th{};
    bool hasTh = (peridot_thermal_get_snapshot != nullptr) && (peridot_thermal_get_snapshot(&th) != 0);
    uint32_t a720 = hasTh ? th.cpu_cap_khz[1] : kStockFmaxCapKHz[1];
    uint32_t x4   = hasTh ? th.cpu_cap_khz[2] : kStockFmaxCapKHz[2];
    uint32_t l3   = hasTh ? th.l3_cap_khz     : 1593600u;
    if (a720 > kStockFmaxCapKHz[1]) a720 = kStockFmaxCapKHz[1];
    if (x4   > kStockFmaxCapKHz[2]) x4   = kStockFmaxCapKHz[2];
    if (l3   > 1593600u)            l3   = 1593600u;
    if (g_epss_dom[1].votedKHz < a720) epss_vote_domain_khz(1u, a720, false);
    if (g_epss_dom[2].votedKHz < x4)   epss_vote_domain_khz(2u, x4, false);
    if (g_epss_l3.votedKHz < l3)       epss_vote_l3_khz(l3, false);
    pm_wake_worker();
}

/* 450 ms thermal-capped touch boost across A520/A720/X4 + L3 */
extern "C" void peridot_power_note_touch_activity(void) {
    if (!__atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = pm_now_ms();
    __atomic_store_n(&g_pm_last_act_ms, now, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pm_touch_boost_until, now + 450ULL, __ATOMIC_RELEASE);
    PeridotThermalSnapshot th{};
    bool hasTh = (peridot_thermal_get_snapshot != nullptr) && (peridot_thermal_get_snapshot(&th) != 0);
    uint32_t t0 = kStockInputBoost[0];
    uint32_t t1 = kStockInputBoost[1];
    uint32_t t2 = kStockInputBoost[2];
    uint32_t tl3 = 1209600u;
    if (hasTh) {
        if (t0 > th.cpu_cap_khz[0]) t0 = th.cpu_cap_khz[0];
        if (t1 > th.cpu_cap_khz[1]) t1 = th.cpu_cap_khz[1];
        if (t2 > th.cpu_cap_khz[2]) t2 = th.cpu_cap_khz[2];
        if (tl3 > th.l3_cap_khz)    tl3 = th.l3_cap_khz;
    }
    if (g_epss_dom[0].votedKHz < t0 || g_epss_dom[1].votedKHz < t1 ||
        g_epss_dom[2].votedKHz < t2 || g_epss_l3.votedKHz < tl3) {
        __atomic_fetch_add(&peridot_pm_stats[8], 1u, __ATOMIC_RELAXED);
        if (g_epss_dom[0].votedKHz < t0) epss_vote_domain_khz(0u, t0, false);
        if (g_epss_dom[1].votedKHz < t1) epss_vote_domain_khz(1u, t1, false);
        if (g_epss_dom[2].votedKHz < t2) epss_vote_domain_khz(2u, t2, false);
        if (g_epss_l3.votedKHz < tl3)    epss_vote_l3_khz(tl3, false);
        pm_wake_worker();
    }
}

extern "C" uint32_t peridot_power_toggle_enabled(void) {
    uint32_t cur = __atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE);
    uint32_t nxt = cur ? 0u : 1u;
    __atomic_store_n(&g_pm_enabled, nxt, __ATOMIC_RELEASE);
    pm_wake_worker();
    return nxt;
}

extern "C" uint32_t peridot_power_status_text(char *buf, uint32_t cap) {
    if (!buf || cap < 64u) return 0u;
    static const char *const kStNames[3] = { "STANDBY", "IDLE", "ACTIVE" };
    uint32_t st = __atomic_load_n(&g_pm_state, __ATOMIC_ACQUIRE);
    if (st > 2u) st = 2u;
    uint32_t dispOff = (&peridot_display_off) ? __atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) : 0u;
    uint32_t gOpp = (&native_gpu_opp_info) ? native_gpu_opp_info[0] : 0u;
    uint32_t gBw  = (&native_gpu_opp_info) ? native_gpu_opp_info[1] : 0u;
    uint32_t gMhz = (&native_gpu_opp_info) ? native_gpu_opp_info[2] : 0u;
    int n = gov_snprintf(buf, cap,
                         "PM: en=%u(%u) st=%s dispOff=%u util=(%u%%/%u%%/%u%%,gpu=%u/s) gpuOpp=%u(%uMHz,bw=%u,chg=%u,err=%u) sec(S/I/A)=%u/%u/%u sbyMa(min/last)=-%u/%d",
                         __atomic_load_n(&g_pm_enabled, __ATOMIC_ACQUIRE),
                         peridot_pm_stats[0], kStNames[st], dispOff,
                         peridot_sched_util[0], peridot_sched_util[1], peridot_sched_util[2], peridot_sched_util[3],
                         gOpp, gMhz, gBw, peridot_pm_stats[5], peridot_pm_stats[6],
                         peridot_pm_stats[11], peridot_pm_stats[12], peridot_pm_stats[13],
                         peridot_pm_stats[14], static_cast<int32_t>(peridot_pm_stats[15]));
    return (n > 0) ? (static_cast<uint32_t>(n) < cap ? static_cast<uint32_t>(n) : (cap - 1u)) : 0u;
}

extern "C" uint32_t peridot_cpufreq_status_text(char *buf, uint32_t cap) {
    if (!buf || cap < 32u) return 0u;
    int n = gov_snprintf(buf, cap, "CPUFREQ(m=%u)", g_epss_mode);
    if (n < 0) return 0u;
    uint32_t pos = static_cast<uint32_t>(n);
    for (unsigned d = 0; d < 3u && pos + 1u < cap; ++d) {
        const EpssWin &w = g_epss_dom[d];
        if (!w.va) {
            int k = gov_snprintf(buf + pos, cap - pos, " d%u:nomap", d);
            if (k > 0) pos += static_cast<uint32_t>(k);
            continue;
        }
        uint32_t cur = ((epss_r32(w.va, kEpssRegDomainSt) & 0xffu) * kEpssXoKHz) / 1000u;
        int k = gov_snprintf(buf + pos, cap - pos, " d%u:e%u(%ur)pre%u->c%u/v%d@%u",
                             d, w.enabled, w.rows, w.preKHz / 1000u, cur, w.voted, w.votedKHz / 1000u);
        if (k > 0) pos += static_cast<uint32_t>(k);
    }
    if (pos + 1u < cap) {
        if (!g_epss_l3.va) {
            int k = gov_snprintf(buf + pos, cap - pos, " L3:nomap");
            if (k > 0) pos += static_cast<uint32_t>(k);
        } else {
            int k = gov_snprintf(buf + pos, cap - pos, " L3:e%u(%ur)v%d@%u",
                                 g_epss_l3.enabled, g_epss_l3.rows, g_epss_l3.voted, g_epss_l3.votedKHz / 1000u);
            if (k > 0) pos += static_cast<uint32_t>(k);
        }
    }
    return pos < cap ? pos : (cap - 1u);
}
