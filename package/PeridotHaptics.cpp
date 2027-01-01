// SPDX-License-Identifier: BSD-2-Clause-Patent
// Peridot (SM8635) pure-kernel Awinic AW86927 linear haptic motor driver (boot arg peridot-haptics=1).
// Hardware facts verified from live Android root DT + peridot.dtb + mainline Linux drivers/input/misc/aw86927.c:
//   - Bus: qupv3_0_geni_se@ac0000 -> i2c@a80000 (QUP wrap1 SE0), I2C addr 0x5a (sih6887 @0x6b has no driver)
//   - GCC: wrap1 vote 0x52008 (BIT 18..21 + BIT 22 SE0), halt 0x1800c, cmd_rcgr 0x18018
//   - Pins: SDA=GPIO52 (qup0_se0_l0), SCL=GPIO53 (qup0_se0_l1), RESET=GPIO30 (TLMM out), IRQ=GPIO54 (in pull-up)
//   - DT tuning: bst_vol_default=0x5f, brk_bst_md=0, bst_brk_gain=5, brk_gain=8, brk_time=8, tset=6, bemf_set=2, d2s_gain=4
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
// [0] stage (1=mapped, 2=clocks/pins, 3=i2c-ready, 4=chipid-ok, 5=init-ok, 6=ready; negative=-step)
// [1] chip_id, [2] taps_ok, [3] errors, [4] last_err, [5] fw_rev, [6] glb_state, [7] sysint, [8] last_gain, [9] irq_in
volatile int32_t native_haptics_stats[10];
}

namespace {
constexpr uint64_t kGccBase      = 0x00100000ULL;
constexpr uint64_t kGccSize      = 0x00060000ULL;
constexpr uint32_t kGccVoteWrap1 = 0x52008u;
constexpr uint32_t kGccWrap1Mask = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 22);
constexpr uint32_t kGccSe0Halt   = 0x1800cu;
constexpr uint32_t kGccSe0CmdRcg = 0x18018u;
constexpr uint32_t kGccSe0CfgRcg = 0x1801cu;

constexpr uint64_t kTlmmBase     = 0x0f100000ULL;
constexpr uint64_t kQup0Se0Base  = 0x00a80000ULL;
constexpr uint64_t kQup0Se0Size  = 0x00004000ULL;
constexpr uint8_t  kAwAddr       = 0x5au;

constexpr uint32_t kGpioSda      = 52u;
constexpr uint32_t kGpioScl      = 53u;
constexpr uint32_t kGpioReset    = 30u;
constexpr uint32_t kGpioIrq      = 54u;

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

// AW86927 registers (verified against mainline linux drivers/input/misc/aw86927.c)
constexpr uint8_t kRegRstCfg   = 0x00u;
constexpr uint8_t kRegSysInt   = 0x02u;
constexpr uint8_t kRegPlayCfg1 = 0x06u;
constexpr uint8_t kRegPlayCfg2 = 0x07u;
constexpr uint8_t kRegPlayCfg3 = 0x08u;
constexpr uint8_t kRegPlayCfg4 = 0x09u;
constexpr uint8_t kRegWavCfg1  = 0x0au;
constexpr uint8_t kRegWavCfg2  = 0x0bu;
constexpr uint8_t kRegWavCfg9  = 0x12u;
constexpr uint8_t kRegContCfg1 = 0x18u;
constexpr uint8_t kRegContCfg5 = 0x1cu;
constexpr uint8_t kRegContCfg10 = 0x21u;
constexpr uint8_t kRegContCfg13 = 0x24u;
constexpr uint8_t kRegBaseAddrH = 0x2du;
constexpr uint8_t kRegBaseAddrL = 0x2eu;
constexpr uint8_t kRegGlbRd5   = 0x3fu;
constexpr uint8_t kRegRamAddrH = 0x40u;
constexpr uint8_t kRegRamAddrL = 0x41u;
constexpr uint8_t kRegRamData  = 0x42u;
constexpr uint8_t kRegSysCtrl3 = 0x45u;
constexpr uint8_t kRegSysCtrl4 = 0x46u;
constexpr uint8_t kRegPwmCfg1  = 0x48u;
constexpr uint8_t kRegPwmCfg3  = 0x4au;
constexpr uint8_t kRegPwmCfg4  = 0x4bu;
constexpr uint8_t kRegVbatCtrl = 0x4cu;
constexpr uint8_t kRegDetCfg1  = 0x4du;
constexpr uint8_t kRegDetCfg2  = 0x4eu;
constexpr uint8_t kRegChipIdH  = 0x57u;
constexpr uint8_t kRegChipIdL  = 0x58u;
constexpr uint8_t kRegTmCfg    = 0x5bu;
constexpr uint8_t kRegAnaCfg11 = 0x70u;
constexpr uint8_t kRegAnaCfg12 = 0x71u;
constexpr uint8_t kRegAnaCfg13 = 0x72u;
constexpr uint8_t kRegAnaCfg15 = 0x74u;
constexpr uint8_t kRegAnaCfg16 = 0x75u;

