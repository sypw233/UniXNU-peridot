/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PeridotCameraProbe.cpp - SM8635 (cliffs / peridot) Camera Phase 1 hardware probe.
 *
 * Verifies exact cliffs RPMh rails, GCC/CAMCC clocks, titan_top_gdsc, TLMM pinmux,
 * CCI0/CCI1 v2 masters, QUPv3_1 SE0 GENI I2C, and all 3 physical sensor chip IDs:
 *   - Rear Wide IMX882  (CCI0 M0, 7-bit 0x10, reg 0x0016 -> 0x8202, MCLK0=GPIO64, RST=GPIO15, AVDD=GPIO123)
 *   - Rear Ultra IMX355 (CCI1 M0, 7-bit 0x1A, reg 0x0016 -> 0x0355, MCLK2=GPIO66, RST=GPIO12, DVDD=GPIO124)
 *   - Front OV20B40     (QUP1 SE0, 7-bit 0x10, reg 0x300B -> 0x2042, MCLK4=GPIO68, RST=GPIO3)
 *
 * Every MMIO/clock/pinmux offset is extracted verbatim from this device's live DTB and
 * vendor_boot_b modules (camcc-cliffs.ko, gcc-cliffs.ko, pinctrl-cliffs.ko) and sensormodules.
 * Strict invariant: __DATA,__data == 0 bytes (all mutable globals zero-initialized in __BSS).
 * NEVER disables NEVER_OFF shared rails (mmcx.lvl, mx.lvl, mxc.lvl, ldob2, ldob4).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "qcom/QcomRpmh.h"
#include "PeridotQcomBus.h"
#include "QcomCamCci.h"

/* Zero-initialized telemetry array strictly in __BSS:
 * [0]  stage (0=idle,1=bus,2=rails,3=clks,4=cci,5=geni,6=done; 0xE0+step on err)
 * [1]  cci0_hw_ver       [2]  cci1_hw_ver       [3]  geni_fw_rev
 * [4]  wide_ok           [5]  wide_id           [6]  wide_err
 * [7]  ultra_ok          [8]  ultra_id          [9]  ultra_err
 * [10] front_ok          [11] front_id          [12] front_err
 * [13] rpmh_ok_mask      [14] rpmh_found_mask   [15] titan_gdscr
 * [16] cci0_cbcr         [17] cci1_cbcr         [18] mclk_ok_mask
 * [19] geni_s0_halt      [20] ctl68_before      [21] probes_run
 * [22] camcc_fast_ahb    [23] last_err
 */
volatile uint32_t native_cam_stats[24] = {};
}

