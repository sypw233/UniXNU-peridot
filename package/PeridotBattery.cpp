/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Peridot (SM8635) P5 Real Battery & Fast-Charge IOPMPowerSource service.
 * PERIDOT_F249_FAST_CHARGE:
 *   - Opens PMIC_RTR_ADSP_APPS GLINK channel via PeridotAdspProbe
 *   - Asserts Xiaomi genuine battery auth (XM_PROP_AUTHENTIC=1, XM_PROP_BAP_MATCH=1)
 *   - Clears residual CHARGE_CONTROL_EN / CHARGE_CONTROL_LIMIT (<40C) / INPUT_SUSPEND
 *   - Sets USB SDP(500mA)/CDP(1500mA) ICL and PPS XM_PROP_PD_VERIFED=1 for APDO>=33W
 *   - Coordinates USB2 PHY release on wall chargers with PeridotUsbSerial
 *   - Publishes accurate AdapterDetails + correctly signed InstantAmperage to IOPMPowerSource
 *   - Preserves exact f236 IOPMPowerSource vtable (no init/start overrides; startBattery() entry) */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "PeridotAdsp.h"
#include "PeridotBattmgr.h"
void peridot_usb_notify_charger(int32_t usb_online, int32_t adap_type, int32_t real_type) __attribute__((weak_import));
uint32_t peridot_usb_take_apsd_rerun_hint(void) __attribute__((weak_import));
/* PERIDOT_F294_STANDBY_POWER: relax ADSP poll when screen off & unplugged */
volatile uint32_t native_battery_poll_ms = 800u;
/* PERIDOT_F305_BATT_STANDBY_THROTTLE: __bss counter for actual IOPMPowerSource::updateStatus() broadcasts */
volatile uint32_t native_battery_upd_cnt;
extern volatile uint32_t peridot_display_off __attribute__((weak_import));
/* PERIDOT_F296_THERMAL_SCHED: thermal-aware charge control limit */
uint32_t peridot_thermal_get_level(void) __attribute__((weak_import));
}

namespace {
constexpr uint32_t kRingSlots = 32u;
constexpr uint32_t kMaxMsgBytes = 256u;
constexpr uint32_t kEvState = 1u << 0;
constexpr uint32_t kEvRx    = 1u << 1;

static inline uint64_t nowMs(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static uint32_t adapterFamilyForType(int adapType, int realType) {
    if (adapType >= PERIDOT_USB_TYPE_PD && adapType <= PERIDOT_USB_TYPE_PD_PPS) {
        return 0xe000400au; /* USB-PD / PPS */
    }
    if (adapType == PERIDOT_USB_TYPE_DCP || adapType == PERIDOT_USB_TYPE_BRICKID ||
        adapType == PERIDOT_USB_TYPE_ACA ||
        (adapType >= PERIDOT_USB_TYPE_HVDCP && adapType <= PERIDOT_USB_TYPE_HVDCP_3B &&
         adapType != PERIDOT_USB_TYPE_FLOAT) ||
        (realType >= PERIDOT_USB_TYPE_HVDCP && realType <= PERIDOT_USB_TYPE_HVDCP_3B &&
         realType != PERIDOT_USB_TYPE_FLOAT)) {
        return 0xe0004005u; /* USB Brick / DCP / QC */
    }
    return 0xe0004002u; /* USB Host / SDP */
}

/* PERIDOT_F527_USB_ENUM_WALL_LATCH: exclude PC USB data host ports (SDP/CDP/5V PD_DRP/FLOAT/UNKNOWN)
 * from wall-charger peak latching so replugging into a PC to grab logs preserves 59W/67W/90W WALL stats. */
static inline bool isWallAdapType527(int32_t t) {
    return t == PERIDOT_USB_TYPE_DCP ||
           t == PERIDOT_USB_TYPE_ACA ||
           t == PERIDOT_USB_TYPE_C ||
           t == PERIDOT_USB_TYPE_PD ||
           t == PERIDOT_USB_TYPE_PD_PPS ||
           t == PERIDOT_USB_TYPE_BRICKID ||
           (t >= PERIDOT_USB_TYPE_HVDCP && t <= PERIDOT_USB_TYPE_HVDCP_3B &&
            t != PERIDOT_USB_TYPE_FLOAT);
}

static inline bool isWallChargerSample527(const PeridotBattmgrSnapshot &s, bool *outRealWall) {
    const bool realWall =
        isWallAdapType527(s.usb_adap_type) ||
        isWallAdapType527(s.usb_real_type) ||
        (s.xm_real_type >= 2 && s.xm_real_type != PERIDOT_USB_TYPE_CDP &&
         s.xm_real_type != PERIDOT_USB_TYPE_PD_DRP && s.xm_real_type != PERIDOT_USB_TYPE_FLOAT);
    if (outRealWall) *outRealWall = realWall;
    if (!s.external) return false;
    const bool highPower = (s.adapter_mv >= 6000 || s.adapter_ma >= 1600 ||
                            s.xm_fastchg > 0 || s.xm_power_max > 0 || s.xm_apdo_max > 0);
    return realWall || highPower;
}
/* END_PERIDOT_F527_WALL_HELPER */
} // namespace

class PeridotBattery;
static PeridotBattery *gPeridotBatteryInst = nullptr;

class PeridotBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(PeridotBattery)

