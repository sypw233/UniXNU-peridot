/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F249_FAST_CHARGE: Qualcomm PMIC GLINK battmgr protocol + Xiaomi XM/USB/BATT SET queue. */
#include "PeridotBattmgr.h"
#include <string.h>

namespace {

struct PmicGlinkHdr {
    uint32_t owner;
    uint32_t type;
    uint32_t opcode;
};

struct PropSpec {
    uint32_t opcode;
    uint32_t prop_id;
    uint32_t battery_id;
};

static const PropSpec kProps[PbBmPropCount] = {
    { PERIDOT_BATTMGR_OP_USB_GET,  0u,    0u }, /* PbBmUsbOnline */
    { PERIDOT_BATTMGR_OP_USB_GET,  1u,    0u }, /* PbBmUsbVoltage */
    { PERIDOT_BATTMGR_OP_BATT_GET, 0u,    0u }, /* PbBmStatus */
    { PERIDOT_BATTMGR_OP_USB_GET,  7u,    0u }, /* PbBmUsbType (USB_ADAP_TYPE) */
    { PERIDOT_BATTMGR_OP_USB_GET,  11u,   0u }, /* PbBmUsbRealType (USB_REAL_TYPE) */
    { PERIDOT_BATTMGR_OP_BATT_GET, 2u,    0u }, /* PbBmPresent */
    { PERIDOT_BATTMGR_OP_BATT_GET, 4u,    0u }, /* PbBmCapacity */
    { PERIDOT_BATTMGR_OP_BATT_GET, 7u,    0u }, /* PbBmVoltage */
    { PERIDOT_BATTMGR_OP_BATT_GET, 9u,    0u }, /* PbBmCurrent */
    { PERIDOT_BATTMGR_OP_BATT_GET, 13u,   0u }, /* PbBmTemp */
    { PERIDOT_BATTMGR_OP_BATT_GET, 15u,   0u }, /* PbBmChargeCounter */
    { PERIDOT_BATTMGR_OP_BATT_GET, 16u,   0u }, /* PbBmCycleCount */
    { PERIDOT_BATTMGR_OP_BATT_GET, 17u,   0u }, /* PbBmChargeFullDesign */
    { PERIDOT_BATTMGR_OP_BATT_GET, 18u,   0u }, /* PbBmChargeFull */
    { PERIDOT_BATTMGR_OP_BATT_GET, 20u,   0u }, /* PbBmTimeToFull (TIME_TO_FULL_AVG) */
    { PERIDOT_BATTMGR_OP_BATT_GET, 10u,   0u }, /* PbBmBattCcl (CHARGE_CONTROL_LIMIT) */
    { PERIDOT_BATTMGR_OP_BATT_GET, 12u,   0u }, /* PbBmBattFcc (CONSTANT_CHARGE_CURRENT) */
    { PERIDOT_BATTMGR_OP_USB_GET,  2u,    0u }, /* PbBmUsbVoltMax */
    { PERIDOT_BATTMGR_OP_USB_GET,  3u,    0u }, /* PbBmUsbCurrent */
    { PERIDOT_BATTMGR_OP_USB_GET,  4u,    0u }, /* PbBmUsbCurrMax */
    { PERIDOT_BATTMGR_OP_USB_GET,  5u,    0u }, /* PbBmUsbIcl */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x04u, 0u }, /* PbBmXmAuth */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x05u, 0u }, /* PbBmXmBap */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x08u, 0u }, /* PbBmXmRealType */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x1fu, 0u }, /* PbBmXmPdVerified */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x35u, 0u }, /* PbBmXmInputSusp */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x36u, 0u }, /* PbBmXmFastchg */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x3cu, 0u }, /* PbBmXmApdoMax */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x3du, 0u }, /* PbBmXmPowerMax */
    { PERIDOT_BATTMGR_OP_XM_GET,   0x71u, 0u }, /* PbBmXmTypecMode */
};

static inline uint32_t readU32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void writeU32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int sendNotifyEnable(PeridotBattmgr *bm) {
    uint8_t msg[28];
    memset(msg, 0, sizeof(msg));
    writeU32(msg + 0, PERIDOT_BATTMGR_OWNER);
    writeU32(msg + 4, PERIDOT_BATTMGR_TYPE_NOTIFY);
    writeU32(msg + 8, PERIDOT_BATTMGR_OP_NOTIFY_EN);
    /* battery_id = 0, delay_ms = 0, condition = 0, value = 0 */
    return bm->send ? bm->send(bm->send_ctx, msg, sizeof(msg)) : -1;
}

static int sendPropGet(PeridotBattmgr *bm, uint32_t idx) {
    const PropSpec &sp = kProps[idx];
    uint8_t msg[24];
    memset(msg, 0, sizeof(msg));
    writeU32(msg + 0, PERIDOT_BATTMGR_OWNER);
    writeU32(msg + 4, PERIDOT_BATTMGR_TYPE_REQ);
    writeU32(msg + 8, sp.opcode);
    writeU32(msg + 12, sp.battery_id);
    writeU32(msg + 16, sp.prop_id);
    writeU32(msg + 20, 0u);
    return bm->send ? bm->send(bm->send_ctx, msg, sizeof(msg)) : -1;
}

static int sendPropSet(PeridotBattmgr *bm, const PeridotBattmgrSetReq &r) {
    uint8_t msg[24];
    memset(msg, 0, sizeof(msg));
    writeU32(msg + 0, PERIDOT_BATTMGR_OWNER);
    writeU32(msg + 4, PERIDOT_BATTMGR_TYPE_REQ);
    writeU32(msg + 8, r.opcode);
    writeU32(msg + 12, 0u); /* battery_id */
    writeU32(msg + 16, r.prop_id);
    writeU32(msg + 20, (uint32_t)r.value);
    return bm->send ? bm->send(bm->send_ctx, msg, sizeof(msg)) : -1;
}

} /* namespace */

extern "C" void peridot_battmgr_init(PeridotBattmgr *bm, PeridotBattmgrSendFn send, void *send_ctx) {
    memset(bm, 0, sizeof(*bm));
    bm->send = send;
    bm->send_ctx = send_ctx;
    bm->refresh_pending = 1u;
}

extern "C" void peridot_battmgr_reset(PeridotBattmgr *bm) {
    PeridotBattmgrSendFn send = bm->send;
    void *ctx = bm->send_ctx;
    uint32_t cyc = bm->cycles_done;
    uint32_t rsp = bm->responses;
    uint32_t tmo = bm->timeouts;
    uint32_t err = bm->errors;
    uint32_t ntf = bm->notifications;
    uint32_t sok = bm->set_ok;
    uint32_t ser = bm->set_err;
    memset(bm, 0, sizeof(*bm));
    bm->send = send;
    bm->send_ctx = ctx;
    bm->refresh_pending = 1u;
    bm->cycles_done = cyc;
    bm->responses = rsp;
    bm->timeouts = tmo;
    bm->errors = err;
    bm->notifications = ntf;
    bm->set_ok = sok;
    bm->set_err = ser;
}

extern "C" int peridot_battmgr_enqueue_set(PeridotBattmgr *bm, uint32_t opcode, uint32_t prop_id, int32_t value) {
    if (!bm) return -1;
    /* Deduplicate identical pending entry in queue */
    for (uint32_t i = bm->set_tail; i != bm->set_head; i = (i + 1u) % PERIDOT_BATTMGR_SET_Q_CAP) {
        if (bm->set_q[i].opcode == opcode && bm->set_q[i].prop_id == prop_id) {
            bm->set_q[i].value = value;
            return 0;
        }
    }
    uint32_t nxt = (bm->set_head + 1u) % PERIDOT_BATTMGR_SET_Q_CAP;
    if (nxt == bm->set_tail) return -1;
    bm->set_q[bm->set_head].opcode = opcode;
    bm->set_q[bm->set_head].prop_id = prop_id;
    bm->set_q[bm->set_head].value = value;
    bm->set_head = nxt;
    return 0;
}

