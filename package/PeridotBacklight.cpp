/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Peridot (SM8635) P2 AMOLED Backlight service (PERIDOT_F237_P2_BACKLIGHT / PERIDOT_F243_P2_BACKLIGHT_CLEAN).
 * Drives the Xiaomi N16T AMOLED panel (qcom,mdss_dsi_n16t_42_02_0a_dsc_vid) via
 * Qualcomm DSI 6G v2.8 controller 0 (0x0AE94000) TPG DMA FIFO MMIO writes
 * sending MIPI DSI DCS Long Write (0x39): [0x51, (dbv >> 8) & 0x0F, dbv & 0xFF].
 *
 * Exposes an AppleARMBacklight-impersonated IOService (using a compiler-generated
 * ARM64e PAC-signed vtable overriding getMetaClass() — zero runtime vtable copy)
 * with NativeSandboxGrantProcess="backboardd", backlight-control=true, and
 * IODisplayParameters={"brightness":{"min":0,"max":4095,"value":...}}.
 *
 * Uses a dedicated kernel_thread_start worker loop (matching PeridotBattery.cpp)
 * to avoid IOWorkLoop/IOTimerEventSource arm64e _ptmf2ptf PAC issues and to run
 * smooth 60 Hz linear fades without blocking backboardd setProperties() IPC.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <stdint.h>
#include <string.h>

extern "C" {
/* Telemetry exported to PeridotUsbSerial:
 *  [0] stg: 0=off, 1=mapped, 2=thread_up, 3=registered (AppleARMBacklight), <0=err
 *  [1] hwVer: DSI_6G_HW_VERSION (0x000), expect 0x2008xxxx
 *  [2] initCtrl: DSI_CTRL (0x004) snapshot at probe
 *  [3] curLevel: last DBV sent to panel (0..4095, -1 if never sent yet)
 *  [4] targetLevel: requested DBV (0..4095)
 *  [5] lastRawReq: raw numeric value passed by backboardd
 *  [6] setPropCalls: total setProperties() calls received
 *  [7] txOk: successful DCS 0x51 DMA completions
 *  [8] txTmo: DMA completion timeouts
 *  [9] txMode: active DMA mode (1=HS 0x10000000, 2=LP 0x14000000) | (fallbackCount << 16)
 * [10] lastStatus0: DSI_STATUS0 (0x008) snapshot
 * [11] lastIntr: DSI_INTR_CTRL (0x110) snapshot
 * [12] initTrig: DSI_TRIG_CTRL (0x084) snapshot at probe
 * [13] initSched: DSI_DMA_SCHEDULE_CTRL (0x100) snapshot at probe
 * [14] initDmaCtrl: DSI_COMMAND_MODE_DMA_CTRL (0x03C) snapshot at probe
 * [15] enabledFlag: 1=on, 0=off (EnableBacklight state) | (metaOk << 8)
 */
volatile int32_t native_backlight_stats[16];
char native_backlight_text[96];
/* PERIDOT_F308_SB_DIAG: SpringBoard standby telemetry exported to [k] (zero-init __bss) */
char peridot_sb_diag_text[160];
/* PERIDOT_F294_STANDBY_POWER: unified display-off state & optional DCS 0x28/0x29 panel blank */
volatile uint32_t peridot_display_off = 0u;
volatile uint32_t peridot_display_off_count = 0u;
volatile uint32_t peridot_display_on_count = 0u;
volatile uint32_t peridot_panel_off_mode = 0u;
volatile uint32_t peridot_panel_dcs_stats[4] = {}; /* [0]=offOk [1]=onOk [2]=fail [3]=panelOff */
void peridot_power_on_display_change(uint32_t displayOn) __attribute__((weak_import));
/* Shared DSI0 TPG CMD-DMA lock: serializes access to the single DSI0 controller
 * (0x0AE94000) TPG FIFO between PeridotBacklight and NativeLegacyDisplay DFPS
 * (Batch 2A peridot-panel-hz=120). native_dsi0_tpg_lock() returns 1 when held. */
int native_dsi0_tpg_lock(void);
void native_dsi0_tpg_unlock(void);
}

