/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F264_P4B_AUDIOREACH:
 * Qualcomm SM8635 (Peridot / Redmi Turbo 3) dual AW88261 smart PA + AudioReach TDM-LPAIF_VA-RX-PRIMARY
 * playback engine, verified bit-for-bit against stock HyperOS 3 OS3.0.305.0.WNPCNXM binaries:
 *  - gcc-cliffs.ko, pinctrl-cliffs.ko (GPIO 152 EGPIO_ENABLE BIT(12)), aw882xx_dlkm.ko, aw882xx_acf.bin
 *  - audio_prm_dlkm.ko, wcd9xxx_dlkm.ko, libar-gsl.so, libar-pal.so, Fluence_acdb_cal.acdb
 */
#include "PeridotAudioReach.h"
#include "PeridotAdsp.h"
#include "PeridotQcomBus.h"
#include "qcom/QcomRpmh.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <stdint.h>
#include <string.h>

extern "C" {
volatile int32_t  native_audio_hw_stats[16];
volatile uint32_t native_audio_amp_stats[16];
/* native_audio_dsp_stats layout:
 *  [0] dspStg: 0=idle,1=open_tx,2=open_ok,3=cfg_ok,4=map_ok,5=prep_ok,6=start_ok,7=mfmt_ok,8=ready,9=streaming
 *  [1] gopenSt   [2] gcfgSt    [3] gmapSt    [4] gprepSt
 *  [5] gstartSt  [6] mfmtSt    [7] memHandle
 *  [8] wrTxCnt   [9] wrDoneCnt [10] wrErrCnt [11] toneLeftMs
 * [12] ampUnmuted [13] lastDataSt [14] pcmFeedK [15] inflightMask
 */
volatile uint32_t native_audio_dsp_stats[16];
/* PERIDOT_F528_AW88261_RCV_ROUTE: iOS 27 backboardd sets DetectionMode=1 (passive baseline) for idle/media/speakerphone and DetectionMode>=2 (active) for earpiece/receiver calls */
extern volatile uint32_t native_hid_prx_mode __attribute__((weak_import));
}

