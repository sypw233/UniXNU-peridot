/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F296_THERMAL_SCHED:
 * Qualcomm SM8635 (Cliffs / Peridot) TSENS v2 Hardware Temperature Sensor Driver (3 controllers, 35 sensors)
 * + Stock-aligned 5-Level Hysteresis Thermal Mitigation + PeridotThermal IOService telemetry.
 *
 * Verified directly against stock peridot-hos3-stock.dts & Linux drivers/thermal/qcom/tsens-v2.c:
 *   - tsens0 (14 sensors): TM=0x0c228000, SROT=0x0c222000  [aoss-0, cpuss-0/1, A720 x8, X4 x3]
 *   - tsens1 (16 sensors): TM=0x0c229000, SROT=0x0c223000  [aoss-1, A520 x3, NSP x4, GPU x4, video, ddr, cam x2]
 *   - tsens2 ( 5 sensors): TM=0x0c22a000, SROT=0x0c224000  [aoss-2, mdmss x4]
 *   - SROT +0x00 = HW_VER ([31:28]=major==2, [27:16]=minor, [15:0]=step)
 *   - SROT +0x04 = SROT_CTRL (bit0=TSENS_EN, bits[26:3]=SENSOR_EN mask)
 *   - TM   +0x00 = TRDY (bit0=TRDY)
 *   - TM   +0xA0 + 4*n = TM_Sn_STATUS (bit21=VALID, bits[11:0]=signed 12-bit LAST_TEMP in 0.1 degC)
 */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "PeridotThermal.h"

extern "C" {
extern volatile int32_t native_battery_stats[16] __attribute__((weak_import));
extern volatile uint32_t peridot_display_off __attribute__((weak_import));
/* Exported compact telemetry for [g]/[k]:
 * [0]=ready(1..3) [1]=sensorsOnline [2]=socMax_mC [3]=silver_mC [4]=gold_mC [5]=prime_mC
 * [6]=gpu_mC [7]=ddr_mC [8]=nsp_mC [9]=aoss_mC [10]=batt_mC [11]=thermalLevel
 * [12]=mitEnabled [13]=pollCount [14]=transitions [15]=hwVer0 */
volatile int32_t native_thermal_stats[16] = {};
}

