// SPDX-License-Identifier: BSD-2-Clause-Patent
// PERIDOT_F347_SENSOR_SSC / PERIDOT_F348_SENSOR_LOG: Peridot (SM8635) ADSP QSH/SSC Sensor Hub Driver
// - Opens ADSP GLINK channel "IPCRTR" via PeridotAdspProbe
// - Runs QcomQrtr (local_node=1 APSS) with QCOM_SERVLOC (0x40) responder for ADSP PDs
// - Logs all ADSP remote QRTR services, ADSP NEW_LOOKUP queries, servloc queries & QMI IND hex
// - Connects to QMI_SNS_CLIENT_SVC (service=400 / 0x190), queries SUIDs for
//   accel / gyro / ambient_light / proximity / registry / timer, subscribes to accel & gyro @ 50Hz,
//   and decodes IEEE-754 float samples using pure integer math (no FP/NEON in XNU kernel).
// - All mutable state is heap-allocated via IOMallocData (__DATA,__data == 0 B).

#include "PeridotSensor.h"
#include "PeridotAdsp.h"
#include "qcom/QcomQrtr.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

extern "C" int sns_vsnprintf(char *buf, size_t sz, const char *fmt, va_list ap) __asm("_vsnprintf");
extern "C" int sns_snprintf(char *buf, size_t sz, const char *fmt, ...) __asm("_snprintf");
/* PERIDOT_F528_ALS_PROX_HID: external backlight DBV, GOP framebuffer APL & Goodix touch ear/palm signals (__DATA,__data == 0 B) */
extern "C" {
extern volatile int32_t  native_backlight_stats[16] __attribute__((weak_import));
extern volatile uint32_t peridot_display_off __attribute__((weak_import));
extern volatile uint32_t native_gop_ready __attribute__((weak_import));
extern volatile uint64_t native_gop_virtual __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_virtual __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_bytes __attribute__((weak_import));
extern volatile uint32_t native_legacy_gop_width __attribute__((weak_import));
extern volatile uint32_t native_legacy_gop_height __attribute__((weak_import));
extern volatile uint32_t native_touch_palm __attribute__((weak_import));
extern volatile uint32_t native_touch_count __attribute__((weak_import));
extern volatile int      native_touch_ys[10] __attribute__((weak_import));
volatile uint32_t        native_prox_near;
volatile uint32_t        native_sns_als_apl;
}

namespace {

constexpr uint32_t kSnsClientService   = 400u;   // 0x190 SNS_CLIENT_SVC_v01
constexpr uint32_t kSnsClientPort      = 100u;   // local APSS QRTR client port
constexpr uint32_t kServlocPort        = 1u;     // local APSS servloc port

constexpr uint16_t kQmiSnsClientReq    = 0x0020u;
constexpr uint16_t kQmiSnsClientResp   = 0x0020u;
constexpr uint16_t kQmiSnsReportInd    = 0x0021u;
constexpr uint16_t kQmiSnsJumboInd     = 0x0022u;

// QSH Protobuf message IDs (verified in stock vendor_a libsnsapi.so)
constexpr uint32_t kMsgStdErrorEvent   = 130u;   // 0x082
constexpr uint32_t kMsgSuidReq         = 512u;   // 0x200
constexpr uint32_t kMsgStdSensorCfg    = 513u;   // 0x201
constexpr uint32_t kMsgStdOnChangeCfg  = 514u;   // 0x202
constexpr uint32_t kMsgSuidEvent       = 768u;   // 0x300
constexpr uint32_t kMsgOem2SensorEvent = 1024u;  // 0x400 (sns_nonui / oem2)
constexpr uint32_t kMsgStdSensorEvent  = 1025u;  // 0x401

// Fixed SUID for sns_suid_sensor
constexpr uint64_t kSuidLookupLo       = 0xababababababababULL;
constexpr uint64_t kSuidLookupHi       = 0xababababababababULL;

// IEEE-754 float bit patterns (pure integer, zero FP instructions)
// PERIDOT_F355_SENSOR_200HZ: 200Hz (dt=5000us < 7500us) satisfies iOS 27 CoreMotion
// CMRelDMService::checkSrcIMUTimestamp (warns >7500us, hard-resets RelDM >20000us).
constexpr uint32_t kFloat200Hz         = 0x43480000u; // 200.0f

constexpr uint32_t kLogCap             = 12288u;
constexpr uint32_t kMaxLookups         = 16u;

enum SensorSlot : uint32_t {
    kSlotAccel  = 0,
    kSlotGyro   = 1,
    kSlotAls    = 2,
    kSlotProx   = 3,
    kSlotReg    = 4,
    kSlotTimer  = 5,
    kSlotAlsRaw = 6,
    kSlotNonUi  = 7,
    kSlotCount  = 8,
};

struct Suid {
    uint64_t lo;
    uint64_t hi;
};

struct SensorChannelInfo {
    Suid     suid;
    bool     queried;
    bool     found;
    bool     subscribed;
    uint32_t suidCount;
    uint32_t events;
    uint32_t errEvents;
    int32_t  lastErr;
    uint32_t lastStatus;
    uint64_t lastTs;
    uint32_t rawBits[4];
    int32_t  milli[4];     // value * 1000
    uint32_t dim;
};

struct LookupRecord {
    uint32_t service;
    uint32_t instance;
    uint32_t count;
};

struct SensorState {
    IOLock              *lock;
    PeridotAdspChannel  *ipcrtrCh;
    QcomQrtr             qrtr;

    uint32_t             stage;        // 0=init 1=ch_reg 2=ipcrtr_up 3=qrtr_hello 4=svc400_found 5=suid_ok 6=streaming
    int32_t              lastErr;
    uint32_t             ipcrtrUp;
    uint32_t             ipcrtrRxPkts;
    uint32_t             ipcrtrTxPkts;
    uint32_t             ipcrtrTxFail;
    uint32_t             servlocReqs;

    uint32_t             svc400Node;
    uint32_t             svc400Port;
    uint32_t             svc400Inst;
    bool                 svc400Found;

    uint16_t             nextTxn;
    uint32_t             qmiReqSent;
    uint32_t             qmiRespRx;
    uint32_t             qmiRespErr;
    uint32_t             qmiIndRx;
    uint32_t             qmiJumboRx;
    uint32_t             pbDecodeErr;
    uint32_t             indHexLogged;
    uint64_t             clientId;
    uint32_t             lastRemoteLogged;
    bool                 helloLogged;
    volatile uint32_t    reprobeReq;

    LookupRecord         lookups[kMaxLookups];
    uint32_t             lookupCount;

    SensorChannelInfo    ch[kSlotCount];

    /* PERIDOT_F528_ALS_PROX_HID: heap-resident BOLED ALS + Multi-Modal Proximity state (0 B __DATA,__data) */
    uint32_t             alsMedRing[3];
    uint32_t             alsMedCount;
    uint32_t             alsMedIdx;
    uint32_t             alsLux;
    uint32_t             alsLastSentLux;
    uint32_t             alsHeartbeatTicks;
    uint32_t             alsDispatched;
    int64_t              alsRawPho;
    int64_t              alsRawIr;
    int64_t              alsNet;
    int64_t              irNet;
    uint32_t             prevSampleDbv;
    uint32_t             prevAplPho;
    uint32_t             prevAplIr;
    bool                 hasPrevDbv;
    bool                 boledCap2167;

    /* Proximity fusion state */
    bool                 proxNear;
    bool                 proxSentOnce;
    uint32_t             proxNearHoldTicks;
    uint32_t             proxFarHoldTicks;
    uint32_t             proxDbvHold;
    uint32_t             proxAplHold;
    uint32_t             proxHoldDecayTicks;
    uint32_t             proxNearSettleTicks;
    uint32_t             proxChanges;
    uint32_t             proxReason;
    uint32_t             preRaiseLux;
    uint32_t             preRaiseDecayTicks;
    uint32_t             recentGyroPeak;
    uint32_t             gyroDecayTicks;
    int32_t              accEmaX;
    int32_t              accEmaY;
    int32_t              accEmaZ;
    bool                 accEmaInit;
    uint32_t             accProxDiv;
    uint32_t             nonUiNear;

    char                 logBuf[kLogCap];
    uint32_t             logLen;
};

// Single zero-initialized BSS pointer (keeps __DATA,__data == 0 B!)
static SensorState *gSns;
/* PERIDOT_F350_SENSOR_HID: lock-free HID bridge callback (BSS, 0 B in __DATA,__data) */
struct HidSinkBinding {
    peridot_sensor_hid_sink_t sink;
    void *ctx;
};
static volatile HidSinkBinding gHidSinkBinding;
static volatile uint32_t gHidSinkSeq;

static bool hidSinkSnapshot(HidSinkBinding *out) {
    for (;;) {
        uint32_t s1 = __atomic_load_n(&gHidSinkSeq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) { IODelay(1); continue; }
        out->sink = gHidSinkBinding.sink;
        out->ctx  = gHidSinkBinding.ctx;
        __asm__ volatile("dmb ish" ::: "memory");
        uint32_t s2 = __atomic_load_n(&gHidSinkSeq, __ATOMIC_ACQUIRE);
        if (s1 == s2) return out->sink != nullptr;
        IODelay(1);
    }
}

static const char *const kSlotNames[kSlotCount] = {
    "accel", "gyro", "ambient_light", "proximity", "registry", "timer",
    "ambient_light_raw", "NonUi"
};

static const char *const kAudioPdSvcs[] = { "avs/audio", nullptr };
static const QcomPdDomain kAdspDomains[] = {
    { "msm/adsp/root_pd",    74u, nullptr },
    { "msm/adsp/sensor_pd",  74u, nullptr },
    { "msm/adsp/audio_pd",   74u, kAudioPdSvcs },
    { "msm/adsp/charger_pd", 74u, nullptr },
};

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)rd16(p) | ((uint32_t)rd16(p + 2) << 16);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}
static void wr32(uint8_t *p, uint32_t v) {
    wr16(p, (uint16_t)(v & 0xffffu));
    wr16(p + 2, (uint16_t)(v >> 16));
}
static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)(v & 0xffffffffu));
    wr32(p + 4, (uint32_t)(v >> 32));
}