namespace {

/* ==================== AudioReach GPR Wire Structures ==================== */
struct GprHdr {
    uint32_t version_size; /* bits[3:0]=ver(0), bits[7:4]=hdr_words(6), bits[19:8]=pkt_bytes */
    uint32_t domain;       /* bits[7:0]=dst_domain(2=ADSP), bits[15:8]=src_domain(3=APPS) */
    uint32_t src_port;
    uint32_t dst_port;
    uint32_t token;
    uint32_t opcode;
};

struct ApmCmdHdr {
    uint32_t payload_address_lsw;
    uint32_t payload_address_msw;
    uint32_t mem_map_handle;
    uint32_t payload_size;
};

struct ApmParamHdr {
    uint32_t module_instance_id;
    uint32_t param_id;
    uint32_t param_size;
    uint32_t error_code;
};

struct PrmCoreReqPkt {
    GprHdr      hdr;
    ApmCmdHdr   cmd;
    ApmParamHdr param;
    uint32_t    hw_core_id;
};

struct PrmClkReqPkt {
    GprHdr      hdr;
    ApmCmdHdr   cmd;
    ApmParamHdr param;
    uint32_t    num_clock_id;
    uint32_t    clock_id;
    uint32_t    clock_freq;
    uint32_t    clock_attri;
    uint32_t    clock_root;
};

struct PrmClkRelPkt {
    GprHdr      hdr;
    ApmCmdHdr   cmd;
    ApmParamHdr param;
    uint32_t    num_clock_id;
    uint32_t    clock_id;
};

struct ApmShmMapPkt {
    GprHdr   hdr;
    uint16_t mem_pool_id;    /* 3 = APM_MEMORY_MAP_SHMEM8_4K_POOL */
    uint16_t num_regions;    /* 1 */
    uint32_t property_flag;  /* 0 = physical contiguous */
    uint32_t shm_addr_lsw;
    uint32_t shm_addr_msw;
    uint32_t mem_size_bytes;
};

struct WrShmDataBufV2Pkt {
    GprHdr   hdr;
    uint32_t data_buf_addr_lsw;
    uint32_t data_buf_addr_msw;
    uint32_t data_mem_map_handle;
    uint32_t data_buf_size;
    uint32_t timestamp_lsw;
    uint32_t timestamp_msw;
    uint32_t flags;
    uint32_t md_buf_addr_lsw;
    uint32_t md_buf_addr_msw;
    uint32_t md_mem_map_handle;
    uint32_t md_buf_size;
};

static_assert(sizeof(GprHdr) == 24u, "GprHdr size");
static_assert(sizeof(PrmCoreReqPkt) == 60u, "PrmCoreReqPkt size");
static_assert(sizeof(PrmClkReqPkt) == 76u, "PrmClkReqPkt size");
static_assert(sizeof(PrmClkRelPkt) == 64u, "PrmClkRelPkt size");
static_assert(sizeof(ApmShmMapPkt) == 44u, "ApmShmMapPkt size");
static_assert(sizeof(WrShmDataBufV2Pkt) == 68u, "WrShmDataBufV2Pkt size");

constexpr uint32_t kGprSrcApm          = 0x00000003u;
constexpr uint32_t kGprDstApm          = 0x00000001u;
constexpr uint32_t kGprSrcPrm          = 0x00000007u;
constexpr uint32_t kGprDstPrm          = 0x00000002u;
constexpr uint32_t kGprSrcData         = 0x00002003u;

/* Graph IDs for TDM-LPAIF_VA-RX-PRIMARY playback (exact stock Peridot ACDB 2-SG / 2-Container layout) */
constexpr uint32_t kSgIdStream         = 0xb0000001u;
constexpr uint32_t kContIdStream       = 0xe0000001u; /* pos=1 STREAM: WR_SH_MEM_EP + PCM_CONVERTER */
constexpr uint32_t kSgIdDevice         = 0xb0000002u;
constexpr uint32_t kContIdDevice       = 0xe0000002u; /* pos=4 DEVICE: TDM_SINK */
constexpr uint32_t kIidWrShmEp         = 0x00004001u;
constexpr uint32_t kIidPcmConv         = 0x00004002u;
constexpr uint32_t kIidTdmSink         = 0x00004003u;

constexpr uint32_t kMidWrShmEp         = 0x07001000u;
constexpr uint32_t kMidPcmConv         = 0x07001003u;
constexpr uint32_t kMidTdmSink         = 0x0700100eu;

/* Opcodes (verified from libar-gsl.so & audio_prm_dlkm.ko) */
constexpr uint32_t kOpApmGraphOpen     = 0x01001000u;
constexpr uint32_t kOpApmGraphPrepare  = 0x01001001u;
constexpr uint32_t kOpApmGraphStart    = 0x01001002u;
constexpr uint32_t kOpApmGraphClose    = 0x01001004u;
constexpr uint32_t kOpApmSetCfg        = 0x01001006u;
constexpr uint32_t kOpApmShmMap        = 0x0100100cu;
constexpr uint32_t kOpPrmReqHwRsc      = 0x0100100fu;
constexpr uint32_t kOpPrmRelHwRsc      = 0x01001010u;
constexpr uint32_t kOpApmGetSpf        = 0x01001021u;

constexpr uint32_t kOpApmRspShmMap     = 0x02001001u;
constexpr uint32_t kOpPrmRspReqHwRsc   = 0x02001002u;
constexpr uint32_t kOpPrmRspRelHwRsc   = 0x02001003u;
constexpr uint32_t kOpGprBasicRsp      = 0x02001005u;
constexpr uint32_t kOpApmRspSpf        = 0x02001007u;

constexpr uint32_t kOpWrShmMediaFmt    = 0x04001001u;
constexpr uint32_t kOpWrShmDataBufV2   = 0x0400100au;
constexpr uint32_t kOpWrShmDataDoneV2  = 0x05001004u;

/* PRM params */
constexpr uint32_t kParamIdRscHwClk    = 0x0800102cu;
constexpr uint32_t kParamIdRscLpass    = 0x08001032u;
constexpr uint32_t kLpassCoreMacro     = 1u;
constexpr uint32_t kLpassCoreDcodec    = 2u;
constexpr uint32_t kClkIdLpaifVaIbit   = 0x00000208u;
constexpr uint32_t kClkIdVaCore        = 0x00000307u; /* stock DTBO va_core_clk 19.2MHz */

/* Tokens */
constexpr uint32_t kTokPrmCore1        = 0xF2640010u;
constexpr uint32_t kTokPrmCore2        = 0xF2640011u;
constexpr uint32_t kTokPrmVaClk        = 0xF2690021u;
constexpr uint32_t kTokPrmClk          = 0xF2640020u;
constexpr uint32_t kTokPrmClkRel       = 0xF2640022u;
constexpr uint32_t kTokGraphOpen1      = 0xF2680030u;
constexpr uint32_t kTokGraphOpen2      = 0xF2680031u;
constexpr uint32_t kTokGraphCfg        = 0xF2640031u;
constexpr uint32_t kTokCfgBase         = 0xF2660200u; /* +0..5 individual SET_CFG steps */
constexpr uint32_t kNumCfgSteps        = 6u;
constexpr uint32_t kTokShmMap          = 0xF2640032u;
constexpr uint32_t kTokGraphPrep       = 0xF2640033u;
constexpr uint32_t kTokGraphStart      = 0xF2640034u;
constexpr uint32_t kTokMediaFmt        = 0xF2640035u;
constexpr uint32_t kTokGraphClose      = 0xF2690036u;
constexpr uint32_t kTokDataBase        = 0xF2641000u;

/* PERIDOT_F472_WCD937X: tx_core_clk PRM vote token + SoundWire/WCD937x pure helpers (host-unit-tested by prepare-f472.py) */
constexpr uint32_t kTokPrmTxClk        = 0xF4720021u;
constexpr uint32_t kClkIdTxCore        = 0x0000030Cu; /* stock DTBO tx_core_clk, 19.2 MHz */
/* PERIDOT_F473_WCD_CLKFIX: dedicated va_core_clk PRM vote token for the WCD937x probe */
constexpr uint32_t kTokPrmVaClk473     = 0xF4730022u;
/* PERIDOT_F475_COREV2_PROBE: SM8635 qcom,sleep-api-supported=1 uses 0x08001a6e for hw_core_id=1 */
constexpr uint32_t kParamIdRscLpassV2  = 0x08001a6eu;
constexpr uint32_t kTokPrmCoreV2_475   = 0xF4750010u;

/* F472_PURE_BEGIN */
static inline uint32_t swrmPackWrCmd472(uint8_t devNum, uint8_t cmdId, uint16_t reg, uint8_t val) {
    return (static_cast<uint32_t>(val) << 24) | (static_cast<uint32_t>(devNum & 0xFu) << 20) |
           (static_cast<uint32_t>(cmdId & 0xFu) << 16) | static_cast<uint32_t>(reg);
}
static inline uint32_t swrmPackRdCmd472(uint8_t devNum, uint8_t cmdId, uint16_t reg, uint8_t len) {
    return (static_cast<uint32_t>(len) << 24) | (static_cast<uint32_t>(devNum & 0xFu) << 20) |
           (static_cast<uint32_t>(cmdId & 0xFu) << 16) | static_cast<uint32_t>(reg);
}
/* Command ids cycle 1..14; never 0 and never 15 (15 is the broadcast/unlock marker in the stock driver). */
static inline uint8_t swrmNextCmdId472(uint8_t cur) {
    return (cur < 1u || cur >= 14u) ? static_cast<uint8_t>(1u) : static_cast<uint8_t>(cur + 1u);
}
/* RD FIFO word: [7:0] data byte, [11:8] echoed command id. */
static inline bool swrmRdFifoMatch472(uint32_t fifoWord, uint8_t expectCmdId, uint8_t *outByte) {
    if (((fifoWord >> 8) & 0xFu) != static_cast<uint32_t>(expectCmdId & 0xFu)) return false;
    if (outByte) *outByte = static_cast<uint8_t>(fifoWord & 0xFFu);
    return true;
}
/* wcd937x-tx-slave: DT reg = <0x0a 0x01170223>; enumerator DEV_ID_1 holds the low 32 bits. */
static inline bool swrmMatchWcd937xTx472(uint32_t id1, uint32_t id2) {
    (void)id2;
    return id1 == 0x01170223u;
}
/* WCD937X_DIGITAL_EFUSE_REG_0 bits [4:1]: 0 = WCD9370, 5 = WCD9375. */
static inline uint8_t wcd937xParseVariant472(uint8_t efuseReg0) {
    return static_cast<uint8_t>((efuseReg0 >> 1) & 0x0Fu);
}
/* PERIDOT_F473_WCD_CLKFIX: swrm_master_init (0x51e4..0x5208) frame shape for given SWR bus clock Hz.
 * 9.6 MHz -> (((9600000 * 2) / 400000 - 1) << 16) | 8 = 0x002F0008 (48 rows, 16 cols). */
static inline uint32_t swrmFrameCtrl473(uint32_t clkHz) {
    uint32_t rows = (clkHz * 2u) / 400000u;
    if (rows < 9u) return 0x00080008u;
    return (((rows - 1u) & 0xFFu) << 16) | 8u;
}
/* PERIDOT_F474_STEP_PROBE: step-gated probe progression (1..6, repeat 6 once done). */
static inline uint32_t wcdNextStep474(uint32_t completedStep) {
    return (completedStep < 6u) ? (completedStep + 1u) : 6u;
}
/* PERIDOT_F475_COREV2_PROBE: 7-step single-address probe progression (1..7, repeat 7 once done). */
static inline uint32_t wcdNextStep475(uint32_t completedStep) {
    return (completedStep < 7u) ? (completedStep + 1u) : 7u;
}
/* PERIDOT_F476_VA_SWR_CLK: VA_TOP_CSR_SWR_CTRL (0x3008 -> 0x06D44008) reset+clk sequence helpers. */
static inline uint32_t vaSwrCtrlStep1Reset476(uint32_t cur)  { return cur | 0x2u; }
static inline uint32_t vaSwrCtrlStep2ClkEn476(uint32_t cur)  { return cur | 0x1u; }
static inline uint32_t vaSwrCtrlStep3RelRst476(uint32_t cur) { return cur & ~0x2u; }
/* PERIDOT_F477_MIC_CAPTURE: AudioReach TX capture constants, pure helpers & 10-step progression. */
constexpr uint32_t kMidRdShmEp477       = 0x07001001u;
/* PERIDOT_F478_CAP_GRAPH_FIX: stock ACDB CODEC_DMA_SOURCE is 0x07001024 (0x07001023 was SINK). */
constexpr uint32_t kMidCodecDmaSrc477   = 0x07001024u;
constexpr uint32_t kPidRdShmCfg477      = 0x08001007u;
constexpr uint32_t kPidCodecDmaIntf477  = 0x08001063u;
constexpr uint32_t kOpRdShmDataBufV2_477  = 0x0400100Bu;
constexpr uint32_t kOpRdShmDataDoneV2_477 = 0x05001005u;

constexpr uint32_t kCapSgIdStream477    = 0xb0000011u;
constexpr uint32_t kCapSgIdDevice477    = 0xb0000012u;
constexpr uint32_t kCapContIdStream477  = 0xe0000011u;
constexpr uint32_t kCapContIdDevice477  = 0xe0000012u;
constexpr uint32_t kCapIidRdShmEp477    = 0x00004101u;
constexpr uint32_t kCapIidPcmConv477    = 0x00004102u;
constexpr uint32_t kCapIidCodecDma477   = 0x00004103u;
/* PERIDOT_F479_SRCPORT_DIAG: host dynamic GPR port must be in 0x00002000..0x00002FFF (matches Playback 0x00002003). */
constexpr uint32_t kGprSrcCapData477    = 0x00002004u;
constexpr uint32_t kClkIdRxTxCore479    = 0x00000312u; /* stock DTBO rx_core_tx_clk, 19.2 MHz */
constexpr uint32_t kTokPrmRxTxClk479    = 0xF4790023u;
/* PERIDOT_F480_CHMASK6_DEC2: stock Fluence_acdb_cal.acdb uses DEC1|DEC2 (0x06), never DEC0. */
[[maybe_unused]] constexpr uint32_t kCapCodecDmaChMask480 = 0x00000006u;
constexpr uint32_t kPidHwEpPowerMode480  = 0x08001176u;
/* PERIDOT_F481_FSGEN_HEAP1: 0x08001174 is APM_CONTAINER_PROP_ID_HEAP_ID (1=DEFAULT non-island, 2=LOW_POWER/LPI). */
constexpr uint32_t kApmContHeapDefault481 = 0x00000001u;
/* PERIDOT_F482_ALIGN_FLUSH_DIAG: stock ACDB 0x0800108A + APM STOP/FLUSH + CORE2 vote token */
constexpr uint32_t kPidHwEpAlign482       = 0x0800108Au;
/* PERIDOT_F490_TDM_MASTER_ALIGN_PREQ: PARAM_ID_HW_EP_DMA_DATA_ALIGN (1=LSB, 0=MSB) */
[[maybe_unused]] constexpr uint32_t kPidHwEpDmaAlign490 = 0x08001233u;
constexpr uint32_t kOpApmGraphStop482     = 0x01001003u;
constexpr uint32_t kOpApmGraphFlush482    = 0x01001005u;
constexpr uint32_t kTokCapStop482         = 0xF4770006u;
constexpr uint32_t kTokCapFlush482        = 0xF4770007u;
constexpr uint32_t kTokPrmCore2_482       = 0xF4820012u;
/* PERIDOT_F483_VA_TX0_CAPTURE: stock ACDB CODEC_DMA-LPAIF_VA-TX-0 (0xa509a) = {lpaif=3, intf=1, chmask=0x03} */
[[maybe_unused]] constexpr uint32_t kCapLpaifVa483    = 3u;
[[maybe_unused]] constexpr uint32_t kCapIntfVaTx0_483 = 1u;
[[maybe_unused]] constexpr uint32_t kCapVaChMask483   = 0x00000003u;
/* PCM_ENCODER (0x07001004) in Capture STREAM */
constexpr uint32_t kMidPcmEnc484         = 0x07001004u;
constexpr uint32_t kCapIidPcmEnc484      = 0x00004104u;
/* PERIDOT_F486_TDM_MONO_CLOSE_CLKS: ext PRM clocks + main capture graph close token */
[[maybe_unused]] constexpr uint32_t kClkIdTxNpl486 = 0x0000030Du;
[[maybe_unused]] constexpr uint32_t kClkIdVa2x486  = 0x00000308u;
constexpr uint32_t kClkIdRxCore486       = 0x0000030Eu;
[[maybe_unused]] constexpr uint32_t kClkIdWsaCore486 = 0x00000309u;
constexpr uint32_t kTokPrmExtBase486     = 0xF4860020u; /* +0..3 */
constexpr uint32_t kTokCapClose486       = 0xF4770008u;
/* PERIDOT_F487_DTBO_CLKS_SAFE_ORDER: DTBO + adsp.b09 verified remaining clock IDs */
constexpr uint32_t kClkIdWsaTx487        = 0x00000314u;
constexpr uint32_t kClkIdRxMclk2_487     = 0x00000318u;

constexpr uint32_t kTokCapMask477       = 0xFFFF0000u;
constexpr uint32_t kTokCapTag477        = 0xF4770000u;
constexpr uint32_t kTokCapOpen1_477     = 0xF4770001u;
constexpr uint32_t kTokCapOpen2_477     = 0xF4770002u;
constexpr uint32_t kTokCapSetCfg477     = 0xF4770003u;
constexpr uint32_t kTokCapPrep477       = 0xF4770004u;
constexpr uint32_t kTokCapStart477      = 0xF4770005u;
constexpr uint32_t kTokCapDataBase477   = 0xF4771000u;

constexpr uint32_t kCapDmaOffset477     = 0x00008000u; /* 0xAF408000..0xAF40BFFF */
constexpr uint32_t kCapDmaNumSlots477   = 4u;
constexpr uint32_t kCapDmaSlotStride477 = 4096u;
constexpr uint32_t kCapReadBytes477     = 1920u;       /* 480 frames * 2ch * 2B = 10ms @ 48k S16LE */
constexpr uint32_t kCapWinTarget477     = 50u;         /* 50 * 10ms = 500ms window */

static inline uint32_t wcdNextStep477(uint32_t completedStep) {
    return (completedStep < 10u) ? (completedStep + 1u) : 10u;
}
static inline uint32_t swrmDp2CtrlOff477(uint32_t bank) {
    return 0x1224u + ((bank & 1u) * 0x40u);
}
static inline uint32_t swrmFrameCtrlOff477(uint32_t bank) {
    return 0x101Cu + ((bank & 1u) * 0x40u);
}
static inline uint8_t swrmBcastBankReg477(uint32_t curBank) {
    return (curBank & 1u) ? static_cast<uint8_t>(0xE0u) : static_cast<uint8_t>(0xF0u);
}
static inline uint8_t swrmBcastFrameReg477(uint32_t nextBank) {
    return static_cast<uint8_t>(0x60u + ((nextBank & 1u) * 0x10u));
}
static inline uint32_t swrmPackDp2Ctrl477(uint8_t chEn, uint8_t off2, uint8_t off1, uint8_t si) {
    return (static_cast<uint32_t>(chEn) << 24) | (static_cast<uint32_t>(off2) << 16) |
           (static_cast<uint32_t>(off1) << 8) | static_cast<uint32_t>(si);
}
static inline uint32_t isqrt64_477(uint64_t x) {
    uint64_t r = 0u;
    uint64_t b = 1ull << 62;
    while (b > x) b >>= 2;
    while (b != 0u) {
        if (x >= r + b) {
            x -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }
        b >>= 2;
    }
    return static_cast<uint32_t>(r);
}
static inline void capAccumStereoS16_477(
    const int16_t *pcm, uint32_t frames,
    uint32_t *nz0, uint32_t *nz1,
    uint32_t *pk0, uint32_t *pk1,
    uint64_t *sq0, uint64_t *sq1,
    uint32_t *cnt0, uint32_t *cnt1) {
    for (uint32_t i = 0u; i < frames; ++i) {
        const int32_t s0 = pcm[2u * i];
        const int32_t s1 = pcm[2u * i + 1u];
        const uint32_t a0 = static_cast<uint32_t>(s0 < 0 ? -s0 : s0);
        const uint32_t a1 = static_cast<uint32_t>(s1 < 0 ? -s1 : s1);
        if (a0 != 0u) *nz0 += 1u;
        if (a1 != 0u) *nz1 += 1u;
        if (a0 > *pk0) *pk0 = a0;
        if (a1 > *pk1) *pk1 = a1;
        *sq0 += static_cast<uint64_t>(a0) * static_cast<uint64_t>(a0);
        *sq1 += static_cast<uint64_t>(a1) * static_cast<uint64_t>(a1);
        *cnt0 += 1u;
        *cnt1 += 1u;
    }
}
static inline bool capIdsValid478(uint32_t sg, uint32_t cont, uint32_t iid) {
    return ((sg & 0xF0000000u) == 0xB0000000u) &&
           ((cont & 0xF0000000u) == 0xE0000000u) &&
           (iid >= 0x00004000u);
}
static inline uint32_t capCfgErrPack478(uint32_t idx, uint32_t st) {
    return ((idx + 1u) << 16u) | (st & 0xFFFFu);
}
static inline bool gprHostDynPortValid479(uint32_t port) {
    return port >= 0x00002000u && port <= 0x00002FFFu;
}
static inline bool capChMaskMatches2ch480(uint32_t mask) {
    uint32_t c = 0u;
    for (uint32_t m = mask; m != 0u; m >>= 1u) c += (m & 1u);
    return (mask == 0x00000006u) && (c == 2u);
}
static inline bool fsGenSeqValid481(uint32_t r000, uint32_t r004, uint32_t r080) {
    return ((r000 & 1u) == 1u) && ((r004 & 3u) == 1u) && ((r080 & 2u) == 2u);
}
static inline bool capTokIsCtrl482(uint32_t tok) {
    return ((tok & kTokCapMask477) == kTokCapTag477) && (tok < kTokCapDataBase477);
}
static inline bool capVaIntfValid483(uint32_t lpaif, uint32_t intf, uint32_t mask) {
    return lpaif == 3u && intf == 1u && ((mask & 0x3u) == 0x3u) && ((mask & ~0x3u) == 0u);
}
[[maybe_unused]] static inline uint32_t pcmOutFmtIntlWord484(uint32_t intl) {
    return ((intl & 0xFFFFu) << 16u) | 1u; /* endianness=1 (LE) */
}
static inline bool prmExtTokMatch486(uint32_t tok, uint32_t *outIdx) {
    if ((tok & 0xFFFFFFFCu) != kTokPrmExtBase486) return false;
    if (outIdx) *outIdx = (tok & 3u);
    return true;
}
static inline uint32_t vaTxPathCfg489(uint32_t cur) {
    return (cur & ~0x60u) | 0x40u | 0x80u;
}
static inline uint32_t rdShmDoneRelOff491(uint32_t addrLsw, uint32_t baseLsw) {
    return (addrLsw >= baseLsw) ? (addrLsw - baseLsw) : 0xFFFFFFFFu;
}
/* PERIDOT_F492_EARLY_VOTE_TXCFG_BISECT */
static inline bool dtboExtClkValid492(uint32_t id) {
    return id == kClkIdRxCore486 || id == kClkIdWsaTx487 || id == kClkIdRxMclk2_487;
}
/* PERIDOT_F493_TX_CLKEN_UNMUTE */
static inline uint32_t txPathUnmute493(uint32_t cur) {
    return (cur & ~0x10u) | 0x20u;
}
/* PERIDOT_F494_FIX_108A_PCMFMT_CRASH */
static inline uint32_t sanitizeCrashText494(const volatile uint8_t *src, uint32_t srcLen, char *dst, uint32_t dstCap) {
    if (!dst || dstCap == 0u) return 0u;
    if (!src || srcLen == 0u) { dst[0] = '\0'; return 0u; }
    uint32_t n = 0u;
    const uint32_t lim = (srcLen < dstCap - 1u) ? srcLen : (dstCap - 1u);
    for (; n < lim; ++n) {
        const uint8_t c = src[n];
        if (c == 0u) break;
        dst[n] = (c >= 32u && c < 127u) ? static_cast<char>(c) : '.';
    }
    dst[n] = '\0';
    return n;
}
/* PERIDOT_F495_HAL_MIC_CAPTURE / PERIDOT_F522_DUALMIC_AEC: stereo 2ch S16LE (ch0=Bottom AMIC1, ch1=Top AMIC3) */
static inline int16_t capSoftLimit522(int16_t sample, uint32_t *outAbs) {
    const int32_t raw = static_cast<int32_t>(sample);
    const uint32_t rawA = (raw < 0) ? static_cast<uint32_t>(-raw) : static_cast<uint32_t>(raw);
    uint32_t limA = rawA;
    if (limA > 24576u) {
        limA = 24576u + ((limA - 24576u) >> 2u);
        if (limA > 26624u) limA = 26624u;
    }
    if (outAbs) *outAbs = limA;
    return (raw < 0) ? static_cast<int16_t>(-static_cast<int32_t>(limA)) : static_cast<int16_t>(limA);
}
static inline uint64_t capWriteMonoRing495(const int16_t *stereoPcm, uint32_t frames,
                                           int16_t *monoRing, uint32_t ringMask,
                                           uint64_t wrCursor, uint32_t *ioPeak) {
    uint32_t pk = ioPeak ? *ioPeak : 0u;
    /* PERIDOT_F515_AUDIO_DMA_ORDER: transparent soft-knee limiter above 24576 (0 dB below) */
    for (uint32_t i = 0u; i < frames; ++i) {
        uint32_t limA0 = 0u, limA1 = 0u;
        const int16_t s0 = capSoftLimit522(stereoPcm[i * 2u + 0u], &limA0);
        const int16_t s1 = capSoftLimit522(stereoPcm[i * 2u + 1u], &limA1);
        if (monoRing && ringMask != 0u) {
            const uint32_t idx = static_cast<uint32_t>((wrCursor + i) & ringMask) * 2u;
            monoRing[idx + 0u] = s0;
            monoRing[idx + 1u] = s1;
        }
        const uint32_t m = (limA0 > limA1) ? limA0 : limA1;
        if (m > pk) pk = m;
    }
    if (ioPeak) *ioPeak = pk;
    return wrCursor + frames;
}
static inline uint32_t capStreamAction495(uint32_t reqEnable, uint32_t active) {
    if (reqEnable != 0u && active == 0u) return 1u;
    if (reqEnable == 0u && active != 0u) return 2u;
    return 0u;
}
/* F472_PURE_END */

struct WcdProbeState472 {
    uint32_t reqPending, inFlight, stage, runs, result, cmdId;
    uint32_t ldob7Addr, bobb1Addr;
    int32_t  vrmRc;
    uint32_t txClkSent, txClkDone, txClkSt;
    uint32_t vaClkSent, vaClkDone, vaClkSt;
    uint32_t txClkRoot, txClkSt2;
    uint32_t completedStep, lastStep;
    uint32_t coreV2Sent, coreV2Done, coreV2St;
    uint32_t vaSwrCtrl, swrmReadyVal, swrmIntStat, swrmFifoStat;
    /* PERIDOT_F477_MIC_CAPTURE: zero-init .bss state for Steps 8..10 */
    int32_t  wcdAnaRc;
    uint8_t  wcdR3103, wcdR3001, wcdR3022, wcdR300e, wcdR300f, wcdR3010;
    uint32_t swrBankBefore, swrBankAfter, swrSwitched, swrDp2Ctrl;
    uint32_t txPathCtl0, txPathCtl1, txSmic0, txSmic1, txDec0, txDec1;
    uint32_t capGraphState, capOpen1St, capOpen2St, capCfgSt, capPrepSt, capStartSt, capMemHandle;
    volatile uint32_t capAckSeq, capAckTok, capAckSt;
    volatile uint32_t capActive, capSubmitted, capDoneCnt, capErrCnt, capLastSt, capLastSize, capLastOff;
    volatile uint32_t capWinDone, capNz0, capNz1, capPeak0, capPeak1, capRms0, capRms1;
    volatile uint64_t capSumSq0, capSumSq1;
    volatile uint32_t capCnt0, capCnt1;
    int16_t  capSampleHead[8];
    /* PERIDOT_F479_SRCPORT_DIAG: rx_core_tx_clk PRM vote + capture RX holographic trace */
    uint32_t rxTxClkSent, rxTxClkDone, rxTxClkSt;
    volatile uint32_t capRxAnyCnt, capRxLastOp, capRxLastLen, capRxLastTok;
    volatile uint32_t capDataRspCnt, capDataRspOp, capDataRspSt;
    uint32_t capRxW[6];
    /* PERIDOT_F480_CHMASK6_DEC2: DEC2/init readbacks + widened RX dst & global GPR delta */
    uint32_t txPathCtl2, txTop42c, vaInitD0;
    /* PERIDOT_F481_FSGEN_HEAP1: stock qcom,fs-gen-sequence readbacks on va-macro @ 0x06D44000 */
    uint32_t vaFs000, vaFs004, vaFs080;
    /* PERIDOT_F482_ALIGN_FLUSH_DIAG: CORE2 vote + STOP/FLUSH queue triage */
    uint32_t core2Sent482, core2Done482, core2St482;
    uint32_t capDiagDone482, capStopSt482, capFlushSt482, capRestartSt482;
    uint32_t capFlushDone482, capFlushAny482, capFlushGd482;
    /* PERIDOT_F483_VA_TX0_CAPTURE: VA_MACRO DEC0/DEC1 readbacks */
    uint32_t vaDec0Ctl483, vaDec1Ctl483, vaSmic0_483, vaDecMux0_483;
    /* PERIDOT_F486_TDM_MONO_CLOSE_CLKS: TX_MACRO 0x000/0x004 readbacks + 4 ext PRM clocks */
    uint32_t txMac0_486, txMac4_486;
    uint32_t extClkSent486;
    volatile uint32_t extClkDone486[4];
    volatile uint32_t extClkSt486[4];
    /* PERIDOT_F491_RDSHM_TSFIX_TXFSRST: TX/VA top CSR readbacks */
    uint32_t txMac80_491;
    uint32_t vaSwr8_491;
    uint32_t vaReg94_491;
    /* PERIDOT_F492_EARLY_VOTE_TXCFG_BISECT: TX/VA path cfg & HPF readbacks */
    uint32_t vaRegC0_492;
    uint32_t vaCfg404_492;
    uint32_t vaHpf418_492;
    uint32_t txCfg404_492;
    uint32_t txCfg484_492;
    uint32_t txHpf418_492;
    /* PERIDOT_F494_FIX_108A_PCMFMT_CRASH: full SMEM item 423 ADSP crash text (.bss only) */
    char adspCrash494[128];
    /* PERIDOT_F495_HAL_MIC_CAPTURE: continuous HAL capture stream state (.bss only) */
    int16_t *inRing495;
    uint32_t inRingMask495;
    volatile uint64_t *inWrPtr495;
    volatile uint32_t *inStatePtr495;
    volatile uint32_t capStreamReq495;
    volatile uint32_t capStreamActive495;
    uint64_t capStreamFrames495;
    uint32_t capStreamStarts495;
    uint32_t capStreamStops495;
    uint32_t capStreamPeak495;
    volatile uint32_t capRxLastDst, capGprDelta;
    uint32_t lpiRstRb, lpiSwrRb[4], tlmm140Wake;
    uint32_t vaMuxBefore, vaMuxAfter, vaMacroId, txMacroId;
    uint32_t swrmVer, swrmCompCfg, swrmReady, slvStatus, slvCount;
    uint32_t slvDevNum[12], slvId1[12], slvId2[12];
    uint32_t wcdDevNum;
    uint32_t chipId[4];
    int32_t  chipIdRc[4];
    uint32_t efuse0;
    int32_t  efuseRc;
    uint32_t variant;
};
WcdProbeState472 gWcd472; /* zero-initialised: lives in __bss, never in __DATA,__data */

/* Low-DRAM WC shared DMA buffer for ADSP AudioReach (free gap 0xaf000000..0xd8000000) */
uint64_t          gDmaPhysBase        = 0ULL;
constexpr uint64_t kAudioIovaBase     = 0x00000000AF400000ULL; /* L1[2]/L1[6], L2[0x17A], L3[0..15] */
IOBufferMemoryDescriptor *gSmmuL1Md   = nullptr;
IOBufferMemoryDescriptor *gSmmuL2Md   = nullptr;
IOBufferMemoryDescriptor *gSmmuL3Md   = nullptr;
constexpr uint32_t kDmaAddrMsw         = 0x00000001u; /* SM8635 audio-ion SID 0x1001 & 0xf = 1 */
constexpr uint32_t kDmaTotalBytes      = 0x00010000u; /* 64 KiB */
constexpr uint32_t kDmaNumSlots        = 8u;
constexpr uint32_t kDmaMaxInflight     = 7u;          /* PERIDOT_F515_AUDIO_DMA_ORDER: 7x5ms = 35ms queued in ADSP */
constexpr uint32_t kDmaSlotStride      = 4096u;
constexpr uint32_t kDmaPeriodFrames    = 240u;        /* 5 ms @ 48 kHz */
constexpr uint32_t kDmaPeriodBytes     = kDmaPeriodFrames * 2u * sizeof(int32_t); /* 1920 B S32LE Q31 */

/* Kernel PCM staging FIFO (CoreAudio -> ADSP feeder, 16384 stereo frames = 341 ms) */
constexpr uint32_t kPcmFifoFrames      = 16384u;
constexpr uint32_t kPcmFifoMask        = kPcmFifoFrames - 1u;
int16_t           *gPcmFifo = nullptr;
IOSimpleLock      *gFifoLock = nullptr;
IOLock            *gDmaSubmitLock = nullptr;
volatile uint32_t  gDmaStreamPrimed = 0u;
volatile uint32_t  gPcmFifoWr          = 0u;
volatile uint32_t  gPcmFifoRd          = 0u;
uint32_t           gNextDmaSlot        = 0u;
volatile uint32_t  gFlushPending       = 0u;
/* Live COM4 hardware tuner state (f281):
 * gTdmMode:  0=(dly=0,inv=1) 1=(dly=1,inv=1) 2=(dly=0,inv=0) 3=(dly=1,inv=0)
 * gChanMode: 0=Normal(L,R) 1=InvertR(L,-R) 2=Mono((L+R)/2) 3=LeftOnly 4=RightOnly
 * gGainMult: 1, 2, 3, 4 (with int16 saturation)
 * gBclkAttr: 4 (INVERT_COUPLE_NO) or 1 (COUPLE_NO)
 * gToneGain: 1 (-12dBFS) or 3 (-2.5dBFS loud test)
 */
volatile uint32_t  gTdmMode            = 0u;
volatile uint32_t  gChanMode           = 0u;
volatile uint32_t  gGainMult           = 1u;
volatile uint32_t  gBclkAttr           = 0u;
volatile uint32_t  gToneGain           = 1u;
volatile uint32_t  gTdmReopenReq       = 0u;
volatile uint32_t  gBclkReapplyReq     = 0u;
volatile uint32_t  gAmpFmtMode         = 0u;
volatile uint32_t  gSilenceFramesLeft  = 0u;
uint32_t           gTdmReopenTick      = 0u;
volatile uint32_t  gPcmGeomMode        = 0u; /* 0:6.144M a4 4x32 S32, 1:6.144M a1 4x32 S32, 2:6.144M a4 4x32 S16, 3:6.144M a4 4x32 S24, 4:3.072M a4 2x32 S32, 5:3.072M a1 2x32 S32, 6:3.072M a4 4x16 S16 */
volatile uint32_t  gCurClkFreq         = 6144000u;
volatile uint32_t  gCurClkAttr         = 4u;
volatile uint32_t  gWantClkFreq        = 6144000u;
volatile uint32_t  gWantClkAttr        = 4u;
volatile uint32_t  gPrmClkPhase        = 0u; /* 0=idle, 1=rel_sent, 2=req_sent */
volatile uint32_t  gLayoutMode         = 1u; /* 1=Interleaved [L,R] (proven on f286); gPcmConvMode switches PCM_CONVERTER output */
volatile uint32_t  gPcmConvMode        = 0u; /* 0:DEINT_UNPACKED(3) m=3, 1:DEINT_PACKED(2) m=3, 2:INT(1) m=3, 3:DEINT3 m=1, 4:DEINT3 m=2, 5:INT1 m=1, 6:DEINT3 MSB, 7:SKIP_08001008 */
volatile uint32_t  gAmpR04Override     = 0u; /* if !=0, applied to reg 0x04 on unmute */

/* 440 Hz stereo sine test tone (48 kHz -> 109.09 samples/period; 64-entry LUT) */
static const int16_t kSin64[64] = {
        0,   804,  1600,  2380,  3137,  3863,  4552,  5197,
     5793,  6332,  6811,  7224,  7568,  7838,  8034,  8152,
     8192,  8152,  8034,  7838,  7568,  7224,  6811,  6332,
     5793,  5197,  4552,  3863,  3137,  2380,  1600,   804,
        0,  -804, -1600, -2380, -3137, -3863, -4552, -5197,
    -5793, -6332, -6811, -7224, -7568, -7838, -8034, -8152,
    -8192, -8152, -8034, -7838, -7568, -7224, -6811, -6332,
    -5793, -5197, -4552, -3863, -3137, -2380, -1600,  -804,
};

constexpr uint64_t kGccBase            = 0x00100000ULL;

PeridotAdspChannel *gGprCh = nullptr;
volatile int32_t  gGprUp = 0;
volatile int32_t  gSpfSent = 0;
volatile int32_t  gSpfReady = 0;
volatile int32_t  gPrmCore1Sent = 0;
volatile int32_t  gPrmCore1Done = 0;
volatile int32_t  gPrmCore2Sent = 0;
volatile int32_t  gPrmCore2Done = 0;
volatile int32_t  gPrmVaClkSent = 0;
volatile int32_t  gPrmVaClkDone = 0;
uint32_t          gVaClkSentTick = 0;
volatile int32_t  gPrmClkSent = 0;
volatile uint32_t gCore1St = 0xFFu;
volatile uint32_t gCore2St = 0xFFu;
volatile uint32_t gClkSt   = 0xFFu;
volatile int32_t  gMainTlmmProbed = 0;
uint32_t gPollTicks = 0;
uint32_t gCore1SentTick = 0;
uint32_t gCore2SentTick = 0;

/* AudioReach playback state machine */
constexpr uint64_t kLpiTlmmBase = 0x06E80000ULL;
constexpr uint32_t kLpiTlmmSize = 0x00010000u;
volatile uint32_t gLpiPinsDone = 0u;
volatile uint32_t gDmaAddrMswCur = kDmaAddrMsw;
volatile uint32_t gShmMapRetry = 0u;
volatile uint32_t gDspState = 0u; /* 0..9 */
volatile uint32_t gDspMemHandle = 0u;
volatile uint32_t gDspWaitTok = 0u;
volatile uint32_t gCfgStep = 0u;
volatile uint32_t gCfgPacked = 0u;
volatile uint32_t gTdmCandIdx = 0u;
constexpr uint32_t kNumTdmCands = 8u;
uint32_t          gMediaFmtTick = 0u;
constexpr uint64_t kAppsSmmuBase = 0x15000000ULL;
constexpr uint32_t kAppsSmmuSize = 0x00100000u;
volatile uint32_t gAudioSmmuDone = 0u;
volatile uint32_t gAudioSmmuPacked = 0u; /* (state<<20)|(bank<<12)|(slot<<4) */
volatile uint32_t gDspInflightMask = 0u;
volatile uint32_t gToneFramesLeft = 0u;
uint32_t gTonePhaseQ16 = 0u;
IOMemoryDescriptor *gDmaMd = nullptr;
IOMemoryMap        *gDmaMm = nullptr;
volatile uint8_t   *gDmaVirt = nullptr;

/* AW88261 amp state */
volatile int32_t  gAmpProbed = 0;
volatile uint32_t gAmpPresentMask = 0u; /* bit0=0x34, bit1=0x35 */
volatile uint8_t  gAmpAddr1 = 0x35u;
volatile uint32_t gAmpUnmuted = 0u;
volatile uint32_t gAmpCurRcvMode = 0u; /* 0=Music(0x34+0x35, GPIO98=0), 1=Receiver(0x34 RCV_MODE, 0x35 off, GPIO98=1), 2=SpeakerphoneCall(0x34 off, 0x35 -14.125dB, GPIO98=0) */
/* STAGE1B_ROUTE_DIAG: zero-initialized __bss counters (do NOT grow __DATA,__data!) */
volatile uint32_t gAmpRouteCnt[3];
volatile uint32_t gAmpRouteLastPrev;
volatile uint32_t gAmpRouteLastCur;
volatile uint32_t gAmpSpkGainLast;
volatile uint32_t gAmpDev0CtlLast;
/* STAGE1C_SPK_TX_GAIN: zero-initialized __bss TX_MACRO dynamic gain telemetry */
volatile uint32_t gTxMicGainLast;
volatile uint32_t gTxMicGainSetCnt;
/* STAGE1D_AEC_LAG_DIAG: zero-initialized __bss 1ms echo-lag correlator & Mode-2 HW telemetry */
constexpr uint32_t kAecPlayRingMs1d = 256u;
constexpr uint32_t kAecPlayMask1d   = 255u;
constexpr uint32_t kAecMaxLagMs1d   = 180u;
constexpr uint32_t kAecMaxBins1d    = 25000u;
struct AecLagState1d {
    uint16_t playEnv[kAecPlayRingMs1d];
    uint64_t playStamp[kAecPlayRingMs1d];
    uint64_t playBinMs;
    uint32_t playRemSum;
    uint32_t playRemCnt;
    uint64_t xSumP[kAecMaxLagMs1d];
    uint64_t xSumSqP[kAecMaxLagMs1d];
    uint64_t xCorr0[kAecMaxLagMs1d];
    uint64_t xCorr1[kAecMaxLagMs1d];
    uint64_t sumC0;
    uint64_t sumC1;
    uint64_t sumSqC0;
    uint64_t sumSqC1;
    uint32_t nBins;
    uint32_t pk0;
    uint32_t pk1;
    uint32_t fifoMin;
    uint32_t fifoMax;
    uint32_t fifoSamples;
    uint32_t infMin;
    uint32_t infMax;
    uint64_t capLastMs;
    uint32_t capDtMax;
    uint32_t m2Tx48c;
    uint32_t m2Tx50c;
    uint32_t m2Va40c;
    uint32_t m2AmpVol;
    uint32_t m2AmpDev0;
    volatile uint32_t resetReq;
};
AecLagState1d gAec1d;
/* STAGE1G_DUALMIC_UNMUTE_GAIN: (1) unmute WCD9375 ADC3 via 0x3011 bit6=0 (BOLERO_SLV_EVT_TX_CH_HOLD_CLEAR),
 * (2) lower Bottom AMIC1 analog PGA (+12->0dB) with asymmetric Mode-2 digital gains (Bot=-16dB, Top=+6/-12dB),
 * (3) center playback queue at 3720f (77.5ms, max 4440f) -> lag0~68..83ms, D_wall~88..103ms. */
constexpr uint32_t kAecTotalTarget1e = 3720u; /* 77.5 ms (inf=7*240=1680 + fifo=2040 = 42.5 ms) */
constexpr uint32_t kAecTotalMax1e    = 4440u; /* 92.5 ms trim trigger (+720f / +15ms hysteresis) */
volatile uint32_t gAecTrimCnt1e;
volatile uint32_t gAecTrimFrames1e;
volatile uint32_t gAecPadFrames1e;
volatile uint32_t gAecM2StartMs1f;
volatile uint32_t gAecTrimFirstMs1f;
volatile uint32_t gAecTrimLastMs1f;
volatile uint32_t gAecM2WrDone0_1f;
volatile uint32_t gAecM2WrDone1_1f;
volatile uint32_t gAecM2Adc0e_1g;
volatile uint32_t gAecM2Adc10_1g;
volatile uint32_t gAecM2Adc11_1g;

static inline uint32_t aecPopSlots1e(uint32_t mask) {
    uint32_t c = 0u;
    for (uint32_t i = 0u; i < kDmaNumSlots; ++i) {
        if (mask & (1u << i)) ++c;
    }
    return c;
}

static inline uint32_t aecCalcTrimDrop1e(uint32_t fifoUsed, uint32_t inflightSlots,
                                         uint32_t targetTotal, uint32_t maxTotal) {
    const uint32_t totalQueued = fifoUsed + inflightSlots * kDmaPeriodFrames;
    if (totalQueued <= maxTotal) return 0u;
    const uint32_t excess = totalQueued - targetTotal;
    return (excess < fifoUsed) ? excess : fifoUsed;
}

static inline uint32_t aecCalcPadNeed1e(uint32_t fifoUsed, uint32_t inflightSlots,
                                        uint32_t targetTotal, uint32_t fifoCap) {
    const uint32_t totalQueued = fifoUsed + inflightSlots * kDmaPeriodFrames;
    if (totalQueued >= targetTotal) return 0u;
    const uint32_t need = targetTotal - totalQueued;
    const uint32_t freeSp = (fifoCap > fifoUsed) ? (fifoCap - fifoUsed) : 0u;
    return (need < freeSp) ? need : freeSp;
}

static inline void aecRecordTrimTime1f(uint32_t nowMs32, uint32_t startMs32,
                                       volatile uint32_t &firstMs, volatile uint32_t &lastMs) {
    const uint32_t rel = (nowMs32 >= startMs32) ? (nowMs32 - startMs32) : 0u;
    if (firstMs == 0u) {
        firstMs = rel ? rel : 1u;
    }
    lastMs = rel;
}

static inline uint8_t wcdBotAnaGain1g(uint32_t routeMode) {
    return (routeMode == 2u) ? 0x00u : 0x08u; /* Mode 2: 0 dB analog PGA (was +12 dB); Mode 0/1: +12 dB */
}
static inline uint8_t wcdTopAnaGain1g(uint32_t routeMode) {
    return (routeMode == 2u) ? 0x04u : 0x08u; /* Mode 2: +6 dB analog PGA (Top NC Mic, 16cm from bottom spk); Mode 0/1: +12 dB */
}
static inline uint32_t txBotDigGainReg1g(uint32_t routeMode) {
    return (routeMode == 2u) ? 0xF0u : 0x03u; /* Mode 2: -16 dB (total 0-16=-16 dB); Mode 0/1: +3 dB */
}
static inline uint32_t txTopDigGainReg1g(uint32_t routeMode) {
    return (routeMode == 2u) ? 0xF4u : 0x03u; /* Mode 2: -12 dB (total +6-12=-6 dB, +10 dB over Bot); Mode 0/1: +3 dB */
}

static inline void aecFeedPlayBins1d(AecLagState1d &A, const int16_t *frames, uint32_t frameCount, uint64_t nowMs) {
    if (!frames || frameCount == 0u) return;
    if (A.playBinMs == 0u || nowMs > A.playBinMs + 15u || A.playBinMs > nowMs + 15u) {
        A.playBinMs = nowMs;
        A.playRemSum = 0u;
        A.playRemCnt = 0u;
    }
    for (uint32_t i = 0u; i < frameCount; ++i) {
        const int32_t l = static_cast<int32_t>(frames[i * 2u + 0u]);
        const int32_t r = static_cast<int32_t>(frames[i * 2u + 1u]);
        const uint32_t al = static_cast<uint32_t>(l < 0 ? -l : l);
        const uint32_t ar = static_cast<uint32_t>(r < 0 ? -r : r);
        A.playRemSum += (al + ar) >> 1u;
        A.playRemCnt += 1u;
        if (A.playRemCnt == 48u) {
            const uint16_t env = static_cast<uint16_t>((A.playRemSum / 48u) >> 4u);
            const uint32_t slot = static_cast<uint32_t>(A.playBinMs & kAecPlayMask1d);
            A.playEnv[slot] = env;
            __atomic_store_n(&A.playStamp[slot], A.playBinMs, __ATOMIC_RELEASE);
            A.playBinMs += 1u;
            A.playRemSum = 0u;
            A.playRemCnt = 0u;
        }
    }
}

static inline void aecAccumCap10ms1d(AecLagState1d &A, const int16_t *stereoPcm, uint32_t frames, uint64_t nowMs) {
    if (!stereoPcm) return;
    if (__atomic_exchange_n(&A.resetReq, 0u, __ATOMIC_ACQ_REL) != 0u) {
        bzero(A.xSumP, sizeof(A.xSumP));
        bzero(A.xSumSqP, sizeof(A.xSumSqP));
        bzero(A.xCorr0, sizeof(A.xCorr0));
        bzero(A.xCorr1, sizeof(A.xCorr1));
        A.sumC0 = 0u;
        A.sumC1 = 0u;
        A.sumSqC0 = 0u;
        A.sumSqC1 = 0u;
        A.nBins = 0u;
        A.pk0 = 0u;
        A.pk1 = 0u;
        A.fifoMin = 0u;
        A.fifoMax = 0u;
        A.fifoSamples = 0u;
        A.infMin = 0u;
        A.infMax = 0u;
        A.capLastMs = 0u;
        A.capDtMax = 0u;
    }
    if (A.capLastMs != 0u && nowMs >= A.capLastMs) {
        const uint32_t dt = static_cast<uint32_t>(nowMs - A.capLastMs);
        if (dt < 1000u && dt > A.capDtMax) A.capDtMax = dt;
    }
    A.capLastMs = nowMs;

    uint32_t nb = frames / 48u;
    if (nb == 0u) return;
    if (nb > 20u) nb = 20u;

    for (uint32_t b = 0u; b < nb; ++b) {
        uint32_t s0 = 0u, s1 = 0u;
        const uint32_t base = b * 48u;
        for (uint32_t k = 0u; k < 48u; ++k) {
            const int32_t v0 = static_cast<int32_t>(stereoPcm[(base + k) * 2u + 0u]);
            const int32_t v1 = static_cast<int32_t>(stereoPcm[(base + k) * 2u + 1u]);
            const uint32_t a0 = static_cast<uint32_t>(v0 < 0 ? -v0 : v0);
            const uint32_t a1 = static_cast<uint32_t>(v1 < 0 ? -v1 : v1);
            if (a0 > A.pk0) A.pk0 = a0;
            if (a1 > A.pk1) A.pk1 = a1;
            s0 += a0;
            s1 += a1;
        }
        if (A.nBins >= kAecMaxBins1d) continue;
        const uint64_t back = static_cast<uint64_t>(nb - 1u - b);
        const uint64_t subMs = (nowMs >= back) ? (nowMs - back) : 0u;
        if (subMs < kAecMaxLagMs1d) continue;
        const uint64_t oldestTs = subMs - (kAecMaxLagMs1d - 1u);
        if (__atomic_load_n(&A.playStamp[oldestTs & kAecPlayMask1d], __ATOMIC_ACQUIRE) != oldestTs) continue;

        const uint32_t c0 = (s0 / 48u) >> 4u;
        const uint32_t c1 = (s1 / 48u) >> 4u;
        A.sumC0 += c0;
        A.sumC1 += c1;
        A.sumSqC0 += static_cast<uint64_t>(c0) * static_cast<uint64_t>(c0);
        A.sumSqC1 += static_cast<uint64_t>(c1) * static_cast<uint64_t>(c1);
        A.nBins += 1u;

        for (uint32_t L = 0u; L < kAecMaxLagMs1d; ++L) {
            const uint64_t ts = subMs - L;
            const uint32_t slot = static_cast<uint32_t>(ts & kAecPlayMask1d);
            const uint32_t p = (__atomic_load_n(&A.playStamp[slot], __ATOMIC_ACQUIRE) == ts)
                ? static_cast<uint32_t>(A.playEnv[slot])
                : 0u;
            A.xSumP[L] += p;
            A.xSumSqP[L] += static_cast<uint64_t>(p) * static_cast<uint64_t>(p);
            A.xCorr0[L] += static_cast<uint64_t>(c0) * static_cast<uint64_t>(p);
            A.xCorr1[L] += static_cast<uint64_t>(c1) * static_cast<uint64_t>(p);
        }
    }
}

static inline void aecComputeBestLag1d(const AecLagState1d &A, bool ch1,
                                       uint32_t *outLag1, int32_t *outR1,
                                       uint32_t *outLag2, int32_t *outR2) {
    uint32_t lag1 = 0u, lag2 = 0u;
    int32_t best1 = -2000, best2 = -2000;
    const uint64_t n = static_cast<uint64_t>(A.nBins);
    if (n >= 20u) {
        const uint64_t sumC = ch1 ? A.sumC1 : A.sumC0;
        const uint64_t sumSqC = ch1 ? A.sumSqC1 : A.sumSqC0;
        const uint64_t ncSq = sumC * sumC;
        const uint64_t nSumSqC = n * sumSqC;
        const uint64_t varC = (nSumSqC > ncSq) ? (nSumSqC - ncSq) : 0u;
        const uint64_t sqC = static_cast<uint64_t>(isqrt64_477(varC));
        if (sqC != 0u) {
            int32_t rArr[kAecMaxLagMs1d];
            for (uint32_t L = 0u; L < kAecMaxLagMs1d; ++L) {
                const uint64_t sumP = A.xSumP[L];
                const uint64_t npSq = sumP * sumP;
                const uint64_t nSumSqP = n * A.xSumSqP[L];
                const uint64_t varP = (nSumSqP > npSq) ? (nSumSqP - npSq) : 0u;
                const uint64_t sqP = static_cast<uint64_t>(isqrt64_477(varP));
                int32_t r = 0;
                if (sqP != 0u) {
                    const uint64_t den = sqC * sqP;
                    const uint64_t corr = ch1 ? A.xCorr1[L] : A.xCorr0[L];
                    const int64_t num = static_cast<int64_t>(n * corr) - static_cast<int64_t>(sumC * sumP);
                    if (den >= 1000u) {
                        r = static_cast<int32_t>(num / static_cast<int64_t>(den / 1000u));
                    } else if (den != 0u) {
                        r = static_cast<int32_t>((num * 1000LL) / static_cast<int64_t>(den));
                    }
                    if (r > 1000) r = 1000;
                    if (r < -1000) r = -1000;
                }
                rArr[L] = r;
                if (r > best1) {
                    best1 = r;
                    lag1 = L;
                }
            }
            for (uint32_t L = 0u; L < kAecMaxLagMs1d; ++L) {
                const uint32_t diff = (L >= lag1) ? (L - lag1) : (lag1 - L);
                if (diff < 8u) continue;
                if (rArr[L] > best2) {
                    best2 = rArr[L];
                    lag2 = L;
                }
            }
        }
    }
    if (best1 < -1000) best1 = 0;
    if (best2 < -1000) best2 = 0;
    if (outLag1) *outLag1 = lag1;
    if (outR1) *outR1 = best1;
    if (outLag2) *outLag2 = lag2;
    if (outR2) *outR2 = best2;
}
IOMemoryDescriptor *gSeMd = nullptr;
IOMemoryMap        *gSeMm = nullptr;
volatile uint8_t   *gSeVirt = nullptr;

void setAw88261MuteLocked(bool mute);
static inline uint32_t txMicGainRegForRoute(uint32_t routeMode) {
    /* Mode 2 (SpeakerphoneCall, VPV9 pspk +44 dB pre-echo gain): -24 dB (0xE8 signed 8-bit 2's complement)
     * Mode 0 (Music/Record) & Mode 1 (Receiver, prec +28 dB):    +3 dB  (0x03, unchanged) */
    return (routeMode == 2u) ? 0xE8u : 0x03u;
}
void applyTxMicGainForRoute(uint32_t routeMode);
bool trySubmitNextDmaSlot(bool allowPartial);

static inline uint32_t gprVerSize(uint32_t pktBytes) {
    return 0x00000060u | ((pktBytes & 0xFFFu) << 8);
}

void gprStateCb(void *, int up) {
    __atomic_store_n(&gGprUp, up ? 1 : 0, __ATOMIC_RELEASE);
    if (up && native_audio_hw_stats[0] < 2) {
        native_audio_hw_stats[0] = 2;
    }
}

void updatePrmPacked() {
    uint32_t c1 = __atomic_load_n(&gCore1St, __ATOMIC_ACQUIRE) & 0xFFu;
    uint32_t c2 = __atomic_load_n(&gCore2St, __ATOMIC_ACQUIRE) & 0xFFu;
    uint32_t ck = __atomic_load_n(&gClkSt,   __ATOMIC_ACQUIRE) & 0xFFu;
    native_audio_hw_stats[7]  = static_cast<int32_t>(c1 | (c2 << 8) | (ck << 16));
    native_audio_hw_stats[12] = static_cast<int32_t>(c1);
    native_audio_hw_stats[13] = static_cast<int32_t>(c2);
    native_audio_hw_stats[14] = static_cast<int32_t>(ck);
    native_audio_hw_stats[15] = static_cast<int32_t>(
        (__atomic_load_n(&gAudioSmmuPacked, __ATOMIC_ACQUIRE) & 0xFFFFFFF0u) |
        (__atomic_load_n(&gPrmCore1Done, __ATOMIC_RELAXED) ? 1u : 0u) |
        (__atomic_load_n(&gPrmCore2Done, __ATOMIC_RELAXED) ? 2u : 0u) |
        ((ck != 0xFFu) ? 4u : 0u));
}

void recordPrmStatus(uint32_t opcode, uint32_t token, uint32_t st) {
    native_audio_hw_stats[5] = static_cast<int32_t>(st);
    native_audio_hw_stats[6] = static_cast<int32_t>(opcode);
    if (token == kTokPrmCore1) {
        __atomic_store_n(&gCore1St, st & 0xFFu, __ATOMIC_RELEASE);
        __atomic_store_n(&gPrmCore1Done, 1, __ATOMIC_RELEASE);
        if (native_audio_hw_stats[0] < 4) native_audio_hw_stats[0] = 4;
    } else if (token == kTokPrmCore2) {
        __atomic_store_n(&gCore2St, st & 0xFFu, __ATOMIC_RELEASE);
        __atomic_store_n(&gPrmCore2Done, 1, __ATOMIC_RELEASE);
        if (native_audio_hw_stats[0] < 5) native_audio_hw_stats[0] = 5;
    } else if (token == kTokPrmVaClk) {
        __atomic_store_n(&gPrmVaClkDone, 1, __ATOMIC_RELEASE);
    } else if (token == kTokPrmVaClk473) {
        gWcd472.vaClkSt = st & 0xFFu;
        __atomic_store_n(&gWcd472.vaClkDone, 1u, __ATOMIC_RELEASE);
    } else if (token == kTokPrmTxClk) {
        gWcd472.txClkSt = st & 0xFFu;
        __atomic_store_n(&gWcd472.txClkDone, 1u, __ATOMIC_RELEASE);
    } else if (token == kTokPrmCoreV2_475) {
        gWcd472.coreV2St = st & 0xFFu;
        __atomic_store_n(&gWcd472.coreV2Done, 1u, __ATOMIC_RELEASE);
    } else if (token == kTokPrmRxTxClk479) {
        gWcd472.rxTxClkSt = st & 0xFFu;
        __atomic_store_n(&gWcd472.rxTxClkDone, 1u, __ATOMIC_RELEASE);
    } else if (token == kTokPrmCore2_482) {
        gWcd472.core2St482 = st & 0xFFu;
        __atomic_store_n(&gWcd472.core2Done482, 1u, __ATOMIC_RELEASE);
    } else if ((token & 0xFFFFFFFCu) == kTokPrmExtBase486) {
        uint32_t extIdx486 = 0u;
        if (prmExtTokMatch486(token, &extIdx486)) {
            gWcd472.extClkSt486[extIdx486] = st & 0xFFu;
            __atomic_store_n(&gWcd472.extClkDone486[extIdx486], 1u, __ATOMIC_RELEASE);
        }
    } else if (token == kTokPrmClkRel) {
        /* Release finished; now immediately request new (gWantClkFreq, gWantClkAttr) */
        __atomic_store_n(&gPrmClkPhase, 2u, __ATOMIC_RELEASE);
        PrmClkReqPkt pkt;
        bzero(&pkt, sizeof(pkt));
        pkt.hdr.version_size         = 0x00004c60u;
        pkt.hdr.domain               = 0x00000302u;
        pkt.hdr.src_port             = kGprSrcPrm;
        pkt.hdr.dst_port             = kGprDstPrm;
        pkt.hdr.token                = kTokPrmClk;
        pkt.hdr.opcode               = kOpPrmReqHwRsc;
        pkt.cmd.payload_size         = 0x00000024u;
        pkt.param.module_instance_id = kGprDstPrm;
        pkt.param.param_id           = kParamIdRscHwClk;
        pkt.param.param_size         = 20u;
        pkt.num_clock_id             = 1u;
        pkt.clock_id                 = kClkIdLpaifVaIbit;
        pkt.clock_freq               = __atomic_load_n(&gWantClkFreq, __ATOMIC_ACQUIRE);
        pkt.clock_attri              = __atomic_load_n(&gWantClkAttr, __ATOMIC_ACQUIRE);
        pkt.clock_root               = 0u;
        (void)peridot_adsp_send(gGprCh, &pkt, sizeof(pkt));
    } else if (token == kTokPrmClk) {
        uint32_t ph = __atomic_load_n(&gPrmClkPhase, __ATOMIC_ACQUIRE);
        if (ph == 2u) {
            if (st == 0u) {
                __atomic_store_n(&gCurClkFreq, __atomic_load_n(&gWantClkFreq, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
                __atomic_store_n(&gCurClkAttr, __atomic_load_n(&gWantClkAttr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
                __atomic_store_n(&gPrmClkPhase, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gClkSt, 0u, __ATOMIC_RELEASE);
            } else {
                /* Requested freq/attri rejected: immediately re-request safe default (6.144M, attri=4) */
                __atomic_store_n(&gPcmGeomMode, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gWantClkFreq, 6144000u, __ATOMIC_RELEASE);
                __atomic_store_n(&gWantClkAttr, 4u, __ATOMIC_RELEASE);
                __atomic_store_n(&gPrmClkPhase, 3u, __ATOMIC_RELEASE);
                PrmClkReqPkt pkt;
                bzero(&pkt, sizeof(pkt));
                pkt.hdr.version_size         = 0x00004c60u;
                pkt.hdr.domain               = 0x00000302u;
                pkt.hdr.src_port             = kGprSrcPrm;
                pkt.hdr.dst_port             = kGprDstPrm;
                pkt.hdr.token                = kTokPrmClk;
                pkt.hdr.opcode               = kOpPrmReqHwRsc;
                pkt.cmd.payload_size         = 0x00000024u;
                pkt.param.module_instance_id = kGprDstPrm;
                pkt.param.param_id           = kParamIdRscHwClk;
                pkt.param.param_size         = 20u;
                pkt.num_clock_id             = 1u;
                pkt.clock_id                 = kClkIdLpaifVaIbit;
                pkt.clock_freq               = 6144000u;
                pkt.clock_attri              = 4u;
                pkt.clock_root               = 0u;
                (void)peridot_adsp_send(gGprCh, &pkt, sizeof(pkt));
            }
        } else {
            __atomic_store_n(&gPrmClkPhase, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gClkSt, st & 0xFFu, __ATOMIC_RELEASE);
            if (st == 0u) {
                __atomic_store_n(&gCurClkFreq, __atomic_load_n(&gWantClkFreq, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
                __atomic_store_n(&gCurClkAttr, __atomic_load_n(&gWantClkAttr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
            }
        }
        if (native_audio_hw_stats[0] < 6) native_audio_hw_stats[0] = 6;
    }
    updatePrmPacked();
}

void handleDspBasicRsp(uint32_t token, uint32_t cmdOp, uint32_t st) {
    if (token == kTokGraphOpen1 || (cmdOp == kOpApmGraphOpen && __atomic_load_n(&gDspState, __ATOMIC_ACQUIRE) == 1u)) {
        native_audio_dsp_stats[1] = (native_audio_dsp_stats[1] & 0xFFFFFF00u) | (st & 0xFFu);
        if (st == 0u) { __atomic_store_n(&gDspState, 2u, __ATOMIC_RELEASE); native_audio_dsp_stats[0] = 2u; }
        else          { __atomic_store_n(&gDspState, 0x81u, __ATOMIC_RELEASE); native_audio_dsp_stats[0] = 0x81u; }
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if (token == kTokGraphOpen2 || (cmdOp == kOpApmGraphOpen && __atomic_load_n(&gDspState, __ATOMIC_ACQUIRE) == 2u)) {
        native_audio_dsp_stats[1] = (native_audio_dsp_stats[1] & 0xFFFF00FFu) | ((st & 0xFFu) << 8u);
        if (st == 0u) { __atomic_store_n(&gDspState, 3u, __ATOMIC_RELEASE); native_audio_dsp_stats[0] = 3u; }
        else          { __atomic_store_n(&gDspState, 0x81u, __ATOMIC_RELEASE); native_audio_dsp_stats[0] = 0x81u; }
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if ((token >= kTokCfgBase && token < (kTokCfgBase + kNumCfgSteps)) || token == kTokGraphCfg || cmdOp == kOpApmSetCfg) {
        uint32_t step = (token >= kTokCfgBase && token < (kTokCfgBase + kNumCfgSteps))
                        ? (token - kTokCfgBase)
                        : __atomic_load_n(&gCfgStep, __ATOMIC_ACQUIRE);
        if (step < kNumCfgSteps) {
            uint32_t cand = __atomic_load_n(&gTdmCandIdx, __ATOMIC_ACQUIRE);
            if (st != 0u && cand == 0u && (__atomic_load_n(&gTdmMode, __ATOMIC_ACQUIRE) != 0u || __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) != 0u)) {
                __atomic_store_n(&gTdmMode, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gPcmGeomMode, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gBclkReapplyReq, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gDspState, 10u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 10u;
                __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
                return;
            }
            if (step == 2u && st != 0u && (cand + 1u) < kNumTdmCands) {
                __atomic_store_n(&gTdmCandIdx, cand + 1u, __ATOMIC_RELEASE);
                uint32_t packed = __atomic_load_n(&gCfgPacked, __ATOMIC_ACQUIRE);
                packed = (packed & 0x00FFFFFFu) | (((cand + 1u) & 0xFu) << 24u);
                __atomic_store_n(&gCfgPacked, packed, __ATOMIC_RELEASE);
                native_audio_dsp_stats[2] = packed;
                __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
                return;
            }
            uint32_t nib = (st & 0xFu);
            if (st != 0u && nib == 0u) nib = 0xFu;
            uint32_t packed = __atomic_load_n(&gCfgPacked, __ATOMIC_ACQUIRE);
            packed = (packed & ~(0xFu << (step * 4u))) | (nib << (step * 4u));
            packed = (packed & 0x00FFFFFFu) | ((cand & 0xFu) << 24u);
            __atomic_store_n(&gCfgPacked, packed, __ATOMIC_RELEASE);
            native_audio_dsp_stats[2] = packed;
            native_audio_dsp_stats[12] = (cand << 8u) | (st & 0xFFu);
            uint32_t nextStep = step + 1u;
            __atomic_store_n(&gCfgStep, nextStep, __ATOMIC_RELEASE);
            if (nextStep >= kNumCfgSteps) {
                /* Steps 0..2 (HW_EP_MF_CFG, FRAME_SIZE_FACTOR, TDM_INTF_CFG) are mandatory; steps 3..4 optional */
                if ((packed & 0xFFFu) == 0u) {
                    __atomic_store_n(&gDspState, 4u, __ATOMIC_RELEASE);
                    native_audio_dsp_stats[0] = 4u;
                } else {
                    __atomic_store_n(&gDspState, 0x82u, __ATOMIC_RELEASE);
                    native_audio_dsp_stats[0] = 0x82u;
                }
            }
        }
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if (token == kTokShmMap || cmdOp == kOpApmShmMap) {
        uint32_t triedMsw = gDmaAddrMswCur;
        native_audio_dsp_stats[3] = ((triedMsw & 0xFFu) << 24u) | (st & 0xFFFFFFu);
        if (st != 0u) {
            uint32_t r = __atomic_load_n(&gShmMapRetry, __ATOMIC_ACQUIRE);
            if (r == 0u && triedMsw != 1u) {
                __atomic_store_n(&gShmMapRetry, 1u, __ATOMIC_RELEASE);
                gDmaAddrMswCur = 1u;
                __atomic_store_n(&gDspState, 4u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 4u;
            } else if (r < 2u && triedMsw != 0u) {
                __atomic_store_n(&gShmMapRetry, 2u, __ATOMIC_RELEASE);
                gDmaAddrMswCur = 0u;
                __atomic_store_n(&gDspState, 4u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 4u;
            } else {
                __atomic_store_n(&gDspState, 0x83u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 0x83u;
            }
        }
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if (token == kTokGraphPrep || cmdOp == kOpApmGraphPrepare) {
        native_audio_dsp_stats[4] = st;
        if (st == 0u) {
            __atomic_store_n(&gDspState, 6u, __ATOMIC_RELEASE);
            native_audio_dsp_stats[0] = 6u;
        } else {
            uint32_t cand = __atomic_load_n(&gTdmCandIdx, __ATOMIC_ACQUIRE);
            uint32_t pcmM = __atomic_load_n(&gPcmConvMode, __ATOMIC_ACQUIRE);
            if (cand == 0u && (__atomic_load_n(&gTdmMode, __ATOMIC_ACQUIRE) != 0u || __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) != 0u || pcmM != 2u)) {
                __atomic_store_n(&gTdmMode, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gPcmGeomMode, 0u, __ATOMIC_RELEASE);
                if (pcmM != 2u) __atomic_store_n(&gPcmConvMode, 2u, __ATOMIC_RELEASE);
                __atomic_store_n(&gBclkReapplyReq, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gDspState, 10u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 10u;
            } else if ((cand + 1u) < kNumTdmCands) {
                __atomic_store_n(&gTdmCandIdx, cand + 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gDspState, 10u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 10u;
            } else {
                __atomic_store_n(&gDspState, 0x84u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 0x84u;
            }
        }
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if (token == kTokGraphStart || cmdOp == kOpApmGraphStart) {
        native_audio_dsp_stats[5] = st;
        if (st == 0u) {
            __atomic_store_n(&gDspState, 7u, __ATOMIC_RELEASE);
            native_audio_dsp_stats[0] = 7u;
        } else {
            uint32_t cand = __atomic_load_n(&gTdmCandIdx, __ATOMIC_ACQUIRE);
            uint32_t pcmM = __atomic_load_n(&gPcmConvMode, __ATOMIC_ACQUIRE);
            if (cand == 0u && (__atomic_load_n(&gTdmMode, __ATOMIC_ACQUIRE) != 0u || __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) != 0u || pcmM != 2u)) {
                __atomic_store_n(&gTdmMode, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gPcmGeomMode, 0u, __ATOMIC_RELEASE);
                if (pcmM != 2u) __atomic_store_n(&gPcmConvMode, 2u, __ATOMIC_RELEASE);
                __atomic_store_n(&gBclkReapplyReq, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gDspState, 10u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 10u;
            } else if ((cand + 1u) < kNumTdmCands) {
                __atomic_store_n(&gTdmCandIdx, cand + 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gDspState, 10u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 10u;
            } else {
                __atomic_store_n(&gDspState, 0x85u, __ATOMIC_RELEASE);
                native_audio_dsp_stats[0] = 0x85u;
            }
        }
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if (token == kTokGraphClose || cmdOp == kOpApmGraphClose) {
        uint32_t cand = __atomic_load_n(&gTdmCandIdx, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gCfgStep, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gCfgPacked, (cand & 0xFu) << 24u, __ATOMIC_RELEASE);
        native_audio_dsp_stats[2] = (cand & 0xFu) << 24u;
        __atomic_store_n(&gDspState, 0u, __ATOMIC_RELEASE);
        native_audio_dsp_stats[0] = 0u;
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&gBclkReapplyReq, 0u, __ATOMIC_ACQ_REL) != 0u) {
            uint32_t gm = __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) % 7u;
            uint32_t wf = (gm >= 4u) ? 3072000u : 6144000u;
            uint32_t wa = (gm == 1u || gm == 5u) ? 1u : 4u;
            uint32_t cf = __atomic_load_n(&gCurClkFreq, __ATOMIC_ACQUIRE);
            uint32_t ca = __atomic_load_n(&gCurClkAttr, __ATOMIC_ACQUIRE);
            if (wf != cf || wa != ca) {
                __atomic_store_n(&gWantClkFreq, wf, __ATOMIC_RELEASE);
                __atomic_store_n(&gWantClkAttr, wa, __ATOMIC_RELEASE);
                __atomic_store_n(&gPrmClkPhase, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gClkSt, 0xFEu, __ATOMIC_RELEASE);
                PrmClkRelPkt rpkt;
                bzero(&rpkt, sizeof(rpkt));
                rpkt.hdr.version_size         = 0x00004060u;
                rpkt.hdr.domain               = 0x00000302u;
                rpkt.hdr.src_port             = kGprSrcPrm;
                rpkt.hdr.dst_port             = kGprDstPrm;
                rpkt.hdr.token                = kTokPrmClkRel;
                rpkt.hdr.opcode               = kOpPrmRelHwRsc;
                rpkt.cmd.payload_size         = 0x00000018u;
                rpkt.param.module_instance_id = kGprDstPrm;
                rpkt.param.param_id           = kParamIdRscHwClk;
                rpkt.param.param_size         = 8u;
                rpkt.num_clock_id             = 1u;
                rpkt.clock_id                 = kClkIdLpaifVaIbit;
                (void)peridot_adsp_send(gGprCh, &rpkt, sizeof(rpkt));
            }
        }
    } else if (token == kTokMediaFmt || cmdOp == kOpWrShmMediaFmt) {
        native_audio_dsp_stats[6] = st;
        if (st == 0u) { __atomic_store_n(&gDspState, 8u, __ATOMIC_RELEASE); native_audio_dsp_stats[0] = 8u; }
        else          { __atomic_store_n(&gDspState, 0x86u, __ATOMIC_RELEASE); native_audio_dsp_stats[0] = 0x86u; }
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if (cmdOp == kOpWrShmDataBufV2) {
        native_audio_dsp_stats[13] = st;
        if (st != 0u) {
            __atomic_fetch_add(&native_audio_dsp_stats[10], 1u, __ATOMIC_RELAXED);
        }
    }
}

void gprRecvCb(void *, const uint8_t *data, uint32_t len) {
    __atomic_fetch_add(&native_audio_hw_stats[2], 1, __ATOMIC_RELAXED);
    if (!data || len < sizeof(GprHdr)) return;

    GprHdr h;
    memcpy(&h, data, sizeof(h));
    native_audio_hw_stats[4] = static_cast<int32_t>(h.opcode);
    if (h.dst_port == kGprSrcCapData477 || h.src_port == kCapIidRdShmEp477 ||
        h.src_port == kCapIidCodecDma477 || h.src_port == kCapIidPcmConv477 ||
        h.src_port == kCapIidPcmEnc484) {
        __atomic_fetch_add(&gWcd472.capRxAnyCnt, 1u, __ATOMIC_RELAXED);
        gWcd472.capRxLastDst = h.dst_port;
        gWcd472.capRxLastOp  = h.opcode;
        gWcd472.capRxLastLen = len;
        gWcd472.capRxLastTok = h.token;
        for (uint32_t i = 0u; i < 6u; ++i) {
            uint32_t w = 0u;
            if (len >= 24u + (i + 1u) * 4u) memcpy(&w, data + 24u + i * 4u, 4u);
            gWcd472.capRxW[i] = w;
        }
    }

    if (h.opcode == kOpApmRspSpf && len >= 28u) {
        uint32_t spf = 0;
        memcpy(&spf, data + 24u, 4u);
        native_audio_hw_stats[3] = static_cast<int32_t>(spf);
        if (spf == 1u) {
            __atomic_store_n(&gSpfReady, 1, __ATOMIC_RELEASE);
            if (native_audio_hw_stats[0] < 3) native_audio_hw_stats[0] = 3;
        }
    } else if (h.opcode == kOpApmRspShmMap && len >= 28u) {
        uint32_t hdl = 0;
        memcpy(&hdl, data + 24u, 4u);
        __atomic_store_n(&gDspMemHandle, hdl, __ATOMIC_RELEASE);
        native_audio_dsp_stats[7] = hdl;
        native_audio_dsp_stats[3] = 0u;
        __atomic_store_n(&gDspState, 5u, __ATOMIC_RELEASE);
        native_audio_dsp_stats[0] = 5u;
        __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    } else if (h.opcode == kOpRdShmDataDoneV2_477 && len >= 48u) {
        /* PERIDOT_F477_MIC_CAPTURE / PERIDOT_F491_RDSHM_TSFIX_TXFSRST:
         * DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_DONE_V2 (data+44u is timestamp_lsw, NOT offset) */
        uint32_t st = 0u, addrLsw = 0u, dsz = 0u, off = 0u;
        memcpy(&st, data + 24u, 4u);
        memcpy(&addrLsw, data + 28u, 4u);
        memcpy(&dsz, data + 40u, 4u);
        memcpy(&off, data + 44u, 4u);
        gWcd472.capLastSt = st;
        gWcd472.capLastSize = dsz;
        gWcd472.capLastOff = off;
        __atomic_fetch_add(&gWcd472.capDoneCnt, 1u, __ATOMIC_RELAXED);
        if (st != 0u) __atomic_fetch_add(&gWcd472.capErrCnt, 1u, __ATOMIC_RELAXED);
        if (st == 0u && dsz >= 4u && gDmaVirt != nullptr) {
            const uint32_t baseLsw = static_cast<uint32_t>(kAudioIovaBase & 0xFFFFFFFFULL);
            const uint32_t rel = rdShmDoneRelOff491(addrLsw, baseLsw);
            if (rel >= kCapDmaOffset477 && rel <= kDmaTotalBytes && dsz <= (kDmaTotalBytes - rel)) {
                __asm__ volatile("dsb sy" ::: "memory");
                const int16_t *pcm = reinterpret_cast<const int16_t *>(const_cast<const uint8_t *>(gDmaVirt + rel));
                const uint32_t frames = dsz / 4u;
                if (gWcd472.capCnt0 == 0u) {
                    const uint32_t nCopy = (frames * 2u < 8u) ? (frames * 2u) : 8u;
                    for (uint32_t i = 0u; i < nCopy; ++i) gWcd472.capSampleHead[i] = pcm[i];
                }
                uint32_t nz0 = gWcd472.capNz0, nz1 = gWcd472.capNz1;
                uint32_t pk0 = gWcd472.capPeak0, pk1 = gWcd472.capPeak1;
                uint64_t sq0 = gWcd472.capSumSq0, sq1 = gWcd472.capSumSq1;
                uint32_t c0 = gWcd472.capCnt0, c1 = gWcd472.capCnt1;
                capAccumStereoS16_477(pcm, frames, &nz0, &nz1, &pk0, &pk1, &sq0, &sq1, &c0, &c1);
                gWcd472.capNz0 = nz0; gWcd472.capNz1 = nz1;
                gWcd472.capPeak0 = pk0; gWcd472.capPeak1 = pk1;
                gWcd472.capSumSq0 = sq0; gWcd472.capSumSq1 = sq1;
                gWcd472.capCnt0 = c0; gWcd472.capCnt1 = c1;
                if (c0 != 0u) gWcd472.capRms0 = isqrt64_477(sq0 / static_cast<uint64_t>(c0));
                if (c1 != 0u) gWcd472.capRms1 = isqrt64_477(sq1 / static_cast<uint64_t>(c1));
            }
        }
        /* PERIDOT_F495_HAL_MIC_CAPTURE: continuous HAL capture stream refill & mono SPSC write */
        if (__atomic_load_n(&gWcd472.capStreamActive495, __ATOMIC_ACQUIRE) != 0u) {
            if (st == 0u && dsz >= 4u && gDmaVirt != nullptr) {
                const uint32_t baseLsw = static_cast<uint32_t>(kAudioIovaBase & 0xFFFFFFFFULL);
                const uint32_t rel = rdShmDoneRelOff491(addrLsw, baseLsw);
                if (rel >= kCapDmaOffset477 && rel <= kDmaTotalBytes && dsz <= (kDmaTotalBytes - rel)) {
                    __asm__ volatile("dsb sy" ::: "memory");
                    const int16_t *pcm = reinterpret_cast<const int16_t *>(const_cast<const uint8_t *>(gDmaVirt + rel));
                    const uint32_t frames = dsz / 4u;
                    uint32_t pk = gWcd472.capStreamPeak495;
                    const uint64_t wr0 = gWcd472.inWrPtr495 ? __atomic_load_n(gWcd472.inWrPtr495, __ATOMIC_RELAXED) : gWcd472.capStreamFrames495;
                    const uint64_t wr1 = capWriteMonoRing495(pcm, frames, gWcd472.inRing495, gWcd472.inRingMask495, wr0, &pk);
                    gWcd472.capStreamPeak495 = pk;
                    gWcd472.capStreamFrames495 += frames;
                    if (gWcd472.inWrPtr495) {
                        __atomic_store_n(gWcd472.inWrPtr495, wr1, __ATOMIC_RELEASE);
                    }
                    if (__atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE) == 2u) {
                        aecAccumCap10ms1d(gAec1d, pcm, frames, mach_absolute_time() / 19200ULL);
                        gAecM2WrDone1_1f = __atomic_load_n(&native_audio_dsp_stats[9], __ATOMIC_RELAXED);
                    }
                }
            }
            if (__atomic_load_n(&gWcd472.capStreamActive495, __ATOMIC_ACQUIRE) != 0u && gGprCh && gDspMemHandle) {
                const uint32_t slot = (h.token >= kTokCapDataBase477) ? ((h.token - kTokCapDataBase477) % kCapDmaNumSlots477) : 0u;
                uint32_t pkt[14];
                bzero(pkt, sizeof(pkt));
                pkt[0] = gprVerSize(56u);
                pkt[1] = 0x00000302u;
                pkt[2] = kGprSrcCapData477;
                pkt[3] = kCapIidRdShmEp477;
                pkt[4] = kTokCapDataBase477 + slot;
                pkt[5] = kOpRdShmDataBufV2_477;
                pkt[6] = static_cast<uint32_t>(kAudioIovaBase + kCapDmaOffset477 + slot * kCapDmaSlotStride477);
                pkt[7] = gDmaAddrMswCur;
                pkt[8] = gDspMemHandle;
                pkt[9] = kCapReadBytes477;
                if (peridot_adsp_send(gGprCh, pkt, 56u) == 0) {
                    __atomic_fetch_add(&gWcd472.capSubmitted, 1u, __ATOMIC_RELAXED);
                }
            }
            return;
        }
        if (__atomic_load_n(&gWcd472.capActive, __ATOMIC_ACQUIRE)) {
            const uint32_t wd = __atomic_fetch_add(&gWcd472.capWinDone, 1u, __ATOMIC_ACQ_REL) + 1u;
            const uint32_t sub = __atomic_load_n(&gWcd472.capSubmitted, __ATOMIC_ACQUIRE);
            if (wd < kCapWinTarget477 && sub < kCapWinTarget477 && gGprCh && gDspMemHandle) {
                const uint32_t slot = (h.token >= kTokCapDataBase477) ? ((h.token - kTokCapDataBase477) % kCapDmaNumSlots477) : 0u;
                uint32_t pkt[14];
                bzero(pkt, sizeof(pkt));
                pkt[0] = gprVerSize(56u);
                pkt[1] = 0x00000302u;
                pkt[2] = kGprSrcCapData477;
                pkt[3] = kCapIidRdShmEp477;
                pkt[4] = kTokCapDataBase477 + slot;
                pkt[5] = kOpRdShmDataBufV2_477;
                pkt[6] = static_cast<uint32_t>(kAudioIovaBase + kCapDmaOffset477 + slot * kCapDmaSlotStride477);
                pkt[7] = gDmaAddrMswCur;
                pkt[8] = gDspMemHandle;
                pkt[9] = kCapReadBytes477;
                if (peridot_adsp_send(gGprCh, pkt, 56u) == 0) {
                    __atomic_fetch_add(&gWcd472.capSubmitted, 1u, __ATOMIC_RELAXED);
                }
            }
        }
    } else if (h.opcode == kOpWrShmDataDoneV2 && len >= 40u) {
        uint32_t st = 0;
        memcpy(&st, data + 36u, 4u);
        native_audio_dsp_stats[13] = st;
        __atomic_fetch_add(&native_audio_dsp_stats[9], 1u, __ATOMIC_RELAXED);
        if (st != 0u) __atomic_fetch_add(&native_audio_dsp_stats[10], 1u, __ATOMIC_RELAXED);
        uint32_t slot = (h.token >= kTokDataBase) ? ((h.token - kTokDataBase) % kDmaNumSlots) : 0u;
        uint32_t mask = __atomic_fetch_and(&gDspInflightMask, ~(1u << slot), __ATOMIC_ACQ_REL) & ~(1u << slot);
        native_audio_dsp_stats[15] = mask;
        /* Defer refill to ioa2MainThread/pumpDspPlayback() (never acquire sleeping IOLock inside GLINK RX!) */
        (void)mask;
    } else if (h.opcode == kOpGprBasicRsp && len >= 32u) {
        uint32_t cmdOp = 0, st = 0;
        memcpy(&cmdOp, data + 24u, 4u);
        memcpy(&st, data + 28u, 4u);
        if ((h.token & kTokCapMask477) == kTokCapTag477) {
            if (h.token >= kTokCapDataBase477) {
                __atomic_fetch_add(&gWcd472.capDataRspCnt, 1u, __ATOMIC_RELAXED);
                gWcd472.capDataRspOp = cmdOp;
                gWcd472.capDataRspSt = st;
                return;
            }
            gWcd472.capAckTok = h.token;
            gWcd472.capAckSt  = st;
            __atomic_fetch_add(&gWcd472.capAckSeq, 1u, __ATOMIC_RELEASE);
            return;
        }
        if (cmdOp == kOpPrmReqHwRsc || cmdOp == kOpPrmRelHwRsc) {
            recordPrmStatus(h.opcode, h.token, st);
        } else {
            native_audio_hw_stats[5] = static_cast<int32_t>(st);
            handleDspBasicRsp(h.token, cmdOp, st);
        }
    } else if ((h.opcode == kOpPrmRspReqHwRsc || h.opcode == kOpPrmRspRelHwRsc) && len >= 32u) {
        uint32_t st = 0;
        memcpy(&st, data + 28u, 4u);
        recordPrmStatus(h.opcode, h.token, st);
    }
}

uint32_t readPhysU32(uint64_t physAddr) {
    uint64_t page = physAddr & ~0xFFFULL;
    uint32_t off  = static_cast<uint32_t>(physAddr & 0xFFFULL);
    uint32_t val  = 0xDEAD0000u;
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(page, 0x1000ULL, kIODirectionIn);
    if (!desc) return val;
    IOMemoryMap *m = desc->map(kIOMapInhibitCache);
    if (m) {
        volatile uint32_t *regs = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
        if (regs) val = regs[off / 4u];
        m->release();
    }
    desc->release();
    return val;
}

void probeMainTlmmAudioPins() {
    if (gMainTlmmProbed) return;
    gMainTlmmProbed = 1;
    native_audio_hw_stats[8]  = static_cast<int32_t>(readPhysU32(kGccBase + 0x52000ULL));
    native_audio_hw_stats[9]  = static_cast<int32_t>(readPhysU32(kGccBase + 0x52008ULL));
    native_audio_hw_stats[10] = static_cast<int32_t>(readPhysU32(kGccBase + 0x52010ULL));
    native_audio_hw_stats[11] = 0;
}

/* ==================== QUPv3_1 SE3 GENI I2C + Dual AW88261 Smart PA ==================== */
constexpr uint64_t kGccSize      = 0x00060000ULL;
constexpr uint32_t kGccVoteWrap1 = 0x52010u;
constexpr uint32_t kGccWrap1Mask = 0x0000008Fu;
constexpr uint32_t kGccSe3Halt   = 0x1e3acu;
constexpr uint32_t kGccSe3CmdRcg = 0x1e3b8u;
constexpr uint32_t kGccSe3CfgRcg = 0x1e3bcu;

constexpr uint64_t kTlmmBase     = 0x0f100000ULL;
constexpr uint64_t kQup1Se3Base  = 0x0088c000ULL;
constexpr uint64_t kQup1Se3Size  = 0x00004000ULL;

constexpr uint32_t kGeniClkCfg        = 0x048u;
constexpr uint32_t kGeniIfDisable     = 0x064u;
constexpr uint32_t kGeniFwRev         = 0x068u;
constexpr uint32_t kGeniByteGran      = 0x254u;
constexpr uint32_t kGeniDmaMode       = 0x258u;
constexpr uint32_t kGeniTxPack0       = 0x260u;
constexpr uint32_t kGeniTxPack1       = 0x264u;
constexpr uint32_t kGeniTxLen         = 0x26cu;
constexpr uint32_t kGeniRxLen         = 0x270u;
constexpr uint32_t kGeniSclCounters   = 0x278u;
constexpr uint32_t kGeniRxPack0       = 0x284u;
constexpr uint32_t kGeniRxPack1       = 0x288u;
constexpr uint32_t kGeniMCmd0         = 0x600u;
constexpr uint32_t kGeniMCmdCtrl      = 0x604u;
constexpr uint32_t kGeniMIrqStatus    = 0x610u;
constexpr uint32_t kGeniMIrqEn        = 0x614u;
constexpr uint32_t kGeniMIrqClear     = 0x618u;
constexpr uint32_t kGeniTxFifo        = 0x700u;
constexpr uint32_t kGeniRxFifo        = 0x780u;
constexpr uint32_t kGeniRxFifoStatus  = 0x804u;
constexpr uint32_t kGeniTxWatermark   = 0x80cu;
constexpr uint32_t kGeniSeIrqEn       = 0xe1cu;

constexpr uint32_t kGeniMIrqCmdDone   = (1u << 0);
constexpr uint32_t kGeniMIrqErrors    = (0x0Eu) | (0x3Fu << 9);
constexpr uint32_t kGeniMIrqTxWm      = (1u << 30);
constexpr uint32_t kGeniStopStretch   = (1u << 2);

inline uint32_t mmioRd(volatile uint8_t *base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}
inline void mmioWr(volatile uint8_t *base, uint32_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool tlmmWritePin(uint32_t gpio, uint32_t ctl, bool setOut, uint32_t outVal) {
    uint64_t phys = kTlmmBase + static_cast<uint64_t>(gpio) * 0x1000ULL;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(phys), 0x1000ULL, kIODirectionInOut);
    if (!md) return false;
    IOMemoryMap *mm = md->map(kIOMapInhibitCache);
    bool ok = false;
    if (mm) {
        volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
        if (reg) {
            reg[0] = ctl;
            __asm__ volatile("dsb sy" ::: "memory");
            if (setOut) {
                reg[1] = outVal ? 2u : 0u;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            ok = true;
        }
        mm->release();
    }
    md->release();
    return ok;
}

void geniRecoverEngine(volatile uint8_t *se) {
    mmioWr(se, kGeniTxWatermark, 0u);
    for (int j = 0; j < 100; ++j) {
        uint32_t st2 = mmioRd(se, kGeniMIrqStatus);
        if (st2) mmioWr(se, kGeniMIrqClear, st2);
        if (st2 & kGeniMIrqCmdDone) break;
        IODelay(5);
    }
    if (mmioRd(se, 0x40u) & 1u) {
        mmioWr(se, kGeniMCmdCtrl, 1u << 2);
        for (int j = 0; j < 200; ++j) {
            uint32_t st2 = mmioRd(se, kGeniMIrqStatus);
            if (st2) mmioWr(se, kGeniMIrqClear, st2);
            if ((mmioRd(se, 0x40u) & 1u) == 0u) break;
            IODelay(5);
        }
        if (mmioRd(se, 0x40u) & 1u) {
            mmioWr(se, kGeniMCmdCtrl, 1u << 1);
            IODelay(200);
        }
    }
    for (int j = 0; j < 8; ++j) {
        if ((mmioRd(se, kGeniRxFifoStatus) & 0x1FFFFFFu) == 0u) break;
        (void)mmioRd(se, kGeniRxFifo);
    }
    mmioWr(se, kGeniMIrqClear, 0xFFFFFFFFu);
}

uint32_t geniWaitCmdDone(volatile uint8_t *se, uint32_t txWord, bool sendTx) {
    bool sent = !sendTx;
    for (int i = 0; i < 4000; ++i) {
        uint32_t st = mmioRd(se, kGeniMIrqStatus);
        if (st) mmioWr(se, kGeniMIrqClear, st);
        if (st & kGeniMIrqErrors) {
            geniRecoverEngine(se);
            return st;
        }
        if (!sent && (st & kGeniMIrqTxWm)) {
            mmioWr(se, kGeniTxFifo, txWord);
            mmioWr(se, kGeniTxWatermark, 0u);
            sent = true;
        }
        if (st & kGeniMIrqCmdDone) {
            return sent ? 0u : 0xDEAD0001u;
        }
        IODelay(5);
    }
    geniRecoverEngine(se);
    return 0xDEAD0002u;
}

bool geniI2cReadBe16(volatile uint8_t *se, uint8_t addr, uint8_t reg, uint16_t *outVal, uint32_t *outErr) {
    mmioWr(se, kGeniMIrqClear, 0xFFFFFFFFu);
    mmioWr(se, kGeniTxLen, 1u);
    mmioWr(se, kGeniMCmd0, (1u << 27) | (static_cast<uint32_t>(addr) << 9) | kGeniStopStretch);
    mmioWr(se, kGeniTxWatermark, 1u);
    uint32_t err = geniWaitCmdDone(se, static_cast<uint32_t>(reg), true);
    if (err) { if (outErr) *outErr = err; return false; }
    mmioWr(se, kGeniRxLen, 2u);
    mmioWr(se, kGeniMCmd0, (2u << 27) | (static_cast<uint32_t>(addr) << 9));
    err = geniWaitCmdDone(se, 0u, false);
    if (err) { if (outErr) *outErr = err; return false; }
    uint32_t cnt = mmioRd(se, kGeniRxFifoStatus) & 0x1FFFFFFu;
    if (cnt == 0u) { if (outErr) *outErr = 0xDEAD0003u; return false; }
    uint32_t w = mmioRd(se, kGeniRxFifo);
    *outVal = static_cast<uint16_t>(((w & 0xFFu) << 8) | ((w >> 8) & 0xFFu));
    if (outErr) *outErr = 0u;
    return true;
}

bool geniI2cWriteBe16(volatile uint8_t *se, uint8_t addr, uint8_t reg, uint16_t val, uint32_t *outErr) {
    mmioWr(se, kGeniMIrqClear, 0xFFFFFFFFu);
    mmioWr(se, kGeniTxLen, 3u);
    mmioWr(se, kGeniMCmd0, (1u << 27) | (static_cast<uint32_t>(addr) << 9));
    mmioWr(se, kGeniTxWatermark, 1u);
    uint32_t word = static_cast<uint32_t>(reg)
                  | (static_cast<uint32_t>((val >> 8) & 0xFFu) << 8)
                  | (static_cast<uint32_t>(val & 0xFFu) << 16);
    uint32_t err = geniWaitCmdDone(se, word, true);
    if (outErr) *outErr = err;
    return err == 0u;
}

struct AwRegPair { uint8_t reg; uint16_t val; };

/* PERIDOT_F271_AW88261_ACF: Exact N16T Xiaomi AW88261 (PID 0x2113) Music profile
 * extracted bit-for-bit from stock /odm/firmware/aw882xx_acf.bin (@0x0614 DEV0 / @0x0b40 DEV1).
 * 51 common registers (0x09..0x68) + 5 per-channel registers (0x04..0x08) = 56 registers total.
 */
static const AwRegPair kAw88261CommonRegs[] = {
    {0x09, 0x6672}, {0x0a, 0x0964}, {0x0b, 0x2590}, {0x0c, 0x1c64},
    {0x0d, 0x005b}, {0x0e, 0x4a9b}, {0x0f, 0x5064}, {0x10, 0xd008},
    {0x11, 0x1f20}, {0x12, 0x002b}, {0x13, 0x2102}, {0x14, 0xc003},
    {0x15, 0x0643}, {0x16, 0x000a}, {0x30, 0x866d}, {0x31, 0x7193},
    {0x32, 0x4306}, {0x33, 0x689b}, {0x34, 0x90dc}, {0x35, 0xd508},
    {0x36, 0xa835}, {0x37, 0xf184}, {0x38, 0x0800}, {0x3a, 0x8884},
    {0x3b, 0x0666}, {0x3c, 0x0ed2}, {0x3d, 0x0663}, {0x3e, 0x01ae},
    {0x3f, 0x0505}, {0x40, 0xffa0}, {0x51, 0x00f3}, {0x52, 0x3ee8},
    {0x53, 0x8005}, {0x54, 0x1748}, {0x55, 0x0202}, {0x56, 0x3800},
    {0x57, 0x84c9}, {0x58, 0x41d6}, {0x59, 0x0000}, {0x5a, 0x0000},
    {0x5b, 0x01c0}, {0x5c, 0x0049}, {0x60, 0x0fcd}, {0x61, 0x796c},
    {0x62, 0x4a40}, {0x63, 0x6077}, {0x64, 0x0053}, {0x65, 0x5ca1},
    {0x66, 0x40f9}, {0x67, 0x508e}, {0x68, 0x0048},
};

/* PERIDOT_F528_AW88261_RCV_ROUTE: Exact N16T Xiaomi AW88261 DEV0 (0x34) Receiver vs Music diff registers
 * extracted bit-for-bit from official OS3.0.305.0.WNPCNXM /odm/firmware/aw882xx_acf.bin (@0x06f4 vs @0x05d0).
 * None of these touch 0x62/0x64/0x65/0x66, so applyAw2113ForceSet() remains intact. */
static const AwRegPair kAw88261Dev0ReceiverDiffRegs[] = {
    {0x10, 0x4508}, {0x14, 0xe003}, {0x30, 0x460c}, {0x31, 0xc989},
    {0x32, 0x3541}, {0x33, 0x4db8}, {0x34, 0xd6f9}, {0x35, 0x7ace},
    {0x36, 0xec7c}, {0x37, 0xf18c}, {0x57, 0x8489}, {0x60, 0x205b},
    {0x61, 0x7938},
};
static const AwRegPair kAw88261Dev0MusicDiffRegs[] = {
    {0x10, 0xd008}, {0x14, 0xc003}, {0x30, 0x866d}, {0x31, 0x7193},
    {0x32, 0x4306}, {0x33, 0x689b}, {0x34, 0x90dc}, {0x35, 0xd508},
    {0x36, 0xa835}, {0x37, 0xf184}, {0x57, 0x84c9}, {0x60, 0x0fcd},
    {0x61, 0x796c},
};

static inline uint32_t wantAw88261RouteMode() {
    if ((&native_hid_prx_mode != nullptr) &&
        (__atomic_load_n(&native_hid_prx_mode, __ATOMIC_ACQUIRE) >= 2u)) {
        return 1u; /* Earpiece/Receiver call */
    }
    if (__atomic_load_n(&gWcd472.capStreamReq495, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gWcd472.capStreamActive495, __ATOMIC_ACQUIRE) != 0u) {
        return 2u; /* Speakerphone full-duplex call */
    }
    return 0u; /* Stereo Music / Media / Ringtone */
}

void applyAw88261RouteModeLocked(volatile uint8_t *se, uint32_t wantMode) {
    /* Called ONLY while amps are safely powered down & muted (PWDN=1/AMPPD=1/HMUTE=1).
     * 0=Music(0x34+0x35, GPIO98=0), 1=Receiver(0x34 RCV_MODE, 0x35 off, GPIO98=1),
     * 2=SpeakerphoneCall(0x34 off, 0x35 -14.125dB, GPIO98=0). */
    const uint32_t prevMode = __atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE);
    const bool wantRcv = (wantMode == 1u);
    const bool prevRcv = (prevMode == 1u);
    const uint32_t kGpioOutNormal = (1u << 9) | (3u << 6);
    tlmmWritePin(98u, kGpioOutNormal, true, wantRcv ? 1u : 0u);
    if ((wantRcv != prevRcv) && (gAmpPresentMask & 1u)) {
        uint32_t err = 0;
        const AwRegPair *tbl = wantRcv ? kAw88261Dev0ReceiverDiffRegs : kAw88261Dev0MusicDiffRegs;
        const uint32_t cnt = static_cast<uint32_t>(sizeof(kAw88261Dev0ReceiverDiffRegs) / sizeof(kAw88261Dev0ReceiverDiffRegs[0]));
        for (uint32_t i = 0; i < cnt; ++i) {
            (void)geniI2cWriteBe16(se, 0x34u, tbl[i].reg, tbl[i].val, &err);
        }
    }
    gAmpRouteLastPrev = prevMode;
    gAmpRouteLastCur = wantMode;
    if (wantMode < 3u) __atomic_fetch_add(&gAmpRouteCnt[wantMode], 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gAmpCurRcvMode, wantMode, __ATOMIC_RELEASE);
    applyTxMicGainForRoute(wantMode);
    if (wantMode == 2u) {
        gAecTrimCnt1e = 0u;
        gAecTrimFrames1e = 0u;
        gAecPadFrames1e = 0u;
        gAecM2StartMs1f = static_cast<uint32_t>(mach_absolute_time() / 19200ULL);
        gAecTrimFirstMs1f = 0u;
        gAecTrimLastMs1f = 0u;
        const uint32_t wd0 = __atomic_load_n(&native_audio_dsp_stats[9], __ATOMIC_RELAXED);
        gAecM2WrDone0_1f = wd0;
        gAecM2WrDone1_1f = wd0;
        __atomic_store_n(&gAec1d.resetReq, 1u, __ATOMIC_RELEASE);
    }
    IOSleep(1);
}

void geniI2cUpdateBitsBe16(volatile uint8_t *se, uint8_t addr, uint8_t reg, uint16_t mask, uint16_t val) {
    uint16_t cur = 0;
    uint32_t err = 0;
    if (!geniI2cReadBe16(se, addr, reg, &cur, &err)) return;
    uint16_t nv = static_cast<uint16_t>((cur & ~mask) | (val & mask));
    geniI2cWriteBe16(se, addr, reg, nv, &err);
}

void applyAw2113ForceSet(volatile uint8_t *se, uint8_t addr) {
    /* Exact stock aw882xx_dlkm.ko aw_pid_2113_frcset_check + aw_pid_2113_reg_force_set */
    uint16_t r79 = 0, r7d = 0;
    uint32_t err = 0;
    if (!geniI2cReadBe16(se, addr, 0x79u, &r79, &err)) return;
    if (!geniI2cReadBe16(se, addr, 0x7du, &r7d, &err)) return;
    if (((r79 & r7d) & 0x7C00u) == 0u) {
        geniI2cUpdateBitsBe16(se, addr, 0x62u, 0x1000u, 0x1000u);
        geniI2cUpdateBitsBe16(se, addr, 0x64u, 0x0007u, 0x0004u);
        geniI2cUpdateBitsBe16(se, addr, 0x65u, 0x0003u, 0x0002u);
        geniI2cUpdateBitsBe16(se, addr, 0x66u, 0xC000u, 0x8000u);
        geniI2cUpdateBitsBe16(se, addr, 0x67u, 0x0008u, 0x0000u);
        geniI2cUpdateBitsBe16(se, addr, 0x68u, 0x0380u, 0x0100u);
    }
}

uint32_t programAw88261Profile(volatile uint8_t *se, uint8_t addr, bool isRight) {
    uint32_t ok = 0, err = 0;
    /* Stock aw882xx_init PID 0x2113 pre-init reg 0x73 = 0x1d40 + 3ms settle */
    (void)geniI2cWriteBe16(se, addr, 0x73u, 0x1d40u, &err);
    IOSleep(3);
    /* Enter safe power-down + muted state while programming all 56 stock N16T Music registers */
    if (geniI2cWriteBe16(se, addr, 0x04u, 0x3343u, &err)) ++ok; /* PWDN=1 AMPPD=1 HMUTE=1 */
    if (geniI2cWriteBe16(se, addr, 0x03u, 0xFFFFu, &err)) ++ok; /* clear IRQ status (stock pre-header) */
    if (geniI2cWriteBe16(se, addr, 0x05u, isRight ? 0x0011u : 0x1011u, &err)) ++ok; /* f293 stock N16T Music -2.125 dB (aw_pid_2113: 17*0.125dB) */
    if (geniI2cWriteBe16(se, addr, 0x06u, isRight ? 0x38e8u : 0x34e8u, &err)) ++ok; /* 48 kHz TDM slot0/slot1 */
    if (geniI2cWriteBe16(se, addr, 0x07u, isRight ? 0x3111u : 0x3020u, &err)) ++ok;
    if (geniI2cWriteBe16(se, addr, 0x08u, isRight ? 0x00f7u : 0x00f6u, &err)) ++ok;
    for (uint32_t i = 0; i < (sizeof(kAw88261CommonRegs) / sizeof(kAw88261CommonRegs[0])); ++i) {
        if (geniI2cWriteBe16(se, addr, kAw88261CommonRegs[i].reg, kAw88261CommonRegs[i].val, &err)) ++ok;
    }
    applyAw2113ForceSet(se, addr);
    /* Stay in PWDN=1 AMPPD=1 HMUTE=1 (0x3343) until ADSP TDM BCLK/WS is live, matching aw882xx_device_start */
    if (geniI2cWriteBe16(se, addr, 0x04u, 0x3343u, &err)) ++ok;
    return ok;
}

void setAw88261MuteLocked(bool mute) {
    volatile uint8_t *se = gSeVirt;
    if (!se || !gAmpPresentMask) return;
    uint32_t err = 0;
    if (!mute) {
        const uint32_t wantMode = wantAw88261RouteMode();
        if (wantMode != __atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE)) {
            applyAw88261RouteModeLocked(se, wantMode);
        }
        const bool wantRcv = (wantMode == 1u);
        const bool wantSpkCall = (wantMode == 2u);
        const uint32_t activeMask = wantRcv ? (gAmpPresentMask & 1u)
                                          : ((wantSpkCall && (gAmpPresentMask & 2u)) ? (gAmpPresentMask & 2u) : gAmpPresentMask);
        if (wantRcv && (gAmpPresentMask & 2u)) {
            /* Official handset path disables bottom speaker aw_dev_1 (0x35) completely */
            geniI2cWriteBe16(se, gAmpAddr1, 0x04u, 0x3343u, &err);
            native_audio_amp_stats[9] = 0x3343u;
        }
        if (wantSpkCall && (gAmpPresentMask & 2u) && (gAmpPresentMask & 1u)) {
            /* Rev-9 speakerphone call: disable top speaker (0x34, 1cm from AMIC3 top front mic) */
            geniI2cWriteBe16(se, 0x34u, 0x04u, 0x3343u, &err);
            native_audio_amp_stats[8] = 0x3343u;
        }
        const uint16_t r04Pll  = wantRcv ? 0x2342u : 0x3342u;
        const uint16_t r04Amp  = wantRcv ? 0x2340u : 0x3340u;
        const uint16_t r04Run0 = wantRcv ? 0x2240u : 0x3240u;
        const uint16_t r05Dev0 = wantRcv ? 0x1002u : 0x1011u;
        /* Official aw882xx_device_start power-up sequence (while ADSP TDM BCLK/WS is active):
         * 1. Clear PWDN (0x3342 / 0x2342) -> wait for PLL lock (SYSST bit0 PLLS)
         * 2. Clear AMPPD (0x3340 / 0x2340) -> wait for Boost/Class-D ready (SYSST bit5 SWS)
         * 3. Clear HMUTE (0x3240 / 0x2240) -> audible output!
         * 4. Latch live SYSST (reg 0x01) of active amp(s) into upper 16 bits of native_audio_amp_stats[10..11]
         */
        if (activeMask & 1u) geniI2cWriteBe16(se, 0x34u, 0x04u, r04Pll, &err);
        if (activeMask & 2u) geniI2cWriteBe16(se, gAmpAddr1, 0x04u, 0x3342u, &err);
        uint16_t st0 = 0, st1 = 0;
        for (int tries = 0; tries < 10; ++tries) {
            IOSleep(2);
            if (activeMask & 1u) geniI2cReadBe16(se, 0x34u, 0x01u, &st0, &err);
            if (activeMask & 2u) geniI2cReadBe16(se, gAmpAddr1, 0x01u, &st1, &err);
            bool ok0 = !(activeMask & 1u) || ((st0 & 0x0001u) != 0u);
            bool ok1 = !(activeMask & 2u) || ((st1 & 0x0001u) != 0u);
            if (ok0 && ok1) break;
        }
        if (activeMask & 1u) geniI2cWriteBe16(se, 0x34u, 0x04u, r04Amp, &err);
        if (activeMask & 2u) geniI2cWriteBe16(se, gAmpAddr1, 0x04u, 0x3340u, &err);
        for (int tries = 0; tries < 5; ++tries) {
            IOSleep(2);
            if (activeMask & 1u) geniI2cReadBe16(se, 0x34u, 0x01u, &st0, &err);
            if (activeMask & 2u) geniI2cReadBe16(se, gAmpAddr1, 0x01u, &st1, &err);
            bool ok0 = !(activeMask & 1u) || ((st0 & 0x0021u) == 0x0021u);
            bool ok1 = !(activeMask & 2u) || ((st1 & 0x0021u) == 0x0021u);
            if (ok0 && ok1) break;
        }
        /* f293/f528 Rev-9: DEV0 Receiver (0x1002/0x2240), SpeakerphoneCall DEV1 -14.125dB (0x0071), Music -2.125dB (0x1011/0x0011) */
        const uint16_t curVol = wantSpkCall ? 0x0071u : 0x0011u;
        if (activeMask & 1u) {
            geniI2cWriteBe16(se, 0x34u, 0x05u, r05Dev0, &err);
            geniI2cWriteBe16(se, 0x34u, 0x04u, r04Run0, &err);
            native_audio_amp_stats[8] = r04Run0;
        }
        if (activeMask & 2u) {
            geniI2cWriteBe16(se, gAmpAddr1, 0x05u, curVol, &err);
            geniI2cWriteBe16(se, gAmpAddr1, 0x04u, 0x3240u, &err);
            native_audio_amp_stats[9] = 0x3240u;
        }
        IOSleep(2);
        if (activeMask & 1u) {
            geniI2cReadBe16(se, 0x34u, 0x01u, &st0, &err);
            native_audio_amp_stats[10] = (static_cast<uint32_t>(st0) << 16u) | (native_audio_amp_stats[10] & 0xFFFFu);
        }
        if (activeMask & 2u) {
            geniI2cReadBe16(se, gAmpAddr1, 0x01u, &st1, &err);
            native_audio_amp_stats[11] = (static_cast<uint32_t>(st1) << 16u) | (native_audio_amp_stats[11] & 0xFFFFu);
        }
        gAmpSpkGainLast = curVol;
        gAmpDev0CtlLast = (activeMask & 1u) ? r04Run0 : 0x3343u;
        if (wantSpkCall) {
            gAec1d.m2AmpVol = curVol;
            gAec1d.m2AmpDev0 = (activeMask & 1u) ? r04Run0 : 0x3343u;
        }
        gAmpUnmuted = 1u;
        native_audio_dsp_stats[12] = 1u;
        if (wantSpkCall && gPcmFifo && gFifoLock) {
            const uint32_t nowMs32 = static_cast<uint32_t>(mach_absolute_time() / 19200ULL);
            if (gAecM2StartMs1f == 0u) {
                gAecM2StartMs1f = nowMs32;
                const uint32_t wd0 = __atomic_load_n(&native_audio_dsp_stats[9], __ATOMIC_RELAXED);
                gAecM2WrDone0_1f = wd0;
                gAecM2WrDone1_1f = wd0;
            }
            IOSimpleLockLock(gFifoLock);
            uint32_t wr = __atomic_load_n(&gPcmFifoWr, __ATOMIC_ACQUIRE);
            uint32_t rd = __atomic_load_n(&gPcmFifoRd, __ATOMIC_ACQUIRE);
            const uint32_t used = wr - rd;
            const uint32_t inf = aecPopSlots1e(__atomic_load_n(&gDspInflightMask, __ATOMIC_ACQUIRE));
            const uint32_t drop = aecCalcTrimDrop1e(used, inf, kAecTotalTarget1e, kAecTotalTarget1e);
            if (drop > 0u) {
                __atomic_store_n(&gPcmFifoRd, rd + drop, __ATOMIC_RELEASE);
                gAecTrimCnt1e += 1u;
                gAecTrimFrames1e += drop;
                aecRecordTrimTime1f(nowMs32, gAecM2StartMs1f, gAecTrimFirstMs1f, gAecTrimLastMs1f);
            } else {
                const uint32_t pad = aecCalcPadNeed1e(used, inf, kAecTotalTarget1e, kPcmFifoFrames);
                for (uint32_t i = 0u; i < pad; ++i) {
                    const uint32_t idx = ((wr + i) & kPcmFifoMask) * 2u;
                    gPcmFifo[idx] = 0;
                    gPcmFifo[idx + 1u] = 0;
                }
                if (pad > 0u) {
                    __atomic_store_n(&gPcmFifoWr, wr + pad, __ATOMIC_RELEASE);
                    gAecPadFrames1e += pad;
                }
            }
            IOSimpleLockUnlock(gFifoLock);
        }
    } else {
        /* Clean pop-free shutdown: HMUTE=1 -> AMPPD=1 -> PWDN=1 (keep latched live SYSST in [10..11]) */
        const bool curRcv = (__atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE) == 1u);
        const uint16_t r04Amp0 = curRcv ? 0x2340u : 0x3340u;
        const uint16_t r04Pll0 = curRcv ? 0x2342u : 0x3342u;
        const uint16_t r04Off0 = curRcv ? 0x2343u : 0x3343u;
        if (gAmpPresentMask & 1u) geniI2cWriteBe16(se, 0x34u, 0x04u, r04Amp0, &err);
        if (gAmpPresentMask & 2u) geniI2cWriteBe16(se, gAmpAddr1, 0x04u, 0x3340u, &err);
        IOSleep(1);
        if (gAmpPresentMask & 1u) geniI2cWriteBe16(se, 0x34u, 0x04u, r04Pll0, &err);
        if (gAmpPresentMask & 2u) geniI2cWriteBe16(se, gAmpAddr1, 0x04u, 0x3342u, &err);
        if (gAmpPresentMask & 1u) {
            geniI2cWriteBe16(se, 0x34u, 0x04u, r04Off0, &err);
            native_audio_amp_stats[8] = r04Off0;
        }
        if (gAmpPresentMask & 2u) {
            geniI2cWriteBe16(se, gAmpAddr1, 0x04u, 0x3343u, &err);
            native_audio_amp_stats[9] = 0x3343u;
        }
        gAmpUnmuted = 0u;
        __atomic_store_n(&gDmaStreamPrimed, 0u, __ATOMIC_RELEASE);
        native_audio_dsp_stats[12] = 0u;
    }
}

void probeAw88261() {
    if (gAmpProbed) return;
    gAmpProbed = 1;
    native_audio_amp_stats[0] = 1u;

    IOMemoryDescriptor *gccMd = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kGccBase), kGccSize, kIODirectionInOut);
    if (!gccMd) { native_audio_amp_stats[0] = 0x81u; return; }
    IOMemoryMap *gccMm = gccMd->map(kIOMapInhibitCache);
    if (!gccMm) { gccMd->release(); native_audio_amp_stats[0] = 0x82u; return; }
    volatile uint8_t *gcc = reinterpret_cast<volatile uint8_t *>(gccMm->getVirtualAddress());
    mmioWr(gcc, kGccVoteWrap1, mmioRd(gcc, kGccVoteWrap1) | kGccWrap1Mask);
    mmioWr(gcc, kGccSe3CfgRcg, 0u);
    mmioWr(gcc, kGccSe3CmdRcg, mmioRd(gcc, kGccSe3CmdRcg) | 1u);
    for (int i = 0; i < 2000 && (mmioRd(gcc, kGccSe3CmdRcg) & 1u); ++i) IODelay(2);
    for (int i = 0; i < 2000 && (mmioRd(gcc, kGccSe3Halt) & (1u << 31)); ++i) IODelay(2);
    gccMm->release();
    gccMd->release();
    native_audio_hw_stats[10] = static_cast<int32_t>(readPhysU32(kGccBase + 0x52010ULL));
    native_audio_amp_stats[0] = 2u;

    /* QUP1 SE3 I2C SDA=GPIO44, SCL=GPIO45 (func 1) */
    tlmmWritePin(44u, (1u << 2) | 3u, false, 0u);
    tlmmWritePin(45u, (1u << 2) | 3u, false, 0u);

    /* AW88261 resets: GPIO 76 (normal TLMM) and GPIO 152 (SM8635 eGPIO: MUST set EGPIO_ENABLE BIT(12)!) */
    const uint32_t kGpioOutNormal = (1u << 9) | (3u << 6);
    const uint32_t kGpioOutEgpu   = (1u << 12) | (1u << 9) | (3u << 6);
    tlmmWritePin(76u,  kGpioOutNormal, true, 0u);
    tlmmWritePin(152u, kGpioOutEgpu,   true, 0u);
    IOSleep(2);
    tlmmWritePin(76u,  kGpioOutNormal, true, 1u);
    tlmmWritePin(152u, kGpioOutEgpu,   true, 1u);
    /* spksw-gpio = GPIO 98 (0x62): 0 = Speaker mode, 1 = Receiver mode (stock mixer_paths_overlay_static.xml) */
    tlmmWritePin(98u,  kGpioOutNormal, true, 0u);
    IOSleep(5);
    native_audio_amp_stats[0] = 3u;

    gSeMd = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kQup1Se3Base), kQup1Se3Size, kIODirectionInOut);
    if (!gSeMd) { native_audio_amp_stats[0] = 0x83u; return; }
    gSeMm = gSeMd->map(kIOMapInhibitCache);
    if (!gSeMm) { gSeMd->release(); gSeMd = nullptr; native_audio_amp_stats[0] = 0x84u; return; }
    volatile uint8_t *se = reinterpret_cast<volatile uint8_t *>(gSeMm->getVirtualAddress());
    gSeVirt = se;

    uint32_t fw = mmioRd(se, kGeniFwRev);
    uint32_t proto = (fw >> 8) & 0xFFu;
    uint32_t clkCfg = mmioRd(se, kGeniClkCfg);
    uint32_t sclCnt = mmioRd(se, kGeniSclCounters);
    native_audio_amp_stats[1] = fw;
    if (proto != 3u || (mmioRd(se, kGeniIfDisable) & 1u)) {
        native_audio_amp_stats[2] = clkCfg;
        native_audio_amp_stats[3] = sclCnt;
        native_audio_amp_stats[0] = 0x85u;
        return;
    }

    if (!(clkCfg & 1u) || sclCnt == 0u) {
        mmioWr(se, kGeniClkCfg, (1u << 4) | 1u);
        mmioWr(se, kGeniSclCounters, (78u << 20) | (102u << 10) | 192u);
    }
    native_audio_amp_stats[2] = mmioRd(se, kGeniClkCfg);
    native_audio_amp_stats[3] = mmioRd(se, kGeniSclCounters);

    mmioWr(se, kGeniDmaMode, 0u);
    mmioWr(se, kGeniTxPack0, 0x0007F8FEu);
    mmioWr(se, kGeniTxPack1, 0x000FFEFEu);
    mmioWr(se, kGeniRxPack0, 0x0007F8FEu);
    mmioWr(se, kGeniRxPack1, 0x000FFEFEu);
    mmioWr(se, kGeniByteGran, 0u);
    mmioWr(se, kGeniTxWatermark, 0u);
    mmioWr(se, kGeniMIrqClear, 0xFFFFFFFFu);
    mmioWr(se, kGeniMIrqEn, kGeniMIrqCmdDone | kGeniMIrqErrors | kGeniMIrqTxWm | (1u << 4) | (1u << 5));
    mmioWr(se, kGeniSeIrqEn, mmioRd(se, kGeniSeIrqEn) | (1u << 2));
    native_audio_amp_stats[0] = 4u;

    uint16_t id0 = 0, id1 = 0, i2s0 = 0, i2s1 = 0, c0 = 0, c1 = 0;
    uint32_t e0 = 0, e1 = 0, wr0 = 0, wr1 = 0, scanMask = 0;
    uint8_t addr1 = 0x35u;
    if (geniI2cReadBe16(se, 0x34u, 0x00u, &id0, &e0)) {
        scanMask |= (1u << 4);
        if (id0 == 0x2113u || id0 == 0x2013u) {
            wr0 = programAw88261Profile(se, 0x34u, false);
            gAmpPresentMask |= 1u;
        }
        geniI2cReadBe16(se, 0x34u, 0x06u, &i2s0, nullptr);
        geniI2cReadBe16(se, 0x34u, 0x04u, &c0,   nullptr);
    }
    if (geniI2cReadBe16(se, 0x35u, 0x00u, &id1, &e1)) {
        scanMask |= (1u << 5);
        if (id1 == 0x2113u || id1 == 0x2013u) {
            wr1 = programAw88261Profile(se, 0x35u, true);
            gAmpPresentMask |= 2u;
        }
        geniI2cReadBe16(se, 0x35u, 0x06u, &i2s1, nullptr);
        geniI2cReadBe16(se, 0x35u, 0x04u, &c1,   nullptr);
    }
    uint32_t g152in = readPhysU32(kTlmmBase + 152ULL * 0x1000ULL + 4ULL) & 0xFu;
    gAmpAddr1 = addr1;
    native_audio_amp_stats[4]  = id0;
    native_audio_amp_stats[5]  = id1;
    native_audio_amp_stats[6]  = i2s0;
    native_audio_amp_stats[7]  = i2s1;
    native_audio_amp_stats[8]  = c0;
    native_audio_amp_stats[9]  = c1;
    native_audio_amp_stats[10] = e0;
    native_audio_amp_stats[11] = e1;
    native_audio_amp_stats[12] = (wr0 & 0xFFu) | ((wr1 & 0xFFu) << 8) | ((static_cast<uint32_t>(addr1) & 0xFFu) << 16);
    native_audio_amp_stats[13] = (scanMask & 0xFFFFu) | (g152in << 16);
    native_audio_amp_stats[0]  = 5u;

    IOLog("PeridotAudioReach: AW88261 fw=0x%x id=0x%04x/0x%04x i2s=0x%04x/0x%04x ctl=0x%04x/0x%04x wr=%u/%u g152=%u err=0x%x/0x%x\n",
          fw, id0, id1, i2s0, i2s1, c0, c1, wr0, wr1, g152in, e0, e1);
}

/* ==================== AudioReach PRM + Graph + TDM Playback Engine ==================== */
bool sendPrmCoreReq(uint32_t hwCoreId, uint32_t token) {
    PrmCoreReqPkt pkt;
    bzero(&pkt, sizeof(pkt));
    pkt.hdr.version_size         = 0x00003c60u;
    pkt.hdr.domain               = 0x00000302u;
    pkt.hdr.src_port             = kGprSrcPrm;
    pkt.hdr.dst_port             = kGprDstPrm;
    pkt.hdr.token                = token;
    pkt.hdr.opcode               = kOpPrmReqHwRsc;
    pkt.cmd.payload_size         = 0x00000014u;
    pkt.param.module_instance_id = kGprDstPrm;
    pkt.param.param_id           = kParamIdRscLpass;
    pkt.param.param_size         = 4u;
    pkt.hw_core_id               = hwCoreId;
    if (peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}

void configureLpiTdm1Pins() {
    if (__atomic_load_n(&gLpiPinsDone, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&gLpiPinsDone, 1u, __ATOMIC_RELEASE);
    /* Stock Peridot DTBO lpi_tdm1_{sck,ws,sd0,sd1}_active: LPI GPIO 6/7/8/9, func=2, drive=8mA (3<<6), output-high (1<<9) */
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kLpiTlmmBase), kLpiTlmmSize, kIODirectionInOut);
    if (!md) return;
    IOMemoryMap *mm = md->map(kIOMapInhibitCache);
    if (!mm) { md->release(); return; }
    volatile uint8_t *lpi = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
    constexpr uint32_t kLpiTdmActiveCtl = (1u << 9) | (3u << 6) | (2u << 2); /* 0x2c8 */
    uint32_t packed = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
        uint32_t gpio = 6u + i;
        uint32_t off = gpio * 0x1000u;
        uint32_t ctl = (i == 3u) ? (kLpiTdmActiveCtl | 1u) : kLpiTdmActiveCtl; /* gpio9 sd1 = pull-down per stock DTBO */
        mmioWr(lpi, off, ctl);
        mmioWr(lpi, off + 4u, 2u); /* output high */
        uint32_t rb = mmioRd(lpi, off);
        packed |= ((rb & 0xFFu) << (i * 8u));
    }
    native_audio_hw_stats[11] = static_cast<int32_t>(packed);
    mm->release();
    md->release();
}

bool sendApmGraphOpen1() {
    /* Stock Peridot ACDB STREAM subgraph 0xb0000001 / container 0xe0000001 (pos=1): WR_SH_MEM_EP -> PCM_CONVERTER */
    uint32_t w[128];
    bzero(w, sizeof(w));
    uint32_t n = 10u;

    auto push = [&](uint32_t v) { w[n++] = v; };
    auto pushParamHdr = [&](uint32_t miid, uint32_t pid, uint32_t sz) {
        w[n++] = miid; w[n++] = pid; w[n++] = sz; w[n++] = 0u;
    };
    auto pad8 = [&]() { if (n & 1u) w[n++] = 0u; };

    /* 1. SUB_GRAPH_CONFIG (48B): SG1 STREAM */
    pushParamHdr(kGprDstApm, 0x08001001u, 48u);
    push(1u); push(kSgIdStream); push(3u);
    push(0x0800100eu); push(4u); push(2u);          /* perf_mode = LOW_POWER */
    push(0x0800100fu); push(4u); push(2u);          /* direction = RX */
    push(0x08001010u); push(4u); push(1u);          /* scenario = AUDIO_PLAYBACK */
    pad8();

    /* 2. CONTAINER_CONFIG (100B, exact stock ACDB STREAM container 0xe0000001 pos=1) */
    pushParamHdr(kGprDstApm, 0x08001000u, 100u);
    push(1u); push(kContIdStream); push(7u);
    push(0x08001011u); push(8u); push(1u); push(0x0b001001u); /* cap = PP */
    push(0x08001012u); push(4u); push(1u);                    /* pos = STREAM */
    push(0x08001013u); push(4u); push(0x1000u);               /* stack = 4096 */
    push(0x08001014u); push(4u); push(2u);                    /* domain = ADSP */
    push(0x08001174u); push(4u); push(1u);                    /* frame_size_mode = 1 */
    push(0x080010cbu); push(4u); push(0xFFFFFFFFu);           /* heap = default */
    push(0x0800124du); push(4u); push(1u);                    /* voting = 1 */
    pad8();

    /* 3. MODULE_LIST (32B: 2 stream modules) */
    pushParamHdr(kGprDstApm, 0x08001002u, 32u);
    push(1u); push(kSgIdStream); push(kContIdStream); push(2u);
    push(kMidWrShmEp); push(kIidWrShmEp);
    push(kMidPcmConv); push(kIidPcmConv);
    pad8();

    /* 4. MODULE_PROP (52B: 2 modules) */
    pushParamHdr(kGprDstApm, 0x08001003u, 52u);
    push(2u);
    push(kIidWrShmEp); push(1u); push(0x08001015u); push(8u); push(0u); push(1u);
    push(kIidPcmConv); push(1u); push(0x08001015u); push(8u); push(1u); push(1u);
    pad8();

    /* 5. MODULE_CONN (20B: WR_SH_MEM_EP:1 -> PCM_CONVERTER:2) */
    pushParamHdr(kGprDstApm, 0x08001004u, 20u);
    push(1u);
    push(kIidWrShmEp); push(1u); push(kIidPcmConv); push(2u);
    pad8();

    uint32_t totalBytes = n * 4u; /* 96 * 4 = 384 bytes <= 512 */
    w[0] = gprVerSize(totalBytes);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = kTokGraphOpen1;
    w[5] = kOpApmGraphOpen;
    w[6] = 0u; w[7] = 0u; w[8] = 0u; w[9] = totalBytes - 40u;

    if (peridot_adsp_send(gGprCh, w, totalBytes) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&gDspWaitTok, kTokGraphOpen1, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

bool sendApmGraphOpen2() {
    /* Stock Peridot ACDB DEVICE subgraph 0xb0000002 / container 0xe0000002 (pos=4): TDM_SINK + inter-SG link */
    uint32_t w[128];
    bzero(w, sizeof(w));
    uint32_t n = 10u;

    auto push = [&](uint32_t v) { w[n++] = v; };
    auto pushParamHdr = [&](uint32_t miid, uint32_t pid, uint32_t sz) {
        w[n++] = miid; w[n++] = pid; w[n++] = sz; w[n++] = 0u;
    };
    auto pad8 = [&]() { if (n & 1u) w[n++] = 0u; };

    /* 1. SUB_GRAPH_CONFIG (48B): SG2 DEVICE */
    pushParamHdr(kGprDstApm, 0x08001001u, 48u);
    push(1u); push(kSgIdDevice); push(3u);
    push(0x0800100eu); push(4u); push(2u);          /* perf_mode = LOW_POWER */
    push(0x0800100fu); push(4u); push(2u);          /* direction = RX */
    push(0x08001010u); push(4u); push(0xFFFFFFFFu); /* scenario = default (device) */
    pad8();

    /* 2. CONTAINER_CONFIG (100B, exact stock ACDB DEVICE container 0xe0000002 pos=4) */
    pushParamHdr(kGprDstApm, 0x08001000u, 100u);
    push(1u); push(kContIdDevice); push(7u);
    push(0x08001011u); push(8u); push(1u); push(0x0b001001u); /* cap = PP */
    push(0x08001012u); push(4u); push(4u);                    /* pos = DEVICE */
    push(0x08001013u); push(4u); push(0x1000u);               /* stack = 4096 */
    push(0x08001014u); push(4u); push(2u);                    /* domain = ADSP */
    push(0x08001174u); push(4u); push(1u);                    /* frame_size_mode = 1 */
    push(0x080010cbu); push(4u); push(0xFFFFFFFFu);           /* heap = default */
    push(0x0800124du); push(4u); push(1u);                    /* voting = 1 */
    pad8();

    /* 3. MODULE_LIST (24B: 1 device endpoint module) */
    pushParamHdr(kGprDstApm, 0x08001002u, 24u);
    push(1u); push(kSgIdDevice); push(kContIdDevice); push(1u);
    push(kMidTdmSink); push(kIidTdmSink);
    pad8();

    /* 4. MODULE_PROP (28B: 1 module) */
    pushParamHdr(kGprDstApm, 0x08001003u, 28u);
    push(1u);
    push(kIidTdmSink); push(1u); push(0x08001015u); push(8u); push(1u); push(0u);
    pad8();

    /* 5. MODULE_CONN (20B: inter-SG PCM_CONVERTER:1 -> TDM_SINK:2) */
    pushParamHdr(kGprDstApm, 0x08001004u, 20u);
    push(1u);
    push(kIidPcmConv); push(1u); push(kIidTdmSink); push(2u);
    pad8();

    uint32_t totalBytes = n * 4u; /* 88 * 4 = 352 bytes <= 512 */
    w[0] = gprVerSize(totalBytes);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = kTokGraphOpen2;
    w[5] = kOpApmGraphOpen;
    w[6] = 0u; w[7] = 0u; w[8] = 0u; w[9] = totalBytes - 40u;

    if (peridot_adsp_send(gGprCh, w, totalBytes) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&gDspWaitTok, kTokGraphOpen2, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

bool sendApmSetTdmCfgStep() {
    uint32_t step = __atomic_load_n(&gCfgStep, __ATOMIC_ACQUIRE);
    if (step >= kNumCfgSteps) return false;

    uint32_t w[32];
    bzero(w, sizeof(w));
    uint32_t n = 10u;
    auto push = [&](uint32_t v) { w[n++] = v; };
    auto pushParamHdr = [&](uint32_t miid, uint32_t pid, uint32_t sz) {
        w[n++] = miid;
        w[n++] = pid;
        w[n++] = sz;
        w[n++] = 0u;
    };
    auto pad8 = [&]() { if (n & 1u) w[n++] = 0u; };

    /* Exact stock Peridot Fluence_acdb_cal.acdb CDDE order (0x4b37 / 0x4729):
     * 0x08001017 (HW_EP_MF_CFG) -> 0x08001018 (FRAME_SIZE_FACTOR) -> 0x0800101b (TDM_INTF_CFG) -> 0x0800106a -> 0x08001008 */
    uint32_t gm = __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) % 7u;
    if (step == 0u) {
        /* PARAM_ID_HW_EP_MF_CFG (0x08001017, 12B, POOL+0x15fb28) */
        uint32_t bw = (gm == 2u || gm == 6u) ? 16u : ((gm == 3u) ? 24u : 32u);
        pushParamHdr(kIidTdmSink, 0x08001017u, 12u);
        push(48000u);
        push((2u << 16u) | bw); /* bit_width=bw, num_channels=2 */
        push(1u);               /* data_format = FIXED_POINT */
        pad8();
    } else if (step == 1u) {
        /* PARAM_ID_HW_EP_FRAME_SIZE_FACTOR (0x08001018, 4B) */
        pushParamHdr(kIidTdmSink, 0x08001018u, 4u);
        push(1u);
        pad8();
    } else if (step == 2u) {
        /* PARAM_ID_TDM_INTF_CFG (0x0800101b, 28B): try stock POOL+0x17f634 first, then LPAIF_VA intf fallbacks */
        struct TdmCand { uint32_t w[7]; };
        static const TdmCand kCands[kNumTdmCands] = {
            {{ 3u, 0u, 0x00010001u, 3u, 0x00200004u, 0u, 1u }}, /* 0: LPAIF_VA intf=0 (PRI) with va_core_clk 0x307 + 0x0800113c */
            {{ 0u, 1u, 0x00010001u, 3u, 0x00200004u, 1u, 1u }}, /* 1: PROVEN stg=8 on f269 (stock ACDB POOL+0x5fd30, lpaif=0 intf=1, dly=1, inv=1) */
            {{ 0u, 1u, 0x00010001u, 3u, 0x00200004u, 0u, 1u }}, /* 2: lpaif=0 intf=1 dly=0 inv=1 */
            {{ 3u, 0u, 0x00010001u, 3u, 0x00200004u, 0u, 0u }}, /* 3: LPAIF_VA intf=0 inv=0 */
            {{ 0u, 0u, 0x00010001u, 3u, 0x00200004u, 0u, 1u }}, /* 4: lpaif=0 intf=0 */
            {{ 1u, 0u, 0x00010001u, 3u, 0x00200004u, 0u, 1u }}, /* 5: lpaif=1 intf=0 */
            {{ 2u, 0u, 0x00010001u, 3u, 0x00200004u, 0u, 1u }}, /* 6: LPAIF_WSA intf=0 */
            {{ 3u, 2u, 0x00010001u, 3u, 0x00200004u, 0u, 1u }}, /* 7: stock ACDB POOL+0x17f634 */
        };
        uint32_t ci = __atomic_load_n(&gTdmCandIdx, __ATOMIC_ACQUIRE);
        if (ci >= kNumTdmCands) ci = 0u;
        uint32_t tw[7];
        for (uint32_t j = 0; j < 7u; ++j) tw[j] = kCands[ci].w[j];
        if (ci == 0u) {
            /* 8 valid non-zero TDM sync/delay profiles (sm=0 removed after f282 proved PLL loss):
             * 0: sm=1, w5=1, w6=0  (proven cleaner + loud vocals on f281)
             * 1: sm=1, w5=0, w6=2  (2 BCLK delay)
             * 2: sm=2 (LONG), w5=0, w6=0
             * 3: sm=2 (LONG), w5=0, w6=1
             * 4: sm=2 (LONG), w5=0, w6=2
             * 5: sm=3 (SLOT), w5=0, w6=0
             * 6: sm=3 (SLOT), w5=0, w6=1
             * 7: sm=1, w5=0, w6=0x10000
             */
            /* f291: restore exact stock Peridot ACDB 1-BCLK delay (w5=0, w6=1) so MSB aligns bit-exact with AW88261! */
            static const uint32_t kTdmModes[8][3] = {
                { 0x00010001u, 0u, 1u }, /* 0: STOCK Peridot ACDB (sm=1, inv=0, dly=1 BCLK) */
                { 0x00010001u, 1u, 1u }, /* 1: sm=1, inv=1, dly=1 BCLK */
                { 0x00010001u, 0u, 0u }, /* 2: sm=1, inv=0, dly=0 BCLK */
                { 0x00010001u, 1u, 0u }, /* 3: sm=1, inv=1, dly=0 BCLK (old f281-f290) */
                { 0x00010001u, 0u, 2u }, /* 4: sm=1, inv=0, dly=2 BCLK */
                { 0x00010003u, 0u, 1u }, /* 5: sm=3 (SLOT), inv=0, dly=1 */
                { 0x00010003u, 0u, 0u }, /* 6: sm=3 (SLOT), inv=0, dly=0 */
                { 0x00010001u, 0u, 0x00010000u },
            };
            uint32_t tm = __atomic_load_n(&gTdmMode, __ATOMIC_ACQUIRE) % 8u;
            tw[2] = kTdmModes[tm][0];
            tw[5] = kTdmModes[tm][1];
            tw[6] = kTdmModes[tm][2];
            if (gm == 4u || gm == 5u) tw[4] = 0x00200002u; /* 2 slots x 32-bit (3.072 MHz = 64fs) */
            else if (gm == 6u)        tw[4] = 0x00100004u; /* 4 slots x 16-bit (3.072 MHz = 64fs) */
            uint32_t pcmM = __atomic_load_n(&gPcmConvMode, __ATOMIC_ACQUIRE) & 7u;
            if (pcmM == 3u || pcmM == 5u) tw[3] = 1u;      /* slot 0 only */
            else if (pcmM == 4u)          tw[3] = 2u;      /* slot 1 only */
        }
        pushParamHdr(kIidTdmSink, 0x0800101bu, 28u);
        for (uint32_t j = 0; j < 7u; ++j) push(tw[j]);
        pad8();
    } else if (step == 3u) {
        /* PARAM_ID_HW_EP_POWER_MODE_CFG (0x0800106a, 4B) */
        pushParamHdr(kIidTdmSink, 0x0800106au, 4u);
        push(2u);
        pad8();
    } else if (step == 4u) {
        /* PARAM_ID_PCM_OUTPUT_FORMAT_CFG (0x08001008, 30B) on PCM_CONVERTER:
         * f287: default interleaved=3 (PCM_DEINTERLEAVED_UNPACKED) for SPF internal PCM_CONVERTER->TDM_SINK! */
        uint32_t pcmM = __atomic_load_n(&gPcmConvMode, __ATOMIC_ACQUIRE) & 7u;
        if (pcmM == 7u) {
            /* Skip 0x08001008: repeat harmless FRAME_SIZE_FACTOR=1 so state machine stays at 6 steps */
            pushParamHdr(kIidTdmSink, 0x08001018u, 4u);
            push(1u);
            pad8();
        } else {
            uint32_t bw  = (gm == 2u || gm == 6u) ? 16u : ((gm == 3u) ? 24u : 32u);
            uint32_t bps = (gm == 2u || gm == 6u) ? 16u : 32u;
            uint32_t qf  = (gm == 2u || gm == 6u) ? 15u : ((gm == 3u) ? 23u : 31u);
            uint32_t align = (pcmM == 6u) ? 2u : 1u; /* 1=LSB_ALIGNED, 2=MSB_ALIGNED */
            uint32_t intl  = (pcmM == 1u) ? 2u : ((pcmM == 2u || pcmM == 5u) ? 1u : 3u);
            pushParamHdr(kIidPcmConv, 0x08001008u, 30u);
            push(1u);          /* DATA_FORMAT_FIXED_POINT */
            push(0x09001000u); /* MEDIA_FMT_ID_PCM */
            push(18u);         /* payload_size */
            push((align << 16u) | bw); /* bit_width, alignment */
            push((qf << 16u) | bps);   /* bits_per_sample, q_factor */
            push((intl << 16u) | 1u);  /* endianness=1 (LE), interleaved=3/2/1 */
            push(0x00020000u);         /* reserved=0, num_channels=2 */
            push(0x00000201u);         /* ch_map = [L=1, R=2] */
            pad8();
        }
    } else {
        /* PARAM_ID_HW_EP_INTF_CFG (0x0800113c, 16B, stock ACDB 0x4b37/0x4433) on TDM_SINK (optional) */
        pushParamHdr(kIidTdmSink, 0x0800113cu, 16u);
        push(0u);
        push(0u);
        push(4u);
        push(0u);
        pad8();
    }

    uint32_t tok = kTokCfgBase + step;
    uint32_t totalBytes = n * 4u;
    w[0] = gprVerSize(totalBytes);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = tok;
    w[5] = kOpApmSetCfg;
    w[6] = 0u; w[7] = 0u; w[8] = 0u; w[9] = totalBytes - 40u;

    if (peridot_adsp_send(gGprCh, w, totalBytes) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&gDspWaitTok, tok, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

/* PERIDOT_F270_AUDIO_ION_SMMU:
 * Stock peridot-hos3-stock.dts qcom,msm-audio-ion:
 *   iommus = <&apps_smmu 0x1001 0x80>, <&apps_smmu 0x1061 0x00>;
 *   lpass_qtb@7b3000: qcom,stream-id-range = <0x1000 0x400>, qcom,iova-width = <0x20>
 * Without AArch64 Stage-1 bypass SMRs in apps-smmu@15000000, the first ADSP DMA read to
 * 0xAF400000 (SID=0x1001 via addr_msw=1) hits an Unidentified Stream Fault -> ADSP crash -> reboot!
 */
static void cleanInvalDmaRange(const void *start, size_t length);

static bool allocPtPage(IOBufferMemoryDescriptor *&outMd, uint64_t &outPa, uint64_t *&outVa) {
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        16384u, 0x0000000FFFFFC000ULL);
    if (!d) return false;
    if (d->prepare() != kIOReturnSuccess) { d->release(); return false; }
    uint64_t pa = static_cast<uint64_t>(d->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone));
    void *va = d->getBytesNoCopy();
    if (!pa || !va) { d->complete(); d->release(); return false; }
    bzero(va, 16384u);
    outMd = d;
    outPa = pa;
    outVa = reinterpret_cast<uint64_t *>(va);
    return true;
}

static void setupAudioIonSmmuLocked(uint64_t targetPa) {
    if (__atomic_load_n(&gAudioSmmuDone, __ATOMIC_ACQUIRE)) return;
    if (!targetPa) return;

    uint64_t l1Pa = 0, l2Pa = 0, l3Pa = 0;
    uint64_t *l1 = nullptr, *l2 = nullptr, *l3 = nullptr;
    if (!allocPtPage(gSmmuL1Md, l1Pa, l1) ||
        !allocPtPage(gSmmuL2Md, l2Pa, l2) ||
        !allocPtPage(gSmmuL3Md, l3Pa, l3)) {
        __atomic_store_n(&gAudioSmmuPacked, 0xAu << 20u, __ATOMIC_RELEASE);
        updatePrmPacked();
        return;
    }
    constexpr uint64_t kPtMask  = 0x0000FFFFFFFFF000ULL;
    constexpr uint64_t kPtTbl   = 0x0000000000000003ULL;
    constexpr uint64_t kPtPage  = 0x0000000000000743ULL; /* Valid+Page | Attr0(NC via MAIR0=0x44) | AP=01 | SH=IS | AF=1 */
    /* Map BOTH 0x0_AF400000 (msw=0) and 0x1_AF400000 (msw=1) -> targetPa (64 KiB = 16 x 4 KiB pages) */
    l1[2]     = (l2Pa & kPtMask) | kPtTbl;
    l1[6]     = (l2Pa & kPtMask) | kPtTbl;
    l2[0x17A] = (l3Pa & kPtMask) | kPtTbl;
    for (uint32_t i = 0; i < (kDmaTotalBytes / 4096u); ++i) {
        l3[i] = ((targetPa + static_cast<uint64_t>(i) * 4096ULL) & kPtMask) | kPtPage;
    }
    cleanInvalDmaRange(l3, 16384u);
    cleanInvalDmaRange(l2, 16384u);
    cleanInvalDmaRange(l1, 16384u);

    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kAppsSmmuBase), kAppsSmmuSize, kIODirectionInOut);
    if (!md) { __atomic_store_n(&gAudioSmmuPacked, 9u << 20u, __ATOMIC_RELEASE); updatePrmPacked(); return; }
    IOMemoryMap *mm = md->map(kIOMapInhibitCache);
    if (!mm) { md->release(); __atomic_store_n(&gAudioSmmuPacked, 8u << 20u, __ATOMIC_RELEASE); updatePrmPacked(); return; }
    volatile uint8_t *smmu = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());

    uint32_t idr0 = mmioRd(smmu, 0x20u);
    uint32_t idr1 = mmioRd(smmu, 0x24u);
    uint32_t idr2 = mmioRd(smmu, 0x28u);
    uint32_t count = idr0 & 0xFFu;
    uint32_t banks = idr1 & 0xFFu;
    uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t oas = (idr2 >> 4) & 0x7u;
    if (count > 128u) count = 128u;
    if (!count || banks < 6u || banks > 128u || pages > 128u) {
        mm->release(); md->release();
        __atomic_store_n(&gAudioSmmuPacked, 7u << 20u, __ATOMIC_RELEASE);
        updatePrmPacked();
        return;
    }

    uint32_t chosenBank = 0xFFFFFFFFu;
    for (int b = static_cast<int>(banks) - 2; b >= 4; --b) {
        bool inUse = false;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t smr = mmioRd(smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) continue;
            uint32_t s2cr = mmioRd(smmu, 0xC00u + 4u * i);
            if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xFFu) == static_cast<uint32_t>(b)) {
                inUse = true;
                break;
            }
        }
        if (inUse) continue;
        uint32_t sctlr = mmioRd(smmu, (pages + static_cast<uint32_t>(b)) * 4096u);
        if (sctlr & 1u) continue;
        chosenBank = static_cast<uint32_t>(b);
        break;
    }
    if (chosenBank == 0xFFFFFFFFu) {
        mm->release(); md->release();
        __atomic_store_n(&gAudioSmmuPacked, 5u << 20u, __ATOMIC_RELEASE);
        updatePrmPacked();
        return;
    }

    /* Program 3-level Stage-1 context bank (exact proven PeridotFastrpc recipe, Attr0=Normal NC) */
    uint32_t cb = (pages + chosenBank) * 4096u;
    mmioWr(smmu, cb + 0x00u, 0u);
    mmioWr(smmu, 0x1800u + 4u * chosenBank, 1u);          /* CBA2R: VA64=1 */
    mmioWr(smmu, 0x1000u + 4u * chosenBank, 0x0001F300u); /* CBAR: S1_TRANS_S2_BYPASS | MEMATTR=0xf | BPSHCFG=3 */
    mmioWr(smmu, cb + 0x10u, oas | (1u << 4) | (7u << 15));
    mmioWr(smmu, cb + 0x30u, (2u << 30) | 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
    uint64_t ttbr0 = (static_cast<uint64_t>(chosenBank & 0xFFFFu) << 48) | (l1Pa & kPtMask);
    mmioWr(smmu, cb + 0x20u, static_cast<uint32_t>(ttbr0));
    mmioWr(smmu, cb + 0x24u, static_cast<uint32_t>(ttbr0 >> 32));
    mmioWr(smmu, cb + 0x28u, 0u);
    mmioWr(smmu, cb + 0x2Cu, 0u);
    mmioWr(smmu, cb + 0x38u, 0x00000044u);                /* MAIR0: Attr0=Normal Non-Cacheable (matches WC gDmaVirt) */
    mmioWr(smmu, cb + 0x3Cu, 0u);
    mmioWr(smmu, cb + 0x58u, 0xFFFFFFFFu);                /* clear FSR */
    mmioWr(smmu, cb + 0x610u, chosenBank & 0xFFFFu);      /* TLBIASID */
    mmioWr(smmu, cb + 0x7F0u, 0xFFFFFFFFu);               /* TLBSYNC */
    for (int i = 0; i < 1000 && (mmioRd(smmu, cb + 0x7F4u) & 1u); ++i) IODelay(1);
    mmioWr(smmu, cb + 0x00u, 0x1107u);                    /* SCTLR: ASIDPNE | HUPCF | AFE | TRE | M */
    __asm__ volatile("dsb sy" ::: "memory");

    struct SidSpec { uint16_t sid; uint16_t mask; };
    static const SidSpec kAudioSids[2] = {
        { 0x1001u, 0x0080u }, /* audio-ion primary (+0x1081) */
        { 0x1061u, 0x0000u }, /* audio-ion secondary */
    };

    uint32_t installed = 0u;
    uint32_t firstSlot = 0xFFu;
    for (uint32_t s = 0; s < 2u; ++s) {
        uint16_t sid = kAudioSids[s].sid;
        uint16_t smask = kAudioSids[s].mask;
        bool alreadyCovered = false;
        uint32_t freeSlot = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t smr = mmioRd(smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == 0xFFFFFFFFu) freeSlot = i;
                continue;
            }
            uint32_t emask = (smr >> 16) & 0x7FFFu;
            if ((((smr ^ sid) & 0xFFFFu) & ~(emask | smask)) == 0u) {
                alreadyCovered = true;
                if (firstSlot == 0xFFu) firstSlot = i;
                break;
            }
        }
        if (alreadyCovered) {
            installed |= (1u << s);
            continue;
        }
        if (freeSlot == 0xFFFFFFFFu) continue;
        mmioWr(smmu, 0xC00u + 4u * freeSlot, chosenBank);
        mmioWr(smmu, 0x800u + 4u * freeSlot, 0x80000000u | (static_cast<uint32_t>(smask) << 16u) | sid);
        if (firstSlot == 0xFFu) firstSlot = freeSlot;
        installed |= (1u << s);
    }
    __asm__ volatile("dsb sy; isb" ::: "memory");

    uint32_t rCtl = mmioRd(smmu, cb + 0x00u);
    mm->release();
    md->release();

    __atomic_store_n(&gAudioSmmuDone, 1u, __ATOMIC_RELEASE);
    uint32_t state = (installed == 3u && (rCtl & 1u)) ? 3u : (installed ? 1u : 4u);
    uint32_t packed = ((state & 0xFu) << 20u) | ((chosenBank & 0xFFu) << 12u) | ((firstSlot & 0xFFu) << 4u);
    __atomic_store_n(&gAudioSmmuPacked, packed, __ATOMIC_RELEASE);
    updatePrmPacked();
    printf("[aud-smmu] S1 bank=%u slot=%u ctl=0x%x iova=0x%llx->pa=0x%llx (state=%u)\n",
           chosenBank, firstSlot, rCtl, (unsigned long long)kAudioIovaBase, (unsigned long long)targetPa, state);
}

/* Serialize all apps_smmu SMR/CB programming through the shared PeridotQcomBus lock. */
static void setupAudioIonSmmu(uint64_t targetPa) {
    peridot_qcom_smmu_lock();
    setupAudioIonSmmuLocked(targetPa);
    peridot_qcom_smmu_unlock();
}

static void cleanInvalDmaRange(const void *start, size_t length) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool sendApmShmMap() {
    if (!gDmaVirt) {
        /* Allocate a real XNU-owned physically contiguous 64 KiB DMA buffer below 4 GiB
         * (16 KiB aligned) instead of touching an unreserved hard-coded physical address.
         * Zero and clean/invalidate the default Write-Back kernel alias before creating
         * the non-cached Write-Combine mapping used for non-coherent ADSP DMA. */
        IOBufferMemoryDescriptor *bd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kDmaTotalBytes,
            0x0000000FFFFFC000ULL);
        if (!bd) { native_audio_dsp_stats[3] = 0xEE01u; return false; }
        if (bd->prepare() != kIOReturnSuccess) { native_audio_dsp_stats[3] = 0xEE02u; bd->release(); return false; }
        const uint64_t pa = static_cast<uint64_t>(bd->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone));
        if (!pa || pa < 0x1000ULL || pa >= 0x1000000000ULL) {
            native_audio_dsp_stats[3] = 0xEE03u;
            bd->complete();
            bd->release();
            return false;
        }
        void *wbVirt = bd->getBytesNoCopy();
        if (wbVirt) {
            bzero(wbVirt, kDmaTotalBytes);
            cleanInvalDmaRange(wbVirt, kDmaTotalBytes);
        }
        IOMemoryMap *mm = bd->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!mm || !mm->getVirtualAddress()) {
            native_audio_dsp_stats[3] = 0xEE04u;
            if (mm) mm->release();
            bd->complete();
            bd->release();
            return false;
        }
        volatile uint8_t *virt = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
        if (!gPcmFifo) {
            gPcmFifo = reinterpret_cast<int16_t *>(IOMalloc(kPcmFifoFrames * 2u * sizeof(int16_t)));
            if (gPcmFifo) bzero(gPcmFifo, kPcmFifoFrames * 2u * sizeof(int16_t));
        }
        gDmaMd = bd;
        gDmaMm = mm;
        gDmaPhysBase = pa;
        gDmaAddrMswCur = kDmaAddrMsw; /* 1u: both 0x0_AF400000 and 0x1_AF400000 mapped in Stage-1 SMMU */
        setupAudioIonSmmu(pa);
        gDmaVirt = virt;
        bzero(const_cast<uint8_t *>(gDmaVirt), kDmaTotalBytes);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    ApmShmMapPkt pkt;
    bzero(&pkt, sizeof(pkt));
    pkt.hdr.version_size = gprVerSize(sizeof(pkt));
    pkt.hdr.domain       = 0x00000302u;
    pkt.hdr.src_port     = kGprSrcApm;
    pkt.hdr.dst_port     = kGprDstApm;
    pkt.hdr.token        = kTokShmMap;
    pkt.hdr.opcode       = kOpApmShmMap;
    pkt.mem_pool_id      = 3u;
    pkt.num_regions      = 1u;
    pkt.property_flag    = 0u;
    pkt.shm_addr_lsw     = static_cast<uint32_t>(kAudioIovaBase & 0xFFFFFFFFULL);
    pkt.shm_addr_msw     = gDmaAddrMswCur;
    pkt.mem_size_bytes   = kDmaTotalBytes;
    native_audio_dsp_stats[3] = (0xA0u << 24) | (pkt.shm_addr_msw << 16) | static_cast<uint32_t>((pkt.shm_addr_lsw >> 20) & 0xFFFFu);
    if (peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&gDspWaitTok, kTokShmMap, __ATOMIC_RELEASE);
        return true;
    }
    native_audio_dsp_stats[3] = 0xEE05u;
    return false;
}

bool sendApmSgCmd(uint32_t opcode, uint32_t token) {
    uint32_t w[18];
    bzero(w, sizeof(w));
    /* GprHdr(6) + ApmCmdHdr(4) + ApmParamHdr(4: miid=1, pid=0x08001005, sz=12, err=0) + [num_sg=2, sg_stream, sg_dev, pad] */
    w[10] = kGprDstApm;
    w[11] = 0x08001005u;
    w[12] = 12u;
    w[13] = 0u;
    w[14] = 2u;
    w[15] = kSgIdStream;
    w[16] = kSgIdDevice;
    w[17] = 0u;
    uint32_t totalBytes = 72u;
    w[0] = gprVerSize(totalBytes);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = token;
    w[5] = opcode;
    w[9] = 32u;
    if (peridot_adsp_send(gGprCh, w, totalBytes) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&gDspWaitTok, token, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

bool sendWrShmMediaFmt() {
    uint8_t buf[64];
    bzero(buf, sizeof(buf));
    /* GprHdr(24) + media_format_t(12) + payload_media_fmt_pcm_t(18, padded to 20) = 56 bytes */
    constexpr uint32_t kTotal = 56u;
    GprHdr *h = reinterpret_cast<GprHdr *>(buf);
    h->version_size = gprVerSize(kTotal);
    h->domain       = 0x00000302u;
    h->src_port     = kGprSrcData;
    h->dst_port     = kIidWrShmEp;
    h->token        = kTokMediaFmt;
    h->opcode       = kOpWrShmMediaFmt;

    uint32_t *mf = reinterpret_cast<uint32_t *>(buf + 24u);
    mf[0] = 1u;           /* DATA_FORMAT_FIXED_POINT (verified in libar-pal.so) */
    mf[1] = 0x09001000u;  /* MEDIA_FMT_ID_PCM (verified in libar-pal.so) */
    mf[2] = 18u;          /* exact payload_media_fmt_pcm_t size (4B sr + 12B u16s + 2B ch_map) */

    uint32_t sr = 48000u;
    memcpy(buf + 36u, &sr, 4u);
    uint32_t gm = __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) % 7u;
    uint16_t bw  = (gm == 2u || gm == 6u) ? 16u : ((gm == 3u) ? 24u : 32u);
    uint16_t bps = (gm == 2u || gm == 6u) ? 16u : 32u;
    uint16_t qf  = (gm == 2u || gm == 6u) ? 15u : ((gm == 3u) ? 23u : 31u);
    uint16_t u16[6] = {
        bw,  /* bit_width */
        1u,  /* alignment = PCM_LSB_ALIGNED */
        bps, /* bits_per_sample */
        qf,  /* q_factor */
        1u,  /* endianness = PCM_LITTLE_ENDIAN */
        2u,  /* num_channels = 2 */
    };
    memcpy(buf + 40u, u16, sizeof(u16));
    buf[52] = 1u; /* PCM_CHANNEL_L */
    buf[53] = 2u; /* PCM_CHANNEL_R */

    if (peridot_adsp_send(gGprCh, buf, kTotal) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        gMediaFmtTick = gPollTicks;
        __atomic_store_n(&gDspWaitTok, kTokMediaFmt, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

static volatile uint32_t gPrewarmReq = 0u;
static uint64_t gLastActiveAbs = 0ULL;

static inline uint32_t countBitsSlots(uint32_t m) {
    uint32_t c = 0u;
    for (uint32_t i = 0u; i < kDmaNumSlots; ++i) {
        if (m & (1u << i)) ++c;
    }
    return c;
}

static inline int16_t clampS16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return static_cast<int16_t>(v);
}

bool trySubmitNextDmaSlot(bool allowPartial) {
    if (!gGprCh || !gDmaVirt || !gDspMemHandle || !gFifoLock || !gDmaSubmitLock) return false;
    if (__atomic_load_n(&gTdmReopenReq, __ATOMIC_ACQUIRE) != 0u) return false;

    uint32_t chosenSlot = kDmaNumSlots;
    bool tookPcm = false;
    uint32_t savedRd = 0u;
    IOLockLock(gDmaSubmitLock);
    IOSimpleLockLock(gFifoLock);

    uint32_t mask = __atomic_load_n(&gDspInflightMask, __ATOMIC_ACQUIRE);
    uint32_t inflight = countBitsSlots(mask);
    if (inflight < kDmaMaxInflight) {
        uint32_t tLeft = __atomic_load_n(&gToneFramesLeft, __ATOMIC_ACQUIRE);
        uint32_t sLeft = __atomic_load_n(&gSilenceFramesLeft, __ATOMIC_ACQUIRE);
        uint32_t wr    = __atomic_load_n(&gPcmFifoWr, __ATOMIC_ACQUIRE);
        uint32_t rd    = __atomic_load_n(&gPcmFifoRd, __ATOMIC_ACQUIRE);
        uint32_t avail = wr - rd;

        bool canSend = false;
        if (sLeft > 0u || tLeft > 0u) {
            canSend = true;
        } else if (gPcmFifo) {
            if (allowPartial) {
                canSend = (avail > 0u);
            } else if (inflight == 0u) {
                /* PERIDOT_F512_AUDIO_SMOOTH: Require 4 full 5ms periods (20 ms = 960 frames) before starting a fresh burst so 256-frame (5.33ms) VoiceIO never underruns */
                const uint32_t need = __atomic_load_n(&gDmaStreamPrimed, __ATOMIC_ACQUIRE)
                    ? (2u * kDmaPeriodFrames)
                    : (4u * kDmaPeriodFrames);
                canSend = (avail >= need);
            } else {
                canSend = (avail >= kDmaPeriodFrames);
            }
        }

        if (canSend) {
            for (uint32_t off = 0u; off < kDmaNumSlots; ++off) {
                uint32_t s = (gNextDmaSlot + off) % kDmaNumSlots;
                if (!(mask & (1u << s))) {
                    chosenSlot = s;
                    gNextDmaSlot = (s + 1u) % kDmaNumSlots;
                    break;
                }
            }
            if (chosenSlot < kDmaNumSlots) {
                uint32_t bit = (1u << chosenSlot);
                uint32_t newMask = __atomic_fetch_or(&gDspInflightMask, bit, __ATOMIC_ACQ_REL) | bit;
                native_audio_dsp_stats[15] = newMask;
                uint32_t geom = __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) % 7u;
                bool is16 = (geom == 2u || geom == 6u);
                bool is24 = (geom == 3u);
                int32_t *dst = reinterpret_cast<int32_t *>(const_cast<uint8_t *>(gDmaVirt) + chosenSlot * kDmaSlotStride);
                int16_t *dst16 = reinterpret_cast<int16_t *>(const_cast<uint8_t *>(gDmaVirt) + chosenSlot * kDmaSlotStride);
                uint32_t layout = __atomic_load_n(&gLayoutMode, __ATOMIC_RELAXED);
                auto writeSample = [&](uint32_t fi, int32_t sl, int32_t sr) {
                    uint32_t iL = (layout == 1u) ? (fi * 2u)      : fi;
                    uint32_t iR = (layout == 1u) ? (fi * 2u + 1u) : (kDmaPeriodFrames + fi);
                    if (is16) {
                        dst16[iL] = static_cast<int16_t>(sl);
                        dst16[iR] = static_cast<int16_t>(sr);
                    } else if (is24) {
                        dst[iL] = sl * 256;
                        dst[iR] = sr * 256;
                    } else {
                        dst[iL] = static_cast<int32_t>(static_cast<uint32_t>(sl) << 16u);
                        dst[iR] = static_cast<int32_t>(static_cast<uint32_t>(sr) << 16u);
                    }
                };

                uint32_t chMode = __atomic_load_n(&gChanMode, __ATOMIC_RELAXED);
                if (sLeft > 0u) {
                    uint32_t n = sLeft < kDmaPeriodFrames ? sLeft : kDmaPeriodFrames;
                    bzero(dst, kDmaPeriodBytes);
                    __atomic_store_n(&gSilenceFramesLeft, sLeft - n, __ATOMIC_RELEASE);
                } else if (tLeft > 0u) {
                    uint32_t n = tLeft < kDmaPeriodFrames ? tLeft : kDmaPeriodFrames;
                    int32_t tg = static_cast<int32_t>(__atomic_load_n(&gToneGain, __ATOMIC_RELAXED));
                    constexpr uint32_t kStepQ16 = 38448u;
                    for (uint32_t i = 0; i < n; ++i) {
                        uint32_t idx0 = (gTonePhaseQ16 >> 16) & 63u;
                        uint32_t idx1 = (idx0 + 1u) & 63u;
                        int32_t frac = static_cast<int32_t>(gTonePhaseQ16 & 0xFFFFu);
                        int32_t s0 = static_cast<int32_t>(kSin64[idx0]);
                        int32_t s1 = static_cast<int32_t>(kSin64[idx1]);
                        int32_t interp = s0 + (((s1 - s0) * frac) >> 16);
                        int32_t base = interp * tg;
                        gTonePhaseQ16 += kStepQ16;
                        int32_t sl = clampS16(base);
                        int32_t sr = sl;
                        if (chMode == 1u) sr = -sr;
                        else if (chMode == 3u) sr = 0;
                        else if (chMode == 4u) sl = 0;
                        writeSample(i, sl, sr);
                    }
                    for (uint32_t i = n; i < kDmaPeriodFrames; ++i) {
                        writeSample(i, 0, 0);
                    }
                    uint32_t rem = tLeft - n;
                    __atomic_store_n(&gToneFramesLeft, rem, __ATOMIC_RELEASE);
                    native_audio_dsp_stats[11] = (native_audio_dsp_stats[11] & 0xFFFF0000u) | ((rem / 48u) & 0xFFFFu);
                } else {
                    uint32_t take = avail < kDmaPeriodFrames ? avail : kDmaPeriodFrames;
                    int32_t gm = static_cast<int32_t>(__atomic_load_n(&gGainMult, __ATOMIC_RELAXED));
                    for (uint32_t i = 0; i < take; ++i) {
                        uint32_t idx = ((rd + i) & kPcmFifoMask) * 2u;
                        int32_t l = static_cast<int32_t>(gPcmFifo[idx]) * gm;
                        int32_t r = static_cast<int32_t>(gPcmFifo[idx + 1u]) * gm;
                        int32_t ol = clampS16(l);
                        int32_t or_ = clampS16(r);
                        if (chMode == 1u) {
                            or_ = -or_;
                        } else if (chMode == 2u) {
                            int32_t m = clampS16((l + r) / 2);
                            ol = m; or_ = m;
                        } else if (chMode == 3u) {
                            or_ = 0;
                        } else if (chMode == 4u) {
                            ol = 0;
                        }
                        writeSample(i, ol, or_);
                    }
                    for (uint32_t i = take; i < kDmaPeriodFrames; ++i) {
                        writeSample(i, 0, 0);
                    }
                    tookPcm = true;
                    savedRd = rd;
                    __atomic_store_n(&gPcmFifoRd, rd + take, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&gDmaStreamPrimed, 1u, __ATOMIC_RELEASE);
                gLastActiveAbs = mach_absolute_time();
            }
        }
    }

    IOSimpleLockUnlock(gFifoLock);
    if (chosenSlot >= kDmaNumSlots) {
        IOLockUnlock(gDmaSubmitLock);
        return false;
    }

    __asm__ volatile("dsb sy" ::: "memory");

    WrShmDataBufV2Pkt pkt;
    bzero(&pkt, sizeof(pkt));
    pkt.hdr.version_size    = gprVerSize(sizeof(pkt));
    pkt.hdr.domain          = 0x00000302u;
    pkt.hdr.src_port        = kGprSrcData;
    pkt.hdr.dst_port        = kIidWrShmEp;
    pkt.hdr.token           = kTokDataBase + chosenSlot;
    pkt.hdr.opcode          = kOpWrShmDataBufV2;
    pkt.data_buf_addr_lsw   = static_cast<uint32_t>(kAudioIovaBase + chosenSlot * kDmaSlotStride);
    pkt.data_buf_addr_msw   = gDmaAddrMswCur;
    pkt.data_mem_map_handle = gDspMemHandle;
    uint32_t geomSz = __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) % 7u;
    pkt.data_buf_size       = (geomSz == 2u || geomSz == 6u) ? (kDmaPeriodFrames * 2u * sizeof(int16_t)) : kDmaPeriodBytes;

    /* PERIDOT_F515_AUDIO_DMA_ORDER: keep gDmaSubmitLock across peridot_adsp_send for strict DMA ordering */
    if (peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0) {
        __atomic_fetch_add(&native_audio_dsp_stats[8], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        native_audio_dsp_stats[0] = 9u;
        IOLockUnlock(gDmaSubmitLock);
        return true;
    }
    IOSimpleLockLock(gFifoLock);
    if (tookPcm) {
        __atomic_store_n(&gPcmFifoRd, savedRd, __ATOMIC_RELEASE);
    }
    __atomic_fetch_and(&gDspInflightMask, ~(1u << chosenSlot), __ATOMIC_ACQ_REL);
    IOSimpleLockUnlock(gFifoLock);
    IOLockUnlock(gDmaSubmitLock);
    return false;
}

void submitSilentPrimeSlot(uint32_t slot) {
    if (!gGprCh || !gDmaVirt || !gDspMemHandle || slot >= kDmaNumSlots) return;
    if (gDmaSubmitLock) IOLockLock(gDmaSubmitLock);
    uint32_t bit = (1u << slot);
    uint32_t prev = __atomic_fetch_or(&gDspInflightMask, bit, __ATOMIC_ACQ_REL);
    if (prev & bit) {
        if (gDmaSubmitLock) IOLockUnlock(gDmaSubmitLock);
        return;
    }
    native_audio_dsp_stats[15] = prev | bit;
    int32_t *dst = reinterpret_cast<int32_t *>(const_cast<uint8_t *>(gDmaVirt) + slot * kDmaSlotStride);
    printf("[aud-dma] 1a bzero slot=%u dst=%p\n", slot, (void*)dst);
    bzero(dst, kDmaPeriodBytes);
    __asm__ volatile("dsb sy" ::: "memory");
    printf("[aud-dma] 1b pre-send iova=0x%llx msw=%u hdl=0x%x\n",
           (unsigned long long)(kAudioIovaBase + slot * kDmaSlotStride), gDmaAddrMswCur, gDspMemHandle);
    WrShmDataBufV2Pkt pkt;
    bzero(&pkt, sizeof(pkt));
    pkt.hdr.version_size    = gprVerSize(sizeof(pkt));
    pkt.hdr.domain          = 0x00000302u;
    pkt.hdr.src_port        = kGprSrcData;
    pkt.hdr.dst_port        = kIidWrShmEp;
    pkt.hdr.token           = kTokDataBase + slot;
    pkt.hdr.opcode          = kOpWrShmDataBufV2;
    pkt.data_buf_addr_lsw   = static_cast<uint32_t>(kAudioIovaBase + slot * kDmaSlotStride);
    pkt.data_buf_addr_msw   = gDmaAddrMswCur;
    pkt.data_mem_map_handle = gDspMemHandle;
    uint32_t geomSz = __atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) % 7u;
    pkt.data_buf_size       = (geomSz == 2u || geomSz == 6u) ? (kDmaPeriodFrames * 2u * sizeof(int16_t)) : kDmaPeriodBytes;
    if (peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0) {
        __atomic_fetch_add(&native_audio_dsp_stats[8], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        native_audio_dsp_stats[0] = 9u;
    } else {
        __atomic_fetch_and(&gDspInflightMask, ~(1u << slot), __ATOMIC_ACQ_REL);
    }
    if (gDmaSubmitLock) IOLockUnlock(gDmaSubmitLock);
}

void pumpDspPlayback() {
    if (__atomic_load_n(&gTdmReopenReq, __ATOMIC_ACQUIRE) != 0u) {
        if (__atomic_load_n(&gDspInflightMask, __ATOMIC_ACQUIRE) != 0u) {
            if (gTdmReopenTick == 0u) gTdmReopenTick = gPollTicks ? gPollTicks : 1u;
            if ((gPollTicks - gTdmReopenTick) < 4u) {
                return; /* wait up to ~80ms for in-flight DMA slots to drain */
            }
            /* Force-clear stuck in-flight mask so reopen can NEVER hang */
            __atomic_store_n(&gDspInflightMask, 0u, __ATOMIC_RELEASE);
            native_audio_dsp_stats[15] = 0u;
        }
        gTdmReopenTick = 0u;
        if (__atomic_load_n(&gAmpUnmuted, __ATOMIC_ACQUIRE)) {
            setAw88261MuteLocked(true);
        }
        if (gFifoLock) {
            IOSimpleLockLock(gFifoLock);
            uint32_t wr = __atomic_load_n(&gPcmFifoWr, __ATOMIC_ACQUIRE);
            __atomic_store_n(&gPcmFifoRd, wr, __ATOMIC_RELEASE);
            IOSimpleLockUnlock(gFifoLock);
        }
        /* PRM clock release+re-request is triggered cleanly right after GRAPH_CLOSE completes (in handleDspBasicRsp) */
        __atomic_store_n(&gTdmReopenReq, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gTdmCandIdx, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDspState, 10u, __ATOMIC_RELEASE);
        native_audio_dsp_stats[0] = 10u;
        return;
    }
    uint32_t tLeft = __atomic_load_n(&gToneFramesLeft, __ATOMIC_ACQUIRE);
    uint32_t sLeft = __atomic_load_n(&gSilenceFramesLeft, __ATOMIC_ACQUIRE);
    uint32_t wr    = __atomic_load_n(&gPcmFifoWr, __ATOMIC_ACQUIRE);
    uint32_t rd    = __atomic_load_n(&gPcmFifoRd, __ATOMIC_ACQUIRE);
    uint32_t avail = wr - rd;
    uint32_t pre   = __atomic_exchange_n(&gPrewarmReq, 0u, __ATOMIC_ACQ_REL);
    uint32_t fl    = __atomic_exchange_n(&gFlushPending, 0u, __ATOMIC_ACQ_REL);
    bool hasAny    = (sLeft > 0u) || (tLeft > 0u) || (avail > 0u);

    if (hasAny || pre) {
        gLastActiveAbs = mach_absolute_time();
        if (!__atomic_load_n(&gAmpUnmuted, __ATOMIC_ACQUIRE)) {
            static uint32_t sPrimeStage = 0u;
            static uint32_t sPrimeTick = 0u;
            if (sPrimeStage == 0u) {
                printf("[aud-dma] 1 pre-prime pa=0x%llx msw=%u hdl=0x%x smmu=0x%x\n",
                       (unsigned long long)gDmaPhysBase, gDmaAddrMswCur, gDspMemHandle, gAudioSmmuPacked);
                IOSleep(40);
                submitSilentPrimeSlot(0u);
                gNextDmaSlot = 1u;
                printf("[aud-dma] 2 prime0-sent tx=%u dn=%u msk=0x%x\n",
                       native_audio_dsp_stats[8], native_audio_dsp_stats[9], native_audio_dsp_stats[15]);
                sPrimeStage = 1u;
                sPrimeTick = gPollTicks;
                return;
            } else if (sPrimeStage == 1u) {
                if (native_audio_dsp_stats[9] > 0u) {
                    printf("[aud-dma] 3 prime0-ack dn=%u er=%u -> wait 120ms before amp unmute\n",
                           native_audio_dsp_stats[9], native_audio_dsp_stats[10]);
                    IOSleep(120);
                    sPrimeStage = 2u;
                } else if ((gPollTicks - sPrimeTick) < 100u) {
                    return;
                } else {
                    printf("[aud-dma] 3 prime0-tmo dn=0 er=%u dst=0x%x msk=0x%x (holding amp muted)\n",
                           native_audio_dsp_stats[10], native_audio_dsp_stats[13], native_audio_dsp_stats[15]);
                    sPrimeTick = gPollTicks;
                    return;
                }
            }
            if (sPrimeStage == 2u) {
                printf("[aud-dma] 4 pre-amp-unmute\n");
                IOSleep(40);
                setAw88261MuteLocked(false);
                printf("[aud-dma] 5 amp-unmuted err=%x/%x\n",
                       native_audio_amp_stats[10], native_audio_amp_stats[11]);
                sPrimeStage = 3u;
            }
        } else {
            const uint32_t wantMode = wantAw88261RouteMode();
            if (wantMode != __atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE)) {
                setAw88261MuteLocked(true);
                setAw88261MuteLocked(false);
            }
        }
        while (trySubmitNextDmaSlot(false)) {}
        {
            static uint64_t sLogAbs = 0ULL;
            const uint64_t nowAbs = mach_absolute_time();
            if (sLogAbs == 0ULL || (nowAbs - sLogAbs) >= (19200000ULL * 5ULL)) {
                sLogAbs = nowAbs;
                printf("[aud-dma] stream tx=%u dn=%u er=%u msk=0x%x amp=%x/%x\n",
                       native_audio_dsp_stats[8], native_audio_dsp_stats[9],
                       native_audio_dsp_stats[10], native_audio_dsp_stats[15],
                       native_audio_amp_stats[10], native_audio_amp_stats[11]);
            }
        }
        if (fl) {
            while (trySubmitNextDmaSlot(true)) {}
        }
    } else if (__atomic_load_n(&gAmpUnmuted, __ATOMIC_ACQUIRE)) {
        /* Keep amps warm for 3.5s after last audio frame so short clicks/tones never clip or pop */
        uint64_t now = mach_absolute_time();
        uint64_t holdTicks = 19200000ULL * 50ULL / 10ULL;
        if (now >= gLastActiveAbs && (now - gLastActiveAbs) >= holdTicks &&
            __atomic_load_n(&gDspInflightMask, __ATOMIC_ACQUIRE) == 0u) {
            setAw88261MuteLocked(true);
        }
    }
}

/* ===================== PERIDOT_F472_WCD937X probe (runs on the audio worker, queued by serial 'r') ===================== */
struct PhysWin472 {
    IOMemoryDescriptor *md;
    IOMemoryMap        *mm;
    volatile uint8_t   *va;
};

void winUnmap472(PhysWin472 &w) {
    if (w.mm) w.mm->release();
    if (w.md) w.md->release();
    w.mm = nullptr; w.md = nullptr; w.va = nullptr;
}

bool winMap472(PhysWin472 &w, uint64_t phys, uint32_t size) {
    w.md = nullptr; w.mm = nullptr; w.va = nullptr;
    w.md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(phys), size, kIODirectionInOut);
    if (!w.md) return false;
    w.mm = w.md->map(kIOMapInhibitCache);
    if (!w.mm) { winUnmap472(w); return false; }
    w.va = reinterpret_cast<volatile uint8_t *>(w.mm->getVirtualAddress());
    if (!w.va) { winUnmap472(w); return false; }
    return true;
}

constexpr uint64_t kCmdDb472Base = 0x81c60000ull;
constexpr uint32_t kCmdDb472Size = 0x20000u;

bool wcdPrereq472() {
    return __atomic_load_n(&gGprUp, __ATOMIC_ACQUIRE) != 0 &&
           __atomic_load_n(&gSpfReady, __ATOMIC_ACQUIRE) != 0 &&
           __atomic_load_n(&gPrmCore1Done, __ATOMIC_ACQUIRE) != 0 &&
           __atomic_load_n(&gPrmCore2Done, __ATOMIC_ACQUIRE) != 0 &&
           __atomic_load_n(&gCore1St, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&gCore2St, __ATOMIC_ACQUIRE) == 0u;
}

/* pmxr2230_l7 ("ldob7", 1.8 V: cdc-vdd-rxtx/vddpx/buck) and pmxr2230_bob1 ("bobb1": cdc-vdd-mic-bias). */
bool wcdVoteVrm472() {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDb472Size));
    if (!db) { gWcd472.vrmRc = -1; return false; }
    PhysWin472 w = {};
    bool ok = winMap472(w, kCmdDb472Base, kCmdDb472Size);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDb472Size; i += 4u) {
            uint32_t v = mmioRd(w.va, i);
            memcpy(db + i, &v, 4u);
        }
        winUnmap472(w);
    }
    QcomRpmhResource l7 = {}, bob = {};
    bool found = ok &&
                 qcom_cmd_db_find(db, kCmdDb472Size, "ldob7", &l7) == QcomRpmhOk &&
                 qcom_cmd_db_find(db, kCmdDb472Size, "bobb1", &bob) == QcomRpmhOk;
    IOFreeData(db, kCmdDb472Size);
    if (!found) { gWcd472.vrmRc = -2; return false; }
    gWcd472.ldob7Addr = l7.address;
    gWcd472.bobb1Addr = bob.address;
    (void)peridot_qcom_bus_ensure();
    const uint32_t addrs[4] = { l7.address, l7.address + 4u, bob.address, bob.address + 4u };
    const uint32_t vals[4]  = { 1800u, 1u, 3300u, 1u };
    int rc = peridot_qcom_rpmh_send(addrs, vals, 4u);
    gWcd472.vrmRc = rc;
    return rc == 0;
}

/* PERIDOT_F473_WCD_CLKFIX: verified against wcd9xxx_dlkm.ko audio_ref_clk_probe (attri=1 COUPLE_NO)
 * and audio_prm_dlkm.ko audio_prm_set_lpass_clk_cfg (LPI root=2 for clock_id 0x30C). */
bool sendCoreClkVote473(uint32_t clkId, uint32_t tok, uint32_t root) {
    PrmClkReqPkt pkt;
    bzero(&pkt, sizeof(pkt));
    pkt.hdr.version_size         = 0x00004c60u;
    pkt.hdr.domain               = 0x00000302u;
    pkt.hdr.src_port             = kGprSrcPrm;
    pkt.hdr.dst_port             = kGprDstPrm;
    pkt.hdr.token                = tok;
    pkt.hdr.opcode               = kOpPrmReqHwRsc;
    pkt.cmd.payload_size         = 0x00000024u;
    pkt.param.module_instance_id = kGprDstPrm;
    pkt.param.param_id           = kParamIdRscHwClk;
    pkt.param.param_size         = 20u;
    pkt.num_clock_id             = 1u;
    pkt.clock_id                 = clkId;
    pkt.clock_freq               = 19200000u;
    pkt.clock_attri              = 1u;
    pkt.clock_root               = root;
    return peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0;
}

/* PERIDOT_F486_TDM_MONO_CLOSE_CLKS: generalized PRM clock vote with explicit frequency */
bool sendClkVoteFreq486(uint32_t clkId, uint32_t freqHz, uint32_t tok) {
    PrmClkReqPkt pkt;
    bzero(&pkt, sizeof(pkt));
    pkt.hdr.version_size         = 0x00004c60u;
    pkt.hdr.domain               = 0x00000302u;
    pkt.hdr.src_port             = kGprSrcPrm;
    pkt.hdr.dst_port             = kGprDstPrm;
    pkt.hdr.token                = tok;
    pkt.hdr.opcode               = kOpPrmReqHwRsc;
    pkt.cmd.payload_size         = 0x00000024u;
    pkt.param.module_instance_id = kGprDstPrm;
    pkt.param.param_id           = kParamIdRscHwClk;
    pkt.param.param_size         = 20u;
    pkt.num_clock_id             = 1u;
    pkt.clock_id                 = clkId;
    pkt.clock_freq               = freqHz;
    pkt.clock_attri              = 1u;
    pkt.clock_root               = 0u;
    return peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0;
}

uint32_t lpiCfg472(volatile uint8_t *lpi, uint32_t gpio, uint32_t ctl, bool setOut, uint32_t outVal) {
    const uint32_t off = gpio * 0x1000u;
    mmioWr(lpi, off, ctl);
    if (setOut) mmioWr(lpi, off + 4u, outVal ? 2u : 0u);
    return mmioRd(lpi, off);
}

bool swrmReadReg472(volatile uint8_t *s, uint8_t dev, uint16_t reg, uint8_t *out) {
    for (uint32_t i = 0; i < 30u; ++i) {
        if (((mmioRd(s, 0x5050u) >> 8) & 0x1Fu) < 15u) break;
        IODelay(500);
    }
    for (uint32_t attempt = 0; attempt < 3u; ++attempt) {
        const uint8_t id = swrmNextCmdId472(static_cast<uint8_t>(gWcd472.cmdId));
        gWcd472.cmdId = id;
        mmioWr(s, 0x5024u, swrmPackRdCmd472(dev, id, reg, 1u));
        for (uint32_t i = 0; i < 30u; ++i) {
            if (mmioRd(s, 0x5050u) & 0x1F0000u) break;
            IODelay(500);
        }
        const uint32_t w = mmioRd(s, 0x5040u);
        if (swrmRdFifoMatch472(w, id, out)) return true;
    }
    return false;
}

/* PERIDOT_F475_COREV2_PROBE: verified against audio_prm_dlkm.ko :: audio_prm_set_lpass_hw_core_req
 * and vb_0.dts q6prm (qcom,sleep-api-supported = <1>): hw_core_id=1 uses PARAM_ID_RSC_LPASS_CORE_V2 (0x08001a6e). */
bool sendPrmCoreV2Req475(uint32_t hwCoreId, uint32_t token) {
    PrmCoreReqPkt pkt;
    bzero(&pkt, sizeof(pkt));
    pkt.hdr.version_size         = 0x00003c60u;
    pkt.hdr.domain               = 0x00000302u;
    pkt.hdr.src_port             = kGprSrcPrm;
    pkt.hdr.dst_port             = kGprDstPrm;
    pkt.hdr.token                = token;
    pkt.hdr.opcode               = kOpPrmReqHwRsc;
    pkt.cmd.payload_size         = 0x00000014u;
    pkt.param.module_instance_id = kGprDstPrm;
    pkt.param.param_id           = kParamIdRscLpassV2;
    pkt.param.param_size         = 4u;
    pkt.hw_core_id               = hwCoreId;
    if (peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0) {
        __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}

/* PERIDOT_F475_COREV2_PROBE: 7-step single-address gated probe (no 0x06E28000 muxsel access). */
void wcdProbeStep1_475() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 1u;
    if (!wcdPrereq472()) { S.result = 0x10u; return; }
    if (!wcdVoteVrm472()) { S.result = 0x20u; return; }
    IOSleep(5);

    S.coreV2St = 0xFFu;
    __atomic_store_n(&S.coreV2Done, 0u, __ATOMIC_RELEASE);
    S.coreV2Sent = sendPrmCoreV2Req475(kLpassCoreMacro, kTokPrmCoreV2_475) ? 1u : 0u;
    for (uint32_t i = 0; i < 40u && S.coreV2Sent; ++i) {
        if (__atomic_load_n(&S.coreV2Done, __ATOMIC_ACQUIRE)) break;
        IOSleep(5);
    }
    if (!S.coreV2Sent || !__atomic_load_n(&S.coreV2Done, __ATOMIC_ACQUIRE) || S.coreV2St != 0u) {
        S.result = 0x25u;
        return;
    }

    /* PERIDOT_F492_EARLY_VOTE_TXCFG_BISECT: vote lpass_audio_hw_vote (core_id=2) early before macro init */
    S.core2St482 = 0xFFu;
    __atomic_store_n(&S.core2Done482, 0u, __ATOMIC_RELEASE);
    S.core2Sent482 = sendPrmCoreReq(kLpassCoreDcodec, kTokPrmCore2_482) ? 1u : 0u;
    for (uint32_t i = 0; i < 40u && S.core2Sent482; ++i) {
        if (__atomic_load_n(&S.core2Done482, __ATOMIC_ACQUIRE)) break;
        IOSleep(5);
    }

    S.vaClkSt = 0xFFu;
    __atomic_store_n(&S.vaClkDone, 0u, __ATOMIC_RELEASE);
    S.vaClkSent = sendCoreClkVote473(kClkIdVaCore, kTokPrmVaClk473, 0u) ? 1u : 0u;
    for (uint32_t i = 0; i < 40u && S.vaClkSent; ++i) {
        if (__atomic_load_n(&S.vaClkDone, __ATOMIC_ACQUIRE)) break;
        IOSleep(5);
    }
    S.txClkSt = 0xFFu;
    S.txClkSt2 = 0xFFu;
    S.txClkRoot = 0u;
    __atomic_store_n(&S.txClkDone, 0u, __ATOMIC_RELEASE);
    S.txClkSent = sendCoreClkVote473(kClkIdTxCore, kTokPrmTxClk, 0u) ? 1u : 0u;
    for (uint32_t i = 0; i < 40u && S.txClkSent; ++i) {
        if (__atomic_load_n(&S.txClkDone, __ATOMIC_ACQUIRE)) break;
        IOSleep(5);
    }
    if (S.txClkSent && __atomic_load_n(&S.txClkDone, __ATOMIC_ACQUIRE) && S.txClkSt != 0u) {
        S.txClkSt2 = S.txClkSt;
        S.txClkRoot = 2u;
        S.txClkSt = 0xFFu;
        __atomic_store_n(&S.txClkDone, 0u, __ATOMIC_RELEASE);
        if (sendCoreClkVote473(kClkIdTxCore, kTokPrmTxClk, 2u)) {
            for (uint32_t i = 0; i < 40u; ++i) {
                if (__atomic_load_n(&S.txClkDone, __ATOMIC_ACQUIRE)) break;
                IOSleep(5);
            }
        }
    }
    /* PERIDOT_F492_EARLY_VOTE_TXCFG_BISECT: vote rx_core_tx_clk (0x312) early before macro init */
    S.rxTxClkSt = 0xFFu;
    __atomic_store_n(&S.rxTxClkDone, 0u, __ATOMIC_RELEASE);
    S.rxTxClkSent = sendCoreClkVote473(kClkIdRxTxCore479, kTokPrmRxTxClk479, 0u) ? 1u : 0u;
    for (uint32_t i = 0; i < 40u && S.rxTxClkSent; ++i) {
        if (__atomic_load_n(&S.rxTxClkDone, __ATOMIC_ACQUIRE)) break;
        IOSleep(5);
    }
    if (!S.vaClkSent || !__atomic_load_n(&S.vaClkDone, __ATOMIC_ACQUIRE) || S.vaClkSt != 0u) {
        S.result = 0x30u;
        return;
    }
    S.completedStep = 1u;
    S.result = 0x01u;
}

void wcdProbeStep2_475() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 2u;
    PhysWin472 lpi = {};
    if (!winMap472(lpi, kLpiTlmmBase, kLpiTlmmSize)) { S.result = 0x40u; return; }
    S.lpiSwrRb[0] = lpiCfg472(lpi.va, 0u,  0x44u, false, 0u); /* tx_swr_clk  : func1, 4 mA */
    S.lpiSwrRb[1] = lpiCfg472(lpi.va, 1u,  0x46u, false, 0u); /* tx_swr_data0: func1, 4 mA, bus-hold */
    S.lpiSwrRb[2] = lpiCfg472(lpi.va, 2u,  0x46u, false, 0u); /* tx_swr_data1 */
    S.lpiSwrRb[3] = lpiCfg472(lpi.va, 14u, 0x46u, false, 0u); /* tx_swr_data2 */
    (void)lpiCfg472(lpi.va, 12u, 0x3C0u, true, 0u);           /* wcd_reset: gpio out, 16 mA, low */
    IOSleep(2);
    S.lpiRstRb = lpiCfg472(lpi.va, 12u, 0x3C0u, true, 1u);    /* release reset */
    IOSleep(10);
    winUnmap472(lpi);
    S.tlmm140Wake = readPhysU32(0x0F18C008ULL);
    S.completedStep = 2u;
    S.result = 0x02u;
}