constexpr uint16_t kChipIdAw86927 = 0x9270u;
constexpr uint16_t kChipIdAw86938 = 0x9380u;
constexpr uint8_t  kPeridotBstVol = 0x5fu;  // sm8635-dt-dump.txt aw86927_vib_bst_vol_default

// 24 kHz sine cycle (102 samples, ~4.25 ms per cycle, from mainline aw86927.c)
static const uint8_t kSineWave[] = {
    0x00, 0x05, 0x0a, 0x0f, 0x14, 0x1a, 0x1f, 0x23, 0x28, 0x2d, 0x31, 0x35,
    0x39, 0x3d, 0x41, 0x44, 0x47, 0x4a, 0x4c, 0x4f, 0x51, 0x52, 0x53, 0x54,
    0x55, 0x55, 0x55, 0x55, 0x55, 0x54, 0x52, 0x51, 0x4f, 0x4d, 0x4a, 0x47,
    0x44, 0x41, 0x3d, 0x3a, 0x36, 0x31, 0x2d, 0x28, 0x24, 0x1f, 0x1a, 0x15,
    0x10, 0x0a, 0x05, 0x00, 0xfc, 0xf6, 0xf1, 0xec, 0xe7, 0xe2, 0xdd, 0xd8,
    0xd4, 0xcf, 0xcb, 0xc7, 0xc3, 0xbf, 0xbc, 0xb9, 0xb6, 0xb4, 0xb1, 0xb0,
    0xae, 0xad, 0xac, 0xab, 0xab, 0xab, 0xab, 0xab, 0xac, 0xae, 0xaf, 0xb1,
    0xb3, 0xb6, 0xb8, 0xbc, 0xbf, 0xc2, 0xc6, 0xca, 0xce, 0xd3, 0xd7, 0xdc,
    0xe1, 0xe6, 0xeb, 0xf0, 0xf5, 0xfb,
};

IOLock *gLock = nullptr;
IOMemoryMap *gSeMap = nullptr;
volatile uint8_t *gSe = nullptr;
bool gStarted = false;
bool gReady = false;
bool gIsAw86938 = false;

inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}
inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool tlmmCfg(uint32_t gpio, uint32_t ctl, bool preserveMux, bool setOut, uint32_t outVal, uint32_t *inVal) {
    IODeviceMemory *md = IODeviceMemory::withRange(kTlmmBase + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000ULL);
    if (!md) return false;
    IOMemoryMap *mm = md->map(kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!mm) return false;
    volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
    if (reg) {
        if (!preserveMux || (reg[0] & 0x3cu) == 0u) {
            reg[0] = ctl;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (setOut) {
            reg[1] = outVal ? 2u : 0u;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (inVal) *inVal = reg[1] & 1u;
    }
    mm->release();
    return true;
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

bool i2cRead8(uint8_t reg, uint8_t *outVal) {
    if (!gSe || !outVal) return false;
    wr32(gSe, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(gSe, kGeniTxLen, 1u);
    wr32(gSe, kGeniMCmd0, (1u << 27) | (static_cast<uint32_t>(kAwAddr) << 9) | kGeniStopStretch);
    wr32(gSe, kGeniTxWatermark, 1u);
    uint32_t err = geniWaitDone(gSe, reg, true);
    if (err) {
        native_haptics_stats[3] = native_haptics_stats[3] + 1;
        native_haptics_stats[4] = static_cast<int32_t>(err);
        return false;
    }
    wr32(gSe, kGeniRxLen, 1u);
    wr32(gSe, kGeniMCmd0, (2u << 27) | (static_cast<uint32_t>(kAwAddr) << 9));
    err = geniWaitDone(gSe, 0u, false);
    if (err) {
        native_haptics_stats[3] = native_haptics_stats[3] + 1;
        native_haptics_stats[4] = static_cast<int32_t>(err);
        return false;
    }
    if ((rd32(gSe, kGeniRxFifoStatus) & 0x1FFFFFFu) == 0u) {
        native_haptics_stats[3] = native_haptics_stats[3] + 1;
        native_haptics_stats[4] = static_cast<int32_t>(0xDEAD0003u);
        return false;
    }
    *outVal = static_cast<uint8_t>(rd32(gSe, kGeniRxFifo) & 0xFFu);
    return true;
}

bool i2cWrite8(uint8_t reg, uint8_t val) {
    if (!gSe) return false;
    wr32(gSe, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(gSe, kGeniTxLen, 2u);
    wr32(gSe, kGeniMCmd0, (1u << 27) | (static_cast<uint32_t>(kAwAddr) << 9));
    wr32(gSe, kGeniTxWatermark, 1u);
    uint32_t word = static_cast<uint32_t>(reg) | (static_cast<uint32_t>(val) << 8);
    uint32_t err = geniWaitDone(gSe, word, true);
    if (err) {
        native_haptics_stats[3] = native_haptics_stats[3] + 1;
        native_haptics_stats[4] = static_cast<int32_t>(err);
        return false;
    }
    return true;
}

bool i2cUpdate8(uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur = 0;
    if (!i2cRead8(reg, &cur)) return false;
    return i2cWrite8(reg, static_cast<uint8_t>((cur & ~mask) | (val & mask)));
}

bool waitStandby() {
    uint8_t glb = 0xff;
    for (int i = 0; i < 40; ++i) {
        if (!i2cRead8(kRegGlbRd5, &glb)) return false;
        native_haptics_stats[6] = glb & 0x0f;
        if ((glb & 0x0fu) == 0u) return true;
        IOSleep(2);
    }
    return false;
}

void forceStandby() {
    i2cUpdate8(kRegSysCtrl3, 1u << 5, 1u << 5);
    i2cUpdate8(kRegSysCtrl3, 1u << 5, 0u);
}

void stopLocked() {
    i2cWrite8(kRegPlayCfg4, 1u << 1);
    if (!waitStandby()) forceStandby();
}

bool tapLocked(uint32_t gain, uint32_t loops) {
    if (!gReady) return false;
    if (gain > 0x80u) gain = 0x80u;
    if (loops > 14u) loops = 14u;
    stopLocked();
    bool ok = i2cUpdate8(kRegPlayCfg3, 0x03u, 0x00u);            // RAM mode
    ok = ok && i2cUpdate8(kRegPlayCfg1, 0x80u, 0x00u);           // BST_MODE bypass while idle
    ok = ok && i2cUpdate8(kRegVbatCtrl, 0x40u, 0x00u);           // VBAT_MODE SW
    ok = ok && i2cUpdate8(kRegPlayCfg3, 0x10u, 0x10u);           // AUTO_BST enable
    ok = ok && i2cUpdate8(kRegWavCfg1, 0x7fu, 0x01u);            // wavseq1 = 1
    ok = ok && i2cUpdate8(kRegWavCfg2, 0x7fu, 0x00u);            // wavseq2 = 0
    ok = ok && i2cUpdate8(kRegWavCfg9, 0xf0u, static_cast<uint8_t>(loops << 4));
    ok = ok && i2cWrite8(kRegPlayCfg2, static_cast<uint8_t>(gain));
    ok = ok && i2cWrite8(kRegPlayCfg4, 0x01u);                   // GO
    if (ok) {
        native_haptics_stats[8] = static_cast<int32_t>(gain);
        native_haptics_stats[2] = native_haptics_stats[2] + 1;
    }
    return ok;
}

bool fail(int step) {
    native_haptics_stats[0] = -step;
    printf("[peridot-haptics] failed step=%d err=0x%x\n", step, static_cast<unsigned>(native_haptics_stats[4]));
    return false;
}

bool initAw86927() {
    bool ok = i2cUpdate8(kRegSysCtrl4, 0x60u, 0x00u);            // WAVDAT_24K
    ok = ok && i2cUpdate8(kRegSysCtrl4, 0x01u, 0x01u);           // GAIN_BYPASS
    ok = ok && i2cWrite8(kRegTmCfg, 0x7du);                      // unlock
    ok = ok && i2cWrite8(kRegAnaCfg11, 0x0fu);
    ok = ok && i2cUpdate8(kRegAnaCfg12, 0x80u, 0x80u);            // BST_SKIP_SHUTDOWN
    ok = ok && i2cUpdate8(kRegAnaCfg15, 0x80u, 0x80u);            // BST_PEAK_BACK
    ok = ok && i2cUpdate8(kRegAnaCfg16, 0x10u, 0x00u);            // BST_SRC_3NS
    ok = ok && i2cWrite8(kRegTmCfg, 0x00u);                      // lock
    ok = ok && i2cUpdate8(kRegContCfg1, 0x40u, 0x00u);           // brk_bst_md = 0
    ok = ok && i2cWrite8(kRegContCfg5, (0x05u << 4) | 0x08u);    // bst_brk_gain=5, brk_gain=8
    ok = ok && i2cWrite8(kRegContCfg10, 0x08u);                  // brk_time = 8
    ok = ok && i2cWrite8(kRegContCfg13, (0x06u << 4) | 0x02u);   // tset=6, bemf_set=2
    ok = ok && i2cUpdate8(kRegDetCfg2, 0x07u, 0x04u);            // d2s_gain = 4
    ok = ok && i2cUpdate8(kRegPwmCfg1, 0x80u, 0x00u);            // PRC disable
    ok = ok && i2cWrite8(kRegPwmCfg3, 0x80u | 0x3fu);            // PR_EN=1, PRCTIME=0x3f
    ok = ok && i2cWrite8(kRegPwmCfg4, 0x32u);                    // PRTIME=0x32
    ok = ok && i2cWrite8(kRegTmCfg, 0x7du);                      // unlock
    ok = ok && i2cUpdate8(kRegAnaCfg13, 0xf0u, 0x60u);            // BST_PEAKCUR 3.45A
    ok = ok && i2cWrite8(kRegTmCfg, 0x00u);                      // lock
    if (gIsAw86938) {
        ok = ok && i2cUpdate8(kRegPlayCfg1, 0x1fu, 0x11u);
    } else {
        ok = ok && i2cUpdate8(kRegPlayCfg1, 0x7fu, kPeridotBstVol);
    }
    ok = ok && i2cUpdate8(kRegPlayCfg3, 0x10u, 0x00u);           // AUTO_BST disable during init
    return ok;
}

bool initSram() {
    if (!waitStandby()) forceStandby();
    bool ok = i2cUpdate8(kRegSysCtrl3, 1u << 2, 1u << 2);        // EN_RAMINIT on
    IOSleep(2);
    ok = ok && i2cWrite8(kRegBaseAddrH, 0x08u);
    ok = ok && i2cWrite8(kRegBaseAddrL, 0x00u);
    ok = ok && i2cWrite8(kRegRamAddrH, 0x08u);
    ok = ok && i2cWrite8(kRegRamAddrL, 0x00u);
    const uint16_t startAddr = 0x0800u + 5u;
    const uint16_t endAddr = startAddr + static_cast<uint16_t>(sizeof(kSineWave)) - 1u;
    const uint8_t hdr[5] = {
        0x01u,
        static_cast<uint8_t>(startAddr >> 8),
        static_cast<uint8_t>(startAddr & 0xffu),
        static_cast<uint8_t>(endAddr >> 8),
        static_cast<uint8_t>(endAddr & 0xffu),
    };
    for (unsigned i = 0; i < 5u && ok; ++i) ok = i2cWrite8(kRegRamData, hdr[i]);
    for (unsigned i = 0; i < sizeof(kSineWave) && ok; ++i) ok = i2cWrite8(kRegRamData, kSineWave[i]);
    ok = ok && i2cUpdate8(kRegDetCfg2, 0x78u, 0x00u);            // DET_SEQ0 VBAT
    ok = ok && i2cUpdate8(kRegDetCfg1, 0x03u, 0x01u);            // DET_GO
    IOSleep(4);
    ok = ok && i2cUpdate8(kRegDetCfg1, 0x03u, 0x00u);            // DET_GO NA
    ok = ok && i2cUpdate8(kRegSysCtrl3, 1u << 2, 0u);            // EN_RAMINIT off
    return ok;
}

void hapticsThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "peridot-haptics");
    native_haptics_stats[0] = 1;

    // 1. Enable GCC wrap1 SE0 clocks (only set RCG to XO if still halted)
    IODeviceMemory *gccMd = IODeviceMemory::withRange(kGccBase, kGccSize);
    if (!gccMd) { fail(1); return; }
    IOMemoryMap *gccMm = gccMd->map(kIOMapAnywhere | kIOMapInhibitCache);
    gccMd->release();
    if (!gccMm) { fail(1); return; }
    volatile uint8_t *gcc = reinterpret_cast<volatile uint8_t *>(gccMm->getVirtualAddress());
    wr32(gcc, kGccVoteWrap1, rd32(gcc, kGccVoteWrap1) | kGccWrap1Mask);
    if (rd32(gcc, kGccSe0Halt) & (1u << 31)) {
        wr32(gcc, kGccSe0CfgRcg, 0u);
        wr32(gcc, kGccSe0CmdRcg, rd32(gcc, kGccSe0CmdRcg) | 1u);
        for (int i = 0; i < 2000 && (rd32(gcc, kGccSe0CmdRcg) & 1u); ++i) IODelay(2);
        for (int i = 0; i < 2000 && (rd32(gcc, kGccSe0Halt) & (1u << 31)); ++i) IODelay(2);
    }
    gccMm->release();

    // 2. Configure TLMM I2C pins (preserve firmware mux if non-zero), reset GPIO30, IRQ GPIO54 input
    uint32_t irqIn = 0;
    tlmmCfg(kGpioSda, (1u << 2) | 3u, true, false, 0u, nullptr);
    tlmmCfg(kGpioScl, (1u << 2) | 3u, true, false, 0u, nullptr);
    const uint32_t kGpioOut2mA = (1u << 9);
    tlmmCfg(kGpioReset, kGpioOut2mA, false, true, 0u, nullptr);
    IOSleep(2);
    tlmmCfg(kGpioReset, kGpioOut2mA, false, true, 1u, nullptr);
    tlmmCfg(kGpioIrq, 3u, false, false, 0u, &irqIn);
    native_haptics_stats[9] = static_cast<int32_t>(irqIn);
    IOSleep(10);
    native_haptics_stats[0] = 2;

    // 3. Map QUP0 SE0 (i2c@a80000)
    IODeviceMemory *seMd = IODeviceMemory::withRange(kQup0Se0Base, kQup0Se0Size);
    if (!seMd) { fail(2); return; }
    gSeMap = seMd->map(kIOMapAnywhere | kIOMapInhibitCache);
    seMd->release();
    if (!gSeMap) { fail(2); return; }
    gSe = reinterpret_cast<volatile uint8_t *>(gSeMap->getVirtualAddress());

    uint32_t fw = rd32(gSe, kGeniFwRev);
    native_haptics_stats[5] = static_cast<int32_t>(fw);
    uint32_t proto = (fw >> 8) & 0xFFu;
    if (proto != 3u || (rd32(gSe, kGeniIfDisable) & 1u)) {
        native_haptics_stats[4] = static_cast<int32_t>(fw);
        fail(3);
        return;
    }
    if (!(rd32(gSe, kGeniClkCfg) & 1u) || rd32(gSe, kGeniSclCounters) == 0u) {
        wr32(gSe, kGeniClkCfg, (1u << 4) | 1u);
        wr32(gSe, kGeniSclCounters, (78u << 20) | (102u << 10) | 192u);
    }
    wr32(gSe, kGeniDmaMode, 0u);
    wr32(gSe, kGeniTxPack0, 0x0007F8FEu);
    wr32(gSe, kGeniTxPack1, 0x000FFEFEu);
    wr32(gSe, kGeniRxPack0, 0x0007F8FEu);
    wr32(gSe, kGeniRxPack1, 0x000FFEFEu);
    wr32(gSe, kGeniByteGran, 0u);
    wr32(gSe, kGeniTxWatermark, 0u);
    wr32(gSe, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(gSe, kGeniMIrqEn, kGeniMIrqCmdDone | kGeniMIrqErrors | kGeniMIrqTxWm | (1u << 4) | (1u << 5));
    wr32(gSe, kGeniSeIrqEn, rd32(gSe, kGeniSeIrqEn) | (1u << 2));
    native_haptics_stats[0] = 3;

    // 4. Soft-reset + read CHIPID
    IOLockLock(gLock);
    (void)i2cWrite8(kRegRstCfg, 0xaau);
    IOSleep(5);
    uint8_t idH = 0, idL = 0;
    bool gotId = i2cRead8(kRegChipIdH, &idH) && i2cRead8(kRegChipIdL, &idL);
    uint16_t chipId = static_cast<uint16_t>((static_cast<uint16_t>(idH) << 8) | idL);
    native_haptics_stats[1] = chipId;
    if (!gotId || (chipId != kChipIdAw86927 && chipId != kChipIdAw86938)) {
        IOLockUnlock(gLock);
        fail(4);
        return;
    }
    gIsAw86938 = (chipId == kChipIdAw86938);
    native_haptics_stats[0] = 4;

    if (!initAw86927()) {
        IOLockUnlock(gLock);
        fail(5);
        return;
    }
    if (!initSram()) {
        IOLockUnlock(gLock);
        fail(6);
        return;
    }
    gReady = true;
    native_haptics_stats[0] = 5;

    // Single crisp boot confirmation tap (gain 0x40, 1 cycle ~4.25 ms)
    (void)tapLocked(0x40u, 0u);
    IOSleep(25);
    stopLocked();
    uint8_t sysint = 0, glb = 0;
    (void)i2cRead8(kRegSysInt, &sysint);
    (void)i2cRead8(kRegGlbRd5, &glb);
    native_haptics_stats[7] = sysint;
    native_haptics_stats[6] = glb & 0x0f;
    IOLockUnlock(gLock);

    __atomic_store_n(&native_haptics_stats[0], 6, __ATOMIC_RELEASE);
    printf("[peridot-haptics] AW86927 ready chip=0x%04x fw=0x%x glb=0x%x int=0x%x taps=%d err=%d\n",
           chipId, fw, glb & 0x0f, sysint, native_haptics_stats[2], native_haptics_stats[3]);
}
}  // namespace

extern "C" int peridot_haptics_tap(uint32_t gain, uint32_t loops) {
    if (!gReady || !gLock) return -19;
    IOLockLock(gLock);
    bool ok = tapLocked(gain, loops);
    if (ok) {
        IOSleep(loops == 0u ? 20u : (15u + loops * 6u));
        stopLocked();
        uint8_t sysint = 0;
        if (i2cRead8(kRegSysInt, &sysint)) native_haptics_stats[7] = sysint;
    }
    IOLockUnlock(gLock);
    return ok ? 0 : -5;
}

extern "C" void peridot_haptics_stop(void) {
    if (!gReady || !gLock) return;
    IOLockLock(gLock);
    stopLocked();
    IOLockUnlock(gLock);
}

extern "C" void peridot_haptics_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("peridot-haptics", &enabled, sizeof(enabled)) || enabled != 1u || gStarted) return;
    gStarted = true;
    gLock = IOLockAlloc();
    if (!gLock) { native_haptics_stats[0] = -1; return; }
    thread_t thread = nullptr;
    if (kernel_thread_start(hapticsThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else fail(7);
}