extern "C" int peridot_battmgr_step(PeridotBattmgr *bm, uint64_t now_ms,
                                    uint32_t poll_interval_ms, uint32_t timeout_ms) {
    if (!bm || !bm->send) return 0;

    if (bm->inflight) {
        if (now_ms >= bm->inflight_since_ms + (uint64_t)timeout_ms) {
            bm->timeouts++;
            if (bm->inflight_is_set) {
                bm->set_err++;
                bm->inflight = 0u;
                bm->inflight_is_set = 0u;
            } else {
                bm->inflight = 0u;
                bm->next_prop++;
                if (bm->next_prop >= (uint32_t)PbBmPropCount) {
                    bm->next_prop = 0u;
                    bm->last_cycle_ms = now_ms;
                    bm->cycles_done++;
                }
            }
        } else {
            return 0;
        }
    }

    if (!bm->notified) {
        if (sendNotifyEnable(bm) == 0) {
            bm->notified = 1u;
            return 1;
        }
        return -1;
    }

    /* Priority: drain queued SET requests immediately between GETs */
    if (bm->set_tail != bm->set_head) {
        PeridotBattmgrSetReq r = bm->set_q[bm->set_tail];
        bm->set_tail = (bm->set_tail + 1u) % PERIDOT_BATTMGR_SET_Q_CAP;
        if (sendPropSet(bm, r) == 0) {
            bm->inflight = 1u;
            bm->inflight_is_set = 1u;
            bm->inflight_op = r.opcode;
            bm->inflight_id = r.prop_id;
            bm->inflight_since_ms = now_ms;
            return 1;
        }
        bm->set_err++;
        return -1;
    }

    /* PERIDOT_F250_CHG_FIX: stamp last_cycle_ms on normal cycle completion so poll_interval_ms sleeps cleanly */
    if (bm->cycle_just_done) {
        bm->cycle_just_done = 0u;
        bm->last_cycle_ms = now_ms;
    }

    if (bm->urgent_refresh) {
        bm->urgent_refresh = 0u;
        bm->refresh_pending = 1u;
        bm->next_prop = 0u;
    }
    if (bm->next_prop == 0u && !bm->refresh_pending) {
        if (bm->cycles_done > 0u && now_ms < bm->last_cycle_ms + (uint64_t)poll_interval_ms) {
            return 0;
        }
        bm->refresh_pending = 1u;
    }

    if (bm->next_prop < (uint32_t)PbBmPropCount) {
        uint32_t idx = bm->next_prop;
        if (sendPropGet(bm, idx) == 0) {
            bm->inflight = 1u;
            bm->inflight_is_set = 0u;
            bm->inflight_prop = idx;
            bm->inflight_op = kProps[idx].opcode;
            bm->inflight_id = kProps[idx].prop_id;
            bm->inflight_since_ms = now_ms;
            return 1;
        }
        return -1;
    }
    return 0;
}

extern "C" int peridot_battmgr_rx(PeridotBattmgr *bm, const uint8_t *data, uint32_t length) {
    if (!bm || !data || length < 12u) return 0;

    PmicGlinkHdr hdr;
    hdr.owner = readU32(data + 0);
    hdr.type = readU32(data + 4);
    hdr.opcode = readU32(data + 8);
    if (hdr.owner != PERIDOT_BATTMGR_OWNER) return 0;

    if (hdr.opcode == PERIDOT_BATTMGR_OP_NOTIFY) {
        bm->notifications++;
        bm->refresh_pending = 1u;
        bm->urgent_refresh = 1u;
        return 2;
    }

    if (hdr.opcode == PERIDOT_BATTMGR_OP_BATT_SET ||
        hdr.opcode == PERIDOT_BATTMGR_OP_USB_SET ||
        hdr.opcode == PERIDOT_BATTMGR_OP_XM_SET) {
        int32_t rc = 0;
        if (length >= 24u) rc = (int32_t)readU32(data + 20);
        else if (length >= 16u) rc = (int32_t)readU32(data + 12);
        if (rc == 0) bm->set_ok++;
        else bm->set_err++;
        if (bm->inflight && bm->inflight_is_set && hdr.opcode == bm->inflight_op) {
            bm->inflight = 0u;
            bm->inflight_is_set = 0u;
        }
        return 1;
    }

    if (hdr.opcode != PERIDOT_BATTMGR_OP_BATT_GET &&
        hdr.opcode != PERIDOT_BATTMGR_OP_USB_GET &&
        hdr.opcode != PERIDOT_BATTMGR_OP_XM_GET) {
        return 0;
    }
    if (length < 20u) return 0;

    uint32_t prop_id = readU32(data + 12);
    int32_t val = (int32_t)readU32(data + 16);
    int32_t rc = (length >= 24u) ? (int32_t)readU32(data + 20) : 0;

    int matched = -1;
    if (bm->inflight && !bm->inflight_is_set) {
        const PropSpec &sp = kProps[bm->inflight_prop];
        if (sp.opcode == hdr.opcode && sp.prop_id == prop_id) {
            matched = (int)bm->inflight_prop;
        }
    }
    if (matched < 0) {
        for (uint32_t i = 0; i < (uint32_t)PbBmPropCount; ++i) {
            if (kProps[i].opcode == hdr.opcode && kProps[i].prop_id == prop_id) {
                matched = (int)i;
                break;
            }
        }
    }
    if (matched < 0) return 0;

    bm->responses++;
    if (rc == 0) {
        int had = ((bm->valid >> (uint32_t)matched) & 1u) != 0u;
        int32_t prev = bm->value[matched];
        bm->value[matched] = val;
        bm->valid |= (1u << (uint32_t)matched);
        if (matched == (int)PbBmUsbVoltage) {
            int wasVbus = had && (prev >= 3800000);
            int nowVbus = (val >= 3800000);
            if (!had || wasVbus != nowVbus) bm->power_changed = 1u;
        } else if (matched <= (int)PbBmUsbRealType && (!had || prev != val)) {
            bm->power_changed = 1u;
        }
    } else {
        bm->errors++;
    }

    if (bm->inflight && !bm->inflight_is_set && (uint32_t)matched == bm->inflight_prop) {
        bm->inflight = 0u;
        bm->next_prop++;
        if (bm->next_prop >= (uint32_t)PbBmPropCount) {
            bm->next_prop = 0u;
            bm->refresh_pending = 0u;
            bm->cycles_done++;
            bm->cycle_just_done = 1u;
        }
    }
    return 1;
}