    IOSimpleLock *ringLock = nullptr;
    struct MsgSlot {
        uint32_t length;
        uint8_t  data[kMaxMsgBytes];
    };
    MsgSlot ring[kRingSlots];
    uint32_t ringHead = 0, ringCount = 0;
    uint32_t dropped = 0;
    uint32_t ignored = 0;
    volatile uint32_t pending = 0;
    volatile uint32_t channelUp = 0, channelChanged = 0;
    volatile uint32_t kickRefresh = 0;
    bool wasUp = false, published = false;

    PeridotBattmgr bm;
    PeridotXmVdm vdm;
    PeridotXmVdm lastWallVdm;
    uint32_t hasLastWallVdm = 0u;
    uint32_t vdmDoneLogged = 0u;
    PeridotAdspChannel *channel = nullptr;

    uint32_t fastChgEnabled = 1u;
    uint32_t policyFlags = 0u;
    bool     initSetSent = false;
    uint64_t lastAuthSetMs = 0;
    uint64_t lastBapSetMs = 0;
    uint64_t lastCclSetMs = 0;
    uint64_t lastIclSetMs = 0;
    uint64_t lastPdVerSetMs = 0;
    uint64_t lastUnsuspSetMs = 0;
    int32_t  lastExternal = -1;
    int32_t  lastAdapType = -1;
    bool     apsdRerunDone = false;
    uint64_t apsdSuspendMs = 0;
    uint64_t lastStatusUpdateMs = 0;
    int32_t  lastPubPct = -1;
    int32_t  lastPubExt = -1;
    int32_t  lastPubChg = -1;
    int32_t  lastPubFull = -1;
    int32_t  lastPubAdap = -1;
    int32_t  lastPubMa = 0;
    int32_t  lastPubMv = 0;
    uint32_t iclTries = 0u;
    uint32_t pdVerTries = 0u;
    bool     wallLatched = false;
    bool     wallSessionFresh = false;
    int32_t  wallPeakMw = 0;
    int32_t  wallPeakMa = -32768;