namespace {
constexpr uint64_t kDsi0PhysBase = 0x0AE94000ULL;
constexpr uint64_t kDsi0PhysSize = 0x1000ULL;

/* Verified against Peridot HyperOS 3 DisplayDxe.efi (SM8635 DSI 6G v2.8) */
constexpr uint32_t kRegHwVersion = 0x000u;
constexpr uint32_t kRegCtrl      = 0x004u; /* bit0=DSI_EN, bit1=VID_EN, bit2=CMD_EN */
constexpr uint32_t kRegStatus0   = 0x008u; /* bit0=CMD_ENG_BUSY, bit1=CMD_DMA_BUSY */
constexpr uint32_t kRegDmaCtrl   = 0x03Cu; /* 0x10000000=Emb+HS, 0x14000000=Emb+LP */
constexpr uint32_t kRegDmaLen    = 0x04Cu; /* total packed packet bytes (8) */
constexpr uint32_t kRegTrigCtrl  = 0x084u; /* [3:0]=4 -> SW trigger */
constexpr uint32_t kRegTrigDma   = 0x090u; /* write 1 to trigger CMD DMA */
constexpr uint32_t kRegSchedCtrl = 0x100u; /* DMA schedule ctrl */
constexpr uint32_t kRegIntrCtrl  = 0x110u; /* bit0=CMD_MODE_DMA_DONE_STAT (W1C) */
constexpr uint32_t kRegTpgCtrl   = 0x15Cu; /* 0x00030006=CMD_DMA_TPG_EN|FIFO|PAT=3 */
constexpr uint32_t kRegTpgPort   = 0x17Cu; /* 32-bit TPG DMA FIFO write port */

constexpr uint32_t kDmaCtrlEmbHs = 0x10000000u;
constexpr uint32_t kDmaCtrlEmbLp = 0x14000000u;
constexpr uint32_t kIntrMaskBits = 0x02220202u;
constexpr uint32_t kTpgFifoBits  = 0x00030006u;

/* Panel DT: qcom,mdss-dsi-bl-min-level=0x04, max=0xfff (4095), init=0x133 */
constexpr uint32_t kMinOnLevel   = 4u;
constexpr uint32_t kMaxLevel     = 4095u;
constexpr uint32_t kInitLevel    = 1024u;
/* iOS 27 CoreBrightness / BrightnessControl nits range (matches UniXNU-sheng 24A446 AppleARMBacklight). */
constexpr uint32_t kMinNits      = 2u;
constexpr uint32_t kMidNits      = 140u;
constexpr uint32_t kMaxNits      = 500u;
__attribute__((used)) static const char kPeridotBacklightMarker[] = "PERIDOT_F243_P2_BACKLIGHT_CLEAN";
constexpr uint32_t kFadeStepMs   = 16u;
constexpr uint32_t kMaxFadeMs    = 2000u;
constexpr uint32_t kIdleSleepMs  = 5000u;

const OSMetaClass *gAppleBacklightMeta = nullptr;

static inline uint32_t clampDbv(uint32_t v) {
    if (v == 0u) return 0u;
    if (v < kMinOnLevel) return kMinOnLevel;
    if (v > kMaxLevel) return kMaxLevel;
    return v;
}

static inline uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static inline uint32_t fixed16ToMs(uint32_t fixed16) {
    uint64_t ms = (static_cast<uint64_t>(fixed16) * 1000ULL) >> 16;
    if (ms > kMaxFadeMs) ms = kMaxFadeMs;
    return static_cast<uint32_t>(ms);
}

static void appendText(char *dst, size_t cap, size_t &at, const char *s) {
    while (s && *s && at + 1 < cap) dst[at++] = *s++;
    if (cap) dst[at] = 0;
}

static void appendDec(char *dst, size_t cap, size_t &at, uint32_t v) {
    char tmp[16];
    int n = 0;
    do { tmp[n++] = static_cast<char>('0' + (v % 10u)); v /= 10u; } while (v && n < 15);
    while (n > 0 && at + 1 < cap) dst[at++] = tmp[--n];
    if (cap) dst[at] = 0;
}

/* Single shared IOLock for DSI0 TPG FIFO/CMD-DMA access (lazily allocated). */
IOLock *gDsi0TpgLock = nullptr;

struct Dsi0TpgGuard {
    bool held;
    Dsi0TpgGuard() : held(native_dsi0_tpg_lock() != 0) {}
    ~Dsi0TpgGuard() { if (held) native_dsi0_tpg_unlock(); }
    Dsi0TpgGuard(const Dsi0TpgGuard &) = delete;
    Dsi0TpgGuard &operator=(const Dsi0TpgGuard &) = delete;
};
} // namespace

class PeridotBacklightBase : public IOService {
    OSDeclareDefaultStructors(PeridotBacklightBase)

    IOMemoryMap *dsiMap = nullptr;
    volatile uint32_t *dsiRegs = nullptr;

    IOSimpleLock *reqLock = nullptr;
    volatile uint32_t pending = 0;
    uint32_t reqSeq = 0;
    uint32_t reqTarget = kInitLevel;
    uint32_t reqFadeMs = 0;
    uint32_t savedLevel = kInitLevel;
    bool blEnabled = true;
    bool forceLp = false;
    bool activeLp = false;
    bool panelOffSent = false;
    bool displayPowerOn = true; /* PERIDOT_F295_DISP_PM_HOOK: tracked from IOMFB setPowerState(0/1) */
    uint32_t fallbackCnt = 0;
    volatile uint32_t dcsTestReq = 0;

    int32_t lastSent = -1;
    uint32_t curDisplayVal = kInitLevel;