void wcdProbeStep3_475() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 3u;
    /* Single-address read only: va-macro @ 0x06D44000 (0x06E28000 muxsel intentionally removed). */
    PhysWin472 va = {};
    if (!winMap472(va, 0x06D44000ull, 0x1000u)) { S.result = 0x51u; return; }
    S.vaMacroId = mmioRd(va.va, 0x000u);
    winUnmap472(va);
    S.completedStep = 3u;
    S.result = 0x03u;
}

void wcdProbeStep4_475() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 4u;
    PhysWin472 va = {};
    if (!winMap472(va, 0x06D44000ull, 0x1000u)) { S.result = 0x52u; return; }
    /* qcom,fs-gen-sequence <0x3000 1 1> <0x3004 3 3> <0x3004 3 1> <0x3080 2 2> on va macro */
    uint32_t v = mmioRd(va.va, 0x000u); mmioWr(va.va, 0x000u, v | 0x1u);
    v = mmioRd(va.va, 0x004u);          mmioWr(va.va, 0x004u, (v & ~0x3u) | 0x3u);
    v = mmioRd(va.va, 0x004u);          mmioWr(va.va, 0x004u, (v & ~0x3u) | 0x1u);
    v = mmioRd(va.va, 0x080u);          mmioWr(va.va, 0x080u, v | 0x2u);
    /* PERIDOT_F476_VA_SWR_CLK: lpass_cdc_va_macro_tx_va_mclk_enable (0xd8c..0xdfc) on 0x3008 -> 0x06D44008 */
    v = mmioRd(va.va, 0x008u); mmioWr(va.va, 0x008u, vaSwrCtrlStep1Reset476(v));
    v = mmioRd(va.va, 0x008u); mmioWr(va.va, 0x008u, vaSwrCtrlStep2ClkEn476(v));
    v = mmioRd(va.va, 0x008u); mmioWr(va.va, 0x008u, vaSwrCtrlStep3RelRst476(v));
    IODelay(500);
    S.vaSwrCtrl = mmioRd(va.va, 0x008u);
    S.vaMacroId = mmioRd(va.va, 0x000u);
    winUnmap472(va);

    /* Single-address read only: va_swr_master @ 0x06D30000 SWRM_COMP_HW_VERSION (0x0000). */
    PhysWin472 sw = {};
    if (!winMap472(sw, 0x06D30000ull, 0x7000u)) { S.result = 0x53u; return; }
    S.swrmVer = mmioRd(sw.va, 0x0000u);
    winUnmap472(sw);

    if (S.swrmVer != 0u && S.swrmVer != 0xFFFFFFFFu) {
        S.completedStep = 4u;
        S.result = 0x04u;
    } else {
        S.result = 0x60u;
    }
}