static int32_t ieee754ToMilli(uint32_t bits) {
    const int sign = (bits >> 31) ? -1 : 1;
    const int32_t exp = (int32_t)((bits >> 23) & 0xffu) - 127;
    const uint32_t frac = bits & 0x7fffffu;
    if (exp == -127) return 0;
    if (exp == 128) return sign > 0 ? 0x7fffffff : -0x7fffffff;
    const uint64_t mant = (1ULL << 23) | frac;
    const int32_t shift = exp - 23;
    uint64_t scaled = mant * 1000ULL;
    if (shift >= 0) {
        if (shift >= 30) return sign > 0 ? 2000000000 : -2000000000;
        scaled <<= (unsigned)shift;
    } else {
        const unsigned rsh = (unsigned)(-shift);
        if (rsh >= 63u) return 0;
        scaled = (scaled + (1ULL << (rsh - 1u))) >> rsh;
    }
    if (scaled > 2000000000ULL) scaled = 2000000000ULL;
    return sign * (int32_t)scaled;
}

static void snsLogLocked(SensorState *st, const char *fmt, ...);

// ---- PERIDOT_F528_ALS_PROX_HID: Pure-integer BOLED TSL2522 ALS & Ear-Call Proximity Fusion ----
// BEGIN_F528_PURE_ALGO

struct PeridotBoledPoint528 {
    uint32_t dbv;
    uint32_t caliAls;
    uint32_t caliIr;
};

// Exact 25-point N16T BOLED OLED self-emission calibration table from POCO F6
// /odm/etc/sensors/config/lightSensorConfig.json (panel_Info_cali_ori.data_w, __TEXT,__const).
static const PeridotBoledPoint528 kPeridotBoledLut528[25] = {
    {    0u,      0u,     0u },
    {   10u,   1789u,   316u },
    {   50u,   5095u,   863u },
    {  100u,   8021u,  1368u },
    {  150u,  11389u,  1895u },
    {  200u,  14653u,  2421u },
    {  250u,  17305u,  2874u },
    {  300u,  20653u,  3411u },
    {  350u,  24716u,  4179u },
    {  400u,  26547u,  4463u },
    {  450u,  28663u,  4800u },
    {  500u,  30926u,  5137u },
    {  550u,  33200u,  5474u },
    {  600u,  35853u,  5853u },
    {  650u,  38695u,  6274u },
    {  800u,  46863u,  7474u },
    {  950u,  53547u,  8421u },
    { 1100u,  60747u,  9453u },
    { 1250u,  68042u, 10484u },
    { 1400u,  74947u, 11432u },
    { 1550u,  82358u, 12442u },
    { 1700u,  88989u, 13347u },
    { 1850u,  96589u, 14368u },
    { 2047u, 106063u, 15579u },
    { 2167u, 113505u, 16642u },
};

static int64_t ieee754ToInt64_528(uint32_t bits) {
    const int64_t sign = (bits >> 31) ? -1LL : 1LL;
    const int32_t exp = (int32_t)((bits >> 23) & 0xffu) - 127;
    const uint32_t frac = bits & 0x7fffffu;
    if (exp < 0) return 0;
    if (exp >= 62) return sign > 0 ? 0x3fffffffffffffffLL : -0x3fffffffffffffffLL;
    const uint64_t mant = (1ULL << 23) | (uint64_t)frac;
    uint64_t val = 0;
    if (exp >= 23) {
        val = mant << (unsigned)(exp - 23);
    } else {
        const unsigned rsh = (unsigned)(23 - exp);
        val = (mant + (1ULL << (rsh - 1u))) >> rsh;
    }
    return sign * (int64_t)val;
}

static void interpolateBoledCali528(uint32_t dbv, bool capAt2167, int64_t *outAls, int64_t *outIr) {
    if (dbv == 0u) {
        *outAls = 0;
        *outIr = 0;
        return;
    }
    if (dbv > 4095u) dbv = 4095u;
    if (dbv >= 2167u) {
        if (capAt2167 || dbv == 2167u) {
            *outAls = 113505LL;
            *outIr  = 16642LL;
            return;
        }
        // Linear HBM continuation using measured 1100..2167 slope (52758/1067 als, 7189/1067 ir)
        const uint64_t d = (uint64_t)(dbv - 2167u);
        *outAls = 113505LL + (int64_t)((d * 52758ULL + 533ULL) / 1067ULL);
        *outIr  = 16642LL  + (int64_t)((d * 7189ULL  + 533ULL) / 1067ULL);
        return;
    }
    for (unsigned i = 1u; i < 25u; ++i) {
        const PeridotBoledPoint528 &hi = kPeridotBoledLut528[i];
        if (dbv <= hi.dbv) {
            const PeridotBoledPoint528 &lo = kPeridotBoledLut528[i - 1u];
            const uint64_t span = (uint64_t)(hi.dbv - lo.dbv);
            const uint64_t num  = (uint64_t)(dbv - lo.dbv);
            *outAls = (int64_t)lo.caliAls + (int64_t)(((uint64_t)(hi.caliAls - lo.caliAls) * num + span / 2ULL) / span);
            *outIr  = (int64_t)lo.caliIr  + (int64_t)(((uint64_t)(hi.caliIr  - lo.caliIr)  * num + span / 2ULL) / span);
            return;
        }
    }
    *outAls = 113505LL;
    *outIr  = 16642LL;
}

// Pure-integer 3-zone BGRX8888 OLED pixel APL estimator over POCO F6's under-display
// TSL2522 sensor aperture at (X=895, Y=50) on 1220x2712 N16T panel (lightSensorConfig.json
// cwbInfo: Center="895,50", Radius="20..75", PowPara="1.3,2.1").
//   - Inner core (70%): 7x7 = 49 pixels directly over (895, 50), dx,dy in [-24..+24] step 8
//   - Mid halo   (26%): 5x5 = 25 pixels around top-right aperture, X in [775..1015], Y in [14..240]
//   - Panel body  (4%): 4x4 = 16 coarse pixels for lateral glass waveguide residual scatter
// Normalized so pure black (0,0,0) -> 0 permille and pure white (255,255,255) -> 1000 permille.
static void computePeridotApertureAplFromFb528(const uint8_t *fbBase,
                                               uint64_t rowBytes,
                                               uint32_t width,
                                               uint32_t height,
                                               uint32_t *outPhoPermille,
                                               uint32_t *outIrPermille) {
    if (!fbBase || width < 64u || height < 64u || rowBytes < (uint64_t)width * 4ULL) {
        if (outPhoPermille) *outPhoPermille = 1000u;
        if (outIrPermille)  *outIrPermille  = 1000u;
        return;
    }

    auto clampCoord = [](int32_t v, uint32_t lim) -> uint32_t {
        if (v <= 0) return 0u;
        if ((uint32_t)v >= lim) return lim - 1u;
        return (uint32_t)v;
    };
    auto readEnergy = [&](uint32_t x, uint32_t y, uint64_t &accPho, uint64_t &accIr) {
        const uint8_t *p = fbBase + (uint64_t)y * rowBytes + (uint64_t)x * 4ULL;
        const uint32_t b = p[0];
        const uint32_t g = p[1];
        const uint32_t r = p[2];
        const uint32_t r2 = r * r;
        const uint32_t g2 = g * g;
        const uint32_t b2 = b * b;
        accPho += (uint64_t)(260u * r2 + 620u * g2 + 120u * b2); // white = 65,025,000
        accIr  += (uint64_t)(540u * r2 + 360u * g2 + 100u * b2); // white = 65,025,000
    };

    const int32_t cx = (int32_t)(((uint64_t)895u * width + 610u) / 1220u);
    const int32_t cy = (int32_t)(((uint64_t)50u  * height + 1356u) / 2712u);

    uint64_t inPho = 0, inIr = 0;
    for (int32_t dy = -24; dy <= 24; dy += 8) {
        const uint32_t y = clampCoord(cy + (int32_t)((int64_t)dy * height / 2712LL), height);
        for (int32_t dx = -24; dx <= 24; dx += 8) {
            const uint32_t x = clampCoord(cx + (int32_t)((int64_t)dx * width / 1220LL), width);
            readEnergy(x, y, inPho, inIr);
        }
    }

    static const uint16_t kHaloX[5] = { 775u, 835u, 895u, 955u, 1015u };
    static const uint16_t kHaloY[5] = {  14u,  50u,  95u, 160u,  240u };
    uint64_t haPho = 0, haIr = 0;
    for (unsigned iy = 0; iy < 5u; ++iy) {
        const uint32_t y = clampCoord((int32_t)(((uint64_t)kHaloY[iy] * height) / 2712u), height);
        for (unsigned ix = 0; ix < 5u; ++ix) {
            const uint32_t x = clampCoord((int32_t)(((uint64_t)kHaloX[ix] * width) / 1220u), width);
            readEnergy(x, y, haPho, haIr);
        }
    }

    static const uint16_t kBodyX[4] = { 200u, 480u, 740u, 1020u };
    static const uint16_t kBodyY[4] = { 400u, 1000u, 1700u, 2400u };
    uint64_t boPho = 0, boIr = 0;
    for (unsigned iy = 0; iy < 4u; ++iy) {
        const uint32_t y = clampCoord((int32_t)(((uint64_t)kBodyY[iy] * height) / 2712u), height);
        for (unsigned ix = 0; ix < 4u; ++ix) {
            const uint32_t x = clampCoord((int32_t)(((uint64_t)kBodyX[ix] * width) / 1220u), width);
            readEnergy(x, y, boPho, boIr);
        }
    }

    const uint64_t avgInPho = (inPho + 24ULL) / 49ULL;
    const uint64_t avgInIr  = (inIr  + 24ULL) / 49ULL;
    const uint64_t avgHaPho = (haPho + 12ULL) / 25ULL;
    const uint64_t avgHaIr  = (haIr  + 12ULL) / 25ULL;
    const uint64_t avgBoPho = (boPho +  8ULL) / 16ULL;
    const uint64_t avgBoIr  = (boIr  +  8ULL) / 16ULL;

    const uint64_t combPho = 700ULL * avgInPho + 260ULL * avgHaPho + 40ULL * avgBoPho;
    const uint64_t combIr  = 700ULL * avgInIr  + 260ULL * avgHaIr  + 40ULL * avgBoIr;
    uint32_t pPho = (uint32_t)((combPho + 32512500ULL) / 65025000ULL);
    uint32_t pIr  = (uint32_t)((combIr  + 32512500ULL) / 65025000ULL);
    if (pPho > 1000u) pPho = 1000u;
    if (pIr  > 1000u) pIr  = 1000u;
    if (outPhoPermille) *outPhoPermille = pPho;
    if (outIrPermille)  *outIrPermille  = pIr;
}