extern "C" void peridot_battmgr_snapshot(const PeridotBattmgr *bm, PeridotBattmgrSnapshot *s) {
    memset(s, 0, sizeof(*s));
    s->time_to_full_m = -1;
    if (!bm) return;

    s->valid_mask = bm->valid;
    auto has = [&](PeridotBattmgrProp p) -> bool {
        return ((bm->valid >> (uint32_t)p) & 1u) != 0u;
    };
    auto val = [&](PeridotBattmgrProp p) -> int32_t {
        return has(p) ? bm->value[p] : 0;
    };

    if (!has(PbBmCapacity) && !has(PbBmVoltage)) return;
    s->valid = 1;
    s->present = has(PbBmPresent) ? (val(PbBmPresent) != 0) : 1;

    int raw_cap = has(PbBmCapacity) ? val(PbBmCapacity) : 5000;
    if (raw_cap < 0) raw_cap = 0;
    int pct = (raw_cap > 100) ? ((raw_cap + 50) / 100) : raw_cap;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s->percent = pct;

    s->design_mah = (has(PbBmChargeFullDesign) && val(PbBmChargeFullDesign) > 0)
                        ? (val(PbBmChargeFullDesign) / 1000) : 5000;
    s->full_mah = (has(PbBmChargeFull) && val(PbBmChargeFull) > 0)
                      ? (val(PbBmChargeFull) / 1000) : s->design_mah;
    if (has(PbBmChargeCounter) && val(PbBmChargeCounter) > 0) {
        s->current_mah = val(PbBmChargeCounter) / 1000;
        if (s->current_mah > s->full_mah) s->current_mah = s->full_mah;
    } else {
        s->current_mah = (s->full_mah * s->percent) / 100;
    }

    s->voltage_mv = has(PbBmVoltage) ? (val(PbBmVoltage) / 1000) : 3800;
    /* PERIDOT_F249_FAST_CHARGE: ADSP BATT_CURR_NOW is +discharge / -charge;
     * IOKit IOPMPowerSource convention is +charge / -discharge. */
    s->current_ma = has(PbBmCurrent) ? (-(val(PbBmCurrent)) / 1000) : 0;
    s->temperature = has(PbBmTemp) ? val(PbBmTemp) : 2500;
    s->cycles = (has(PbBmCycleCount) && val(PbBmCycleCount) >= 0) ? val(PbBmCycleCount) : 0;

    int status = has(PbBmStatus) ? val(PbBmStatus) : 0;
    int usb_on = has(PbBmUsbOnline) ? (val(PbBmUsbOnline) != 0) : 0;
    int vbus_mv = has(PbBmUsbVoltage) ? (val(PbBmUsbVoltage) / 1000) : 0;
    int vbus_present = (vbus_mv >= 3800);
    /* Linux power_supply_status: 1=CHARGING, 2=DISCHARGING, 3=NOT_CHARGING, 4=FULL */
    s->full = (status == 4) || ((usb_on || vbus_present) && s->percent >= 100 && status != 2);
    s->charging = ((status == 1) || (vbus_present && status != 2)) && !s->full;
    s->external = usb_on || vbus_present || s->charging || s->full;

    if (has(PbBmTimeToFull) && val(PbBmTimeToFull) > 0 && s->charging) {
        int mins = (val(PbBmTimeToFull) + 30) / 60;
        if (mins < 1) mins = 1;
        if (mins > 6000) mins = 6000;
        s->time_to_full_m = mins;
    }

    s->adapter_mv      = has(PbBmUsbVoltage)   ? (val(PbBmUsbVoltage) / 1000)   : 0;
    s->adapter_ma      = has(PbBmUsbCurrent)   ? (val(PbBmUsbCurrent) / 1000)   : 0;
    s->adapter_vmax_mv = has(PbBmUsbVoltMax)   ? (val(PbBmUsbVoltMax) / 1000)   : 0;
    s->adapter_imax_ma = has(PbBmUsbCurrMax)   ? (val(PbBmUsbCurrMax) / 1000)   : 0;
    s->adapter_icl_ma  = has(PbBmUsbIcl)       ? (val(PbBmUsbIcl) / 1000)       : 0;
    s->usb_adap_type   = has(PbBmUsbType)      ? val(PbBmUsbType)               : 0;
    s->usb_real_type   = has(PbBmUsbRealType)  ? val(PbBmUsbRealType)           : 0;
    s->xm_real_type    = has(PbBmXmRealType)   ? val(PbBmXmRealType)            : 0;
    s->xm_auth         = has(PbBmXmAuth)       ? val(PbBmXmAuth)                : -1;
    s->xm_bap          = has(PbBmXmBap)        ? val(PbBmXmBap)                 : -1;
    s->xm_pd_verified  = has(PbBmXmPdVerified) ? val(PbBmXmPdVerified)          : -1;
    s->xm_input_susp   = has(PbBmXmInputSusp)  ? val(PbBmXmInputSusp)           : -1;
    s->xm_fastchg      = has(PbBmXmFastchg)    ? val(PbBmXmFastchg)             : 0;
    s->xm_apdo_max     = has(PbBmXmApdoMax)    ? val(PbBmXmApdoMax)             : 0;
    s->xm_power_max    = has(PbBmXmPowerMax)   ? val(PbBmXmPowerMax)            : 0;
    s->xm_typec_mode   = has(PbBmXmTypecMode)  ? val(PbBmXmTypecMode)           : 0;
    s->batt_ccl        = has(PbBmBattCcl)      ? val(PbBmBattCcl)               : -1;
    s->batt_fcc_ma     = has(PbBmBattFcc)      ? (val(PbBmBattFcc) / 1000)      : 0;
}

/* ============================================================================
 * PERIDOT_F526_XM_UCSI_INIT_VDM: Pure SHA-256 / HMAC-SHA256 + Xiaomi 67W/90W
 * UCSI PPM Init (SET_NOTIFICATION_ENABLE) + DR_SWAP + 7-step UVDM state machine
 * (0 B __DATA,__data). Verified bit-for-bit against stock HyperOS 3 peridot
 * Hexagon ADSP (ppm.c / pmic_glink.c), batterysecret, qti_battery_charger.ko,
 * and ucsi_glink.ko.
 * ============================================================================ */
