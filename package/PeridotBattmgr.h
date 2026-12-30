/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure protocol implementation for Qualcomm PMIC GLINK battery manager (PMIC_RTR_ADSP_APPS,
 * owner 32778 / MSG_OWNER_BC). Compiled both for XNU and as a host unit test.
 * PERIDOT_F249_FAST_CHARGE: full Xiaomi XM/USB/BATT telemetry + SET command queue + sign fix. */
#ifndef PERIDOT_BATTMGR_H
#define PERIDOT_BATTMGR_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PERIDOT_BATTMGR_OWNER       32778u
#define PERIDOT_BATTMGR_TYPE_REQ    1u
#define PERIDOT_BATTMGR_TYPE_NOTIFY 2u

#define PERIDOT_BATTMGR_OP_NOTIFY_EN 0x0004u
#define PERIDOT_BATTMGR_OP_NOTIFY    0x0007u
#define PERIDOT_BATTMGR_OP_BATT_GET  0x0030u
#define PERIDOT_BATTMGR_OP_BATT_SET  0x0031u
#define PERIDOT_BATTMGR_OP_USB_GET   0x0032u
#define PERIDOT_BATTMGR_OP_USB_SET   0x0033u
#define PERIDOT_BATTMGR_OP_XM_GET    0x0050u
#define PERIDOT_BATTMGR_OP_XM_SET    0x0051u

/* PERIDOT_F526_XM_UCSI_INIT_VDM: UCSI over PMIC_RTR_ADSP_APPS (stock ucsi_glink.ko + ADSP ppm.c) */
#define PERIDOT_UCSI_OWNER           0x800bu /* 32779 = PMIC_GLINK_MSG_OWNER_USBC */
#define PERIDOT_UCSI_OP_READ_BUF     0x0011u /* 12B req -> 64B resp (48B UCSI regs + 4B rc) */
#define PERIDOT_UCSI_OP_WRITE_BUF    0x0012u /* 64B req -> 16B resp (4B rc) */
#define PERIDOT_UCSI_OP_NOTIFY       0x0013u /* 24B ind (4B CCI at [12..15]) */
#define PERIDOT_UCSI_CTRL_NOTIFY_EN  0xdbe70005ULL /* SET_NOTIFICATION_ENABLE satisfying (mask & 0x5804)==0x5804 */
#define PERIDOT_UCSI_CTRL_CONN_STAT  0x00010012ULL /* GET_CONNECTOR_STATUS (conn=1) */
#define PERIDOT_UCSI_CTRL_SET_UOR    0x02810009ULL /* SET_UOR (conn=1, DFP, AcceptRoleSwaps) */
#define PERIDOT_XM_SVID              0x2717u /* Xiaomi USB-PD Vendor SVID */
#define PERIDOT_PD_STATE_SNK_READY   0x20u   /* current_state == SNK_Ready */

/* USB adapter / real type values (stock HyperOS 3 qti_battery_charger.ko) */
#define PERIDOT_USB_TYPE_UNKNOWN   0
#define PERIDOT_USB_TYPE_SDP       1
#define PERIDOT_USB_TYPE_DCP       2
#define PERIDOT_USB_TYPE_CDP       3
#define PERIDOT_USB_TYPE_ACA       4
#define PERIDOT_USB_TYPE_C         5
#define PERIDOT_USB_TYPE_PD        6
#define PERIDOT_USB_TYPE_PD_DRP    7
#define PERIDOT_USB_TYPE_PD_PPS    8
#define PERIDOT_USB_TYPE_BRICKID   9
#define PERIDOT_USB_TYPE_HVDCP     0x80
#define PERIDOT_USB_TYPE_HVDCP_3   0x81
#define PERIDOT_USB_TYPE_HVDCP_3P5 0x82
#define PERIDOT_USB_TYPE_FLOAT     0x83
#define PERIDOT_USB_TYPE_HVDCP_3B  0x84