    inline uint32_t rd32(uint32_t off) const {
        uint32_t v = dsiRegs[off >> 2];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    inline void wr32(uint32_t off, uint32_t val) const {
        __asm__ volatile("dsb st" ::: "memory");
        dsiRegs[off >> 2] = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool waitCmdIdle(uint32_t maxUsec) const {
        for (uint32_t i = 0; i < maxUsec; i += 50u) {
            if ((rd32(kRegStatus0) & 0x3u) == 0u) return true;
            IODelay(50);
        }
        return (rd32(kRegStatus0) & 0x3u) == 0u;
    }

    bool sendDcs51Once(uint16_t dbv, bool useLp) {
        if (!dsiRegs) return false;
        const Dsi0TpgGuard tpgGuard;
        if (!tpgGuard.held) return false;
        const uint32_t ver = rd32(kRegHwVersion);
        const uint32_t ctrl = rd32(kRegCtrl);
        if (ver == 0u || ver == 0xFFFFFFFFu || (ctrl & 0x1u) == 0u) {
            native_backlight_stats[10] = static_cast<int32_t>(rd32(kRegStatus0));
            native_backlight_stats[11] = static_cast<int32_t>(rd32(kRegIntrCtrl));
            return false;
        }

        (void)waitCmdIdle(20000u);

        /* Ensure CMD_MODE_EN (bit 2) is enabled alongside VIDEO_MODE_EN without touching lanes. */
        if ((ctrl & 0x4u) == 0u) {
            wr32(kRegCtrl, ctrl | 0x4u);
        }

        /* Ensure SW DMA trigger ([3:0] = 4, matching DT qcom,mdss-dsi-dma-trigger="trigger_sw"). */
        const uint32_t trig = rd32(kRegTrigCtrl);
        if ((trig & 0xFu) != 0x4u) {
            wr32(kRegTrigCtrl, (trig & ~0xFu) | 0x4u);
        }

        /* Clear stale CMD_MODE_DMA_DONE_STAT (bit 0) while preserving all IRQ mask bits. */
        const uint32_t intr0 = rd32(kRegIntrCtrl);
        wr32(kRegIntrCtrl, (intr0 & kIntrMaskBits) | 0x1u);

        /* Embedded packet mode in HS (0x10000000) or LP (0x14000000), length = 8 bytes. */
        wr32(kRegDmaCtrl, useLp ? kDmaCtrlEmbLp : kDmaCtrlEmbHs);
        wr32(kRegDmaLen, 8u);

        /* Cleanly toggle TPG DMA FIFO mode (0x00030006 verified in DisplayDxe.efi 0x1435c). */
        const uint32_t tpg0 = rd32(kRegTpgCtrl);
        if ((tpg0 & kTpgFifoBits) != 0u) {
            wr32(kRegTpgCtrl, tpg0 & ~kTpgFifoBits);
        }
        wr32(kRegTpgCtrl, (tpg0 & ~kTpgFifoBits) | kTpgFifoBits);

        /* Packed MIPI DSI DCS Long Write (0x39), 3 payload bytes: [0x51, dbv_hi, dbv_lo].
         * Embedded header verified in DisplayDxe.efi 0x12e68: bytes [03, 00, 39, C0] = 0xC0390003. */
        const uint32_t w0 = 0xC0390003u;
        const uint32_t w1 = 0x00000051u
                          | ((static_cast<uint32_t>(dbv >> 8) & 0x0Fu) << 8)
                          | ((static_cast<uint32_t>(dbv) & 0xFFu) << 16);
        wr32(kRegTpgPort, w0);
        wr32(kRegTpgPort, w1);

        /* Trigger CMD DMA; in 60 Hz video mode hardware sends during the next BLLP (<= 16.7 ms). */
        wr32(kRegTrigDma, 1u);

        bool done = false;
        for (uint32_t i = 0; i < 250u; ++i) {
            if ((rd32(kRegIntrCtrl) & 0x1u) != 0u) {
                done = true;
                break;
            }
            IODelay(100);
        }

        const uint32_t st0 = rd32(kRegStatus0);
        const uint32_t intr1 = rd32(kRegIntrCtrl);
        native_backlight_stats[10] = static_cast<int32_t>(st0);
        native_backlight_stats[11] = static_cast<int32_t>(intr1);

        if (done) {
            wr32(kRegIntrCtrl, (intr1 & kIntrMaskBits) | 0x1u);
        }
        wr32(kRegTpgCtrl, rd32(kRegTpgCtrl) & ~kTpgFifoBits);
        return done;
    }

    bool sendDcsShort0Once(uint8_t cmd, bool useLp) {
        if (!dsiRegs) return false;
        const Dsi0TpgGuard tpgGuard;
        if (!tpgGuard.held) return false;
        const uint32_t ver  = rd32(kRegHwVersion);
        const uint32_t ctrl = rd32(kRegCtrl);
        if (ver == 0u || ver == 0xFFFFFFFFu || (ctrl & 0x1u) == 0u) return false;

        /* PERIDOT_F304: abort if CMD DMA is already busy; never wedge DSI0 */
        if (!waitCmdIdle(20000u)) {
            native_backlight_stats[10] = static_cast<int32_t>(rd32(kRegStatus0));
            native_backlight_stats[11] = static_cast<int32_t>(rd32(kRegIntrCtrl));
            return false;
        }
        if ((ctrl & 0x4u) == 0u) wr32(kRegCtrl, ctrl | 0x4u);
        const uint32_t trig = rd32(kRegTrigCtrl);
        if ((trig & 0xFu) != 0x4u) wr32(kRegTrigCtrl, (trig & ~0xFu) | 0x4u);

        const uint32_t intr0 = rd32(kRegIntrCtrl);
        wr32(kRegIntrCtrl, (intr0 & kIntrMaskBits) | 0x1u);

        /* PERIDOT_F304: SM8635 DSI v2.8 TPG FIFO requires 8-byte embedded DMA;
         * 4-byte short packet (dt=0x05, len=4) wedged CMD DMA (st0=0xb) in f303.
         * Use proven 8-byte embedded DCS Long Write (dt=0x39, wc=1): [01, 00, 39, C0], [cmd, 0, 0, 0]. */
        wr32(kRegDmaCtrl, useLp ? kDmaCtrlEmbLp : kDmaCtrlEmbHs);
        wr32(kRegDmaLen, 8u);

        const uint32_t tpg0 = rd32(kRegTpgCtrl);
        if ((tpg0 & kTpgFifoBits) != 0u) wr32(kRegTpgCtrl, tpg0 & ~kTpgFifoBits);
        wr32(kRegTpgCtrl, (tpg0 & ~kTpgFifoBits) | kTpgFifoBits);

        const uint32_t w0 = 0xC0390001u;
        const uint32_t w1 = static_cast<uint32_t>(cmd);
        wr32(kRegTpgPort, w0);
        wr32(kRegTpgPort, w1);
        wr32(kRegTrigDma, 1u);

        bool done = false;
        for (uint32_t i = 0; i < 250u; ++i) {
            if ((rd32(kRegIntrCtrl) & 0x1u) != 0u) {
                done = true;
                break;
            }
            IODelay(100);
        }
        const uint32_t st0 = rd32(kRegStatus0);
        const uint32_t intr1 = rd32(kRegIntrCtrl);
        native_backlight_stats[10] = static_cast<int32_t>(st0);
        native_backlight_stats[11] = static_cast<int32_t>(intr1);
        if (done) wr32(kRegIntrCtrl, (intr1 & kIntrMaskBits) | 0x1u);
        wr32(kRegTpgCtrl, rd32(kRegTpgCtrl) & ~kTpgFifoBits);
        return done;
    }

    bool sendPanelDisplayPower(bool on) {
        bool useLp = forceLp || activeLp;
        const uint8_t cmd = on ? 0x29u : 0x28u;
        bool ok = sendDcsShort0Once(cmd, useLp);
        if (!ok && !useLp) {
            ok = sendDcsShort0Once(cmd, true);
        }
        if (ok) {
            panelOffSent = !on;
            __atomic_fetch_add(&peridot_panel_dcs_stats[on ? 1u : 0u], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&peridot_panel_dcs_stats[3], on ? 0u : 1u, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_add(&peridot_panel_dcs_stats[2], 1u, __ATOMIC_RELAXED);
        }
        return ok;
    }

    void notifyDisplayPowerState(bool isOn) {
        const uint32_t wantOff = isOn ? 0u : 1u;
        const uint32_t prevOff = __atomic_exchange_n(&peridot_display_off, wantOff, __ATOMIC_ACQ_REL);
        if (prevOff != wantOff) {
            if (wantOff) {
                __atomic_fetch_add(&peridot_display_off_count, 1u, __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&peridot_display_on_count, 1u, __ATOMIC_RELAXED);
            }
            if (peridot_power_on_display_change) {
                peridot_power_on_display_change(isOn ? 1u : 0u);
            }
        }
    }

    bool applyHardwareLevel(uint32_t level) {
        const uint16_t dbv = static_cast<uint16_t>(clampDbv(level));
        if (dbv > 0u) {
            notifyDisplayPowerState(true);
            if (panelOffSent) {
                if (sendPanelDisplayPower(true)) {
                    IOSleep(16);
                }
            }
        }
        bool useLp = forceLp || activeLp;
        bool ok = sendDcs51Once(dbv, useLp);
        if (!ok && !forceLp && !activeLp) {
            /* One-shot fallback to LP mode if HS timed out on this panel state. */
            ++fallbackCnt;
            ok = sendDcs51Once(dbv, true);
            if (ok) activeLp = true;
        }
        native_backlight_stats[9] = static_cast<int32_t>((activeLp || forceLp ? 2u : 1u) | (fallbackCnt << 16));
        if (ok) {
            lastSent = static_cast<int32_t>(dbv);
            native_backlight_stats[3] = lastSent;
            __atomic_fetch_add(&native_backlight_stats[7], 1, __ATOMIC_RELAXED);
            if (dbv == 0u) {
                if (__atomic_load_n(&peridot_panel_off_mode, __ATOMIC_ACQUIRE) != 0u && !panelOffSent) {
                    IOSleep(16);
                    (void)sendPanelDisplayPower(false);
                }
                notifyDisplayPowerState(false);
            }
            return true;
        }
        __atomic_fetch_add(&native_backlight_stats[8], 1, __ATOMIC_RELAXED);
        if (dbv == 0u) {
            notifyDisplayPowerState(false);
        }
        return false;
    }

    void publishDisplayParameters(uint32_t value) {
        OSDictionary *params = OSDictionary::withCapacity(3);
        OSDictionary *br = OSDictionary::withCapacity(3);
        OSDictionary *mn = OSDictionary::withCapacity(3);
        OSDictionary *cm = OSDictionary::withCapacity(3);
        if (params && br && mn && cm) {
            auto setU32 = [](OSDictionary *d, const char *k, uint32_t v) {
                if (OSNumber *n = OSNumber::withNumber(v, 32)) {
                    d->setObject(k, n);
                    n->release();
                }
            };
            const uint32_t curMilli = static_cast<uint32_t>((static_cast<uint64_t>(value) * kMaxNits * 1000ULL) / kMaxLevel);
            setU32(br, "min", 0u);
            setU32(br, "max", kMaxLevel);
            setU32(br, "value", value);
            /* iOS 27 BrightnessControl takes the nits range and current nits from BrightnessMilliNits. */
            setU32(mn, "min", kMinNits * 1000u);
            setU32(mn, "max", kMaxNits * 1000u);
            setU32(mn, "value", curMilli);
            setU32(cm, "min", 0u);
            setU32(cm, "max", 1u);
            setU32(cm, "value", 0u);
            params->setObject("brightness", br);
            params->setObject("BrightnessMilliNits", mn);
            params->setObject("commit", cm);
            setProperty("IODisplayParameters", params);
        }
        if (cm) cm->release();
        if (mn) mn->release();
        if (br) br->release();
        if (params) params->release();
        curDisplayVal = value;
    }

    /* CoreBrightness DisplayCreate (24A446) requires backlight-calibration-parameters (otherwise
     * DisplayCreate reads the unloaded marketing-table pointer before loading it), backlight-marketing-table,
     * and product luminance properties (LmaxProduct as 4-byte 16.16 OSData, LminProduct/LmidProduct as 32-bit OSNumber). */
    void publishCalibration() {
        const int32_t table[3] = {
            static_cast<int32_t>(kMinNits << 16),
            static_cast<int32_t>(kMidNits << 16),
            static_cast<int32_t>(kMaxNits << 16)
        };
        if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
            setProperty("backlight-marketing-table", marketing);
            marketing->release();
        }
        if (OSData *lmax = OSData::withBytes(&table[2], sizeof(table[2]))) {
            setProperty("LmaxProduct", lmax);
            lmax->release();
        }
        if (OSNumber *lmin = OSNumber::withNumber(kMinNits, 32)) {
            setProperty("LminProduct", lmin);
            lmin->release();
        }
        if (OSNumber *lmid = OSNumber::withNumber(kMidNits, 32)) {
            setProperty("LmidProduct", lmid);
            lmid->release();
        }
        if (OSDictionary *cal = OSDictionary::withCapacity(6)) {
            const struct { const char *key; uint32_t nits; } fields[6] = {
                {"lMinProduct", kMinNits}, {"lMidProduct", kMidNits}, {"lMaxProduct", kMaxNits},
                {"lMinPanel",   kMinNits}, {"lMidPanel",   kMidNits}, {"lMaxPanel",   kMaxNits}
            };
            for (const auto &f : fields) {
                if (OSNumber *num = OSNumber::withNumber(static_cast<uint64_t>(f.nits) << 16, 32)) {
                    cal->setObject(f.key, num);
                    num->release();
                }
            }
            setProperty("backlight-calibration-parameters", cal);
            cal->release();
        }
        const uint8_t force = 1u;
        if (OSData *fd = OSData::withBytes(&force, sizeof(force))) {
            setProperty("force-brightness-control", fd);
            fd->release();
        }
    }

    void wakeWorker() {
        __atomic_store_n(&pending, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&pending)));
    }