namespace {

static const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

/* Stock peridot batterysecret session seeds @ 0x951c (10 x 16 bytes) */
static const uint8_t kXmSeeds[10][16] = {
    {0xd6,0xe9,0x77,0x05, 0x06,0xc7,0xf5,0xf4, 0xdf,0x7a,0x40,0x00, 0x8c,0x74,0x67,0xb8},
    {0x09,0x60,0x4e,0xb9, 0xad,0x37,0xe1,0x7b, 0xd6,0xb2,0xa4,0xf2, 0xa3,0x51,0x59,0x84},
    {0xf6,0x29,0x5c,0xe3, 0xbd,0xe8,0x67,0x8c, 0x9f,0xfe,0xab,0x61, 0x60,0x98,0xab,0xa0},
    {0xae,0x0c,0x8e,0xe9, 0xb0,0x5b,0xa2,0x33, 0x79,0x9b,0xad,0xcb, 0x9f,0xa2,0x2b,0x41},
    {0x56,0xb7,0x47,0x0c, 0x9d,0x6f,0x22,0xca, 0x00,0x3e,0x40,0x32, 0x6f,0xa7,0x7e,0xb5},
    {0x60,0x19,0xb4,0x57, 0xcd,0x77,0xfd,0x5f, 0xed,0xff,0xdc,0x3d, 0x0e,0xd0,0x61,0x06},
    {0x09,0xe4,0x7c,0x32, 0x76,0x0f,0xb2,0xfa, 0xcf,0xc5,0x84,0x3d, 0xf0,0x71,0x64,0x65},
    {0xa6,0x01,0x93,0x4c, 0x14,0x03,0xbf,0xd9, 0x55,0xeb,0xd7,0x7f, 0x50,0x9b,0xa1,0x7f},
    {0x3e,0x02,0xb4,0x4e, 0x19,0xdc,0x24,0xf4, 0x38,0xe6,0x2f,0x02, 0x6a,0xde,0x4a,0xa7},
    {0x34,0x3d,0x6b,0x41, 0xb9,0x00,0xbe,0xb4, 0xc8,0xbf,0x0e,0x8f, 0xa7,0xdf,0x8c,0x13},
};

/* Stock peridot batterysecret HMAC-SHA256 keys @ 0x95bc (10 x 32 bytes) */
static const uint8_t kXmKeys[10][32] = {
    {0x5c,0x4d,0x41,0x79,0xda,0x15,0x01,0xed,0x11,0x74,0x74,0x92,0xe2,0x60,0x83,0xd9,
     0x6b,0x8f,0xbc,0x73,0xc8,0x2e,0x7b,0xdf,0x5d,0x32,0x55,0xc2,0xa0,0x36,0xa1,0xdc},
    {0x45,0x54,0xea,0x90,0x7f,0xc3,0x25,0x0d,0x20,0x78,0xbd,0x62,0x77,0xd6,0xcf,0x0c,
     0xb8,0x23,0xe6,0x22,0x58,0xd0,0x87,0x37,0x8a,0xf2,0x9c,0x46,0x6b,0x10,0x10,0x26},
    {0x83,0xd3,0x06,0x25,0xcb,0x0f,0x7c,0xe6,0xd4,0x96,0x49,0xff,0x4c,0xfc,0xf9,0xce,
     0xbe,0x62,0x46,0x9b,0x57,0xe3,0x1b,0xa6,0x2d,0x01,0xde,0x28,0x10,0xff,0x62,0x1a},
    {0xa1,0x44,0x73,0x05,0x16,0x6b,0x4a,0x78,0x6d,0xf5,0xdd,0xd7,0x07,0xa8,0x36,0x0a,
     0x73,0x28,0xce,0xd7,0x03,0x84,0x87,0x60,0x7f,0xa2,0x11,0x28,0xa1,0x5d,0x18,0x64},
    {0xe4,0xfb,0x00,0xaf,0xd1,0x51,0x86,0xaf,0x1a,0x44,0x50,0x20,0x05,0xd3,0xd1,0xb0,
     0xb1,0xe9,0xd1,0xa6,0x36,0xa5,0x1c,0x26,0x34,0x94,0x22,0xe7,0xdb,0xad,0xc2,0x73},
    {0x46,0xb8,0xca,0xe9,0xa4,0x6a,0x32,0x54,0xee,0x55,0x12,0x82,0xcf,0x07,0xb7,0xbb,
     0x6b,0x2e,0xf1,0x2b,0xf6,0x15,0x46,0x3c,0x23,0x9b,0xb6,0x3b,0x98,0x4e,0x42,0xa9},
    {0xea,0xf4,0x5b,0x6f,0xf3,0xcc,0xce,0x76,0x9e,0x82,0xbd,0x0b,0x00,0x7b,0x69,0xc4,
     0x06,0xa6,0x6b,0x98,0xf4,0x27,0xa2,0xbb,0xe4,0x55,0xd1,0xff,0xcb,0x1e,0xcd,0xcc},
    {0xe7,0x87,0xdb,0x56,0x8b,0x7d,0x70,0x4d,0x29,0xcc,0x50,0xa2,0xbb,0x1e,0x97,0x1f,
     0x6f,0x1f,0xd7,0xfe,0x96,0x04,0xde,0xb4,0xd4,0xa1,0xa7,0xa7,0x2c,0x63,0xff,0x42},
    {0xb5,0xf7,0x04,0xa7,0x5d,0x0d,0xb5,0x4a,0x0b,0x5e,0x73,0x17,0x79,0x94,0x9b,0x32,
     0x11,0x05,0xad,0xc9,0xd5,0xc0,0x85,0x8c,0x50,0xef,0xc9,0xbf,0x92,0x89,0x2c,0xf4},
    {0xdf,0x47,0xcc,0x32,0x49,0x83,0x3b,0xde,0xfe,0xb4,0xa0,0x4a,0x25,0x74,0x89,0xfc,
     0x75,0x00,0xd8,0x27,0xb2,0xb6,0x6b,0x26,0x89,0xbd,0xed,0x7f,0xfe,0x49,0x46,0x5e},
};

/* Peridot 7-step VDM sequence (batterysecret 0x96fc with remove_current_comp=1, reverse_auth=0) */
static const uint8_t kPeridotVdmSeq[7] = { 1u, 2u, 3u, 4u, 5u, 7u, 6u };

static inline uint32_t ror32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t readBe32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void writeBe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xffu);
}

static inline void writeU64(uint8_t *p, uint64_t v) {
    writeU32(p + 0, (uint32_t)(v & 0xffffffffULL));
    writeU32(p + 4, (uint32_t)(v >> 32));
}

static inline uint64_t vdmUcsiAckCtrl(uint32_t cci) {
    /* UCSI_ACK_CC_CI (cmd=0x04): bit 17 = ACK_COMMAND_COMPLETE (0x00020000),
     * bit 16 = ACK_CONNECTOR_CHANGE (0x00010000) whenever CCI[7:1] != 0 (ppm.c @ 0x60183130). */
    return 0x00020004ULL | (((cci & 0xfeu) != 0u) ? 0x00010000ULL : 0ULL);
}

struct Sha256Ctx {
    uint32_t h[8];
    uint8_t  buf[64];
    uint32_t buf_len;
    uint64_t total_bits;
};