// Verified instruction-by-instruction in vendor.xiaomi.sensor.citsensorservice.aidl
// alsAlgo::process (0x8ba04..0x8bcf4):
//   - Saturation threshold: raw > 16,777,048.0 (0x416ffeeb00000000) -> 200,000 Lux (0x48435000)
//   - Normalization divisor: 25,600.0 (0x40d9000000000000 @ 0x8bcbc)
//   - Low-IR  (irNet/alsNet <  0.728): ((1.297*alsNet + 0.0*irNet) / 25600.0) * 75.131
//   - High-IR (irNet/alsNet >= 0.728): ((1.250*alsNet - 0.312*irNet) / 25600.0) * 62.477
static uint32_t computePeridotBoledLuxRaw528(int64_t rawPhotopic, int64_t rawIr,
                                             uint32_t effDbv, bool capAt2167,
                                             uint32_t aplPhoPermille, uint32_t aplIrPermille,
                                             bool dbvUnconfirmed,
                                             int64_t *outAlsNet, int64_t *outIrNet) {
    if (rawPhotopic < 0) rawPhotopic = 0;
    if (rawIr < 0) rawIr = 0;
    if (aplPhoPermille > 1000u) aplPhoPermille = 1000u;
    if (aplIrPermille  > 1000u) aplIrPermille  = 1000u;

    int64_t lutAls = 0, lutIr = 0;
    interpolateBoledCali528(effDbv, capAt2167, &lutAls, &lutIr);
    int64_t selfAls = (lutAls * (int64_t)aplPhoPermille + 500LL) / 1000LL;
    int64_t selfIr  = (lutIr  * (int64_t)aplIrPermille  + 500LL) / 1000LL;
    if (dbvUnconfirmed) {
        const int64_t capAls = (rawPhotopic * 3LL) / 4LL;
        const int64_t capIr  = (rawIr * 3LL) / 4LL;
        if (selfAls > capAls) selfAls = capAls;
        if (selfIr  > capIr)  selfIr  = capIr;
    }

    const int64_t alsNet = (rawPhotopic > selfAls) ? (rawPhotopic - selfAls) : 0;
    const int64_t irNet  = (rawIr > selfIr) ? (rawIr - selfIr) : 0;
    if (outAlsNet) *outAlsNet = alsNet;
    if (outIrNet)  *outIrNet  = irNet;
    if (rawPhotopic > 16777048LL || rawIr > 16777048LL) return 200000u;
    if (alsNet <= 0) return 0u;

    int64_t luxMilli = 0;
    if (irNet * 1000LL < alsNet * 728LL) {
        // Low-IR (LED / fluorescent / indoor): alsNet * (1.297 * 75.131) / 25600.0 * 1000 milli-lux
        luxMilli = (alsNet * 97444907LL + 12800000LL) / 25600000LL;
    } else {
        // High-IR (sunlight / incandescent): (1.250*alsNet - 0.312*irNet) * 62.477 / 25600.0 * 1000 milli-lux
        const int64_t dot = alsNet * 1250LL - irNet * 312LL;
        if (dot <= 0) return 0u;
        luxMilli = (dot * 62477LL + 12800000LL) / 25600000LL;
    }
    if (luxMilli <= 0) return 0u;
    // Preserve 1 lux resolution in very dim rooms (alsNet > 0 with >= 0.35 lux -> 1 lux)
    if (luxMilli >= 350LL && luxMilli < 1000LL) return 1u;
    uint64_t lux = (uint64_t)((luxMilli + 500LL) / 1000LL);
    if (lux > 200000ULL) lux = 200000ULL;
    return (uint32_t)lux;
}

static uint32_t median3U32_528(uint32_t a, uint32_t b, uint32_t c) {
    if (a > b) { uint32_t t = a; a = b; b = t; }
    if (b > c) { uint32_t t = b; b = c; c = t; }
    if (a > b) { uint32_t t = a; a = b; b = t; }
    return b;
}

struct PeridotProxInput528 {
    int32_t  ax;              // QSH accel milli-m/s^2 (flat face-up = 0,0,+9807; upright = 0,+9807,0)
    int32_t  ay;
    int32_t  az;
    bool     accelValid;
    uint32_t alsLux;
    bool     alsValid;
    bool     palm;            // Goodix Berlin hardware palm/ear flag (rep[2] & 0x10)
    bool     upperEarTouch;   // Multi-contact ear/cheek touch in upper third of panel
    bool     nonUi;           // ADSP QSH NonUi event >= 1
    uint32_t recentGyroPeak;  // Peak |gyro| in milli-rad/s over recent ~2.5s window
    uint32_t preRaiseLux;     // Ambient lux baseline observed while viewing/unoccluded
    uint32_t panelDbv;        // Live/peak-held DSI 0x51 DBV (0..4095, 0 when settled off)
    uint32_t panelApl;        // Live/peak-held aperture APL (0..1000, 0 when settled off)
    bool     accelOnlyTick;   // true on 20 Hz accel tick (false on fresh ~10 Hz ALS tick)
    bool     inPostNearSettle;// true during ~600 ms optical settle window after entering NEAR
};

// Reason bitmask: 0x01=palm, 0x02=upperTouch, 0x04=nonUi, 0x08=opticalDark+earTilt, 0x10=holdLatch
static bool StepPeridotProximity528(const PeridotProxInput528 &in,
                                    bool curNear,
                                    uint32_t &nearHold,
                                    uint32_t &farHold,
                                    uint32_t &outReason) {
    const int32_t aax = (in.ax < 0) ? -in.ax : in.ax;
    const int32_t aay = (in.ay < 0) ? -in.ay : in.ay;
    const int32_t aaz = (in.az < 0) ? -in.az : in.az;

    // 1. Flat tabletop guard (within ~37 deg of flat face-up +9807 or face-down -9807)
    const bool isFlat = in.accelValid && (aaz >= 7800 && aax < 4400 && aay < 4400);
    // 2. Upside-down pocket guard (matches Xiaomi sns_nonui.json param1 = -3.50 m/s^2)
    const bool isUpsideDown = in.accelValid && (in.ay < -3500);
    // 3. Ear-call posture: upright portrait or sideways-reclined ear hold, screen not flat face-up
    const bool isEarPosture = in.accelValid && !isFlat && !isUpsideDown &&
                              (in.ay > 1800 || (aax > 4500 && in.ay > -1000)) &&
                              (in.az < 6500);
    // 4. Vertical ear-plane hold (screen plane near-vertical against ear, |az| < 5500)
    const bool isVerticalEar = isEarPosture && (aaz < 5500);

    const uint32_t oledSkinFloor = (in.panelDbv * (in.panelApl + 100u)) / 5000u;
    const uint32_t darkCeil = 8u + oledSkinFloor;
    const bool strongDrop = (in.alsLux == 0u) ||
                            (in.alsLux <= darkCeil && in.alsLux * 4u <= in.preRaiseLux);
    const bool highDbvEarDrop = (oledSkinFloor >= 20u) && (aaz < 2500) && (in.ay > 4000) &&
                                (in.alsLux <= darkCeil) && (in.alsLux * 5u <= in.preRaiseLux * 2u);
    const bool capEar = in.palm || in.upperEarTouch || in.nonUi;
    const bool opticalDark = in.alsValid &&
                             (in.preRaiseLux >= 4u) &&
                             (strongDrop || highDbvEarDrop) &&
                             (in.recentGyroPeak >= 400u || aaz < 4200);

    uint32_t rsn = 0u;
    if (in.palm)          rsn |= 0x01u;
    if (in.upperEarTouch) rsn |= 0x02u;
    if (in.nonUi)         rsn |= 0x04u;
    if (opticalDark)      rsn |= 0x08u;

    if (!curNear) {
        farHold = 0u;
        const bool wantNear = (isEarPosture && capEar) || (isVerticalEar && opticalDark);
        if (wantNear) {
            if (capEar) {
                nearHold = 0u;
                outReason = rsn;
                return true;
            }
            if (!in.accelOnlyTick) {
                ++nearHold;
                // Pure optical requires 2 fresh ALS ticks (~200ms) so accel ticks never double-count
                if (nearHold >= 2u) {
                    nearHold = 0u;
                    outReason = rsn;
                    return true;
                }
            }
        } else if (!isVerticalEar || capEar || !in.accelOnlyTick) {
            nearHold = 0u;
        }
        outReason = 0u;
        return false;
    }

    // Currently NEAR: hold steady at ear (immune to minor stray light leak & OLED blanking spikes),
    // release cleanly on pull-away / viewing tilt
    nearHold = 0u;
    uint32_t recoverThr = 8u + oledSkinFloor;
    if (in.preRaiseLux > 0u) {
        uint32_t propThr = (in.preRaiseLux * 9u) / 20u; // 45% of pre-raise ambient lux
        if (propThr < 3u) propThr = 3u;
        if (propThr > 60u) propThr = 60u;
        recoverThr = propThr + oledSkinFloor;
        if (in.preRaiseLux >= 12u) {
            const uint32_t maxThr = (in.preRaiseLux * 3u) / 4u;
            if (recoverThr > maxThr && maxThr > 8u) recoverThr = maxThr;
        }
    }
    const bool lightReturned = in.alsValid && !in.inPostNearSettle && (in.alsLux >= recoverThr);
    const bool loweredToView = in.accelValid && (isFlat || isUpsideDown || in.az >= 5800);

    if (!capEar && loweredToView) {
        ++farHold;
        if (farHold >= 2u) {
            farHold = 0u;
            outReason = 0u;
            return false;
        }
    } else if (!capEar && lightReturned) {
        if (!in.accelOnlyTick) {
            ++farHold;
            if (farHold >= 2u) {
                farHold = 0u;
                outReason = 0u;
                return false;
            }
        }
    } else {
        farHold = 0u;
    }
    outReason = rsn ? rsn : 0x10u;
    return true;
}