    void waitWorker(uint32_t ms) {
        if (__atomic_load_n(&pending, __ATOMIC_ACQUIRE) != 0u) return;
        assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&pending)),
                            THREAD_UNINT, ms, kMillisecondScale);
        if (__atomic_load_n(&pending, __ATOMIC_ACQUIRE) != 0u) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            return;
        }
        thread_block(THREAD_CONTINUE_NULL);
    }

    void workerLoop() {
        uint32_t seenSeq = 0;
        bool fading = false;
        uint32_t fadeStart = kInitLevel;
        uint32_t fadeEnd = kInitLevel;
        uint64_t fadeStartMs = 0;
        uint32_t fadeDurMs = 0;

        for (;;) {
            __atomic_store_n(&pending, 0u, __ATOMIC_RELEASE);

            /* PERIDOT_F303_PANEL_DCS_DEFAULT: failsafe ensure 0x29 sent if display unblanked */
            if (panelOffSent && __atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) == 0u) {
                if (sendPanelDisplayPower(true)) {
                    IOSleep(16);
                    if (lastSent > 0) {
                        (void)sendDcs51Once(static_cast<uint16_t>(lastSent), forceLp || activeLp);
                    }
                }
            }
            if (__atomic_exchange_n(&dcsTestReq, 0u, __ATOMIC_ACQ_REL) != 0u) {
                if (sendPanelDisplayPower(false)) {
                    IOSleep(1500);
                    (void)sendPanelDisplayPower(true);
                    if (lastSent > 0) {
                        (void)sendDcs51Once(static_cast<uint16_t>(lastSent), forceLp || activeLp);
                    }
                }
            }

            uint32_t seq = 0, tgt = 0, dur = 0;
            IOSimpleLockLock(reqLock);
            seq = reqSeq;
            tgt = reqTarget;
            dur = reqFadeMs;
            IOSimpleLockUnlock(reqLock);

            if (seq != seenSeq) {
                seenSeq = seq;
                const uint32_t from = (lastSent >= 0) ? static_cast<uint32_t>(lastSent) : curDisplayVal;
                if (dur <= kFadeStepMs || from == tgt) {
                    fading = false;
                    if (static_cast<int32_t>(tgt) != lastSent) {
                        applyHardwareLevel(tgt);
                    }
                    publishDisplayParameters(tgt);
                } else {
                    fading = true;
                    fadeStart = from;
                    fadeEnd = tgt;
                    fadeStartMs = nowMs();
                    fadeDurMs = dur;
                }
            }

            if (fading) {
                const uint64_t elapsed = nowMs() - fadeStartMs;
                if (elapsed >= fadeDurMs) {
                    fading = false;
                    if (static_cast<int32_t>(fadeEnd) != lastSent) {
                        applyHardwareLevel(fadeEnd);
                    }
                    publishDisplayParameters(fadeEnd);
                } else {
                    const int64_t delta = static_cast<int64_t>(fadeEnd) - static_cast<int64_t>(fadeStart);
                    const uint32_t step = static_cast<uint32_t>(
                        static_cast<int64_t>(fadeStart) + (delta * static_cast<int64_t>(elapsed)) / static_cast<int64_t>(fadeDurMs));
                    const uint32_t clamped = clampDbv(step);
                    if (static_cast<int32_t>(clamped) != lastSent) {
                        applyHardwareLevel(clamped);
                    }
                    waitWorker(kFadeStepMs);
                    continue;
                }
            }

            waitWorker(kIdleSleepMs);
        }
    }

    static void workerEntry(void *arg, wait_result_t) {
        static_cast<PeridotBacklightBase *>(arg)->workerLoop();
    }