/* Xiaomi XM property IDs (owner 0x800a, GET=0x50 / SET=0x51) */
#define PERIDOT_XM_PROP_AUTHENTIC     0x04u
#define PERIDOT_XM_PROP_BAP_MATCH     0x05u
#define PERIDOT_XM_PROP_REAL_TYPE     0x08u
#define PERIDOT_XM_PROP_THERMAL_TEMP  0x09u
#define PERIDOT_XM_PROP_THERMAL_SCENE 0x0au
#define PERIDOT_XM_PROP_VERIFY_PROCESS 0x13u
#define PERIDOT_XM_PROP_VDM_CMD1       0x14u /* 24B GET/SET: UVDM cmd 1 */
#define PERIDOT_XM_PROP_VDM_CMD2       0x15u /* 24B GET/SET: UVDM cmd 2 */
#define PERIDOT_XM_PROP_VDM_CMD3       0x16u /* 24B GET/SET: UVDM cmd 3 */
#define PERIDOT_XM_PROP_VDM_SEED       0x17u /* 32B SET (no batt_id) -> 32B resp: cmd 4 SESSION_SEED */
#define PERIDOT_XM_PROP_VDM_AUTH       0x18u /* 32B SET/GET -> 32B (0x20) resp: cmd 5 AUTHENTICATION */
#define PERIDOT_XM_PROP_VDM_CMD6       0x19u /* 24B SET: cmd 6 verify status */
#define PERIDOT_XM_PROP_VDM_CMD7       0x1au /* 24B SET: cmd 7 remove_current_compensation */
#define PERIDOT_XM_PROP_CURRENT_STATE  0x1cu /* 24B GET: 5=SRC_Ready, 0x1a=SNK_Startup, 0x20=SNK_Ready */
#define PERIDOT_XM_PROP_ADAPTER_ID     0x1du /* 24B GET: 32-bit adapter_id */
#define PERIDOT_XM_PROP_ADAPTER_SVID   0x1eu /* 24B GET: 16-bit adapter_svid */
#define PERIDOT_XM_PROP_PDO2           0x20u /* 24B GET: PDO2 (0 => phone, non-zero => charger) */
#define PERIDOT_XM_PROP_UVDM_STATE     0x21u /* 24B GET: 0..9 VDM completion state */
#define PERIDOT_XM_PROP_PD_VERIFIED   0x1fu
#define PERIDOT_XM_PROP_INPUT_SUSPEND 0x35u
#define PERIDOT_XM_PROP_FASTCHG_MODE  0x36u
#define PERIDOT_XM_PROP_NIGHT_CHG     0x37u
#define PERIDOT_XM_PROP_APDO_MAX      0x3cu
#define PERIDOT_XM_PROP_POWER_MAX     0x3du
#define PERIDOT_XM_PROP_TYPEC_MODE    0x71u

/* Battery & USB SET property IDs */
#define PERIDOT_BATT_PROP_CCL         0x0au /* CHARGE_CONTROL_LIMIT (thermal level 0..max) */
#define PERIDOT_BATT_PROP_CTRL_EN     0x19u /* CHARGE_CONTROL_EN */
#define PERIDOT_USB_PROP_ICL          0x05u /* INPUT_CURRENT_LIMIT (uA) */

#define PERIDOT_BATTMGR_SET_Q_CAP     16u

enum PeridotBattmgrProp {
    /* f288 fast-plug priority order: charger/status props queried FIRST so plug/unplug notifies in <200ms */
    PbBmUsbOnline = 0,       /* USB_GET   0: 0/1 */
    PbBmUsbVoltage,          /* USB_GET   1: uV (VBUS - instant plug-in before APSD finishes!) */
    PbBmStatus,              /* BATT_GET  0: POWER_SUPPLY_STATUS_* */
    PbBmUsbType,             /* USB_GET   7: USB_ADAP_TYPE */
    PbBmUsbRealType,         /* USB_GET  11: USB_REAL_TYPE */
    PbBmPresent,             /* BATT_GET  2: 0/1 */
    PbBmCapacity,            /* BATT_GET  4: 0..10000 (0.01%) */
    PbBmVoltage,             /* BATT_GET  7: uV */
    PbBmCurrent,             /* BATT_GET  9: uA (ADSP raw: +discharge, -charge) */
    PbBmTemp,                /* BATT_GET 13: 0.01 deg C */
    PbBmChargeCounter,       /* BATT_GET 15: uAh */
    PbBmCycleCount,          /* BATT_GET 16 */
    PbBmChargeFullDesign,    /* BATT_GET 17: uAh */
    PbBmChargeFull,          /* BATT_GET 18: uAh */
    PbBmTimeToFull,          /* BATT_GET 20: seconds (TIME_TO_FULL_AVG) */
    PbBmBattCcl,             /* BATT_GET 10: thermal mitigation level (0=unthrottled) */
    PbBmBattFcc,             /* BATT_GET 12: CONSTANT_CHARGE_CURRENT (uA) */
    PbBmUsbVoltMax,          /* USB_GET   2: uV */
    PbBmUsbCurrent,          /* USB_GET   3: uA (IBUS) */
    PbBmUsbCurrMax,          /* USB_GET   4: uA */
    PbBmUsbIcl,              /* USB_GET   5: uA (INPUT_CURRENT_LIMIT) */
    PbBmXmAuth,              /* XM_GET 0x04: XM_PROP_AUTHENTIC */
    PbBmXmBap,               /* XM_GET 0x05: XM_PROP_BAP_MATCH */
    PbBmXmRealType,          /* XM_GET 0x08: XM_PROP_REAL_TYPE */
    PbBmXmPdVerified,        /* XM_GET 0x1f: XM_PROP_PD_VERIFED */
    PbBmXmInputSusp,         /* XM_GET 0x35: XM_PROP_INPUT_SUSPEND */
    PbBmXmFastchg,           /* XM_GET 0x36: XM_PROP_FASTCHG_MODE */
    PbBmXmApdoMax,           /* XM_GET 0x3c: XM_PROP_APDO_MAX (W) */
    PbBmXmPowerMax,          /* XM_GET 0x3d: XM_PROP_POWER_MAX (W) */
    PbBmXmTypecMode,         /* XM_GET 0x71: XM_PROP_TYPEC_MODE */
    PbBmPropCount
};