namespace {

constexpr uint64_t kTsensMapSize   = 0x1000ULL;
constexpr uint32_t kSrotOffHwVer   = 0x00u;
constexpr uint32_t kSrotOffCtrl    = 0x04u;
constexpr uint32_t kTmOffTrdy      = 0x00u;
constexpr uint32_t kTmOffSnStatus  = 0xA0u;
constexpr uint32_t kSnValidBit     = (1u << 21);
constexpr uint32_t kSnTempMask     = 0xFFFu;
constexpr int32_t  kTempInvalidMc  = -999000;

struct TsensCtrlCfg {
    uint64_t tm_phys;
    uint64_t srot_phys;
    uint32_t num_sensors;
    uint32_t flat_base;
};

static constexpr TsensCtrlCfg kCtrls[PERIDOT_TSENS_CTRL_COUNT] = {
    { 0x0c228000ULL, 0x0c222000ULL, 14u,  0u }, /* tsens0 */
    { 0x0c229000ULL, 0x0c223000ULL, 16u, 14u }, /* tsens1 */
    { 0x0c22a000ULL, 0x0c224000ULL,  5u, 30u }, /* tsens2 */
};

static const char *const kSensorNames[PERIDOT_TSENS_TOTAL_COUNT] = {
    /* tsens0 [0..13] */
    "aoss-0", "cpuss-0", "cpuss-1",
    "cpu-1-0-0", "cpu-1-0-1", "cpu-1-1-0", "cpu-1-1-1",
    "cpu-1-2-0", "cpu-1-2-1", "cpu-1-3-0", "cpu-1-3-1",
    "cpu-2-0-0", "cpu-2-0-1", "cpu-2-0-2",
    /* tsens1 [14..29] */
    "aoss-1", "cpu-0-0-0", "cpu-0-1-0", "cpu-0-2-0",
    "nsphvx-0", "nsphvx-1", "nsphmx-0", "nsphmx-1",
    "gpuss-0", "gpuss-1", "gpuss-2", "gpuss-3",
    "video", "ddr", "camera-0", "camera-1",
    /* tsens2 [30..34] */
    "aoss-2", "mdmss-0", "mdmss-1", "mdmss-2", "mdmss-3"
};

/* Stock Peridot SM8635 mitigation ladder (aligned with stock sched_fmax_cap & GPU tj_cfg=95C) */
struct ThermalLevelPolicy {
    uint32_t cpu_cap_khz[3]; /* d0(A520), d1(A720), d2(X4) */
    uint32_t l3_cap_khz;
    uint32_t gpu_max_opp;
    uint32_t gpu_max_bw;
};

/* f299: Domain-decoupled thermal policy using ONLY hardware-verified GPU OPP/BW pairs from ShengGmuVotesSource.h:
 *   OPP11/BW6 (1000MHz/16.5GB/s) and OPP6/BW4 (736MHz/12.4GB/s).
 *   Removed OPP8/BW5 which caused Adreno 735 RBBM_HANG_DETECT (0x800000) in f297 & f298! */
static constexpr ThermalLevelPolicy kLevelPolicies[5] = {
    /* L0 Normal   */ { { 2016000u, 2611200u, 2803200u }, 1593600u, 11u, 6u },
    /* L1 Mild     */ { { 1804800u, 2208000u, 2304000u }, 1401600u, 11u, 6u },
    /* L2 Moderate */ { { 1593600u, 1804800u, 1881600u }, 1209600u, 11u, 6u },
    /* L3 Heavy    */ { { 1190400u, 1401600u, 1459200u },  806400u,  6u, 4u },
    /* L4 Emerg    */ { {  806400u,  960000u, 1056000u },  595200u,  6u, 4u },
};

/* Hysteresis thresholds in mC (f299 stock-aligned SM8635 cliffs thresholds with debounce) */
struct ThermalThresh {
    int32_t soc_up, gpu_up, batt_up;
    int32_t soc_dn, gpu_dn, batt_dn;
};

static constexpr ThermalThresh kThresh[4] = {
    /* L1 */ { 75000, 72000, 41000,  70000, 67000, 39500 },
    /* L2 */ { 83000, 78000, 43000,  77000, 72000, 41500 },
    /* L3 */ { 90000, 85000, 45000,  83000, 79000, 43500 },
    /* L4 */ { 95000, 92000, 47000,  87000, 84000, 45000 },
};

struct TsensMmio {
    IOMemoryMap *tm_map;
    IOMemoryMap *srot_map;
    volatile uint32_t *tm;
    volatile uint32_t *srot;
    uint32_t hw_ver;
    uint32_t ctrl;
    uint32_t en_mask;
    bool ok;
};

/* Heap-allocated state to keep kernel __DATA/__BSS minimal */
struct PeridotThermalState {
    TsensMmio ctrl[PERIDOT_TSENS_CTRL_COUNT];
    int32_t temps_mc[PERIDOT_TSENS_TOTAL_COUNT];
    uint8_t valid[PERIDOT_TSENS_TOTAL_COUNT];
    PeridotThermalSnapshot snap;
    uint64_t last_sample_ms;
    uint64_t last_publish_ms;
    uint32_t mit_enabled;
    uint32_t cur_level;
    uint32_t up_streak;
    uint32_t dn_streak;
};

static PeridotThermalState *gTh = nullptr;
static IOSimpleLock *gThLock = nullptr;
static volatile uint32_t gThInited = 0u;



static inline uint64_t thNowMs(void) {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static inline uint32_t thRd32(volatile uint32_t *base, uint32_t off) {
    return base[off >> 2];
}

static bool mapMmioPage(uint64_t phys, IOMemoryMap **outMap, volatile uint32_t **outPtr) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, kTsensMapSize);
    if (!mem) return false;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!m) return false;
    *outMap = m;
    *outPtr = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    return (*outPtr != nullptr);
}

static bool readTsensSensorMc(volatile uint32_t *tm, uint32_t sid, int32_t *outMc) {
    const uint32_t off = kTmOffSnStatus + sid * 4u;
    for (unsigned tries = 0u; tries < 3u; ++tries) {
        uint32_t reg = thRd32(tm, off);
        if (reg & kSnValidBit) {
            int32_t raw = static_cast<int32_t>(reg & kSnTempMask);
            if (raw & 0x800) raw -= 0x1000; /* 12-bit two's complement */
            int32_t mc = raw * 100;         /* 0.1 degC -> milli-Celsius */
            if (mc >= -40000 && mc <= 150000) {
                *outMc = mc;
                return true;
            }
        }
        IODelay(2);
    }
    return false;
}