public:
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;
        if (OSString *sbDiag = OSDynamicCast(OSString, dict->getObject("peridot-sb-diag"))) {
            const char *s = sbDiag->getCStringNoCopy();
            if (s) {
                size_t n = strnlen(s, sizeof(peridot_sb_diag_text) - 1u);
                memcpy(peridot_sb_diag_text, s, n);
                peridot_sb_diag_text[n] = '\0';
            }
            if (dict->getCount() == 1u) return kIOReturnSuccess;
        }

        __atomic_fetch_add(&native_backlight_stats[6], 1, __ATOMIC_RELAXED);

        bool hasBrightness = false;
        uint32_t rawBrightness = 0;
        uint32_t dbvBrightness = 0;
        uint32_t fadeMs = 0;
        bool hasEnable = false;
        bool enableVal = true;
        constexpr uint64_t kMaxNitsFixed16 = static_cast<uint64_t>(kMaxNits) << 16;

        if (OSNumber *bnits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            hasBrightness = true;
            int32_t nitsFix = static_cast<int32_t>(bnits->unsigned32BitValue());
            rawBrightness = static_cast<uint32_t>(nitsFix);
            if (nitsFix <= 0) {
                dbvBrightness = 0u;
            } else {
                uint64_t scaled = (static_cast<uint64_t>(static_cast<uint32_t>(nitsFix)) * kMaxLevel + (kMaxNitsFixed16 / 2ULL)) / kMaxNitsFixed16;
                dbvBrightness = (scaled < kMinOnLevel) ? kMinOnLevel : (scaled > kMaxLevel) ? kMaxLevel : static_cast<uint32_t>(scaled);
            }
        } else if (OSNumber *bn = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            hasBrightness = true;
            rawBrightness = bn->unsigned32BitValue();
            dbvBrightness = clampDbv(rawBrightness);
        }
        /* Intentionally ignore DisplayBrightnessSliderPosition: CoreBrightness sends
         * linear slider position (0..65536) right after perceptual brightness-nits,
         * which would otherwise ping-pong DBV and double DSI0 writes. */

        if (OSNumber *fp = OSDynamicCast(OSNumber, dict->getObject("FadePeriod"))) {
            fadeMs = fixed16ToMs(fp->unsigned32BitValue());
        } else if (OSNumber *bfp = OSDynamicCast(OSNumber, dict->getObject("brightness-fade-period"))) {
            fadeMs = fixed16ToMs(bfp->unsigned32BitValue());
        }

        if (OSObject *enObj = dict->getObject("EnableBacklight")) {
            if (OSBoolean *eb = OSDynamicCast(OSBoolean, enObj)) {
                hasEnable = true;
                enableVal = eb->isTrue();
            } else if (OSNumber *en = OSDynamicCast(OSNumber, enObj)) {
                hasEnable = true;
                enableVal = (en->unsigned32BitValue() != 0u);
            }
        }

        if (hasBrightness || hasEnable || native_backlight_text[0] == 0) {
            /* Record brightness-driving keys + values for COM4 diagnostics (lock-free best-effort). */
            char logBuf[96];
            size_t at = 0;
            logBuf[0] = 0;
            if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
                bool first = true;
                while (const OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) {
                    if (!first) appendText(logBuf, sizeof(logBuf), at, ",");
                    first = false;
                    appendText(logBuf, sizeof(logBuf), at, k->getCStringNoCopy());
                    if (OSNumber *num = OSDynamicCast(OSNumber, dict->getObject(k))) {
                        appendText(logBuf, sizeof(logBuf), at, "=");
                        appendDec(logBuf, sizeof(logBuf), at, num->unsigned32BitValue());
                    } else if (OSBoolean *boo = OSDynamicCast(OSBoolean, dict->getObject(k))) {
                        appendText(logBuf, sizeof(logBuf), at, boo->isTrue() ? "=T" : "=F");
                    }
                }
                it->release();
            }
            memcpy(native_backlight_text, logBuf, sizeof(native_backlight_text));
        }

        if (hasBrightness || hasEnable) {
            IOSimpleLockLock(reqLock);
            const uint32_t prevTgt = reqTarget;
            const bool prevEn = blEnabled;
            if (hasBrightness) {
                native_backlight_stats[5] = static_cast<int32_t>(rawBrightness);
                const uint32_t cl = dbvBrightness;
                if (cl > 0u) savedLevel = cl;
                if (displayPowerOn && (!hasEnable || enableVal)) {
                    if (cl > 0u) blEnabled = true;
                    reqTarget = blEnabled ? cl : 0u;
                } else if (!displayPowerOn) {
                    reqTarget = 0u;
                }
            }
            if (hasEnable) {
                blEnabled = enableVal;
                if (!blEnabled || !displayPowerOn) {
                    reqTarget = 0u;
                } else if (!hasBrightness) {
                    reqTarget = (savedLevel >= kMinOnLevel) ? savedLevel : kInitLevel;
                }
            }
            reqFadeMs = fadeMs;
            ++reqSeq;
            const uint32_t tgtSnap = reqTarget;
            const uint32_t enSnap = blEnabled ? 1u : 0u;
            const bool changed = (tgtSnap != prevTgt) || (blEnabled != prevEn);
            IOSimpleLockUnlock(reqLock);

            native_backlight_stats[4] = static_cast<int32_t>(tgtSnap);
            native_backlight_stats[15] = static_cast<int32_t>((enSnap) | ((__atomic_load_n(&gAppleBacklightMeta, __ATOMIC_ACQUIRE) ? 1u : 0u) << 8));
            if (tgtSnap > 0u && enSnap != 0u && __atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u) {
                notifyDisplayPowerState(true);
            }
            if (changed) {
                publishDisplayParameters(tgtSnap);
            }
            wakeWorker();
        }
        return kIOReturnSuccess;
    }

    void setDisplayPower(bool on) {
        IOSimpleLockLock(reqLock);
        displayPowerOn = on;
        if (!on) {
            blEnabled = false;
            reqTarget = 0u;
            reqFadeMs = 0u;
            ++reqSeq;
        } else {
            blEnabled = true;
            reqTarget = (savedLevel >= kMinOnLevel) ? savedLevel : kInitLevel;
            reqFadeMs = 0u;
            ++reqSeq;
        }
        const uint32_t tgtSnap = reqTarget;
        const uint32_t enSnap = blEnabled ? 1u : 0u;
        IOSimpleLockUnlock(reqLock);

        native_backlight_stats[4] = static_cast<int32_t>(tgtSnap);
        native_backlight_stats[15] = static_cast<int32_t>((enSnap) | ((__atomic_load_n(&gAppleBacklightMeta, __ATOMIC_ACQUIRE) ? 1u : 0u) << 8));
        if (on) {
            /* Wake CPU/GPU/Touch immediately before backlight restore */
            setProperty("displayOnContinuousTimestamp", static_cast<unsigned long long>(mach_continuous_time()), 64);
            notifyDisplayPowerState(true);
        } else {
            /* Mark display off immediately so PM enters STANDBY cleanly */
            notifyDisplayPowerState(false);
        }
        wakeWorker();
    }

    void queueDcs28Test() {
        __atomic_store_n(&dcsTestReq, 1u, __ATOMIC_RELEASE);
        wakeWorker();
    }

    void ensurePanelOnIfUnblanked() {
        if (panelOffSent && __atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) == 0u) {
            wakeWorker();
        }
    }

    bool startBacklight(uint32_t mode) {
        /* PERIDOT_F304_PANEL_DCS_DEFAULT: default OFF (AMOLED DBV=0 already dark); opt-in via peridot-panel-off=1 or [O] */
        uint32_t panelOffArg = 0u;
        (void)PE_parse_boot_argn("peridot-panel-off", &panelOffArg, sizeof(panelOffArg));
        __atomic_store_n(&peridot_panel_off_mode, panelOffArg ? 1u : 0u, __ATOMIC_RELEASE);
        forceLp = (mode == 2u);
        activeLp = forceLp;
        native_backlight_stats[3] = -1;
        native_backlight_stats[4] = static_cast<int32_t>(kInitLevel);
        native_backlight_stats[9] = static_cast<int32_t>(forceLp ? 2u : 1u);
        native_backlight_text[0] = 0;

        reqLock = IOSimpleLockAlloc();
        if (!reqLock) {
            native_backlight_stats[0] = -2;
            return false;
        }

        IODeviceMemory *dsiMem = IODeviceMemory::withRange(kDsi0PhysBase, kDsi0PhysSize);
        dsiMap = dsiMem ? dsiMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (dsiMem) dsiMem->release();
        if (!dsiMap) {
            native_backlight_stats[0] = -3;
            return false;
        }
        dsiRegs = reinterpret_cast<volatile uint32_t *>(dsiMap->getVirtualAddress());
        if (!dsiRegs) {
            native_backlight_stats[0] = -5;
            return false;
        }

        {
            const Dsi0TpgGuard tpgGuard;
            native_backlight_stats[1]  = static_cast<int32_t>(rd32(kRegHwVersion));
            native_backlight_stats[2]  = static_cast<int32_t>(rd32(kRegCtrl));
            native_backlight_stats[10] = static_cast<int32_t>(rd32(kRegStatus0));
            native_backlight_stats[11] = static_cast<int32_t>(rd32(kRegIntrCtrl));
            native_backlight_stats[12] = static_cast<int32_t>(rd32(kRegTrigCtrl));
            native_backlight_stats[13] = static_cast<int32_t>(rd32(kRegSchedCtrl));
            native_backlight_stats[14] = static_cast<int32_t>(rd32(kRegDmaCtrl));
        }
        native_backlight_stats[0]  = 1;

        retain(); // held for the lifetime of the worker thread
        thread_t t = nullptr;
        if (kernel_thread_start(&PeridotBacklightBase::workerEntry, this, &t) != KERN_SUCCESS || !t) {
            release();
            native_backlight_stats[0] = -6;
            return false;
        }
        thread_deallocate(t);
        native_backlight_stats[0] = 2;

        setName("backlight");
        setProperty("IOClass", "AppleARMBacklight");
        setProperty("backlight-control", kOSBooleanTrue);
        setProperty("NativeSandboxGrantProcess", "backboardd,SpringBoard,brightnessd,WindowServer,corebrightnessd");
        publishCalibration();
        publishDisplayParameters(kInitLevel);

        const OSMetaClass *meta = nullptr;
        if (const OSSymbol *sym = OSSymbol::withCStringNoCopy("AppleARMBacklight")) {
            meta = OSMetaClass::getMetaClassWithName(sym);
            sym->release();
        }
        __atomic_store_n(&gAppleBacklightMeta, meta, __ATOMIC_RELEASE);
        native_backlight_stats[15] = static_cast<int32_t>(1u | ((meta ? 1u : 0u) << 8));

        setProperty("displayOnContinuousTimestamp", static_cast<unsigned long long>(mach_continuous_time()), 64);
        registerService();
        native_backlight_stats[0] = meta ? 3 : 2;
        return true;
    }
};