// END_F528_PURE_ALGO

static uint32_t readLivePanelDbv528(bool *outDispOff, bool *outDbvUnconfirmed) {
    const bool dispOff = (&peridot_display_off) &&
                         (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
    if (outDispOff) *outDispOff = dispOff;
    if (dispOff) {
        if (outDbvUnconfirmed) *outDbvUnconfirmed = false;
        return 0u;
    }
    if (!&native_backlight_stats) {
        if (outDbvUnconfirmed) *outDbvUnconfirmed = true;
        return 307u;
    }
    const int32_t cur = __atomic_load_n(&native_backlight_stats[3], __ATOMIC_RELAXED);
    if (cur >= 0) {
        if (outDbvUnconfirmed) *outDbvUnconfirmed = false;
        return (uint32_t)cur;
    }
    // Before PeridotBacklight sends its first DSI 0x51, panel remains at UEFI boot default (0x133 = 307)
    if (outDbvUnconfirmed) *outDbvUnconfirmed = true;
    return 307u;
}

static void sampleLiveSensorApertureApl528(bool dispOff, uint32_t *outPhoPermille, uint32_t *outIrPermille) {
    if (dispOff) {
        *outPhoPermille = 0u;
        *outIrPermille  = 0u;
        return;
    }
    uint64_t va = 0ULL;
    if (&native_gop_ready && __atomic_load_n(&native_gop_ready, __ATOMIC_ACQUIRE) != 0u && &native_gop_virtual) {
        va = __atomic_load_n(&native_gop_virtual, __ATOMIC_RELAXED);
    } else if (&native_legacy_gop_virtual) {
        va = __atomic_load_n(&native_legacy_gop_virtual, __ATOMIC_RELAXED);
    }
    const uint32_t w = (&native_legacy_gop_width)  ? __atomic_load_n(&native_legacy_gop_width, __ATOMIC_RELAXED)  : 0u;
    const uint32_t h = (&native_legacy_gop_height) ? __atomic_load_n(&native_legacy_gop_height, __ATOMIC_RELAXED) : 0u;
    const uint64_t totalBytes = (&native_legacy_gop_bytes) ? __atomic_load_n(&native_legacy_gop_bytes, __ATOMIC_RELAXED) : 0ULL;
    if (va < 0xfffffff000000000ULL || w < 1024u || w > 4096u || h < 1024u || h > 8192u ||
        totalBytes < (uint64_t)w * (uint64_t)h * 4ULL) {
        *outPhoPermille = 1000u;
        *outIrPermille  = 1000u;
        return;
    }
    const uint64_t rowBytes = totalBytes / (uint64_t)h;
    if (rowBytes < (uint64_t)w * 4ULL || (rowBytes & 3ULL) != 0ULL) {
        *outPhoPermille = 1000u;
        *outIrPermille  = 1000u;
        return;
    }
    computePeridotApertureAplFromFb528(reinterpret_cast<const uint8_t *>(va),
                                       rowBytes, w, h, outPhoPermille, outIrPermille);
}

static bool readUpperEarTouch528() {
    if (!&native_touch_count || !&native_touch_ys) return false;
    const uint32_t cnt = __atomic_load_n(&native_touch_count, __ATOMIC_RELAXED);
    if (cnt < 2u || cnt > 10u) return false;
    uint32_t upperCnt = 0u;
    for (uint32_t i = 0u; i < cnt && i < 10u; ++i) {
        const int y = __atomic_load_n(&native_touch_ys[i], __ATOMIC_RELAXED);
        if (y >= 0 && y <= 24000) ++upperCnt; // Upper ~36% of 0..65535 screen (earpiece/cheek zone)
    }
    return upperCnt >= 2u;
}

static void updateProximityFusionLocked(SensorState *st, bool alsTick) {
    const bool palm = (&native_touch_palm) && (__atomic_load_n(&native_touch_palm, __ATOMIC_RELAXED) != 0u);
    const bool upperTouch = readUpperEarTouch528();
    const bool alsValid = (st->alsMedCount > 0u) || (st->ch[kSlotAls].events > 0u);

    bool dispOff = false;
    const uint32_t curDbv = readLivePanelDbv528(&dispOff, nullptr);
    const uint32_t panelDbv = dispOff ? 0u : curDbv;
    const uint32_t panelApl = dispOff ? 0u : __atomic_load_n(&native_sns_als_apl, __ATOMIC_RELAXED);

    // Peak-hold DBV & max APL across ~600 ms (6 fresh ALS ticks) so display blanking/fade-out
    // never collapses oledSkinFloor before the last bright-frame TSL2522 integration flushes.
    if (panelDbv > st->proxDbvHold) {
        st->proxDbvHold = panelDbv;
        if (panelApl > st->proxAplHold) st->proxAplHold = panelApl;
        st->proxHoldDecayTicks = 0u;
    } else if (panelDbv == st->proxDbvHold && panelApl >= st->proxAplHold) {
        st->proxAplHold = panelApl;
        st->proxHoldDecayTicks = 0u;
    } else if (alsTick) {
        if (++st->proxHoldDecayTicks >= 6u) {
            st->proxDbvHold = panelDbv;
            st->proxAplHold = panelApl;
            st->proxHoldDecayTicks = 0u;
        }
    }
    if (st->proxNear && alsTick && st->proxNearSettleTicks > 0u) {
        --st->proxNearSettleTicks;
    }
    const uint32_t effHoldDbv = st->proxDbvHold;
    const uint32_t effHoldApl = st->proxAplHold;
    const uint32_t darkCeil = 8u + (effHoldDbv * (effHoldApl + 100u)) / 5000u;

    // Refresh pre-raise ambient baseline when viewing/flat, without clobbering during a 350ms raise-to-ear motion
    if (!st->proxNear && !palm && !upperTouch && alsValid) {
        const int32_t aaz = (st->accEmaZ < 0) ? -st->accEmaZ : st->accEmaZ;
        const bool inVerticalEar = st->accEmaInit && (st->accEmaY > 1800) && (aaz < 4500);
        if (!st->accEmaInit || st->accEmaZ >= 5500 || aaz >= 7800 || st->alsLux >= st->preRaiseLux) {
            st->preRaiseLux = st->alsLux;
            st->preRaiseDecayTicks = 0u;
        } else if (!inVerticalEar && st->alsLux > darkCeil && ++st->preRaiseDecayTicks >= 10u) {
            st->preRaiseLux = st->alsLux;
            st->preRaiseDecayTicks = 0u;
        }
    }

    PeridotProxInput528 pin = {};
    pin.ax = st->accEmaX;
    pin.ay = st->accEmaY;
    pin.az = st->accEmaZ;
    pin.accelValid = st->accEmaInit;
    pin.alsLux = st->alsLux;
    pin.alsValid = alsValid;
    pin.palm = palm;
    pin.upperEarTouch = upperTouch;
    pin.nonUi = (st->nonUiNear != 0u);
    pin.recentGyroPeak = st->recentGyroPeak;
    pin.preRaiseLux = st->preRaiseLux;
    pin.panelDbv = effHoldDbv;
    pin.panelApl = effHoldApl;
    pin.accelOnlyTick = !alsTick;
    pin.inPostNearSettle = (st->proxNearSettleTicks > 0u);

    uint32_t reason = 0u;
    const bool nextNear = StepPeridotProximity528(
        pin, st->proxNear, st->proxNearHoldTicks, st->proxFarHoldTicks, reason);
    st->proxReason = reason;

    if (nextNear != st->proxNear || !st->proxSentOnce) {
        const bool changed = (nextNear != st->proxNear);
        st->proxNear = nextNear;
        st->proxSentOnce = true;
        __atomic_store_n(&native_prox_near, nextNear ? 1u : 0u, __ATOMIC_RELEASE);
        if (changed) {
            st->proxChanges++;
            st->proxNearSettleTicks = nextNear ? 6u : 0u;
            snsLogLocked(st, "[sns] F528 PRX: near=%u rsn=0x%x lux=%u/%u palm=%u ut=%u nui=%u acc=(%d,%d,%d)\n",
                         nextNear ? 1u : 0u, reason, st->alsLux, st->preRaiseLux,
                         palm ? 1u : 0u, upperTouch ? 1u : 0u, st->nonUiNear,
                         st->accEmaX, st->accEmaY, st->accEmaZ);
        }
        st->ch[kSlotProx].events = st->proxChanges;
        st->ch[kSlotProx].milli[0] = nextNear ? 1 : 0;
        HidSinkBinding hb;
        if (hidSinkSnapshot(&hb)) {
            const int32_t level = nextNear ? 0 : 1000;
            hb.sink(3u, nextNear ? 1 : 0, level, (int32_t)reason, hb.ctx);
        }
    }
}

static void snsLogLocked(SensorState *st, const char *fmt, ...) {
    if (!st || st->logLen >= kLogCap - 2u) return;
    char tmp[224];
    va_list ap;
    va_start(ap, fmt);
    int n = sns_vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    uint32_t len = (uint32_t)n;
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1u;
    uint32_t avail = kLogCap - 1u - st->logLen;
    if (len > avail) len = avail;
    if (len > 0u) {
        memcpy(st->logBuf + st->logLen, tmp, len);
        st->logLen += len;
        st->logBuf[st->logLen] = '\0';
    }
}

static void snsLogHexLocked(SensorState *st, const char *tag, const uint8_t *buf, uint32_t len) {
    char hex[128];
    const uint32_t n = len < 40u ? len : 40u;
    uint32_t at = 0;
    for (uint32_t i = 0; i < n && at + 3u < sizeof(hex); ++i) {
        static const char kHex[] = "0123456789abcdef";
        hex[at++] = kHex[(buf[i] >> 4) & 0xfu];
        hex[at++] = kHex[buf[i] & 0xfu];
    }
    hex[at] = '\0';
    snsLogLocked(st, "[sns] %s len=%u hex=%s\n", tag, len, hex);
}

// ---- Minimal Protobuf encoder/decoder (stack-only, no allocation) ----

struct PbBuf {
    uint8_t *p;
    uint32_t len;
    uint32_t cap;
    bool     err;
};

static void pbPutByte(PbBuf *b, uint8_t v) {
    if (b->len < b->cap) b->p[b->len++] = v;
    else b->err = true;
}

static void pbPutVarint(PbBuf *b, uint64_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v) byte |= 0x80u;
        pbPutByte(b, byte);
    } while (v);
}