void wcdProbeStep5_475() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 5u;
    PhysWin472 sw = {};
    if (!winMap472(sw, 0x06D30000ull, 0x7000u)) { S.result = 0x54u; return; }
    S.swrmReady = 0u;
    S.slvCount = 0u;
    S.wcdDevNum = 0u;
    /* swrm_master_init (EE=1 -> EE register block at 0x5000), exact 9.6 MHz frame shape = 0x002F0008 */
    mmioWr(sw.va, 0x101Cu, swrmFrameCtrl473(9600000u));
    mmioWr(sw.va, 0x0500u, 1u);
    mmioWr(sw.va, 0x1048u, mmioRd(sw.va, 0x1048u) | 0x003E0000u);
    mmioWr(sw.va, 0x0314u, 3u);
    mmioWr(sw.va, 0x0018u, 1u);
    mmioWr(sw.va, 0x5060u, 1u);
    mmioWr(sw.va, 0x0004u, 2u);
    mmioWr(sw.va, 0x5008u, 0xFFFFFFFFu);
    mmioWr(sw.va, 0x5004u, 0x001DFDFDu);
    mmioWr(sw.va, 0x0004u, 3u);
    S.swrmCompCfg = mmioRd(sw.va, 0x0004u);
    for (uint32_t i = 0; i < 100u; ++i) {
        S.swrmReadyVal = mmioRd(sw.va, 0x5064u);
        if (S.swrmReadyVal & 1u) { S.swrmReady = 1u; break; }
        IODelay(500);
    }
    if (!S.swrmReady) {
        S.swrmIntStat  = mmioRd(sw.va, 0x5000u);
        S.swrmFifoStat = mmioRd(sw.va, 0x5050u);
        winUnmap472(sw);
        S.result = 0x61u;
        return;
    }
    /* PERIDOT_F476_VA_SWR_CLK: swrm_master_init (0x5428..0x5440) post-ready bit 31 on 0x0314 */
    mmioWr(sw.va, 0x0314u, mmioRd(sw.va, 0x0314u) | 0x80000000u);
    S.swrmIntStat  = mmioRd(sw.va, 0x5000u);
    S.swrmFifoStat = mmioRd(sw.va, 0x5050u);
    for (uint32_t i = 0; i < 10u; ++i) {
        S.slvStatus = mmioRd(sw.va, 0x1090u);
        if (S.slvStatus != 0u) { IOSleep(10); break; }
        IOSleep(10);
    }
    S.slvStatus = mmioRd(sw.va, 0x1090u);
    for (uint32_t n = 1u; n <= 11u; ++n) {
        const uint32_t id1 = mmioRd(sw.va, 0x530u + 8u * n);
        const uint32_t id2 = mmioRd(sw.va, 0x534u + 8u * n) & 0xFFFFu;
        if ((id1 | id2) == 0u) continue;
        if (S.slvCount < 12u) {
            S.slvDevNum[S.slvCount] = n;
            S.slvId1[S.slvCount]    = id1;
            S.slvId2[S.slvCount]    = id2;
            ++S.slvCount;
        }
        if (!S.wcdDevNum && swrmMatchWcd937xTx472(id1, id2)) S.wcdDevNum = n;
    }
    S.swrmIntStat  = mmioRd(sw.va, 0x5000u);
    S.swrmFifoStat = mmioRd(sw.va, 0x5050u);
    winUnmap472(sw);
    if (S.wcdDevNum) {
        S.completedStep = 5u;
        S.result = 0x05u;
    } else {
        S.result = 0x62u;
    }
}