OSDefineMetaClassAndStructors(PeridotBacklightBase, IOService)

/* Thin concrete subclass whose compiler-generated __DATA_CONST ARM64e PAC vtable
 * overrides getMetaClass() to impersonate AppleARMBacklight without copying vtables. */
class PeridotBacklight : public PeridotBacklightBase {
public:
    const OSMetaClass *getMetaClass() const override {
        const OSMetaClass *m = __atomic_load_n(&gAppleBacklightMeta, __ATOMIC_ACQUIRE);
        return m ? m : PeridotBacklightBase::getMetaClass();
    }
};

static PeridotBacklight *gPeridotBacklightInstance = nullptr;
static uint32_t gPeridotBacklightTestIdx = 0;

extern "C" void peridot_backlight_set_level(uint32_t raw) {
    PeridotBacklight *bl = __atomic_load_n(&gPeridotBacklightInstance, __ATOMIC_ACQUIRE);
    if (!bl) return;
    uint32_t dbv = (raw > 4095u && raw <= 65536u)
        ? static_cast<uint32_t>((static_cast<uint64_t>(raw) * 4095u + 32767u) / 65535u)
        : raw;
    OSDictionary *dict = OSDictionary::withCapacity(2);
    if (!dict) return;
    if (OSNumber *bn = OSNumber::withNumber(dbv, 32)) {
        dict->setObject("brightness", bn);
        bn->release();
    }
    bl->setProperties(dict);
    dict->release();
}