typedef int (*PeridotBattmgrSendFn)(void *ctx, const void *data, uint32_t length);

typedef struct {
    uint32_t opcode;
    uint32_t prop_id;
    int32_t  value;
} PeridotBattmgrSetReq;

typedef struct {
    PeridotBattmgrSendFn send;
    void *send_ctx;
    uint32_t valid; /* bitmask of PbBm* (30 props <= 32 bits) */
    int32_t value[PbBmPropCount];
    uint32_t inflight;
    uint32_t inflight_is_set;
    uint32_t inflight_prop;
    uint32_t inflight_op;
    uint32_t inflight_id;
    uint64_t inflight_since_ms;
    uint32_t next_prop;
    uint32_t notified;
    uint32_t refresh_pending;
    uint32_t urgent_refresh;
    uint32_t power_changed;
    uint32_t cycle_just_done;
    uint64_t last_cycle_ms;
    uint32_t cycles_done;
    uint32_t responses;
    uint32_t timeouts;
    uint32_t errors;
    uint32_t notifications;
    uint32_t set_ok;
    uint32_t set_err;
    PeridotBattmgrSetReq set_q[PERIDOT_BATTMGR_SET_Q_CAP];
    uint32_t set_head;
    uint32_t set_tail;
} PeridotBattmgr;

typedef struct {
    int valid;
    int present;
    int external;
    int charging;
    int full;
    int percent;        /* 0..100 */
    int current_mah;
    int full_mah;
    int design_mah;
    int voltage_mv;
    int current_ma;     /* IOKit convention: positive while charging, negative while discharging */
    int temperature;    /* 0.01 deg C, e.g. 2850 = 28.50 C */
    int cycles;
    int time_to_full_m; /* minutes, -1 if unknown */
    int adapter_mv;     /* USB VBUS mV */
    int adapter_ma;     /* USB IBUS mA */
    int adapter_vmax_mv;
    int adapter_imax_ma;
    int adapter_icl_ma;
    int usb_adap_type;
    int usb_real_type;
    int xm_real_type;
    int xm_auth;
    int xm_bap;
    int xm_pd_verified;
    int xm_input_susp;
    int xm_fastchg;
    int xm_apdo_max;
    int xm_power_max;
    int xm_typec_mode;
    int batt_ccl;
    int batt_fcc_ma;
    uint32_t valid_mask;
} PeridotBattmgrSnapshot;

void peridot_battmgr_init(PeridotBattmgr *bm, PeridotBattmgrSendFn send, void *send_ctx);
void peridot_battmgr_reset(PeridotBattmgr *bm);
int  peridot_battmgr_enqueue_set(PeridotBattmgr *bm, uint32_t opcode, uint32_t prop_id, int32_t value);
int  peridot_battmgr_step(PeridotBattmgr *bm, uint64_t now_ms, uint32_t poll_interval_ms, uint32_t timeout_ms);
int  peridot_battmgr_rx(PeridotBattmgr *bm, const uint8_t *data, uint32_t length);
void peridot_battmgr_snapshot(const PeridotBattmgr *bm, PeridotBattmgrSnapshot *out);

/* PERIDOT_F526_XM_UCSI_INIT_VDM: Xiaomi 67W/90W HyperCharge UCSI PPM Init + DR_SWAP + UVDM HMAC-SHA256 engine */
enum PeridotXmVdmPhase {
    XmVdmIdle = 0,
    XmVdmWaitSnkReady,
    XmVdmDelay1s,
    XmVdmUcsiInit,
    XmVdmUcsiConnStat,
    XmVdmUcsiSetUor,
    XmVdmUcsiAck,
    XmVdmPostDrDelay,
    XmVdmCheckSvid,
    XmVdmVerifyProcOn,
    XmVdmCmdSend,
    XmVdmCmdPoll,
    XmVdmCmdRead,
    XmVdmVerifyProcOff,
    XmVdmSetPdVerified,
    XmVdmDone
};