namespace {

/* ---- Physical bases (verified from peridot-live.dtb) ---- */
constexpr uint64_t kCmdDbBase    = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize    = 0x00020000u;
constexpr uint64_t kGccBase      = 0x00100000ULL;
constexpr uint32_t kGccSize      = 0x00060000u;
constexpr uint64_t kCamccBase    = 0x0ade0000ULL;
constexpr uint32_t kCamccSize    = 0x00020000u;
constexpr uint64_t kTlmmBase     = 0x0f100000ULL;
constexpr uint64_t kCci0Base     = 0x0ac15000ULL;
constexpr uint64_t kCci1Base     = 0x0ac16000ULL;
constexpr uint32_t kCciSize      = 0x00001000u;
constexpr uint64_t kQup1Se0Base  = 0x00880000ULL;
constexpr uint32_t kQup1Se0Size  = 0x00004000u;

/* ---- GCC offsets (verified verbatim from gcc-cliffs.ko) ---- */
constexpr uint32_t kGccCamBcr        = 0x26000u;
constexpr uint32_t kGccCamNrtAhb     = 0x26008u;
constexpr uint32_t kGccCamRtAhb      = 0x2600cu;
constexpr uint32_t kGccCamHfAxi      = 0x26010u;
constexpr uint32_t kGccCamSfAxi      = 0x2601cu;
constexpr uint32_t kGccVoteWrap1     = 0x52010u;
/* core(0x1)|s_ahb(0x2)|m_ahb(0x4)|core_2x(0x8)|s0_clk(0x10) */
constexpr uint32_t kGccWrap1Se0Mask  = 0x0000001Fu;
constexpr uint32_t kGccWrap1Se0Halt  = 0x1e004u;
constexpr uint32_t kGccWrap1Se0Cmd   = 0x1e010u;
constexpr uint32_t kGccWrap1Se0Cfg   = 0x1e014u;

/* ---- CAM_CC offsets (verified verbatim from camcc-cliffs.ko + peridot-live.dtb) ---- */
constexpr uint32_t kCamccFastAhbRcgr     = 0x10018u;
constexpr uint32_t kCamccSlowAhbRcgr     = 0x10034u;
constexpr uint32_t kCamccCci0Rcgr        = 0x131ccu;
constexpr uint32_t kCamccCci0Cbcr        = 0x131e4u;
constexpr uint32_t kCamccCci1Rcgr        = 0x131e8u;
constexpr uint32_t kCamccCci1Cbcr        = 0x13200u;
constexpr uint32_t kCamccCpasAhbCbcr     = 0x13220u;
constexpr uint32_t kCamccCpasFastAhbCbcr = 0x1322cu;
constexpr uint32_t kCamccTitanTopGdscr   = 0x132bcu;
constexpr uint32_t kCamccTitanTopCfg     = 0x132c0u;
constexpr uint32_t kCamccCoreAhbCbcr     = 0x132d0u;
constexpr uint32_t kCamccXoRcgr          = 0x132d4u;
constexpr uint32_t kCamccXoCbcr          = 0x132ecu;
constexpr uint32_t kCamccSleepRcgr       = 0x132f0u;
constexpr uint32_t kCamccSleepCbcr       = 0x13308u;
constexpr uint32_t kCamccTitanShiftCbcr  = 0x1330cu;
constexpr uint32_t kCamccDrvAhbCbcr      = 0x13314u;
constexpr uint32_t kCamccDrvXoCbcr       = 0x13318u;
constexpr uint32_t kCamccCamnocDcdXoCbcr = 0x13290u;
constexpr uint32_t kCamccCamnocXoCbcr    = 0x13294u;
constexpr uint32_t kCamccMclk0Rcgr       = 0x15000u;
constexpr uint32_t kCamccMclk0Cbcr       = 0x15018u;
constexpr uint32_t kCamccMclk2Rcgr       = 0x15038u;
constexpr uint32_t kCamccMclk2Cbcr       = 0x15050u;
constexpr uint32_t kCamccMclk4Rcgr       = 0x15070u;
constexpr uint32_t kCamccMclk4Cbcr       = 0x15088u;

/* ---- TLMM GPIOs (verified from peridot-live.dtb + pinctrl-cliffs.ko, all mux func=1) ---- */
constexpr uint32_t kGpioQup1Se0Sda   = 0u;
constexpr uint32_t kGpioQup1Se0Scl   = 1u;
constexpr uint32_t kGpioRstFront     = 3u;
constexpr uint32_t kGpioRstUltra     = 12u;
constexpr uint32_t kGpioRstWide      = 15u;
constexpr uint32_t kGpioMclk0        = 64u;
constexpr uint32_t kGpioMclk2        = 66u;
constexpr uint32_t kGpioMclk4        = 68u;
constexpr uint32_t kGpioCci0Sda0     = 70u;
constexpr uint32_t kGpioCci0Scl0     = 71u;
constexpr uint32_t kGpioCci1Sda2     = 74u;
constexpr uint32_t kGpioCci1Scl2     = 75u;
constexpr uint32_t kGpioWideAvddEn   = 123u;
constexpr uint32_t kGpioUltraDvddEn  = 124u;

/* ---- GENI I2C offsets (same SM8635 controller as PeridotHaptics.cpp) ---- */
constexpr uint32_t kGeniClkCfg       = 0x048u;
constexpr uint32_t kGeniIfDisable    = 0x064u;
constexpr uint32_t kGeniFwRev        = 0x068u;
constexpr uint32_t kGeniByteGran     = 0x254u;
constexpr uint32_t kGeniDmaMode      = 0x258u;
constexpr uint32_t kGeniTxPack0      = 0x260u;
constexpr uint32_t kGeniTxPack1      = 0x264u;
constexpr uint32_t kGeniTxLen        = 0x26cu;
constexpr uint32_t kGeniRxLen        = 0x270u;
constexpr uint32_t kGeniSclCounters  = 0x278u;
constexpr uint32_t kGeniRxPack0      = 0x284u;
constexpr uint32_t kGeniRxPack1      = 0x288u;
constexpr uint32_t kGeniMCmd0        = 0x600u;
constexpr uint32_t kGeniMCmdCtrl     = 0x604u;
constexpr uint32_t kGeniMIrqStatus   = 0x610u;
constexpr uint32_t kGeniMIrqEn       = 0x614u;
constexpr uint32_t kGeniMIrqClear    = 0x618u;
constexpr uint32_t kGeniTxFifo       = 0x700u;
constexpr uint32_t kGeniRxFifo       = 0x780u;
constexpr uint32_t kGeniRxFifoStatus = 0x804u;
constexpr uint32_t kGeniTxWatermark  = 0x80cu;
constexpr uint32_t kGeniSeIrqEn      = 0xe1cu;

constexpr uint32_t kGeniMIrqCmdDone  = (1u << 0);
constexpr uint32_t kGeniMIrqErrors   = (0x0Eu) | (0x3Fu << 9);
constexpr uint32_t kGeniMIrqTxWm     = (1u << 30);
constexpr uint32_t kGeniStopStretch  = (1u << 2);

/* ---- Verified sensor IDs (from peridot sensormodule bins) ---- */
constexpr uint8_t  kWideAddr7        = 0x10u;
constexpr uint16_t kWideIdReg        = 0x0016u;
constexpr uint16_t kWideIdExpect     = 0x8202u;

constexpr uint8_t  kUltraAddr7       = 0x1Au;
constexpr uint16_t kUltraIdReg       = 0x0016u;
constexpr uint16_t kUltraIdExpect    = 0x0355u;

constexpr uint8_t  kFrontAddr7       = 0x10u;
constexpr uint16_t kFrontIdReg       = 0x300Bu;
constexpr uint16_t kFrontIdExpect    = 0x2042u;

struct CamMmioCtx {
    volatile uint8_t *cci0;
    volatile uint8_t *cci1;
};

volatile uint8_t *gGeniSe = nullptr;
bool gStarted = false;

inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}
inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t cciRd32(void *ctx, uint32_t region, uint32_t off) {
    auto *c = static_cast<CamMmioCtx *>(ctx);
    volatile uint8_t *b = (region == QCOM_CAM_REG_CCI1) ? c->cci1 : c->cci0;
    return b ? rd32(b, off) : 0u;
}
void cciWr32(void *ctx, uint32_t region, uint32_t off, uint32_t val) {
    auto *c = static_cast<CamMmioCtx *>(ctx);
    volatile uint8_t *b = (region == QCOM_CAM_REG_CCI1) ? c->cci1 : c->cci0;
    if (b) wr32(b, off, val);
}
void cciUdelay(void *, uint32_t us) { IODelay(us); }
void cciMsleep(void *, uint32_t ms) { IOSleep(ms); }

IOMemoryMap *mapRange(uint64_t pa, uint32_t sz, volatile uint8_t **outVa) {
    IODeviceMemory *md = IODeviceMemory::withRange(pa, sz);
    if (!md) return nullptr;
    IOMemoryMap *mm = md->map(kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!mm) return nullptr;
    *outVa = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
    return mm;
}

uint32_t tlmmReadCtl(uint32_t gpio) {
    volatile uint8_t *p = nullptr;
    IOMemoryMap *mm = mapRange(kTlmmBase + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000u, &p);
    if (!mm) return 0u;
    uint32_t v = rd32(p, 0u);
    mm->release();
    return v;
}