extern "C" void peridot_backlight_set_nits(uint32_t nits_q16) {
    PeridotBacklight *bl = __atomic_load_n(&gPeridotBacklightInstance, __ATOMIC_ACQUIRE);
    if (!bl) return;
    OSDictionary *dict = OSDictionary::withCapacity(2);
    if (!dict) return;
    if (OSNumber *bn = OSNumber::withNumber(nits_q16, 32)) {
        dict->setObject("brightness-nits", bn);
        bn->release();
    }
    bl->setProperties(dict);
    dict->release();
}

extern "C" int peridot_backlight_test_step(void) {
    PeridotBacklight *bl = __atomic_load_n(&gPeridotBacklightInstance, __ATOMIC_ACQUIRE);
    if (!bl) return -1;
    static constexpr uint32_t kSteps[4] = { 320u, 1024u, 2400u, 4095u };
    uint32_t idx = __atomic_fetch_add(&gPeridotBacklightTestIdx, 1u, __ATOMIC_RELAXED) & 3u;
    uint32_t dbv = kSteps[idx];
    OSDictionary *dict = OSDictionary::withCapacity(2);
    if (!dict) return -2;
    if (OSNumber *bn = OSNumber::withNumber(dbv, 32)) {
        dict->setObject("brightness", bn);
        bn->release();
    }
    bl->setProperties(dict);
    dict->release();
    return static_cast<int>(dbv);
}