static void sha256Transform(Sha256Ctx *c, const uint8_t blk[64]) {
    uint32_t w[64];
    for (uint32_t i = 0; i < 16u; ++i) w[i] = readBe32(blk + i * 4u);
    for (uint32_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = ror32(w[i - 15u], 7u) ^ ror32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = ror32(w[i - 2u], 17u) ^ ror32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (uint32_t i = 0; i < 64u; ++i) {
        uint32_t S1 = ror32(e, 6u) ^ ror32(e, 11u) ^ ror32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = ror32(a, 2u) ^ ror32(a, 13u) ^ ror32(a, 22u);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g;  c->h[7] += h;
}

static void sha256Init(Sha256Ctx *c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->buf_len = 0u;
    c->total_bits = 0ULL;
}

static void sha256Update(Sha256Ctx *c, const uint8_t *data, uint32_t len) {
    c->total_bits += (uint64_t)len * 8ULL;
    while (len > 0u) {
        uint32_t take = 64u - c->buf_len;
        if (take > len) take = len;
        memcpy(c->buf + c->buf_len, data, take);
        c->buf_len += take;
        data += take;
        len -= take;
        if (c->buf_len == 64u) {
            sha256Transform(c, c->buf);
            c->buf_len = 0u;
        }
    }
}

static void sha256Final(Sha256Ctx *c, uint8_t out32[32]) {
    uint64_t bits = c->total_bits;
    uint8_t pad = 0x80u;
    sha256Update(c, &pad, 1u);
    uint8_t zero = 0u;
    while (c->buf_len != 56u) {
        sha256Update(c, &zero, 1u);
    }
    uint8_t len_be[8];
    writeBe32(len_be + 0, (uint32_t)(bits >> 32));
    writeBe32(len_be + 4, (uint32_t)(bits & 0xffffffffULL));
    c->total_bits -= 64ULL; /* unused after this */
    memcpy(c->buf + 56u, len_be, 8u);
    sha256Transform(c, c->buf);
    for (uint32_t i = 0; i < 8u; ++i) writeBe32(out32 + i * 4u, c->h[i]);
}

static uint32_t vdmNextRand(PeridotXmVdm *v) {
    uint32_t x = v->rng_state ? v->rng_state : 0x51a7f329u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    v->rng_state = x ? x : 0x9e3779b9u;
    return v->rng_state;
}

static int vdmSendXm24(PeridotXmVdm *v, uint32_t op, uint32_t prop_id, uint32_t val, uint64_t now_ms) {
    uint8_t msg[24];
    memset(msg, 0, sizeof(msg));
    writeU32(msg + 0, PERIDOT_BATTMGR_OWNER);
    writeU32(msg + 4, PERIDOT_BATTMGR_TYPE_REQ);
    writeU32(msg + 8, op);
    writeU32(msg + 12, 0u); /* battery_id = 0 */
    writeU32(msg + 16, prop_id);
    writeU32(msg + 20, val);
    if (!v->send || v->send(v->send_ctx, msg, sizeof(msg)) != 0) return -1;
    v->tx_cnt++;
    v->sub_wait = 1u;
    v->expect_owner = PERIDOT_BATTMGR_OWNER;
    v->expect_op = op;
    v->expect_prop = prop_id;
    v->inflight_since_ms = now_ms;
    return 1;
}

static int vdmSendXm32(PeridotXmVdm *v, uint32_t op, uint32_t prop_id,
                       const uint32_t words[4], uint64_t now_ms) {
    uint8_t msg[32];
    memset(msg, 0, sizeof(msg));
    writeU32(msg + 0, PERIDOT_BATTMGR_OWNER);
    writeU32(msg + 4, PERIDOT_BATTMGR_TYPE_REQ);
    writeU32(msg + 8, op);
    writeU32(msg + 12, prop_id); /* 32B VDM packets omit battery_id (qti_battery_charger.ko @ 0xa25c, 0xa6d0) */
    if (words) {
        for (uint32_t i = 0; i < 4u; ++i) writeU32(msg + 16u + i * 4u, words[i]);
    }
    if (!v->send || v->send(v->send_ctx, msg, sizeof(msg)) != 0) return -1;
    v->tx_cnt++;
    v->sub_wait = 1u;
    v->expect_owner = PERIDOT_BATTMGR_OWNER;
    v->expect_op = op;
    v->expect_prop = prop_id;
    v->inflight_since_ms = now_ms;
    return 1;
}

static int vdmSendUcsiRead(PeridotXmVdm *v, uint64_t now_ms) {
    uint8_t msg[12];
    writeU32(msg + 0, PERIDOT_UCSI_OWNER);
    writeU32(msg + 4, PERIDOT_BATTMGR_TYPE_REQ);
    writeU32(msg + 8, PERIDOT_UCSI_OP_READ_BUF);
    if (!v->send || v->send(v->send_ctx, msg, sizeof(msg)) != 0) return -1;
    v->tx_cnt++;
    v->sub_wait = 1u;
    v->expect_owner = PERIDOT_UCSI_OWNER;
    v->expect_op = PERIDOT_UCSI_OP_READ_BUF;
    v->expect_prop = 0u;
    v->inflight_since_ms = now_ms;
    return 1;
}

static int vdmSendUcsiControl(PeridotXmVdm *v, uint64_t control, uint64_t now_ms) {
    uint8_t msg[64];
    memset(msg, 0, sizeof(msg));
    writeU32(msg + 0, PERIDOT_UCSI_OWNER);
    writeU32(msg + 4, PERIDOT_BATTMGR_TYPE_REQ);
    writeU32(msg + 8, PERIDOT_UCSI_OP_WRITE_BUF);
    /* 48B UCSI buffer starts at offset 12; UCSI_CONTROL is at buffer offset 8 -> msg[20..27] */
    writeU64(msg + 20, control);
    if (!v->send || v->send(v->send_ctx, msg, sizeof(msg)) != 0) return -1;
    v->tx_cnt++;
    v->sub_wait = 1u;
    v->expect_owner = PERIDOT_UCSI_OWNER;
    v->expect_op = PERIDOT_UCSI_OP_WRITE_BUF;
    v->expect_prop = 0u;
    v->inflight_since_ms = now_ms;
    return 1;
}

static void vdmFinish(PeridotXmVdm *v, uint32_t res, uint64_t now_ms) {
    v->result = res;
    v->phase = (uint32_t)XmVdmDone;
    v->sub_wait = 0u;
    v->done_ms = now_ms;
}

} /* namespace */

extern "C" void peridot_xm_sha256(const uint8_t *msg, uint32_t len, uint8_t out32[32]) {
    Sha256Ctx c;
    sha256Init(&c);
    if (msg && len) sha256Update(&c, msg, len);
    sha256Final(&c, out32);
}

extern "C" void peridot_xm_hmac_sha256(const uint8_t *key, uint32_t key_len,
                                       const uint8_t *msg, uint32_t msg_len, uint8_t out32[32]) {
    uint8_t kblock[64];
    memset(kblock, 0, sizeof(kblock));
    if (key_len > 64u) {
        peridot_xm_sha256(key, key_len, kblock);
    } else if (key && key_len > 0u) {
        memcpy(kblock, key, key_len);
    }
    uint8_t ipad[64], opad[64];
    for (uint32_t i = 0; i < 64u; ++i) {
        ipad[i] = (uint8_t)(kblock[i] ^ 0x36u);
        opad[i] = (uint8_t)(kblock[i] ^ 0x5cu);
    }
    uint8_t inner[32];
    Sha256Ctx c;
    sha256Init(&c);
    sha256Update(&c, ipad, 64u);
    if (msg && msg_len) sha256Update(&c, msg, msg_len);
    sha256Final(&c, inner);

    sha256Init(&c);
    sha256Update(&c, opad, 64u);
    sha256Update(&c, inner, 32u);
    sha256Final(&c, out32);
}

extern "C" void peridot_xm_calc_pd_auth(uint32_t seed_idx, const uint32_t rand_words[4],
                                        uint32_t adapter_id, uint8_t out16[16]) {
    uint8_t msg[20];
    for (uint32_t i = 0; i < 4u; ++i) writeBe32(msg + i * 4u, rand_words[i]);
    writeBe32(msg + 16u, adapter_id);
    uint8_t full[32];
    peridot_xm_hmac_sha256(kXmKeys[seed_idx % 10u], 32u, msg, 20u, full);
    memcpy(out16, full, 16u);
}

extern "C" void peridot_xm_vdm_init(PeridotXmVdm *v, PeridotBattmgrSendFn send, void *send_ctx) {
    if (!v) return;
    memset(v, 0, sizeof(*v));
    v->send = send;
    v->send_ctx = send_ctx;
    v->rng_state = 0x51a7f329u;
}

extern "C" void peridot_xm_vdm_reset(PeridotXmVdm *v) {
    if (!v) return;
    PeridotBattmgrSendFn send = v->send;
    void *ctx = v->send_ctx;
    uint32_t rng = v->rng_state;
    uint32_t inited = v->ucsi_inited; /* preserve ADSP PPM notification-enable state across cable replugs */
    memset(v, 0, sizeof(*v));
    v->send = send;
    v->send_ctx = ctx;
    v->rng_state = rng ? rng : 0x51a7f329u;
    v->ucsi_inited = inited;
}

extern "C" void peridot_xm_vdm_trigger(PeridotXmVdm *v, uint64_t now_ms, uint32_t entropy) {
    if (!v || !v->send) return;
    if (v->phase != (uint32_t)XmVdmIdle && v->phase != (uint32_t)XmVdmDone) return;
    if (v->phase == (uint32_t)XmVdmDone) {
        if (v->result == (uint32_t)XmVdmResOk ||
            v->result == (uint32_t)XmVdmResNonXiaomi ||
            v->result == (uint32_t)XmVdmResNoPdo2) {
            return;
        }
        if (v->attempts >= 2u || now_ms < v->done_ms + 2000ULL) return;
    }
    v->attempts++;
    v->rng_state ^= (uint32_t)(now_ms ^ (now_ms >> 16) ^ entropy ^ (v->attempts * 0x9e3779b9u));
    v->phase = (uint32_t)XmVdmWaitSnkReady;
    v->sub_wait = 0u;
    v->result = (uint32_t)XmVdmResNone;
    v->step_idx = 0u;
    v->poll_tries = 0u;
    v->svid_tries = 0u;
    v->ready_tries = 0u;
    v->ucsi_reinit_tried = 0u;
    v->ucsi_polls = 0u;
    v->ucsi_sub = 0u;
    v->ucsi_cci = 0u;
    v->dr_swapped = 0u;
    v->pd_state = 0u;
    v->pdo2 = 0u;
    v->adapter_svid = 0u;
    v->adapter_id = 0u;
    v->uvdm_state = 0u;
    v->pd_auth = 0u;
    v->last_err = 0u;
    v->wait_until_ms = now_ms;
}

extern "C" int peridot_xm_vdm_is_active(const PeridotXmVdm *v) {
    return (v && v->phase != (uint32_t)XmVdmIdle && v->phase != (uint32_t)XmVdmDone) ? 1 : 0;
}

extern "C" int peridot_xm_vdm_step(PeridotXmVdm *v, uint64_t now_ms) {
    if (!v || !v->send || !peridot_xm_vdm_is_active(v)) return 0;

    if (v->sub_wait == 1u) {
        if (now_ms < v->inflight_since_ms + 600ULL) return 0;
        /* Inflight GLINK request timed out */
        v->sub_wait = 0u;
        v->last_err = (v->phase << 8) | 0xeeu;
        if (v->phase == (uint32_t)XmVdmUcsiInit ||
            v->phase == (uint32_t)XmVdmUcsiConnStat ||
            v->phase == (uint32_t)XmVdmUcsiSetUor ||
            v->phase == (uint32_t)XmVdmUcsiAck) {
            v->dr_swapped = 3u;
            v->phase = (uint32_t)XmVdmPostDrDelay;
            v->wait_until_ms = now_ms + 150ULL;
            return 0;
        }
        vdmFinish(v, (uint32_t)XmVdmResTimeout, now_ms);
        return 0;
    }

    if (v->sub_wait == 2u) {
        if (now_ms < v->wait_until_ms) return 0;
        v->sub_wait = 0u;
        if (v->phase == (uint32_t)XmVdmUcsiInit ||
            v->phase == (uint32_t)XmVdmUcsiConnStat ||
            v->phase == (uint32_t)XmVdmUcsiSetUor) {
            v->ucsi_sub = 2u; /* read UCSI buffer to inspect status/CCI */
        }
    }

    if (now_ms < v->wait_until_ms) return 0;

    switch ((PeridotXmVdmPhase)v->phase) {
    case XmVdmWaitSnkReady:
        if (v->pd_state != PERIDOT_PD_STATE_SNK_READY) {
            if (v->ready_tries >= 40u) {
                vdmFinish(v, (uint32_t)XmVdmResTimeout, now_ms);
                return 0;
            }
            v->ready_tries++;
            return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_CURRENT_STATE, 0u, now_ms);
        }
        if (v->pdo2 == 0u) {
            if (v->ready_tries >= 55u) {
                vdmFinish(v, (uint32_t)XmVdmResNoPdo2, now_ms);
                return 0;
            }
            v->ready_tries++;
            return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_PDO2, 0u, now_ms);
        }
        v->phase = (uint32_t)XmVdmDelay1s;
        v->wait_until_ms = now_ms + 1000ULL; /* stock batterysecret peridot 1.0s settle delay */
        return 0;

    case XmVdmDelay1s:
        v->phase = v->ucsi_inited ? (uint32_t)XmVdmUcsiConnStat : (uint32_t)XmVdmUcsiInit;
        v->ucsi_sub = 0u;
        v->ucsi_polls = 0u;
        return 0;

    case XmVdmUcsiInit:
        /* PERIDOT_F526_XM_UCSI_INIT_VDM: initialize ADSP UCSI PPM (ppm.c @ 0x6017f590 / 0x601834c4)
         * out of idle_notify_disable by sending SET_NOTIFICATION_ENABLE (0xdbe70005ULL) + ACK_CC_CI. */
        if (v->ucsi_sub == 0u) {
            v->ucsi_polls = 0u;
            return vdmSendUcsiControl(v, PERIDOT_UCSI_CTRL_NOTIFY_EN, now_ms);
        }
        if (v->ucsi_sub == 2u) {
            return vdmSendUcsiRead(v, now_ms);
        }
        if (v->ucsi_sub == 3u) {
            return vdmSendUcsiControl(v, vdmUcsiAckCtrl(v->ucsi_cci), now_ms);
        }
        v->phase = (uint32_t)XmVdmUcsiConnStat;
        v->ucsi_sub = 0u;
        v->ucsi_polls = 0u;
        v->wait_until_ms = now_ms + 60ULL;
        return 0;

    case XmVdmUcsiConnStat:
        if (v->ucsi_sub == 0u) {
            v->ucsi_polls = 0u;
            return vdmSendUcsiControl(v, PERIDOT_UCSI_CTRL_CONN_STAT, now_ms);
        }
        if (v->ucsi_sub == 2u) {
            return vdmSendUcsiRead(v, now_ms);
        }
        if (v->ucsi_sub == 3u) {
            return vdmSendUcsiControl(v, vdmUcsiAckCtrl(v->ucsi_cci), now_ms);
        }
        v->phase = (v->dr_swapped == 1u) ? (uint32_t)XmVdmPostDrDelay : (uint32_t)XmVdmUcsiSetUor;
        v->ucsi_sub = 0u;
        v->ucsi_polls = 0u;
        v->wait_until_ms = now_ms + 50ULL;
        return 0;

    case XmVdmUcsiSetUor:
        if (v->ucsi_sub == 0u) {
            v->ucsi_polls = 0u;
            return vdmSendUcsiControl(v, PERIDOT_UCSI_CTRL_SET_UOR, now_ms);
        }
        if (v->ucsi_sub == 2u) {
            return vdmSendUcsiRead(v, now_ms);
        }
        v->phase = (uint32_t)XmVdmUcsiAck;
        return 0;

    case XmVdmUcsiAck:
        return vdmSendUcsiControl(v, vdmUcsiAckCtrl(v->ucsi_cci), now_ms);

    case XmVdmPostDrDelay:
        v->phase = (uint32_t)XmVdmCheckSvid;
        v->svid_tries = 0u;
        return 0;

    case XmVdmCheckSvid:
        if (v->adapter_svid == 0u) {
            if (v->svid_tries >= 20u) {
                /* Only classify svid==0 as permanent non-Xiaomi if DFP role is actually active (dr_swapped 1 or 2);
                 * if DR_SWAP failed/timed out (dr_swapped==3), report retryable XmVdmResTimeout! */
                const uint32_t res = (v->dr_swapped == 1u || v->dr_swapped == 2u)
                                         ? (uint32_t)XmVdmResNonXiaomi
                                         : (uint32_t)XmVdmResTimeout;
                vdmFinish(v, res, now_ms);
                return 0;
            }
            v->svid_tries++;
            return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_ADAPTER_SVID, 0u, now_ms);
        }
        if ((v->adapter_svid & 0xffffu) != PERIDOT_XM_SVID) {
            vdmFinish(v, (uint32_t)XmVdmResNonXiaomi, now_ms);
            return 0;
        }
        if (v->adapter_id == 0u) {
            if (v->svid_tries >= 30u) {
                vdmFinish(v, (uint32_t)XmVdmResTimeout, now_ms);
                return 0;
            }
            v->svid_tries++;
            return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_ADAPTER_ID, 0u, now_ms);
        }
        v->phase = (uint32_t)XmVdmVerifyProcOn;
        return 0;

    case XmVdmVerifyProcOn:
        return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VERIFY_PROCESS, 1u, now_ms);

    case XmVdmCmdSend: {
        if (v->step_idx >= 7u) {
            v->phase = (uint32_t)XmVdmVerifyProcOff;
            return 0;
        }
        const uint8_t cmd = kPeridotVdmSeq[v->step_idx];
        v->poll_tries = 0u;
        v->uvdm_state = 0u;
        if (cmd == 1u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VDM_CMD1, 0u, now_ms);
        if (cmd == 2u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VDM_CMD2, 0u, now_ms);
        if (cmd == 3u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VDM_CMD3, 0u, now_ms);
        if (cmd == 4u) {
            v->seed_idx = vdmNextRand(v) % 10u;
            uint32_t sw[4];
            for (uint32_t i = 0; i < 4u; ++i) sw[i] = readBe32(&kXmSeeds[v->seed_idx][i * 4u]);
            return vdmSendXm32(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VDM_SEED, sw, now_ms);
        }
        if (cmd == 5u) {
            for (uint32_t i = 0; i < 4u; ++i) v->rand_words[i] = vdmNextRand(v);
            return vdmSendXm32(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VDM_AUTH, v->rand_words, now_ms);
        }
        if (cmd == 7u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VDM_CMD7, v->pd_auth, now_ms);
        if (cmd == 6u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VDM_CMD6, v->pd_auth, now_ms);
        v->phase = (uint32_t)XmVdmVerifyProcOff;
        return 0;
    }

    case XmVdmCmdPoll: {
        const uint8_t cmd = kPeridotVdmSeq[v->step_idx];
        const uint32_t maxPolls = (cmd == 4u || cmd == 5u) ? 50u : 15u;
        if (v->poll_tries >= maxPolls) {
            /* Mirror batterysecret 0x6898: timeout on step (-EAGAIN) moves to next step or finishes cleanly */
            v->last_err = (uint32_t)cmd;
            v->step_idx++;
            v->phase = (v->step_idx < 7u) ? (uint32_t)XmVdmCmdSend : (uint32_t)XmVdmVerifyProcOff;
            return 0;
        }
        v->poll_tries++;
        return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_UVDM_STATE, 0u, now_ms);
    }

    case XmVdmCmdRead: {
        const uint8_t cmd = kPeridotVdmSeq[v->step_idx];
        if (cmd == 1u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_VDM_CMD1, 0u, now_ms);
        if (cmd == 2u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_VDM_CMD2, 0u, now_ms);
        if (cmd == 3u) return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_VDM_CMD3, 0u, now_ms);
        if (cmd == 5u) return vdmSendXm32(v, PERIDOT_BATTMGR_OP_XM_GET, PERIDOT_XM_PROP_VDM_AUTH, nullptr, now_ms);
        v->step_idx++;
        v->phase = (v->step_idx < 7u) ? (uint32_t)XmVdmCmdSend : (uint32_t)XmVdmVerifyProcOff;
        return 0;
    }

    case XmVdmVerifyProcOff:
        return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_VERIFY_PROCESS, 0u, now_ms);

    case XmVdmSetPdVerified:
        return vdmSendXm24(v, PERIDOT_BATTMGR_OP_XM_SET, PERIDOT_XM_PROP_PD_VERIFIED, v->pd_auth, now_ms);

    case XmVdmIdle:
    case XmVdmDone:
    default:
        return 0;
    }
}