void wcdProbeStep6_475() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 6u;
    if (!S.wcdDevNum) { S.result = 0x62u; return; }
    PhysWin472 sw = {};
    if (!winMap472(sw, 0x06D30000ull, 0x7000u)) { S.result = 0x55u; return; }
    uint32_t okCnt = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
        uint8_t b = 0u;
        const bool ok = swrmReadReg472(sw.va, static_cast<uint8_t>(S.wcdDevNum), static_cast<uint16_t>(0x3000u + i), &b);
        S.chipId[i]   = b;
        S.chipIdRc[i] = ok ? 0 : -1;
        if (ok) ++okCnt;
    }
    uint8_t e0 = 0u;
    const bool eok = swrmReadReg472(sw.va, static_cast<uint8_t>(S.wcdDevNum), 0x34B0u, &e0);
    S.efuse0  = e0;
    S.efuseRc = eok ? 0 : -1;
    if (eok) S.variant = wcd937xParseVariant472(e0);
    winUnmap472(sw);
    if (okCnt > 0u || eok) {
        S.completedStep = 6u;
        S.result = 0x06u;
    } else {
        S.result = 0x63u;
    }
}

void wcdProbeStep7_475() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 7u;
    /* Optional single-address read for Milestone 2 prep: tx-macro @ 0x06AE0000 offset 0x000. */
    if (S.txClkSt == 0u) {
        PhysWin472 tx = {};
        if (!winMap472(tx, 0x06AE0000ull, 0x1000u)) { S.result = 0x56u; return; }
        S.txMacroId = mmioRd(tx.va, 0x000u);
        winUnmap472(tx);
    } else {
        S.txMacroId = 0xFFFFFFFFu;
    }
    S.completedStep = 7u;
    S.result = 0x07u;
}