extern "C" int native_dsi0_tpg_lock(void) {
    IOLock *lock = __atomic_load_n(&gDsi0TpgLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return 0;
        IOLock *expected = nullptr;
        if (__atomic_compare_exchange_n(&gDsi0TpgLock, &expected, fresh, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            IOLockFree(fresh);
            lock = expected;
        }
    }
    IOLockLock(lock);
    return 1;
}

extern "C" void native_dsi0_tpg_unlock(void) {
    IOLock *lock = __atomic_load_n(&gDsi0TpgLock, __ATOMIC_ACQUIRE);
    if (lock) IOLockUnlock(lock);
}

extern "C" void peridot_backlight_set_display_power(uint32_t on) {
    PeridotBacklight *bl = __atomic_load_n(&gPeridotBacklightInstance, __ATOMIC_ACQUIRE);
    if (bl) {
        bl->setDisplayPower(on != 0u);
    } else {
        /* Fallback if backlight service not yet attached */
        const uint32_t wantOff = (on != 0u) ? 0u : 1u;
        const uint32_t prevOff = __atomic_exchange_n(&peridot_display_off, wantOff, __ATOMIC_ACQ_REL);
        if (prevOff != wantOff && peridot_power_on_display_change) {
            peridot_power_on_display_change(on != 0u ? 1u : 0u);
        }
    }
}

extern "C" int peridot_backlight_test_dcs28_29(void) {
    PeridotBacklight *bl = __atomic_load_n(&gPeridotBacklightInstance, __ATOMIC_ACQUIRE);
    if (!bl) return -1;
    bl->queueDcs28Test();
    return 0;
}

extern "C" uint32_t peridot_backlight_toggle_panel_off_mode(void) {
    uint32_t cur = __atomic_load_n(&peridot_panel_off_mode, __ATOMIC_ACQUIRE);
    uint32_t nxt = cur ? 0u : 1u;
    __atomic_store_n(&peridot_panel_off_mode, nxt, __ATOMIC_RELEASE);
    PeridotBacklight *bl = __atomic_load_n(&gPeridotBacklightInstance, __ATOMIC_ACQUIRE);
    if (bl && nxt == 0u) bl->ensurePanelOnIfUnblanked();
    return nxt;
}

extern "C" void peridot_backlight_start(uint32_t mode) {
    PeridotBacklight *bl = new PeridotBacklight;
    if (!bl || !bl->init() || !bl->attach(IOService::getPlatform())) {
        if (bl) bl->release();
        native_backlight_stats[0] = -1;
        return;
    }
    if (!bl->startBacklight(mode)) {
        bl->detach(IOService::getPlatform());
        bl->release();
        return;
    }
    __atomic_store_n(&gPeridotBacklightInstance, bl, __ATOMIC_RELEASE);
    bl->release(); // platform attachment retains the service
}