enum PeridotXmVdmResult {
    XmVdmResNone = 0,
    XmVdmResOk,          /* Xiaomi SVID 0x2717 HMAC-SHA256 verified -> pd_verifed=1 */
    XmVdmResNonXiaomi,   /* Standard 3rd-party PD/PPS charger (DFP confirmed, svid != 0x2717) */
    XmVdmResNoPdo2,      /* pdo2 == 0 (e.g. phone/host, not a PD wall charger) */
    XmVdmResAuthFail,    /* HMAC mismatch on Xiaomi charger */
    XmVdmResTimeout      /* Timed out waiting for SNK_Ready, UCSI DR_SWAP, or VDM reply */
};

typedef struct {
    PeridotBattmgrSendFn send;
    void *send_ctx;
    uint32_t phase;
    uint32_t sub_wait;          /* 0=need TX, 1=waiting GLINK reply, 2=waiting UCSI notify/delay */
    uint32_t result;
    uint32_t attempts;
    uint32_t step_idx;          /* 0..6 in peridot 7-step VDM sequence {1,2,3,4,5,7,6} */
    uint32_t poll_tries;
    uint32_t svid_tries;
    uint32_t ready_tries;
    uint32_t ucsi_inited;       /* 1 once UCSI_SET_NOTIFICATION_ENABLE + ACK succeeded on ADSP PPM */
    uint32_t ucsi_reinit_tried; /* 1 if auto-reinit was attempted in current trigger */
    uint32_t ucsi_polls;        /* READ_BUF poll count while CCI_BUSY / awaiting completion */
    uint32_t ucsi_sub;          /* 0=write cmd, 2=read buf, 3=ack, 4=done */
    uint32_t ucsi_cci;
    uint32_t dr_swapped;        /* 0=no, 1=already DFP, 2=SET_UOR succeeded, 3=SET_UOR err/tmo */
    uint32_t pd_state;          /* XM_PROP_CURRENT_STATE (0x1c) */
    uint32_t pdo2;              /* XM_PROP_PDO2 (0x20) */
    uint32_t adapter_svid;      /* XM_PROP_ADAPTER_SVID (0x1e) */
    uint32_t adapter_id;        /* XM_PROP_ADAPTER_ID (0x1d) */
    uint32_t uvdm_state;        /* XM_PROP_UVDM_STATE (0x21) */
    uint32_t seed_idx;          /* 0..9 */
    uint32_t rand_words[4];     /* 4x u32 challenge sent in cmd=5 */
    uint32_t auth_words[4];     /* 4x u32 auth digest received from cmd=5 32B GET */
    uint32_t pd_auth;           /* 0 or 1 */
    uint32_t cmd1_val;
    uint32_t cmd2_val;
    uint32_t cmd3_val;
    uint32_t expect_owner;
    uint32_t expect_op;
    uint32_t expect_prop;
    uint32_t last_err;
    uint32_t tx_cnt;
    uint32_t rx_cnt;
    uint64_t wait_until_ms;
    uint64_t inflight_since_ms;
    uint64_t done_ms;
    uint32_t rng_state;
} PeridotXmVdm;

void peridot_xm_sha256(const uint8_t *msg, uint32_t len, uint8_t out32[32]);
void peridot_xm_hmac_sha256(const uint8_t *key, uint32_t key_len,
                            const uint8_t *msg, uint32_t msg_len, uint8_t out32[32]);
void peridot_xm_calc_pd_auth(uint32_t seed_idx, const uint32_t rand_words[4],
                             uint32_t adapter_id, uint8_t out16[16]);

void peridot_xm_vdm_init(PeridotXmVdm *v, PeridotBattmgrSendFn send, void *send_ctx);
void peridot_xm_vdm_reset(PeridotXmVdm *v);
void peridot_xm_vdm_trigger(PeridotXmVdm *v, uint64_t now_ms, uint32_t entropy);
int  peridot_xm_vdm_is_active(const PeridotXmVdm *v);
int  peridot_xm_vdm_step(PeridotXmVdm *v, uint64_t now_ms);
int  peridot_xm_vdm_rx(PeridotXmVdm *v, const uint8_t *data, uint32_t length);

#ifdef __cplusplus
}
#endif
#endif