/* PERIDOT_F477_MIC_CAPTURE: SoundWire CMD FIFO write helpers (verified from swrm_cmd_fifo_wr_cmd @ 0x1b70: reg 0x5020). */
bool swrmWriteReg477(volatile uint8_t *s, uint8_t dev, uint16_t reg, uint8_t val) {
    for (uint32_t i = 0u; i < 40u; ++i) {
        if (((mmioRd(s, 0x5050u) >> 8) & 0x1Fu) < 15u) break;
        IODelay(250);
    }
    uint8_t id = 0xFu;
    if ((dev & 0xFu) != 0xFu) {
        id = swrmNextCmdId472(static_cast<uint8_t>(gWcd472.cmdId));
        gWcd472.cmdId = id;
    }
    mmioWr(s, 0x5020u, swrmPackWrCmd472(dev, id, reg, val));
    if (id == 0xFu) {
        IOSleep(10);
    } else {
        IODelay(200);
    }
    return true;
}

bool swrmUpdateBits477(volatile uint8_t *s, uint8_t dev, uint16_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur = 0u;
    if (!swrmReadReg472(s, dev, reg, &cur)) return false;
    const uint8_t nv = static_cast<uint8_t>((cur & ~mask) | (val & mask));
    return swrmWriteReg477(s, dev, reg, nv);
}

/* PERIDOT_F477_MIC_CAPTURE: Steps 8..10 — WCD9375 AMIC1/ADC1 + SWR DP1<->DP2 + TX_MACRO + AudioReach TX capture. */
bool waitCapAck477(uint32_t prevSeq, uint32_t expectTok, uint32_t *outSt) {
    for (uint32_t i = 0u; i < 100u; ++i) {
        if (__atomic_load_n(&gWcd472.capAckSeq, __ATOMIC_ACQUIRE) != prevSeq &&
            gWcd472.capAckTok == expectTok) {
            if (outSt) *outSt = gWcd472.capAckSt;
            return true;
        }
        IOSleep(5);
    }
    if (outSt) *outSt = 0xDEAD0001u;
    return false;
}

bool sendCapGraphOpen1_477(uint32_t *outSt) {
    /* PERIDOT_F478_CAP_GRAPH_FIX: mirror Playback open order — STREAM SG 0xb0000011 first */
    uint32_t w[128];
    bzero(w, sizeof(w));
    uint32_t n = 10u;
    auto push = [&](uint32_t v) { w[n++] = v; };
    auto pushParamHdr = [&](uint32_t miid, uint32_t pid, uint32_t sz) {
        w[n++] = miid; w[n++] = pid; w[n++] = sz; w[n++] = 0u;
    };
    auto pad8 = [&]() { if (n & 1u) w[n++] = 0u; };

    pushParamHdr(kGprDstApm, 0x08001001u, 48u);
    push(1u); push(kCapSgIdStream477); push(3u);
    push(0x0800100eu); push(4u); push(1u); /* PERIDOT_F485_RXTX_PCMENC_BISECT: perf_mode = LOW_LATENCY */
    push(0x0800100fu); push(4u); push(1u); /* direction = TX */
    push(0x08001010u); push(4u); push(2u); /* scenario = AUDIO_RECORD */
    pad8();

    pushParamHdr(kGprDstApm, 0x08001000u, 100u);
    push(1u); push(kCapContIdStream477); push(7u);
    push(0x08001011u); push(8u); push(1u); push(0x0b001001u); /* cap = PP */
    push(0x08001012u); push(4u); push(1u);                    /* pos = STREAM */
    push(0x08001013u); push(4u); push(0x2000u);               /* PERIDOT_F482_ALIGN_FLUSH_DIAG: stack = 8192 (stock 0xe0000004) */
    push(0x08001014u); push(4u); push(2u);                    /* domain = ADSP */
    push(0x08001174u); push(4u); push(1u);                    /* frame_size_mode = 1 */
    push(0x080010cbu); push(4u); push(0xFFFFFFFFu);           /* heap = default */
    push(0x0800124du); push(4u); push(1u);                    /* voting = 1 */
    pad8();

    /* PERIDOT_F484_PCM_ENC_LOOPBACK: stock Capture STREAM chain PCM_CONV -> PCM_ENC -> RD_SH_MEM_EP */
    pushParamHdr(kGprDstApm, 0x08001002u, 40u);
    push(1u); push(kCapSgIdStream477); push(kCapContIdStream477); push(3u);
    push(kMidPcmConv); push(kCapIidPcmConv477);
    push(kMidPcmEnc484); push(kCapIidPcmEnc484);
    push(kMidRdShmEp477); push(kCapIidRdShmEp477);
    pad8();

    pushParamHdr(kGprDstApm, 0x08001003u, 76u);
    push(3u);
    push(kCapIidPcmConv477); push(1u); push(0x08001015u); push(8u); push(1u); push(1u); /* in=1, out=1 */
    push(kCapIidPcmEnc484);  push(1u); push(0x08001015u); push(8u); push(1u); push(1u); /* in=1, out=1 */
    push(kCapIidRdShmEp477); push(1u); push(0x08001015u); push(8u); push(1u); push(0u); /* in=1, out=0 */
    pad8();

    pushParamHdr(kGprDstApm, 0x08001004u, 36u);
    push(2u);
    push(kCapIidPcmConv477); push(1u); push(kCapIidPcmEnc484);  push(2u);
    push(kCapIidPcmEnc484);  push(1u); push(kCapIidRdShmEp477); push(2u);
    pad8();

    const uint32_t totalBytes = n * 4u;
    w[0] = gprVerSize(totalBytes);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = kTokCapOpen1_477;
    w[5] = kOpApmGraphOpen;
    w[9] = totalBytes - 40u;

    const uint32_t prev = __atomic_load_n(&gWcd472.capAckSeq, __ATOMIC_ACQUIRE);
    if (peridot_adsp_send(gGprCh, w, totalBytes) != 0) { if (outSt) *outSt = 0xDEAD0010u; return false; }
    return waitCapAck477(prev, kTokCapOpen1_477, outSt) && (*outSt == 0u);
}

bool sendCapGraphOpen2_477(uint32_t *outSt) {
    /* PERIDOT_F478_CAP_GRAPH_FIX: DEVICE SG 0xb0000012 (CODEC_DMA_SOURCE 0x07001024) + inter-SG link */
    uint32_t w[128];
    bzero(w, sizeof(w));
    uint32_t n = 10u;
    auto push = [&](uint32_t v) { w[n++] = v; };
    auto pushParamHdr = [&](uint32_t miid, uint32_t pid, uint32_t sz) {
        w[n++] = miid; w[n++] = pid; w[n++] = sz; w[n++] = 0u;
    };
    auto pad8 = [&]() { if (n & 1u) w[n++] = 0u; };

    pushParamHdr(kGprDstApm, 0x08001001u, 48u);
    push(1u); push(kCapSgIdDevice477); push(3u);
    push(0x0800100eu); push(4u); push(1u);          /* PERIDOT_F485_RXTX_PCMENC_BISECT: perf_mode = LOW_LATENCY */
    push(0x0800100fu); push(4u); push(1u);          /* direction = TX */
    push(0x08001010u); push(4u); push(0xFFFFFFFFu); /* scenario = default (device) */
    pad8();

    pushParamHdr(kGprDstApm, 0x08001000u, 100u);
    push(1u); push(kCapContIdDevice477); push(7u);
    push(0x08001011u); push(8u); push(1u); push(0x0b001001u); /* cap = PP */
    push(0x08001012u); push(4u); push(4u);                    /* pos = DEVICE */
    push(0x08001013u); push(4u); push(0x2000u);               /* stack = 8192 (stock ACDB) */
    push(0x08001014u); push(4u); push(2u);                    /* domain = ADSP */
    push(0x08001174u); push(4u); push(kApmContHeapDefault481); /* PERIDOT_F481_FSGEN_HEAP1: APM_CONTAINER_PROP_ID_HEAP_ID = 1 (DEFAULT, non-island) */
    push(0x080010cbu); push(4u); push(0xFFFFFFFFu);           /* heap = default */
    push(0x0800124du); push(4u); push(1u);                    /* voting = 1 */
    pad8();

    pushParamHdr(kGprDstApm, 0x08001002u, 24u);
    push(1u); push(kCapSgIdDevice477); push(kCapContIdDevice477); push(1u);
    push(kMidCodecDmaSrc477); push(kCapIidCodecDma477);
    pad8();

    pushParamHdr(kGprDstApm, 0x08001003u, 28u);
    push(1u);
    push(kCapIidCodecDma477); push(1u); push(0x08001015u); push(8u); push(0u); push(1u); /* in=0, out=1 */
    pad8();

    pushParamHdr(kGprDstApm, 0x08001004u, 20u);
    push(1u);
    push(kCapIidCodecDma477); push(1u); push(kCapIidPcmConv477); push(2u); /* inter-SG link */
    pad8();

    const uint32_t totalBytes = n * 4u;
    w[0] = gprVerSize(totalBytes);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = kTokCapOpen2_477;
    w[5] = kOpApmGraphOpen;
    w[9] = totalBytes - 40u;

    const uint32_t prev = __atomic_load_n(&gWcd472.capAckSeq, __ATOMIC_ACQUIRE);
    if (peridot_adsp_send(gGprCh, w, totalBytes) != 0) { if (outSt) *outSt = 0xDEAD0011u; return false; }
    return waitCapAck477(prev, kTokCapOpen2_477, outSt) && (*outSt == 0u);
}

bool sendCapSetCfgOne478(uint32_t idx, uint32_t *outSt) {
    uint32_t w[32];
    bzero(w, sizeof(w));
    uint32_t n = 10u;
    auto push = [&](uint32_t v) { w[n++] = v; };
    auto pushParamHdr = [&](uint32_t miid, uint32_t pid, uint32_t sz) {
        w[n++] = miid; w[n++] = pid; w[n++] = sz; w[n++] = 0u;
    };
    auto pad8 = [&]() { if (n & 1u) w[n++] = 0u; };

    switch (idx) {
    case 0u:
        /* HW_EP_MF_CFG (0x08001017, 12B): 48kHz, 16-bit, 2ch, data_format=1 */
        pushParamHdr(kCapIidCodecDma477, 0x08001017u, 12u);
        push(48000u);
        push((2u << 16u) | 16u);
        push(1u);
        pad8();
        break;
    case 1u:
        /* HW_EP_FRAME_SIZE_FACTOR (0x08001018, 4B): 1 */
        pushParamHdr(kCapIidCodecDma477, 0x08001018u, 4u);
        push(1u);
        pad8();
        break;
    case 2u:
        /* PERIDOT_F485_RXTX_PCMENC_BISECT: CODEC_DMA-LPAIF_RXTX-TX-3 ({1, 4, 0x06} DEC1|DEC2) + proven PCM_ENCODER */
        pushParamHdr(kCapIidCodecDma477, kPidCodecDmaIntf477, 12u);
        push(1u);
        push(4u);
        push(kCapCodecDmaChMask480);
        pad8();
        break;
    case 3u:
        /* PERIDOT_F494_FIX_108A_PCMFMT_CRASH: stock ACDB 0x0800108A (2B): 0 avoids adsp.b39@0xb05d898c malloc(4) OOB */
        pushParamHdr(kCapIidCodecDma477, kPidHwEpAlign482, 2u);
        push(0u);
        pad8();
        break;
    case 4u:
        /* PARAM_ID_HW_EP_POWER_MODE_CFG (0x08001176, 4B): 0u (stock ACDB) */
        pushParamHdr(kCapIidCodecDma477, kPidHwEpPowerMode480, 4u);
        push(0u);
        pad8();
        break;
    case 5u:
        /* PERIDOT_F494_FIX_108A_PCMFMT_CRASH: proven f484 PCM_CONVERTER 30B 0x08001008 (interleaved=3 DEINTERLEAVED_UNPACKED) */
        pushParamHdr(kCapIidPcmConv477, 0x08001008u, 30u);
        push(1u);          /* DATA_FORMAT_FIXED_POINT */
        push(0x09001000u); /* MEDIA_FMT_ID_PCM */
        push(18u);         /* payload_size */
        push(0x00010010u); /* bit_width=16, alignment=LSB(1) */
        push(0x000F0010u); /* bps=16, q_factor=15 */
        push(pcmOutFmtIntlWord484(3u)); /* endianness=1(LE), interleaved=3 */
        push(0x00020000u); /* num_channels=2 */
        push(0x00000201u); /* ch_map = [1, 2] */
        pad8();
        break;
    case 6u:
        /* PERIDOT_F494_FIX_108A_PCMFMT_CRASH: proven f484 PCM_ENCODER 30B 0x08001008 (interleaved=1 PCM_INTERLEAVED) */
        pushParamHdr(kCapIidPcmEnc484, 0x08001008u, 30u);
        push(1u);          /* DATA_FORMAT_FIXED_POINT */
        push(0x09001000u); /* MEDIA_FMT_ID_PCM */
        push(18u);         /* payload_size */
        push(0x00010010u); /* bit_width=16, alignment=LSB(1) */
        push(0x000F0010u); /* bps=16, q_factor=15 */
        push(pcmOutFmtIntlWord484(1u)); /* endianness=1(LE), interleaved=1 */
        push(0x00020000u); /* num_channels=2 */
        push(0x00000201u); /* ch_map = [1, 2] */
        pad8();
        break;
    case 7u:
        /* RD_SH_MEM_CFG (0x08001007, 8B): {0, 0} */
        pushParamHdr(kCapIidRdShmEp477, kPidRdShmCfg477, 8u);
        push(0u);
        push(0u);
        pad8();
        break;
    default:
        return false;
    }

    const uint32_t tok = (kTokCapSetCfg477 + 0x0Du) + idx; /* 0xF4770010..0xF4770017 */
    const uint32_t totalBytes = n * 4u;
    w[0] = gprVerSize(totalBytes);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = tok;
    w[5] = kOpApmSetCfg;
    w[9] = totalBytes - 40u;

    const uint32_t prev = __atomic_load_n(&gWcd472.capAckSeq, __ATOMIC_ACQUIRE);
    if (peridot_adsp_send(gGprCh, w, totalBytes) != 0) {
        if (outSt) *outSt = capCfgErrPack478(idx, 0xDEADu);
        return false;
    }
    uint32_t st = 0u;
    if (!waitCapAck477(prev, tok, &st) || st != 0u) {
        if (outSt) *outSt = capCfgErrPack478(idx, st);
        return false;
    }
    return true;
}

bool sendCapSetCfg477(uint32_t *outSt) {
    for (uint32_t idx = 0u; idx < 8u; ++idx) {
        if (!sendCapSetCfgOne478(idx, outSt)) return false;
    }
    if (outSt) *outSt = 0u;
    return true;
}

bool sendCapSgCmd477(uint32_t opcode, uint32_t tok, uint32_t *outSt) {
    uint32_t w[18];
    bzero(w, sizeof(w));
    w[10] = kGprDstApm;
    w[11] = 0x08001005u;
    w[12] = 12u;
    w[13] = 0u;
    w[14] = 2u;
    w[15] = kCapSgIdStream477;
    w[16] = kCapSgIdDevice477;
    w[17] = 0u;
    w[0] = gprVerSize(72u);
    w[1] = 0x00000302u;
    w[2] = kGprSrcApm;
    w[3] = kGprDstApm;
    w[4] = tok;
    w[5] = opcode;
    w[9] = 32u;

    const uint32_t prev = __atomic_load_n(&gWcd472.capAckSeq, __ATOMIC_ACQUIRE);
    if (peridot_adsp_send(gGprCh, w, 72u) != 0) { if (outSt) *outSt = 0xDEAD0013u; return false; }
    return waitCapAck477(prev, tok, outSt) && (*outSt == 0u);
}

bool submitCapReadBuf477(uint32_t slot) {
    if (!gGprCh || !gDspMemHandle || slot >= kCapDmaNumSlots477) return false;
    uint32_t pkt[14];
    bzero(pkt, sizeof(pkt));
    pkt[0] = gprVerSize(56u);
    pkt[1] = 0x00000302u;
    pkt[2] = kGprSrcCapData477;
    pkt[3] = kCapIidRdShmEp477;
    pkt[4] = kTokCapDataBase477 + slot;
    pkt[5] = kOpRdShmDataBufV2_477;
    pkt[6] = static_cast<uint32_t>(kAudioIovaBase + kCapDmaOffset477 + slot * kCapDmaSlotStride477);
    pkt[7] = gDmaAddrMswCur;
    pkt[8] = gDspMemHandle;
    pkt[9] = kCapReadBytes477;
    if (peridot_adsp_send(gGprCh, pkt, 56u) == 0) {
        __atomic_fetch_add(&gWcd472.capSubmitted, 1u, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}

void wcdProbeStep8_477() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 8u;
    if (!S.wcdDevNum) { S.result = 0x81u; return; }
    PhysWin472 sw = {};
    if (!winMap472(sw, 0x06D30000ull, 0x7000u)) { S.result = 0x82u; return; }
    const uint8_t dev = static_cast<uint8_t>(S.wcdDevNum);
    bool ok = true;
    /* 1. wcd937x_init_reg (disassembled from wcd937x_dlkm.ko @ 0x4978..0x4b98) */
    uint8_t r_cd = 0u, r_c0 = 0u, r_c1 = 0u;
    ok &= swrmReadReg472(sw.va, dev, 0x34CDu, &r_cd);
    ok &= swrmReadReg472(sw.va, dev, 0x34C0u, &r_c0);
    ok &= swrmReadReg472(sw.va, dev, 0x34C1u, &r_c1);
    uint8_t trim = static_cast<uint8_t>(r_cd & 0x0Fu);
    if (r_c0 != 2u && r_c1 <= 9u) trim = 0x0Eu;
    ok &= swrmUpdateBits477(sw.va, dev, 0x3103u, 0x0Eu, trim);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3103u, 0x80u, 0x80u);
    IOSleep(1);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3103u, 0x40u, 0x40u);
    IOSleep(1);
    ok &= swrmUpdateBits477(sw.va, dev, 0x312Au, 0x10u, 0x00u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3029u, 0xF0u, 0x80u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3001u, 0x80u, 0x80u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3001u, 0x40u, 0x40u);
    IOSleep(10);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3001u, 0x40u, 0x00u);
    ok &= swrmWriteReg477(sw.va, dev, 0x306Bu, 0xFAu);
    ok &= swrmWriteReg477(sw.va, dev, 0x306Eu, 0xFAu);
    ok &= swrmWriteReg477(sw.va, dev, 0x3071u, 0xFAu);
    ok &= swrmUpdateBits477(sw.va, dev, 0x306Cu, 0x38u, 0x00u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x306Fu, 0x38u, 0x00u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3072u, 0x38u, 0x00u);
    if (r_c0 == 1u) {
        ok &= swrmUpdateBits477(sw.va, dev, 0x3029u, 0xF0u, 0xB0u);
    } else if (r_c0 == 2u) {
        ok &= swrmUpdateBits477(sw.va, dev, 0x3133u, 0x1Fu, 0x04u);
        ok &= swrmUpdateBits477(sw.va, dev, 0x3136u, 0x1Fu, 0x04u);
        ok &= swrmUpdateBits477(sw.va, dev, 0x3029u, 0xF0u, 0xB0u);
        ok &= swrmUpdateBits477(sw.va, dev, 0x3132u, 0xF0u, 0x50u);
    }
    /* 2. MICBIAS1 = 2750 mV (0x23) ENABLE (wcd937x_micbias_control @ 0x39c..0x40c) */
    ok &= swrmUpdateBits477(sw.va, dev, 0x3022u, 0x3Fu, 0x23u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3409u, 0xF0u, 0xF0u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3408u, 0x10u, 0x10u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x306Cu, 0x01u, 0x01u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x306Fu, 0x01u, 0x01u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3072u, 0x01u, 0x01u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3022u, 0xC0u, 0x40u);
    /* PERIDOT_F522_DUALMIC_AEC: MICBIAS3 = 2750 mV (0x23) ENABLE for Top NC Mic (AMIC3/ADC3) */
    ok &= swrmUpdateBits477(sw.va, dev, 0x3025u, 0x3Fu, 0x23u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3025u, 0xC0u, 0x40u);
    IOSleep(2);
    /* 3. AMIC1 / ADC1 ENABLE (wcd937x_codec_enable_adc + wcd937x_enable_req) */
    ok &= swrmUpdateBits477(sw.va, dev, 0x3409u, 0x80u, 0x80u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3408u, 0x08u, 0x08u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3408u, 0x10u, 0x10u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3457u, 0x02u, 0x02u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3457u, 0x01u, 0x00u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x300Fu, 0x40u, 0x40u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3011u, 0x40u, 0x40u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3409u, 0x70u, 0x70u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x300Eu, 0x1Fu, 0x08u); /* ADC1 Volume = 8 */
    ok &= swrmUpdateBits477(sw.va, dev, 0x300Eu, 0x80u, 0x80u); /* ADC1 EN */
    ok &= swrmUpdateBits477(sw.va, dev, 0x300Fu, 0x40u, 0x00u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x300Fu, 0x80u, 0x80u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3010u, 0x1Fu, 0x08u); /* PERIDOT_F522_DUALMIC_AEC: ADC3 Volume = 8 (stock top-mic) */
    ok &= swrmUpdateBits477(sw.va, dev, 0x3010u, 0x80u, 0x80u);
    ok &= swrmUpdateBits477(sw.va, dev, 0x3011u, 0x40u, 0x00u); /* STAGE1G_DUALMIC_UNMUTE_GAIN: clear ADC3 TX_CH_HOLD (stock wcd937x_event_notify 0x4d68) */
    IOSleep(2);
    /* Readback */
    (void)swrmReadReg472(sw.va, dev, 0x3103u, &S.wcdR3103);
    (void)swrmReadReg472(sw.va, dev, 0x3001u, &S.wcdR3001);
    (void)swrmReadReg472(sw.va, dev, 0x3022u, &S.wcdR3022);
    (void)swrmReadReg472(sw.va, dev, 0x300Eu, &S.wcdR300e);
    (void)swrmReadReg472(sw.va, dev, 0x300Fu, &S.wcdR300f);
    (void)swrmReadReg472(sw.va, dev, 0x3010u, &S.wcdR3010);
    winUnmap472(sw);
    S.wcdAnaRc = ok ? 0 : -1;
    S.completedStep = 8u;
    S.result = ok ? 0x08u : 0x83u;
}