static void pbPutTag(PbBuf *b, uint32_t field, uint32_t wireType) {
    pbPutVarint(b, ((uint64_t)field << 3) | (wireType & 7u));
}

static void pbPutFixed32(PbBuf *b, uint32_t v) {
    uint8_t tmp[4];
    wr32(tmp, v);
    for (unsigned i = 0; i < 4u; ++i) pbPutByte(b, tmp[i]);
}

static void pbPutFixed64(PbBuf *b, uint64_t v) {
    uint8_t tmp[8];
    wr64(tmp, v);
    for (unsigned i = 0; i < 8u; ++i) pbPutByte(b, tmp[i]);
}

static void pbPutBytes(PbBuf *b, uint32_t field, const void *data, uint32_t len) {
    pbPutTag(b, field, 2u);
    pbPutVarint(b, len);
    const uint8_t *s = static_cast<const uint8_t *>(data);
    for (uint32_t i = 0; i < len; ++i) pbPutByte(b, s[i]);
}

static bool pbReadVarint(const uint8_t *buf, uint32_t len, uint32_t *pos, uint64_t *out) {
    uint64_t v = 0;
    unsigned shift = 0;
    while (*pos < len && shift < 64u) {
        uint8_t b = buf[(*pos)++];
        v |= (uint64_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0u) {
            *out = v;
            return true;
        }
        shift += 7u;
    }
    return false;
}

static bool pbSkipField(const uint8_t *buf, uint32_t len, uint32_t *pos, uint32_t wt) {
    if (wt == 0u) {
        uint64_t dummy = 0;
        return pbReadVarint(buf, len, pos, &dummy);
    }
    if (wt == 1u) {
        if (*pos + 8u > len) return false;
        *pos += 8u;
        return true;
    }
    if (wt == 2u) {
        uint64_t flen = 0;
        if (!pbReadVarint(buf, len, pos, &flen) || flen > len - *pos) return false;
        *pos += (uint32_t)flen;
        return true;
    }
    if (wt == 5u) {
        if (*pos + 4u > len) return false;
        *pos += 4u;
        return true;
    }
    return false;
}

static bool parseSuid(const uint8_t *buf, uint32_t len, Suid *out) {
    out->lo = 0;
    out->hi = 0;
    uint32_t pos = 0;
    bool gotLo = false, gotHi = false;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(buf, len, &pos, &tag)) return false;
        const uint32_t fn = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 1u && pos + 8u <= len) {
            out->lo = rd64(buf + pos); pos += 8u; gotLo = true;
        } else if (fn == 2u && wt == 1u && pos + 8u <= len) {
            out->hi = rd64(buf + pos); pos += 8u; gotHi = true;
        } else if (!pbSkipField(buf, len, &pos, wt)) {
            return false;
        }
    }
    return gotLo || gotHi;
}

// ---- QMI SNS_CLIENT request builder & sender ----

static int sendSnsClientRequestLocked(SensorState *st, const Suid &suid, uint32_t msgId,
                                      const uint8_t *innerPayload, uint32_t innerLen) {
    if (!st->svc400Found || !st->ipcrtrUp) return -1;

    uint8_t suidBuf[24];
    PbBuf pbSuid = { suidBuf, 0, sizeof(suidBuf), false };
    pbPutTag(&pbSuid, 1u, 1u); pbPutFixed64(&pbSuid, suid.lo);
    pbPutTag(&pbSuid, 2u, 1u); pbPutFixed64(&pbSuid, suid.hi);

    uint8_t suspBuf[8];
    PbBuf pbSusp = { suspBuf, 0, sizeof(suspBuf), false };
    pbPutTag(&pbSusp, 1u, 0u); pbPutVarint(&pbSusp, 0u);
    pbPutTag(&pbSusp, 2u, 0u); pbPutVarint(&pbSusp, 0u);

    uint8_t stdReqBuf[128];
    PbBuf pbStdReq = { stdReqBuf, 0, sizeof(stdReqBuf), false };
    if (innerPayload && innerLen > 0u) {
        pbPutBytes(&pbStdReq, 2u, innerPayload, innerLen);
    }

    uint8_t reqPb[200];
    PbBuf pbReq = { reqPb, 0, sizeof(reqPb), false };
    pbPutBytes(&pbReq, 1u, pbSuid.p, pbSuid.len);
    pbPutTag(&pbReq, 2u, 5u); pbPutFixed32(&pbReq, msgId);
    pbPutBytes(&pbReq, 3u, pbSusp.p, pbSusp.len);
    pbPutBytes(&pbReq, 4u, pbStdReq.p, pbStdReq.len);
    if (pbSuid.err || pbSusp.err || pbStdReq.err || pbReq.err) return -2;

    uint8_t qmi[256];
    const uint16_t tlv1Len = (uint16_t)(2u + pbReq.len);
    const uint16_t tlvTotal = (uint16_t)((3u + tlv1Len) + 4u);
    if ((uint32_t)QCOM_QMI_HEADER + tlvTotal > sizeof(qmi)) return -3;

    uint16_t txn = (uint16_t)(st->nextTxn + 1u);
    if (txn == 0u) txn = 1u;
    st->nextTxn = txn;
    qmi[0] = QCOM_QMI_REQUEST;
    wr16(qmi + 1, txn);
    wr16(qmi + 3, kQmiSnsClientReq);
    wr16(qmi + 5, tlvTotal);

    uint32_t off = QCOM_QMI_HEADER;
    qmi[off++] = 0x01u;
    wr16(qmi + off, tlv1Len); off += 2u;
    wr16(qmi + off, (uint16_t)pbReq.len); off += 2u;
    memcpy(qmi + off, pbReq.p, pbReq.len); off += pbReq.len;

    qmi[off++] = 0x10u;
    wr16(qmi + off, 1u); off += 2u;
    qmi[off++] = 0x00u;

    int rc = qcom_qrtr_send_data(&st->qrtr, kSnsClientPort, st->svc400Node, st->svc400Port, qmi, off);
    if (rc == 0) st->qmiReqSent++;
    return rc;
}

static int sendSuidQueryLocked(SensorState *st, uint32_t slot) {
    if (slot >= kSlotCount) return -1;
    const char *dt = kSlotNames[slot];
    uint8_t suidReqBuf[64];
    PbBuf pb = { suidReqBuf, 0, sizeof(suidReqBuf), false };
    pbPutBytes(&pb, 1u, dt, (uint32_t)strlen(dt));
    pbPutTag(&pb, 2u, 0u); pbPutVarint(&pb, 1u); // register_updates = true
    pbPutTag(&pb, 3u, 0u); pbPutVarint(&pb, 0u); // default_only = false (discover all instances)
    if (pb.err) return -2;

    Suid lookup = { kSuidLookupLo, kSuidLookupHi };
    int rc = sendSnsClientRequestLocked(st, lookup, kMsgSuidReq, pb.p, pb.len);
    snsLogLocked(st, "[sns] query SUID '%s' rc=%d\n", dt, rc);
    return rc;
}

static int sendSensorSubscribeLocked(SensorState *st, uint32_t slot) {
    if (slot >= kSlotCount || !st->ch[slot].found) return -1;
    int rc = 0;
    if (slot == kSlotAccel || slot == kSlotGyro) {
        uint8_t cfgBuf[16];
        PbBuf pb = { cfgBuf, 0, sizeof(cfgBuf), false };
        pbPutTag(&pb, 1u, 5u); pbPutFixed32(&pb, kFloat200Hz); // 200.0 Hz
        rc = sendSnsClientRequestLocked(st, st->ch[slot].suid, kMsgStdSensorCfg, pb.p, pb.len);
        snsLogLocked(st, "[sns] subscribe '%s' 200Hz suid=%016llx:%016llx rc=%d\n",
                     kSlotNames[slot],
                     (unsigned long long)st->ch[slot].suid.hi,
                     (unsigned long long)st->ch[slot].suid.lo, rc);
    } else if (slot == kSlotAls || slot == kSlotProx || slot == kSlotAlsRaw || slot == kSlotNonUi) {
        rc = sendSnsClientRequestLocked(st, st->ch[slot].suid, kMsgStdOnChangeCfg, nullptr, 0u);
        snsLogLocked(st, "[sns] subscribe '%s' on-change rc=%d\n", kSlotNames[slot], rc);
    }
    if (rc == 0) st->ch[slot].subscribed = true;
    return rc;
}

// ---- QMI SNS_CLIENT event parsers ----

static void handleSuidEventLocked(SensorState *st, const uint8_t *buf, uint32_t len) {
    char dt[48];
    dt[0] = '\0';
    Suid firstSuid = { 0, 0 };
    uint32_t cnt = 0;

    uint32_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(buf, len, &pos, &tag)) { st->pbDecodeErr++; return; }
        const uint32_t fn = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 2u) {
            uint64_t slen = 0;
            if (!pbReadVarint(buf, len, &pos, &slen) || slen > len - pos) { st->pbDecodeErr++; return; }
            uint32_t cp = (uint32_t)(slen < sizeof(dt) - 1u ? slen : sizeof(dt) - 1u);
            memcpy(dt, buf + pos, cp);
            dt[cp] = '\0';
            pos += (uint32_t)slen;
        } else if (fn == 2u && wt == 2u) {
            uint64_t mlen = 0;
            if (!pbReadVarint(buf, len, &pos, &mlen) || mlen > len - pos) { st->pbDecodeErr++; return; }
            Suid s = { 0, 0 };
            if (parseSuid(buf + pos, (uint32_t)mlen, &s)) {
                if (cnt == 0u) firstSuid = s;
                cnt++;
            }
            pos += (uint32_t)mlen;
        } else if (!pbSkipField(buf, len, &pos, wt)) {
            st->pbDecodeErr++;
            return;
        }
    }

    snsLogLocked(st, "[sns] SUID_EVENT dt='%s' cnt=%u first=%016llx:%016llx\n",
                 dt[0] ? dt : "?", cnt,
                 (unsigned long long)firstSuid.hi,
                 (unsigned long long)firstSuid.lo);

    for (uint32_t i = 0; i < kSlotCount; ++i) {
        if (strcmp(dt, kSlotNames[i]) == 0) {
            st->ch[i].suidCount = cnt;
            if (cnt > 0u && !st->ch[i].found) {
                st->ch[i].suid = firstSuid;
                st->ch[i].found = true;
                if (st->stage < 5u) st->stage = 5u;
            }
            break;
        }
    }
}