static inline int32_t maxMc(int32_t a, int32_t b) {
    if (a == kTempInvalidMc) return b;
    if (b == kTempInvalidMc) return a;
    return (a > b) ? a : b;
}

static uint32_t computeThermalLevel(uint32_t cur, int32_t soc, int32_t gpu, int32_t batt) {
    /* Escalate immediately if any domain crosses a higher threshold */
    uint32_t lvl = cur;
    for (uint32_t next = lvl + 1u; next <= 4u; ++next) {
        const ThermalThresh &t = kThresh[next - 1u];
        if ((soc != kTempInvalidMc && soc >= t.soc_up) ||
            (gpu != kTempInvalidMc && gpu >= t.gpu_up) ||
            (batt > 0 && batt >= t.batt_up)) {
            lvl = next;
        }
    }
    if (lvl != cur) return lvl;

    /* Step down only when all domains drop below hysteresis floor */
    while (lvl > 0u) {
        const ThermalThresh &t = kThresh[lvl - 1u];
        bool socOk  = (soc  == kTempInvalidMc || soc  <= t.soc_dn);
        bool gpuOk  = (gpu  == kTempInvalidMc || gpu  <= t.gpu_dn);
        bool battOk = (batt <= 0              || batt <= t.batt_dn);
        if (socOk && gpuOk && battOk) {
            --lvl;
        } else {
            break;
        }
    }
    return lvl;
}