bool tlmmCfg(uint32_t gpio, uint32_t ctl, bool keepEgpio, bool setOut, uint32_t outVal) {
    volatile uint8_t *p = nullptr;
    IOMemoryMap *mm = mapRange(kTlmmBase + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000u, &p);
    if (!mm) return false;
    uint32_t v = ctl;
    if (keepEgpio) v |= (rd32(p, 0u) & (1u << 12));
    if (setOut) {
        wr32(p, 4u, outVal ? 2u : 0u);
        wr32(p, 0u, v);
        wr32(p, 4u, outVal ? 2u : 0u);
    } else {
        wr32(p, 0u, v);
    }
    mm->release();
    return true;
}

void rcgrSetXo(volatile uint8_t *camcc, uint32_t rcgr, bool hasMnd) {
    wr32(camcc, rcgr + 4u, 0u); // CFG_RCGR: src=0 (bi_tcxo 19.2MHz), hid=1 (div1), mode=0 (bypass)
    if (hasMnd) {
        wr32(camcc, rcgr + 8u, 0u);
        wr32(camcc, rcgr + 12u, 0u);
        wr32(camcc, rcgr + 16u, 0u);
    }
    wr32(camcc, rcgr, rd32(camcc, rcgr) | 1u);
    for (int i = 0; i < 2000 && (rd32(camcc, rcgr) & 1u); ++i) IODelay(2);
}

bool cbcrEnable(volatile uint8_t *base, uint32_t cbcr) {
    wr32(base, cbcr, rd32(base, cbcr) | 1u);
    for (int i = 0; i < 2000; ++i) {
        if ((rd32(base, cbcr) & (1u << 31)) == 0u) return true;
        IODelay(2);
    }
    return false;
}

void cbcrDisable(volatile uint8_t *base, uint32_t cbcr) {
    wr32(base, cbcr, rd32(base, cbcr) & ~1u);
}

bool gdscEnableTitan(volatile uint8_t *camcc, uint32_t gdscr, uint32_t *outGcfg) {
    /* Matches FuxiCamera QcomCamHw.c:1331-1346 for qcom,support-cfg-gdscr:
     * PWR_ON may report on GDSCR bit 31 OR CFG_GDSCR (+4) bit 16 (GDSC_POWER_UP_COMPLETE). */
    uint32_t gd = rd32(camcc, gdscr);
    uint32_t gcfg = rd32(camcc, gdscr + 4u);
    if ((gd & (1u << 31)) || (gcfg & (1u << 16))) {
        if (outGcfg) *outGcfg = gcfg;
        return true;
    }
    const uint32_t waitMask = (0xFu << 20) | (0xFu << 16) | (0xFu << 12);
    gd = (gd & ~(0x6u | waitMask)) | (2u << 20) | (2u << 16) | (0xFu << 12);
    wr32(camcc, gdscr, gd & ~1u);
    for (int i = 0; i < 20000; ++i) {
        gd = rd32(camcc, gdscr);
        gcfg = rd32(camcc, gdscr + 4u);
        if ((gd & (1u << 31)) || (gcfg & (1u << 16))) break;
        IODelay(2);
    }
    IODelay(5);
    wr32(camcc, gdscr, rd32(camcc, gdscr) | (1u << 11));
    gd = rd32(camcc, gdscr);
    gcfg = rd32(camcc, gdscr + 4u);
    if (outGcfg) *outGcfg = gcfg;
    return ((gd & (1u << 31)) != 0u) || ((gcfg & (1u << 16)) != 0u);
}

struct CamRailDef {
    const char *name;
    uint32_t mv;
    bool hasMode;
    bool neverOff;
};

static const CamRailDef kVrmRails[] = {
    { "ldob2",  880u, true,  true  }, // bit 3 - shared PHY NEVER_OFF
    { "ldob4", 1200u, true,  true  }, // bit 4 - shared PHY NEVER_OFF
    { "ldon1", 1104u, true,  false }, // bit 5 - wide VDIG
    { "ldon2", 1200u, true,  false }, // bit 6 - front VDIG
    { "ldon3", 2800u, false, false }, // bit 7 - wide VAF
    { "ldon4", 1800u, false, false }, // bit 8 - wide+ultra VIO
    { "ldon5", 1800u, false, false }, // bit 9 - front VIO
    { "ldon6", 2800u, false, false }, // bit 10 - front VANA
    { "ldon7", 2800u, false, false }, // bit 11 - ultra VANA
};

constexpr unsigned kNumVrm = sizeof(kVrmRails) / sizeof(kVrmRails[0]);

bool setVrmRails(uint32_t addrs[kNumVrm], bool enable, uint32_t *okMask) {
    bool allOk = true;
    for (unsigned i = 0; i < kNumVrm; ++i) {
        if (!addrs[i]) continue;
        if (!enable && kVrmRails[i].neverOff) continue;
        uint32_t a[3];
        uint32_t v[3];
        unsigned n = 0;
        if (enable) {
            a[n] = addrs[i] + 0x0u; v[n] = kVrmRails[i].mv; n++;
            if (kVrmRails[i].hasMode) {
                a[n] = addrs[i] + 0x8u; v[n] = 7u; n++; // HPM/NPM
            }
            a[n] = addrs[i] + 0x4u; v[n] = 1u; n++;
        } else {
            a[n] = addrs[i] + 0x4u; v[n] = 0u; n++;
        }
        int rc = peridot_qcom_rpmh_send(a, v, n);
        if (rc == 0) {
            if (okMask) *okMask |= (1u << (3u + i));
        } else {
            allOk = false;
        }
    }
    return allOk;
}

void geniRecover(volatile uint8_t *se) {
    wr32(se, kGeniTxWatermark, 0u);
    for (int j = 0; j < 100; ++j) {
        uint32_t st = rd32(se, kGeniMIrqStatus);
        if (st) wr32(se, kGeniMIrqClear, st);
        if (st & kGeniMIrqCmdDone) break;
        IODelay(5);
    }
    if (rd32(se, 0x40u) & 1u) {
        wr32(se, kGeniMCmdCtrl, 1u << 2);
        for (int j = 0; j < 200; ++j) {
            uint32_t st = rd32(se, kGeniMIrqStatus);
            if (st) wr32(se, kGeniMIrqClear, st);
            if ((rd32(se, 0x40u) & 1u) == 0u) break;
            IODelay(5);
        }
        if (rd32(se, 0x40u) & 1u) {
            wr32(se, kGeniMCmdCtrl, 1u << 1);
            IODelay(200);
        }
    }
    for (int j = 0; j < 8; ++j) {
        if ((rd32(se, kGeniRxFifoStatus) & 0x1FFFFFFu) == 0u) break;
        (void)rd32(se, kGeniRxFifo);
    }
    wr32(se, kGeniMIrqClear, 0xFFFFFFFFu);
}