static void handleStdSensorEventLocked(SensorState *st, uint32_t slot, uint64_t ts,
                                       const uint8_t *buf, uint32_t len) {
    SensorChannelInfo &c = st->ch[slot];
    uint32_t vals[4] = { 0, 0, 0, 0 };
    uint32_t dim = 0;
    uint32_t status = 0;
    uint32_t pos = 0;

    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(buf, len, &pos, &tag)) { st->pbDecodeErr++; return; }
        const uint32_t fn = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 5u && pos + 4u <= len) {
            if (dim < 4u) vals[dim++] = rd32(buf + pos);
            pos += 4u;
        } else if (fn == 1u && wt == 2u) {
            uint64_t blen = 0;
            if (!pbReadVarint(buf, len, &pos, &blen) || blen > len - pos) { st->pbDecodeErr++; return; }
            uint32_t end = pos + (uint32_t)blen;
            while (pos + 4u <= end) {
                if (dim < 4u) vals[dim++] = rd32(buf + pos);
                pos += 4u;
            }
            pos = end;
        } else if (fn == 2u && wt == 0u) {
            uint64_t sv = 0;
            if (!pbReadVarint(buf, len, &pos, &sv)) { st->pbDecodeErr++; return; }
            status = (uint32_t)sv;
        } else if (!pbSkipField(buf, len, &pos, wt)) {
            st->pbDecodeErr++;
            return;
        }
    }

    c.events++;
    c.lastTs = ts;
    c.lastStatus = status;
    c.dim = dim;
    for (uint32_t i = 0; i < dim && i < 4u; ++i) {
        c.rawBits[i] = vals[i];
        c.milli[i] = ieee754ToMilli(vals[i]);
    }
    if (st->stage < 6u) st->stage = 6u;
    if (c.events == 1u || c.events == 10u) {
        snsLogLocked(st, "[sns] SAMPLE '%s' #%u dim=%u st=%u m=(%d,%d,%d)\n",
                     kSlotNames[slot], c.events, dim, status, c.milli[0], c.milli[1], c.milli[2]);
    }
    if (dim >= 3u && (slot == kSlotAccel || slot == kSlotGyro)) {
        HidSinkBinding hb;
        if (hidSinkSnapshot(&hb)) {
            const uint32_t kind = (slot == kSlotAccel) ? 0u : 1u;
            hb.sink(kind, c.milli[0], c.milli[1], c.milli[2], hb.ctx);
        }
        if (slot == kSlotAccel) {
            if (!st->accEmaInit) {
                st->accEmaX = c.milli[0]; st->accEmaY = c.milli[1]; st->accEmaZ = c.milli[2];
                st->accEmaInit = true;
            } else {
                st->accEmaX = (st->accEmaX * 7 + c.milli[0]) / 8;
                st->accEmaY = (st->accEmaY * 7 + c.milli[1]) / 8;
                st->accEmaZ = (st->accEmaZ * 7 + c.milli[2]) / 8;
            }
            if ((++st->accProxDiv % 10u) == 0u) {
                updateProximityFusionLocked(st, false);
            }
        } else {
            const uint32_t gx = (uint32_t)(c.milli[0] < 0 ? -c.milli[0] : c.milli[0]);
            const uint32_t gy = (uint32_t)(c.milli[1] < 0 ? -c.milli[1] : c.milli[1]);
            const uint32_t gz = (uint32_t)(c.milli[2] < 0 ? -c.milli[2] : c.milli[2]);
            uint32_t pk = gx > gy ? gx : gy;
            if (gz > pk) pk = gz;
            if (pk >= st->recentGyroPeak) {
                st->recentGyroPeak = pk;
                st->gyroDecayTicks = 0u;
            } else if (++st->gyroDecayTicks >= 40u) { // ~200ms @ 200Hz
                st->gyroDecayTicks = 0u;
                st->recentGyroPeak = (st->recentGyroPeak * 7u) / 8u;
            }
        }
    } else if (slot == kSlotAlsRaw && dim >= 2u) {
        bool dispOff = false, dbvUnc = false;
        const uint32_t curDbv = readLivePanelDbv528(&dispOff, &dbvUnc);
        const bool hadPrev = st->hasPrevDbv;
        const uint32_t effDbv = hadPrev ? ((st->prevSampleDbv + curDbv) / 2u) : curDbv;
        st->prevSampleDbv = curDbv;
        uint32_t aplPho = 1000u, aplIr = 1000u;
        sampleLiveSensorApertureApl528(dispOff, &aplPho, &aplIr);
        const uint32_t effAplPho = hadPrev ? ((st->prevAplPho + aplPho) / 2u) : aplPho;
        const uint32_t effAplIr  = hadPrev ? ((st->prevAplIr  + aplIr)  / 2u) : aplIr;
        st->prevAplPho = aplPho;
        st->prevAplIr  = aplIr;
        st->hasPrevDbv = true;
        __atomic_store_n(&native_sns_als_apl, effAplPho, __ATOMIC_RELAXED);
        const int64_t rawPho = ieee754ToInt64_528(vals[0]);
        const int64_t rawIr  = ieee754ToInt64_528(vals[1]);
        const int64_t rawCh2 = (dim >= 3u) ? ieee754ToInt64_528(vals[2]) : 0LL;
        if (!dispOff && !dbvUnc && aplPho >= 850u && curDbv >= 2800u && effDbv >= 2800u &&
            rawPho > 50000LL && rawPho < 125000LL) {
            st->boledCap2167 = true;
        }
        int64_t alsNet = 0, irNet = 0;
        uint32_t instLux = computePeridotBoledLuxRaw528(
            rawPho, rawIr, effDbv, st->boledCap2167, effAplPho, effAplIr, dbvUnc, &alsNet, &irNet);
        if (rawCh2 > 16777048LL) instLux = 200000u;
        st->alsRawPho = rawPho;
        st->alsRawIr  = rawIr;
        st->alsNet    = alsNet;
        st->irNet     = irNet;
        st->alsMedRing[st->alsMedIdx] = instLux;
        st->alsMedIdx = (st->alsMedIdx + 1u) % 3u;
        if (st->alsMedCount < 3u) st->alsMedCount++;
        const uint32_t medLux = (st->alsMedCount >= 3u)
            ? median3U32_528(st->alsMedRing[0], st->alsMedRing[1], st->alsMedRing[2])
            : instLux;
        st->alsLux = medLux;
        st->ch[kSlotAls].milli[0] = (int32_t)medLux;
        st->alsHeartbeatTicks++;
        const uint32_t diff = (medLux >= st->alsLastSentLux)
            ? (medLux - st->alsLastSentLux) : (st->alsLastSentLux - medLux);
        const uint32_t thr = (st->alsLastSentLux / 20u) > 1u ? (st->alsLastSentLux / 20u) : 1u;
        if (st->alsDispatched == 0u || diff >= thr || st->alsHeartbeatTicks >= 3u) {
            st->alsLastSentLux = medLux;
            st->alsHeartbeatTicks = 0u;
            st->alsDispatched++;
            st->ch[kSlotAls].events = st->alsDispatched;
            if (st->alsDispatched <= 12u || diff >= (thr * 3u + 5u)) {
                snsLogLocked(st, "[sns] F528 ALS: #%u lux=%u dbv=%u(off=%u,unc=%u,cap=%u,apl=%u/%u) raw=(%lld,%lld) net=(%lld,%lld)\n",
                             st->alsDispatched, medLux, effDbv, dispOff ? 1u : 0u,
                             dbvUnc ? 1u : 0u, st->boledCap2167 ? 1u : 0u, effAplPho, effAplIr,
                             (long long)rawPho, (long long)rawIr,
                             (long long)alsNet, (long long)irNet);
            }
            HidSinkBinding hb;
            if (hidSinkSnapshot(&hb)) {
                const int32_t cPho = (rawPho > 0x7fffffffLL) ? 0x7fffffff : (int32_t)rawPho;
                const int32_t cIr  = (rawIr  > 0x7fffffffLL) ? 0x7fffffff : (int32_t)rawIr;
                hb.sink(2u, (int32_t)medLux, cPho, cIr, hb.ctx);
            }
        }
        updateProximityFusionLocked(st, true);
    } else if (slot == kSlotNonUi && dim >= 1u) {
        const uint32_t nv = (c.milli[0] >= 500) ? 1u : 0u;
        if (nv != st->nonUiNear) {
            st->nonUiNear = nv;
            snsLogLocked(st, "[sns] F528 NONUI: state=%u m0=%d\n", nv, c.milli[0]);
            updateProximityFusionLocked(st, false);
        }
    } else if (slot == kSlotAls && st->ch[kSlotAlsRaw].events == 0u && dim >= 1u) {
        // Fallback only before ambient_light_raw stream starts (event[0] = calibrated lux)
        const uint32_t fbLux = (c.milli[0] > 0) ? (uint32_t)((c.milli[0] + 500) / 1000) : 0u;
        st->alsLux = fbLux;
    }
}