static void sampleLocked(PeridotThermalState *st, uint64_t now) {
    uint32_t online = 0u;
    int32_t socMax = kTempInvalidMc;
    uint32_t socMaxIdx = 0u;
    for (uint32_t c = 0u; c < PERIDOT_TSENS_CTRL_COUNT; ++c) {
        TsensMmio &cm = st->ctrl[c];
        if (!cm.ok || !cm.tm) continue;
        const uint32_t n = kCtrls[c].num_sensors;
        const uint32_t base = kCtrls[c].flat_base;
        for (uint32_t s = 0u; s < n; ++s) {
            const uint32_t flat = base + s;
            if ((cm.en_mask & (1u << s)) == 0u) {
                st->valid[flat] = 0u;
                st->temps_mc[flat] = kTempInvalidMc;
                continue;
            }
            int32_t mc = kTempInvalidMc;
            if (readTsensSensorMc(cm.tm, s, &mc)) {
                st->temps_mc[flat] = mc;
                st->valid[flat] = 1u;
                ++online;
                if (socMax == kTempInvalidMc || mc > socMax) {
                    socMax = mc;
                    socMaxIdx = flat;
                }
            } else {
                st->valid[flat] = 0u;
            }
        }
    }

    int32_t silverMax = kTempInvalidMc;
    for (uint32_t i = 15u; i <= 17u; ++i) if (st->valid[i]) silverMax = maxMc(silverMax, st->temps_mc[i]);

    int32_t goldMax = kTempInvalidMc;
    for (uint32_t i = 3u; i <= 10u; ++i) if (st->valid[i]) goldMax = maxMc(goldMax, st->temps_mc[i]);

    int32_t primeMax = kTempInvalidMc;
    for (uint32_t i = 11u; i <= 13u; ++i) if (st->valid[i]) primeMax = maxMc(primeMax, st->temps_mc[i]);

    int32_t gpuMax = kTempInvalidMc;
    for (uint32_t i = 22u; i <= 25u; ++i) if (st->valid[i]) gpuMax = maxMc(gpuMax, st->temps_mc[i]);

    int32_t nspMax = kTempInvalidMc;
    for (uint32_t i = 18u; i <= 21u; ++i) if (st->valid[i]) nspMax = maxMc(nspMax, st->temps_mc[i]);

    int32_t aossMax = kTempInvalidMc;
    if (st->valid[0])  aossMax = maxMc(aossMax, st->temps_mc[0]);
    if (st->valid[14]) aossMax = maxMc(aossMax, st->temps_mc[14]);
    if (st->valid[30]) aossMax = maxMc(aossMax, st->temps_mc[30]);

    int32_t ddrMc = st->valid[27] ? st->temps_mc[27] : kTempInvalidMc;

    /* Battery temperature from PeridotBattery (0.01 degC -> mC) */
    int32_t battMc = 0;
    if (&native_battery_stats && native_battery_stats[0] >= 4) {
        int32_t bcenti = native_battery_stats[4];
        if (bcenti > -2000 && bcenti < 10000) {
            battMc = bcenti * 10;
        }
    }

    uint32_t rawLvl = st->mit_enabled ? computeThermalLevel(st->cur_level, socMax, gpuMax, battMc) : 0u;
    uint32_t newLvl = st->cur_level;
    if (!st->mit_enabled) {
        st->up_streak = 0u;
        st->dn_streak = 0u;
        newLvl = 0u;
    } else if (rawLvl > st->cur_level) {
        st->dn_streak = 0u;
        st->up_streak++;
        /* L4 emergency trips immediately; L1..L3 require 2 consecutive 500ms samples (1.0s debounce) */
        if (rawLvl >= 4u || st->up_streak >= 2u) {
            newLvl = rawLvl;
            st->up_streak = 0u;
        }
    } else if (rawLvl < st->cur_level) {
        st->up_streak = 0u;
        st->dn_streak++;
        /* Step down after 4 consecutive 500ms samples (2.0s debounce) */
        if (st->dn_streak >= 4u) {
            newLvl = rawLvl;
            st->dn_streak = 0u;
        }
    } else {
        st->up_streak = 0u;
        st->dn_streak = 0u;
    }
    if (newLvl != st->cur_level) {
        st->cur_level = newLvl;
        st->snap.mit_transitions++;
    }

    const ThermalLevelPolicy &pol = kLevelPolicies[st->cur_level];
    PeridotThermalSnapshot &sn = st->snap;
    sn.soc_max_mc     = socMax;
    sn.silver_max_mc  = silverMax;
    sn.gold_max_mc    = goldMax;
    sn.prime_max_mc   = primeMax;
    sn.gpu_max_mc     = gpuMax;
    sn.ddr_mc         = ddrMc;
    sn.nsp_max_mc     = nspMax;
    sn.aoss_max_mc    = aossMax;
    sn.batt_mc        = battMc;
    sn.thermal_level  = st->cur_level;
    sn.thermal_enabled= st->mit_enabled;
    sn.sensors_online = online;
    sn.cpu_cap_khz[0] = pol.cpu_cap_khz[0];
    sn.cpu_cap_khz[1] = pol.cpu_cap_khz[1];
    sn.cpu_cap_khz[2] = pol.cpu_cap_khz[2];
    sn.l3_cap_khz     = pol.l3_cap_khz;
    /* Domain decoupling: throttle GPU OPP only when GPU itself is hot (>=85C) or L4 emergency (>=95C) */
    const bool gpuThrottle = (st->cur_level >= 4u) ||
                             (st->cur_level >= 3u && gpuMax != kTempInvalidMc && gpuMax >= 85000);
    sn.gpu_max_opp    = gpuThrottle ? pol.gpu_max_opp : 11u;
    sn.gpu_max_bw     = gpuThrottle ? pol.gpu_max_bw  :  6u;
    if (socMax != kTempInvalidMc && (sn.poll_count == 0u || socMax > sn.peak_soc_mc)) {
        sn.peak_soc_mc = socMax;
        sn.peak_sensor_idx = socMaxIdx;
    }
    if (st->cur_level > sn.max_level_seen) sn.max_level_seen = st->cur_level;
    sn.poll_count++;
    st->last_sample_ms = now;

    native_thermal_stats[1]  = static_cast<int32_t>(online);
    native_thermal_stats[2]  = socMax;
    native_thermal_stats[3]  = silverMax;
    native_thermal_stats[4]  = goldMax;
    native_thermal_stats[5]  = primeMax;
    native_thermal_stats[6]  = gpuMax;
    native_thermal_stats[7]  = ddrMc;
    native_thermal_stats[8]  = nspMax;
    native_thermal_stats[9]  = aossMax;
    native_thermal_stats[10] = battMc;
    native_thermal_stats[11] = static_cast<int32_t>(st->cur_level);
    native_thermal_stats[12] = static_cast<int32_t>(st->mit_enabled);
    native_thermal_stats[13] = static_cast<int32_t>(sn.poll_count);
    native_thermal_stats[14] = static_cast<int32_t>(sn.mit_transitions);
}

static inline void fmtTenths(char *dst, size_t cap, int32_t mc) {
    if (mc == kTempInvalidMc) {
        snprintf(dst, cap, "NA");
        return;
    }
    int32_t t = (mc >= 0) ? (mc + 50) / 100 : (mc - 50) / 100;
    int32_t whole = t / 10;
    int32_t frac  = (t < 0 ? -t : t) % 10;
    snprintf(dst, cap, "%d.%d", whole, frac);
}

} /* namespace */