uint32_t geniWaitDone(volatile uint8_t *se, uint32_t txWord, bool sendTx) {
    bool sent = !sendTx;
    for (int i = 0; i < 4000; ++i) {
        uint32_t st = rd32(se, kGeniMIrqStatus);
        if (st) wr32(se, kGeniMIrqClear, st);
        if (st & kGeniMIrqErrors) {
            geniRecover(se);
            return st;
        }
        if (!sent && (st & kGeniMIrqTxWm)) {
            wr32(se, kGeniTxFifo, txWord);
            wr32(se, kGeniTxWatermark, 0u);
            sent = true;
        }
        if (st & kGeniMIrqCmdDone) {
            return sent ? 0u : 0xDEAD0001u;
        }
        IODelay(5);
    }
    geniRecover(se);
    return 0xDEAD0002u;
}

uint32_t geniReadReg16(uint8_t addr7, uint16_t reg, uint16_t *outVal) {
    if (!gGeniSe || !outVal) return 0xDEAD0003u;
    wr32(gGeniSe, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(gGeniSe, kGeniTxLen, 2u);
    wr32(gGeniSe, kGeniMCmd0, (1u << 27) | (static_cast<uint32_t>(addr7) << 9) | kGeniStopStretch);
    wr32(gGeniSe, kGeniTxWatermark, 1u);
    uint32_t txWord = static_cast<uint32_t>(reg >> 8) | (static_cast<uint32_t>(reg & 0xFFu) << 8);
    uint32_t err = geniWaitDone(gGeniSe, txWord, true);
    if (err) return err;

    wr32(gGeniSe, kGeniRxLen, 2u);
    wr32(gGeniSe, kGeniMCmd0, (2u << 27) | (static_cast<uint32_t>(addr7) << 9));
    err = geniWaitDone(gGeniSe, 0u, false);
    if (err) return err;

    if ((rd32(gGeniSe, kGeniRxFifoStatus) & 0x1FFFFFFu) == 0u) return 0xDEAD0004u;
    uint32_t w = rd32(gGeniSe, kGeniRxFifo);
    uint8_t b0 = static_cast<uint8_t>(w & 0xFFu);
    uint8_t b1 = static_cast<uint8_t>((w >> 8) & 0xFFu);
    *outVal = static_cast<uint16_t>((static_cast<uint16_t>(b0) << 8) | b1);
    return 0u;
}

uint32_t bbI2cReadReg16(uint32_t gpioSda, uint32_t gpioScl, uint8_t addr7, uint16_t reg, uint16_t *outVal) {
    volatile uint8_t *sda = nullptr;
    volatile uint8_t *scl = nullptr;
    IOMemoryMap *sdaMm = mapRange(kTlmmBase + static_cast<uint64_t>(gpioSda) * 0x1000ULL, 0x1000u, &sda);
    IOMemoryMap *sclMm = mapRange(kTlmmBase + static_cast<uint64_t>(gpioScl) * 0x1000ULL, 0x1000u, &scl);
    if (!sdaMm || !sclMm || !sda || !scl) {
        if (sdaMm) sdaMm->release();
        if (sclMm) sclMm->release();
        return 0xDEAD0200u;
    }
    const uint32_t origSda = rd32(sda, 0u);
    const uint32_t origScl = rd32(scl, 0u);
    /* Open-drain bit-bang on TLMM func=0 with 4mA drive + pull-up: OE=0 releases HIGH, OE=1 with OUT=0 pulls LOW. */
    constexpr uint32_t kRel = (1u << 6) | (1u << 2) | 3u;
    constexpr uint32_t kLow = (1u << 9) | (1u << 6) | (1u << 2) | 3u;
    auto sdaHi = [&]() { wr32(sda, 0u, kRel); };
    auto sdaLo = [&]() { wr32(sda, 4u, 0u); wr32(sda, 0u, kLow); };
    auto sclHi = [&]() {
        wr32(scl, 0u, kRel);
        for (int i = 0; i < 200 && !(rd32(scl, 4u) & 1u); ++i) IODelay(2);
    };
    auto sclLo = [&]() { wr32(scl, 4u, 0u); wr32(scl, 0u, kLow); };
    auto sdaRd = [&]() -> uint32_t { return rd32(sda, 4u) & 1u; };
    auto start = [&]() { sdaHi(); sclHi(); IODelay(5); sdaLo(); IODelay(5); sclLo(); IODelay(5); };
    auto stop  = [&]() { sdaLo(); IODelay(5); sclHi(); IODelay(5); sdaHi(); IODelay(5); };
    auto wrByte = [&](uint8_t b) -> bool {
        for (int i = 7; i >= 0; --i) {
            if ((b >> i) & 1u) sdaHi(); else sdaLo();
            IODelay(5); sclHi(); IODelay(5); sclLo(); IODelay(5);
        }
        sdaHi(); IODelay(5); sclHi(); IODelay(5);
        bool ack = (sdaRd() == 0u);
        sclLo(); IODelay(5);
        return ack;
    };
    auto rdByte = [&](bool sendAck) -> uint8_t {
        uint8_t b = 0u;
        sdaHi();
        for (int i = 7; i >= 0; --i) {
            IODelay(5); sclHi(); IODelay(5);
            if (sdaRd()) b |= static_cast<uint8_t>(1u << i);
            sclLo();
        }
        if (sendAck) sdaLo(); else sdaHi();
        IODelay(5); sclHi(); IODelay(5); sclLo(); sdaHi(); IODelay(5);
        return b;
    };

    /* Bus clear (up to 9 clocks) in case lines were left mid-byte */
    sdaHi();
    for (int i = 0; i < 9 && !sdaRd(); ++i) {
        sclLo(); IODelay(5); sclHi(); IODelay(5);
    }
    uint32_t err = 0u;
    start();
    if (!wrByte(static_cast<uint8_t>(addr7 << 1)))      err = 0xDEAD0201u;
    else if (!wrByte(static_cast<uint8_t>(reg >> 8)))   err = 0xDEAD0202u;
    else if (!wrByte(static_cast<uint8_t>(reg & 0xFF))) err = 0xDEAD0203u;
    else {
        stop();
        start();
        if (!wrByte(static_cast<uint8_t>((addr7 << 1) | 1u))) err = 0xDEAD0204u;
        else {
            uint8_t hi = rdByte(true);
            uint8_t lo = rdByte(false);
            *outVal = static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
        }
    }
    stop();
    wr32(sda, 0u, origSda);
    wr32(scl, 0u, origScl);
    sdaMm->release();
    sclMm->release();
    return err;
}

void camProbeThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "peridot-cam");
    native_cam_stats[21] = 1u;

    /* Wait for shared platform bus (RSC/cmd-db) and WPSS startup so boot isn't contended. */
    IOSleep(2500);
    for (int i = 0; i < 40 && !peridot_qcom_bus_ensure(); ++i) IOSleep(250);
    if (!peridot_qcom_bus_ensure()) {
        native_cam_stats[0] = 0xE1u;
        thread_terminate(current_thread());
        return;
    }
    if (&peridot_qcom_wait_wpss_done) peridot_qcom_wait_wpss_done(5000u);
    native_cam_stats[0] = 1u;

    /* 1. Read cmd-db once and resolve ARC + VRM camera rails */
    uint32_t vrmAddrs[kNumVrm] = {};
    uint32_t foundMask = 0u;
    uint32_t okMask = 0u;
    uint32_t arcAddr[3] = {};
    uint32_t arcVal[3] = {};
    unsigned arcCnt = 0u;

    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    volatile uint8_t *dbVa = nullptr;
    IOMemoryMap *dbMm = mapRange(kCmdDbBase, kCmdDbSize, &dbVa);
    if (db && dbMm && dbVa) {
        for (uint32_t off = 0; off < kCmdDbSize; off += 4u) {
            uint32_t w = rd32(dbVa, off);
            memcpy(db + off, &w, 4u);
        }
        static const char *const kArcNames[3] = { "mxc.lvl", "mx.lvl", "mmcx.lvl" };
        for (unsigned i = 0; i < 3u; ++i) {
            QcomRpmhResource r = {};
            uint32_t lvl = 0u;
            /* Use TURBO (0xffffffff) matching PeridotIris.cpp:877 so CAM_CC rail is guaranteed active. */
            if (qcom_cmd_db_find(db, kCmdDbSize, kArcNames[i], &r) == QcomRpmhOk &&
                qcom_rpmh_level_index(&r, 0xffffffffu, &lvl) == QcomRpmhOk) {
                foundMask |= (1u << i);
                arcAddr[arcCnt] = r.address;
                arcVal[arcCnt] = lvl;
                arcCnt++;
            }
        }
        for (unsigned i = 0; i < kNumVrm; ++i) {
            QcomRpmhResource r = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, kVrmRails[i].name, &r) == QcomRpmhOk) {
                vrmAddrs[i] = r.address;
                foundMask |= (1u << (3u + i));
            }
        }
    }
    if (dbMm) dbMm->release();
    if (db) IOFreeData(db, kCmdDbSize);
    native_cam_stats[14] = foundMask;

    bool arcOk = (arcCnt > 0u && peridot_qcom_rpmh_send(arcAddr, arcVal, arcCnt) == 0);
    if (arcOk) {
        okMask |= (foundMask & 0x7u);
    }
    /* Keep resets LOW before powering sensor supplies */
    const uint32_t kOut2mA = (1u << 9);
    tlmmCfg(kGpioRstWide, kOut2mA, false, true, 0u);
    tlmmCfg(kGpioRstUltra, kOut2mA, false, true, 0u);
    tlmmCfg(kGpioRstFront, kOut2mA, false, true, 0u);

    setVrmRails(vrmAddrs, true, &okMask);
    /* Raise GPIO-controlled supplies: wide AVDD 2.8V (GPIO123) and ultra DVDD 1.2V (GPIO124) */
    tlmmCfg(kGpioWideAvddEn, kOut2mA, false, true, 1u);
    tlmmCfg(kGpioUltraDvddEn, kOut2mA, false, true, 1u);
    IOSleep(5);
    native_cam_stats[13] = okMask;
    native_cam_stats[0] = 2u;
    if (!arcOk) {
        native_cam_stats[23] = 0xE201u;
        native_cam_stats[0] = 0xE2u;
        tlmmCfg(kGpioWideAvddEn, kOut2mA, false, true, 0u);
        tlmmCfg(kGpioUltraDvddEn, kOut2mA, false, true, 0u);
        setVrmRails(vrmAddrs, false, nullptr);
        thread_terminate(current_thread());
        return;
    }

    /* 2. Enable GCC camera & QUP1 SE0 clocks + CAM_CC titan_top_gdsc + CCI0/CCI1/MCLK0/2/4 */
    volatile uint8_t *gcc = nullptr;
    volatile uint8_t *camcc = nullptr;
    IOMemoryMap *gccMm = mapRange(kGccBase, kGccSize, &gcc);
    IOMemoryMap *camccMm = mapRange(kCamccBase, kCamccSize, &camcc);
    if (!gccMm || !camccMm) {
        if (gccMm) gccMm->release();
        if (camccMm) camccMm->release();
        native_cam_stats[0] = 0xE2u;
        setVrmRails(vrmAddrs, false, nullptr);
        tlmmCfg(kGpioWideAvddEn, kOut2mA, false, true, 0u);
        tlmmCfg(kGpioUltraDvddEn, kOut2mA, false, true, 0u);
        thread_terminate(current_thread());
        return;
    }

    if (rd32(gcc, kGccCamBcr) & 1u) {
        wr32(gcc, kGccCamBcr, rd32(gcc, kGccCamBcr) & ~1u);
        IODelay(20);
    }
    /* r45 proved GCC 0x26004 (AHB) and 0x26028 (XO) read 0x80000000 (real halted CBCRs, matching PeridotIris 0x32004/0x32028!). */
    cbcrEnable(gcc, 0x26004u);
    cbcrEnable(gcc, 0x26028u);
    cbcrEnable(gcc, kGccCamNrtAhb);
    cbcrEnable(gcc, kGccCamRtAhb);
    cbcrEnable(gcc, kGccCamHfAxi);
    cbcrEnable(gcc, kGccCamSfAxi);
    IODelay(50);

    volatile uint8_t *crm = nullptr;
    IOMemoryMap *crmMm = mapRange(0x0adda000ULL, 0x2000u, &crm);
    uint32_t crm0 = crm ? rd32(crm, 0x0u) : 0xEEEEEEEEu;
    uint32_t crm4 = crm ? rd32(crm, 0x4u) : 0xEEEEEEEEu;
    if (crmMm) crmMm->release();
    printf("[peridot-cam-diag] arc=(0x%x:%u,0x%x:%u,0x%x:%u) gcc=(%x,%x,%x,%x,%x,%x,%x) crm=(%x,%x) camcc_pre=(pll0=%x,b8=%x,bc=%x,c0=%x,c4=%x,core=%x,xo=%x,slp=%x,dx=%x,da=%x)\n",
           arcAddr[0], arcVal[0], arcAddr[1], arcVal[1], arcAddr[2], arcVal[2],
           rd32(gcc, 0x26000u), rd32(gcc, 0x26004u), rd32(gcc, 0x26008u),
           rd32(gcc, 0x2600cu), rd32(gcc, 0x26010u), rd32(gcc, 0x2601cu), rd32(gcc, 0x26028u),
           crm0, crm4,
           rd32(camcc, 0x0u), rd32(camcc, 0x132b8u), rd32(camcc, kCamccTitanTopGdscr), rd32(camcc, kCamccTitanTopCfg),
           rd32(camcc, 0x132c4u), rd32(camcc, kCamccCoreAhbCbcr), rd32(camcc, kCamccXoCbcr), rd32(camcc, kCamccSleepCbcr),
           rd32(camcc, kCamccDrvXoCbcr), rd32(camcc, kCamccDrvAhbCbcr));

    /* Front camera GENI I2C (QUPv3_1 SE0) */
    wr32(gcc, kGccVoteWrap1, rd32(gcc, kGccVoteWrap1) | kGccWrap1Se0Mask);
    if (rd32(gcc, kGccWrap1Se0Halt) & (1u << 31)) {
        wr32(gcc, kGccWrap1Se0Cfg, 0u);
        wr32(gcc, kGccWrap1Se0Cmd, rd32(gcc, kGccWrap1Se0Cmd) | 1u);
        for (int i = 0; i < 2000 && (rd32(gcc, kGccWrap1Se0Cmd) & 1u); ++i) IODelay(2);
        for (int i = 0; i < 2000 && (rd32(gcc, kGccWrap1Se0Halt) & (1u << 31)); ++i) IODelay(2);
    }
    native_cam_stats[19] = rd32(gcc, kGccWrap1Se0Halt);

    /* Exact 4 regmap_update_bits() init writes from cam_cc_cliffs_probe() in vendor_boot_b camcc-cliffs.ko */
    uint32_t gccBcrPre = rd32(gcc, kGccCamBcr);
    uint32_t gccHfPre  = rd32(gcc, kGccCamHfAxi);
    wr32(camcc, kCamccDrvXoCbcr,  rd32(camcc, kCamccDrvXoCbcr)  | 1u);
    wr32(camcc, kCamccDrvAhbCbcr, rd32(camcc, kCamccDrvAhbCbcr) | 1u);
    wr32(camcc, kCamccXoCbcr,     rd32(camcc, kCamccXoCbcr)     | 1u);
    wr32(camcc, kCamccSleepCbcr,  rd32(camcc, kCamccSleepCbcr)  | 1u);
    rcgrSetXo(camcc, kCamccXoRcgr, false);
    (void)rd32(camcc, kCamccSleepRcgr);

    uint32_t gcfg = 0u;
    bool gdscOk = gdscEnableTitan(camcc, kCamccTitanTopGdscr, &gcfg);
    native_cam_stats[15] = rd32(camcc, kCamccTitanTopGdscr);
    native_cam_stats[22] = gcfg;
    bool cci0ClkOk = false, cci1ClkOk = false;
    bool m0Ok = false, m2Ok = false, m4Ok = false;
    if (gdscOk) {
        rcgrSetXo(camcc, kCamccFastAhbRcgr, false);
        rcgrSetXo(camcc, kCamccSlowAhbRcgr, false);
        cbcrEnable(camcc, kCamccCoreAhbCbcr);
        cbcrEnable(camcc, kCamccTitanShiftCbcr);
        cbcrEnable(camcc, kCamccCamnocXoCbcr);
        cbcrEnable(camcc, kCamccCamnocDcdXoCbcr);
        cbcrEnable(camcc, kCamccCpasAhbCbcr);
        cbcrEnable(camcc, kCamccCpasFastAhbCbcr);

        rcgrSetXo(camcc, kCamccCci0Rcgr, true);
        cci0ClkOk = cbcrEnable(camcc, kCamccCci0Cbcr);
        rcgrSetXo(camcc, kCamccCci1Rcgr, true);
        cci1ClkOk = cbcrEnable(camcc, kCamccCci1Cbcr);
        native_cam_stats[16] = rd32(camcc, kCamccCci0Cbcr);
        native_cam_stats[17] = rd32(camcc, kCamccCci1Cbcr);

        rcgrSetXo(camcc, kCamccMclk0Rcgr, true);
        m0Ok = cbcrEnable(camcc, kCamccMclk0Cbcr);
        rcgrSetXo(camcc, kCamccMclk2Rcgr, true);
        m2Ok = cbcrEnable(camcc, kCamccMclk2Cbcr);
        rcgrSetXo(camcc, kCamccMclk4Rcgr, true);
        m4Ok = cbcrEnable(camcc, kCamccMclk4Cbcr);
    } else {
        /* Pack camcc/gcc diag: [16]=(drvXo<<16)|drvAhb, [17]=(pll0<<16)|(gccHf&0xffff), [23]=(gccBcr<<16)|0xE301 */
        native_cam_stats[16] = ((rd32(camcc, kCamccDrvXoCbcr) & 0xFFFFu) << 16) | (rd32(camcc, kCamccDrvAhbCbcr) & 0xFFFFu);
        native_cam_stats[17] = ((rd32(camcc, 0x0u) & 0xFFFFu) << 16) | ((gccHfPre & 0xFFFFu) | ((gccBcrPre & 1u) << 15));
        native_cam_stats[23] = ((rd32(camcc, kCamccCoreAhbCbcr) & 0xFFFFu) << 16) | 0xE301u;
    }
    native_cam_stats[18] = (m0Ok ? 1u : 0u) | (m2Ok ? 2u : 0u) | (m4Ok ? 4u : 0u) | (gdscOk ? 8u : 0u) |
                           (cci0ClkOk ? 16u : 0u) | (cci1ClkOk ? 32u : 0u);
    native_cam_stats[0] = 3u;

    /* 3. Pinmux for CCI0/CCI1/QUP1_SE0 and MCLK0/2/4, then release sensor resets */
    native_cam_stats[20] = tlmmReadCtl(kGpioMclk4);
    tlmmCfg(kGpioCci0Sda0, (1u << 6) | (1u << 2), false, false, 0u);   // func1, 4mA, bias-disable
    tlmmCfg(kGpioCci0Scl0, (1u << 6) | (1u << 2), false, false, 0u);
    tlmmCfg(kGpioCci1Sda2, (1u << 2), false, false, 0u);               // func1, 2mA, bias-disable
    tlmmCfg(kGpioCci1Scl2, (1u << 2), false, false, 0u);
    tlmmCfg(kGpioQup1Se0Sda, (1u << 6) | (1u << 2) | 3u, false, false, 0u); // func1, 4mA, pull-up
    tlmmCfg(kGpioQup1Se0Scl, (1u << 6) | (1u << 2) | 3u, false, false, 0u);
    tlmmCfg(kGpioMclk0, (1u << 2), true, false, 0u);
    tlmmCfg(kGpioMclk2, (1u << 2), true, false, 0u);
    tlmmCfg(kGpioMclk4, (1u << 2), true, false, 0u);
    IOSleep(3);
    tlmmCfg(kGpioRstWide, kOut2mA, false, true, 1u);
    tlmmCfg(kGpioRstUltra, kOut2mA, false, true, 1u);
    tlmmCfg(kGpioRstFront, kOut2mA, false, true, 1u);
    IOSleep(10);

    /* 4. Probe Wide (IMX882) on CCI0 M0 and Ultra (IMX355) on CCI1 M0 using shared QcomCamCci.c */
    CamMmioCtx mmioCtx = {};
    IOMemoryMap *cci0Mm = mapRange(kCci0Base, kCciSize, &mmioCtx.cci0);
    IOMemoryMap *cci1Mm = mapRange(kCci1Base, kCciSize, &mmioCtx.cci1);
    QcomCamOps ops = {};
    ops.ctx = &mmioCtx;
    ops.rd32 = cciRd32;
    ops.wr32 = cciWr32;
    ops.udelay = cciUdelay;
    ops.msleep = cciMsleep;

    if (cci0Mm && cci0ClkOk) {
        uint32_t ver0 = rd32(mmioCtx.cci0, CCI2_HW_VERSION);
        native_cam_stats[1] = ver0;
        if (ver0 != 0u && ver0 != 0xFFFFFFFFu) {
            (void)qcom_cam_cci_reset_init(&ops, QCOM_CAM_REG_CCI0, 0, QCOM_CAM_CCI_STANDARD);
            uint8_t idb[2] = {};
            uint32_t err = qcom_cam_cci_read_reg(&ops, QCOM_CAM_REG_CCI0, 0u, kWideAddr7,
                                                 kWideIdReg, 2u, idb, 2u);
            uint16_t wid = static_cast<uint16_t>((static_cast<uint16_t>(idb[0]) << 8) | idb[1]);
            native_cam_stats[5] = wid;
            native_cam_stats[6] = err;
            native_cam_stats[4] = (err == 0u && wid == kWideIdExpect) ? 1u : 0u;
        } else {
            native_cam_stats[6] = 0xDEAD0010u;
        }
    }
    if (cci1Mm && cci1ClkOk) {
        uint32_t ver1 = rd32(mmioCtx.cci1, CCI2_HW_VERSION);
        native_cam_stats[2] = ver1;
        if (ver1 != 0u && ver1 != 0xFFFFFFFFu) {
            (void)qcom_cam_cci_reset_init(&ops, QCOM_CAM_REG_CCI1, 0, QCOM_CAM_CCI_STANDARD);
            uint8_t idb[2] = {};
            uint32_t err = qcom_cam_cci_read_reg(&ops, QCOM_CAM_REG_CCI1, 0u, kUltraAddr7,
                                                 kUltraIdReg, 2u, idb, 2u);
            uint16_t uid = static_cast<uint16_t>((static_cast<uint16_t>(idb[0]) << 8) | idb[1]);
            native_cam_stats[8] = uid;
            native_cam_stats[9] = err;
            native_cam_stats[7] = (err == 0u && uid == kUltraIdExpect) ? 1u : 0u;
        } else {
            native_cam_stats[9] = 0xDEAD0011u;
        }
    }
    if (cci0Mm) cci0Mm->release();
    if (cci1Mm) cci1Mm->release();
    native_cam_stats[0] = 4u;

    /* 5. Probe Front (OV20B40) on QUPv3_1 SE0 (0x00880000) GENI I2C */
    IOMemoryMap *seMm = mapRange(kQup1Se0Base, kQup1Se0Size, &gGeniSe);
    if (seMm && gGeniSe) {
        uint32_t fw = rd32(gGeniSe, kGeniFwRev);
        uint32_t ifDis = rd32(gGeniSe, kGeniIfDisable);
        uint32_t gStat = rd32(gGeniSe, 0x40u);
        uint32_t gClk = rd32(gGeniSe, kGeniClkCfg);
        native_cam_stats[3] = fw;
        uint32_t proto = (fw >> 8) & 0xFFu;
        if (proto == 3u && !(ifDis & 1u)) {
            if (!(gClk & 1u) || rd32(gGeniSe, kGeniSclCounters) == 0u) {
                wr32(gGeniSe, kGeniClkCfg, (1u << 4) | 1u);
                wr32(gGeniSe, kGeniSclCounters, (78u << 20) | (102u << 10) | 192u); // 100kHz @ 19.2MHz
            }
            wr32(gGeniSe, kGeniDmaMode, 0u);
            wr32(gGeniSe, kGeniTxPack0, 0x0007F8FEu);
            wr32(gGeniSe, kGeniTxPack1, 0x000FFEFEu);
            wr32(gGeniSe, kGeniRxPack0, 0x0007F8FEu);
            wr32(gGeniSe, kGeniRxPack1, 0x000FFEFEu);
            wr32(gGeniSe, kGeniByteGran, 0u);
            wr32(gGeniSe, kGeniTxWatermark, 0u);
            wr32(gGeniSe, kGeniMIrqClear, 0xFFFFFFFFu);
            wr32(gGeniSe, kGeniMIrqEn, kGeniMIrqCmdDone | kGeniMIrqErrors | kGeniMIrqTxWm | (1u << 4) | (1u << 5));
            wr32(gGeniSe, kGeniSeIrqEn, rd32(gGeniSe, kGeniSeIrqEn) | (1u << 2));
            native_cam_stats[0] = 5u;

            uint16_t fid = 0u;
            uint32_t err = geniReadReg16(kFrontAddr7, kFrontIdReg, &fid);
            native_cam_stats[11] = fid;
            native_cam_stats[12] = err;
            native_cam_stats[10] = (err == 0u && fid == kFrontIdExpect) ? 1u : 0u;
        } else {
            /* QUP1_SE0 has FIFO_IF_DISABLE=1 (GPI DMA-only); fall back to open-drain TLMM bit-bang
             * on GPIO0/GPIO1 to verify OV20B40 power/reset/MCLK4/chip ID (0x300B -> 0x2042). */
            uint16_t fid = 0u;
            uint32_t bbErr = bbI2cReadReg16(kGpioQup1Se0Sda, kGpioQup1Se0Scl, kFrontAddr7, kFrontIdReg, &fid);
            if (bbErr == 0u) {
                native_cam_stats[11] = fid;
                native_cam_stats[12] = 0u;
                native_cam_stats[10] = (fid == kFrontIdExpect) ? 1u : 0u;
            } else {
                uint16_t altId = 0u;
                uint32_t altErr = bbI2cReadReg16(kGpioQup1Se0Sda, kGpioQup1Se0Scl, 0x36u, kFrontIdReg, &altId);
                native_cam_stats[11] = (altErr == 0u) ? altId : rd32(gGeniSe, 0x908u);
                native_cam_stats[12] = (altErr == 0u) ? 0x36000000u : bbErr;
                native_cam_stats[10] = 0u;
            }
            printf("[peridot-cam-front-bb] ifDis=0x%x gStat=0x%x gClk=0x%x ios=0x%x bb_err=0x%x fid=0x%x ok=%u\n",
                   ifDis, gStat, gClk, rd32(gGeniSe, 0x908u),
                   native_cam_stats[12], native_cam_stats[11], native_cam_stats[10]);
        }
        gGeniSe = nullptr;
        seMm->release();
    }

    /* 6. Clean idle power-down of sensor-only supplies/MCLKs (NEVER touch mmcx/mx/mxc/ldob2/ldob4!) */
    tlmmCfg(kGpioRstWide, kOut2mA, false, true, 0u);
    tlmmCfg(kGpioRstUltra, kOut2mA, false, true, 0u);
    tlmmCfg(kGpioRstFront, kOut2mA, false, true, 0u);
    cbcrDisable(camcc, kCamccMclk0Cbcr);
    cbcrDisable(camcc, kCamccMclk2Cbcr);
    cbcrDisable(camcc, kCamccMclk4Cbcr);
    tlmmCfg(kGpioWideAvddEn, kOut2mA, false, true, 0u);
    tlmmCfg(kGpioUltraDvddEn, kOut2mA, false, true, 0u);
    setVrmRails(vrmAddrs, false, nullptr);

    camccMm->release();
    gccMm->release();

    __atomic_store_n(&native_cam_stats[0], 6u, __ATOMIC_RELEASE);
    printf("[peridot-cam] probe done cci=(0x%x,0x%x) geni=0x%x wide=%u(0x%x,e=0x%x) ultra=%u(0x%x,e=0x%x) front=%u(0x%x,e=0x%x) rails=0x%x/0x%x\n",
           native_cam_stats[1], native_cam_stats[2], native_cam_stats[3],
           native_cam_stats[4], native_cam_stats[5], native_cam_stats[6],
           native_cam_stats[7], native_cam_stats[8], native_cam_stats[9],
           native_cam_stats[10], native_cam_stats[11], native_cam_stats[12],
           native_cam_stats[13], native_cam_stats[14]);
    thread_terminate(current_thread());
}

} // namespace

extern "C" void peridot_camera_probe(void) {
    unsigned enabled = 1u;
    PE_parse_boot_argn("peridot-cam", &enabled, sizeof(enabled));
    if (enabled == 0u || gStarted) return;
    gStarted = true;
    thread_t th = nullptr;
    if (kernel_thread_start(camProbeThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        native_cam_stats[0] = 0xE0u;
    }
}