static void handleClientEventMsgLocked(SensorState *st, const uint8_t *buf, uint32_t len) {
    Suid src = { 0, 0 };
    bool gotSrc = false;

    uint32_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(buf, len, &pos, &tag)) { st->pbDecodeErr++; return; }
        const uint32_t fn = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 2u) {
            uint64_t mlen = 0;
            if (!pbReadVarint(buf, len, &pos, &mlen) || mlen > len - pos) { st->pbDecodeErr++; return; }
            gotSrc = parseSuid(buf + pos, (uint32_t)mlen, &src);
            pos += (uint32_t)mlen;
        } else if (!pbSkipField(buf, len, &pos, wt)) {
            st->pbDecodeErr++;
            return;
        }
    }

    int32_t slot = -1;
    if (gotSrc) {
        for (uint32_t i = 0; i < kSlotCount; ++i) {
            if (st->ch[i].found && st->ch[i].suid.lo == src.lo && st->ch[i].suid.hi == src.hi) {
                slot = (int32_t)i;
                break;
            }
        }
    }

    pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(buf, len, &pos, &tag)) { st->pbDecodeErr++; return; }
        const uint32_t fn = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 2u && wt == 2u) {
            uint64_t elen = 0;
            if (!pbReadVarint(buf, len, &pos, &elen) || elen > len - pos) { st->pbDecodeErr++; return; }
            const uint8_t *eb = buf + pos;
            const uint32_t ez = (uint32_t)elen;
            pos += ez;

            uint32_t msgId = 0;
            uint64_t ts = 0;
            const uint8_t *pl = nullptr;
            uint32_t plLen = 0;
            uint32_t ep = 0;
            while (ep < ez) {
                uint64_t etag = 0;
                if (!pbReadVarint(eb, ez, &ep, &etag)) { st->pbDecodeErr++; break; }
                const uint32_t efn = (uint32_t)(etag >> 3);
                const uint32_t ewt = (uint32_t)(etag & 7u);
                if (efn == 1u && ewt == 5u && ep + 4u <= ez) {
                    msgId = rd32(eb + ep); ep += 4u;
                } else if (efn == 2u && ewt == 1u && ep + 8u <= ez) {
                    ts = rd64(eb + ep); ep += 8u;
                } else if (efn == 3u && ewt == 2u) {
                    uint64_t plen = 0;
                    if (!pbReadVarint(eb, ez, &ep, &plen) || plen > ez - ep) { st->pbDecodeErr++; break; }
                    pl = eb + ep;
                    plLen = (uint32_t)plen;
                    ep += plLen;
                } else if (!pbSkipField(eb, ez, &ep, ewt)) {
                    st->pbDecodeErr++;
                    break;
                }
            }

            if (msgId == kMsgSuidEvent && pl) {
                handleSuidEventLocked(st, pl, plLen);
            } else if ((msgId == kMsgStdSensorEvent ||
                        (msgId == kMsgOem2SensorEvent && slot == (int32_t)kSlotNonUi)) &&
                       pl && slot >= 0) {
                handleStdSensorEventLocked(st, (uint32_t)slot, ts, pl, plLen);
            } else if (msgId == kMsgStdErrorEvent) {
                if (slot >= 0) st->ch[slot].errEvents++;
                const uint32_t errCode = (pl && plLen >= 2u && pl[0] == 0x08u) ? pl[1] : 0xffu;
                snsLogLocked(st, "[sns] STD_ERROR slot=%d err=%u src=%016llx:%016llx plLen=%u\n",
                             slot, errCode, (unsigned long long)src.hi, (unsigned long long)src.lo, plLen);
            } else {
                snsLogLocked(st, "[sns] EV msgId=%u slot=%d plLen=%u\n", msgId, slot, plLen);
            }
        } else if (!pbSkipField(buf, len, &pos, wt)) {
            st->pbDecodeErr++;
            return;
        }
    }
}

// ---- QRTR callbacks ----

static int qrtrSendCb(void *ctx, const uint8_t *packet, uint32_t length) {
    SensorState *st = static_cast<SensorState *>(ctx);
    if (!st || !st->ipcrtrCh) return -1;
    int rc = peridot_adsp_send(st->ipcrtrCh, packet, length);
    if (rc == 0) st->ipcrtrTxPkts++;
    else st->ipcrtrTxFail++;
    return rc;
}

static void qrtrServlocRx(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t fromPort,
                          const uint8_t *data, uint32_t len) {
    SensorState *st = static_cast<SensorState *>(ctx);
    st->servlocReqs++;
    char svcName[48];
    svcName[0] = '\0';
    QcomQmiMessage qm = {};
    if (qcom_qmi_parse(data, len, &qm) == 0) {
        uint32_t nsz = 0;
        if (const uint8_t *nv = qcom_qmi_tlv(&qm, 0x01u, &nsz)) {
            uint32_t cp = nsz < sizeof(svcName) - 1u ? nsz : sizeof(svcName) - 1u;
            memcpy(svcName, nv, cp);
            svcName[cp] = '\0';
        }
    }
    uint8_t ans[480];
    uint32_t n = qcom_servloc_answer(kAdspDomains,
                                     (unsigned)(sizeof(kAdspDomains) / sizeof(kAdspDomains[0])),
                                     data, len, ans, sizeof(ans));
    if (n) {
        qcom_qrtr_send_data(q, port, node, fromPort, ans, n);
    }
    snsLogLocked(st, "[sns] servloc #%u msg=0x%x svc='%s' from=%u:%u -> ans=%uB\n",
                 st->servlocReqs, qm.message, svcName[0] ? svcName : "?", node, fromPort, n);
}

static void qrtrSnsClientRx(void *ctx, QcomQrtr *, uint32_t, uint32_t, uint32_t,
                            const uint8_t *data, uint32_t len) {
    SensorState *st = static_cast<SensorState *>(ctx);
    QcomQmiMessage m = {};
    if (qcom_qmi_parse(data, len, &m) != 0) {
        st->pbDecodeErr++;
        snsLogHexLocked(st, "QMI_BAD", data, len);
        return;
    }

    if (m.type == QCOM_QMI_RESPONSE && m.message == kQmiSnsClientResp) {
        st->qmiRespRx++;
        uint32_t sz = 0;
        const uint8_t *resTlv = qcom_qmi_tlv(&m, 0x02u, &sz);
        uint16_t qRes = (resTlv && sz >= 4u) ? rd16(resTlv) : 0xffffu;
        uint16_t qErr = (resTlv && sz >= 4u) ? rd16(resTlv + 2u) : 0xffffu;
        const uint8_t *cidTlv = qcom_qmi_tlv(&m, 0x10u, &sz);
        if (cidTlv && sz >= 8u) st->clientId = rd64(cidTlv);
        const uint8_t *snsRes = qcom_qmi_tlv(&m, 0x11u, &sz);
        uint32_t sRes = (snsRes && sz >= 4u) ? rd32(snsRes) : 0u;
        if (qRes != 0u || sRes != 0u) {
            st->qmiRespErr++;
            snsLogLocked(st, "[sns] QMI RESP ERR txn=%u qmi=%u/%u sns=%u cid=0x%llx\n",
                         m.transaction, qRes, qErr, sRes, (unsigned long long)st->clientId);
        } else if (st->qmiRespRx <= 10u) {
            snsLogLocked(st, "[sns] QMI RESP OK txn=%u cid=0x%llx\n",
                         m.transaction, (unsigned long long)st->clientId);
        }
    } else if (m.type == QCOM_QMI_INDICATION &&
               (m.message == kQmiSnsReportInd || m.message == kQmiSnsJumboInd)) {
        if (m.message == kQmiSnsJumboInd) st->qmiJumboRx++;
        else st->qmiIndRx++;

        uint32_t sz = 0;
        const uint8_t *plTlv = qcom_qmi_tlv(&m, 0x02u, &sz);
        if (st->indHexLogged < 8u) {
            st->indHexLogged++;
            snsLogLocked(st, "[sns] IND #%u msg=0x%x qmiLen=%u tlv02_sz=%u\n",
                         st->indHexLogged, m.message, len, sz);
            if (plTlv && sz > 0u) {
                snsLogHexLocked(st, "IND_TLV02", plTlv, sz);
            } else {
                snsLogHexLocked(st, "IND_RAW", data, len);
            }
        }
        if (plTlv && sz >= 2u) {
            const uint16_t pbLen = rd16(plTlv);
            if ((uint32_t)pbLen <= sz - 2u) {
                handleClientEventMsgLocked(st, plTlv + 2u, pbLen);
            } else {
                st->pbDecodeErr++;
                snsLogLocked(st, "[sns] IND pbLen=%u > sz-2=%u\n", pbLen, sz - 2u);
            }
        }
    } else {
        snsLogLocked(st, "[sns] QMI OTHER type=%u msg=0x%x len=%u\n", m.type, m.message, len);
    }
}

static void logQrtrStateLocked(SensorState *st) {
    if (st->qrtr.hello_received && !st->helloLogged) {
        st->helloLogged = true;
        if (st->stage < 3u) st->stage = 3u;
        snsLogLocked(st, "[sns] ADSP QRTR HELLO remote_node=%u\n", st->qrtr.remote_node);
    }
    while (st->lastRemoteLogged < st->qrtr.remote_count) {
        const auto &r = st->qrtr.remote[st->lastRemoteLogged++];
        snsLogLocked(st, "[sns] QRTR svc=%u(0x%x) inst=0x%x @ %u:%u\n",
                     r.service, r.service, r.instance, r.node, r.port);
        if (r.service == kSnsClientService && !st->svc400Found) {
            st->svc400Found = true;
            st->svc400Node = r.node;
            st->svc400Port = r.port;
            st->svc400Inst = r.instance;
            if (st->stage < 4u) st->stage = 4u;
            snsLogLocked(st, "[sns] FOUND QMI_SNS_CLIENT_SVC (400) @ %u:%u inst=0x%x\n",
                         r.node, r.port, r.instance);
        }
    }
}

static void recordLookupLocked(SensorState *st, uint32_t service, uint32_t instance) {
    for (uint32_t i = 0; i < st->lookupCount; ++i) {
        if (st->lookups[i].service == service && st->lookups[i].instance == instance) {
            st->lookups[i].count++;
            return;
        }
    }
    if (st->lookupCount < kMaxLookups) {
        st->lookups[st->lookupCount++] = { service, instance, 1u };
        snsLogLocked(st, "[sns] ADSP NEW_LOOKUP svc=%u(0x%x) inst=0x%x\n", service, service, instance);
    }
}

// ---- ADSP GLINK callbacks (run on peridot-adsp thread, must not block) ----