class PeridotThermal : public IOService {
    OSDeclareDefaultStructors(PeridotThermal)
public:
    void publishProps(const PeridotThermalSnapshot &s) {
        auto setI32 = [this](const char *k, int32_t v) {
            if (OSNumber *n = OSNumber::withNumber(static_cast<uint32_t>(v), 32)) {
                setProperty(k, n);
                n->release();
            }
        };
        setI32("soc-max-temp-mc", s.soc_max_mc);
        setI32("cpu-silver-temp-mc", s.silver_max_mc);
        setI32("cpu-gold-temp-mc", s.gold_max_mc);
        setI32("cpu-prime-temp-mc", s.prime_max_mc);
        setI32("gpu-temp-mc", s.gpu_max_mc);
        setI32("ddr-temp-mc", s.ddr_mc);
        setI32("nsp-temp-mc", s.nsp_max_mc);
        setI32("aoss-temp-mc", s.aoss_max_mc);
        setI32("batt-temp-mc", s.batt_mc);
        setI32("thermal-level", static_cast<int32_t>(s.thermal_level));
        setI32("tsens-sensors-online", static_cast<int32_t>(s.sensors_online));
        setI32("tsens0-hw-ver", static_cast<int32_t>(s.ctrl_hw_ver[0]));
        setI32("tsens1-hw-ver", static_cast<int32_t>(s.ctrl_hw_ver[1]));
        setI32("tsens2-hw-ver", static_cast<int32_t>(s.ctrl_hw_ver[2]));
    }
};

OSDefineMetaClassAndStructors(PeridotThermal, IOService)

static PeridotThermal *gThSvc = nullptr;