    void wakeWorker(uint32_t bits) {
        __atomic_fetch_or(&pending, bits, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&pending)));
    }

    void waitWorker(uint32_t ms) {
        if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL)) return;
        assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&pending)),
                            THREAD_UNINT, ms, kMillisecondScale);
        if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            return;
        }
        thread_block(THREAD_CONTINUE_NULL);
        (void)__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL);
    }

    static void dspState(void *context, int up) {
        PeridotBattery *self = static_cast<PeridotBattery *>(context);
        __atomic_store_n(&self->channelUp, up ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&self->channelChanged, 1u, __ATOMIC_RELEASE);
        self->wakeWorker(kEvState);
    }

    static void dspReceive(void *context, const uint8_t *data, uint32_t length) {
        PeridotBattery *self = static_cast<PeridotBattery *>(context);
        IOSimpleLockLock(self->ringLock);
        if (self->ringCount < kRingSlots && length > 0u && length <= kMaxMsgBytes) {
            MsgSlot &slot = self->ring[(self->ringHead + self->ringCount) % kRingSlots];
            memcpy(slot.data, data, length);
            slot.length = length;
            self->ringCount++;
        } else {
            self->dropped++;
            native_battery_stats[14] = static_cast<int32_t>((self->dropped & 0xffffu) |
                                                            ((self->ignored & 0xffffu) << 16));
        }
        IOSimpleLockUnlock(self->ringLock);
        self->wakeWorker(kEvRx);
    }

    static int sendRaw(void *context, const void *data, uint32_t length) {
        PeridotBattery *self = static_cast<PeridotBattery *>(context);
        if (!self->channel || !__atomic_load_n(&self->channelUp, __ATOMIC_ACQUIRE)) return -1;
        return peridot_adsp_send(self->channel, data, length);
    }

    void setBoolProp(const char *name, bool value) {
        const OSSymbol *sym = OSSymbol::withCString(name);
        if (!sym) return;
        setPSProperty(sym, value ? kOSBooleanTrue : kOSBooleanFalse);
        sym->release();
    }

    void setNumProp(const char *name, int64_t value) {
        const OSSymbol *sym = OSSymbol::withCString(name);
        if (!sym) return;
        OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 64);
        if (num) {
            setPSProperty(sym, num);
            num->release();
        }
        sym->release();
    }

    void applyFastChargePolicy(uint64_t now, const PeridotBattmgrSnapshot &s) {
        if (!fastChgEnabled) return;

        // 1. One-shot link-up cleanup (PERIDOT_F250_CHG_FIX)
        if (!initSetSent) {
            initSetSent = true;
            (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_BATT_SET,
                                              PERIDOT_BATT_PROP_CTRL_EN, 0);
            (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                              PERIDOT_XM_PROP_THERMAL_SCENE, 0);
            (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                              PERIDOT_XM_PROP_NIGHT_CHG, 0);
            policyFlags |= (1u << 0);
        }

        // 2. Xiaomi genuine battery auth (mirrors stock xm_charger_debug_info_print_work)
        if ((s.xm_auth == 0 || s.xm_auth == -1) &&
            (lastAuthSetMs == 0 || (now - lastAuthSetMs) >= 15000ULL)) {
            lastAuthSetMs = now;
            if (peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                            PERIDOT_XM_PROP_AUTHENTIC, 1) == 0) {
                policyFlags |= (1u << 1);
            }
        }
        if ((s.xm_bap == 0 || s.xm_bap == -1) &&
            (lastBapSetMs == 0 || (now - lastBapSetMs) >= 30000ULL)) {
            lastBapSetMs = now;
            if (peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                            PERIDOT_XM_PROP_BAP_MATCH, 1) == 0) {
                policyFlags |= (1u << 2);
            }
        }

        // 3. Clear stale input suspend (except during active 200ms APSD rerun pulse)
        if (apsdSuspendMs == 0 && s.xm_input_susp > 0 &&
            (lastUnsuspSetMs == 0 || (now - lastUnsuspSetMs) >= 5000ULL)) {
            lastUnsuspSetMs = now;
            (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                              PERIDOT_XM_PROP_INPUT_SUSPEND, 0);
            policyFlags |= (1u << 3);
        }

        // 4. Thermal-coupled CCL policy (PERIDOT_F296_THERMAL_SCHED):
        //    L0/L1 & batt < 40.0 C -> clear CCL; L2/L3/L4 -> gently apply stock ADSP thermal charge throttling.
        const uint32_t thLvl = peridot_thermal_get_level ? peridot_thermal_get_level() : 0u;
        int32_t wantCcl = 0;
        if (thLvl >= 4u || s.temperature >= 4600) wantCcl = 6;
        else if (thLvl == 3u || s.temperature >= 4400) wantCcl = 4;
        else if (thLvl == 2u || s.temperature >= 4200) wantCcl = 2;
        if (s.batt_ccl != wantCcl &&
            (lastCclSetMs == 0 || (now - lastCclSetMs) >= 15000ULL)) {
            lastCclSetMs = now;
            (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_BATT_SET,
                                              PERIDOT_BATT_PROP_CCL, wantCcl);
            policyFlags |= (1u << 4);
        }

        // Track plug/unplug transitions (PERIDOT_F251_BATT_UI_WALL_FIX + PERIDOT_F526_XM_UCSI_INIT_VDM)
        if (s.external != lastExternal || s.usb_adap_type != lastAdapType) {
            if (!s.external) {
                apsdRerunDone = false;
                if (vdm.attempts > 0u) {
                    lastWallVdm = vdm;
                    hasLastWallVdm = 1u;
                }
                peridot_xm_vdm_reset(&vdm);
                vdmDoneLogged = 0u;
            } else if (lastExternal <= 0) {
                wallSessionFresh = true;
                peridot_xm_vdm_reset(&vdm);
                vdmDoneLogged = 0u;
            }
            lastExternal = s.external;
            lastAdapType = s.usb_adap_type;
            lastIclSetMs = 0;
            lastPdVerSetMs = 0;
            iclTries = 0u;
            pdVerTries = 0u;
        }

        // 5. USB SDP / CDP / PD input current limit (matches stock usb_psy_set_icl bitmask 0x4a; max 3 tries/session)
        if (s.external && iclTries < 3u && (lastIclSetMs == 0 || (now - lastIclSetMs) >= 10000ULL)) {
            int32_t targetIclMa = 0;
            if (s.usb_adap_type == PERIDOT_USB_TYPE_SDP) {
                targetIclMa = 500;
            } else if (s.usb_adap_type == PERIDOT_USB_TYPE_CDP) {
                targetIclMa = 1500;
            } else if (s.usb_adap_type == PERIDOT_USB_TYPE_PD ||
                       s.usb_adap_type == PERIDOT_USB_TYPE_PD_DRP ||
                       s.usb_adap_type == PERIDOT_USB_TYPE_PD_PPS) {
                targetIclMa = (s.adapter_imax_ma >= 1500 && s.adapter_imax_ma <= 5000) ? s.adapter_imax_ma : 3000;
            }
            if (targetIclMa > 0 && (s.adapter_icl_ma <= 0 || s.adapter_icl_ma < targetIclMa)) {
                lastIclSetMs = now;
                iclTries++;
                if (peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_USB_SET,
                                                PERIDOT_USB_PROP_ICL, targetIclMa * 1000) == 0) {
                    policyFlags |= (1u << 5);
                }
            }
        }

        // 6. PERIDOT_F526_XM_UCSI_INIT_VDM: UCSI SET_NOTIFICATION_ENABLE + DR_SWAP (DFP) + 7-step UVDM HMAC-SHA256
        //    Only runs on USB-PD / PD_PPS chargers (never PC SDP/CDP!).
        const bool isPdCharger = s.external && (
            s.usb_adap_type == PERIDOT_USB_TYPE_PD || s.usb_adap_type == PERIDOT_USB_TYPE_PD_DRP ||
            s.usb_adap_type == PERIDOT_USB_TYPE_PD_PPS ||
            s.usb_real_type == PERIDOT_USB_TYPE_PD || s.usb_real_type == PERIDOT_USB_TYPE_PD_DRP ||
            s.usb_real_type == PERIDOT_USB_TYPE_PD_PPS ||
            s.xm_real_type == 10 || s.xm_real_type == 11);
        if (isPdCharger && s.xm_pd_verified <= 0) {
            const uint32_t prevAtt = vdm.attempts;
            peridot_xm_vdm_trigger(&vdm, now, (uint32_t)s.voltage_mv ^ ((uint32_t)s.adapter_mv << 12) ^ bm.responses);
            if (vdm.attempts != prevAtt) vdmDoneLogged = 0u;
            if (peridot_xm_vdm_is_active(&vdm)) policyFlags |= (1u << 6);
        }
        if (vdm.phase == (uint32_t)XmVdmDone && vdm.attempts > 0u) {
            if (!vdmDoneLogged || vdm.result == (uint32_t)XmVdmResOk) {
                lastWallVdm = vdm;
                hasLastWallVdm = 1u;
                if (!vdmDoneLogged) {
                    vdmDoneLogged = 1u;
                    if (vdm.result == (uint32_t)XmVdmResOk) policyFlags |= (1u << 9);
                    IOLog("F527 VDM: res=%u att=%u ui=%u dr=%u cci=0x%x st=0x%x pdo2=0x%x svid=0x%04x aid=0x%08x auth=%u err=0x%x\n",
                          vdm.result, vdm.attempts, vdm.ucsi_inited, vdm.dr_swapped, vdm.ucsi_cci,
                          vdm.pd_state, vdm.pdo2, vdm.adapter_svid, vdm.adapter_id, vdm.pd_auth, vdm.last_err);
                    bm.refresh_pending = 1u;
                    bm.urgent_refresh = 1u;
                }
            }
        }

        // 7. Two-phase APSD rerun pulse after USB2 PHY release on a misdetected wall charger
        if (apsdSuspendMs != 0 && now >= apsdSuspendMs + 200ULL) {
            apsdSuspendMs = 0;
            (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                              PERIDOT_XM_PROP_INPUT_SUSPEND, 0);
            bm.refresh_pending = 1u;
            policyFlags |= (1u << 8);
        }
        if (s.external && !apsdRerunDone && apsdSuspendMs == 0 && peridot_usb_take_apsd_rerun_hint &&
            peridot_usb_take_apsd_rerun_hint()) {
            apsdRerunDone = true;
            if (s.usb_adap_type == PERIDOT_USB_TYPE_SDP ||
                s.usb_adap_type == PERIDOT_USB_TYPE_FLOAT ||
                s.usb_adap_type == PERIDOT_USB_TYPE_UNKNOWN) {
                (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                                  PERIDOT_XM_PROP_INPUT_SUSPEND, 1);
                apsdSuspendMs = now ? now : 1ULL;
                policyFlags |= (1u << 7);
            }
        }
    }

    void publish(const PeridotBattmgrSnapshot &s) {
        const uint32_t adapFamily = s.external ? adapterFamilyForType(s.usb_adap_type, s.usb_real_type) : 0u;
        int32_t adapMv = (s.adapter_mv > 0) ? s.adapter_mv : ((s.adapter_vmax_mv > 0) ? s.adapter_vmax_mv : 5000);
        int32_t adapMa = (s.adapter_ma > 0) ? s.adapter_ma : ((s.adapter_imax_ma > 0) ? s.adapter_imax_ma : 500);
        int32_t adapWatts = (s.xm_power_max > 0) ? s.xm_power_max : ((adapMv * adapMa) / 1000000);
        if (s.external && adapWatts < 2) adapWatts = 2;

        setBatteryInstalled(s.present != 0);
        setExternalConnected(s.external != 0);
        setExternalChargeCapable(s.external != 0);
        setIsCharging(s.charging != 0);
        setAtWarnLevel(s.percent <= 20 && !s.external);
        setAtCriticalLevel(s.percent <= 5 && !s.external);
        setBoolProp("AppleRawExternalConnected", s.external != 0);
        setCurrentCapacity(s.percent);
        setMaxCapacity(100);
        setVoltage(s.voltage_mv);
        setAmperage(s.current_ma);
        setCycleCount(s.cycles);
        setAdapterInfo(adapFamily);
        setTimeRemaining((s.charging && s.time_to_full_m >= 0) ? s.time_to_full_m : 0xffff);

        setBoolProp("FullyCharged", s.full != 0);
        setNumProp("InstantAmperage", s.current_ma);
        setNumProp("Temperature", s.temperature);
        if (s.current_mah > 0) setNumProp("AppleRawCurrentCapacity", s.current_mah);
        if (s.full_mah > 0) {
            setNumProp("AppleRawMaxCapacity", s.full_mah);
            setNumProp("NominalChargeCapacity", s.full_mah);
        }
        if (s.design_mah > 0) setNumProp("DesignCapacity", s.design_mah);
        if (s.time_to_full_m >= 0) setNumProp("AvgTimeToFull", s.time_to_full_m);

        OSDictionary *adapter = OSDictionary::withCapacity(6);
        if (adapter) {
            OSNumber *family = OSNumber::withNumber(static_cast<unsigned long long>(adapFamily), 32);
            if (family) { adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, family); family->release(); }
            if (s.external) {
                OSNumber *w  = OSNumber::withNumber(static_cast<unsigned long long>(adapWatts), 32);
                OSNumber *mv = OSNumber::withNumber(static_cast<unsigned long long>(adapMv), 32);
                OSNumber *ma = OSNumber::withNumber(static_cast<unsigned long long>(adapMa), 32);
                if (w)  { adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w); w->release(); }
                if (mv) { adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv); mv->release(); }
                if (ma) { adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma); ma->release(); }
                adapter->setObject("IsWireless", kOSBooleanFalse);
                const char *desc = (s.usb_adap_type >= PERIDOT_USB_TYPE_PD &&
                                    s.usb_adap_type <= PERIDOT_USB_TYPE_PD_PPS) ? "pd charger" : "usb charger";
                OSString *dstr = OSString::withCString(desc);
                if (dstr) { adapter->setObject("Description", dstr); dstr->release(); }
            }
            const OSSymbol *key = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
            if (key) {
                setPSProperty(key, adapter);
                key->release();
            }
            adapter->release();
        }

        // Update legacy BATT telemetry
        native_battery_stats[1]  = s.percent;
        native_battery_stats[2]  = s.voltage_mv;
        native_battery_stats[3]  = s.current_ma;
        native_battery_stats[4]  = s.temperature;
        native_battery_stats[5]  = (s.present ? 1 : 0) |
                                   ((s.external ? 1 : 0) << 1) |
                                   ((s.charging ? 1 : 0) << 2) |
                                   ((s.full ? 1 : 0) << 3) |
                                   ((bm.notified ? 1 : 0) << 4);
        native_battery_stats[10] = s.usb_adap_type;
        native_battery_stats[11] = s.full_mah;
        native_battery_stats[12] = s.design_mah;
        native_battery_stats[13] = s.cycles;

        // Update f250 CHG telemetry (unified with PeridotUsbSerial)
        native_charger_stats[0]  = s.adapter_mv;
        native_charger_stats[1]  = s.adapter_ma;
        native_charger_stats[2]  = s.adapter_icl_ma;
        native_charger_stats[3]  = s.usb_adap_type;
        native_charger_stats[4]  = s.usb_real_type;
        native_charger_stats[5]  = s.xm_auth;
        native_charger_stats[6]  = s.xm_bap;
        native_charger_stats[7]  = s.xm_pd_verified;
        native_charger_stats[8]  = s.xm_fastchg;
        native_charger_stats[9]  = s.xm_power_max;
        native_charger_stats[10] = s.xm_apdo_max;
        native_charger_stats[11] = s.batt_ccl;
        native_charger_stats[12] = s.batt_fcc_ma;
        native_charger_stats[13] = static_cast<int32_t>((bm.set_ok & 0xffffu) | ((bm.set_err & 0xffffu) << 16));
        native_charger_stats[14] = static_cast<int32_t>(policyFlags);
        native_charger_stats[15] = s.xm_input_susp;

        // Latch wall / high-power charger telemetry with peak-hold (PERIDOT_F251_BATT_UI_WALL_FIX):
        // Never match adap==0 (UNKNOWN) during PC cable plug-in transient, and never overwrite
        // steady-state wall peak with a dying unplug sample.
        bool isRealWallType = false;
        const bool isWallSample = isWallChargerSample527(s, &isRealWallType);
        if (isWallSample) {
            const int32_t sampleMw = (s.adapter_mv > 0 && s.adapter_ma > 0)
                                         ? static_cast<int32_t>((static_cast<int64_t>(s.adapter_mv) * s.adapter_ma) / 1000LL)
                                         : 0;
            const bool freshStart = wallSessionFresh &&
                                    (s.adapter_ma >= 300 || s.current_ma > 0 || s.adapter_mv >= 5500 ||
                                     s.xm_power_max > 0 || s.xm_apdo_max > 0 || isRealWallType);
            if (!wallLatched || freshStart || sampleMw >= wallPeakMw || s.current_ma > wallPeakMa) {
                if (freshStart) {
                    wallSessionFresh = false;
                    wallPeakMw = sampleMw;
                    wallPeakMa = s.current_ma;
                } else {
                    if (sampleMw > wallPeakMw) wallPeakMw = sampleMw;
                    if (s.current_ma > wallPeakMa) wallPeakMa = s.current_ma;
                }
                wallLatched = true;
                native_wall_charger_stats[0]  = s.adapter_mv;
            native_wall_charger_stats[1]  = s.adapter_ma;
            native_wall_charger_stats[2]  = s.adapter_icl_ma;
            native_wall_charger_stats[3]  = s.current_ma;
            native_wall_charger_stats[4]  = s.usb_adap_type;
            native_wall_charger_stats[5]  = s.usb_real_type;
            native_wall_charger_stats[6]  = s.xm_real_type;
            native_wall_charger_stats[7]  = s.xm_fastchg;
            native_wall_charger_stats[8]  = s.xm_power_max;
            native_wall_charger_stats[9]  = s.xm_apdo_max;
            native_wall_charger_stats[10] = (s.xm_auth & 0xf) | ((s.xm_bap & 0xf) << 4) |
                                            ((s.xm_pd_verified & 0xf) << 8) | ((s.xm_input_susp & 0xf) << 12);
            native_wall_charger_stats[11] = s.batt_ccl;
            native_wall_charger_stats[12] = s.batt_fcc_ma;
            native_wall_charger_stats[13] = s.temperature;
                native_wall_charger_stats[14] = s.adapter_vmax_mv;
                native_wall_charger_stats[15] = s.adapter_imax_ma;
            }
        }

        if (peridot_usb_notify_charger) {
            peridot_usb_notify_charger(s.external, s.usb_adap_type, s.usb_real_type);
        }

        if (bm.responses > 0u) {
            const uint64_t now = nowMs();
            const bool dispOff = (&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
            int32_t dMa = s.current_ma - lastPubMa; if (dMa < 0) dMa = -dMa;
            int32_t dMv = s.voltage_mv - lastPubMv; if (dMv < 0) dMv = -dMv;
            const bool stateChanged = !published ||
                                      s.percent != lastPubPct ||
                                      s.external != lastPubExt ||
                                      s.charging != lastPubChg ||
                                      s.full != lastPubFull ||
                                      s.usb_adap_type != lastPubAdap;
            /* PERIDOT_F305_BATT_STANDBY_THROTTLE: ignore current/voltage ripple while screen off
             * so Dynamic Island charging UI does not enter a feedback loop; broadcast on real state change or 60s. */
            const bool changed = stateChanged ||
                                 (dispOff ? ((now - lastStatusUpdateMs) >= 60000ULL)
                                          : (dMa >= 50 || dMv >= 25 || (now - lastStatusUpdateMs) >= 10000ULL));
            if (changed) {
                lastStatusUpdateMs = now;
                lastPubPct  = s.percent;
                lastPubExt  = s.external;
                lastPubChg  = s.charging;
                lastPubFull = s.full;
                lastPubAdap = s.usb_adap_type;
                lastPubMa   = s.current_ma;
                lastPubMv   = s.voltage_mv;
                __atomic_fetch_add(&native_battery_upd_cnt, 1u, __ATOMIC_RELAXED);
                updateStatus();
            }
            if (!published) {
                published = true;
                registerService();
                native_battery_stats[0] = 4;
                IOLog("PeridotBattery: online %d%% %dmV %dmA temp=%d.%02dC ext=%d chg=%d vbus=%dmV ibus=%dmA type=%d/%d auth=%d\n",
                      s.percent, s.voltage_mv, s.current_ma,
                      s.temperature / 100, (s.temperature < 0 ? -s.temperature : s.temperature) % 100,
                      s.external, s.charging, s.adapter_mv, s.adapter_ma,
                      s.usb_adap_type, s.usb_real_type, s.xm_auth);
            }
        }
    }

    void updateCounters() {
        native_battery_stats[6]  = static_cast<int32_t>(bm.cycles_done);
        native_battery_stats[7]  = static_cast<int32_t>(bm.responses);
        native_battery_stats[8]  = static_cast<int32_t>((bm.timeouts & 0xffffu) | ((bm.errors & 0xffffu) << 16));
        native_battery_stats[9]  = static_cast<int32_t>(bm.notifications);
        native_battery_stats[14] = static_cast<int32_t>((dropped & 0xffffu) |
                                                        ((ignored & 0xffffu) << 16));
    }

    void workerLoop() {
        uint32_t lastCycles = 0u;
        uint64_t lastPublishMs = 0ULL;
        int lastExternal = 0;

        for (;;) {
            if (__atomic_exchange_n(&channelChanged, 0u, __ATOMIC_ACQ_REL)) {
                const bool up = __atomic_load_n(&channelUp, __ATOMIC_ACQUIRE) != 0u;
                if (up && !wasUp) {
                    native_battery_stats[0] = published ? 4 : 3;
                    peridot_battmgr_init(&bm, &PeridotBattery::sendRaw, this);
                    peridot_xm_vdm_init(&vdm, &PeridotBattery::sendRaw, this);
                    vdmDoneLogged = 0u;
                    initSetSent = false;
                    lastAuthSetMs = 0;
                    lastBapSetMs = 0;
                    lastCclSetMs = 0;
                    lastIclSetMs = 0;
                    lastPdVerSetMs = 0;
                    lastUnsuspSetMs = 0;
                    apsdRerunDone = false;
                    apsdSuspendMs = 0;
                    iclTries = 0u;
                    pdVerTries = 0u;
                }
                if (!up && wasUp) {
                    peridot_battmgr_init(&bm, &PeridotBattery::sendRaw, this);
                    peridot_xm_vdm_init(&vdm, &PeridotBattery::sendRaw, this);
                }
                wasUp = up;
            }

            // Drain RX ring
            for (;;) {
                uint8_t data[kMaxMsgBytes];
                uint32_t length = 0u;
                IOSimpleLockLock(ringLock);
                if (ringCount) {
                    MsgSlot &slot = ring[ringHead];
                    length = slot.length;
                    memcpy(data, slot.data, length);
                    ringHead = (ringHead + 1u) % kRingSlots;
                    ringCount--;
                }
                IOSimpleLockUnlock(ringLock);
                if (!length) break;
                if (peridot_xm_vdm_rx(&vdm, data, length) == 0) {
                    if (peridot_battmgr_rx(&bm, data, length) == 0) {
                        ignored++;
                    }
                }
            }

            const bool dispOff = (&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
            /* PERIDOT_F305_BATT_STANDBY_THROTTLE: cut ADSP GLINK polling by 85% while screen off (PHY kick handles hotplug) */
            const uint32_t pollMs = dispOff ? (lastExternal == 0 ? 15000u : 5000u) : 800u;
            native_battery_poll_ms = pollMs;

            if (wasUp) {
                const uint64_t now = nowMs();
                if (__atomic_exchange_n(&kickRefresh, 0u, __ATOMIC_ACQ_REL) != 0u) {
                    bm.urgent_refresh = 1u;
                    bm.refresh_pending = 1u;
                }
                if (peridot_xm_vdm_is_active(&vdm)) {
                    if (!bm.inflight) (void)peridot_xm_vdm_step(&vdm, now);
                    if (!vdm.sub_wait) (void)peridot_battmgr_step(&bm, now, pollMs, 250u);
                } else {
                    (void)peridot_battmgr_step(&bm, now, pollMs, 250u);
                }
                updateCounters();

                bool fastPower = (bm.power_changed != 0u);
                if (fastPower || bm.cycles_done != lastCycles ||
                    (bm.responses > 0u && (now - lastPublishMs) >= (dispOff ? 5000ULL : 1500ULL))) {
                    bm.power_changed = 0u;
                    lastCycles = bm.cycles_done;
                    lastPublishMs = now;
                    PeridotBattmgrSnapshot snap;
                    peridot_battmgr_snapshot(&bm, &snap);
                    if (snap.valid) {
                        lastExternal = snap.external;
                        applyFastChargePolicy(now, snap);
                        (void)peridot_battmgr_step(&bm, now, pollMs, 250u);
                        publish(snap);
                    }
                }
            }

            if (wasUp && apsdSuspendMs != 0 && nowMs() >= apsdSuspendMs + 200ULL) {
                apsdSuspendMs = 0;
                (void)peridot_battmgr_enqueue_set(&bm, PERIDOT_BATTMGR_OP_XM_SET,
                                                  PERIDOT_XM_PROP_INPUT_SUSPEND, 0);
                bm.refresh_pending = 1u;
                bm.urgent_refresh = 1u;
                policyFlags |= (1u << 8);
                (void)peridot_battmgr_step(&bm, nowMs(), pollMs, 250u);
            }
            const bool busy = wasUp && (bm.inflight || bm.set_head != bm.set_tail || bm.refresh_pending || bm.urgent_refresh || apsdSuspendMs != 0 || peridot_xm_vdm_is_active(&vdm));
            const uint32_t idleWaitMs = dispOff ? 1000u : 150u;
            waitWorker(busy ? 5u : idleWaitMs);
        }
    }

    static void workerEntry(void *arg, wait_result_t) {
        PeridotBattery *self = static_cast<PeridotBattery *>(arg);
        self->workerLoop();
    }

public:
    void requestImmediateRefresh() {
        __atomic_store_n(&kickRefresh, 1u, __ATOMIC_RELEASE);
        wakeWorker(kEvRx);
    }

    bool startBattery() {
        uint32_t fastArg = 1u;
        if (PE_parse_boot_argn("peridot-chg-fast", &fastArg, sizeof(fastArg))) {
            fastChgEnabled = (fastArg != 0u) ? 1u : 0u;
        }
        peridot_battmgr_init(&bm, &PeridotBattery::sendRaw, this);
        peridot_xm_vdm_init(&vdm, &PeridotBattery::sendRaw, this);
        memset(&lastWallVdm, 0, sizeof(lastWallVdm));
        ringLock = IOSimpleLockAlloc();
        if (!ringLock) return false;

        /* Register the ADSP channel BEFORE starting the worker thread: a channel
         * failure must not leave a running worker thread behind (PeridotAdspProbe
         * has no channel unregister API). Callbacks stay inert until the channel
         * reports up, and ringLock is already valid. */
        native_battery_stats[0] = 2;
        const PeridotAdspClient client = { &PeridotBattery::dspState, &PeridotBattery::dspReceive };
        channel = peridot_adsp_channel("PMIC_RTR_ADSP_APPS", 1024u, 4u, 0, &client, this);
        if (!channel) {
            native_battery_stats[0] = -3;
            return false;
        }

        retain(); // held for the lifetime of the worker thread (and the registered ADSP client context)
        thread_t t = nullptr;
        if (kernel_thread_start(&PeridotBattery::workerEntry, this, &t) != KERN_SUCCESS || !t) {
            /* The ADSP client table still points at this object; keep the reference so
             * the (inert) callbacks remain valid even though no worker is running. */
            native_battery_stats[0] = -4;
            return false;
        }
        thread_deallocate(t);
        return true;
    }
    uint32_t formatVdmStatus(char *buf, uint32_t cap) const {
        if (!buf || cap < 32u) return 0u;
        const PeridotXmVdm &cur = (vdm.phase != (uint32_t)XmVdmIdle || !hasLastWallVdm) ? vdm : lastWallVdm;
        const int n = snprintf(buf, cap,
            "F527 VDM: ph=%u res=%u att=%u ui=%u dr=%u cci=0x%x st=0x%x pdo2=0x%x svid=0x%04x aid=0x%08x auth=%u uvdm=%u c123=%u/%u/%u txrx=%u/%u err=0x%x latch=%u",
            cur.phase, cur.result, cur.attempts, cur.ucsi_inited, cur.dr_swapped, cur.ucsi_cci,
            cur.pd_state, cur.pdo2, cur.adapter_svid, cur.adapter_id, cur.pd_auth,
            cur.uvdm_state, cur.cmd1_val, cur.cmd2_val, cur.cmd3_val,
            cur.tx_cnt, cur.rx_cnt, cur.last_err, hasLastWallVdm);
        return (n > 0) ? ((uint32_t)n < cap ? (uint32_t)n : cap - 1u) : 0u;
    }
};

OSDefineMetaClassAndStructors(PeridotBattery, IOPMPowerSource)

extern "C" void peridot_battery_start(void) {
    PeridotBattery *battery = OSTypeAlloc(PeridotBattery);
    if (!battery || !battery->init() || !battery->attach(IOService::getPlatform())) {
        if (battery) battery->release();
        native_battery_stats[0] = -1;
        return;
    }
    if (!battery->startBattery()) {
        if (native_battery_stats[0] > 0) native_battery_stats[0] = -native_battery_stats[0] - 1;
        else if (native_battery_stats[0] == 0) native_battery_stats[0] = -1;
        battery->detach(IOService::getPlatform());
        battery->release();
        return;
    }
    gPeridotBatteryInst = battery;
    battery->release(); // platform attachment retains the service
}

extern "C" void peridot_battery_kick_refresh(void) {
    PeridotBattery *b = gPeridotBatteryInst;
    if (b) b->requestImmediateRefresh();
}

extern "C" uint32_t peridot_battery_vdm_status_text(char *buf, uint32_t cap) {
    PeridotBattery *b = gPeridotBatteryInst;
    return b ? b->formatVdmStatus(buf, cap) : 0u;
}