static void ipcrtrStateCb(void *ctx, int up) {
    SensorState *st = static_cast<SensorState *>(ctx);
    if (!st || !st->lock) return;
    IOLockLock(st->lock);
    st->ipcrtrUp = up ? 1u : 0u;
    snsLogLocked(st, "[sns] ADSP GLINK IPCRTR=%s\n", up ? "UP" : "DOWN");
    if (up) {
        if (st->stage < 2u) st->stage = 2u;
        st->qrtr.hello_sent = 0;
        st->qrtr.hello_received = 0;
        st->qrtr.remote_count = 0;
        st->qrtr.remote_node = QCOM_QRTR_NODE_BROADCAST;
        st->helloLogged = false;
        st->lastRemoteLogged = 0;
        st->svc400Found = false;
        qcom_qrtr_start(&st->qrtr);
    }
    IOLockUnlock(st->lock);
}

static void ipcrtrRxCb(void *ctx, const uint8_t *data, uint32_t len) {
    SensorState *st = static_cast<SensorState *>(ctx);
    if (!st || !st->lock || !data || len < QCOM_QRTR_HEADER) return;
    IOLockLock(st->lock);
    st->ipcrtrRxPkts++;

    const uint32_t pktType = rd32(data + 4u);
    const uint32_t pktSize = rd32(data + 20u);
    if (pktType == QCOM_QRTR_NEW_LOOKUP && pktSize >= 12u && len >= QCOM_QRTR_HEADER + 12u) {
        const uint8_t *pl = data + QCOM_QRTR_HEADER;
        const uint32_t lSvc = rd32(pl + 4u);
        const uint32_t lInst = rd32(pl + 8u);
        recordLookupLocked(st, lSvc, lInst);
    }

    qcom_qrtr_receive(&st->qrtr, data, len);
    logQrtrStateLocked(st);
    IOLockUnlock(st->lock);
}

// ---- Background worker thread ----

static void sensorWorker(void *arg, wait_result_t) {
    thread_set_thread_name(current_thread(), "peridot-sensor");
    SensorState *st = static_cast<SensorState *>(arg);

    for (unsigned wait = 0; wait < 100u; ++wait) {
        if (native_adsp_stats[0] >= 1) break;
        IOSleep(100);
    }

    static const PeridotAdspClient kClient = { ipcrtrStateCb, ipcrtrRxCb };
    PeridotAdspChannel *ch = peridot_adsp_channel("IPCRTR", 4096u, 8u, 0, &kClient, st);
    IOLockLock(st->lock);
    st->ipcrtrCh = ch;
    if (ch) {
        st->stage = 1u;
        snsLogLocked(st, "[sns] PERIDOT_F347_SENSOR_SSC f348: registered ADSP GLINK IPCRTR (4096x8)\n");
    } else {
        st->lastErr = -12;
        snsLogLocked(st, "[sns] FAIL peridot_adsp_channel(IPCRTR)\n");
    }
    IOLockUnlock(st->lock);
    if (!ch) return;

    for (;;) {
        IOSleep(500);
        IOLockLock(st->lock);

        const bool forceReprobe = (__atomic_exchange_n(&st->reprobeReq, 0u, __ATOMIC_ACQ_REL) != 0u);
        if (forceReprobe && st->svc400Found) {
            for (uint32_t i = 0; i < kSlotCount; ++i) {
                st->ch[i].queried = false;
                if (!st->ch[i].found) st->ch[i].subscribed = false;
            }
            st->indHexLogged = 0u;
            snsLogLocked(st, "[sns] manual reprobe triggered\n");
        }

        if (st->ipcrtrUp && st->svc400Found) {
            bool didWork = false;
            for (uint32_t i = 0; i < kSlotCount && !didWork; ++i) {
                if (!st->ch[i].queried) {
                    st->ch[i].queried = true;
                    sendSuidQueryLocked(st, i);
                    didWork = true;
                }
            }
            for (uint32_t i = 0; i < kSlotCount && !didWork; ++i) {
                if (i == kSlotReg || i == kSlotTimer) continue;
                if (st->ch[i].found && !st->ch[i].subscribed) {
                    sendSensorSubscribeLocked(st, i);
                    didWork = true;
                }
            }
        }
        IOLockUnlock(st->lock);
    }
}

} // namespace

extern "C" void peridot_sensor_probe(void) {
    if (gSns) return;
    uint32_t adspMode = 0;
    if (!PE_parse_boot_argn("peridot-adsp", &adspMode, sizeof(adspMode)) || adspMode < 2u) return;

    SensorState *st = static_cast<SensorState *>(IOMallocData(sizeof(SensorState)));
    if (!st) return;
    bzero(st, sizeof(SensorState));
    st->lock = IOLockAlloc();
    if (!st->lock) {
        IOFreeData(st, sizeof(SensorState));
        return;
    }

    qcom_qrtr_init(&st->qrtr, 1u, qrtrSendCb, st);
    qcom_qrtr_add_service(&st->qrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kServlocPort, qrtrServlocRx, st);
    qcom_qrtr_add_service(&st->qrtr, 0u, 0u, kSnsClientPort, qrtrSnsClientRx, st);

    gSns = st;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(sensorWorker, st, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    }
}

extern "C" uint32_t peridot_sensor_status_text(char *buf, uint32_t cap) {
    if (!buf || cap < 16u) return 0u;
    SensorState *st = gSns;
    if (!st || !st->lock) {
        int n = sns_snprintf(buf, cap, "SENSOR-f348: uninit");
        return n > 0 ? (uint32_t)n : 0u;
    }
    IOLockLock(st->lock);
    const SensorChannelInfo &ac = st->ch[kSlotAccel];
    const SensorChannelInfo &gy = st->ch[kSlotGyro];
    const SensorChannelInfo &al = st->ch[kSlotAls];
    const SensorChannelInfo &ar = st->ch[kSlotAlsRaw];
    const SensorChannelInfo &pr = st->ch[kSlotProx];
    const SensorChannelInfo &nu = st->ch[kSlotNonUi];
    const SensorChannelInfo &rg = st->ch[kSlotReg];
    const SensorChannelInfo &tm = st->ch[kSlotTimer];
    const uint32_t lSuids = ar.suidCount ? ar.suidCount : al.suidCount;
    const uint32_t pSuids = pr.suidCount ? pr.suidCount : (nu.suidCount ? nu.suidCount : 1u);
    const uint32_t alsEv  = st->alsDispatched ? st->alsDispatched : al.events;
    const int32_t  alsVal = (ar.events > 0u) ? (int32_t)st->alsLux : al.milli[0];
    int n = sns_snprintf(
        buf, cap,
        "SENSOR-f348: stg=%u ipcrtr=%u(rx=%u tx=%u fail=%u) qrtr(hi=%u rmt=%u lkp=%u sloc=%u rsm=%u) "
        "svc400=%u(%u:%u) qmi(req=%u rsp=%u/%u ind=%u/%u pbE=%u) "
        "suid(a=%u g=%u l=%u p=%u r=%u t=%u lr=%u nu=%u) "
        "acc#%u(%d,%d,%d) gyr#%u(%d,%d,%d) als#%u(%d) prx#%u(%d)",
        st->stage, st->ipcrtrUp, st->ipcrtrRxPkts, st->ipcrtrTxPkts, st->ipcrtrTxFail,
        (unsigned)st->qrtr.hello_received, st->qrtr.remote_count, st->lookupCount, st->servlocReqs,
        st->qrtr.resumes_sent,
        st->svc400Found ? 1u : 0u, st->svc400Node, st->svc400Port,
        st->qmiReqSent, st->qmiRespRx, st->qmiRespErr, st->qmiIndRx, st->qmiJumboRx, st->pbDecodeErr,
        ac.suidCount, gy.suidCount, lSuids, pSuids, rg.suidCount, tm.suidCount,
        ar.suidCount, nu.suidCount,
        ac.events, ac.milli[0], ac.milli[1], ac.milli[2],
        gy.events, gy.milli[0], gy.milli[1], gy.milli[2],
        alsEv, alsVal, st->proxChanges, st->proxNear ? 1 : 0);
    IOLockUnlock(st->lock);
    if (n <= 0) return 0u;
    return (uint32_t)n >= cap ? (cap - 1u) : (uint32_t)n;
}

extern "C" const char *peridot_sensor_get_log(uint32_t *outLen) {
    SensorState *st = gSns;
    if (!st) {
        if (outLen) *outLen = 0u;
        return nullptr;
    }
    if (outLen) *outLen = st->logLen;
    return st->logBuf;
}

extern "C" int peridot_sensor_reprobe(void) {
    SensorState *st = gSns;
    if (!st) return -1;
    __atomic_store_n(&st->reprobeReq, 1u, __ATOMIC_RELEASE);
    return 0;
}

extern "C" void peridot_sensor_set_hid_sink(peridot_sensor_hid_sink_t sink, void *ctx) {
    uint32_t seq = __atomic_load_n(&gHidSinkSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&gHidSinkSeq, seq + 1u, __ATOMIC_RELEASE); /* odd: write in progress */
    __asm__ volatile("dmb ish" ::: "memory");
    if (!sink) {
        gHidSinkBinding.sink = nullptr;
        gHidSinkBinding.ctx  = nullptr;
    } else {
        gHidSinkBinding.ctx  = ctx;
        gHidSinkBinding.sink = sink;
    }
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&gHidSinkSeq, seq + 2u, __ATOMIC_RELEASE); /* even: stable */
    if (!sink) return;
    SensorState *st = gSns;
    if (st && st->lock) {
        IOLockLock(st->lock);
        sink(3u, st->proxNear ? 1 : 0, st->proxNear ? 0 : 1000, (int32_t)st->proxReason, ctx);
        if (st->alsDispatched > 0u) {
            const int32_t cPho = (st->alsRawPho > 0x7fffffffLL) ? 0x7fffffff : (int32_t)st->alsRawPho;
            const int32_t cIr  = (st->alsRawIr  > 0x7fffffffLL) ? 0x7fffffff : (int32_t)st->alsRawIr;
            sink(2u, (int32_t)st->alsLux, cPho, cIr, ctx);
        }
        IOLockUnlock(st->lock);
    }
}