void wcdProbeStep9_477() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 9u;
    if (!S.wcdDevNum) { S.result = 0x91u; return; }
    PhysWin472 sw = {}, va = {}, tx = {};
    if (!winMap472(sw, 0x06D30000ull, 0x7000u)) { S.result = 0x92u; return; }
    if (!winMap472(va, 0x06D44000ull, 0x1000u)) { winUnmap472(sw); S.result = 0x93u; return; }
    if (!winMap472(tx, 0x06AE0000ull, 0x1000u)) { winUnmap472(va); winUnmap472(sw); S.result = 0x94u; return; }

    const uint8_t dev = static_cast<uint8_t>(S.wcdDevNum);
    const uint32_t curBank = mmioRd(sw.va, 0x104Cu) & 1u;
    const uint32_t nextBank = curBank ^ 1u;
    S.swrBankBefore = curBank;
    const uint16_t slvBankOff = static_cast<uint16_t>(nextBank * 0x10u);
    const uint32_t mBase = 0x1200u + nextBank * 0x40u;

    /* 1. Prepare broadcast for inactive bank (swrm_slvdev_datapath_control @ 0x4298..0x42c4) */
    (void)swrmWriteReg477(sw.va, 0x0Fu, swrmBcastBankReg477(curBank), 0x01u);

    /* 2. Slave DP1 (dev=S.wcdDevNum, ch0, si=3, off1=1, off2=0, lane=0) */
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x120u + slvBankOff), 0x01u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x122u + slvBankOff), 0x03u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x123u + slvBankOff), 0x00u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x124u + slvBankOff), 0x01u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x125u + slvBankOff), 0x00u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x128u + slvBankOff), 0x00u);
    /* PERIDOT_F523_SWR_DP2_OFF3: Slave DP2 (cols=2 frame -> odd slots 3,7,11..99 in Col 1, zero Col 0 control collision) */
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x220u + slvBankOff), 0x02u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x222u + slvBankOff), 0x03u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x223u + slvBankOff), 0x00u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x224u + slvBankOff), 0x03u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x225u + slvBankOff), 0x00u);
    (void)swrmWriteReg477(sw.va, dev, static_cast<uint16_t>(0x228u + slvBankOff), 0x00u);

    /* 3. Master DP2 (port=2, 0x1200 + bank*0x40 -> SWR_MIC0) */
    const uint32_t dp2Val = swrmPackDp2Ctrl477(0x01u, 0x00u, 0x01u, 0x03u);
    mmioWr(sw.va, swrmDp2CtrlOff477(nextBank), dp2Val);
    mmioWr(sw.va, mBase + 0x3Cu, 0x00000000u);
    mmioWr(sw.va, mBase + 0x28u, 0x00000000u);
    /* PERIDOT_F522_DUALMIC_AEC: Master DP3 (port=3, 0x1300 + bank*0x40 -> SWR_MIC5) */
    const uint32_t mBase3 = 0x1300u + nextBank * 0x40u;
    const uint32_t dp3Val = swrmPackDp2Ctrl477(0x02u, 0x00u, 0x03u, 0x03u);
    mmioWr(sw.va, mBase3 + 0x24u, dp3Val);
    mmioWr(sw.va, mBase3 + 0x3Cu, 0x00000000u);
    mmioWr(sw.va, mBase3 + 0x28u, 0x00000000u);

    /* 4. FrameCtrl + Bank Switch */
    const uint32_t curFrame = mmioRd(sw.va, swrmFrameCtrlOff477(curBank));
    const uint32_t nextFrame = mmioRd(sw.va, swrmFrameCtrlOff477(nextBank));
    const uint32_t sspBits = ((curFrame & 0xFFFFF800u) != 0u) ? (curFrame & 0xFFFFF800u) : (nextFrame & 0xFFFFF800u);
    mmioWr(sw.va, swrmFrameCtrlOff477(nextBank), sspBits | (1u << 3u) | 0u);
    (void)swrmWriteReg477(sw.va, 0x0Fu, swrmBcastFrameReg477(nextBank), 0x08u);

    S.swrSwitched = 0u;
    for (uint32_t i = 0u; i < 20u; ++i) {
        S.swrBankAfter = mmioRd(sw.va, 0x104Cu) & 1u;
        if (S.swrBankAfter == nextBank) { S.swrSwitched = 1u; break; }
        IOSleep(1);
    }
    S.swrDp2Ctrl = mmioRd(sw.va, swrmDp2CtrlOff477(nextBank));

    /* PERIDOT_F481_FSGEN_HEAP1: stock DTBO lpass-cdc-clk-rsc-mngr qcom,fs-gen-sequence (va-macro @ 0x06D44000) */
    mmioWr(va.va, 0x000u, (mmioRd(va.va, 0x000u) & ~0x01u) | 0x01u);
    mmioWr(va.va, 0x004u, (mmioRd(va.va, 0x004u) & ~0x03u) | 0x03u);
    IOSleep(1);
    mmioWr(va.va, 0x004u, (mmioRd(va.va, 0x004u) & ~0x03u) | 0x01u);
    mmioWr(va.va, 0x080u, (mmioRd(va.va, 0x080u) & ~0x02u) | 0x02u);

    /* 5. PERIDOT_F480_CHMASK6_DEC2: va_macro & tx_macro init registers from stock disassembly */
    mmioWr(va.va, 0x0D0u, (mmioRd(va.va, 0x0D0u) & ~0xEEu) | 0xCCu);
    mmioWr(va.va, 0x0D4u, (mmioRd(va.va, 0x0D4u) & ~0xEEu) | 0xCCu);
    mmioWr(va.va, 0x0D8u, (mmioRd(va.va, 0x0D8u) & ~0xEEu) | 0xCCu);
    mmioWr(tx.va, 0x42Cu, (mmioRd(tx.va, 0x42Cu) & ~0x3Fu) | 0x0Au);

    /* TX_MACRO @ 0x06AE0000: MCLK + FS_CNT_RESET pulse (f491) + DEC0 (compat) + DEC1/DEC2 (stock 0x06) -> SWR_MIC0 (PERIDOT_F516_MIC_GAIN_12DB: +12dB) */
    mmioWr(tx.va, 0x000u, mmioRd(tx.va, 0x000u) | 0x01u);
    mmioWr(tx.va, 0x004u, (mmioRd(tx.va, 0x004u) & ~0x03u) | 0x03u);
    IOSleep(1);
    mmioWr(tx.va, 0x004u, (mmioRd(tx.va, 0x004u) & ~0x03u) | 0x01u);
    mmioWr(va.va, 0x094u, mmioRd(va.va, 0x094u) & ~0x80u); /* put_dec_enum 0x3094 clear */

    /* PERIDOT_F485_RXTX_PCMENC_BISECT: stock TX_PATH_RESET (bit 6) pulse on TX_MACRO DEC0/1/2 */
    mmioWr(tx.va, 0x400u, mmioRd(tx.va, 0x400u) | 0x40u);
    mmioWr(tx.va, 0x480u, mmioRd(tx.va, 0x480u) | 0x40u);
    mmioWr(tx.va, 0x500u, mmioRd(tx.va, 0x500u) | 0x40u);
    IOSleep(1);
    mmioWr(tx.va, 0x400u, mmioRd(tx.va, 0x400u) & ~0x40u);
    mmioWr(tx.va, 0x480u, mmioRd(tx.va, 0x480u) & ~0x40u);
    mmioWr(tx.va, 0x500u, mmioRd(tx.va, 0x500u) & ~0x40u);

    /* DEC0 (kept for compatibility) */
    mmioWr(tx.va, 0x100u, (mmioRd(tx.va, 0x100u) & ~0x0Fu) | 0x01u); /* SWR_MIC0 */
    mmioWr(tx.va, 0x104u, (mmioRd(tx.va, 0x104u) & ~0x03u) | 0x01u); /* SWR_MIC */
    mmioWr(tx.va, 0x404u, vaTxPathCfg489(mmioRd(tx.va, 0x404u)));
    mmioWr(tx.va, 0x400u, (mmioRd(tx.va, 0x400u) & ~0x3Fu) | 0x34u); /* mute+clk+48k */
    mmioWr(tx.va, 0x418u, mmioRd(tx.va, 0x418u) & ~0x01u);
    mmioWr(tx.va, 0x40Cu, 0x03u); /* PERIDOT_F521_MIC_GAIN_3DB: +3 dB (was +12 dB) */

    /* DEC1 (stock peridot main-mic bit 1) */
    mmioWr(tx.va, 0x108u, (mmioRd(tx.va, 0x108u) & ~0x0Fu) | 0x01u); /* SWR_MIC0 */
    mmioWr(tx.va, 0x10Cu, (mmioRd(tx.va, 0x10Cu) & ~0x03u) | 0x01u); /* SWR_MIC */
    mmioWr(tx.va, 0x484u, vaTxPathCfg489(mmioRd(tx.va, 0x484u)));
    mmioWr(tx.va, 0x480u, (mmioRd(tx.va, 0x480u) & ~0x3Fu) | 0x34u);
    mmioWr(tx.va, 0x498u, mmioRd(tx.va, 0x498u) & ~0x03u); /* clear HPF/mute_ctl bits 1:0 */
    mmioWr(tx.va, 0x48Cu, 0x03u); /* PERIDOT_F521_MIC_GAIN_3DB: +3 dB (was +12 dB) */

    /* DEC2 (stock peridot main-mic bit 2) */
    mmioWr(tx.va, 0x110u, (mmioRd(tx.va, 0x110u) & ~0x0Fu) | 0x06u); /* PERIDOT_F522_DUALMIC_AEC: SWR_MIC5 (Top NC Mic AMIC3) */
    mmioWr(tx.va, 0x114u, (mmioRd(tx.va, 0x114u) & ~0x03u) | 0x01u); /* SWR_MIC */
    mmioWr(tx.va, 0x504u, vaTxPathCfg489(mmioRd(tx.va, 0x504u)));
    mmioWr(tx.va, 0x500u, (mmioRd(tx.va, 0x500u) & ~0x3Fu) | 0x34u);
    mmioWr(tx.va, 0x518u, mmioRd(tx.va, 0x518u) & ~0x03u); /* clear HPF/mute_ctl bits 1:0 */
    mmioWr(tx.va, 0x50Cu, 0x03u); /* PERIDOT_F521_MIC_GAIN_3DB: +3 dB (was +12 dB) */

    /* PERIDOT_F489_VA_TX0_TDM_SLAVE_PREFL: stock VA_MACRO TX_PATH_RESET (bit 6 0x40) pulse */
    mmioWr(va.va, 0x400u, mmioRd(va.va, 0x400u) | 0x40u);
    mmioWr(va.va, 0x480u, mmioRd(va.va, 0x480u) | 0x40u);
    IOSleep(1);
    mmioWr(va.va, 0x400u, mmioRd(va.va, 0x400u) & ~0x40u);
    mmioWr(va.va, 0x480u, mmioRd(va.va, 0x480u) & ~0x40u);

    /* PERIDOT_F483_VA_TX0_CAPTURE: VA_MACRO DEC0/DEC1 -> SWR_MIC0 (+3dB, 48kHz) + HPF reset pulse */
    mmioWr(va.va, 0x100u, (mmioRd(va.va, 0x100u) & ~0x0Fu) | 0x01u); /* VA_SMIC_MUX0 = SWR_MIC0 */
    mmioWr(va.va, 0x104u, (mmioRd(va.va, 0x104u) & ~0x03u) | 0x01u); /* VA_DEC0_MUX  = SWR_MIC */
    mmioWr(va.va, 0x404u, vaTxPathCfg489(mmioRd(va.va, 0x404u)));    /* mask=0x60 val=0x40 | 0x80 */
    mmioWr(va.va, 0x400u, (mmioRd(va.va, 0x400u) & ~0x3Fu) | 0x34u); /* mute+clk+48k */
    mmioWr(va.va, 0x418u, (mmioRd(va.va, 0x418u) & ~0x03u) | 0x03u); /* HPF reset+en */
    mmioWr(va.va, 0x40Cu, 0x03u);                                    /* PERIDOT_F521_MIC_GAIN_3DB: +3 dB (was +12 dB) */

    mmioWr(va.va, 0x108u, (mmioRd(va.va, 0x108u) & ~0x0Fu) | 0x06u); /* PERIDOT_F522_DUALMIC_AEC: VA_SMIC_MUX1 = SWR_MIC5 */
    mmioWr(va.va, 0x10Cu, (mmioRd(va.va, 0x10Cu) & ~0x03u) | 0x01u); /* VA_DEC1_MUX  = SWR_MIC */
    mmioWr(va.va, 0x484u, vaTxPathCfg489(mmioRd(va.va, 0x484u)));    /* mask=0x60 val=0x40 | 0x80 */
    mmioWr(va.va, 0x480u, (mmioRd(va.va, 0x480u) & ~0x3Fu) | 0x34u); /* mute+clk+48k */
    mmioWr(va.va, 0x498u, (mmioRd(va.va, 0x498u) & ~0x03u) | 0x03u); /* HPF reset+en */
    mmioWr(va.va, 0x48Cu, 0x03u);                                    /* PERIDOT_F521_MIC_GAIN_3DB: +3 dB (was +12 dB) */

    /* Also apply stock HPF reset pulse on TX_MACRO DEC0/1/2 */
    mmioWr(tx.va, 0x418u, (mmioRd(tx.va, 0x418u) & ~0x03u) | 0x03u);
    mmioWr(tx.va, 0x498u, (mmioRd(tx.va, 0x498u) & ~0x03u) | 0x03u);
    mmioWr(tx.va, 0x518u, (mmioRd(tx.va, 0x518u) & ~0x03u) | 0x03u);
    IOSleep(1);
    mmioWr(va.va, 0x418u, (mmioRd(va.va, 0x418u) & ~0x03u) | 0x01u);
    mmioWr(va.va, 0x498u, (mmioRd(va.va, 0x498u) & ~0x03u) | 0x01u);
    mmioWr(tx.va, 0x418u, (mmioRd(tx.va, 0x418u) & ~0x03u) | 0x01u);
    mmioWr(tx.va, 0x498u, (mmioRd(tx.va, 0x498u) & ~0x03u) | 0x01u);
    mmioWr(tx.va, 0x518u, (mmioRd(tx.va, 0x518u) & ~0x03u) | 0x01u);

    IOSleep(2);
    /* PERIDOT_F493_TX_CLKEN_UNMUTE: bit 5 = TX_CLK_EN (keep 1), bit 4 = TX_PGA_MUTE (clear to 0) -> 0x24 */
    mmioWr(tx.va, 0x400u, txPathUnmute493(mmioRd(tx.va, 0x400u))); /* unmute DEC0, keep TX_CLK_EN */
    mmioWr(tx.va, 0x480u, txPathUnmute493(mmioRd(tx.va, 0x480u))); /* unmute DEC1, keep TX_CLK_EN */
    mmioWr(tx.va, 0x500u, txPathUnmute493(mmioRd(tx.va, 0x500u))); /* unmute DEC2, keep TX_CLK_EN */
    mmioWr(va.va, 0x400u, txPathUnmute493(mmioRd(va.va, 0x400u))); /* unmute VA_DEC0, keep TX_CLK_EN */
    mmioWr(va.va, 0x480u, txPathUnmute493(mmioRd(va.va, 0x480u))); /* unmute VA_DEC1, keep TX_CLK_EN */

    S.txPathCtl0 = mmioRd(tx.va, 0x400u);
    S.txPathCtl1 = mmioRd(tx.va, 0x480u);
    S.txPathCtl2 = mmioRd(tx.va, 0x500u);
    S.txTop42c   = mmioRd(tx.va, 0x42Cu);
    S.txMac0_486  = mmioRd(tx.va, 0x000u);
    S.txMac4_486  = mmioRd(tx.va, 0x004u);
    S.txMac80_491 = mmioRd(tx.va, 0x080u);
    S.vaSwr8_491  = mmioRd(va.va, 0x008u);
    S.vaReg94_491 = mmioRd(va.va, 0x094u);
    S.vaRegC0_492  = mmioRd(va.va, 0x0C0u);
    S.vaCfg404_492 = mmioRd(va.va, 0x404u);
    S.vaHpf418_492 = mmioRd(va.va, 0x418u);
    S.txCfg404_492 = mmioRd(tx.va, 0x404u);
    S.txCfg484_492 = mmioRd(tx.va, 0x484u);
    S.txHpf418_492 = mmioRd(tx.va, 0x418u);
    S.vaInitD0   = mmioRd(va.va, 0x0D0u);
    S.vaFs000    = mmioRd(va.va, 0x000u);
    S.vaFs004    = mmioRd(va.va, 0x004u);
    S.vaFs080    = mmioRd(va.va, 0x080u);
    S.vaDec0Ctl483  = mmioRd(va.va, 0x400u);
    S.vaDec1Ctl483  = mmioRd(va.va, 0x480u);
    S.vaSmic0_483   = mmioRd(va.va, 0x100u);
    S.vaDecMux0_483 = mmioRd(va.va, 0x104u);
    S.txSmic0 = mmioRd(tx.va, 0x100u);
    S.txSmic1 = mmioRd(tx.va, 0x108u);
    S.txDec0 = mmioRd(tx.va, 0x104u);
    S.txDec1 = mmioRd(tx.va, 0x10Cu);

    winUnmap472(tx);
    winUnmap472(va);
    winUnmap472(sw);
    S.completedStep = 9u;
    S.result = 0x09u;
}

void wcdProbeStep10_477() {
    WcdProbeState472 &S = gWcd472;
    S.stage = 10u;
    if (!gGprCh || __atomic_load_n(&gSpfReady, __ATOMIC_ACQUIRE) == 0) {
        S.result = 0xA0u;
        return;
    }
    /* PERIDOT_F479_SRCPORT_DIAG: non-blocking rx_core_tx_clk (0x312) PRM vote for LPAIF_RXTX domain */
    if (!S.rxTxClkSent) {
        S.rxTxClkSent = sendCoreClkVote473(kClkIdRxTxCore479, kTokPrmRxTxClk479, 0u) ? 1u : 0u;
        if (S.rxTxClkSent) {
            for (uint32_t i = 0u; i < 40u; ++i) {
                if (__atomic_load_n(&S.rxTxClkDone, __ATOMIC_ACQUIRE) != 0u) break;
                IOSleep(5);
            }
        }
    }
    /* PERIDOT_F482_ALIGN_FLUSH_DIAG: non-blocking kLpassCoreDcodec (2u) PRM vote */
    if (!S.core2Sent482) {
        S.core2St482 = 0xFFu;
        __atomic_store_n(&S.core2Done482, 0u, __ATOMIC_RELEASE);
        S.core2Sent482 = sendPrmCoreReq(kLpassCoreDcodec, kTokPrmCore2_482) ? 1u : 0u;
        if (S.core2Sent482) {
            for (uint32_t i = 0u; i < 40u; ++i) {
                if (__atomic_load_n(&S.core2Done482, __ATOMIC_ACQUIRE) != 0u) break;
                IOSleep(5);
            }
        }
    }
    if (__atomic_load_n(&gDspMemHandle, __ATOMIC_ACQUIRE) == 0u || gDmaVirt == nullptr) {
        (void)sendApmShmMap();
        for (uint32_t i = 0u; i < 100u; ++i) {
            if (__atomic_load_n(&gDspMemHandle, __ATOMIC_ACQUIRE) != 0u && gDmaVirt != nullptr) break;
            IOSleep(5);
        }
    }
    S.capMemHandle = __atomic_load_n(&gDspMemHandle, __ATOMIC_ACQUIRE);
    if (S.capMemHandle == 0u || gDmaVirt == nullptr) {
        S.result = 0xA1u;
        return;
    }
    if (S.capGraphState == 0u) {
        if (!sendCapGraphOpen1_477(&S.capOpen1St)) { S.capGraphState = 0x81u; S.result = 0xA2u; return; }
        if (!sendCapGraphOpen2_477(&S.capOpen2St)) { S.capGraphState = 0x82u; S.result = 0xA3u; return; }
        if (!sendCapSetCfg477(&S.capCfgSt))        { S.capGraphState = 0x83u; S.result = 0xA4u; return; }
        if (!sendCapSgCmd477(kOpApmGraphPrepare, kTokCapPrep477, &S.capPrepSt))   { S.capGraphState = 0x84u; S.result = 0xA5u; return; }
        if (!sendCapSgCmd477(kOpApmGraphStart,   kTokCapStart477, &S.capStartSt)) { S.capGraphState = 0x85u; S.result = 0xA6u; return; }
        S.capGraphState = 1u;
    }

    if (S.capGraphState == 1u) {
        /* Reset per-window capture stats and clear capture DMA area (0xAF408000..0xAF40BFFF) */
        __atomic_store_n(&S.capWinDone, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&S.capSubmitted, 0u, __ATOMIC_RELEASE);
        S.capNz0 = 0u; S.capNz1 = 0u;
        S.capPeak0 = 0u; S.capPeak1 = 0u;
        S.capSumSq0 = 0u; S.capSumSq1 = 0u;
        S.capCnt0 = 0u; S.capCnt1 = 0u;
        S.capRms0 = 0u; S.capRms1 = 0u;
        bzero(S.capSampleHead, sizeof(S.capSampleHead));
        bzero(const_cast<uint8_t *>(gDmaVirt + kCapDmaOffset477), kCapDmaNumSlots477 * kCapDmaSlotStride477);
        __asm__ volatile("dsb sy" ::: "memory");

        const int32_t gd0 = __atomic_load_n(&native_audio_hw_stats[2], __ATOMIC_RELAXED);
        __atomic_store_n(&S.capActive, 1u, __ATOMIC_RELEASE);
        for (uint32_t slot = 0u; slot < kCapDmaNumSlots477; ++slot) {
            (void)submitCapReadBuf477(slot);
        }
        for (uint32_t i = 0u; i < 80u; ++i) {
            if (__atomic_load_n(&S.capWinDone, __ATOMIC_ACQUIRE) >= kCapWinTarget477) break;
            IOSleep(10);
        }
        __atomic_store_n(&S.capActive, 0u, __ATOMIC_RELEASE);
        const int32_t gd1 = __atomic_load_n(&native_audio_hw_stats[2], __ATOMIC_RELAXED);
        S.capGprDelta = static_cast<uint32_t>(gd1 - gd0);
        if (__atomic_load_n(&S.capWinDone, __ATOMIC_ACQUIRE) == 0u && S.capDiagDone482 == 0u) {
            S.capDiagDone482 = 1u;
            const uint32_t d0 = __atomic_load_n(&S.capDoneCnt, __ATOMIC_ACQUIRE);
            const uint32_t a0 = __atomic_load_n(&S.capRxAnyCnt, __ATOMIC_ACQUIRE);
            const int32_t  g0 = __atomic_load_n(&native_audio_hw_stats[2], __ATOMIC_RELAXED);
            (void)sendCapSgCmd477(kOpApmGraphStop482,  kTokCapStop482,  &S.capStopSt482);
            (void)sendCapSgCmd477(kOpApmGraphFlush482, kTokCapFlush482, &S.capFlushSt482);
            IOSleep(50);
            const uint32_t d1 = __atomic_load_n(&S.capDoneCnt, __ATOMIC_ACQUIRE);
            const uint32_t a1 = __atomic_load_n(&S.capRxAnyCnt, __ATOMIC_ACQUIRE);
            const int32_t  g1 = __atomic_load_n(&native_audio_hw_stats[2], __ATOMIC_RELAXED);
            S.capFlushDone482 = d1 - d0;
            S.capFlushAny482  = a1 - a0;
            S.capFlushGd482   = static_cast<uint32_t>(g1 - g0);
            /* Close main capture graph to release LPAIF_RXTX TX3 before bisecting */
            (void)sendCapSgCmd477(kOpApmGraphClose, kTokCapClose486, &S.capRestartSt482);
            S.capGraphState = 2u;
            if ((S.capStopSt482 == 0xDEAD0001u || S.capRestartSt482 == 0xDEAD0001u) && S.adspCrash494[0] == '\0') {
                uint32_t csz = 0u;
                volatile uint8_t *cp = peridot_qcom_smem_find_global(423u, &csz);
                (void)sanitizeCrashText494(cp, csz, S.adspCrash494, sizeof(S.adspCrash494));
            }
        }
    }
    /* PERIDOT_F492_EARLY_VOTE_TXCFG_BISECT: vote only valid DTBO ext clocks (exclude 0x309/0x30D/0x308) */
    if (!S.extClkSent486) {
        S.extClkSent486 = 1u;
        const uint32_t extIds[3] = { kClkIdRxCore486, kClkIdWsaTx487, kClkIdRxMclk2_487 };
        const uint32_t extHz[3]  = { 22579200u, 19200000u, 19200000u };
        S.extClkSt486[3] = 0u;
        for (uint32_t c = 0u; c < 3u; ++c) {
            S.extClkSt486[c] = 0xFFu;
            __atomic_store_n(&S.extClkDone486[c], 0u, __ATOMIC_RELEASE);
            if (!dtboExtClkValid492(extIds[c])) {
                S.extClkSt486[c] = 0xEEu;
                continue;
            }
            if (sendClkVoteFreq486(extIds[c], extHz[c], kTokPrmExtBase486 + c)) {
                for (uint32_t i = 0u; i < 30u; ++i) {
                    if (__atomic_load_n(&S.extClkDone486[c], __ATOMIC_ACQUIRE) != 0u) break;
                    IOSleep(5);
                }
                if (__atomic_load_n(&S.extClkDone486[c], __ATOMIC_ACQUIRE) == 0u) {
                    break;
                }
            } else {
                S.extClkSt486[c] = 0xDDu;
            }
        }
    }
    if (__atomic_load_n(&S.capWinDone, __ATOMIC_ACQUIRE) == 0u) {
        /* PERIDOT_F492_EARLY_VOTE_TXCFG_BISECT: clean FS_GEN / FS_CNT_RESET pulse after all clocks ready */
        PhysWin472 va = {}, tx = {};
        const bool vaOk = winMap472(va, 0x06D44000ull, 0x1000u);
        const bool txOk = winMap472(tx, 0x06AE0000ull, 0x1000u);
        if (vaOk && txOk) {
            mmioWr(va.va, 0x004u, (mmioRd(va.va, 0x004u) & ~0x03u) | 0x03u);
            mmioWr(tx.va, 0x004u, (mmioRd(tx.va, 0x004u) & ~0x03u) | 0x03u);
            IOSleep(1);
            mmioWr(va.va, 0x004u, (mmioRd(va.va, 0x004u) & ~0x03u) | 0x01u);
            mmioWr(va.va, 0x080u, mmioRd(va.va, 0x080u) | 0x02u);
            mmioWr(tx.va, 0x004u, (mmioRd(tx.va, 0x004u) & ~0x03u) | 0x01u);
            IOSleep(1);
            S.vaFs000      = mmioRd(va.va, 0x000u);
            S.vaFs004      = mmioRd(va.va, 0x004u);
            S.vaFs080      = mmioRd(va.va, 0x080u);
            S.txMac0_486   = mmioRd(tx.va, 0x000u);
            S.txMac4_486   = mmioRd(tx.va, 0x004u);
            S.vaRegC0_492  = mmioRd(va.va, 0x0C0u);
            S.vaCfg404_492 = mmioRd(va.va, 0x404u);
            S.vaHpf418_492 = mmioRd(va.va, 0x418u);
            S.txCfg404_492 = mmioRd(tx.va, 0x404u);
            S.txCfg484_492 = mmioRd(tx.va, 0x484u);
            S.txHpf418_492 = mmioRd(tx.va, 0x418u);
        }
        if (txOk) winUnmap472(tx);
        if (vaOk) winUnmap472(va);
    }
    S.completedStep = 10u;
    S.result = 0x0Au;
}

void wcdProbeServe472() {
    if (!__atomic_load_n(&gWcd472.reqPending, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&gWcd472.inFlight, 1u, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&gWcd472.reqPending, 0u, __ATOMIC_RELEASE);
    const uint32_t target = wcdNextStep477(gWcd472.completedStep);
    gWcd472.runs += 1u;
    gWcd472.lastStep = target;
    switch (target) {
    case 1u:  wcdProbeStep1_475();  break;
    case 2u:  wcdProbeStep2_475();  break;
    case 3u:  wcdProbeStep3_475();  break;
    case 4u:  wcdProbeStep4_475();  break;
    case 5u:  wcdProbeStep5_475();  break;
    case 6u:  wcdProbeStep6_475();  break;
    case 7u:  wcdProbeStep7_475();  break;
    case 8u:  wcdProbeStep8_477();  break;
    case 9u:  wcdProbeStep9_477();  break;
    case 10u: wcdProbeStep10_477(); break;
    default: break;
    }
    __atomic_store_n(&gWcd472.inFlight, 0u, __ATOMIC_RELEASE);
}

/* STAGE1C_SPK_TX_GAIN: adjust 24-bit HW decimator gain BEFORE 16-bit PCM quantization.
 * Guarded by completedStep >= 9u so TX_MACRO/VA_MACRO MMIO is never touched before clocks are voted.
 * STAGE1G_DUALMIC_UNMUTE_GAIN: also update WCD9375 analog PGA (Bot=0dB/Top=+6dB in Mode 2),
 * apply asymmetric digital gains (Bot=-16dB, Top=-12dB), and enforce ADC3 0x3011 bit6=0. */
void applyTxMicGainForRoute(uint32_t routeMode) {
    if (gWcd472.completedStep < 9u) return;
    const uint32_t gBotDig = txBotDigGainReg1g(routeMode);
    const uint32_t gTopDig = txTopDigGainReg1g(routeMode);
    const uint8_t  gBotAna = wcdBotAnaGain1g(routeMode);
    const uint8_t  gTopAna = wcdTopAnaGain1g(routeMode);
    PhysWin472 tx = {}, va = {}, sw = {};
    uint32_t rb48 = 0u, rb50 = 0u, rbVa = 0u;
    uint8_t r0e = 0u, r10 = 0u, r11 = 0u;
    if (winMap472(tx, 0x06AE0000ull, 0x1000u)) {
        mmioWr(tx.va, 0x40Cu, gBotDig);
        mmioWr(tx.va, 0x48Cu, gBotDig);
        mmioWr(tx.va, 0x50Cu, gTopDig);
        rb48 = mmioRd(tx.va, 0x48Cu) & 0xFFu;
        rb50 = mmioRd(tx.va, 0x50Cu) & 0xFFu;
        gTxMicGainLast = rb48;
        winUnmap472(tx);
    }
    if (winMap472(va, 0x06D44000ull, 0x1000u)) {
        mmioWr(va.va, 0x40Cu, gBotDig);
        mmioWr(va.va, 0x48Cu, gTopDig);
        rbVa = mmioRd(va.va, 0x40Cu) & 0xFFu;
        winUnmap472(va);
    }
    if (gWcd472.wcdDevNum != 0u && winMap472(sw, 0x06D30000ull, 0x7000u)) {
        const uint8_t dev = static_cast<uint8_t>(gWcd472.wcdDevNum);
        (void)swrmUpdateBits477(sw.va, dev, 0x300Eu, 0x1Fu, gBotAna);
        (void)swrmUpdateBits477(sw.va, dev, 0x3010u, 0x1Fu, gTopAna);
        (void)swrmUpdateBits477(sw.va, dev, 0x3011u, 0x40u, 0x00u);
        (void)swrmReadReg472(sw.va, dev, 0x300Eu, &r0e);
        (void)swrmReadReg472(sw.va, dev, 0x3010u, &r10);
        (void)swrmReadReg472(sw.va, dev, 0x3011u, &r11);
        winUnmap472(sw);
    }
    if (routeMode == 2u) {
        gAec1d.m2Tx48c = rb48;
        gAec1d.m2Tx50c = rb50;
        gAec1d.m2Va40c = rbVa;
        gAecM2Adc0e_1g = r0e;
        gAecM2Adc10_1g = r10;
        gAecM2Adc11_1g = r11;
    }
    __atomic_fetch_add(&gTxMicGainSetCnt, 1u, __ATOMIC_RELAXED);
}

/* PERIDOT_F495_HAL_MIC_CAPTURE: demand-driven continuous capture graph lifecycle */
void capStreamServe495() {
    WcdProbeState472 &S = gWcd472;
    const uint32_t req = __atomic_load_n(&S.capStreamReq495, __ATOMIC_ACQUIRE);
    const uint32_t act = __atomic_load_n(&S.capStreamActive495, __ATOMIC_ACQUIRE);
    const uint32_t action = capStreamAction495(req, act);
    if (action == 0u) return;
    if (!gGprCh || !__atomic_load_n(&gGprUp, __ATOMIC_ACQUIRE) || !__atomic_load_n(&gSpfReady, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&S.inFlight, 1u, __ATOMIC_ACQ_REL)) return;
    if (action == 1u) {
        if (S.inStatePtr495) __atomic_store_n(S.inStatePtr495, 1u, __ATOMIC_RELEASE);
        /* Idempotent one-shot WCD9375/SWR/TX_MACRO/VA_MACRO bringup (Steps 1..9) */
        while (S.completedStep < 9u) {
            const uint32_t step = S.completedStep + 1u;
            S.lastStep = step;
            switch (step) {
            case 1u: wcdProbeStep1_475(); break;
            case 2u: wcdProbeStep2_475(); break;
            case 3u: wcdProbeStep3_475(); break;
            case 4u: wcdProbeStep4_475(); break;
            case 5u: wcdProbeStep5_475(); break;
            case 6u: wcdProbeStep6_475(); break;
            case 7u: wcdProbeStep7_475(); break;
            case 8u: wcdProbeStep8_477(); break;
            case 9u: wcdProbeStep9_477(); break;
            default: break;
            }
            if (S.completedStep != step) {
                __atomic_store_n(&S.capStreamReq495, 0u, __ATOMIC_RELEASE);
                if (S.inStatePtr495) __atomic_store_n(S.inStatePtr495, 3u, __ATOMIC_RELEASE);
                __atomic_store_n(&S.inFlight, 0u, __ATOMIC_RELEASE);
                return;
            }
        }
        if (__atomic_load_n(&gDspMemHandle, __ATOMIC_ACQUIRE) == 0u || gDmaVirt == nullptr) {
            (void)sendApmShmMap();
            for (uint32_t i = 0u; i < 100u; ++i) {
                if (__atomic_load_n(&gDspMemHandle, __ATOMIC_ACQUIRE) != 0u && gDmaVirt != nullptr) break;
                IOSleep(5);
            }
        }
        S.capMemHandle = __atomic_load_n(&gDspMemHandle, __ATOMIC_ACQUIRE);
        if (S.capMemHandle == 0u || gDmaVirt == nullptr) {
            __atomic_store_n(&S.capStreamReq495, 0u, __ATOMIC_RELEASE);
            if (S.inStatePtr495) __atomic_store_n(S.inStatePtr495, 3u, __ATOMIC_RELEASE);
            __atomic_store_n(&S.inFlight, 0u, __ATOMIC_RELEASE);
            return;
        }
        if (S.capGraphState == 2u) S.capGraphState = 0u;
        if (S.capGraphState == 0u) {
            bool ok = sendCapGraphOpen1_477(&S.capOpen1St) &&
                      sendCapGraphOpen2_477(&S.capOpen2St) &&
                      sendCapSetCfg477(&S.capCfgSt) &&
                      sendCapSgCmd477(kOpApmGraphPrepare, kTokCapPrep477, &S.capPrepSt) &&
                      sendCapSgCmd477(kOpApmGraphStart, kTokCapStart477, &S.capStartSt);
            if (!ok) {
                uint32_t ign = 0u;
                (void)sendCapSgCmd477(kOpApmGraphClose, kTokCapClose486, &ign);
                S.capGraphState = 0u;
                __atomic_store_n(&S.capStreamReq495, 0u, __ATOMIC_RELEASE);
                if (S.inStatePtr495) __atomic_store_n(S.inStatePtr495, 3u, __ATOMIC_RELEASE);
                __atomic_store_n(&S.inFlight, 0u, __ATOMIC_RELEASE);
                return;
            }
            S.capGraphState = 1u;
        }
        applyTxMicGainForRoute(__atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE));
        bzero(const_cast<uint8_t *>(gDmaVirt + kCapDmaOffset477), kCapDmaNumSlots477 * kCapDmaSlotStride477);
        __asm__ volatile("dsb sy" ::: "memory");
        S.capStreamPeak495 = 0u;
        S.capStreamStarts495 += 1u;
        __atomic_store_n(&S.capStreamActive495, 1u, __ATOMIC_RELEASE);
        for (uint32_t slot = 0u; slot < kCapDmaNumSlots477; ++slot) {
            (void)submitCapReadBuf477(slot);
        }
        if (S.inStatePtr495) __atomic_store_n(S.inStatePtr495, 2u, __ATOMIC_RELEASE);
    } else if (action == 2u) {
        __atomic_store_n(&S.capStreamActive495, 0u, __ATOMIC_RELEASE);
        applyTxMicGainForRoute(0u);
        if (S.capGraphState == 1u) {
            (void)sendCapSgCmd477(kOpApmGraphStop482, kTokCapStop482, &S.capStopSt482);
            (void)sendCapSgCmd477(kOpApmGraphFlush482, kTokCapFlush482, &S.capFlushSt482);
            IOSleep(20);
            (void)sendCapSgCmd477(kOpApmGraphClose, kTokCapClose486, &S.capRestartSt482);
            S.capGraphState = 0u;
        }
        S.capStreamStops495 += 1u;
        if (S.inStatePtr495) __atomic_store_n(S.inStatePtr495, 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&S.inFlight, 0u, __ATOMIC_RELEASE);
}

} // namespace