extern "C" void peridot_thermal_start(void) {
    if (__atomic_exchange_n(&gThInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    gThLock = IOSimpleLockAlloc();
    if (!gThLock) return;

    void *raw = IOMalloc(sizeof(PeridotThermalState));
    if (!raw) return;
    bzero(raw, sizeof(PeridotThermalState));
    PeridotThermalState *st = static_cast<PeridotThermalState *>(raw);

    uint32_t mitArg = 1u;
    if (PE_parse_boot_argn("peridot-thermal", &mitArg, sizeof(mitArg))) {
        st->mit_enabled = mitArg ? 1u : 0u;
    } else {
        st->mit_enabled = 1u;
    }
    for (uint32_t i = 0u; i < PERIDOT_TSENS_TOTAL_COUNT; ++i) {
        st->temps_mc[i] = kTempInvalidMc;
    }

    uint32_t readyCtrls = 0u;
    for (uint32_t c = 0u; c < PERIDOT_TSENS_CTRL_COUNT; ++c) {
        TsensMmio &cm = st->ctrl[c];
        if (!mapMmioPage(kCtrls[c].tm_phys, &cm.tm_map, &cm.tm) ||
            !mapMmioPage(kCtrls[c].srot_phys, &cm.srot_map, &cm.srot)) {
            continue;
        }
        cm.hw_ver = thRd32(cm.srot, kSrotOffHwVer);
        cm.ctrl   = thRd32(cm.srot, kSrotOffCtrl);
        uint32_t major = (cm.hw_ver >> 28) & 0xFu;
        uint32_t trdy  = thRd32(cm.tm, kTmOffTrdy) & 1u;
        uint32_t enBit = cm.ctrl & 1u;
        uint32_t sMask = (cm.ctrl >> 3) & ((1u << kCtrls[c].num_sensors) - 1u);
        /* If SROT_CTRL is read-restricted (0) but TM_TRDY=1 & HW_VER major==2, allow scanning all sensors */
        if (enBit == 0u && trdy == 1u && major == 2u) {
            sMask = (1u << kCtrls[c].num_sensors) - 1u;
            enBit = 1u;
        }
        cm.en_mask = sMask;
        st->snap.ctrl_hw_ver[c]  = cm.hw_ver;
        st->snap.ctrl_en_mask[c] = cm.en_mask;
        if (major == 2u && enBit != 0u && sMask != 0u) {
            cm.ok = true;
            ++readyCtrls;
        }
    }

    native_thermal_stats[0]  = static_cast<int32_t>(readyCtrls);
    native_thermal_stats[15] = static_cast<int32_t>(st->snap.ctrl_hw_ver[0]);

    uint64_t now = thNowMs();
    sampleLocked(st, now);
    __atomic_store_n(&gTh, st, __ATOMIC_RELEASE);

    /* Publish PeridotThermal IOService into IOKit registry for system & diagnostic visibility */
    PeridotThermal *svc = new PeridotThermal;
    if (svc && svc->init() && svc->attach(IOService::getPlatform())) {
        svc->setName("PeridotThermal");
        svc->setProperty("compatible", "qcom,tsens-v2");
        svc->setProperty("soc", "SM8635");
        svc->publishProps(st->snap);
        svc->registerService();
        __atomic_store_n(&gThSvc, svc, __ATOMIC_RELEASE);
        svc->release();
    } else if (svc) {
        svc->release();
    }

    char sSoc[16], sGpu[16], sDdr[16];
    fmtTenths(sSoc, sizeof(sSoc), st->snap.soc_max_mc);
    fmtTenths(sGpu, sizeof(sGpu), st->snap.gpu_max_mc);
    fmtTenths(sDdr, sizeof(sDdr), st->snap.ddr_mc);
    IOLog("PeridotThermal: f296 TSENS v2 ready ctrls=%u/3 sensors=%u/35 ver=0x%x/0x%x/0x%x soc=%sC gpu=%sC ddr=%sC mit=%u\n",
          readyCtrls, st->snap.sensors_online,
          st->snap.ctrl_hw_ver[0], st->snap.ctrl_hw_ver[1], st->snap.ctrl_hw_ver[2],
          sSoc, sGpu, sDdr, st->mit_enabled);
}

extern "C" void peridot_thermal_sample(void) {
    PeridotThermalState *st = __atomic_load_n(&gTh, __ATOMIC_ACQUIRE);
    if (!st || !gThLock) return;
    const uint64_t now = thNowMs();
    bool needPublish = false;
    PeridotThermalSnapshot pubSnap{};

    IOSimpleLockLock(gThLock);
    /* PERIDOT_F305_THERMAL_STANDBY_2S: relax TSENS poll to 2000ms in screen-off L0 */
    const bool dispOff = (&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
    const uint64_t sampleIntMs = (dispOff && st->cur_level == 0u) ? 2000ULL : 500ULL;
    if (now >= st->last_sample_ms + sampleIntMs || st->snap.poll_count == 0u) {
        sampleLocked(st, now);
        if (now >= st->last_publish_ms + 2000ULL) {
            st->last_publish_ms = now;
            pubSnap = st->snap;
            needPublish = true;
        }
    }
    IOSimpleLockUnlock(gThLock);

    if (needPublish) {
        PeridotThermal *svc = __atomic_load_n(&gThSvc, __ATOMIC_ACQUIRE);
        if (svc) svc->publishProps(pubSnap);
    }
}

extern "C" int peridot_thermal_get_snapshot(PeridotThermalSnapshot *out) {
    if (!out) return 0;
    PeridotThermalState *st = __atomic_load_n(&gTh, __ATOMIC_ACQUIRE);
    if (!st || !gThLock) return 0;
    IOSimpleLockLock(gThLock);
    *out = st->snap;
    IOSimpleLockUnlock(gThLock);
    return (native_thermal_stats[0] > 0) ? 1 : 0;
}

extern "C" uint32_t peridot_thermal_get_level(void) {
    PeridotThermalState *st = __atomic_load_n(&gTh, __ATOMIC_ACQUIRE);
    if (!st) return 0u;
    return static_cast<uint32_t>(native_thermal_stats[11]);
}

extern "C" uint32_t peridot_thermal_toggle_mitigation(void) {
    PeridotThermalState *st = __atomic_load_n(&gTh, __ATOMIC_ACQUIRE);
    if (!st || !gThLock) return 0u;
    IOSimpleLockLock(gThLock);
    st->mit_enabled = st->mit_enabled ? 0u : 1u;
    sampleLocked(st, thNowMs());
    uint32_t en = st->mit_enabled;
    IOSimpleLockUnlock(gThLock);
    return en;
}

extern "C" uint32_t peridot_thermal_status_text(char *buf, uint32_t cap) {
    if (!buf || cap < 64u) return 0u;
    PeridotThermalSnapshot s{};
    if (!peridot_thermal_get_snapshot(&s)) {
        int n = snprintf(buf, cap, "TSENS: not ready");
        return (n > 0) ? static_cast<uint32_t>(n) : 0u;
    }
    char tSoc[12], tA520[12], tA720[12], tX4[12], tGpu[12], tDdr[12], tNsp[12], tAoss[12], tBat[12];
    fmtTenths(tSoc,  sizeof(tSoc),  s.soc_max_mc);
    fmtTenths(tA520, sizeof(tA520), s.silver_max_mc);
    fmtTenths(tA720, sizeof(tA720), s.gold_max_mc);
    fmtTenths(tX4,   sizeof(tX4),   s.prime_max_mc);
    fmtTenths(tGpu,  sizeof(tGpu),  s.gpu_max_mc);
    fmtTenths(tDdr,  sizeof(tDdr),  s.ddr_mc);
    fmtTenths(tNsp,  sizeof(tNsp),  s.nsp_max_mc);
    fmtTenths(tAoss, sizeof(tAoss), s.aoss_max_mc);
    fmtTenths(tBat,  sizeof(tBat),  s.batt_mc);

    char tPeak[12];
    fmtTenths(tPeak, sizeof(tPeak), s.poll_count ? s.peak_soc_mc : kTempInvalidMc);
    const char *peakNm = (s.peak_sensor_idx < PERIDOT_TSENS_TOTAL_COUNT) ? kSensorNames[s.peak_sensor_idx] : "?";
    int n = snprintf(buf, cap,
                     "TSENS: on=%u/35 L%u(mit=%u,chg=%u,maxL=%u,pk=%sC@%s) soc=%sC A520=%sC A720=%sC X4=%sC GPU=%sC DDR=%sC NSP=%sC AOSS=%sC BAT=%sC cap=(%u/%u/%u,L3=%u,gpu=%u/%u)",
                     s.sensors_online, s.thermal_level, s.thermal_enabled, s.mit_transitions,
                     s.max_level_seen, tPeak, peakNm,
                     tSoc, tA520, tA720, tX4, tGpu, tDdr, tNsp, tAoss, tBat,
                     s.cpu_cap_khz[0] / 1000u, s.cpu_cap_khz[1] / 1000u, s.cpu_cap_khz[2] / 1000u,
                     s.l3_cap_khz / 1000u, s.gpu_max_opp, s.gpu_max_bw);
    return (n > 0) ? (static_cast<uint32_t>(n) < cap ? static_cast<uint32_t>(n) : (cap - 1u)) : 0u;
}

extern "C" uint32_t peridot_thermal_dump_all_sensors(char *buf, uint32_t cap) {
    if (!buf || cap < 128u) return 0u;
    PeridotThermalState *st = __atomic_load_n(&gTh, __ATOMIC_ACQUIRE);
    if (!st || !gThLock) return 0u;

    int32_t temps[PERIDOT_TSENS_TOTAL_COUNT];
    uint8_t val[PERIDOT_TSENS_TOTAL_COUNT];
    uint32_t ver[3], mask[3];
    IOSimpleLockLock(gThLock);
    memcpy(temps, st->temps_mc, sizeof(temps));
    memcpy(val, st->valid, sizeof(val));
    memcpy(ver, st->snap.ctrl_hw_ver, sizeof(ver));
    memcpy(mask, st->snap.ctrl_en_mask, sizeof(mask));
    IOSimpleLockUnlock(gThLock);

    uint32_t pos = 0u;
    int n = snprintf(buf + pos, cap - pos,
                     "TSENS_HW: t0=0x%x(m=0x%x) t1=0x%x(m=0x%x) t2=0x%x(m=0x%x)\r\n",
                     ver[0], mask[0], ver[1], mask[1], ver[2], mask[2]);
    if (n > 0) pos += static_cast<uint32_t>(n);

    for (uint32_t i = 0u; i < PERIDOT_TSENS_TOTAL_COUNT && pos + 32u < cap; ++i) {
        char tv[12];
        fmtTenths(tv, sizeof(tv), val[i] ? temps[i] : kTempInvalidMc);
        n = snprintf(buf + pos, cap - pos, "%s%s=%sC%s",
                     (i % 5u == 0u) ? "  " : " ",
                     kSensorNames[i], tv,
                     (i % 5u == 4u || i + 1u == PERIDOT_TSENS_TOTAL_COUNT) ? "\r\n" : "");
        if (n > 0) pos += static_cast<uint32_t>(n);
    }
    return pos < cap ? pos : (cap - 1u);
}