extern "C" int peridot_xm_vdm_rx(PeridotXmVdm *v, const uint8_t *data, uint32_t length) {
    if (!v || !data || length < 12u) return 0;
    const uint32_t owner = readU32(data + 0);
    const uint32_t op    = readU32(data + 8);

    /* 1. Handle UCSI owner=0x800b packets */
    if (owner == PERIDOT_UCSI_OWNER) {
        if (op == PERIDOT_UCSI_OP_NOTIFY && length >= 16u) {
            const uint32_t cci = readU32(data + 12);
            v->ucsi_cci = cci;
            if (v->sub_wait == 2u &&
                (v->phase == (uint32_t)XmVdmUcsiInit ||
                 v->phase == (uint32_t)XmVdmUcsiConnStat ||
                 v->phase == (uint32_t)XmVdmUcsiSetUor) &&
                (cci & 0xa0000000u) != 0u) {
                v->sub_wait = 0u;
                v->ucsi_sub = 2u; /* command complete -> read UCSI buffer immediately */
            }
            return 1;
        }
        if (!peridot_xm_vdm_is_active(v) || v->sub_wait != 1u || v->expect_owner != PERIDOT_UCSI_OWNER || op != v->expect_op) {
            return 1; /* consumed as UCSI traffic */
        }
        v->rx_cnt++;
        v->sub_wait = 0u;
        if (op == PERIDOT_UCSI_OP_WRITE_BUF) {
            const uint32_t rc = (length >= 16u) ? readU32(data + 12) : 0u;
            if (v->phase == (uint32_t)XmVdmUcsiInit) {
                if (v->ucsi_sub == 0u) {
                    if (rc != 0u) {
                        v->last_err = (v->phase << 8) | (rc & 0xffu);
                        v->phase = (uint32_t)XmVdmUcsiConnStat;
                        v->ucsi_sub = 0u;
                    } else {
                        v->sub_wait = 2u;
                        v->wait_until_ms = v->inflight_since_ms + 200ULL;
                    }
                } else if (v->ucsi_sub == 3u) {
                    v->ucsi_sub = 4u;
                }
            } else if (v->phase == (uint32_t)XmVdmUcsiConnStat) {
                if (v->ucsi_sub == 0u) {
                    if (rc != 0u) {
                        v->last_err = (v->phase << 8) | (rc & 0xffu);
                        v->phase = (uint32_t)XmVdmUcsiSetUor;
                        v->ucsi_sub = 0u;
                    } else {
                        v->sub_wait = 2u;
                        v->wait_until_ms = v->inflight_since_ms + 200ULL;
                    }
                } else if (v->ucsi_sub == 3u) {
                    v->ucsi_sub = 4u;
                }
            } else if (v->phase == (uint32_t)XmVdmUcsiSetUor) {
                if (rc != 0u) {
                    v->dr_swapped = 3u;
                    v->last_err = (v->phase << 8) | (rc & 0xffu);
                    v->phase = (uint32_t)XmVdmPostDrDelay;
                    v->wait_until_ms = v->inflight_since_ms + 150ULL;
                } else {
                    v->sub_wait = 2u;
                    v->wait_until_ms = v->inflight_since_ms + 250ULL;
                }
            } else if (v->phase == (uint32_t)XmVdmUcsiAck) {
                v->phase = (uint32_t)XmVdmPostDrDelay;
                v->wait_until_ms = v->inflight_since_ms + 250ULL;
            }
            return 1;
        }
        if (op == PERIDOT_UCSI_OP_READ_BUF && length >= 60u) {
            /* 48B UCSI regs at data[12..59]: CCI at [16..19], MESSAGE_IN at [28..43] */
            const uint32_t cci = readU32(data + 16);
            v->ucsi_cci = cci;
            if (v->phase == (uint32_t)XmVdmUcsiInit) {
                if ((cci & 0xa0000000u) == 0u) {
                    if (v->ucsi_polls < 4u) {
                        v->ucsi_polls++;
                        v->sub_wait = 2u;
                        v->wait_until_ms = v->inflight_since_ms + 200ULL;
                    } else {
                        v->last_err = (v->phase << 8) | 0xe1u;
                        v->phase = (uint32_t)XmVdmUcsiConnStat;
                        v->ucsi_sub = 0u;
                    }
                } else {
                    if ((cci & 0x80000000u) != 0u && (cci & 0x02000000u) == 0u) {
                        v->ucsi_inited = 1u;
                    }
                    v->ucsi_sub = 3u; /* send ACK_CC_CI */
                }
            } else if (v->phase == (uint32_t)XmVdmUcsiConnStat) {
                if ((cci & 0xa0000000u) == 0u) {
                    if (v->ucsi_polls < 3u) {
                        v->ucsi_polls++;
                        v->sub_wait = 2u;
                        v->wait_until_ms = v->inflight_since_ms + 200ULL;
                    } else if (cci == 0u && v->ucsi_inited != 0u && v->ucsi_reinit_tried == 0u) {
                        /* ADSP PPM lost notification-enable state -> auto re-run SET_NOTIFICATION_ENABLE */
                        v->ucsi_inited = 0u;
                        v->ucsi_reinit_tried = 1u;
                        v->phase = (uint32_t)XmVdmUcsiInit;
                        v->ucsi_sub = 0u;
                        v->ucsi_polls = 0u;
                    } else {
                        v->last_err = (v->phase << 8) | 0xe2u;
                        v->phase = (uint32_t)XmVdmUcsiSetUor;
                        v->ucsi_sub = 0u;
                    }
                } else {
                    if ((cci & 0x80000000u) != 0u && (cci & 0x02000000u) == 0u) {
                        const uint32_t flags = (uint32_t)data[28] | ((uint32_t)data[29] << 8);
                        const uint32_t partner = (flags >> 6) & 0x7u; /* 1=DFP(we are UFP), 2=UFP(we are already DFP) */
                        if (partner == 2u) v->dr_swapped = 1u;
                    }
                    v->ucsi_sub = 3u; /* send ACK_CC_CI */
                }
            } else if (v->phase == (uint32_t)XmVdmUcsiSetUor) {
                if ((cci & 0xa0000000u) == 0u) {
                    /* Keep polling across CCI_BUSY (0x10000000) up to 10 * 250ms = 2.5s (ADSP DPM timer = 2500ms) */
                    if (v->ucsi_polls < 10u) {
                        v->ucsi_polls++;
                        v->sub_wait = 2u;
                        v->wait_until_ms = v->inflight_since_ms + 250ULL;
                    } else {
                        v->dr_swapped = 3u;
                        v->last_err = (v->phase << 8) | 0xe3u;
                        if ((cci & 0xfeu) != 0u) {
                            v->phase = (uint32_t)XmVdmUcsiAck;
                        } else {
                            v->phase = (uint32_t)XmVdmPostDrDelay;
                            v->wait_until_ms = v->inflight_since_ms + 150ULL;
                        }
                    }
                } else {
                    /* Require BOTH CCI_COMMAND_COMPLETE (bit 31) AND !CCI_ERROR (bit 25) */
                    v->dr_swapped = (((cci & 0x80000000u) != 0u) && ((cci & 0x02000000u) == 0u)) ? 2u : 3u;
                    if (v->dr_swapped == 3u) v->last_err = (v->phase << 8) | 0xe4u;
                    v->phase = (uint32_t)XmVdmUcsiAck;
                }
            }
            return 1;
        }
        return 1;
    }

    /* 2. Handle BATTMGR owner=0x800a VDM/XM responses belonging to active VDM transaction */
    if (owner != PERIDOT_BATTMGR_OWNER || !peridot_xm_vdm_is_active(v) ||
        v->sub_wait != 1u || v->expect_owner != PERIDOT_BATTMGR_OWNER || op != v->expect_op) {
        return 0;
    }

    if (op == PERIDOT_BATTMGR_OP_XM_SET) {
        int32_t rc = 0;
        /* 24B (0x18) XM_SET has rc at [20..23]; 16B (0x10) has rc at [12..15];
         * 32B (0x20) VDM XM_SET (VDM_SEED/VDM_AUTH) echoes 32B buffer without an rc field (adsp_chg 0x60131ba4). */
        if (length == 24u) rc = (int32_t)readU32(data + 20);
        else if (length == 16u) rc = (int32_t)readU32(data + 12);
        v->rx_cnt++;
        v->sub_wait = 0u;
        if (rc != 0) v->last_err = (v->phase << 8) | ((uint32_t)rc & 0xffu);
        if (v->phase == (uint32_t)XmVdmVerifyProcOn) {
            v->phase = (uint32_t)XmVdmCmdSend;
        } else if (v->phase == (uint32_t)XmVdmCmdSend) {
            v->phase = (uint32_t)XmVdmCmdPoll;
            v->wait_until_ms = v->inflight_since_ms + 30ULL;
        } else if (v->phase == (uint32_t)XmVdmVerifyProcOff) {
            v->phase = (uint32_t)XmVdmSetPdVerified;
        } else if (v->phase == (uint32_t)XmVdmSetPdVerified) {
            vdmFinish(v, v->pd_auth ? (uint32_t)XmVdmResOk : (uint32_t)XmVdmResAuthFail, v->inflight_since_ms);
        }
        return 1;
    }

    if (op == PERIDOT_BATTMGR_OP_XM_GET) {
        /* 32-byte (0x20) VDM buffer response for XM_PROP_VDM_AUTH (0x18) (adsp_chg 0x601314f8 & qbc.ko 0x2c14);
         * also accept 52-byte (0x34) for compatibility. */
        if ((length == 0x20u || length == 0x34u) && v->expect_prop == PERIDOT_XM_PROP_VDM_AUTH) {
            const uint32_t prop_id = readU32(data + 12);
            if (prop_id != PERIDOT_XM_PROP_VDM_AUTH) return 0;
            v->rx_cnt++;
            v->sub_wait = 0u;
            for (uint32_t i = 0; i < 4u; ++i) v->auth_words[i] = readU32(data + 16u + i * 4u);
            uint8_t expect16[16];
            peridot_xm_calc_pd_auth(v->seed_idx, v->rand_words, v->adapter_id, expect16);
            uint32_t match = 1u;
            for (uint32_t i = 0; i < 4u; ++i) {
                if (v->auth_words[i] != readBe32(expect16 + i * 4u)) { match = 0u; break; }
            }
            v->pd_auth = match;
            v->step_idx++;
            v->phase = (v->step_idx < 7u) ? (uint32_t)XmVdmCmdSend : (uint32_t)XmVdmVerifyProcOff;
            return 1;
        }
        if (length < 20u) return 0;
        const uint32_t prop_id = readU32(data + 12);
        if (prop_id != v->expect_prop) return 0;
        const uint32_t val = readU32(data + 16);
        const int32_t rc = (length >= 24u) ? (int32_t)readU32(data + 20) : 0;
        v->rx_cnt++;
        v->sub_wait = 0u;
        if (rc != 0) v->last_err = (prop_id << 8) | ((uint32_t)rc & 0xffu);

        if (prop_id == PERIDOT_XM_PROP_CURRENT_STATE) {
            v->pd_state = (rc == 0) ? val : 0u;
            if (v->pd_state != PERIDOT_PD_STATE_SNK_READY) {
                v->wait_until_ms = v->inflight_since_ms + 200ULL;
            }
        } else if (prop_id == PERIDOT_XM_PROP_PDO2) {
            v->pdo2 = (rc == 0) ? val : 0u;
            if (v->pdo2 == 0u) v->wait_until_ms = v->inflight_since_ms + 200ULL;
        } else if (prop_id == PERIDOT_XM_PROP_ADAPTER_SVID) {
            v->adapter_svid = (rc == 0) ? val : 0u;
            if (v->adapter_svid == 0u) v->wait_until_ms = v->inflight_since_ms + 150ULL;
        } else if (prop_id == PERIDOT_XM_PROP_ADAPTER_ID) {
            v->adapter_id = (rc == 0) ? val : 0u;
            if (v->adapter_id == 0u) v->wait_until_ms = v->inflight_since_ms + 100ULL;
        } else if (prop_id == PERIDOT_XM_PROP_UVDM_STATE) {
            v->uvdm_state = (rc == 0) ? val : 0u;
            const uint8_t cmd = kPeridotVdmSeq[v->step_idx];
            if (v->uvdm_state == (uint32_t)cmd) {
                if (cmd == 1u || cmd == 2u || cmd == 3u || cmd == 5u) {
                    v->phase = (uint32_t)XmVdmCmdRead;
                } else {
                    v->step_idx++;
                    v->phase = (v->step_idx < 7u) ? (uint32_t)XmVdmCmdSend : (uint32_t)XmVdmVerifyProcOff;
                }
            } else {
                v->wait_until_ms = v->inflight_since_ms + 30ULL;
            }
        } else if (prop_id == PERIDOT_XM_PROP_VDM_CMD1 ||
                   prop_id == PERIDOT_XM_PROP_VDM_CMD2 ||
                   prop_id == PERIDOT_XM_PROP_VDM_CMD3) {
            if (prop_id == PERIDOT_XM_PROP_VDM_CMD1) v->cmd1_val = val;
            else if (prop_id == PERIDOT_XM_PROP_VDM_CMD2) v->cmd2_val = val;
            else v->cmd3_val = val;
            v->step_idx++;
            v->phase = (v->step_idx < 7u) ? (uint32_t)XmVdmCmdSend : (uint32_t)XmVdmVerifyProcOff;
        }
        return 1;
    }
    return 0;
}