extern "C" void peridot_audioreach_feed_pcm(const int16_t *frames, uint32_t frameCount) {
    if (!frames || frameCount == 0u || !gPcmFifo || !gFifoLock) return;
    IOSimpleLockLock(gFifoLock);
    uint32_t wr = __atomic_load_n(&gPcmFifoWr, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&gPcmFifoRd, __ATOMIC_ACQUIRE);
    uint32_t freeSpace = kPcmFifoFrames - (wr - rd);
    if (frameCount > freeSpace) frameCount = freeSpace;
    for (uint32_t i = 0; i < frameCount; ++i) {
        uint32_t idx = ((wr + i) & kPcmFifoMask) * 2u;
        gPcmFifo[idx]      = frames[i * 2u];
        gPcmFifo[idx + 1u] = frames[i * 2u + 1u];
    }
    uint32_t newWr = wr + frameCount;
    uint32_t newRd = rd;
    bool trimFired1f = false;
    const bool capActive = (__atomic_load_n(&gWcd472.capStreamActive495, __ATOMIC_ACQUIRE) != 0u ||
                            __atomic_load_n(&gWcd472.capStreamReq495, __ATOMIC_ACQUIRE) != 0u);
    if (capActive) {
        const uint32_t inf1e = aecPopSlots1e(__atomic_load_n(&gDspInflightMask, __ATOMIC_ACQUIRE));
        const uint32_t drop1e = aecCalcTrimDrop1e(newWr - rd, inf1e, kAecTotalTarget1e, kAecTotalMax1e);
        if (drop1e > 0u) {
            newRd = rd + drop1e;
            __atomic_store_n(&gPcmFifoRd, newRd, __ATOMIC_RELEASE);
            gAecTrimCnt1e += 1u;
            gAecTrimFrames1e += drop1e;
            trimFired1f = true;
        }
    }
    __atomic_store_n(&gPcmFifoWr, newWr, __ATOMIC_RELEASE);
    IOSimpleLockUnlock(gFifoLock);
    {
        const uint64_t nowMs1d = mach_absolute_time() / 19200ULL;
        if (trimFired1f && __atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE) == 2u) {
            aecRecordTrimTime1f(static_cast<uint32_t>(nowMs1d), gAecM2StartMs1f, gAecTrimFirstMs1f, gAecTrimLastMs1f);
        }
        aecFeedPlayBins1d(gAec1d, frames, frameCount, nowMs1d);
        if (__atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE) == 2u) {
            const uint32_t fifoUsed = newWr - newRd;
            const uint32_t inf = countBitsSlots(__atomic_load_n(&gDspInflightMask, __ATOMIC_ACQUIRE));
            if (gAec1d.fifoSamples == 0u) {
                gAec1d.fifoMin = fifoUsed;
                gAec1d.fifoMax = fifoUsed;
                gAec1d.infMin = inf;
                gAec1d.infMax = inf;
            } else {
                if (fifoUsed < gAec1d.fifoMin) gAec1d.fifoMin = fifoUsed;
                if (fifoUsed > gAec1d.fifoMax) gAec1d.fifoMax = fifoUsed;
                if (inf < gAec1d.infMin) gAec1d.infMin = inf;
                if (inf > gAec1d.infMax) gAec1d.infMax = inf;
            }
            gAec1d.fifoSamples += 1u;
        }
    }
    __atomic_fetch_add(&native_audio_dsp_stats[14], frameCount, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gDspState, __ATOMIC_ACQUIRE) >= 8u &&
        __atomic_load_n(&gDspState, __ATOMIC_ACQUIRE) < 0x80u &&
        __atomic_load_n(&gAmpUnmuted, __ATOMIC_ACQUIRE)) {
        while (trySubmitNextDmaSlot(false)) {}
    }
}

extern "C" void peridot_audioreach_prewarm(void) {
    __atomic_store_n(&gPrewarmReq, 1u, __ATOMIC_RELEASE);
}

extern "C" void peridot_audioreach_flush(void) {
    __atomic_store_n(&gFlushPending, 1u, __ATOMIC_RELEASE);
}

extern "C" uint32_t peridot_audioreach_fifo_free(void) {
    if (!gPcmFifo) return 0u;
    uint32_t wr = __atomic_load_n(&gPcmFifoWr, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&gPcmFifoRd, __ATOMIC_ACQUIRE);
    uint32_t used = wr - rd;
    return (used < kPcmFifoFrames) ? (kPcmFifoFrames - used) : 0u;
}

extern "C" void peridot_audioreach_trigger_tone(uint32_t durationMs) {
    if (durationMs == 0u) durationMs = 1000u;
    if (durationMs > 5000u) durationMs = 5000u;
    __atomic_store_n(&gToneGain, 1u, __ATOMIC_RELEASE);
    uint32_t frames = durationMs * 48u;
    __atomic_store_n(&gToneFramesLeft, frames, __ATOMIC_RELEASE);
    native_audio_dsp_stats[11] = (native_audio_dsp_stats[11] & 0xFFFF0000u) | (durationMs & 0xFFFFu);
}

extern "C" void peridot_audioreach_trigger_tone_loud(uint32_t durationMs) {
    if (durationMs == 0u) durationMs = 1000u;
    if (durationMs > 5000u) durationMs = 5000u;
    __atomic_store_n(&gToneGain, 3u, __ATOMIC_RELEASE);
    uint32_t frames = durationMs * 48u;
    __atomic_store_n(&gToneFramesLeft, frames, __ATOMIC_RELEASE);
    native_audio_dsp_stats[11] = (native_audio_dsp_stats[11] & 0xFFFF0000u) | (durationMs & 0xFFFFu);
}

extern "C" uint32_t peridot_audioreach_cycle_tdm(void) {
    uint32_t nxt = (__atomic_load_n(&gTdmMode, __ATOMIC_ACQUIRE) + 1u) % 8u;
    __atomic_store_n(&gTdmMode, nxt, __ATOMIC_RELEASE);
    gTdmReopenTick = 0u;
    __atomic_store_n(&gTdmReopenReq, 1u, __ATOMIC_RELEASE);
    return nxt;
}

extern "C" uint32_t peridot_audioreach_cycle_amp_fmt(void) {
    /* Live 0ms AW88261 digital interface (0x04 polarity / 0x06 I2SCTRL) tuner:
     * 0: stock (04=3240, 06=34e8/38e8)
     * 1: 04 bit12 flip (2240)
     * 2: 04 bit13 flip (1240)
     * 3: 04 bit13:12 flip (0240)
     * 4: 06 I2SMD=01 LJ (35e8/39e8)
     * 5: 06 I2SMD=10 RJ (36e8/3ae8)
     * 6: 06 I2SFS=10 24b (34a8/38a8)
     * 7: 06 I2SFS=00 16b (3428/3828)
     * 8: 06 I2SBCK=11 128fs (34f8/38f8)
     */
    struct AmpFmtCfg { uint16_t r04; uint16_t r06L; uint16_t r06R; };
    static const AmpFmtCfg kFmts[9] = {
        { 0x3240u, 0x34e8u, 0x38e8u },
        { 0x2240u, 0x34e8u, 0x38e8u },
        { 0x1240u, 0x34e8u, 0x38e8u },
        { 0x0240u, 0x34e8u, 0x38e8u },
        { 0x3240u, 0x35e8u, 0x39e8u },
        { 0x3240u, 0x36e8u, 0x3ae8u },
        { 0x3240u, 0x34a8u, 0x38a8u },
        { 0x3240u, 0x3428u, 0x3828u },
        { 0x3240u, 0x34f8u, 0x38f8u },
    };
    uint32_t nxt = (__atomic_load_n(&gAmpFmtMode, __ATOMIC_ACQUIRE) + 1u) % 9u;
    __atomic_store_n(&gAmpFmtMode, nxt, __ATOMIC_RELEASE);
    volatile uint8_t *se = gSeVirt;
    if (se && gAmpPresentMask) {
        uint32_t err = 0;
        uint16_t r04 = __atomic_load_n(&gAmpUnmuted, __ATOMIC_ACQUIRE) ? kFmts[nxt].r04 : 0x3343u;
        if (gAmpPresentMask & 1u) {
            geniI2cWriteBe16(se, 0x34u, 0x06u, kFmts[nxt].r06L, &err);
            if (__atomic_load_n(&gAmpUnmuted, __ATOMIC_ACQUIRE)) geniI2cWriteBe16(se, 0x34u, 0x04u, r04, &err);
        }
        if (gAmpPresentMask & 2u) {
            geniI2cWriteBe16(se, gAmpAddr1, 0x06u, kFmts[nxt].r06R, &err);
            if (__atomic_load_n(&gAmpUnmuted, __ATOMIC_ACQUIRE)) geniI2cWriteBe16(se, gAmpAddr1, 0x04u, r04, &err);
        }
    }
    return nxt;
}

extern "C" void peridot_audioreach_trigger_silence(uint32_t durationMs) {
    if (durationMs == 0u) durationMs = 2000u;
    if (durationMs > 5000u) durationMs = 5000u;
    __atomic_store_n(&gToneFramesLeft, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSilenceFramesLeft, durationMs * 48u, __ATOMIC_RELEASE);
}

extern "C" void peridot_audioreach_reset_audio(void) {
    __atomic_store_n(&gTdmMode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gChanMode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGainMult, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gLayoutMode, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPcmConvMode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBclkAttr, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAmpFmtMode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAmpR04Override, 0u, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&gPcmGeomMode, 0u, __ATOMIC_ACQ_REL) != 0u) {
        __atomic_store_n(&gBclkReapplyReq, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gToneFramesLeft, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSilenceFramesLeft, 0u, __ATOMIC_RELEASE);
    volatile uint8_t *se = gSeVirt;
    if (se && gAmpPresentMask) {
        uint32_t err = 0;
        if (gAmpPresentMask & 1u) {
            geniI2cWriteBe16(se, 0x34u, 0x05u, 0x1011u, &err);
            geniI2cWriteBe16(se, 0x34u, 0x06u, 0x34e8u, &err);
        }
        if (gAmpPresentMask & 2u) {
            geniI2cWriteBe16(se, gAmpAddr1, 0x05u, 0x0011u, &err);
            geniI2cWriteBe16(se, gAmpAddr1, 0x06u, 0x38e8u, &err);
        }
    }
    __atomic_store_n(&gDspInflightMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
    native_audio_dsp_stats[15] = 0u;
    gTdmReopenTick = 0u;
    __atomic_store_n(&gTdmReopenReq, 1u, __ATOMIC_RELEASE);
}

extern "C" uint32_t peridot_audioreach_cycle_pcm_geom(void) {
    uint32_t nxt = (__atomic_load_n(&gPcmGeomMode, __ATOMIC_ACQUIRE) + 1u) % 7u;
    __atomic_store_n(&gPcmGeomMode, nxt, __ATOMIC_RELEASE);
    __atomic_store_n(&gBclkReapplyReq, 1u, __ATOMIC_RELEASE);
    gTdmReopenTick = 0u;
    __atomic_store_n(&gTdmReopenReq, 1u, __ATOMIC_RELEASE);
    return nxt;
}

extern "C" int peridot_audioreach_write_amp_reg(uint32_t mask, uint8_t reg, uint16_t val, uint16_t *rbL, uint16_t *rbR) {
    if (rbL) *rbL = 0xFFFFu;
    if (rbR) *rbR = 0xFFFFu;
    volatile uint8_t *se = gSeVirt;
    if (!se || !gAmpPresentMask) return -1;
    uint32_t err = 0;
    int ok = 0;
    if (reg == 0x04u && (mask & 3u) == 3u) {
        __atomic_store_n(&gAmpR04Override, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    }
    if ((mask & 1u) && (gAmpPresentMask & 1u)) {
        if (geniI2cWriteBe16(se, 0x34u, reg, val, &err)) ++ok;
        if (rbL) geniI2cReadBe16(se, 0x34u, reg, rbL, &err);
    }
    if ((mask & 2u) && (gAmpPresentMask & 2u)) {
        if (geniI2cWriteBe16(se, gAmpAddr1, reg, val, &err)) ++ok;
        if (rbR) geniI2cReadBe16(se, gAmpAddr1, reg, rbR, &err);
    }
    return ok;
}

extern "C" uint32_t peridot_audioreach_cycle_chan(void) {
    uint32_t nxt = (__atomic_load_n(&gChanMode, __ATOMIC_ACQUIRE) + 1u) % 5u;
    __atomic_store_n(&gChanMode, nxt, __ATOMIC_RELEASE);
    return nxt;
}

extern "C" uint32_t peridot_audioreach_cycle_gain(void) {
    uint32_t nxt = (__atomic_load_n(&gPcmConvMode, __ATOMIC_ACQUIRE) + 1u) & 7u;
    __atomic_store_n(&gPcmConvMode, nxt, __ATOMIC_RELEASE);
    gTdmReopenTick = 0u;
    __atomic_store_n(&gTdmReopenReq, 1u, __ATOMIC_RELEASE);
    return nxt;
}

extern "C" uint32_t peridot_audioreach_cycle_bclk(void) {
    /* Cycle AW88261 hardware reg 0x05 attenuation safely (never touch PRM clock):
     * 0: stock -4.25dB (0x11), 1: -10dB (0x28), 2: -18dB (0x48), 3: 0dB (0x00)
     */
    static const uint16_t kVolVals[4] = { 0x0011u, 0x0020u, 0x0040u, 0x0058u };
    uint32_t nxt = (__atomic_load_n(&gBclkAttr, __ATOMIC_ACQUIRE) + 1u) & 3u;
    __atomic_store_n(&gBclkAttr, nxt, __ATOMIC_RELEASE);
    volatile uint8_t *se = gSeVirt;
    if (se && gAmpPresentMask) {
        uint32_t err = 0;
        uint16_t v = kVolVals[nxt];
        if (gAmpPresentMask & 1u) geniI2cWriteBe16(se, 0x34u, 0x05u, static_cast<uint16_t>(0x1000u | v), &err);
        if (gAmpPresentMask & 2u) geniI2cWriteBe16(se, gAmpAddr1, 0x05u, v, &err);
    }
    return nxt;
}

extern "C" void peridot_audioreach_dump_amps(uint16_t outL[8], uint16_t outR[8]) {
    static const uint8_t kRegs[8] = { 0x00u, 0x01u, 0x02u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u };
    for (int i = 0; i < 8; ++i) { outL[i] = 0xFFFFu; outR[i] = 0xFFFFu; }
    volatile uint8_t *se = gSeVirt;
    if (!se || !gAmpPresentMask) return;
    uint32_t err = 0;
    for (int i = 0; i < 8; ++i) {
        if (gAmpPresentMask & 1u) geniI2cReadBe16(se, 0x34u, kRegs[i], &outL[i], &err);
        if (gAmpPresentMask & 2u) geniI2cReadBe16(se, gAmpAddr1, kRegs[i], &outR[i], &err);
    }
}

extern "C" void peridot_audioreach_init(void) {
    if (!gFifoLock) gFifoLock = IOSimpleLockAlloc();
    if (!gDmaSubmitLock) gDmaSubmitLock = IOLockAlloc();
    if (gGprCh) return;
    static const PeridotAdspClient kClient = { gprStateCb, gprRecvCb };
    gGprCh = peridot_adsp_channel("adsp_apps", 512u, 20u, 0, &kClient, nullptr);
    native_audio_hw_stats[0] = gGprCh ? 1 : -1;
}

extern "C" void peridot_audioreach_poll(void) {
    ++gPollTicks;
    if (!gMainTlmmProbed && gPollTicks >= 20u) probeMainTlmmAudioPins();
    if (!gAmpProbed && gPollTicks >= 40u)      probeAw88261();

    if (!gGprCh) {
        if ((gPollTicks % 20u) == 0u) peridot_audioreach_init();
        return;
    }
    if (!__atomic_load_n(&gGprUp, __ATOMIC_ACQUIRE)) return;

    wcdProbeServe472(); /* PERIDOT_F472_WCD937X: no-op unless serial 'r' queued a probe */

    /* Step 1: Query APM SPF_STATE */
    if (!__atomic_load_n(&gSpfReady, __ATOMIC_ACQUIRE)) {
        if (gSpfSent < 5 && (gSpfSent == 0 || (gPollTicks % 10u) == 0u)) {
            GprHdr req;
            req.version_size = gprVerSize(sizeof(req));
            req.domain       = 0x00000302u;
            req.src_port     = kGprSrcApm;
            req.dst_port     = kGprDstApm;
            req.token        = 0xF2640001u + static_cast<uint32_t>(gSpfSent);
            req.opcode       = kOpApmGetSpf;
            if (peridot_adsp_send(gGprCh, &req, sizeof(req)) == 0) {
                gSpfSent = gSpfSent + 1;
                __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
            }
        }
        return;
    }

    capStreamServe495(); /* PERIDOT_F495_HAL_MIC_CAPTURE: no-op unless HAL requests capture */

    /* Step 2a/2b: LPASS Core MACRO + DCODEC PRM votes */
    if (!gPrmCore1Sent) {
        if (sendPrmCoreReq(kLpassCoreMacro, kTokPrmCore1)) { gPrmCore1Sent = 1; gCore1SentTick = gPollTicks; }
        return;
    }
    if (!gPrmCore2Sent && (__atomic_load_n(&gPrmCore1Done, __ATOMIC_ACQUIRE) || (gPollTicks - gCore1SentTick) >= 10u)) {
        if (sendPrmCoreReq(kLpassCoreDcodec, kTokPrmCore2)) { gPrmCore2Sent = 1; gCore2SentTick = gPollTicks; }
        return;
    }

    /* Step 2c: Vote stock DTBO va_core_clk (0x307 @ 19.2 MHz, non-fatal) */
    if (!gPrmVaClkSent && (__atomic_load_n(&gPrmCore2Done, __ATOMIC_ACQUIRE) || (gPollTicks - gCore2SentTick) >= 10u)) {
        PrmClkReqPkt pkt;
        bzero(&pkt, sizeof(pkt));
        pkt.hdr.version_size         = 0x00004c60u;
        pkt.hdr.domain               = 0x00000302u;
        pkt.hdr.src_port             = kGprSrcPrm;
        pkt.hdr.dst_port             = kGprDstPrm;
        pkt.hdr.token                = kTokPrmVaClk;
        pkt.hdr.opcode               = kOpPrmReqHwRsc;
        pkt.cmd.payload_size         = 0x00000024u;
        pkt.param.module_instance_id = kGprDstPrm;
        pkt.param.param_id           = kParamIdRscHwClk;
        pkt.param.param_size         = 20u;
        pkt.num_clock_id             = 1u;
        pkt.clock_id                 = kClkIdVaCore;
        pkt.clock_freq               = 19200000u;
        pkt.clock_attri              = 4u;
        pkt.clock_root               = 0u;
        if (peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0) {
            gPrmVaClkSent = 1;
            gVaClkSentTick = gPollTicks;
            __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        }
        return;
    }

    /* Step 3: Vote LPAIF_VA_IBIT clock (6.144 MHz = 48 kHz * 4 slots * 32-bit, matching stock ACDB TDM_INTF_CFG) */
    if (!gPrmClkSent && (__atomic_load_n(&gPrmVaClkDone, __ATOMIC_ACQUIRE) || (gPollTicks - gVaClkSentTick) >= 10u)) {
        PrmClkReqPkt pkt;
        bzero(&pkt, sizeof(pkt));
        pkt.hdr.version_size         = 0x00004c60u;
        pkt.hdr.domain               = 0x00000302u;
        pkt.hdr.src_port             = kGprSrcPrm;
        pkt.hdr.dst_port             = kGprDstPrm;
        pkt.hdr.token                = kTokPrmClk;
        pkt.hdr.opcode               = kOpPrmReqHwRsc;
        pkt.cmd.payload_size         = 0x00000024u;
        pkt.param.module_instance_id = kGprDstPrm;
        pkt.param.param_id           = kParamIdRscHwClk;
        pkt.param.param_size         = 20u;
        pkt.num_clock_id             = 1u;
        pkt.clock_id                 = kClkIdLpaifVaIbit;
        pkt.clock_freq               = 6144000u;
        pkt.clock_attri              = 4u; /* stock Peridot DTBO qcom,tdm-clk-attribute = 0x04 (INVERT_COUPLE_NO) */
        pkt.clock_root               = 0u;
        if (peridot_adsp_send(gGprCh, &pkt, sizeof(pkt)) == 0) {
            gPrmClkSent = 1;
            __atomic_fetch_add(&native_audio_hw_stats[1], 1, __ATOMIC_RELAXED);
        }
        return;
    }

    /* Wait for all 3 PRM votes AR_EOK before opening AudioReach TDM graph */
    if (__atomic_load_n(&gCore1St, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gCore2St, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gClkSt,   __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    if (native_audio_hw_stats[0] < 7) native_audio_hw_stats[0] = 7;

    /* Step 5..8: AudioReach TDM-LPAIF_VA-RX-PRIMARY Graph bring-up */
    uint32_t waitTok = __atomic_load_n(&gDspWaitTok, __ATOMIC_ACQUIRE);
    if (waitTok != 0u) {
        if (waitTok == kTokMediaFmt && (gPollTicks - gMediaFmtTick) >= 30u) {
            native_audio_dsp_stats[6] = 0xFEu;
            __atomic_store_n(&gDspState, 8u, __ATOMIC_RELEASE);
            native_audio_dsp_stats[0] = 8u;
            __atomic_store_n(&gDspWaitTok, 0u, __ATOMIC_RELEASE);
        } else {
            return;
        }
    }
    uint32_t st = __atomic_load_n(&gDspState, __ATOMIC_ACQUIRE);
    if (st == 0u) {
        configureLpiTdm1Pins();
        if (sendApmGraphOpen1()) { __atomic_store_n(&gDspState, 1u, __ATOMIC_RELEASE); native_audio_dsp_stats[0] = 1u; }
        return;
    }
    if (st == 2u) { sendApmGraphOpen2(); return; }
    if (st == 3u) { sendApmSetTdmCfgStep(); return; }
    if (st == 4u) {
        if (__atomic_load_n(&gDspMemHandle, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&gDspState, 5u, __ATOMIC_RELEASE);
            native_audio_dsp_stats[0] = 5u;
        } else {
            sendApmShmMap();
        }
        return;
    }
    if (st == 5u) { sendApmSgCmd(kOpApmGraphPrepare, kTokGraphPrep); return; }
    if (st == 6u) { sendApmSgCmd(kOpApmGraphStart, kTokGraphStart); return; }
    if (st == 7u) { sendWrShmMediaFmt(); return; }
    if (st == 10u) { sendApmSgCmd(kOpApmGraphClose, kTokGraphClose); return; }
    if (st >= 8u && st < 0x80u) {
        pumpDspPlayback();
    }
}

extern "C" void peridot_audioreach_probe_wcd937x(void) {
    if (__atomic_load_n(&gWcd472.inFlight, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&gWcd472.reqPending, 1u, __ATOMIC_RELEASE);
}

extern "C" uint32_t peridot_audioreach_wcd_status_text(char *out, uint32_t cap) {
    if (!out || cap < 64u) return 0u;
    const WcdProbeState472 &S = gWcd472;
    uint32_t pos = 0u;
#define F472_W(...) do { if (pos + 1u < cap) { int n_ = snprintf(out + pos, cap - pos, __VA_ARGS__); \
    if (n_ > 0) { uint32_t u_ = static_cast<uint32_t>(n_); pos += (u_ < cap - pos) ? u_ : (cap - pos - 1u); } } } while (0)
    F472_W("\r\nF472 WCD937X run=%u req=%u busy=%u res=0x%02x stage=%u\r\n",
           S.runs, S.reqPending, S.inFlight, S.result, S.stage);
    F472_W("F472 VRM ldob7=0x%x bobb1=0x%x rc=%d | TXCLK sent=%u done=%u root=%u st=0x%x st2=0x%x\r\n",
           S.ldob7Addr, S.bobb1Addr, S.vrmRc, S.txClkSent, S.txClkDone, S.txClkRoot, S.txClkSt, S.txClkSt2);
    F472_W("F473 VACLK sent=%u done=%u st=0x%x\r\n",
           S.vaClkSent, S.vaClkDone, S.vaClkSt);
    F472_W("F474 STEP done=%u last=%u\r\n",
           S.completedStep, S.lastStep);
    F472_W("F475 COREV2 sent=%u done=%u st=0x%x\r\n",
           S.coreV2Sent, S.coreV2Done, S.coreV2St);
    F472_W("F476 SWRCLK ctrl=0x%x rdy=0x%x int=0x%x fifo=0x%x\r\n",
           S.vaSwrCtrl, S.swrmReadyVal, S.swrmIntStat, S.swrmFifoStat);
    F472_W("F472 LPI rst=0x%x swr=%x/%x/%x/%x tlmm140wake=0x%x\r\n",
           S.lpiRstRb, S.lpiSwrRb[0], S.lpiSwrRb[1], S.lpiSwrRb[2], S.lpiSwrRb[3], S.tlmm140Wake);
    F472_W("F472 MAC vaMux=0x%x/0x%x vaMac=0x%x txMac=0x%x\r\n",
           S.vaMuxBefore, S.vaMuxAfter, S.vaMacroId, S.txMacroId);
    F472_W("F472 SWRM ver=0x%x cfg=0x%x ready=%u slvSt=0x%x n=%u wcdDev=%u\r\n",
           S.swrmVer, S.swrmCompCfg, S.swrmReady, S.slvStatus, S.slvCount, S.wcdDevNum);
    for (uint32_t i = 0; i < S.slvCount && i < 12u; ++i) {
        F472_W("F472 SLV dev=%u id=%04x%08x%s\r\n", S.slvDevNum[i], S.slvId2[i], S.slvId1[i],
               swrmMatchWcd937xTx472(S.slvId1[i], S.slvId2[i]) ? " <-WCD937x-TX" : "");
    }
    F472_W("F472 CHIP id=%02x%02x%02x%02x rc=%d%d%d%d efuse0=0x%x rc=%d variant=%u\r\n",
           S.chipId[0], S.chipId[1], S.chipId[2], S.chipId[3],
           S.chipIdRc[0] == 0 ? 0 : 1, S.chipIdRc[1] == 0 ? 0 : 1, S.chipIdRc[2] == 0 ? 0 : 1, S.chipIdRc[3] == 0 ? 0 : 1,
           S.efuse0, S.efuseRc, S.variant);
    F472_W("F477 WCD rc=%d r3103=0x%x r3001=0x%x r3022=0x%x r300e=0x%x r300f=0x%x r3010=0x%x\r\n",
           S.wcdAnaRc, S.wcdR3103, S.wcdR3001, S.wcdR3022, S.wcdR300e, S.wcdR300f, S.wcdR3010);
    F472_W("F477 SWRTX bank=%u->%u sw=%u dp2=0x%x tx0=0x%x tx1=0x%x smic=0x%x/%x dec=0x%x/%x\r\n",
           S.swrBankBefore, S.swrBankAfter, S.swrSwitched, S.swrDp2Ctrl,
           S.txPathCtl0, S.txPathCtl1, S.txSmic0, S.txSmic1, S.txDec0, S.txDec1);
    F472_W("F478 CAP g=0x%x o1=0x%x o2=0x%x cfg=0x%x pr=0x%x st=0x%x h=0x%x\r\n",
           S.capGraphState, S.capOpen1St, S.capOpen2St, S.capCfgSt, S.capPrepSt, S.capStartSt, S.capMemHandle);
    F472_W("F477 PCM done=%u err=%u sz=%u ch0[nz=%u pk=%u rms=%u] ch1[nz=%u pk=%u rms=%u]\r\n",
           S.capDoneCnt, S.capErrCnt, S.capLastSize,
           S.capNz0, S.capPeak0, S.capRms0, S.capNz1, S.capPeak1, S.capRms1);
    F472_W("F477 SMP %d %d %d %d %d %d %d %d\r\n",
           S.capSampleHead[0], S.capSampleHead[1], S.capSampleHead[2], S.capSampleHead[3],
           S.capSampleHead[4], S.capSampleHead[5], S.capSampleHead[6], S.capSampleHead[7]);
    F472_W("F483 RX clk=%u/%x c2=%x sub=%u any=%u dst=0x%x op=0x%x l=%u gd=%u fs=%x/%x/%x va=%x/%x/%x/%x\r\n",
           S.rxTxClkDone, S.rxTxClkSt, S.core2St482, S.capSubmitted, S.capRxAnyCnt, S.capRxLastDst,
           S.capRxLastOp, S.capRxLastLen, S.capGprDelta, S.vaFs000, S.vaFs004, S.vaFs080,
           S.vaDec0Ctl483, S.vaDec1Ctl483, S.vaSmic0_483, S.vaDecMux0_483);
    F472_W("F479 W05 %x %x %x %x %x %x\r\n",
           S.capRxW[0], S.capRxW[1], S.capRxW[2], S.capRxW[3], S.capRxW[4], S.capRxW[5]);
    F472_W("F482 FL st=%x/%x/%x d=%u a=%u g=%u\r\n",
           S.capStopSt482, S.capFlushSt482, S.capRestartSt482,
           S.capFlushDone482, S.capFlushAny482, S.capFlushGd482);
    F472_W("F495 TX m=%x/%x v=%x/%x/%x t=%x/%x/%x ec=%x/%x/%x\r\n",
           S.txMac0_486, S.txMac4_486,
           S.vaRegC0_492, S.vaCfg404_492, S.vaHpf418_492,
           S.txCfg404_492, S.txCfg484_492, S.txHpf418_492,
           S.extClkSt486[0], S.extClkSt486[1], S.extClkSt486[2]);
    F472_W("F521 AR g=3 dsp=%u/%x/%u wr=%u/%u\r\n",
           __atomic_load_n(&gDspState, __ATOMIC_RELAXED),
           __atomic_load_n(&gClkSt, __ATOMIC_RELAXED),
           __atomic_load_n(&gTdmCandIdx, __ATOMIC_RELAXED),
           __atomic_load_n(&native_audio_dsp_stats[8], __ATOMIC_RELAXED),
           __atomic_load_n(&native_audio_dsp_stats[9], __ATOMIC_RELAXED));
    if (S.capStreamStarts495 != 0u || S.capStreamReq495 != 0u) {
        F472_W("F495 IN st=%u/%u/%u fr=%llu pk=%u\r\n",
               S.capStreamReq495, S.capStreamActive495, S.capStreamStarts495,
               static_cast<unsigned long long>(S.capStreamFrames495), S.capStreamPeak495);
    }
    if (S.adspCrash494[0] != '\0') {
        F472_W("F495 CR %s\r\n", S.adspCrash494);
    }
#undef F472_W
    out[pos < cap ? pos : cap - 1u] = '\0';
    return pos;
}

/* PERIDOT_F495_HAL_MIC_CAPTURE: public continuous capture API for PeridotAudio IOService */
extern "C" void peridot_audioreach_bind_in_ring(int16_t *ring, uint32_t ringMask,
                                                volatile uint64_t *writeFramePtr,
                                                volatile uint32_t *statePtr) {
    gWcd472.inRing495 = ring;
    gWcd472.inRingMask495 = ringMask;
    gWcd472.inWrPtr495 = writeFramePtr;
    gWcd472.inStatePtr495 = statePtr;
}
extern "C" void peridot_audioreach_request_capture(uint32_t enable) {
    __atomic_store_n(&gWcd472.capStreamReq495, enable ? 1u : 0u, __ATOMIC_RELEASE);
}
extern "C" uint32_t peridot_audioreach_capture_state(void) {
    if (__atomic_load_n(&gWcd472.capStreamActive495, __ATOMIC_ACQUIRE) != 0u) return 2u;
    if (__atomic_load_n(&gWcd472.capStreamReq495, __ATOMIC_ACQUIRE) != 0u) return 1u;
    return 0u;
}
extern "C" uint32_t peridot_audioreach_route_diag(char *out, uint32_t cap) {
    if (!out || cap < 2u) return 0u;
    extern int ar_route_snprintf(char *buf, size_t size, const char *fmt, ...) __asm("_snprintf");
    const uint32_t prx = (&native_hid_prx_mode != nullptr)
        ? __atomic_load_n(&native_hid_prx_mode, __ATOMIC_ACQUIRE)
        : 99u;
    int n = ar_route_snprintf(
        out, static_cast<size_t>(cap),
        "AMP_ROUTE_PIN: cur=%u c0=%u c1=%u c2=%u last=%u->%u d0ctl=0x%04x d1vol=0x%04x cap=%u/%u prx=%u txg=0x%02x(%u)\r\n",
        static_cast<unsigned>(__atomic_load_n(&gAmpCurRcvMode, __ATOMIC_ACQUIRE)),
        static_cast<unsigned>(gAmpRouteCnt[0]),
        static_cast<unsigned>(gAmpRouteCnt[1]),
        static_cast<unsigned>(gAmpRouteCnt[2]),
        static_cast<unsigned>(gAmpRouteLastPrev),
        static_cast<unsigned>(gAmpRouteLastCur),
        static_cast<unsigned>(gAmpDev0CtlLast),
        static_cast<unsigned>(gAmpSpkGainLast),
        static_cast<unsigned>(__atomic_load_n(&gWcd472.capStreamReq495, __ATOMIC_ACQUIRE)),
        static_cast<unsigned>(__atomic_load_n(&gWcd472.capStreamActive495, __ATOMIC_ACQUIRE)),
        static_cast<unsigned>(prx),
        static_cast<unsigned>(gTxMicGainLast),
        static_cast<unsigned>(gTxMicGainSetCnt));
    if (n <= 0) return 0u;
    uint32_t used = (static_cast<uint32_t>(n) >= cap) ? (cap - 1u) : static_cast<uint32_t>(n);
    if (used + 2u < cap) {
        uint32_t lag0 = 0u, lag0b = 0u, lag1 = 0u, lag1b = 0u;
        int32_t r0 = 0, r0b = 0, r1 = 0, r1b = 0;
        aecComputeBestLag1d(gAec1d, false, &lag0, &r0, &lag0b, &r0b);
        aecComputeBestLag1d(gAec1d, true,  &lag1, &r1, &lag1b, &r1b);
        const uint32_t nb = gAec1d.nBins;
        const uint32_t avg0 = nb ? static_cast<uint32_t>((gAec1d.sumC0 << 4u) / nb) : 0u;
        const uint32_t avg1 = nb ? static_cast<uint32_t>((gAec1d.sumC1 << 4u) / nb) : 0u;
        const uint32_t rem = cap - used;
        const uint32_t wdDelta1f = (gAecM2WrDone1_1f >= gAecM2WrDone0_1f)
            ? (gAecM2WrDone1_1f - gAecM2WrDone0_1f) : 0u;
        int n2 = ar_route_snprintf(
            out + used, static_cast<size_t>(rem),
            "AEC_LAG_PIN: n=%u lag0=%ums(r=%d,2nd=%u:%d) lag1=%ums(r=%d,2nd=%u:%d) pk=%u/%u avg=%u/%u fifo=%u..%u inf=%u..%u cdt=%u txm2=%02x/%02x/%02x adc2=%02x/%02x/%02x amp2=%04x/%04x trim=%u/%u@%u..%u pad=%u wd=%u\r\n",
            static_cast<unsigned>(nb),
            static_cast<unsigned>(lag0), static_cast<int>(r0),
            static_cast<unsigned>(lag0b), static_cast<int>(r0b),
            static_cast<unsigned>(lag1), static_cast<int>(r1),
            static_cast<unsigned>(lag1b), static_cast<int>(r1b),
            static_cast<unsigned>(gAec1d.pk0), static_cast<unsigned>(gAec1d.pk1),
            static_cast<unsigned>(avg0), static_cast<unsigned>(avg1),
            static_cast<unsigned>(gAec1d.fifoMin), static_cast<unsigned>(gAec1d.fifoMax),
            static_cast<unsigned>(gAec1d.infMin), static_cast<unsigned>(gAec1d.infMax),
            static_cast<unsigned>(gAec1d.capDtMax),
            static_cast<unsigned>(gAec1d.m2Tx48c), static_cast<unsigned>(gAec1d.m2Tx50c), static_cast<unsigned>(gAec1d.m2Va40c),
            static_cast<unsigned>(gAecM2Adc0e_1g), static_cast<unsigned>(gAecM2Adc10_1g), static_cast<unsigned>(gAecM2Adc11_1g),
            static_cast<unsigned>(gAec1d.m2AmpVol), static_cast<unsigned>(gAec1d.m2AmpDev0),
            static_cast<unsigned>(gAecTrimCnt1e), static_cast<unsigned>(gAecTrimFrames1e),
            static_cast<unsigned>(gAecTrimFirstMs1f), static_cast<unsigned>(gAecTrimLastMs1f),
            static_cast<unsigned>(gAecPadFrames1e), static_cast<unsigned>(wdDelta1f));
        if (n2 > 0) {
            used += (static_cast<uint32_t>(n2) >= rem) ? (rem - 1u) : static_cast<uint32_t>(n2);
        }
    }
    return used;
}
