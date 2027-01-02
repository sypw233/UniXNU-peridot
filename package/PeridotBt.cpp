/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PERIDOT_F310_WCN6750_BT
 * Qualcomm SM8635 (cliffs / peridot) WCN6750 (Moselle) Bluetooth Hardware Bring-up Driver:
 *   1. RPMh VRM power enable (ldob7=1.8V IO, smpe3=1.8V IPA; smpb1/2/3 + PMK8550 32kHz via WPSS)
 *   2. TLMM GPIO 40..43 (qup1_se2_l0..l3 CTS/RTS/TX/RX), GPIO 156 (BT_EN eGPIO), GPIO 80 (BT_SW_CTRL)
 *   3. QUPv3_1 SE2 (0x00888000) GENI HS-UART FIFO engine (115200 bps -> 3.2 Mbps)
 *   4. UFS FAT16 firmware loader (bluetooth_a/b or modem_a/b: image/msbtfw12.tlv + image/msnv12.bin)
 *   5. QCA Moselle EDL handshake (0xFC00/0x19 -> 0xFC00/0x28 -> 0xFC48 baud -> TLV + NVM)
 *   6. Standard HCI init (Reset, Read Local Version, Read BD_ADDR, LE features) + Active BLE Scan
 */

#include "PeridotBt.h"
#include "qbt_transport.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/copyio.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/types.h>
#include <sys/conf.h>
#include <miscfs/devfs/devfs.h>

extern volatile uint32_t peridot_display_off __attribute__((weak_import));
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "qcom/FatVolume.h"
#include "qcom/QcomRpmh.h"
}

extern "C" {
extern void peridot_qcom_wait_wpss_done(uint32_t timeoutMs) __attribute__((weak_import));
extern int  peridot_qcom_rpmh_send(const uint32_t *addrs, const uint32_t *vals, unsigned count) __attribute__((weak_import));
extern int  native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern int  native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
}

/* Zero-initialized telemetry array -> strictly in __bss (0 bytes __DATA growth). */
extern "C" volatile uint32_t native_bt_stats[16] = {};

namespace {

/* ---- Hardware addresses (verified from peridot-hos3-stock.dts, gcc-cliffs.ko, pinctrl-cliffs.ko) ---- */
constexpr uint64_t kGccBase         = 0x00100000ULL;
constexpr uint64_t kGccSize         = 0x00060000ULL;
constexpr uint32_t kGccVoteWrap1    = 0x52010u;
/* Wrap1 votes: Bit 1=s_ahb(0x2), Bit 2=m_ahb(0x4), Bit 0/3=core/core_2x(0x9), Bit 6=s2_clk(0x40) -> 0x4Fu. */
constexpr uint32_t kGccWrap1Se2Mask = 0x0000004Fu;
constexpr uint32_t kGccSe2Halt      = 0x1e274u;
constexpr uint32_t kGccSe2CmdRcgr   = 0x1e280u;
constexpr uint32_t kGccSe2CfgRcgr   = 0x1e284u;
constexpr uint32_t kGccSe2M         = 0x1e288u;
constexpr uint32_t kGccSe2N         = 0x1e28cu;
constexpr uint32_t kGccSe2D         = 0x1e290u;
constexpr uint32_t kGccSe2DfsrCmd   = 0x1e294u;

constexpr uint64_t kTlmmBase        = 0x0f100000ULL;
constexpr uint64_t kTlmmSize        = 0x00100000ULL;
constexpr uint32_t kGpioBtCts       = 40u;
constexpr uint32_t kGpioBtRts       = 41u;
constexpr uint32_t kGpioBtTx        = 42u;
constexpr uint32_t kGpioWlEn        = 35u;
constexpr uint32_t kGpioBtRx        = 43u;
constexpr uint32_t kGpioBtSwCtrl    = 80u;
constexpr uint32_t kGpioBtEn        = 156u; /* SM8635 eGPIO: requires BIT(12) EGPIO_ENABLE */

constexpr uint64_t kQup1WrapBase    = 0x008c0000ULL;
constexpr uint64_t kQup1WrapSize    = 0x00004000ULL;
constexpr uint64_t kQup1Se2Base     = 0x00888000ULL;
constexpr uint64_t kQup1Se2Size     = 0x00004000ULL;

constexpr uint64_t kCmdDbBase       = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize       = 0x00020000ULL;

/* ---- GENI Serial Engine UART registers ---- */
constexpr uint32_t kGeniForceDefault  = 0x020u;
constexpr uint32_t kGeniOutputCtrl    = 0x024u;
constexpr uint32_t kGeniCgcCtrl       = 0x028u;
constexpr uint32_t kGeniStatus        = 0x040u;
constexpr uint32_t kGeniSerMClkCfg    = 0x048u;
constexpr uint32_t kGeniSerSClkCfg    = 0x04cu;
constexpr uint32_t kGeniIfDisableRo   = 0x064u;
constexpr uint32_t kGeniFwRevRo       = 0x068u;
constexpr uint32_t kGeniClkSel        = 0x07cu;
constexpr uint32_t kUartLoopbackCfg   = 0x22cu;
constexpr uint32_t kGeniByteGran      = 0x254u;
constexpr uint32_t kGeniDmaModeEn     = 0x258u;
constexpr uint32_t kUartTxTransCfg    = 0x25cu; /* BIT(1) = UART_CTS_MASK (1=ignore CTS, 0=HW CTS) */
constexpr uint32_t kGeniTxPack0       = 0x260u;
constexpr uint32_t kGeniTxPack1       = 0x264u;
constexpr uint32_t kUartTxWordLen     = 0x268u;
constexpr uint32_t kUartTxStopBitLen  = 0x26cu;
constexpr uint32_t kUartTxTransLen    = 0x270u;
constexpr uint32_t kUartRxTransCfg    = 0x280u;
constexpr uint32_t kGeniRxPack0       = 0x284u;
constexpr uint32_t kGeniRxPack1       = 0x288u;
constexpr uint32_t kUartRxWordLen     = 0x28cu;
constexpr uint32_t kUartRxStaleCnt    = 0x294u;
constexpr uint32_t kUartTxParityCfg   = 0x2a4u;
constexpr uint32_t kUartRxParityCfg   = 0x2a8u;
constexpr uint32_t kUartManualRfr     = 0x2acu;
constexpr uint32_t kGeniMCmd0         = 0x600u;
constexpr uint32_t kGeniMCmdCtrl      = 0x604u;
constexpr uint32_t kGeniMIrqStatus    = 0x610u;
constexpr uint32_t kGeniMIrqEn        = 0x614u;
constexpr uint32_t kGeniMIrqClear     = 0x618u;
constexpr uint32_t kGeniSCmd0         = 0x630u;
constexpr uint32_t kGeniSCmdCtrl      = 0x634u;
constexpr uint32_t kGeniSIrqStatus    = 0x640u;
constexpr uint32_t kGeniSIrqEn        = 0x644u;
constexpr uint32_t kGeniSIrqClear     = 0x648u;
constexpr uint32_t kGeniTxFifo        = 0x700u;
constexpr uint32_t kGeniRxFifo        = 0x780u;
constexpr uint32_t kGeniTxFifoStatus  = 0x800u;
constexpr uint32_t kGeniRxFifoStatus  = 0x804u;
constexpr uint32_t kGeniTxWm          = 0x80cu;
constexpr uint32_t kGeniRxWm          = 0x810u;
constexpr uint32_t kGeniRxRfrWm       = 0x814u;
constexpr uint32_t kGeniIos           = 0x908u;
constexpr uint32_t kGeniHwParam0      = 0xe24u;
constexpr uint32_t kGeniHwParam1      = 0xe28u;

/* ---- QCA Moselle / HCI constants ---- */
constexpr uint8_t  kH4Cmd             = 0x01u;
constexpr uint8_t  kH4Acl             = 0x02u;
constexpr uint8_t  kH4Sco             = 0x03u;
constexpr uint8_t  kH4Event           = 0x04u;
constexpr uint32_t kHciNumPipes       = 11u;
constexpr uint32_t kHciEvtSlots       = 64u;
constexpr uint32_t kHciAclSlots       = 32u;
constexpr uint32_t kHciScoSlots       = 8u;
constexpr uint32_t kHciScratchCap     = 8192u;
constexpr uint32_t kAppleBTHciNotReady = 0xe00002f0u; /* kIOReturnNotReady */

struct __attribute__((packed)) AppleBTHciPipeReq {
    uint8_t  pipeId;
    uint8_t  pktCount;
    uint16_t reserved;
    uint32_t bufLen;
    uint64_t userBufPtr;
};
static_assert(sizeof(AppleBTHciPipeReq) == 16, "AppleBTHciPipeReq must be 16B");

struct __attribute__((packed)) AppleBTHciPipeRes {
    uint32_t status;
    uint8_t  pktCount;
    uint8_t  pad[3];
};
static_assert(sizeof(AppleBTHciPipeRes) == 8, "AppleBTHciPipeRes must be 8B");

struct HciPktSlot272 {
    uint16_t len;
    uint8_t  data[270];
};

struct HciPktSlot1036 {
    uint16_t len;
    uint8_t  data[1034];
};

struct BtHciBridge {
    IOLock *uartLock;
    IOLock *rxLock;
    IOLock *txIoLock;
    IOLock *rxIoLock;
    uint32_t rxCond;

    volatile uint32_t hciOpen;
    volatile uint32_t ucOpenWaiters;
    volatile uint32_t rxThreadRunning;

    uint32_t ucAttachCnt;
    uint32_t ucOpenCnt;
    uint32_t ucCloseCnt;
    uint32_t ucWriteCnt;
    uint32_t ucReadCnt;
    uint32_t ucResetCnt;
    uint32_t hciTxPkts;
    uint32_t hciRxPkts;
    uint32_t hciRxDrops;
    uint32_t hciRxBadSync;
    uint32_t txLogCnt;
    uint32_t rxLogCnt;
    uint32_t mgmtAttachCnt;
    uint32_t mgmtCalls;
    uint32_t hciVsSynth;
    uint32_t hciVs4cLogged;
    uint32_t hciQcaDiagDrops;
    uint32_t uartConnCnt;
    uint32_t uartDiscCnt;
    uint32_t uartCmdCnt;
    uint32_t uart4cLogged;
    uint32_t uartLogCnt;
    uint32_t uartTxErr;
    uint32_t pwrDevOpens;
    uint32_t pwrDevCloses;
    uint32_t btModAttachCnt;
    uint32_t btModFlrCnt;
    uint32_t acipcAttachCnt;
    uint32_t acipcImgCnt;
    uint32_t acipcWrCnt;
    uint32_t acipcRdCnt;
    uint32_t acipcLogCnt;
    uint32_t acipc4cLogged;
    uint32_t rxErrLogCnt;
    uint32_t supCmdPatchCnt;
    uint32_t bleBridgeOnCnt;
    uint32_t bleBridgeOffCnt;
    uint32_t bleBridgeLogCnt;
    uint32_t bleAdvRxCnt;
    uint32_t bleAdvLogCnt;
    uint32_t aclTxCnt;
    uint32_t aclRxCnt;
    uint32_t aclTxLogCnt;
    uint32_t aclRxLogCnt;
    uint32_t hciLogFe37;
    uint32_t hciLogFe29;
    uint32_t hciLogFe2c;
    uint32_t hciLogFce2Quiet;
    uint32_t rxLogFe37;
    uint32_t rxLogFe29;
    uint32_t rxLogFe2c;
    uint32_t rxLogFce2Quiet;
    uint16_t suppressCcOp;
    uint8_t  suppressCcSt;
    uint8_t  bleExtScanParamSent;
    uint8_t  bleExtScanEnabled;
    uint8_t  bleExtScanLastSt;
    uint8_t  lastSynthWasQuietFce2;
    uint8_t  lastSynthWasQuietFce9;
    uint32_t hciLogFce9_4d;
    uint32_t rxLogFce9_4d;
    uint32_t advRandReplayCnt;
    uint32_t advRandLogCnt;
    uint32_t advDumpLogCnt;
    uint8_t  advSetRandAddr[16][6];
    uint8_t  advSetRandValid[16];
    uint8_t  advSetRandApplied[16];
    uint8_t  defaultRandAddr[6];
    uint8_t  defaultRandValid;

    uint8_t  rxSeq[kHciNumPipes];

    HciPktSlot272  evtQ[kHciEvtSlots];
    uint32_t evtHead, evtTail, evtCount;

    HciPktSlot1036 aclQ[kHciAclSlots];
    uint32_t aclHead, aclTail, aclCount;

    HciPktSlot272  scoQ[kHciScoSlots];
    uint32_t scoHead, scoTail, scoCount;

    uint8_t  asmBuf[1036];
    uint32_t asmPos;
    uint32_t asmNeed;
    uint8_t  asmType;

    struct BtTraceRec {
        uint32_t ms;
        uint8_t  dir;    // 0=TX, 1=RX
        uint8_t  ptype;
        uint16_t len;
        uint8_t  data[12];
    };
    struct BtAclSecRec {
        uint32_t sec;
        uint16_t txPkts;
        uint16_t rxPkts;
        uint16_t maxTxGapMs;
        uint16_t maxRxGapMs;
        uint16_t vsCnt;
        uint16_t drp;
    };
    BtTraceRec  traceRing[64];
    uint32_t    traceWr;
    BtAclSecRec aclSecRing[32];
    uint32_t    aclSecWr;
    uint32_t    curAclSec;
    uint32_t    lastAclTxMs;
    uint32_t    lastAclRxMs;

    struct BtAclSigRec {
        uint32_t firstMs;
        uint32_t lastMs;
        uint16_t handle;
        uint16_t len;
        uint16_t cid;
        uint16_t rep;
        uint8_t  dir; // 0=TX, 1=RX
        uint8_t  plen;
        uint8_t  pad[2];
        uint8_t  p[20];
    };
    BtAclSigRec aclSigRing[64];
    uint32_t    aclSigWr;

    uint8_t  txScratch[kHciScratchCap];
    uint8_t  rxScratch[kHciScratchCap];
};
constexpr uint8_t  kQcaIbsWakeInd     = 0xFDu;
constexpr uint8_t  kQcaIbsWakeAck     = 0xFCu;
constexpr uint8_t  kQcaIbsSleepInd    = 0xFEu;

constexpr uint16_t kEdlPatchOpcode    = 0xFC00u;
constexpr uint16_t kEdlBaudOpcode     = 0xFC48u;
constexpr uint8_t  kEdlVerReqCmd      = 0x19u;
constexpr uint8_t  kEdlTlvReqCmd      = 0x1Eu;
constexpr uint8_t  kEdlPatchCfgCmd    = 0x28u;
constexpr uint8_t  kQcaBaud115200     = 0x00u;
constexpr uint8_t  kQcaBaud3200000    = 0x11u;
constexpr uint32_t kTlvChunkSize      = 243u; /* PERIDOT_F313_BT_FAT12_TLV: QTI HAL 0xF3 */

constexpr uint32_t kLogCap            = 65536u;
constexpr uint32_t kRxRingCap         = 8192u;
constexpr uint32_t kMaxBleDevs        = 32u;

struct BleDevice {
    uint8_t addr[6];
    uint8_t addrType;
    int8_t  rssi;
    uint32_t seenCount;
    char    name[32];
};

struct UfsFatCtx {
    uint32_t lun;
    uint64_t first;
    uint64_t partBytes; /* PERIDOT_F314_BT_FAT16_TRUNC: strict physical partition bound */
    uint64_t cachedLba;
    uint8_t  block[4096];
};

struct BtState {
    IOLock *lock;
    BtHciBridge *bridge;
    IOMemoryDescriptor *seMd;
    IOMemoryMap        *seMm;
    volatile uint8_t   *se;

    uint32_t stage;          /* 0=init,1=pwr,2=uart,3=edl_ver,4=fw_load,5=hci_ready,6=scan_done */
    int32_t  lastErr;
    uint32_t qupVer;
    uint32_t fwRev;
    uint32_t oversampling;
    uint32_t txFifoDepth;
    uint32_t rxFifoDepth;
    uint32_t curBaud;
    uint32_t ctsMasked;
    uint32_t btEnVal;
    uint32_t btSwCtrlVal;

    /* Chip identity */
    uint32_t productId;
    uint16_t patchVer;
    uint16_t romVer;
    uint32_t socId;
    uint8_t  hciVer;
    uint16_t hciRev;
    uint8_t  lmpVer;
    uint16_t manufacturer;
    uint16_t lmpSubver;
    uint8_t  bdAddr[6];
    uint8_t  bdAddrValid;

    /* Firmware stats */
    uint32_t tlvBytes;
    uint32_t nvmBytes;
    uint32_t tlvChunks;
    uint32_t nvmChunks;
    char     fwPart[16];

    /* Counters */
    uint32_t txBytes;
    uint32_t rxBytes;
    uint32_t ibsWakeRx;
    uint32_t ibsSleepRx;
    uint32_t evtCount;

    /* RX byte ring */
    uint8_t  rxRing[kRxRingCap];
    uint32_t rxHead;
    uint32_t rxTail;

    /* BLE scan results */
    uint32_t bleDevCount;
    uint32_t bleAdvTotal;
    uint32_t scanActive;
    uint32_t scanReqMs;
    BleDevice bleDevs[kMaxBleDevs];

    /* Linear bring-up & scan log */
    uint32_t logLen;
    char     logBuf[kLogCap];
};

/* Strictly zero-initialized -> __bss */
static BtState      *gBt = nullptr;
static uint32_t      gBtProbed = 0u;
static uint32_t      gQcaBtMode = 0u;
static volatile uint32_t gQbtPowerReq = 0u;
static uint32_t      gQbtTxBytes = 0u;
static uint32_t      gQbtRxBytes = 0u;
static kern_ctl_ref  gBtUartCtlRef = nullptr;
static uint32_t      gBtPwrDevReg = 0u;

static inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    asm volatile("dsb sy" ::: "memory");
}

static void btLogf(BtState *st, const char *fmt, ...) {
    if (!st) return;
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    uint32_t len = (n < (int)sizeof(tmp)) ? (uint32_t)n : (uint32_t)(sizeof(tmp) - 1u);
    if (st->lock) IOLockLock(st->lock);
    if (st->logLen + len + 1u < kLogCap) {
        memcpy(st->logBuf + st->logLen, tmp, len);
        st->logLen += len;
        st->logBuf[st->logLen] = '\0';
    }
    if (st->lock) IOLockUnlock(st->lock);
}

static void syncStats(BtState *st) {
    if (!st) return;
    native_bt_stats[0]  = st->stage;
    native_bt_stats[1]  = (uint32_t)st->lastErr;
    native_bt_stats[2]  = st->curBaud;
    native_bt_stats[3]  = st->socId;
    native_bt_stats[4]  = ((uint32_t)st->romVer << 16) | st->patchVer;
    native_bt_stats[5]  = ((uint32_t)st->manufacturer << 16) | st->lmpSubver;
    native_bt_stats[6]  = st->tlvBytes;
    native_bt_stats[7]  = st->nvmBytes;
    native_bt_stats[8]  = st->txBytes;
    native_bt_stats[9]  = st->rxBytes;
    native_bt_stats[10] = st->bleDevCount;
    native_bt_stats[11] = st->bleAdvTotal;
    native_bt_stats[12] = (st->btEnVal << 8) | (st->btSwCtrlVal & 0xFFu);
    native_bt_stats[13] = st->fwRev;
    native_bt_stats[14] = st->ctsMasked;
    native_bt_stats[15] = st->evtCount;
}

static uint64_t nowUs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

/* ---- Stage 1: RPMh Power + TLMM GPIO ---- */
static void sampleUartGpios(BtState *st, const char *tag) {
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kTlmmBase), kTlmmSize, kIODirectionIn);
    if (!md) return;
    IOMemoryMap *mm = md->map(kIOMapInhibitCache);
    if (!mm) { md->release(); return; }
    volatile uint8_t *tlmm = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
    auto io = [&](uint32_t pin) -> uint32_t { return rd32(tlmm, pin * 0x1000u + 4u) & 1u; };
    btLogf(st, "[bt] PIN[%s] wl35=%u sw80=%u en156=%u cts40=%u rts41=%u tx42=%u rx43=%u ios=0x%x\n",
           tag, io(kGpioWlEn), io(kGpioBtSwCtrl), io(kGpioBtEn),
           io(kGpioBtCts), io(kGpioBtRts), io(kGpioBtTx), io(kGpioBtRx),
           st->se ? rd32(st->se, kGeniIos) : 0u);
    mm->release();
    md->release();
}

static bool enableBtPowerAndGpios(BtState *st) {
    /* PERIDOT_F312_BT_FULL_PWR: Vote all 5 WCN6750 VRM rails in HPM + rfclka1 (all batches <= 4 cmds) */
    uint32_t smpb1 = 0x40000u, smpb2 = 0x40100u, smpb3 = 0x40200u;
    uint32_t ldob7 = 0x41a00u, smpe3 = 0x43d00u, rfclk = 0x45000u;
    IOMemoryDescriptor *dbMd = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kCmdDbBase), kCmdDbSize, kIODirectionIn);
    if (dbMd) {
        IOMemoryMap *dbMm = dbMd->map(kIOMapInhibitCache);
        if (dbMm) {
            const uint8_t *db = reinterpret_cast<const uint8_t *>(dbMm->getVirtualAddress());
            QcomRpmhResource r = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, "smpb1",   &r) == QcomRpmhOk) smpb1 = r.address;
            if (qcom_cmd_db_find(db, kCmdDbSize, "smpb2",   &r) == QcomRpmhOk) smpb2 = r.address;
            if (qcom_cmd_db_find(db, kCmdDbSize, "smpb3",   &r) == QcomRpmhOk) smpb3 = r.address;
            if (qcom_cmd_db_find(db, kCmdDbSize, "ldob7",   &r) == QcomRpmhOk) ldob7 = r.address;
            if (qcom_cmd_db_find(db, kCmdDbSize, "smpe3",   &r) == QcomRpmhOk) smpe3 = r.address;
            if (qcom_cmd_db_find(db, kCmdDbSize, "rfclka1", &r) == QcomRpmhOk) rfclk = r.address;
            dbMm->release();
        }
        dbMd->release();
    }

    if (peridot_qcom_rpmh_send) {
        /* Batch 1: ldob7 (1800mV HPM IO) + smpe3 enable */
        const uint32_t a1[3] = { ldob7 + 0x0u, ldob7 + 0x4u, ldob7 + 0x8u };
        const uint32_t v1[3] = { 1800u, 1u, 7u };
        int rc1 = peridot_qcom_rpmh_send(a1, v1, 3u);

        /* Batch 2: smpe3 (2200mV IPA HPM) */
        const uint32_t a2[3] = { smpe3 + 0x0u, smpe3 + 0x4u, smpe3 + 0x8u };
        const uint32_t v2[3] = { 2200u, 1u, 7u };
        int rc2 = peridot_qcom_rpmh_send(a2, v2, 3u);

        /* Batch 3: enforce HPM on smpb1/smpb2/smpb3 + enable rfclka1 (XO buffer) */
        const uint32_t a3[4] = { smpb1 + 0x8u, smpb2 + 0x8u, smpb3 + 0x8u, rfclk + 0x4u };
        const uint32_t v3[4] = { 7u, 7u, 7u, 1u };
        int rc3 = peridot_qcom_rpmh_send(a3, v3, 4u);

        btLogf(st, "[bt] RPMh VRM ldob7=1800/HPM(%d) smpe3=2200/HPM(%d) smpb1-3/HPM+rfclka1(0x%x)(%d)\n",
               rc1, rc2, rfclk, rc3);
        IOSleep(15);
    } else {
        btLogf(st, "[bt] WARN: peridot_qcom_rpmh_send unavailable\n");
    }

    IOMemoryDescriptor *tlmmMd = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kTlmmBase), kTlmmSize, kIODirectionInOut);
    if (!tlmmMd) { st->lastErr = -101; return false; }
    IOMemoryMap *tlmmMm = tlmmMd->map(kIOMapInhibitCache);
    if (!tlmmMm) { tlmmMd->release(); st->lastErr = -102; return false; }
    volatile uint8_t *tlmm = reinterpret_cast<volatile uint8_t *>(tlmmMm->getVirtualAddress());

    auto gpioCtl = [](uint32_t pin) -> uint32_t { return pin * 0x1000u; };
    auto gpioIo  = [](uint32_t pin) -> uint32_t { return pin * 0x1000u + 4u; };

    /* Pull: 0=no-pull, 1=pull-down, 3=pull-up. Drive: 0=2mA, 1=4mA. Func: bits[5:2] */
    wr32(tlmm, gpioCtl(kGpioBtCts), (1u << 2) | (0u << 6) | 0u);
    wr32(tlmm, gpioCtl(kGpioBtRts), (1u << 2) | (0u << 6) | 1u);
    wr32(tlmm, gpioCtl(kGpioBtTx),  (1u << 2) | (0u << 6) | 3u);
    wr32(tlmm, gpioCtl(kGpioBtRx),  (1u << 2) | (0u << 6) | 0u);

    uint32_t wlVal    = rd32(tlmm, gpioIo(kGpioWlEn)) & 1u;
    uint32_t swBefore = rd32(tlmm, gpioIo(kGpioBtSwCtrl)) & 1u;
    wr32(tlmm, gpioCtl(kGpioBtSwCtrl), 0u);

    /* GPIO 156 (BT_EN): SM8635 eGPIO -> BIT(12) EGPIO_ENABLE | BIT(9) OE | 4mA */
    uint32_t enCtlBefore = rd32(tlmm, gpioCtl(kGpioBtEn));
    uint32_t enIoBefore  = rd32(tlmm, gpioIo(kGpioBtEn));
    const uint32_t kBtEnOutCtl = (1u << 12) | (1u << 9) | (1u << 6);

    /* Stock btpower.ko: drive BT_EN LOW >=100ms (AON discharge) -> HIGH 150ms */
    wr32(tlmm, gpioIo(kGpioBtEn), 0u);
    wr32(tlmm, gpioCtl(kGpioBtEn), kBtEnOutCtl);
    IOSleep(120);
    wr32(tlmm, gpioIo(kGpioBtEn), 2u);
    IOSleep(150);

    uint32_t enCtlAfter = rd32(tlmm, gpioCtl(kGpioBtEn));
    uint32_t enIoAfter  = rd32(tlmm, gpioIo(kGpioBtEn));
    uint32_t swAfter    = rd32(tlmm, gpioIo(kGpioBtSwCtrl)) & 1u;
    st->btEnVal = enIoAfter & 3u;
    st->btSwCtrlVal = swAfter;

    btLogf(st, "[bt] GPIO156(BT_EN) ctl=%x->%x io=%x->%x WL35=%u SW80=%u->%u\n",
           enCtlBefore, enCtlAfter, enIoBefore, enIoAfter, wlVal, swBefore, swAfter);

    tlmmMm->release();
    tlmmMd->release();
    sampleUartGpios(st, "post-BT_EN");
    st->stage = 1u;
    syncStats(st);
    return true;
}

/* ---- Stage 2: GCC Clock + QUPv3_1 SE2 GENI UART ---- */
static bool setQup1Se2Clock(BtState *st, uint32_t targetBaud) {
    IOMemoryDescriptor *gccMd = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kGccBase), kGccSize, kIODirectionInOut);
    if (!gccMd) { st->lastErr = -201; return false; }
    IOMemoryMap *gccMm = gccMd->map(kIOMapInhibitCache);
    if (!gccMm) { gccMd->release(); st->lastErr = -202; return false; }
    volatile uint8_t *gcc = reinterpret_cast<volatile uint8_t *>(gccMm->getVirtualAddress());

    uint32_t vote = rd32(gcc, kGccVoteWrap1);
    wr32(gcc, kGccVoteWrap1, vote | kGccWrap1Se2Mask);

    uint32_t dfsr = rd32(gcc, kGccSe2DfsrCmd);
    if (dfsr & 1u) {
        wr32(gcc, kGccSe2DfsrCmd, dfsr & ~1u);
    }

    /*
     * gcc-cliffs.ko parent_map: cfg=6 -> GPLL0_EVEN (300 MHz), hid_div=1 (div 1), mode=2 (dual-edge M/N).
     *  - 115200 bps (os=16): SCLK = 7,372,800 Hz (M=384, N=15625), SER_DIV = 4 -> 115200.00 Hz
     *  - 3200000 bps (os=16): SCLK = 51,200,000 Hz (M=64, N=375),  SER_DIV = 1 -> 3200000.00 Hz
     */
    uint32_t m = 384u, n = 15625u, serDiv = 4u;
    if (targetBaud == 3200000u) {
        m = 64u; n = 375u; serDiv = 1u;
    } else if (targetBaud == 3000000u) {
        m = 4u; n = 25u; serDiv = 1u;
    } else if (targetBaud == 2400u) {
        /* 7,372,800 / (16 * 192) = 2400.00 Hz exact (for QCA_WCN3990_POWERON_PULSE 0xFC) */
        m = 384u; n = 15625u; serDiv = 192u;
    }
    if (st->oversampling == 32u && targetBaud == 115200u) {
        serDiv = 2u;
    }

    uint32_t mReg = m & 0xFFFFu;
    uint32_t nReg = (~(n - m)) & 0xFFFFu;
    uint32_t dReg = (~n) & 0xFFFFu;
    uint32_t cfg  = (2u << 12) | (6u << 8) | 1u;

    wr32(gcc, kGccSe2M, mReg);
    wr32(gcc, kGccSe2N, nReg);
    wr32(gcc, kGccSe2D, dReg);
    wr32(gcc, kGccSe2CfgRcgr, cfg);
    wr32(gcc, kGccSe2CmdRcgr, rd32(gcc, kGccSe2CmdRcgr) | 1u);

    bool updOk = false;
    for (int i = 0; i < 2000; ++i) {
        if ((rd32(gcc, kGccSe2CmdRcgr) & 1u) == 0u) { updOk = true; break; }
        IODelay(2);
    }
    bool haltOk = false;
    for (int i = 0; i < 2000; ++i) {
        if ((rd32(gcc, kGccSe2Halt) & (1u << 31)) == 0u) { haltOk = true; break; }
        IODelay(2);
    }

    uint32_t haltVal = rd32(gcc, kGccSe2Halt);
    gccMm->release();
    gccMd->release();

    if (st->se) {
        uint32_t clkVal = (serDiv << 4) | 1u;
        wr32(st->se, kGeniSerMClkCfg, clkVal);
        wr32(st->se, kGeniSerSClkCfg, clkVal);
    }
    st->curBaud = targetBaud;
    btLogf(st, "[bt] CLK baud=%u M=%u N=%u div=%u dfsr=0x%x upd=%d halt=%d(0x%x)\n",
           targetBaud, m, n, serDiv, dfsr, updOk ? 1 : 0, haltOk ? 1 : 0, haltVal);
    syncStats(st);
    return updOk && haltOk;
}

static void uartStopRx(BtState *st) {
    if (!st || !st->se) return;
    if (rd32(st->se, kGeniStatus) & (1u << 12)) {
        wr32(st->se, kGeniSIrqClear, 0xFFFFFFFFu);
        wr32(st->se, kGeniSCmdCtrl, (1u << 2)); /* S_GENI_CMD_CANCEL */
        for (int i = 0; i < 1000; ++i) {
            if (rd32(st->se, kGeniSIrqStatus) & (1u << 4)) break;
            IODelay(5);
        }
        if (rd32(st->se, kGeniStatus) & (1u << 12)) {
            wr32(st->se, kGeniSCmdCtrl, (1u << 1)); /* S_GENI_CMD_ABORT */
            for (int i = 0; i < 1000; ++i) {
                if (rd32(st->se, kGeniSIrqStatus) & (1u << 5)) break;
                IODelay(5);
            }
        }
        wr32(st->se, kGeniSIrqClear, 0xFFFFFFFFu);
    }
    for (int i = 0; i < 128; ++i) {
        if ((rd32(st->se, kGeniRxFifoStatus) & 0x1FFFFFFu) == 0u) break;
        (void)rd32(st->se, kGeniRxFifo);
    }
}

static void uartStartRx(BtState *st) {
    if (!st || !st->se) return;
    wr32(st->se, kGeniSIrqClear, 0xFFFFFFFFu);
    wr32(st->se, kGeniSCmd0, (1u << 27)); /* UART_START_READ */
}

static bool uartWrite(BtState *st, const uint8_t *buf, uint32_t len, uint32_t timeoutMs);
static bool rxReadByte(BtState *st, uint8_t *out, uint64_t deadlineUs);

static bool initGeniUart(BtState *st) {
    st->oversampling = 16u;
    IOMemoryDescriptor *wMd = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kQup1WrapBase), kQup1WrapSize, kIODirectionIn);
    if (wMd) {
        IOMemoryMap *wMm = wMd->map(kIOMapInhibitCache);
        if (wMm) {
            volatile uint8_t *w = reinterpret_cast<volatile uint8_t *>(wMm->getVirtualAddress());
            st->qupVer = rd32(w, 0x04u);
            uint32_t maj = (st->qupVer >> 28) & 0xFu;
            uint32_t min = (st->qupVer >> 16) & 0xFFFu;
            st->oversampling = (maj > 2u || (maj == 2u && min >= 5u)) ? 16u : 32u;
            wMm->release();
        }
        wMd->release();
    }

    st->seMd = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kQup1Se2Base), kQup1Se2Size, kIODirectionInOut);
    if (!st->seMd) { st->lastErr = -203; return false; }
    st->seMm = st->seMd->map(kIOMapInhibitCache);
    if (!st->seMm) { st->lastErr = -204; return false; }
    st->se = reinterpret_cast<volatile uint8_t *>(st->seMm->getVirtualAddress());

    if (!setQup1Se2Clock(st, 115200u)) {
        btLogf(st, "[bt] WARN: clock setup reported incomplete, continuing probe\n");
    }

    st->fwRev = rd32(st->se, kGeniFwRevRo);
    uint32_t proto = (st->fwRev >> 8) & 0xFFu;
    uint32_t hp0   = rd32(st->se, kGeniHwParam0);
    uint32_t hp1   = rd32(st->se, kGeniHwParam1);
    uint32_t ifDis = rd32(st->se, kGeniIfDisableRo);
    uint32_t ios   = rd32(st->se, kGeniIos);
    st->txFifoDepth = (hp0 >> 16) & 0x3Fu;
    st->rxFifoDepth = (hp1 >> 16) & 0x3Fu;
    if (st->txFifoDepth == 0u) st->txFifoDepth = 16u;
    if (st->rxFifoDepth == 0u) st->rxFifoDepth = 16u;

    btLogf(st, "[bt] GENI QUPver=0x%08x os=%u fwRev=0x%08x(proto=%u) ifDis=0x%x txD=%u rxD=%u ios=0x%x\n",
           st->qupVer, st->oversampling, st->fwRev, proto, ifDis, st->txFifoDepth, st->rxFifoDepth, ios);

    if (proto != 2u) {
        btLogf(st, "[bt] ERROR: SE2 protocol is %u (expected 2=UART)\n", proto);
        st->lastErr = -205;
        return false;
    }

    uartStopRx(st);
    if (rd32(st->se, kGeniStatus) & 1u) {
        wr32(st->se, kGeniMCmdCtrl, (1u << 2));
        IODelay(200);
        if (rd32(st->se, kGeniStatus) & 1u) {
            wr32(st->se, kGeniMCmdCtrl, (1u << 1));
            IODelay(200);
        }
    }

    /* FIFO mode, 1 byte per 32-bit FIFO word (LSB-first, 8-bit) */
    wr32(st->se, kGeniForceDefault, 1u);
    wr32(st->se, kGeniCgcCtrl, 0x7Fu);
    wr32(st->se, kGeniOutputCtrl, 0x7Fu);
    wr32(st->se, kGeniClkSel, 0u);
    wr32(st->se, kGeniDmaModeEn, 0u);
    wr32(st->se, kGeniByteGran, 0u);
    wr32(st->se, kGeniTxPack0, 0x0000000Fu);
    wr32(st->se, kGeniTxPack1, 0u);
    wr32(st->se, kGeniRxPack0, 0x0000000Fu);
    wr32(st->se, kGeniRxPack1, 0u);

    /* 8N1, HW CTS/RTS flow control enabled initially */
    wr32(st->se, kUartLoopbackCfg, 0u);
    wr32(st->se, kUartTxTransCfg, 0u);
    wr32(st->se, kUartRxTransCfg, 0u);
    wr32(st->se, kUartTxWordLen, 8u);
    wr32(st->se, kUartRxWordLen, 8u);
    wr32(st->se, kUartTxStopBitLen, 0u);
    wr32(st->se, kUartTxParityCfg, 0u);
    wr32(st->se, kUartRxParityCfg, 0u);
    wr32(st->se, kUartRxStaleCnt, 10u * st->oversampling);
    wr32(st->se, kUartManualRfr, 0u);
    wr32(st->se, kGeniTxWm, 0u);
    wr32(st->se, kGeniRxWm, 1u);
    wr32(st->se, kGeniRxRfrWm, (st->rxFifoDepth > 4u) ? (st->rxFifoDepth - 2u) : 2u);
    wr32(st->se, kGeniMIrqEn, 0u);
    wr32(st->se, kGeniSIrqEn, 0u);
    wr32(st->se, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(st->se, kGeniSIrqClear, 0xFFFFFFFFu);

    uint32_t div115 = (st->oversampling == 32u) ? 2u : 4u;
    wr32(st->se, kGeniSerMClkCfg, (div115 << 4) | 1u);
    wr32(st->se, kGeniSerSClkCfg, (div115 << 4) | 1u);

    uartStartRx(st);
    /* 1ms internal GENI HW loopback self-test (verifies TX/RX FIFO, packing, and clock divider) */
    wr32(st->se, kUartLoopbackCfg, 1u); /* TX_RX_LOOPBACK */
    wr32(st->se, kUartTxTransCfg, (1u << 1)); /* mask CTS during internal loopback */
    const uint8_t lbTx[2] = { 0xA5u, 0x5Au };
    bool lbWr = uartWrite(st, lbTx, 2u, 100u);
    uint8_t lbRx[2] = { 0u, 0u };
    uint64_t lbDl = nowUs() + 50000ULL;
    bool lbR0 = rxReadByte(st, &lbRx[0], lbDl);
    bool lbR1 = rxReadByte(st, &lbRx[1], lbDl);
    wr32(st->se, kUartLoopbackCfg, 0u);
    wr32(st->se, kUartTxTransCfg, 0u); /* restore HW CTS */
    st->txBytes = 0u; st->rxBytes = 0u; st->rxHead = st->rxTail = 0u;
    btLogf(st, "[bt] UART loopback wr=%d rx=%d/%d(%02x %02x) status=0x%x ios=0x%x\n",
           lbWr ? 1 : 0, lbR0 ? 1 : 0, lbR1 ? 1 : 0, lbRx[0], lbRx[1],
           rd32(st->se, kGeniStatus), rd32(st->se, kGeniIos));
    sampleUartGpios(st, "post-UART");
    st->stage = 2u;
    syncStats(st);
    return true;
}

/* ---- Low-level polled UART TX/RX with IBS auto-ACK ---- */
static void uartPumpRx(BtState *st);

static bool uartWrite(BtState *st, const uint8_t *buf, uint32_t len, uint32_t timeoutMs) {
    if (!st || !st->se || !len) return false;
    const uint64_t deadline = nowUs() + (uint64_t)timeoutMs * 1000ULL;

    while (rd32(st->se, kGeniStatus) & 1u) {
        uartPumpRx(st);
        if (nowUs() > deadline) {
            wr32(st->se, kGeniMCmdCtrl, (1u << 2));
            IODelay(100);
            wr32(st->se, kGeniMCmdCtrl, (1u << 1));
            IODelay(100);
            st->lastErr = -301;
            return false;
        }
        IODelay(5);
    }

    wr32(st->se, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(st->se, kUartTxTransLen, len);
    wr32(st->se, kGeniMCmd0, (1u << 27)); /* UART_START_TX */

    uint32_t sent = 0u;
    while (sent < len) {
        uint32_t used = rd32(st->se, kGeniTxFifoStatus) & 0x0FFFFFFFu;
        uint32_t avail = (st->txFifoDepth > used) ? (st->txFifoDepth - used) : 0u;
        while (avail > 0u && sent < len) {
            wr32(st->se, kGeniTxFifo, (uint32_t)buf[sent++]);
            --avail;
        }
        uartPumpRx(st);
        if (sent < len) {
            if (nowUs() > deadline) {
                wr32(st->se, kGeniMCmdCtrl, (1u << 2));
                IODelay(100);
                wr32(st->se, kGeniMCmdCtrl, (1u << 1));
                IODelay(100);
                st->lastErr = -302;
                return false;
            }
            IODelay(5);
        }
    }

    while (true) {
        uint32_t mIrq = rd32(st->se, kGeniMIrqStatus);
        if (mIrq & 1u) {
            wr32(st->se, kGeniMIrqClear, mIrq);
            break;
        }
        uartPumpRx(st);
        if (nowUs() > deadline) {
            wr32(st->se, kGeniMCmdCtrl, (1u << 2));
            IODelay(100);
            wr32(st->se, kGeniMCmdCtrl, (1u << 1));
            IODelay(100);
            st->lastErr = -303;
            return false;
        }
        IODelay(5);
    }

    st->txBytes += len;
    return true;
}

static void uartPumpRx(BtState *st) {
    if (!st || !st->se) return;
    for (int iter = 0; iter < 64; ++iter) {
        uint32_t rfs = rd32(st->se, kGeniRxFifoStatus);
        uint32_t wc = rfs & 0x1FFFFFFu;
        if (wc == 0u) break;
        for (uint32_t i = 0; i < wc; ++i) {
            uint8_t b = (uint8_t)(rd32(st->se, kGeniRxFifo) & 0xFFu);
            uint32_t next = (st->rxHead + 1u) & (kRxRingCap - 1u);
            if (next != st->rxTail) {
                st->rxRing[st->rxHead] = b;
                st->rxHead = next;
            }
            st->rxBytes++;
        }
        uint32_t sIrq = rd32(st->se, kGeniSIrqStatus);
        if (sIrq) wr32(st->se, kGeniSIrqClear, sIrq);
    }
}

static bool rxReadByte(BtState *st, uint8_t *out, uint64_t deadlineUs) {
    while (true) {
        uartPumpRx(st);
        if (st->rxHead != st->rxTail) {
            *out = st->rxRing[st->rxTail];
            st->rxTail = (st->rxTail + 1u) & (kRxRingCap - 1u);
            return true;
        }
        if (nowUs() > deadlineUs) return false;
        IODelay(20);
    }
}

static bool h4ReadEvent(BtState *st, uint8_t *evtCode, uint8_t *params, uint8_t *paramLen, uint32_t timeoutMs) {
    const uint64_t deadline = nowUs() + (uint64_t)timeoutMs * 1000ULL;
    while (true) {
        uint8_t ptype = 0;
        if (!rxReadByte(st, &ptype, deadline)) return false;
        if (ptype == kQcaIbsWakeInd) {
            st->ibsWakeRx++;
            uint8_t ack = kQcaIbsWakeAck;
            (void)uartWrite(st, &ack, 1u, 50u);
            continue;
        }
        if (ptype == kQcaIbsSleepInd) {
            st->ibsSleepRx++;
            continue;
        }
        if (ptype == kQcaIbsWakeAck) {
            continue;
        }
        if (ptype == kH4Event) {
            uint8_t ec = 0, pl = 0;
            if (!rxReadByte(st, &ec, deadline)) return false;
            if (!rxReadByte(st, &pl, deadline)) return false;
            for (uint8_t i = 0; i < pl; ++i) {
                if (!rxReadByte(st, &params[i], deadline)) return false;
            }
            *evtCode = ec;
            *paramLen = pl;
            st->evtCount++;
            return true;
        }
        if (st->rxBytes <= 32u) {
            btLogf(st, "[bt] RX skip byte 0x%02x\n", ptype);
        }
    }
}

static bool h4SendCmd(BtState *st, uint16_t opcode, const uint8_t *payload, uint8_t plen, uint32_t timeoutMs) {
    uint8_t pkt[260];
    pkt[0] = kH4Cmd;
    pkt[1] = (uint8_t)(opcode & 0xFFu);
    pkt[2] = (uint8_t)((opcode >> 8) & 0xFFu);
    pkt[3] = plen;
    if (plen && payload) memcpy(pkt + 4, payload, plen);
    return uartWrite(st, pkt, 4u + (uint32_t)plen, timeoutMs);
}

static bool hciSyncCmd(BtState *st, uint16_t opcode, const uint8_t *payload, uint8_t plen,
                       uint8_t *outParams, uint8_t *outLen, uint32_t timeoutMs) {
    if (!h4SendCmd(st, opcode, payload, plen, timeoutMs)) return false;
    const uint64_t deadline = nowUs() + (uint64_t)timeoutMs * 1000ULL;
    while (nowUs() < deadline) {
        uint8_t ec = 0, pl = 0;
        uint8_t buf[256];
        uint32_t remMs = (uint32_t)((deadline - nowUs()) / 1000ULL) + 1u;
        if (!h4ReadEvent(st, &ec, buf, &pl, remMs)) return false;
        if (ec == 0x0Eu && pl >= 4u) {
            uint16_t rop = (uint16_t)buf[1] | ((uint16_t)buf[2] << 8);
            if (rop == opcode) {
                if (outParams && outLen) {
                    uint8_t copyLen = pl - 3u;
                    memcpy(outParams, buf + 3, copyLen);
                    *outLen = copyLen;
                }
                return buf[3] == 0x00u;
            }
        } else if (ec == 0x0Fu && pl >= 4u) {
            uint16_t rop = (uint16_t)buf[2] | ((uint16_t)buf[3] << 8);
            if (rop == opcode) {
                if (outParams && outLen) {
                    outParams[0] = buf[0];
                    *outLen = 1u;
                }
                return buf[0] == 0x00u;
            }
        }
    }
    return false;
}

/* ---- Stage 3: QCA Moselle EDL Handshake ---- */
static void qcaSendPowerPulse(BtState *st, uint32_t pulseBaud, uint8_t pulseByte, const char *label) {
    btLogf(st, "[bt] Sending power pulse %s (byte=0x%02x @ %u bps, CTS masked)\n", label, pulseByte, pulseBaud);
    uartStopRx(st);
    wr32(st->se, kUartTxTransCfg, (1u << 1)); /* disable HW CTS during power pulse */
    wr32(st->se, kUartManualRfr, 0u);
    if (pulseBaud != st->curBaud) {
        setQup1Se2Clock(st, pulseBaud);
    }
    uartStartRx(st);
    (void)uartWrite(st, &pulseByte, 1u, 200u);
    IOSleep(150);
    if (st->curBaud != 115200u) {
        uartStopRx(st);
        setQup1Se2Clock(st, 115200u);
        uartStartRx(st);
    }
    wr32(st->se, kUartTxTransCfg, 0u); /* re-enable HW CTS to check if chip asserted CTS=0 */
    st->ctsMasked = 0u;
    IOSleep(50);
    sampleUartGpios(st, label);
}

static bool qcaReadSocVersion(BtState *st) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (attempt == 1) {
            /* Standard hci_qca.c QCA_WCN3990_POWERON_PULSE (0xFC @ 2400 bps) */
            qcaSendPowerPulse(st, 2400u, 0xFCu, "pulse-2400-FC");
        } else if (attempt == 2) {
            /* Try 0xFC @ 115200 bps in case WCN6750 expects high-speed wake pulse */
            qcaSendPowerPulse(st, 115200u, 0xFCu, "pulse-115k-FC");
        } else if (attempt == 3) {
            /* Force CTS masked + try EDL_VER_REQ directly */
            wr32(st->se, kUartTxTransCfg, (1u << 1));
            st->ctsMasked = 1u;
            btLogf(st, "[bt] Retrying EDL_VER_REQ with UART_CTS_MASK=1 (ios=0x%x)\n", rd32(st->se, kGeniIos));
        } else if (attempt == 4) {
            /* Try 0x00 sync byte @ 115200 bps with CTS masked */
            const uint8_t z = 0x00u;
            (void)uartWrite(st, &z, 1u, 200u);
            IOSleep(50);
            sampleUartGpios(st, "post-00");
        }

        uartPumpRx(st);
        st->rxHead = st->rxTail = 0u;

        const uint8_t cmd[1] = { kEdlVerReqCmd };
        if (!h4SendCmd(st, kEdlPatchOpcode, cmd, 1u, 300u)) {
            btLogf(st, "[bt] EDL_VER_REQ attempt %d TX failed err=%d ios=0x%x\n",
                   attempt, st->lastErr, rd32(st->se, kGeniIos));
            IOSleep(80);
            continue;
        }

        bool gotVer = false;
        const uint64_t dl = nowUs() + 800000ULL;
        while (nowUs() < dl) {
            uint8_t ec = 0, pl = 0;
            uint8_t p[256];
            if (!h4ReadEvent(st, &ec, p, &pl, 300u)) break;
            if (ec == 0xFFu && pl >= 13u && (p[0] == 0x00u || p[0] == 0x01u || p[0] == 0x02u)) {
                const uint8_t *v = (p[0] == 0x00u && pl >= 14u) ? (p + 2) : (p + 1);
                if (p[0] == 0x02u || p[0] == 0x01u || (p[0] == 0x00u && pl >= 14u)) {
                    st->productId = (uint32_t)v[0] | ((uint32_t)v[1]<<8) | ((uint32_t)v[2]<<16) | ((uint32_t)v[3]<<24);
                    st->patchVer  = (uint16_t)v[4] | ((uint16_t)v[5]<<8);
                    st->romVer    = (uint16_t)v[6] | ((uint16_t)v[7]<<8);
                    st->socId     = (uint32_t)v[8] | ((uint32_t)v[9]<<8) | ((uint32_t)v[10]<<16) | ((uint32_t)v[11]<<24);
                    btLogf(st, "[bt] QCA VER (ec=0x%02x sub=0x%02x len=%u): prod=0x%08x rom=0x%04x patch=0x%04x soc=0x%08x\n",
                           ec, p[0], pl, st->productId, st->romVer, st->patchVer, st->socId);
                    gotVer = true;
                    break;
                }
            } else {
                btLogf(st, "[bt] EDL_VER rx evt=0x%02x len=%u raw=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                       ec, pl,
                       pl>0?p[0]:0, pl>1?p[1]:0, pl>2?p[2]:0, pl>3?p[3]:0,
                       pl>4?p[4]:0, pl>5?p[5]:0, pl>6?p[6]:0, pl>7?p[7]:0,
                       pl>8?p[8]:0, pl>9?p[9]:0, pl>10?p[10]:0, pl>11?p[11]:0,
                       pl>12?p[12]:0, pl>13?p[13]:0, pl>14?p[14]:0, pl>15?p[15]:0,
                       pl>16?p[16]:0, pl>17?p[17]:0);
                if (ec == 0x0Eu && pl >= 16u) {
                    /* QTI unified HCI (HandleEdlCmdResEvt): p[0..3]=CC+st, p[4..5]=subevt+st, p[6..17]=qca_btsoc_version */
                    const uint8_t *v = (pl >= 18u) ? (p + 6) : (p + 4);
                    st->productId = (uint32_t)v[0] | ((uint32_t)v[1]<<8) | ((uint32_t)v[2]<<16) | ((uint32_t)v[3]<<24);
                    st->patchVer  = (uint16_t)v[4] | ((uint16_t)v[5]<<8);
                    st->romVer    = (uint16_t)v[6] | ((uint16_t)v[7]<<8);
                    st->socId     = (uint32_t)v[8] | ((uint32_t)v[9]<<8) | ((uint32_t)v[10]<<16) | ((uint32_t)v[11]<<24);
                    btLogf(st, "[bt] QCA UNIFIED VER: prod=0x%08x patch=0x%04x rom=0x%04x soc=0x%08x\n",
                           st->productId, st->patchVer, st->romVer, st->socId);
                    gotVer = true;
                    break;
                }
            }
        }
        if (gotVer) {
            uint8_t ec = 0, pl = 0, p[256];
            (void)h4ReadEvent(st, &ec, p, &pl, 50u);
            st->stage = 3u;
            syncStats(st);
            return true;
        }
        btLogf(st, "[bt] EDL_VER_REQ attempt %d no version reply (rxTot=%u ios=0x%x)\n",
               attempt, st->rxBytes, rd32(st->se, kGeniIos));
        IOSleep(100);
    }
    st->lastErr = -310;
    return false;
}

/* ---- Stage 4: UFS FAT16 Firmware Load + Baud Switch + TLV/NVM Download ---- */
static int btUfsReadCb(void *context, uint64_t offset, void *to, size_t length) {
    UfsFatCtx *p = reinterpret_cast<UfsFatCtx *>(context);
    if (p->partBytes && (offset > p->partBytes || length > p->partBytes - offset)) return -1;
    uint8_t *out = reinterpret_cast<uint8_t *>(to);
    while (length) {
        const uint64_t lba = offset / 4096ULL;
        const size_t within = (size_t)(offset % 4096ULL);
        if (!within && length >= 4096u) {
            const uint32_t n = (length / 4096u > 64u) ? 64u : (uint32_t)(length / 4096u);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return -1;
            out += (size_t)n * 4096u;
            offset += (uint64_t)n * 4096ULL;
            length -= (size_t)n * 4096u;
            continue;
        }
        if (p->cachedLba != lba) {
            p->cachedLba = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1u, p->block)) return -1;
            p->cachedLba = lba;
        }
        const size_t take = (4096u - within < length) ? (4096u - within) : length;
        memcpy(out, p->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

static bool loadBtFwFile(FatVolume *vol, const char *p1, const char *p2, uint8_t **outBuf, size_t *outLen) {
    const char *cands[2] = { p1, p2 };
    for (int i = 0; i < 2; ++i) {
        FatFile f = {};
        if (fat_open(vol, cands[i], &f) != FatOk || !f.size || f.size > 512u * 1024u) continue;
        uint8_t *buf = reinterpret_cast<uint8_t *>(IOMallocData(f.size));
        if (!buf) return false;
        if (fat_read(vol, &f, 0, buf, f.size) != FatOk) {
            IOFreeData(buf, f.size);
            continue;
        }
        *outBuf = buf;
        *outLen = f.size;
        return true;
    }
    return false;
}

/* ---- Self-contained read-only FAT12 fallback for small Qualcomm BTFM/bluetooth_a partitions ---- */
struct Fat12Vol {
    UfsFatCtx *ctx;
    uint64_t partBytes;
    uint32_t bps;
    uint32_t spc;
    uint32_t clusterBytes;
    uint32_t clusters;
    uint32_t rootEntries;
    uint64_t fatOff;
    uint64_t rootOff;
    uint64_t dataOff;
};

static inline uint16_t rdLe16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t rdLe32(const uint8_t *p) {
    return (uint32_t)rdLe16(p) | ((uint32_t)rdLe16(p + 2) << 16);
}
static inline uint8_t toUp(char c) {
    return (uint8_t)((c >= 'a' && c <= 'z') ? (c - 32) : c);
}

static bool fat12MakeShortName(const char *name, size_t len, uint8_t out[11]) {
    size_t dot = len;
    for (size_t i = 0; i < len; ++i) {
        if (name[i] == '.') { if (dot != len) return false; dot = i; }
    }
    const size_t ext = (dot < len) ? (len - dot - 1u) : 0u;
    if (dot == 0u || dot > 8u || ext > 3u || (dot < len && ext == 0u)) return false;
    for (int i = 0; i < 11; ++i) out[i] = ' ';
    for (size_t i = 0; i < dot; ++i) out[i] = toUp(name[i]);
    for (size_t i = 0; i < ext; ++i) out[8u + i] = toUp(name[dot + 1u + i]);
    return true;
}

static bool fat12NextCluster(const Fat12Vol *v, uint32_t cl, uint32_t *nextOut) {
    uint8_t pair[2] = {};
    uint64_t at = v->fatOff + (uint64_t)cl + (uint64_t)(cl >> 1);
    if (at + 2u > v->partBytes) return false;
    if (btUfsReadCb(v->ctx, at, pair, 2u) != 0) return false;
    uint16_t raw = rdLe16(pair);
    *nextOut = (cl & 1u) ? (uint32_t)(raw >> 4) : (uint32_t)(raw & 0x0FFFu);
    return true;
}

static bool fat12Mount(BtState *st, const char *partName, UfsFatCtx *ctx, uint64_t partBytes, Fat12Vol *v) {
    uint8_t b[512] = {};
    if (partBytes < 512u || btUfsReadCb(ctx, 0, b, 512u) != 0) {
        btLogf(st, "[bt] UFS %s: sector0 read failed\n", partName);
        return false;
    }
    const uint16_t sig   = rdLe16(b + 510);
    const uint32_t bps   = rdLe16(b + 11);
    const uint32_t spc   = b[13];
    const uint32_t res   = rdLe16(b + 14);
    const uint32_t fats  = b[16];
    const uint32_t root  = rdLe16(b + 17);
    const uint32_t tot   = rdLe16(b + 19) ? (uint32_t)rdLe16(b + 19) : rdLe32(b + 32);
    const uint32_t fatsz = rdLe16(b + 22) ? (uint32_t)rdLe16(b + 22) : rdLe32(b + 36);
    uint64_t rootSec = (bps > 0u) ? (((uint64_t)root * 32u + bps - 1u) / bps) : 0u;
    uint64_t dataSec = (uint64_t)res + (uint64_t)fats * fatsz + rootSec;
    uint64_t cl = (spc > 0u && tot > dataSec) ? ((tot - dataSec) / spc) : 0u;

    char fsTag[9] = {};
    for (int i = 0; i < 8; ++i) {
        uint8_t c = b[54 + i];
        fsTag[i] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : '.';
    }
    btLogf(st, "[bt] UFS %s BPB: sig=0x%04x bps=%u spc=%u res=%u fats=%u root=%u tot=%u fatsz=%u cl=%llu fs='%s'\n",
           partName, sig, bps, spc, res, fats, root, tot, fatsz, (unsigned long long)cl, fsTag);

    if (sig != 0xAA55u || bps < 512u || bps > 4096u || (bps & (bps - 1u)) != 0u) return false;
    if (spc == 0u || (spc & (spc - 1u)) != 0u || res == 0u || fats == 0u || fatsz == 0u || root == 0u) return false;
    if (tot <= dataSec || (uint64_t)tot * bps > partBytes) return false;
    if (cl < 1u || cl >= 4085u) return false;
    if (((uint64_t)fatsz * bps * 2u) / 3u < cl + 2u) return false;

    v->ctx          = ctx;
    v->partBytes    = partBytes;
    v->bps          = bps;
    v->spc          = spc;
    v->clusterBytes = bps * spc;
    v->clusters     = (uint32_t)cl;
    v->rootEntries  = root;
    v->fatOff       = (uint64_t)res * bps;
    v->rootOff      = ((uint64_t)res + (uint64_t)fats * fatsz) * bps;
    v->dataOff      = dataSec * bps;
    return true;
}

static bool fat12FindInDir(const Fat12Vol *v, uint32_t dirCl, const char *name, size_t nlen,
                           uint32_t *outCl, uint32_t *outSize, bool *outDir) {
    uint8_t want[11];
    const bool hasShort = fat12MakeShortName(name, nlen, want);
    static const uint8_t kLfnSlots[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    uint16_t lfnText[20 * 13] = {};
    uint8_t lfnValid = 0, lfnNext = 0, lfnSum = 0, lfnCnt = 0;

    auto shortSum = [](const uint8_t *d) -> uint8_t {
        uint8_t s = 0;
        for (int i = 0; i < 11; ++i) s = (uint8_t)(((s & 1u) << 7) + (s >> 1) + d[i]);
        return s;
    };

    const bool fixed = (dirCl == 0u);
    uint32_t cl = dirCl;
    uint32_t walked = 0u;
    uint8_t chunk[512];

    while (true) {
        uint64_t at = 0u, left = 0u;
        if (fixed) {
            at = v->rootOff;
            left = (uint64_t)v->rootEntries * 32u;
        } else {
            if (cl < 2u || cl - 2u >= v->clusters || walked++ > v->clusters) return false;
            at = v->dataOff + (uint64_t)(cl - 2u) * v->clusterBytes;
            left = v->clusterBytes;
        }
        while (left > 0u) {
            const size_t n = (left < sizeof(chunk)) ? (size_t)left : sizeof(chunk);
            if (at + n > v->partBytes || btUfsReadCb(v->ctx, at, chunk, n) != 0) return false;
            for (size_t e = 0; e + 32u <= n; e += 32u) {
                const uint8_t *d = chunk + e;
                if (d[0] == 0u) return false;
                if (d[0] == 0xE5u) { lfnValid = 0u; continue; }
                if ((d[11] & 0x3Fu) == 0x0Fu) {
                    const uint8_t seq = d[0] & 0x1Fu;
                    if (d[0] & 0x40u) {
                        lfnValid = (seq >= 1u && seq <= 20u) ? 1u : 0u;
                        lfnCnt = seq;
                        lfnSum = d[13];
                    } else if (!lfnValid || seq != lfnNext - 1u || d[13] != lfnSum) {
                        lfnValid = 0u;
                    }
                    if (lfnValid) {
                        lfnNext = seq;
                        for (int k = 0; k < 13; ++k) lfnText[(seq - 1u) * 13u + k] = rdLe16(d + kLfnSlots[k]);
                    }
                    continue;
                }
                bool same = false;
                if (lfnValid && lfnNext == 1u && shortSum(d) == lfnSum) {
                    size_t ln = 0;
                    while (ln < (size_t)lfnCnt * 13u && lfnText[ln] != 0u && lfnText[ln] != 0xFFFFu) ++ln;
                    if (ln == nlen) {
                        same = true;
                        for (size_t i = 0; i < ln; ++i) {
                            if (lfnText[i] > 0x7Fu || toUp((char)lfnText[i]) != toUp(name[i])) { same = false; break; }
                        }
                    }
                }
                lfnValid = 0u;
                if (d[11] & 0x08u) continue;
                if (!same && hasShort) {
                    same = true;
                    for (int i = 0; i < 11; ++i) {
                        if (toUp((char)d[i]) != want[i]) { same = false; break; }
                    }
                }
                if (same) {
                    *outCl   = rdLe16(d + 26);
                    *outSize = rdLe32(d + 28);
                    *outDir  = (d[11] & 0x10u) != 0u;
                    return true;
                }
            }
            at += n;
            left -= n;
        }
        if (fixed) return false;
        uint32_t next = 0u;
        if (!fat12NextCluster(v, cl, &next)) return false;
        if (next < 2u || next - 2u >= v->clusters) return false;
        cl = next;
    }
}

static bool fat12LoadPath(const Fat12Vol *v, const char *p1, const char *p2, uint8_t **outBuf, size_t *outLen) {
    const char *cands[2] = { p1, p2 };
    for (int ci = 0; ci < 2; ++ci) {
        const char *path = cands[ci];
        uint32_t curCl = 0u, curSz = 0u;
        bool curDir = true;
        bool ok = true;
        while (*path) {
            while (*path == '/') ++path;
            size_t n = 0;
            while (path[n] && path[n] != '/') ++n;
            if (!n) break;
            if (!curDir || !fat12FindInDir(v, curCl, path, n, &curCl, &curSz, &curDir)) { ok = false; break; }
            path += n;
        }
        if (!ok || curDir || curSz == 0u || curSz > 512u * 1024u) continue;

        uint8_t *buf = reinterpret_cast<uint8_t *>(IOMallocData(curSz));
        if (!buf) return false;
        uint32_t cl = curCl, walked = 0u;
        size_t remain = curSz, done = 0u;
        bool readOk = true;
        while (remain > 0u) {
            if (cl < 2u || cl - 2u >= v->clusters || ++walked > v->clusters) { readOk = false; break; }
            const size_t take = (remain < v->clusterBytes) ? remain : (size_t)v->clusterBytes;
            const uint64_t off = v->dataOff + (uint64_t)(cl - 2u) * v->clusterBytes;
            if (off + take > v->partBytes || btUfsReadCb(v->ctx, off, buf + done, take) != 0) { readOk = false; break; }
            done += take;
            remain -= take;
            if (remain > 0u) {
                uint32_t next = 0u;
                if (!fat12NextCluster(v, cl, &next)) { readOk = false; break; }
                cl = next;
            }
        }
        if (readOk) {
            *outBuf = buf;
            *outLen = curSz;
            return true;
        }
        IOFreeData(buf, curSz);
    }
    return false;
}

static bool loadFirmwareFromUfs(BtState *st, uint8_t **tlvBuf, size_t *tlvLen, uint8_t **nvmBuf, size_t *nvmLen) {
    if (!native_ufs_part_find || !native_ufs_part_read) {
        btLogf(st, "[bt] UFS partition API unavailable\n");
        st->lastErr = -401;
        return false;
    }
    UfsFatCtx *ctx = reinterpret_cast<UfsFatCtx *>(IOMallocData(sizeof(UfsFatCtx)));
    FatVolume *vol = reinterpret_cast<FatVolume *>(IOMallocData(sizeof(FatVolume)));
    if (!ctx || !vol) {
        if (ctx) IOFreeData(ctx, sizeof(UfsFatCtx));
        if (vol) IOFreeData(vol, sizeof(FatVolume));
        st->lastErr = -402;
        return false;
    }

    static const char *const kParts[6] = { "bluetooth_a", "bluetooth_b", "btfm_a", "btfm_b", "modem_a", "modem_b" };
    bool ok = false;
    for (int i = 0; i < 6 && !ok; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(kParts[i], &ctx->lun, &ctx->first, &blocks)) {
            btLogf(st, "[bt] UFS part %s: not found\n", kParts[i]);
            continue;
        }
        ctx->cachedLba = UINT64_MAX;
        const uint64_t partBytes = blocks * 4096ULL;
        ctx->partBytes = partBytes;
        bzero(vol, sizeof(FatVolume));
        int fmRc = fat_mount(vol, partBytes, btUfsReadCb, ctx);

        uint8_t *tb = nullptr, *nb = nullptr;
        size_t tl = 0, nl = 0;
        bool gotT = false, gotN = false;
        const char *fsKind = "FAT16/32";

        /* Qualcomm BTFM/bluetooth_a is formatted as 64 MiB FAT16 (tot=16384*4096) then truncated to 4 MiB (1024 blks). */
        if (fmRc != FatOk) {
            uint8_t bpb[512] = {};
            if (partBytes >= 512u && btUfsReadCb(ctx, 0, bpb, 512u) == 0 && rdLe16(bpb + 510) == 0xAA55u) {
                const uint32_t bps = rdLe16(bpb + 11);
                const uint32_t tot = rdLe16(bpb + 19) ? (uint32_t)rdLe16(bpb + 19) : rdLe32(bpb + 32);
                const uint64_t bpbBytes = (uint64_t)tot * (uint64_t)bps;
                if (bps >= 512u && bps <= 4096u && (bps & (bps - 1u)) == 0u &&
                    bpbBytes > partBytes && bpbBytes <= 256ULL * 1024ULL * 1024ULL) {
                    bzero(vol, sizeof(FatVolume));
                    fmRc = fat_mount(vol, bpbBytes, btUfsReadCb, ctx);
                    if (fmRc == FatOk) {
                        fsKind = "FAT16-trunc";
                        btLogf(st, "[bt] UFS %s: mounted truncated FAT (bpb=%llu B, phys=%llu B)\n",
                               kParts[i], (unsigned long long)bpbBytes, (unsigned long long)partBytes);
                    }
                }
            }
        }

        if (fmRc == FatOk) {
            gotT = loadBtFwFile(vol, "image/msbtfw12.tlv", "msbtfw12.tlv", &tb, &tl);
            gotN = loadBtFwFile(vol, "image/msnv12.bin",   "msnv12.bin",   &nb, &nl);
        } else {
            fsKind = "FAT12";
            Fat12Vol f12 = {};
            if (fat12Mount(st, kParts[i], ctx, partBytes, &f12)) {
                gotT = fat12LoadPath(&f12, "image/msbtfw12.tlv", "msbtfw12.tlv", &tb, &tl);
                gotN = fat12LoadPath(&f12, "image/msnv12.bin",   "msnv12.bin",   &nb, &nl);
            } else {
                btLogf(st, "[bt] Probe UFS %s (lun=%u blks=%llu): fat_mount=%d and not FAT12\n",
                       kParts[i], ctx->lun, (unsigned long long)blocks, fmRc);
                continue;
            }
        }

        btLogf(st, "[bt] Probe UFS %s (%s lun=%u blks=%llu): tlv=%d(%zu B) nvm=%d(%zu B)\n",
               kParts[i], fsKind, ctx->lun, (unsigned long long)blocks, gotT ? 1 : 0, tl, gotN ? 1 : 0, nl);
        if (gotT && gotN) {
            *tlvBuf = tb; *tlvLen = tl;
            *nvmBuf = nb; *nvmLen = nl;
            strlcpy(st->fwPart, kParts[i], sizeof(st->fwPart));
            st->tlvBytes = (uint32_t)tl;
            st->nvmBytes = (uint32_t)nl;
            ok = true;
        } else {
            if (tb) IOFreeData(tb, tl);
            if (nb) IOFreeData(nb, nl);
        }
    }

    IOFreeData(vol, sizeof(FatVolume));
    IOFreeData(ctx, sizeof(UfsFatCtx));
    if (!ok) st->lastErr = -403;
    return ok;
}

static bool qcaSwitchBaud(BtState *st, uint32_t baud, uint8_t baudCode) {
    /*
     * Factory QTI HAL SetBaudRateReq sequence (android.hardware.bluetooth@1.0-impl-qti.so 0x6a7e0..0x6a960):
     *   1. Flow OFF (hold RTS high via UART_MANUAL_RFR=0x3)
     *   2. Send EDL_SET_BAUDRATE (0xFC48, code) at current baud (115200)
     *   3. Sleep 20 ms for TX drain + SoC baud switch
     *   4. Switch host GENI UART clock to target baud (3.2 Mbps)
     *   5. Flow ON (UART_MANUAL_RFR=0x0) and read 0x0E/0xFF ACK AT NEW BAUD!
     */
    wr32(st->se, kUartManualRfr, 0x80000002u); /* BIT(31) MANUAL_RFR_EN | BIT(1) RFR_NOT_READY (Flow OFF, msm_geni_serial.ko) */
    if (!h4SendCmd(st, kEdlBaudOpcode, &baudCode, 1u, 300u)) {
        wr32(st->se, kUartManualRfr, 0u);
        btLogf(st, "[bt] SET_BAUDRATE(%u, code=0x%02x) TX failed err=%d\n", baud, baudCode, st->lastErr);
        return false;
    }

    IOSleep(20);
    uartStopRx(st);
    setQup1Se2Clock(st, baud);
    st->rxHead = st->rxTail = 0u;
    uartStartRx(st);
    wr32(st->se, kUartManualRfr, 0u); /* HW auto-RFR (Flow ON) */

    uint8_t ec = 0, pl = 0, p[256];
    bool ack = h4ReadEvent(st, &ec, p, &pl, 500u);
    btLogf(st, "[bt] SET_BAUDRATE(%u) ack=%d ec=0x%02x len=%u b0..4=%02x %02x %02x %02x %02x\n",
           baud, ack ? 1 : 0, ec, pl,
           pl>0?p[0]:0, pl>1?p[1]:0, pl>2?p[2]:0, pl>3?p[3]:0, pl>4?p[4]:0);
    return ack;
}

static bool qcaSendPatchConfig(BtState *st) {
    /* Linux btqca.c qca_send_patch_config_cmd: { 0x28, 0x01, 0, 0, 0 } wrapped in 0xFC00 */
    const uint8_t cmd[5] = { kEdlPatchCfgCmd, 0x01u, 0x00u, 0x00u, 0x00u };
    if (!h4SendCmd(st, kEdlPatchOpcode, cmd, 5u, 500u)) return false;
    uint8_t ec = 0, pl = 0, p[256];
    bool ok = false;
    const uint64_t dl = nowUs() + 800000ULL;
    while (nowUs() < dl) {
        if (!h4ReadEvent(st, &ec, p, &pl, 300u)) break;
        if (ec == 0xFFu || ec == 0x0Eu) {
            btLogf(st, "[bt] PATCH_CONFIG rsp ec=0x%02x len=%u b0..5=%02x %02x %02x %02x %02x %02x\n",
                   ec, pl, pl>0?p[0]:0, pl>1?p[1]:0, pl>2?p[2]:0, pl>3?p[3]:0, pl>4?p[4]:0, pl>5?p[5]:0);
            ok = true;
            if (ec == 0x0Eu) break;
        }
    }
    return ok;
}

static bool qcaDownloadTlvStream(BtState *st, const uint8_t *data, size_t len, bool waitAckEveryChunk,
                                 const char *tag, uint32_t *outChunks) {
    if (len <= 4u) return false;
    /* Factory QTI HAL (GetTlvFile + TlvDnldSegment 0x72e28): send ENTIRE buffer from offset 0 in 243B (0xF3) chunks! */
    const uint8_t *ptr = data;
    size_t remain = len;
    uint32_t chunks = 0u;

    while (remain > 0u) {
        const uint8_t segLen = (remain > kTlvChunkSize) ? (uint8_t)kTlvChunkSize : (uint8_t)remain;
        uint8_t cmd[2 + kTlvChunkSize];
        cmd[0] = kEdlTlvReqCmd;
        cmd[1] = segLen;
        memcpy(cmd + 2, ptr, segLen);

        if (!h4SendCmd(st, kEdlPatchOpcode, cmd, (uint8_t)(2u + segLen), 1500u)) {
            btLogf(st, "[bt] %s chunk %u TX failed err=%d ios=0x%x\n",
                   tag, chunks, st->lastErr, rd32(st->se, kGeniIos));
            return false;
        }

        const bool isLast = (remain <= kTlvChunkSize);
        if (waitAckEveryChunk || isLast) {
            uint8_t ec = 0, pl = 0, p[256];
            bool gotAck = false;
            const uint64_t dl = nowUs() + 2000000ULL;
            while (nowUs() < dl) {
                if (!h4ReadEvent(st, &ec, p, &pl, 800u)) break;
                if (ec == 0xFFu) {
                    if (pl >= 2u && p[1] != 0x00u) {
                        btLogf(st, "[bt] %s chunk %u VSE err=0x%02x (b0..3=%02x %02x %02x %02x)\n",
                               tag, chunks, p[1], p[0], p[1], pl>2?p[2]:0, pl>3?p[3]:0);
                        return false;
                    }
                    gotAck = true;
                    break;
                } else if (ec == 0x0Eu) {
                    uint8_t hciSt = (pl >= 4u) ? p[3] : 0xFFu;
                    uint8_t edlSt = (pl >= 6u) ? p[5] : 0x00u;
                    if (isLast || hciSt != 0u || edlSt != 0u) {
                        btLogf(st, "[bt] %s chunk %u CC len=%u b0..5=%02x %02x %02x %02x %02x %02x\n",
                               tag, chunks, pl,
                               pl>0?p[0]:0, pl>1?p[1]:0, pl>2?p[2]:0, pl>3?p[3]:0, pl>4?p[4]:0, pl>5?p[5]:0);
                    }
                    if (hciSt != 0u || edlSt != 0u) {
                        return false;
                    }
                    gotAck = true;
                    break;
                }
            }
            if (!gotAck) {
                btLogf(st, "[bt] %s chunk %u ACK timeout (remain=%zu rxTot=%u ios=0x%x)\n",
                       tag, chunks, remain, st->rxBytes, rd32(st->se, kGeniIos));
                return false;
            }
        }
        ptr += segLen;
        remain -= segLen;
        chunks++;
    }
    if (outChunks) *outChunks = chunks;
    return true;
}

static void patchNvmInMemory(BtState *st, uint8_t *nvm, size_t nvmLen, uint8_t baudCode) {
    size_t off = 4u;
    while (off + 12u <= nvmLen) {
        uint16_t tid  = (uint16_t)nvm[off] | ((uint16_t)nvm[off + 1u] << 8);
        uint16_t tlen = (uint16_t)nvm[off + 2u] | ((uint16_t)nvm[off + 3u] << 8);
        if (off + 12u + tlen > nvmLen) break;
        uint8_t *p = nvm + off + 12u;
        if (tid == 2u && tlen == 6u) {
            /* Deterministic locally-administered unicast MAC: 02:86:35:67:50:02 (LE) */
            p[0] = 0x02u; p[1] = 0x50u; p[2] = 0x67u; p[3] = 0x35u; p[4] = 0x86u; p[5] = 0x02u;
            btLogf(st, "[bt] NVM Tag 2 patched BD_ADDR -> 02:86:35:67:50:02\n");
        } else if (tid == 17u && tlen >= 2u) {
            uint8_t oldB = p[1];
            p[1] = baudCode;
            btLogf(st, "[bt] NVM Tag 17 baudCode 0x%02x -> 0x%02x (flags=0x%02x)\n", oldB, baudCode, p[0]);
        } else if (tid == 27u && tlen >= 1u) {
            uint8_t oldS = p[0];
            p[0] = (uint8_t)(p[0] & ~0x01u);
            btLogf(st, "[bt] NVM Tag 27 deepSleep 0x%02x -> 0x%02x\n", oldS, p[0]);
        }
        off += 12u + tlen;
    }
}

static bool downloadFirmware(BtState *st) {
    uint8_t *tlvBuf = nullptr, *nvmBuf = nullptr;
    size_t tlvLen = 0, nvmLen = 0;
    if (!loadFirmwareFromUfs(st, &tlvBuf, &tlvLen, &nvmBuf, &nvmLen)) {
        return false;
    }

    uint32_t forceBaud = 0u;
    PE_parse_boot_argn("peridot-bt-baud", &forceBaud, sizeof(forceBaud));
    bool useHighSpeed = (forceBaud != 115200u);
    uint8_t targetCode = useHighSpeed ? kQcaBaud3200000 : kQcaBaud115200;

    if (useHighSpeed) {
        if (!qcaSwitchBaud(st, 3200000u, kQcaBaud3200000)) {
            btLogf(st, "[bt] WARN: 3.2Mbps baud switch ACK missing, continuing at %u bps\n", st->curBaud);
        }
    }

    (void)qcaSendPatchConfig(st);

    /* Factory TlvDnldReq (0x6dbc0): for TLV_TYPE_PATCH (type=1), byte[14]==3 means SKIP_EVT_VSE_CC (ACK last chunk only) */
    const uint8_t tlvType = (tlvLen > 0u) ? tlvBuf[0] : 0u;
    const uint8_t dlMode  = (tlvLen > 14u) ? tlvBuf[14] : 0u;
    const bool tlvWaitEach = !(tlvType == 1u && dlMode == 3u);
    btLogf(st, "[bt] TLV hdr type=%u dlMode=%u waitEach=%d len=%zu\n", tlvType, dlMode, tlvWaitEach ? 1 : 0, tlvLen);

    uint64_t t0 = nowUs();
    bool ok = qcaDownloadTlvStream(st, tlvBuf, tlvLen, tlvWaitEach, "TLV", &st->tlvChunks);
    uint64_t dtTlv = (nowUs() - t0) / 1000ULL;
    btLogf(st, "[bt] TLV patch download ok=%d chunks=%u bytes=%zu in %llu ms\n",
           ok ? 1 : 0, st->tlvChunks, tlvLen, (unsigned long long)dtTlv);

    if (ok) {
        patchNvmInMemory(st, nvmBuf, nvmLen, targetCode);
        uint64_t t1 = nowUs();
        /* NVM (type=2): always waits ACK on every chunk per TlvDnldReq */
        ok = qcaDownloadTlvStream(st, nvmBuf, nvmLen, true, "NVM", &st->nvmChunks);
        uint64_t dtNvm = (nowUs() - t1) / 1000ULL;
        btLogf(st, "[bt] NVM config download ok=%d chunks=%u bytes=%zu in %llu ms\n",
               ok ? 1 : 0, st->nvmChunks, nvmLen, (unsigned long long)dtNvm);
    }

    IOFreeData(tlvBuf, tlvLen);
    IOFreeData(nvmBuf, nvmLen);

    if (!ok) {
        st->lastErr = -410;
        return false;
    }

    IOSleep(150);
    st->stage = 4u;
    syncStats(st);
    return true;
}

/* ---- Stage 5: Standard HCI Initialization ---- */
static bool hciInitController(BtState *st) {
    uint8_t rsp[256];
    uint8_t rlen = 0;

    bool resetOk = false;
    for (int i = 0; i < 3 && !resetOk; ++i) {
        resetOk = hciSyncCmd(st, 0x0C03u, nullptr, 0u, rsp, &rlen, 1000u);
        if (!resetOk) IOSleep(100);
    }
    btLogf(st, "[bt] HCI_Reset ok=%d\n", resetOk ? 1 : 0);
    if (!resetOk) { st->lastErr = -501; return false; }

    if (hciSyncCmd(st, 0x1001u, nullptr, 0u, rsp, &rlen, 500u) && rlen >= 9u) {
        st->hciVer       = rsp[1];
        st->hciRev       = (uint16_t)rsp[2] | ((uint16_t)rsp[3] << 8);
        st->lmpVer       = rsp[4];
        st->manufacturer = (uint16_t)rsp[5] | ((uint16_t)rsp[6] << 8);
        st->lmpSubver    = (uint16_t)rsp[7] | ((uint16_t)rsp[8] << 8);
        btLogf(st, "[bt] HCI_LocalVer hci=%u(rev=0x%04x) lmp=%u(sub=0x%04x) mfr=0x%04x\n",
               st->hciVer, st->hciRev, st->lmpVer, st->lmpSubver, st->manufacturer);
    }

    if (hciSyncCmd(st, 0x1009u, nullptr, 0u, rsp, &rlen, 500u) && rlen >= 7u) {
        memcpy(st->bdAddr, rsp + 1, 6u);
        st->bdAddrValid = 1u;
        btLogf(st, "[bt] BD_ADDR = %02X:%02X:%02X:%02X:%02X:%02X\n",
               st->bdAddr[5], st->bdAddr[4], st->bdAddr[3],
               st->bdAddr[2], st->bdAddr[1], st->bdAddr[0]);
    }

    const uint8_t evMask[8] = { 0xFFu, 0xFFu, 0xFBu, 0xFFu, 0x07u, 0xF8u, 0xBFu, 0x3Du };
    (void)hciSyncCmd(st, 0x0C01u, evMask, 8u, rsp, &rlen, 500u);

    const uint8_t leMask[8] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x07u, 0x00u, 0x00u, 0x00u };
    (void)hciSyncCmd(st, 0x2001u, leMask, 8u, rsp, &rlen, 500u);

    if (hciSyncCmd(st, 0x2003u, nullptr, 0u, rsp, &rlen, 500u) && rlen >= 9u) {
        btLogf(st, "[bt] LE_Features = %02x%02x%02x%02x %02x%02x%02x%02x\n",
               rsp[1], rsp[2], rsp[3], rsp[4], rsp[5], rsp[6], rsp[7], rsp[8]);
    }

    st->stage = 5u;
    syncStats(st);
    return true;
}

/* ---- Stage 6: Active BLE Scan Verification ---- */
static void parseBleAdvName(const uint8_t *ad, uint8_t adLen, char *outName, size_t outCap) {
    size_t i = 0;
    while (i + 1u < adLen) {
        uint8_t flen = ad[i];
        if (flen == 0u || i + 1u + flen > adLen) break;
        uint8_t ftype = ad[i + 1u];
        if (ftype == 0x09u || ftype == 0x08u) {
            size_t nlen = flen - 1u;
            if (nlen >= outCap) nlen = outCap - 1u;
            for (size_t k = 0; k < nlen; ++k) {
                uint8_t c = ad[i + 2u + k];
                outName[k] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : '.';
            }
            outName[nlen] = '\0';
            if (ftype == 0x09u) return;
        }
        i += 1u + flen;
    }
}

static void recordBleDevice(BtState *st, const uint8_t addr[6], uint8_t addrType, int8_t rssi,
                            const uint8_t *ad, uint8_t adLen) {
    st->bleAdvTotal++;
    char name[32] = {};
    parseBleAdvName(ad, adLen, name, sizeof(name));

    for (uint32_t i = 0; i < st->bleDevCount; ++i) {
        if (memcmp(st->bleDevs[i].addr, addr, 6u) == 0) {
            st->bleDevs[i].rssi = rssi;
            st->bleDevs[i].seenCount++;
            if (name[0] && !st->bleDevs[i].name[0]) {
                strlcpy(st->bleDevs[i].name, name, sizeof(st->bleDevs[i].name));
            }
            return;
        }
    }
    if (st->bleDevCount < kMaxBleDevs) {
        BleDevice &d = st->bleDevs[st->bleDevCount++];
        memcpy(d.addr, addr, 6u);
        d.addrType = addrType;
        d.rssi = rssi;
        d.seenCount = 1u;
        strlcpy(d.name, name, sizeof(d.name));
    }
}

static void runBleScan(BtState *st, uint32_t durationMs) {
    if (!st || st->stage < 5u) return;
    st->scanActive = 1u;
    uint8_t rsp[64];
    uint8_t rlen = 0;

    const uint8_t sp[7] = { 0x01u, 0x60u, 0x00u, 0x30u, 0x00u, 0x00u, 0x00u };
    bool spOk = hciSyncCmd(st, 0x200Bu, sp, 7u, rsp, &rlen, 500u);

    const uint8_t seOn[2] = { 0x01u, 0x00u };
    bool onOk = hciSyncCmd(st, 0x200Cu, seOn, 2u, rsp, &rlen, 500u);
    btLogf(st, "[bt] BLE scan start (%u ms): paramOk=%d enOk=%d\n", durationMs, spOk ? 1 : 0, onOk ? 1 : 0);

    if (onOk) {
        const uint64_t endUs = nowUs() + (uint64_t)durationMs * 1000ULL;
        while (nowUs() < endUs) {
            uint8_t ec = 0, pl = 0, p[256];
            if (!h4ReadEvent(st, &ec, p, &pl, 100u)) continue;
            if (ec == 0x3Eu && pl >= 12u && p[0] == 0x02u) {
                uint8_t numRep = p[1];
                uint32_t idx = 2u;
                for (uint8_t r = 0; r < numRep && idx + 10u <= pl; ++r) {
                    uint8_t addrType = p[idx + 1u];
                    const uint8_t *addr = &p[idx + 2u];
                    uint8_t adLen = p[idx + 8u];
                    if (idx + 9u + adLen + 1u > pl) break;
                    int8_t rssi = (int8_t)p[idx + 9u + adLen];
                    recordBleDevice(st, addr, addrType, rssi, &p[idx + 9u], adLen);
                    idx += 10u + adLen;
                }
            }
        }
        const uint8_t seOff[2] = { 0x00u, 0x00u };
        (void)hciSyncCmd(st, 0x200Cu, seOff, 2u, rsp, &rlen, 500u);
    }

    st->scanActive = 0u;
    if (st->stage == 5u) st->stage = 6u;
    btLogf(st, "[bt] BLE scan done: found %u unique devices (%u adv packets)\n",
           st->bleDevCount, st->bleAdvTotal);
    for (uint32_t i = 0; i < st->bleDevCount && i < 12u; ++i) {
        const BleDevice &d = st->bleDevs[i];
        btLogf(st, "  ble[%u] %02X:%02X:%02X:%02X:%02X:%02X rssi=%d cnt=%u name='%s'\n",
               i, d.addr[5], d.addr[4], d.addr[3], d.addr[2], d.addr[1], d.addr[0],
               (int)d.rssi, d.seenCount, d.name[0] ? d.name : "-");
    }
    syncStats(st);
}

/* ---- PERIDOT_F315_BT_HCI_BRIDGE: H4 RX Thread + Pipe Queues ---- */
static void hciBridgeResetQueuesLocked(BtHciBridge *br) {
    br->evtHead = br->evtTail = br->evtCount = 0u;
    br->aclHead = br->aclTail = br->aclCount = 0u;
    br->scoHead = br->scoTail = br->scoCount = 0u;
    bzero(br->rxSeq, sizeof(br->rxSeq));
    br->suppressCcOp = 0u;
    br->suppressCcSt = 0u;
    br->bleExtScanParamSent = 0u;
    br->bleExtScanEnabled = 0u;
    br->lastSynthWasQuietFce2 = 0u;
    br->lastSynthWasQuietFce9 = 0u;
    bzero(br->advSetRandApplied, sizeof(br->advSetRandApplied));
}

static void hciBridgeDrainUartLocked(BtState *st) {
    uartPumpRx(st);
    st->rxTail = st->rxHead;
}

static bool hciBridgeWriteUart(BtState *st, const uint8_t *buf, uint32_t len, uint32_t timeoutMs) {
    BtHciBridge *br = st ? st->bridge : nullptr;
    if (!br || !br->uartLock) return uartWrite(st, buf, len, timeoutMs);
    IOLockLock(br->uartLock);
    bool ok = uartWrite(st, buf, len, timeoutMs);
    IOLockUnlock(br->uartLock);
    return ok;
}

static bool hciBridgeSendInternalCmd(BtState *st, BtHciBridge *br,
                                     const uint8_t *h4, uint32_t len,
                                     uint16_t op, uint8_t *outSt) {
    if (outSt) *outSt = 0xFFu;
    if (!st || !br || !h4 || len < 4u) return false;
    IOLockLock(br->rxLock);
    br->suppressCcOp = op;
    br->suppressCcSt = 0xFFu;
    IOLockUnlock(br->rxLock);

    if (!hciBridgeWriteUart(st, h4, len, 500u)) {
        IOLockLock(br->rxLock);
        if (br->suppressCcOp == op) br->suppressCcOp = 0u;
        IOLockUnlock(br->rxLock);
        return false;
    }

    uint64_t deadline = 0ULL;
    clock_interval_to_deadline(200u, kMillisecondScale, &deadline);
    bool got = false;
    uint8_t stCode = 0xFFu;
    IOLockLock(br->rxLock);
    while (br->suppressCcOp == op &&
           __atomic_load_n(&br->hciOpen, __ATOMIC_ACQUIRE) != 0u) {
        int wr = IOLockSleepDeadline(br->rxLock, &br->rxCond, deadline, THREAD_UNINT);
        if (wr == THREAD_TIMED_OUT) break;
    }
    if (br->suppressCcOp == 0u) {
        got = true;
        stCode = br->suppressCcSt;
    } else if (br->suppressCcOp == op) {
        br->suppressCcOp = 0u;
    }
    IOLockUnlock(br->rxLock);
    if (outSt) *outSt = stCode;
    return got;
}

static inline uint32_t btNowMs(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns / 1000000ULL);
}

static void btRecordTrace(BtHciBridge *br, uint8_t dir, const uint8_t *pkt, uint32_t len) {
    if (!br || !pkt || len < 3u) return;
    uint8_t pt = pkt[0];
    if (pt == kH4Acl) return; // ACL tracked in per-second histogram
    if (pt == kH4Event && pkt[1] == 0x13u) return; // NumCompletedPackets noise
    if (pt == kH4Event && len >= 4u && pkt[1] == 0x3Eu && (pkt[3] == 0x02u || pkt[3] == 0x0Du)) return; // BLE ADV
    if (pt == kH4Cmd && len >= 4u) {
        uint16_t op = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
        if (op == 0xFC4Cu || op == 0xFE37u || op == 0xFE29u || op == 0xFE2Cu) return;
        if (op == 0xFCE9u && len >= 5u && pkt[4] == 0x4Du) return;
        if (op == 0xFCE2u && len >= 5u && pkt[4] == 0x2Du) return;
    }
    if (pt == kH4Event && len >= 6u && pkt[1] == 0x0Eu) {
        uint16_t op = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        if (op == 0xFC4Cu || op == 0xFE37u || op == 0xFE29u || op == 0xFE2Cu) return;
        if (op == 0xFCE9u && br->lastSynthWasQuietFce9 != 0u) return;
        if (op == 0xFCE2u && br->lastSynthWasQuietFce2 != 0u) return;
    }
    uint32_t idx = __atomic_fetch_add(&br->traceWr, 1u, __ATOMIC_RELAXED) & 63u;
    BtHciBridge::BtTraceRec &r = br->traceRing[idx];
    r.ms = btNowMs();
    r.dir = dir;
    r.ptype = pt;
    r.len = (uint16_t)(len > 65535u ? 65535u : len);
    uint32_t cp = (len < 12u) ? len : 12u;
    bzero(r.data, sizeof(r.data));
    memcpy(r.data, pkt, cp);
}

static void btRecordAclTick(BtHciBridge *br, uint8_t kind) {
    // kind: 0=aclTx, 1=aclRx, 2=vsSynth, 3=rxDrop
    if (!br) return;
    uint32_t ms = btNowMs();
    uint32_t sec = ms / 1000u;
    if (br->aclSecWr == 0u || br->curAclSec != sec) {
        uint32_t idx = br->aclSecWr & 31u;
        BtHciBridge::BtAclSecRec &s = br->aclSecRing[idx];
        bzero(&s, sizeof(s));
        s.sec = sec;
        br->curAclSec = sec;
        br->aclSecWr++;
    }
    BtHciBridge::BtAclSecRec &cur = br->aclSecRing[(br->aclSecWr - 1u) & 31u];
    if (kind == 0u) {
        if (cur.txPkts < 65535u) cur.txPkts++;
        if (br->lastAclTxMs != 0u && ms > br->lastAclTxMs) {
            uint32_t g = ms - br->lastAclTxMs;
            if (g > 65535u) g = 65535u;
            if (g > cur.maxTxGapMs) cur.maxTxGapMs = (uint16_t)g;
        }
        br->lastAclTxMs = ms;
    } else if (kind == 1u) {
        if (cur.rxPkts < 65535u) cur.rxPkts++;
        if (br->lastAclRxMs != 0u && ms > br->lastAclRxMs) {
            uint32_t g = ms - br->lastAclRxMs;
            if (g > 65535u) g = 65535u;
            if (g > cur.maxRxGapMs) cur.maxRxGapMs = (uint16_t)g;
        }
        br->lastAclRxMs = ms;
    } else if (kind == 2u) {
        if (cur.vsCnt < 65535u) cur.vsCnt++;
    } else if (kind == 3u) {
        if (cur.drp < 65535u) cur.drp++;
    }
}

static void btRecordAclSig(BtHciBridge *br, uint8_t dir, const uint8_t *pkt, uint32_t len) {
    if (!br || !pkt || len < 9u || len > 200u || pkt[0] != kH4Acl) return;
    uint16_t handle = (uint16_t)pkt[1] | ((uint16_t)(pkt[2] & 0x0Fu) << 8);
    uint16_t cid = (uint16_t)pkt[7] | ((uint16_t)pkt[8] << 8);
    uint32_t plen = len - 9u;
    uint32_t cp = (plen < 20u) ? plen : 20u;
    uint32_t ms = btNowMs();
    uint32_t wr = __atomic_load_n(&br->aclSigWr, __ATOMIC_RELAXED);
    uint32_t back = (wr < 4u) ? wr : 4u;
    uint32_t cmpLen = (cp < 4u) ? cp : 4u;
    for (uint32_t k = 1u; k <= back; ++k) {
        BtHciBridge::BtAclSigRec &prev = br->aclSigRing[(wr - k) & 63u];
        if (prev.dir == dir && prev.handle == handle && prev.cid == cid &&
            prev.len == (uint16_t)len && (ms >= prev.lastMs) && (ms - prev.lastMs) < 1500u &&
            (cmpLen == 0u || memcmp(prev.p, pkt + 9u, cmpLen) == 0)) {
            if (prev.rep < 65535u) prev.rep++;
            prev.lastMs = ms;
            return;
        }
    }
    uint32_t idx = __atomic_fetch_add(&br->aclSigWr, 1u, __ATOMIC_RELAXED) & 63u;
    BtHciBridge::BtAclSigRec &r = br->aclSigRing[idx];
    r.firstMs = ms;
    r.lastMs = ms;
    r.handle = handle;
    r.len = (uint16_t)len;
    r.cid = cid;
    r.rep = 1u;
    r.dir = dir;
    r.plen = (uint8_t)cp;
    r.pad[0] = 0u; r.pad[1] = 0u;
    bzero(r.p, sizeof(r.p));
    if (cp > 0u) memcpy(r.p, pkt + 9u, cp);
}

static void hciBridgeEnqueuePkt(BtState *st, BtHciBridge *br, const uint8_t *pkt, uint32_t len) {
    if (!br || !pkt || len == 0u || len > 1034u) return;
    uint8_t ptype = pkt[0];
    if (ptype == kH4Acl && len >= 5u) {
        uint16_t aclHandle = (uint16_t)pkt[1] | ((uint16_t)(pkt[2] & 0x0Fu) << 8);
        if (aclHandle == 0x0EDCu) {
            uint32_t d = br->hciQcaDiagDrops++;
            if (d < 4u) {
                btLogf(st, "[bt-hci] DROP QCA diag ACL#%u h=0x%04x len=%u [%02x %02x %02x %02x %02x %02x]\n",
                       d, aclHandle, len, pkt[1], pkt[2], pkt[3], pkt[4],
                       len > 5u ? pkt[5] : 0u, len > 6u ? pkt[6] : 0u);
            }
            return;
        }
    }
    bool enq = false;

    if (gQcaBtMode == 1u && qbt_transport_active()) {
        uint32_t sent = qbt_transport_receive(pkt, len);
        gQbtRxBytes += sent;
        br->hciRxPkts++;
        btRecordTrace(br, 1u, pkt, len);
        return;
    }

    IOLockLock(br->rxLock);
    if (ptype == kH4Event && len >= 7u && pkt[1] == 0x0Eu && br->suppressCcOp != 0u) {
        uint16_t ccOp = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        if (ccOp == br->suppressCcOp) {
            br->suppressCcSt = pkt[6];
            br->suppressCcOp = 0u;
            IOLockWakeup(br->rxLock, &br->rxCond, false);
            IOLockUnlock(br->rxLock);
            return;
        }
    }
    if (ptype == kH4Event && len <= sizeof(br->evtQ[0].data)) {
        if (br->evtCount < kHciEvtSlots) {
            HciPktSlot272 &slot = br->evtQ[br->evtHead];
            slot.len = (uint16_t)len;
            memcpy(slot.data, pkt, len);
            /* PERIDOT_F327: WCN6750 0x1002 supported-commands lacks 0x0C5B (octet18 bit3); bluetoothd aborts init. */
            if (len >= 71u && slot.data[1] == 0x0Eu && slot.data[4] == 0x02u &&
                slot.data[5] == 0x10u && slot.data[6] == 0x00u) {
                uint8_t oldB18 = slot.data[7u + 18u];
                slot.data[7u + 18u] = (uint8_t)(oldB18 | 0x08u);
                if (br->supCmdPatchCnt++ < 4u) {
                    btLogf(st, "[bt-hci] Patch 0x1002 supportedCmds[18]: 0x%02x -> 0x%02x (enable 0x0C5B)\n",
                           oldB18, (unsigned)slot.data[7u + 18u]);
                }
            }
            br->evtHead = (br->evtHead + 1u) % kHciEvtSlots;
            br->evtCount++;
            enq = true;
        } else {
            br->hciRxDrops++;
        }
    } else if (ptype == kH4Acl && len <= sizeof(br->aclQ[0].data)) {
        if (br->aclCount < kHciAclSlots) {
            HciPktSlot1036 &slot = br->aclQ[br->aclHead];
            slot.len = (uint16_t)len;
            memcpy(slot.data, pkt, len);
            br->aclHead = (br->aclHead + 1u) % kHciAclSlots;
            br->aclCount++;
            br->aclRxCnt++;
            btRecordAclTick(br, 1u);
            enq = true;
        } else {
            br->hciRxDrops++;
            btRecordAclTick(br, 3u);
        }
    } else if (ptype == kH4Sco && len <= sizeof(br->scoQ[0].data)) {
        if (br->scoCount < kHciScoSlots) {
            HciPktSlot272 &slot = br->scoQ[br->scoHead];
            slot.len = (uint16_t)len;
            memcpy(slot.data, pkt, len);
            br->scoHead = (br->scoHead + 1u) % kHciScoSlots;
            br->scoCount++;
            enq = true;
        } else {
            br->hciRxDrops++;
        }
    }
    if (enq && ptype == kH4Event && len >= 4u && pkt[1] == 0x3Eu &&
        (pkt[3] == 0x02u || pkt[3] == 0x0Du)) {
        br->bleAdvRxCnt++;
    }
    if (enq) {
        br->hciRxPkts++;
        IOLockWakeup(br->rxLock, &br->rxCond, false);
    }
    IOLockUnlock(br->rxLock);

    if (enq && ptype == kH4Event) {
        btRecordTrace(br, 1u, pkt, len);
    } else if (enq && ptype == kH4Acl) {
        btRecordAclSig(br, 1u, pkt, len);
    }
    if (enq && ptype == kH4Event && len >= 7u && pkt[1] == 0x0Eu && pkt[6] != 0x00u && br->rxErrLogCnt < 64u) {
        uint32_t ei = br->rxErrLogCnt++;
        btLogf(st, "[bt-hci] RX-ERR#%u op=0x%04x st=0x%02x len=%u\n", ei,
               (unsigned)((uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8)), pkt[6], len);
    }
    bool skipRxLog = false;
    if (ptype == kH4Event && len >= 6u && pkt[1] == 0x0Eu) {
        uint16_t cop = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        if (cop == 0xFC4Cu) {
            if (br->hciVs4cLogged > 2u) skipRxLog = true;
        } else if (cop == 0xFE37u) {
            if (br->rxLogFe37++ >= 3u) skipRxLog = true;
        } else if (cop == 0xFE29u) {
            if (br->rxLogFe29++ >= 3u) skipRxLog = true;
        } else if (cop == 0xFE2Cu) {
            if (br->rxLogFe2c++ >= 3u) skipRxLog = true;
        } else if (cop == 0xFCE9u && br->lastSynthWasQuietFce9 != 0u) {
            if (br->rxLogFce9_4d++ >= 4u) skipRxLog = true;
        } else if (cop == 0xFCE2u && br->lastSynthWasQuietFce2 != 0u) {
            if (br->rxLogFce2Quiet++ >= 3u) skipRxLog = true;
        }
    } else if (ptype == kH4Event && len >= 4u && pkt[1] == 0x3Eu &&
               (pkt[3] == 0x02u || pkt[3] == 0x0Du)) {
        if (br->bleAdvLogCnt++ >= 6u) skipRxLog = true;
    } else if (ptype == kH4Acl && len >= 5u) {
        if (br->aclRxLogCnt++ >= 64u) skipRxLog = true;
    }
    if (enq && !skipRxLog && br->rxLogCnt < 1024u) {
        uint32_t idx = br->rxLogCnt++;
        if (ptype == kH4Event && len >= 3u) {
            uint8_t q[5] = {0, 0, 0, 0, 0};
            if (pkt[1] == 0x3Eu && len >= 4u) {
                for (uint32_t k = 0; k < 4u && 4u + k < len; ++k) q[k] = pkt[4u + k];
                btLogf(st, "[bt-hci] RX#%u EVT 0x3e len=%u sub=0x%02x p=[%02x %02x %02x %02x]\n",
                       idx, len, pkt[3], q[0], q[1], q[2], q[3]);
            } else if (pkt[1] == 0x03u || pkt[1] == 0x04u || pkt[1] == 0x05u || pkt[1] == 0x06u ||
                       pkt[1] == 0x07u || pkt[1] == 0x08u || pkt[1] == 0x31u || pkt[1] == 0x33u ||
                       pkt[1] == 0x36u) {
                for (uint32_t k = 0; k < 5u && 3u + k < len; ++k) q[k] = pkt[3u + k];
                btLogf(st, "[bt-hci] RX#%u EVT 0x%02x len=%u p=[%02x %02x %02x %02x %02x]\n",
                       idx, pkt[1], len, q[0], q[1], q[2], q[3], q[4]);
            } else {
                uint16_t op = (pkt[1] == 0x0Eu && len >= 6u)
                    ? (uint16_t)((uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8))
                    : 0u;
                uint8_t stCode = (pkt[1] == 0x0Eu && len >= 7u) ? pkt[6]
                               : ((pkt[1] == 0x0Fu && len >= 4u) ? pkt[3] : 0u);
                btLogf(st, "[bt-hci] RX#%u EVT 0x%02x len=%u op=0x%04x st=0x%02x\n",
                       idx, pkt[1], len, op, stCode);
            }
        } else if (ptype == kH4Acl && len >= 5u) {
            uint16_t h = (uint16_t)pkt[1] | ((uint16_t)(pkt[2] & 0x0Fu) << 8);
            if (len >= 9u) {
                btLogf(st, "[bt-hci] RX#%u ACL h=0x%04x len=%u l2=%02x%02x cid=%02x%02x\n",
                       idx, h, len, pkt[5], pkt[6], pkt[7], pkt[8]);
            } else {
                btLogf(st, "[bt-hci] RX#%u ACL h=0x%04x len=%u\n", idx, h, len);
            }
        } else {
            btLogf(st, "[bt-hci] RX#%u type=0x%02x len=%u\n", idx, ptype, len);
        }
    }
}

static bool hciBridgeHasDataLocked(const BtHciBridge *br, const AppleBTHciPipeReq *reqs, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t pid = reqs[i].pipeId;
        if (pid == 5u && br->evtCount > 0u) return true;
        if (pid == 6u && br->aclCount > 0u) return true;
        if (pid == 9u && br->scoCount > 0u) return true;
    }
    return false;
}

static void btH4RxThread(void *arg, wait_result_t) {
    BtState *st = reinterpret_cast<BtState *>(arg);
    BtHciBridge *br = st ? st->bridge : nullptr;
    if (!st || !br) return;

    __atomic_store_n(&br->rxThreadRunning, 1u, __ATOMIC_RELEASE);
    uint8_t chunk[512];
    uint8_t txBuf[512];
    uint32_t idlePolls = 0u;

    while (true) {
        const bool skActive = (gQcaBtMode == 1u && qbt_transport_active());
        if ((__atomic_load_n(&br->hciOpen, __ATOMIC_ACQUIRE) == 0u && !skActive) ||
            st->stage < 5u || !st->se) {
            idlePolls = 0u;
            br->asmPos = 0u;
            br->asmNeed = 0u;
            const bool dispOff = (&peridot_display_off) &&
                (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
            IOSleep(dispOff ? 250u : 15u);
            continue;
        }

        if (skActive) {
            for (int iter = 0; iter < 8; ++iter) {
                uint32_t txN = qbt_transport_tx_take(txBuf, sizeof(txBuf));
                if (!txN) break;
                if (hciBridgeWriteUart(st, txBuf, txN, 500u)) {
                    gQbtTxBytes += txN;
                    br->hciTxPkts++;
                    if (txN >= 4u) btRecordTrace(br, 0u, txBuf, txN);
                }
            }
        }

        uint32_t n = 0u;
        IOLockLock(br->uartLock);
        uartPumpRx(st);
        while (n < sizeof(chunk) && st->rxHead != st->rxTail) {
            chunk[n++] = st->rxRing[st->rxTail];
            st->rxTail = (st->rxTail + 1u) & (kRxRingCap - 1u);
        }
        IOLockUnlock(br->uartLock);

        if (n == 0u) {
            idlePolls++;
            const bool dispOffIdle = (&peridot_display_off) &&
                (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
            IOSleep((dispOffIdle && idlePolls >= 20u) ? 15u : 1u);
            continue;
        }
        idlePolls = 0u;

        for (uint32_t i = 0; i < n; ++i) {
            uint8_t b = chunk[i];
            if (br->asmPos == 0u) {
                if (b == kQcaIbsWakeInd) {
                    st->ibsWakeRx++;
                    uint8_t ack = kQcaIbsWakeAck;
                    (void)hciBridgeWriteUart(st, &ack, 1u, 50u);
                    continue;
                }
                if (b == kQcaIbsSleepInd) {
                    st->ibsSleepRx++;
                    continue;
                }
                if (b == kQcaIbsWakeAck) {
                    continue;
                }
                if (b == kH4Event) {
                    br->asmType = kH4Event;
                    br->asmBuf[0] = b;
                    br->asmPos = 1u;
                    br->asmNeed = 3u;
                } else if (b == kH4Acl) {
                    br->asmType = kH4Acl;
                    br->asmBuf[0] = b;
                    br->asmPos = 1u;
                    br->asmNeed = 5u;
                } else if (b == kH4Sco) {
                    br->asmType = kH4Sco;
                    br->asmBuf[0] = b;
                    br->asmPos = 1u;
                    br->asmNeed = 4u;
                } else {
                    br->hciRxBadSync++;
                    if (br->hciRxBadSync <= 12u) {
                        btLogf(st, "[bt-hci] RX resync skip byte 0x%02x (cnt=%u)\n", b, br->hciRxBadSync);
                    }
                }
                continue;
            }

            if (br->asmPos < sizeof(br->asmBuf)) {
                br->asmBuf[br->asmPos++] = b;
            } else {
                br->asmPos = 0u;
                br->asmNeed = 0u;
                continue;
            }

            if (br->asmType == kH4Event && br->asmPos == 3u) {
                br->asmNeed = 3u + (uint32_t)br->asmBuf[2];
            } else if (br->asmType == kH4Acl && br->asmPos == 5u) {
                uint32_t dlen = (uint32_t)br->asmBuf[3] | ((uint32_t)br->asmBuf[4] << 8);
                br->asmNeed = 5u + dlen;
            } else if (br->asmType == kH4Sco && br->asmPos == 4u) {
                br->asmNeed = 4u + (uint32_t)br->asmBuf[3];
            }

            if (br->asmNeed > 1034u) {
                btLogf(st, "[bt-hci] RX oversized frame type=0x%02x need=%u, resync\n",
                       br->asmType, br->asmNeed);
                br->asmPos = 0u;
                br->asmNeed = 0u;
                continue;
            }

            if (br->asmPos == br->asmNeed) {
                hciBridgeEnqueuePkt(st, br, br->asmBuf, br->asmNeed);
                br->asmPos = 0u;
                br->asmNeed = 0u;
            }
        }
    }
}


/* ---- PERIDOT_F316_CRASH_DIAG: Inspect bluetoothd/BlueTool .ips crash logs on disk2s1 ---- */
static bool btStrContainsI(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i]) {
            char a = p[i]; if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            char b = needle[i]; if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static const char *btFindSub(const char *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (!buf || !nlen || len < nlen) return nullptr;
    for (size_t i = 0; i + nlen <= len; ++i) {
        if (buf[i] == needle[0] && memcmp(buf + i, needle, nlen) == 0) {
            return buf + i;
        }
    }
    return nullptr;
}

static void btLogSanitizedSlice(BtState *st, const char *tag, const char *p, size_t len) {
    if (!p || !len) return;
    char line[220];
    size_t off = 0;
    while (off < len) {
        size_t ci = 0;
        while (off < len && ci < 180) {
            unsigned char c = (unsigned char)p[off++];
            if (c >= 32 && c < 127) line[ci++] = (char)c;
            else if (c == '\n' || c == '\r' || c == '\t') {
                if (ci == 0 || line[ci - 1] != ' ') line[ci++] = ' ';
            }
        }
        line[ci] = '\0';
        btLogf(st, "[bt-ips] %s: %s\n", tag, line);
    }
}

static void btInspectIpsFile(BtState *st, const char *path, vfs_context_t ctx) {
    vnode_t vp = NULLVP;
    int err = vnode_lookup(path, 0, &vp, ctx);
    if (err || !vp) {
        btLogf(st, "[bt-ips] open %s fail err=%d\n", path, err);
        return;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    uint64_t sz = (vnode_getattr(vp, &va, ctx) == 0) ? va.va_data_size : 0u;
    const size_t kMaxRead = 65536u;
    size_t toRead = (sz > kMaxRead) ? kMaxRead : (size_t)sz;
    char *buf = reinterpret_cast<char *>(IOMallocData(toRead + 1u));
    if (!buf) {
        vnode_put(vp);
        btLogf(st, "[bt-ips] OOM sz=%llu\n", (unsigned long long)sz);
        return;
    }
    size_t gotTotal = 0;
    while (gotTotal < toRead) {
        size_t chunk = toRead - gotTotal;
        if (chunk > 4096u) chunk = 4096u;
        int resid = 0;
        int rerr = vn_rdwr(UIO_READ, vp, buf + gotTotal, (int)chunk, (off_t)gotTotal,
                           UIO_SYSSPACE, IO_NODELOCKED, vfs_context_ucred(ctx),
                           &resid, vfs_context_proc(ctx));
        size_t got = chunk - (size_t)(resid > 0 ? resid : 0);
        gotTotal += got;
        if (rerr != 0 || got == 0) break;
    }
    vnode_put(vp);
    buf[gotTotal] = '\0';

    btLogf(st, "[bt-ips] === %s (sz=%llu read=%u) ===\n",
           path, (unsigned long long)sz, (uint32_t)gotTotal);

    btLogSanitizedSlice(st, "HDR", buf, gotTotal < 280u ? gotTotal : 280u);

    const char *pExc = btFindSub(buf, gotTotal, "\"exception\"");
    if (pExc) {
        size_t rem = gotTotal - (size_t)(pExc - buf);
        btLogSanitizedSlice(st, "EXC", pExc, rem < 420u ? rem : 420u);
    }
    const char *pTerm = btFindSub(buf, gotTotal, "\"termination\"");
    if (pTerm) {
        size_t rem = gotTotal - (size_t)(pTerm - buf);
        btLogSanitizedSlice(st, "TERM", pTerm, rem < 380u ? rem : 380u);
    }
    const char *pAsi = btFindSub(buf, gotTotal, "\"asi\"");
    if (pAsi) {
        size_t rem = gotTotal - (size_t)(pAsi - buf);
        btLogSanitizedSlice(st, "ASI", pAsi, rem < 420u ? rem : 420u);
    }
    const char *pLast = btFindSub(buf, gotTotal, "\"lastExceptionBacktrace\"");
    if (pLast) {
        size_t rem = gotTotal - (size_t)(pLast - buf);
        btLogSanitizedSlice(st, "LAST", pLast, rem < 540u ? rem : 540u);
    }
    const char *pTrig = btFindSub(buf, gotTotal, "\"triggered\":true");
    if (!pTrig) pTrig = btFindSub(buf, gotTotal, "\"triggered\" : true");
    if (pTrig) {
        size_t pos = (size_t)(pTrig - buf);
        size_t start = (pos > 160u) ? (pos - 160u) : 0u;
        size_t rem = gotTotal - start;
        btLogSanitizedSlice(st, "TRIG", buf + start, rem < 1400u ? rem : 1400u);
    }
    const char *pImgs = btFindSub(buf, gotTotal, "\"usedImages\"");
    if (pImgs) {
        size_t imgOff = (size_t)(pImgs - buf);
        const char *pBtImg = btFindSub(pImgs, gotTotal - imgOff, "bluetoothd");
        if (pBtImg) {
            size_t pos = (size_t)(pBtImg - buf);
            size_t start = (pos > 160u) ? (pos - 160u) : imgOff;
            size_t rem = gotTotal - start;
            btLogSanitizedSlice(st, "IMG", buf + start, rem < 360u ? rem : 360u);
        }
    }

    IOFreeData(buf, toRead + 1u);
}

static void btDumpCrashReports(BtState *st, const char *why) {
    vfs_context_t ctx = vfs_context_current();
    /* Verify IORegistry visibility in gIODTPlane */
    IORegistryEntry *dtBt  = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    IORegistryEntry *dtHci = IORegistryEntry::fromPath("/arm-io/bluetooth/AppleBTHci", gIODTPlane);
    IORegistryEntry *dtCh  = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    bool hasMac = dtBt && dtBt->getProperty("local-mac-address") != nullptr;
    bool hasPip = dtHci && dtHci->getProperty("pipes") != nullptr;
    bool hasChM = dtCh && dtCh->getProperty("mac-address-bluetooth0") != nullptr;
    if (dtBt)  dtBt->release();
    if (dtHci) dtHci->release();
    if (dtCh)  dtCh->release();
    btLogf(st, "[bt-ips] diag(%s): dtBt=%d(mac=%d) dtHci=%d(pipes=%d) chosenMac=%d\n",
           why, dtBt ? 1 : 0, hasMac ? 1 : 0, dtHci ? 1 : 0, hasPip ? 1 : 0, hasChM ? 1 : 0);

    static const char *const kDirs[] = {
        "/private/var/mobile/Library/Logs/CrashReporter",
        "/Library/Logs/CrashReporter",
        "/private/var/logs/CrashReporter",
    };
    char bestIps[320];
    bestIps[0] = '\0';

    char *dbuf = reinterpret_cast<char *>(IOMallocData(4096u));
    if (!dbuf) return;

    for (unsigned di = 0; di < 3u; ++di) {
        vnode_t dir = NULLVP;
        if (vnode_lookup(kDirs[di], 0, &dir, ctx) != 0 || !dir) continue;
        if (vnode_vtype(dir) != VDIR) { vnode_put(dir); continue; }
        off_t off = 0;
        unsigned total = 0, hits = 0;
        for (int eof = 0; !eof && total < 512u;) {
            uio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
            if (!uio) break;
            uio_addiov(uio, CAST_USER_ADDR_T(dbuf), 4096u);
            int cnt = 0;
            int rerr = VNOP_READDIR(dir, uio, 0, &eof, &cnt, ctx);
            size_t got = 4096u - (size_t)uio_resid(uio);
            off = uio_offset(uio);
            uio_free(uio);
            if (rerr || !got) break;
            for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
                const struct dirent *d = reinterpret_cast<const struct dirent *>(dbuf + at);
                if (!d->d_reclen) { eof = 1; break; }
                at += d->d_reclen;
                if (!d->d_ino || d->d_namlen == 0) continue;
                if ((d->d_namlen == 1 && d->d_name[0] == '.') ||
                    (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) continue;
                total++;
                char nm[160];
                size_t nl = d->d_namlen < 159u ? d->d_namlen : 159u;
                memcpy(nm, d->d_name, nl); nm[nl] = '\0';
                if (btStrContainsI(nm, "blue") || btStrContainsI(nm, "btserver")) {
                    hits++;
                    if (hits <= 12u) {
                        btLogf(st, "[bt-ips] hit %s/%s\n", kDirs[di], nm);
                    }
                    if (btStrContainsI(nm, ".ips") && btStrContainsI(nm, "bluetoothd")) {
                        snprintf(bestIps, sizeof(bestIps), "%s/%s", kDirs[di], nm);
                    } else if (!bestIps[0] && btStrContainsI(nm, ".ips")) {
                        snprintf(bestIps, sizeof(bestIps), "%s/%s", kDirs[di], nm);
                    }
                }
            }
        }
        vnode_put(dir);
        btLogf(st, "[bt-ips] dir %s total=%u btHits=%u\n", kDirs[di], total, hits);
    }
    IOFreeData(dbuf, 4096u);

    if (bestIps[0]) {
        btInspectIpsFile(st, bestIps, ctx);
    }
}

static void btRegisterAllServices(BtState *st);

static void qbtWakeCb(void *) {
}

static int qbtPowerCb(void *, bool enable) {
    __atomic_store_n(&gQbtPowerReq, enable ? 1u : 2u, __ATOMIC_RELEASE);
    return 0;
}

static void btWorker(void *arg, wait_result_t) {
    /* Wait for bsd_init to finish kern_control_init() and devfs_init() before
     * registering com.apple.uart.bluetooth, /dev/bt*, and BT IORegistry services. */
    IOSleep(4000);
    BtState *st = reinterpret_cast<BtState *>(arg);
    if (gQcaBtMode == 1u) {
        static const struct qbt_transport_ops kQbtOps = { nullptr, qbtWakeCb, qbtPowerCb };
        int qe = qbt_transport_init(&kQbtOps);
        btLogf(st, "[bt] qbt_transport_init rc=%d\n", qe);
    }
    btRegisterAllServices(st);
    btLogf(st, "[bt] ========== PERIDOT SM8635 WCN6750 (Moselle) BT f334 START (qca=%u) ==========\n", gQcaBtMode);

    /* Keep /defaults/vmm-present unchanged: sysctl_vmm_present() reads it live via
     * IODTGetDefault(), and clearing it also flips MobileGestalt/QuartzCore into the
     * physical-device path, which allocates compressed '&BGA' surfaces whose stride
     * NativeLegacyDisplay cannot validate (flips drop to 0). */

    if (peridot_qcom_wait_wpss_done) {
        peridot_qcom_wait_wpss_done(15000u);
    } else {
        IOSleep(1500);
    }

    if (!enableBtPowerAndGpios(st)) {
        btLogf(st, "[bt] ABORT at stage 1 (power/gpio) err=%d\n", st->lastErr);
        if (gQcaBtMode == 1u) qbt_transport_power_result(false, EIO, "pwr-fail", 0u);
        syncStats(st);
        return;
    }
    if (!initGeniUart(st)) {
        btLogf(st, "[bt] ABORT at stage 2 (uart) err=%d\n", st->lastErr);
        if (gQcaBtMode == 1u) qbt_transport_power_result(false, EIO, "uart-fail", 0u);
        syncStats(st);
        return;
    }
    if (!qcaReadSocVersion(st)) {
        btLogf(st, "[bt] ABORT at stage 3 (EDL ver) err=%d\n", st->lastErr);
        if (gQcaBtMode == 1u) qbt_transport_power_result(false, EIO, "edl-fail", 0u);
        syncStats(st);
        return;
    }
    if (!downloadFirmware(st)) {
        btLogf(st, "[bt] ABORT at stage 4 (firmware) err=%d\n", st->lastErr);
        if (gQcaBtMode == 1u) qbt_transport_power_result(false, EIO, "fw-fail", 0u);
        syncStats(st);
        return;
    }
    if (!hciInitController(st)) {
        btLogf(st, "[bt] ABORT at stage 5 (HCI init) err=%d\n", st->lastErr);
        if (gQcaBtMode == 1u) qbt_transport_power_result(false, EIO, "hci-fail", 0u);
        syncStats(st);
        return;
    }

    BtHciBridge *br = st->bridge;
    if (gQcaBtMode == 1u) {
        st->stage = 6u;
        btLogf(st, "[bt] QcaBluetooth mode: skipping boot BLE scan, publishing UART.SK\n");
        qbt_transport_power_result(true, 0, st->fwPart[0] ? st->fwPart : "bluetooth_a", st->curBaud);
    } else if (!br || (__atomic_load_n(&br->ucOpenWaiters, __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&br->hciOpen, __ATOMIC_ACQUIRE) == 0u)) {
        runBleScan(st, 800u);
    } else {
        st->stage = 6u;
        btLogf(st, "[bt] Skipping boot BLE scan: bluetoothd already waiting on AppleBTHci\n");
    }

    if (br) {
        thread_t rxTh = nullptr;
        if (kernel_thread_start(btH4RxThread, st, &rxTh) == KERN_SUCCESS && rxTh) {
            thread_deallocate(rxTh);
        }
    }

    IOLog("PeridotBt: f323 WCN6750 READY soc=0x%x rom=0x%x patch=0x%x baud=%u mfr=0x%x ble=%u\n",
          st->socId, st->romVer, st->patchVer, st->curBaud, st->manufacturer, st->bleDevCount);

    /* f317: deep-standby safe worker loop — no background VFS scans; [Z] triggers crash dump + BLE scan on demand. */
    while (true) {
        if (gQcaBtMode == 1u) {
            uint32_t preq = __atomic_exchange_n(&gQbtPowerReq, 0u, __ATOMIC_ACQ_REL);
            if (preq != 0u) {
                qbt_transport_power_result(preq == 1u, (st->stage >= 5u) ? 0 : EIO,
                                           st->fwPart[0] ? st->fwPart : "bluetooth_a", st->curBaud);
            }
        }
        const bool dispOff = (&peridot_display_off) &&
            (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
        uint32_t req = __atomic_exchange_n(&st->scanReqMs, 0u, __ATOMIC_ACQ_REL);
        if (req > 0u && !dispOff) {
            if (br && __atomic_load_n(&br->hciOpen, __ATOMIC_ACQUIRE) != 0u) {
                btLogf(st, "[bt] [Z] scan skipped: AppleBTHci owned by bluetoothd\n");
            } else {
                btDumpCrashReports(st, "Z-key");
                runBleScan(st, req);
            }
        }
        IOSleep(dispOff ? 1000u : 250u);
    }
}

static OSDictionary *buildAppleBTPipesDict(void) {
    struct PipeSpec { const char *key; uint32_t itemSize; uint32_t itemCount; };
    const PipeSpec specs[kHciNumPipes] = {
        { "pipe0",   264u, 8u },
        { "pipe1",  1028u, 4u },
        { "pipe2",   264u, 4u },
        { "pipe3",  1028u, 4u },
        { "pipe4",  1028u, 4u },
        { "pipe5",   264u, 8u },
        { "pipe6",  1028u, 4u },
        { "pipe7",  1028u, 2u },
        { "pipe8",  1028u, 2u },
        { "pipe9",   264u, 4u },
        { "pipe10",  264u, 2u },
    };
    OSDictionary *pipes = OSDictionary::withCapacity(kHciNumPipes);
    if (!pipes) return nullptr;
    for (uint32_t i = 0; i < kHciNumPipes; ++i) {
        OSDictionary *pd = OSDictionary::withCapacity(2);
        OSNumber *sz = OSNumber::withNumber(specs[i].itemSize, 32);
        OSNumber *cnt = OSNumber::withNumber(specs[i].itemCount, 32);
        if (pd && sz && cnt) {
            pd->setObject("item_size", sz);
            pd->setObject("item_count", cnt);
            pipes->setObject(specs[i].key, pd);
        }
        if (sz) sz->release();
        if (cnt) cnt->release();
        if (pd) pd->release();
    }
    return pipes;
}

} /* namespace */

/* ---- AppleBTHci IOService + AppleBTHciUC IOUserClient ---- */
class AppleBTHci : public IOService {
    OSDeclareDefaultStructors(AppleBTHci)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOClass", "AppleBTHci");
        setProperty("IOUserClientClass", "AppleBTHciUC");
        setProperty("NativeSandboxGrantProcess", "*");
        registerService();
        return true;
    }
};

OSDefineMetaClassAndStructors(AppleBTHci, IOService)

class AppleBTHciUC : public IOUserClient {
    OSDeclareDefaultStructors(AppleBTHciUC)
private:
    AppleBTHci *owner;
    task_t      clientTask;

    void closeTransport(void) {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        BtHciBridge *br = st ? st->bridge : nullptr;
        if (!br) return;
        uint32_t wasOpen = __atomic_exchange_n(&br->hciOpen, 0u, __ATOMIC_ACQ_REL);
        if (wasOpen) {
            br->ucCloseCnt++;
            btLogf(st, "[bt-hci] UC close (open=%u txPkts=%u rxPkts=%u)\n",
                   br->ucOpenCnt, br->hciTxPkts, br->hciRxPkts);
        }
        IOLockLock(br->rxLock);
        IOLockWakeup(br->rxLock, &br->rxCond, false);
        IOLockUnlock(br->rxLock);
    }

    IOReturn handleOpen(void) {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        BtHciBridge *br = st ? st->bridge : nullptr;
        if (!st || !br) return kIOReturnNotReady;

        __atomic_fetch_add(&br->ucOpenWaiters, 1u, __ATOMIC_ACQ_REL);
        btLogf(st, "[bt-hci] UC sel=0 open called (stage=%u)\n", st->stage);

        uint32_t waitedMs = 0u;
        while (st->stage < 5u && waitedMs < 25000u) {
            if (st->lastErr != 0) break;
            IOSleep(50);
            waitedMs += 50u;
        }
        __atomic_fetch_sub(&br->ucOpenWaiters, 1u, __ATOMIC_ACQ_REL);

        if (st->stage < 5u || !st->se) {
            btLogf(st, "[bt-hci] UC open FAIL stage=%u err=%d waited=%ums\n",
                   st->stage, st->lastErr, waitedMs);
            return kIOReturnNotReady;
        }

        for (uint32_t w = 0; w < 2000u && st->scanActive; w += 20u) {
            IOSleep(20);
        }

        IOLockLock(br->uartLock);
        hciBridgeDrainUartLocked(st);
        IOLockUnlock(br->uartLock);

        IOLockLock(br->rxLock);
        hciBridgeResetQueuesLocked(br);
        br->asmPos = 0u;
        br->asmNeed = 0u;
        br->txLogCnt = 0u;
        br->rxLogCnt = 0u;
        br->hciVs4cLogged = 0u;
        br->hciLogFe37 = br->hciLogFe29 = br->hciLogFe2c = br->hciLogFce2Quiet = 0u;
        br->rxLogFe37 = br->rxLogFe29 = br->rxLogFe2c = br->rxLogFce2Quiet = 0u;
        br->bleBridgeLogCnt = br->bleAdvLogCnt = 0u;
        br->aclTxLogCnt = br->aclRxLogCnt = 0u;
        br->hciLogFce9_4d = br->rxLogFce9_4d = 0u;
        br->advRandLogCnt = br->advDumpLogCnt = 0u;
        bzero(br->advSetRandValid, sizeof(br->advSetRandValid));
        bzero(br->advSetRandApplied, sizeof(br->advSetRandApplied));
        br->defaultRandValid = 0u;
        __atomic_store_n(&br->hciOpen, 1u, __ATOMIC_RELEASE);
        br->ucOpenCnt++;
        IOLockWakeup(br->rxLock, &br->rxCond, false);
        IOLockUnlock(br->rxLock);

        btLogf(st, "[bt-hci] UC open OK (cnt=%u waited=%ums baud=%u)\n",
               br->ucOpenCnt, waitedMs, st->curBaud);
        return kIOReturnSuccess;
    }

    IOReturn handleWrite(IOExternalMethodArguments *args) {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        BtHciBridge *br = st ? st->bridge : nullptr;
        if (!st || !br || !args || !args->structureInput || !args->structureOutput) {
            return kIOReturnBadArgument;
        }
        uint32_t count = (uint32_t)(args->structureInputSize / sizeof(AppleBTHciPipeReq));
        if (count == 0u || count > 16u ||
            args->structureOutputSize < count * sizeof(AppleBTHciPipeRes)) {
            return kIOReturnBadArgument;
        }
        const AppleBTHciPipeReq *reqs = static_cast<const AppleBTHciPipeReq *>(args->structureInput);
        AppleBTHciPipeRes *res = static_cast<AppleBTHciPipeRes *>(args->structureOutput);
        bzero(res, count * sizeof(AppleBTHciPipeRes));
        args->structureOutputSize = count * sizeof(AppleBTHciPipeRes);

        if (__atomic_load_n(&br->hciOpen, __ATOMIC_ACQUIRE) == 0u) {
            for (uint32_t i = 0; i < count; ++i) res[i].status = kIOReturnNotOpen;
            return kIOReturnNotOpen;
        }

        br->ucWriteCnt++;
        IOLockLock(br->txIoLock);
        for (uint32_t i = 0; i < count; ++i) {
            const AppleBTHciPipeReq &rq = reqs[i];
            if (rq.pktCount == 0u || rq.bufLen == 0u) {
                res[i].status = kIOReturnSuccess;
                res[i].pktCount = 0u;
                continue;
            }
            if (rq.bufLen > kHciScratchCap || rq.userBufPtr == 0ULL) {
                res[i].status = kIOReturnBadArgument;
                continue;
            }
            if (copyin((user_addr_t)rq.userBufPtr, br->txScratch, rq.bufLen) != 0) {
                res[i].status = kIOReturnVMError;
                continue;
            }
            uint32_t off = 0u;
            uint8_t sentPkts = 0u;
            bool txOk = true;
            for (uint32_t p = 0; p < rq.pktCount; ++p) {
                if (off + 4u > rq.bufLen) { txOk = false; break; }
                uint16_t hciLen = (uint16_t)br->txScratch[off] |
                                  ((uint16_t)br->txScratch[off + 1u] << 8);
                if (hciLen == 0u || off + 4u + (uint32_t)hciLen > rq.bufLen) {
                    txOk = false;
                    break;
                }
                uint8_t *h4 = &br->txScratch[off + 4u];
                if (h4[0] == 0xF3u) h4[0] = kH4Sco;

                uint16_t cmdOp = 0u;
                bool isVendorCmd = false;
                if (h4[0] == kH4Cmd && hciLen >= 4u) {
                    cmdOp = (uint16_t)h4[1] | ((uint16_t)h4[2] << 8);
                    isVendorCmd = ((cmdOp & 0xFC00u) == 0xFC00u);
                }
                bool isCompatSynth = (h4[0] == kH4Cmd && hciLen >= 4u && cmdOp == 0x0C5Bu);

                bool skipTxLog = (isVendorCmd && cmdOp == 0xFC4Cu && br->hciVs4cLogged >= 2u);
                if (isVendorCmd && cmdOp == 0xFC4Cu) {
                    br->hciVs4cLogged++;
                }
                if (isVendorCmd) {
                    br->lastSynthWasQuietFce2 =
                        (cmdOp == 0xFCE2u && hciLen >= 5u && h4[4] == 0x2Du) ? 1u : 0u;
                    br->lastSynthWasQuietFce9 =
                        (cmdOp == 0xFCE9u && hciLen >= 5u && h4[4] == 0x4Du) ? 1u : 0u;
                    if (br->lastSynthWasQuietFce9 != 0u && br->hciLogFce9_4d++ >= 4u) skipTxLog = true;
                    if (cmdOp == 0xFE37u) {
                        if (br->hciLogFe37++ >= 3u) skipTxLog = true;
                    } else if (cmdOp == 0xFE29u) {
                        if (br->hciLogFe29++ >= 3u) skipTxLog = true;
                    } else if (cmdOp == 0xFE2Cu) {
                        if (br->hciLogFe2c++ >= 3u) skipTxLog = true;
                    } else if (br->lastSynthWasQuietFce2 != 0u) {
                        if (br->hciLogFce2Quiet++ >= 3u) skipTxLog = true;
                    }
                }
                if (h4[0] == kH4Acl) {
                    br->aclTxCnt++;
                    btRecordAclTick(br, 0u);
                    btRecordAclSig(br, 0u, h4, (uint32_t)hciLen);
                    if (br->aclTxLogCnt++ >= 64u) skipTxLog = true;
                } else if (h4[0] == kH4Cmd) {
                    btRecordTrace(br, 0u, h4, (uint32_t)hciLen);
                }
                if (!skipTxLog && br->txLogCnt < 1024u) {
                    uint32_t idx = br->txLogCnt++;
                    if (h4[0] == kH4Cmd && hciLen >= 5u && isVendorCmd) {
                        btLogf(st, "[bt-hci] TX#%u p=%u CMD op=0x%04x len=%u (VS-synth sub=0x%02x)\n",
                               idx, rq.pipeId, cmdOp, hciLen, h4[4]);
                    } else if (h4[0] == kH4Cmd && hciLen >= 4u) {
                        btLogf(st, "[bt-hci] TX#%u p=%u CMD op=0x%04x len=%u%s\n",
                               idx, rq.pipeId, cmdOp, hciLen, isVendorCmd ? " (VS-synth)" : (isCompatSynth ? " (compat-synth)" : ""));
                    } else if (h4[0] == kH4Acl && hciLen >= 9u) {
                        uint16_t ah = (uint16_t)h4[1] | ((uint16_t)(h4[2] & 0x0Fu) << 8);
                        btLogf(st, "[bt-hci] TX#%u p=%u ACL h=0x%04x len=%u l2=%02x%02x cid=%02x%02x\n",
                               idx, rq.pipeId, ah, hciLen, h4[5], h4[6], h4[7], h4[8]);
                    } else {
                        btLogf(st, "[bt-hci] TX#%u p=%u type=0x%02x len=%u\n",
                               idx, rq.pipeId, h4[0], hciLen);
                    }
                }

                if (h4[0] == kH4Cmd && !isVendorCmd) {
                    if (cmdOp == 0x0C03u) {
                        br->bleExtScanParamSent = 0u;
                        br->bleExtScanEnabled = 0u;
                        bzero(br->advSetRandApplied, sizeof(br->advSetRandApplied));
                    } else if (cmdOp == 0x2001u && hciLen >= 12u) {
                        h4[4] |= 0x02u;
                        h4[5] |= 0x10u;
                        btLogf(st, "[bt-hci] 0x2001 LE_Event_Mask %02x%02x%02x%02x %02x%02x%02x%02x\n",
                               h4[4], h4[5], h4[6], h4[7], h4[8], h4[9], h4[10], h4[11]);
                    } else if (cmdOp == 0x2005u && hciLen >= 10u) {
                        memcpy(br->defaultRandAddr, &h4[4], 6u);
                        br->defaultRandValid = 1u;
                    } else if (cmdOp == 0x2035u && hciLen >= 11u) {
                        uint8_t ah = h4[4];
                        if (ah < 16u) {
                            memcpy(br->advSetRandAddr[ah], &h4[5], 6u);
                            br->advSetRandValid[ah] = 1u;
                        }
                    } else if (cmdOp == 0x203Cu && hciLen >= 5u) {
                        uint8_t ah = h4[4];
                        if (ah < 16u) br->advSetRandApplied[ah] = 0u;
                    } else if (cmdOp == 0x203Du) {
                        bzero(br->advSetRandApplied, sizeof(br->advSetRandApplied));
                    } else if ((cmdOp == 0x207Fu || cmdOp == 0x2036u) && hciLen >= 16u) {
                        if (br->advDumpLogCnt < 4u) {
                            br->advDumpLogCnt++;
                            btLogf(st, "[bt-hci] ADV-PARAM op=0x%04x h=%u props=%02x%02x own=%u p15..20=%02x %02x %02x %02x %02x %02x\n",
                                   cmdOp, h4[4], h4[5], h4[6], h4[14],
                                   hciLen > 15u ? h4[15] : 0u, hciLen > 16u ? h4[16] : 0u,
                                   hciLen > 17u ? h4[17] : 0u, hciLen > 18u ? h4[18] : 0u,
                                   hciLen > 19u ? h4[19] : 0u, hciLen > 20u ? h4[20] : 0u);
                        }
                    } else if (cmdOp == 0x2039u && hciLen >= 10u && h4[4] == 0x01u) {
                        uint8_t numSets = h4[5];
                        if (br->advDumpLogCnt < 6u) {
                            br->advDumpLogCnt++;
                            btLogf(st, "[bt-hci] ADV-EN en=%u n=%u h=%u dur=%02x%02x max=%u\n",
                                   h4[4], numSets, h4[6], h4[7], h4[8], h4[9]);
                        }
                        for (uint32_t k = 0u; k < (uint32_t)numSets && (6u + (k + 1u) * 4u) <= hciLen; ++k) {
                            uint8_t ah = h4[6u + k * 4u];
                            if (ah < 16u && !br->advSetRandApplied[ah]) {
                                uint8_t cmd2035[11];
                                cmd2035[0] = kH4Cmd;
                                cmd2035[1] = 0x35u;
                                cmd2035[2] = 0x20u;
                                cmd2035[3] = 0x07u;
                                cmd2035[4] = ah;
                                uint8_t src = 0u;
                                if (br->advSetRandValid[ah]) {
                                    memcpy(&cmd2035[5], br->advSetRandAddr[ah], 6u);
                                    src = 1u;
                                } else if (br->defaultRandValid) {
                                    memcpy(&cmd2035[5], br->defaultRandAddr, 6u);
                                    src = 2u;
                                } else {
                                    cmd2035[5] = st->bdAddr[0];
                                    cmd2035[6] = st->bdAddr[1];
                                    cmd2035[7] = st->bdAddr[2];
                                    cmd2035[8] = st->bdAddr[3];
                                    cmd2035[9] = st->bdAddr[4];
                                    cmd2035[10] = (uint8_t)(st->bdAddr[5] | 0xC0u);
                                    src = 3u;
                                }
                                uint8_t st2035 = 0xFFu;
                                bool ok2035 = hciBridgeSendInternalCmd(st, br, cmd2035, sizeof(cmd2035), 0x2035u, &st2035);
                                if (ok2035 && st2035 == 0x00u) {
                                    br->advSetRandApplied[ah] = 1u;
                                    br->advRandReplayCnt++;
                                }
                                if (br->advRandLogCnt < 12u) {
                                    br->advRandLogCnt++;
                                    btLogf(st, "[bt-hci] ADV-RAND-REPLAY h=%u src=%u ok=%d st=0x%02x\n",
                                           ah, src, ok2035 ? 1 : 0, st2035);
                                }
                            }
                        }
                    }
                }

                if (isVendorCmd || isCompatSynth) {
                    /* Synthesize standard HCI_Command_Complete (status=0x00) for Broadcom 0xFCxx commands
                     * so BlueTool/bluetoothd Apple/Broadcom vendor commands never hit Qualcomm WCN6750. */
                    br->hciVsSynth++;
                    btRecordAclTick(br, 2u);
                    if (cmdOp == 0xFE29u && hciLen >= 5u) {
                        const bool wantOn = ((h4[4] & 0x01u) != 0u);
                        if (wantOn) {
                            br->bleBridgeOnCnt++;
                            if (!br->bleExtScanParamSent && !br->bleExtScanEnabled) {
                                const uint8_t cmd2041[12] = {
                                    kH4Cmd, 0x41u, 0x20u, 0x08u,
                                    0x00u, 0x00u, 0x01u, 0x01u,
                                    0x60u, 0x00u, 0x30u, 0x00u
                                };
                                uint8_t st2041 = 0xFFu;
                                bool ok2041 = hciBridgeSendInternalCmd(st, br, cmd2041, sizeof(cmd2041), 0x2041u, &st2041);
                                if (ok2041 && st2041 == 0x00u) br->bleExtScanParamSent = 1u;
                                if (br->bleBridgeLogCnt < 16u) {
                                    br->bleBridgeLogCnt++;
                                    btLogf(st, "[bt-hci] BLE-BRIDGE 0x2041 ok=%d st=0x%02x\n", ok2041 ? 1 : 0, st2041);
                                }
                            }
                            if (!br->bleExtScanEnabled) {
                                const uint8_t cmd2042[10] = {
                                    kH4Cmd, 0x42u, 0x20u, 0x06u,
                                    0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u
                                };
                                uint8_t st2042 = 0xFFu;
                                bool ok2042 = hciBridgeSendInternalCmd(st, br, cmd2042, sizeof(cmd2042), 0x2042u, &st2042);
                                br->bleExtScanLastSt = st2042;
                                if (ok2042 && st2042 == 0x00u) br->bleExtScanEnabled = 1u;
                                if (br->bleBridgeLogCnt < 16u) {
                                    br->bleBridgeLogCnt++;
                                    btLogf(st, "[bt-hci] BLE-BRIDGE 0x2042(en=1) ok=%d st=0x%02x\n", ok2042 ? 1 : 0, st2042);
                                }
                            }
                        } else {
                            br->bleBridgeOffCnt++;
                            if (br->bleExtScanEnabled) {
                                const uint8_t cmd2042[10] = {
                                    kH4Cmd, 0x42u, 0x20u, 0x06u,
                                    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
                                };
                                uint8_t st2042 = 0xFFu;
                                bool ok2042 = hciBridgeSendInternalCmd(st, br, cmd2042, sizeof(cmd2042), 0x2042u, &st2042);
                                br->bleExtScanEnabled = 0u;
                                if (br->bleBridgeLogCnt < 16u) {
                                    br->bleBridgeLogCnt++;
                                    btLogf(st, "[bt-hci] BLE-BRIDGE 0x2042(en=0) ok=%d st=0x%02x\n", ok2042 ? 1 : 0, st2042);
                                }
                            }
                        }
                    }
                    if (isCompatSynth) {
                        uint8_t cc[7] = {
                            kH4Event, 0x0Eu, 0x04u, 0x01u,
                            (uint8_t)(cmdOp & 0xFFu), (uint8_t)((cmdOp >> 8) & 0xFFu), 0x00u
                        };
                        hciBridgeEnqueuePkt(st, br, cc, sizeof(cc));
                    } else if (cmdOp == 0xFE6Eu) {
                        /* _BCM_SCOBufferSizeControl parser needs 4 payload bytes after status */
                        uint8_t szLo = (hciLen >= 8u) ? h4[5] : 0x3Cu;
                        uint8_t szHi = (hciLen >= 8u) ? h4[6] : 0x00u;
                        uint8_t cnt  = (hciLen >= 8u) ? h4[7] : 0x0Au;
                        uint8_t cc[11] = {
                            kH4Event, 0x0Eu, 0x08u, 0x01u, 0x6Eu, 0xFEu, 0x00u,
                            0x00u, szLo, szHi, cnt
                        };
                        hciBridgeEnqueuePkt(st, br, cc, sizeof(cc));
                    } else if (cmdOp == 0xFD23u) {
                        /* 0x100060958 consumes cc[7] and requires cc[7] == req subcode (h4[4]);
                         * for subcode 0x0A (_BCM_ReadLocalControllerCachedInfo), parser 0x10033999c
                         * then reads u8 + u16 len (0) and asserts remaining == len => 11B total. */
                        uint8_t sub = (hciLen >= 5u) ? h4[4] : 0x00u;
                        uint8_t cc[11] = {
                            kH4Event, 0x0Eu, 0x08u, 0x01u, 0x23u, 0xFDu, 0x00u,
                            sub, 0x00u, 0x00u, 0x00u
                        };
                        hciBridgeEnqueuePkt(st, br, cc, sizeof(cc));
                    } else if (cmdOp == 0xFCE9u) {
                        /* 0x100060958 consumes cc[7] and requires cc[7] == req subcode (h4[4]);
                         * pad 32 zero bytes after subcode => 40B total. */
                        uint8_t cc[40];
                        bzero(cc, sizeof(cc));
                        cc[0] = kH4Event;
                        cc[1] = 0x0Eu;
                        cc[2] = 0x25u;
                        cc[3] = 0x01u;
                        cc[4] = 0xE9u;
                        cc[5] = 0xFCu;
                        cc[6] = 0x00u;
                        cc[7] = (hciLen >= 5u) ? h4[4] : 0x00u;
                        hciBridgeEnqueuePkt(st, br, cc, sizeof(cc));
                    } else if (cmdOp == 0xFE3Bu || cmdOp == 0xFE47u) {
                        /* _BCM_LEMetaGetLPCoreStatistics (0x100339b34) reads 0xD4 (212) bytes after status => 219B total */
                        uint8_t cc[219];
                        bzero(cc, sizeof(cc));
                        cc[0] = kH4Event;
                        cc[1] = 0x0Eu;
                        cc[2] = 216u;
                        cc[3] = 0x01u;
                        cc[4] = (uint8_t)(cmdOp & 0xFFu);
                        cc[5] = (uint8_t)((cmdOp >> 8) & 0xFFu);
                        cc[6] = 0x00u;
                        hciBridgeEnqueuePkt(st, br, cc, sizeof(cc));
                    } else if (cmdOp == 0xFE5Au) {
                        /* _BCM_HRBReadAFHChannelMap needs >= 170 payload bytes */
                        uint8_t cc[177];
                        bzero(cc, sizeof(cc));
                        cc[0] = kH4Event;
                        cc[1] = 0x0Eu;
                        cc[2] = 174u;
                        cc[3] = 0x01u;
                        cc[4] = 0x5Au;
                        cc[5] = 0xFEu;
                        cc[6] = 0x00u;
                        hciBridgeEnqueuePkt(st, br, cc, sizeof(cc));
                    } else {
                        /* zero-padded payload keeps every _BCM_*EventParser from asserting on short streams */
                        uint8_t cc[39];
                        bzero(cc, sizeof(cc));
                        cc[0] = kH4Event;
                        cc[1] = 0x0Eu;
                        cc[2] = 0x24u;
                        cc[3] = 0x01u;
                        cc[4] = (uint8_t)(cmdOp & 0xFFu);
                        cc[5] = (uint8_t)((cmdOp >> 8) & 0xFFu);
                        cc[6] = 0x00u;
                        hciBridgeEnqueuePkt(st, br, cc, sizeof(cc));
                    }
                } else if (!hciBridgeWriteUart(st, h4, (uint32_t)hciLen, 1000u)) {
                    btLogf(st, "[bt-hci] TX UART err=%d p=%u len=%u\n",
                           st->lastErr, rq.pipeId, hciLen);
                    txOk = false;
                    break;
                }
                br->hciTxPkts++;
                sentPkts++;
                off += 4u + (uint32_t)hciLen;
            }
            res[i].status = txOk ? kIOReturnSuccess : kIOReturnIOError;
            res[i].pktCount = sentPkts;
        }
        IOLockUnlock(br->txIoLock);
        return kIOReturnSuccess;
    }

    IOReturn handleRead(IOExternalMethodArguments *args) {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        BtHciBridge *br = st ? st->bridge : nullptr;
        if (!st || !br || !args || !args->structureInput || !args->structureOutput) {
            return kIOReturnBadArgument;
        }
        uint32_t count = (uint32_t)(args->structureInputSize / sizeof(AppleBTHciPipeReq));
        if (count == 0u || count > 16u ||
            args->structureOutputSize < count * sizeof(AppleBTHciPipeRes)) {
            return kIOReturnBadArgument;
        }
        const AppleBTHciPipeReq *reqs = static_cast<const AppleBTHciPipeReq *>(args->structureInput);
        AppleBTHciPipeRes *res = static_cast<AppleBTHciPipeRes *>(args->structureOutput);
        bzero(res, count * sizeof(AppleBTHciPipeRes));
        args->structureOutputSize = count * sizeof(AppleBTHciPipeRes);

        br->ucReadCnt++;

        IOLockLock(br->rxLock);
        while (__atomic_load_n(&br->hciOpen, __ATOMIC_ACQUIRE) != 0u &&
               !hciBridgeHasDataLocked(br, reqs, count)) {
            uint64_t deadline = 0ULL;
            clock_interval_to_deadline(500u, kMillisecondScale, &deadline);
            int wr = IOLockSleepDeadline(br->rxLock, &br->rxCond, deadline, THREAD_INTERRUPTIBLE);
            if (wr == THREAD_INTERRUPTED) {
                IOLockUnlock(br->rxLock);
                return kIOReturnAborted;
            }
        }
        if (__atomic_load_n(&br->hciOpen, __ATOMIC_ACQUIRE) == 0u) {
            IOLockUnlock(br->rxLock);
            return kIOReturnAborted;
        }
        IOLockUnlock(br->rxLock);

        IOLockLock(br->rxIoLock);
        for (uint32_t i = 0; i < count; ++i) {
            const AppleBTHciPipeReq &rq = reqs[i];
            uint8_t pid = rq.pipeId;
            if (pid != 5u && pid != 6u && pid != 9u) {
                res[i].status = kAppleBTHciNotReady;
                res[i].pktCount = 0u;
                continue;
            }
            if (rq.pktCount == 0u || rq.bufLen < 5u || rq.userBufPtr == 0ULL) {
                res[i].status = kAppleBTHciNotReady;
                res[i].pktCount = 0u;
                continue;
            }
            uint32_t maxLen = (rq.bufLen < kHciScratchCap) ? rq.bufLen : kHciScratchCap;
            uint32_t outOff = 0u;
            uint8_t packed = 0u;

            IOLockLock(br->rxLock);
            while (packed < rq.pktCount) {
                const uint8_t *pData = nullptr;
                uint16_t pLen = 0u;
                if (pid == 5u && br->evtCount > 0u) {
                    pData = br->evtQ[br->evtTail].data;
                    pLen  = br->evtQ[br->evtTail].len;
                } else if (pid == 6u && br->aclCount > 0u) {
                    pData = br->aclQ[br->aclTail].data;
                    pLen  = br->aclQ[br->aclTail].len;
                } else if (pid == 9u && br->scoCount > 0u) {
                    pData = br->scoQ[br->scoTail].data;
                    pLen  = br->scoQ[br->scoTail].len;
                } else {
                    break;
                }
                if (outOff + 4u + (uint32_t)pLen > maxLen) break;

                br->rxScratch[outOff + 0u] = (uint8_t)(pLen & 0xFFu);
                br->rxScratch[outOff + 1u] = (uint8_t)((pLen >> 8) & 0xFFu);
                br->rxScratch[outOff + 2u] = br->rxSeq[pid]++;
                br->rxScratch[outOff + 3u] = 0u;
                memcpy(&br->rxScratch[outOff + 4u], pData, pLen);
                outOff += 4u + (uint32_t)pLen;
                packed++;

                if (pid == 5u) {
                    br->evtTail = (br->evtTail + 1u) % kHciEvtSlots;
                    br->evtCount--;
                } else if (pid == 6u) {
                    br->aclTail = (br->aclTail + 1u) % kHciAclSlots;
                    br->aclCount--;
                } else {
                    br->scoTail = (br->scoTail + 1u) % kHciScoSlots;
                    br->scoCount--;
                }
            }
            IOLockUnlock(br->rxLock);

            if (packed == 0u) {
                res[i].status = kAppleBTHciNotReady;
                res[i].pktCount = 0u;
            } else if (copyout(br->rxScratch, (user_addr_t)rq.userBufPtr, outOff) != 0) {
                res[i].status = kIOReturnVMError;
                res[i].pktCount = 0u;
            } else {
                res[i].status = kIOReturnSuccess;
                res[i].pktCount = packed;
            }
        }
        IOLockUnlock(br->rxIoLock);
        return kIOReturnSuccess;
    }

    IOReturn handleReset(void) {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        BtHciBridge *br = st ? st->bridge : nullptr;
        if (!st || !br) return kIOReturnNotReady;
        br->ucResetCnt++;
        btLogf(st, "[bt-hci] UC sel=4 transport_reset (cnt=%u)\n", br->ucResetCnt);
        IOLockLock(br->uartLock);
        hciBridgeDrainUartLocked(st);
        IOLockUnlock(br->uartLock);
        IOLockLock(br->rxLock);
        hciBridgeResetQueuesLocked(br);
        br->asmPos = 0u;
        br->asmNeed = 0u;
        IOLockWakeup(br->rxLock, &br->rxCond, false);
        IOLockUnlock(br->rxLock);
        return kIOReturnSuccess;
    }

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                      OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
            return false;
        }
        owner = nullptr;
        clientTask = owningTask;
        return true;
    }

    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        owner = OSDynamicCast(AppleBTHci, provider);
        if (!owner) return false;
        owner->retain();
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        if (st && st->bridge) {
            st->bridge->ucAttachCnt++;
            btLogf(st, "[bt-hci] AppleBTHciUC attached (cnt=%u)\n", st->bridge->ucAttachCnt);
        }
        return true;
    }

    IOReturn clientClose(void) override {
        closeTransport();
        if (owner) {
            owner->release();
            owner = nullptr;
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientDied(void) override {
        return clientClose();
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch * /*dispatch*/,
                            OSObject * /*target*/, void * /*reference*/) override {
        switch (selector) {
        case 0u: return handleOpen();
        case 1u: closeTransport(); return kIOReturnSuccess;
        case 2u: return handleWrite(args);
        case 3u: return handleRead(args);
        case 4u: return handleReset();
        default: return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(AppleBTHciUC, IOUserClient)

/* ---- AppleBTMgmt IOService + AppleBTMgmtUC IOUserClient (BlueTool/bluetoothd power control) ---- */
class AppleBTMgmt : public IOService {
    OSDeclareDefaultStructors(AppleBTMgmt)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOClass", "AppleBTMgmt");
        setProperty("IOUserClientClass", "AppleBTMgmtUC");
        setProperty("NativeSandboxGrantProcess", "*");
        registerService();
        return true;
    }
};

OSDefineMetaClassAndStructors(AppleBTMgmt, IOService)

class AppleBTMgmtUC : public IOUserClient {
    OSDeclareDefaultStructors(AppleBTMgmtUC)
private:
    AppleBTMgmt *owner;
public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                      OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
            return false;
        }
        owner = nullptr;
        return true;
    }

    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        owner = OSDynamicCast(AppleBTMgmt, provider);
        if (!owner) return false;
        owner->retain();
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        if (st && st->bridge) {
            st->bridge->mgmtAttachCnt++;
            btLogf(st, "[bt-mgmt] AppleBTMgmtUC attached (cnt=%u)\n", st->bridge->mgmtAttachCnt);
        }
        return true;
    }

    IOReturn clientClose(void) override {
        if (owner) {
            owner->release();
            owner = nullptr;
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientDied(void) override {
        return clientClose();
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * /*args*/,
                            IOExternalMethodDispatch * /*dispatch*/,
                            OSObject * /*target*/, void * /*reference*/) override {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        if (st && st->bridge) {
            st->bridge->mgmtCalls++;
            if (st->bridge->mgmtCalls <= 32u) {
                btLogf(st, "[bt-mgmt] UC sel=%u (cnt=%u) -> OK\n", selector, st->bridge->mgmtCalls);
            }
        }
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(AppleBTMgmtUC, IOUserClient)

/* ---- PERIDOT_F324_BT_ACIPC_HANDOFF: virtual PCIe transport for BlueTool (transport=7) ----
 * BlueTool uses AppleBluetoothModule (pcie_flr) + AppleConvergedIPCInterface (hci/rom) so that its
 * native D17AP BCM4387 PCIe firmware flow completes without touching the real WCN6750. */
class AppleBluetoothModule : public IOService {
    OSDeclareDefaultStructors(AppleBluetoothModule)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOClass", "AppleBluetoothModule");
        setProperty("IOUserClientClass", "AppleBluetoothModuleUserClient");
        setProperty("NativeSandboxGrantProcess", "*");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(AppleBluetoothModule, IOService)

class AppleBluetoothModuleUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleBluetoothModuleUserClient)
public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                      OSDictionary *properties) override {
        return IOUserClient::initWithTask(owningTask, securityToken, type, properties);
    }
    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        if (st && st->bridge) {
            st->bridge->btModAttachCnt++;
            btLogf(st, "[bt-mod] AppleBluetoothModuleUserClient attached (cnt=%u)\n", st->bridge->btModAttachCnt);
        }
        return true;
    }
    IOReturn clientClose(void) override { terminate(); return kIOReturnSuccess; }
    IOReturn clientDied(void) override { return clientClose(); }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        if (st && st->bridge) {
            st->bridge->btModFlrCnt++;
            if (st->bridge->btModFlrCnt <= 32u) {
                btLogf(st, "[bt-mod] UC sel=%u (cnt=%u) -> OK\n", selector, st->bridge->btModFlrCnt);
            }
        }
        if (args && args->structureOutput) args->structureOutputSize = 0u;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(AppleBluetoothModuleUserClient, IOUserClient)

class AppleConvergedIPCInterface : public IOService {
    OSDeclareDefaultStructors(AppleConvergedIPCInterface)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOClass", "AppleConvergedIPCInterface");
        setProperty("IOUserClientClass", "AppleConvergedIPCUserClient");
        setProperty("NativeSandboxGrantProcess", "*");
        registerService();
        return true;
    }
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) override {
        if (!IOService::matchPropertyTable(table, score)) return false;
        return compareProperty(table, "ACIPCInterfaceProtocol");
    }
    bool matchPropertyTable(OSDictionary *table) override {
        if (!IOService::matchPropertyTable(table)) return false;
        return compareProperty(table, "ACIPCInterfaceProtocol");
    }
};
OSDefineMetaClassAndStructors(AppleConvergedIPCInterface, IOService)

constexpr uint32_t kAcipcPendingReads = 8u;
constexpr uint32_t kAcipcEvSlots = 16u;
constexpr uint32_t kAcipcEvMax = 272u;

struct AcipcPendingRead {
    bool valid;
    uint64_t userAddr;
    uint64_t maxLen;
    OSAsyncReference64 asyncRef;
};
struct AcipcEv {
    uint16_t len;
    uint8_t data[kAcipcEvMax];
};

class AppleConvergedIPCUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleConvergedIPCUserClient)
private:
    AppleConvergedIPCInterface *owner;
    task_t clientTask;
    IOLock *ioLock;
    bool closing;
    char protoName[16];
    uint32_t cmdCnt;
    uint32_t evHead, evTail, evCount;
    uint32_t evCond;
    AcipcPendingRead pend[kAcipcPendingReads];
    AcipcEv evq[kAcipcEvSlots];

    static void copyAsyncRef(OSAsyncReference64 dst, const IOExternalMethodArguments *args) {
        bzero(dst, sizeof(OSAsyncReference64));
        uint32_t n = args->asyncReferenceCount;
        if (n > 8u) n = 8u;
        if (args->asyncReference) {
            for (uint32_t i = 0; i < n; i++) dst[i] = args->asyncReference[i];
        }
    }

    /* Write evt into user buffer and complete async read. */
    void completeRead(const AcipcPendingRead &pr, const uint8_t *evt, uint32_t evtLen) {
        uint32_t copyLen = evtLen;
        if ((uint64_t)copyLen > pr.maxLen) copyLen = (uint32_t)pr.maxLen;
        IOReturn rc = kIOReturnSuccess;
        if (copyLen) {
            IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
                (mach_vm_address_t)pr.userAddr, copyLen, kIODirectionInOut, clientTask);
            if (md) {
                if (md->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                    md->writeBytes(0, evt, copyLen);
                    md->complete(kIODirectionInOut);
                } else {
                    rc = kIOReturnVMError;
                }
                md->release();
            } else {
                rc = kIOReturnNoMemory;
            }
        }
        io_user_reference_t out = (io_user_reference_t)copyLen;
        {
            BtState *lst = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
            if (lst && lst->bridge && lst->bridge->acipcRdCnt <= 16u) {
                btLogf(lst, "[bt-acipc] (%s) RD-DONE len=%u rc=0x%x\n", protoName, copyLen, (unsigned)rc);
            }
        }
        OSAsyncReference64 ref;
        bcopy(pr.asyncRef, ref, sizeof(ref));
        IOUserClient::sendAsyncResult64(ref, rc, &out, 1u);
    }

    void deliverOrQueueEvent(const uint8_t *evt, uint32_t evtLen) {
        if (evtLen > kAcipcEvMax) evtLen = kAcipcEvMax;
        AcipcPendingRead pr;
        bool have = false;
        IOLockLock(ioLock);
        for (uint32_t i = 0; i < kAcipcPendingReads; i++) {
            if (pend[i].valid) {
                pr = pend[i];
                pend[i].valid = false;
                have = true;
                break;
            }
        }
        if (!have) {
            if (evCount >= kAcipcEvSlots) {
                evHead = (evHead + 1u) % kAcipcEvSlots;
                evCount--;
            }
            AcipcEv &e = evq[evTail];
            e.len = (uint16_t)evtLen;
            memcpy(e.data, evt, evtLen);
            evTail = (evTail + 1u) % kAcipcEvSlots;
            evCount++;
            IOLockWakeup(ioLock, &evCond, false);
        }
        IOLockUnlock(ioLock);
        if (have) completeRead(pr, evt, evtLen);
    }

    void handleBareHciCmd(const uint8_t *buf, uint32_t len) {
        if (len >= 4u && buf[0] == 0x01u && ((uint32_t)buf[3] + 4u == len)) { buf++; len--; }
        if (len < 3u) return;
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        BtHciBridge *br = st ? st->bridge : nullptr;
        uint16_t op = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
        uint32_t idx = cmdCnt++;
        bool skipLog = false;
        if (op == 0xFC4Cu && br) { if (br->acipc4cLogged >= 2u) skipLog = true; br->acipc4cLogged++; }
        if (st && !skipLog && idx < 48u) {
            btLogf(st, "[bt-acipc] (%s) CMD#%u op=0x%04x len=%u\n", protoName, idx, op, len);
        }
        if (op == 0x1001u) {
            const uint8_t r[14] = { 0x0Eu, 0x0Cu, 0x01u, 0x01u, 0x10u, 0x00u, 0x0Cu, 0x00u, 0x00u, 0x0Cu, 0x0Fu, 0x00u, 0x09u, 0x22u };
            deliverOrQueueEvent(r, sizeof(r));
        } else if (op == 0x1009u) {
            uint8_t r[12] = { 0x0Eu, 0x0Au, 0x01u, 0x09u, 0x10u, 0x00u, 0x02u, 0x50u, 0x67u, 0x35u, 0x86u, 0x02u };
            if (st && (st->bdAddr[0] | st->bdAddr[1] | st->bdAddr[2] | st->bdAddr[3] | st->bdAddr[4] | st->bdAddr[5]) != 0u) {
                memcpy(&r[6], st->bdAddr, 6u);
            }
            deliverOrQueueEvent(r, sizeof(r));
        } else if (op == 0x1003u) {
            const uint8_t r[14] = { 0x0Eu, 0x0Cu, 0x01u, 0x03u, 0x10u, 0x00u, 0xFFu, 0xFEu, 0x8Fu, 0xFEu, 0xDBu, 0xFFu, 0x7Bu, 0x87u };
            deliverOrQueueEvent(r, sizeof(r));
        } else if (op == 0x1005u) {
            const uint8_t r[13] = { 0x0Eu, 0x0Bu, 0x01u, 0x05u, 0x10u, 0x00u, 0x00u, 0x04u, 0x3Cu, 0x0Au, 0x00u, 0x08u, 0x00u };
            deliverOrQueueEvent(r, sizeof(r));
        } else {
            const uint8_t r[6] = { 0x0Eu, 0x04u, 0x01u, (uint8_t)(op & 0xFFu), (uint8_t)((op >> 8) & 0xFFu), 0x00u };
            deliverOrQueueEvent(r, sizeof(r));
        }
    }

    void abortAllPendingReads() {
        AcipcPendingRead tmp[kAcipcPendingReads];
        uint32_t n = 0;
        IOLockLock(ioLock);
        for (uint32_t i = 0; i < kAcipcPendingReads; i++) {
            if (pend[i].valid) { tmp[n++] = pend[i]; pend[i].valid = false; }
        }
        IOLockWakeup(ioLock, &evCond, true);
        IOLockUnlock(ioLock);
        for (uint32_t i = 0; i < n; i++) {
            io_user_reference_t zero = 0;
            OSAsyncReference64 ref;
            bcopy(tmp[i].asyncRef, ref, sizeof(ref));
            IOUserClient::sendAsyncResult64(ref, kIOReturnAborted, &zero, 1u);
        }
    }

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                      OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) return false;
        owner = nullptr;
        clientTask = owningTask;
        ioLock = IOLockAlloc();
        if (!ioLock) return false;
        closing = false;
        protoName[0] = '?'; protoName[1] = 0;
        cmdCnt = 0; evHead = evTail = evCount = 0; evCond = 0;
        bzero(pend, sizeof(pend));
        return true;
    }
    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        owner = OSDynamicCast(AppleConvergedIPCInterface, provider);
        if (!owner) return false;
        owner->retain();
        OSString *p = OSDynamicCast(OSString, owner->getProperty("ACIPCInterfaceProtocol"));
        if (p) strlcpy(protoName, p->getCStringNoCopy(), sizeof(protoName));
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        if (st && st->bridge) {
            st->bridge->acipcAttachCnt++;
            btLogf(st, "[bt-acipc] UC attached proto=%s (cnt=%u)\n", protoName, st->bridge->acipcAttachCnt);
        }
        return true;
    }
    void free(void) override {
        if (ioLock) { IOLockFree(ioLock); ioLock = nullptr; }
        IOUserClient::free();
    }
    IOReturn clientClose(void) override {
        closing = true;
        if (ioLock) abortAllPendingReads();
        if (owner) { owner->release(); owner = nullptr; }
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientDied(void) override { return clientClose(); }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
        BtHciBridge *br = st ? st->bridge : nullptr;
        if (!args) return kIOReturnBadArgument;
        bool async = (args->asyncWakePort != MACH_PORT_NULL);
        if (br && br->acipcLogCnt < 64u && selector != 2u && selector != 3u) {
            br->acipcLogCnt++;
            btLogf(st, "[bt-acipc] (%s) sel=%u async=%u sIn=%u stIn=%u\n", protoName, selector,
                   async ? 1u : 0u, args->scalarInputCount, args->structureInputSize);
        }
        switch (selector) {
        case 0u: case 1u: case 7u:
            if (async) {
                OSAsyncReference64 aRef;
                copyAsyncRef(aRef, args);
                IOUserClient::sendAsyncResult64(aRef, kIOReturnSuccess, nullptr, 0u);
            }
            return kIOReturnSuccess;
        case 2u: { /* write */
            if (br) br->acipcWrCnt++;
            uint8_t cmdBuf[512];
            uint32_t cmdLen = 0;
            if (async && args->scalarInputCount >= 2u) {
                uint64_t userAddr = args->scalarInput[0];
                uint64_t totalLen = args->scalarInput[1];
                uint32_t rl = totalLen > sizeof(cmdBuf) ? (uint32_t)sizeof(cmdBuf) : (uint32_t)totalLen;
                if (rl) {
                    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
                        (mach_vm_address_t)userAddr, rl, kIODirectionOut, clientTask);
                    if (md) {
                        if (md->prepare(kIODirectionOut) == kIOReturnSuccess) {
                            cmdLen = (uint32_t)md->readBytes(0, cmdBuf, rl);
                            md->complete(kIODirectionOut);
                        }
                        md->release();
                    }
                }
                OSAsyncReference64 aRef;
                copyAsyncRef(aRef, args);
                io_user_reference_t wrOut = (io_user_reference_t)totalLen;
                IOUserClient::sendAsyncResult64(aRef, kIOReturnSuccess, &wrOut, 1u);
            } else if (args->structureInput && args->structureInputSize > 0u) {
                cmdLen = args->structureInputSize > sizeof(cmdBuf) ? (uint32_t)sizeof(cmdBuf) : args->structureInputSize;
                memcpy(cmdBuf, args->structureInput, cmdLen);
            } else if (args->structureInputDescriptor) {
                uint64_t dl = args->structureInputDescriptor->getLength();
                cmdLen = dl > sizeof(cmdBuf) ? (uint32_t)sizeof(cmdBuf) : (uint32_t)dl;
                if (cmdLen) cmdLen = (uint32_t)args->structureInputDescriptor->readBytes(0, cmdBuf, cmdLen);
            }
            if (cmdLen) handleBareHciCmd(cmdBuf, cmdLen);
            return kIOReturnSuccess;
        }
        case 3u: { /* read */
            if (br) br->acipcRdCnt++;
            if (async) {
                if (args->scalarInputCount < 2u) return kIOReturnBadArgument;
                AcipcPendingRead pr;
                bzero(&pr, sizeof(pr));
                pr.userAddr = args->scalarInput[0];
                pr.maxLen = args->scalarInput[1];
                copyAsyncRef(pr.asyncRef, args);
                AcipcEv e;
                bool haveEv = false;
                IOLockLock(ioLock);
                if (evCount > 0u) {
                    e = evq[evHead];
                    evHead = (evHead + 1u) % kAcipcEvSlots;
                    evCount--;
                    haveEv = true;
                } else {
                    bool placed = false;
                    for (uint32_t i = 0; i < kAcipcPendingReads; i++) {
                        if (!pend[i].valid) { pr.valid = true; pend[i] = pr; placed = true; break; }
                    }
                    if (!placed) { IOLockUnlock(ioLock); return kIOReturnNoResources; }
                }
                IOLockUnlock(ioLock);
                if (haveEv) completeRead(pr, e.data, e.len);
                return kIOReturnSuccess;
            }
            AcipcEv e;
            bool haveEv = false;
            IOLockLock(ioLock);
            while (evCount == 0u && !closing) {
                uint64_t dl = 0ULL;
                clock_interval_to_deadline(200u, kMillisecondScale, &dl);
                int wr = IOLockSleepDeadline(ioLock, &evCond, dl, THREAD_ABORTSAFE);
                if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED || wr == THREAD_RESTART) break;
            }
            if (evCount > 0u) {
                e = evq[evHead];
                evHead = (evHead + 1u) % kAcipcEvSlots;
                evCount--;
                haveEv = true;
            }
            IOLockUnlock(ioLock);
            if (!haveEv) { args->structureOutputSize = 0u; return kIOReturnAborted; }
            if (args->structureOutput && args->structureOutputSize > 0u) {
                uint32_t cl = e.len > args->structureOutputSize ? args->structureOutputSize : (uint32_t)e.len;
                memcpy(args->structureOutput, e.data, cl);
                args->structureOutputSize = cl;
            } else if (args->structureOutputDescriptor) {
                uint32_t cl = e.len;
                if (cl > args->structureOutputDescriptorSize) cl = args->structureOutputDescriptorSize;
                args->structureOutputDescriptor->writeBytes(0, e.data, cl);
                args->structureOutputDescriptorSize = cl;
            }
            return kIOReturnSuccess;
        }
        case 4u: { /* sendImage */
            if (br) br->acipcImgCnt++;
            uint64_t imgSize = 0;
            if (async) imgSize = args->scalarInputCount >= 2u ? args->scalarInput[1] : 0;
            else if (args->structureInputDescriptor) imgSize = args->structureInputDescriptor->getLength();
            else imgSize = args->structureInputSize;
            if (st) btLogf(st, "[bt-acipc] (%s) sendImage len=%llu async=%u -> OK\n", protoName,
                           (unsigned long long)imgSize, async ? 1u : 0u);
            if (async) {
                OSAsyncReference64 aRef;
                copyAsyncRef(aRef, args);
                io_user_reference_t out2[2] = { (io_user_reference_t)imgSize, 0u };
                IOUserClient::sendAsyncResult64(aRef, kIOReturnSuccess, out2, 2u);
            } else if (args->scalarOutput && args->scalarOutputCount >= 2u) {
                args->scalarOutput[0] = imgSize;
                args->scalarOutput[1] = 0u;
                args->scalarOutputCount = 2u;
            }
            return kIOReturnSuccess;
        }
        case 5u:
            if (args->structureOutput) args->structureOutputSize = 0u;
            return kIOReturnSuccess;
        case 6u:
            abortAllPendingReads();
            if (async) {
                OSAsyncReference64 aRef;
                copyAsyncRef(aRef, args);
                IOUserClient::sendAsyncResult64(aRef, kIOReturnSuccess, nullptr, 0u);
            }
            return kIOReturnSuccess;
        default:
            return kIOReturnSuccess;
        }
    }
};
OSDefineMetaClassAndStructors(AppleConvergedIPCUserClient, IOUserClient)

/* ---- PERIDOT_F321_BT_DUAL_TRANSPORT: com.apple.uart.bluetooth Kernel Control Socket ----
 * With kernel_args "bt-transport-override=1 bt-transport-override=6":
 *   - BlueTool parses the FIRST override (1 = H4 UART) and connects to "com.apple.uart.bluetooth".
 *   - bluetoothd parses the LAST override (6 = APPLEBT) and opens "AppleBTHci" / AppleBTHciUC.
 * This virtual H4 UART endpoint answers BlueTool's D17AP USI Broadcom boot script cleanly
 * without touching the real Qualcomm WCN6750 UART, so BlueTool exits 0 and bluetoothd takes
 * exclusive ownership of WCN6750 via AppleBTHciUC. */
struct BtUartClient {
    uint32_t unit;
    uint32_t cmdCnt;
    uint32_t rxPos;
    uint32_t rxNeed;
    uint8_t  rxBuf[300];
    uint8_t  termios[72];
};

static void btUartEnqueueResp(kern_ctl_ref kctlref, uint32_t unit, BtHciBridge *br,
                              const uint8_t *buf, size_t len) {
    for (uint32_t tries = 0; tries < 50u; ++tries) {
        errno_t err = ctl_enqueuedata(kctlref, unit, const_cast<uint8_t *>(buf), len, 0);
        if (err == 0) return;
        if (err != ENOBUFS && err != EWOULDBLOCK) {
            if (br) br->uartTxErr++;
            return;
        }
        IOSleep(1u);
    }
    if (br) br->uartTxErr++;
}

static void btUartHandleH4Cmd(kern_ctl_ref kctlref, BtUartClient *cl,
                              const uint8_t *cmd, uint32_t cmdLen) {
    if (!cl || !cmd || cmdLen < 4u || cmd[0] != kH4Cmd) return;
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    BtHciBridge *br = st ? st->bridge : nullptr;

    uint16_t op = (uint16_t)cmd[1] | ((uint16_t)cmd[2] << 8);
    cl->cmdCnt++;
    if (br) br->uartCmdCnt++;

    bool is4c = (op == 0xFC4Cu);
    bool skipLog = false;
    if (is4c && br) {
        if (br->uart4cLogged >= 2u) skipLog = true;
        br->uart4cLogged++;
    }
    if (st && br && !skipLog && br->uartLogCnt < 48u) {
        uint32_t idx = br->uartLogCnt++;
        btLogf(st, "[bt-uart] CMD#%u op=0x%04x len=%u (u=%u)\n", idx, op, cmdLen, cl->unit);
    }

    if (op == 0x1001u) {
        /* Read Local Version Info -> report Broadcom (mfr=0x000f) so BlueTool caches BCM, never ALL. */
        uint8_t resp[15] = {
            kH4Event, 0x0Eu, 0x0Cu, 0x01u, 0x01u, 0x10u, 0x00u,
            0x0Cu, 0x00u, 0x00u, 0x0Cu, 0x0Fu, 0x00u, 0x09u, 0x22u
        };
        btUartEnqueueResp(kctlref, cl->unit, br, resp, sizeof(resp));
    } else if (op == 0x1009u) {
        /* Read BD_ADDR */
        uint8_t resp[13] = {
            kH4Event, 0x0Eu, 0x0Au, 0x01u, 0x09u, 0x10u, 0x00u,
            0x02u, 0x50u, 0x67u, 0x35u, 0x86u, 0x02u
        };
        if (st && (st->bdAddr[0] | st->bdAddr[1] | st->bdAddr[2] |
                   st->bdAddr[3] | st->bdAddr[4] | st->bdAddr[5]) != 0u) {
            memcpy(&resp[7], st->bdAddr, 6u);
        }
        btUartEnqueueResp(kctlref, cl->unit, br, resp, sizeof(resp));
    } else if (op == 0x1003u) {
        /* Read Local Supported Features */
        uint8_t resp[15] = {
            kH4Event, 0x0Eu, 0x0Cu, 0x01u, 0x03u, 0x10u, 0x00u,
            0xFFu, 0xFEu, 0x8Fu, 0xFEu, 0xDBu, 0xFFu, 0x7Bu, 0x87u
        };
        btUartEnqueueResp(kctlref, cl->unit, br, resp, sizeof(resp));
    } else if (op == 0x1005u) {
        /* Read Buffer Size */
        uint8_t resp[14] = {
            kH4Event, 0x0Eu, 0x0Bu, 0x01u, 0x05u, 0x10u, 0x00u,
            0x00u, 0x04u, 0x3Cu, 0x0Au, 0x00u, 0x08u, 0x00u
        };
        btUartEnqueueResp(kctlref, cl->unit, br, resp, sizeof(resp));
    } else {
        /* Generic Command Complete (status=0x00): 0xFC2E, 0xFC4C, 0xFC4E, 0xFC01, 0x0C13, 0xFC61, 0xFC1C, 0xFC27, etc. */
        uint8_t resp[7] = {
            kH4Event, 0x0Eu, 0x04u, 0x01u,
            (uint8_t)(op & 0xFFu), (uint8_t)((op >> 8) & 0xFFu), 0x00u
        };
        btUartEnqueueResp(kctlref, cl->unit, br, resp, sizeof(resp));
    }
}

static errno_t btUartCtlConnect(kern_ctl_ref /*kctlref*/, struct sockaddr_ctl *sac, void **unitinfo) {
    BtUartClient *cl = reinterpret_cast<BtUartClient *>(IOMallocData(sizeof(BtUartClient)));
    if (!cl) return ENOMEM;
    bzero(cl, sizeof(BtUartClient));
    cl->unit = sac ? sac->sc_unit : 0u;
    *unitinfo = cl;
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    if (st && st->bridge) {
        st->bridge->uartConnCnt++;
        btLogf(st, "[bt-uart] com.apple.uart.bluetooth connect unit=%u (cnt=%u)\n",
               cl->unit, st->bridge->uartConnCnt);
    }
    return 0;
}

static errno_t btUartCtlDisconnect(kern_ctl_ref /*kctlref*/, uint32_t unit, void *unitinfo) {
    BtUartClient *cl = reinterpret_cast<BtUartClient *>(unitinfo);
    uint32_t cmds = cl ? cl->cmdCnt : 0u;
    if (cl) IOFreeData(cl, sizeof(BtUartClient));
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    if (st && st->bridge) {
        st->bridge->uartDiscCnt++;
        btLogf(st, "[bt-uart] com.apple.uart.bluetooth disconnect unit=%u cmds=%u (disc=%u)\n",
               unit, cmds, st->bridge->uartDiscCnt);
    }
    return 0;
}

static errno_t btUartCtlSend(kern_ctl_ref kctlref, uint32_t /*unit*/, void *unitinfo,
                             mbuf_t m, int /*flags*/) {
    BtUartClient *cl = reinterpret_cast<BtUartClient *>(unitinfo);
    if (!m) return 0;
    if (!cl) {
        mbuf_freem(m);
        return 0;
    }
    size_t total = mbuf_pkthdr_len(m);
    size_t off = 0u;
    uint8_t tmp[512];
    while (off < total) {
        size_t chunk = total - off;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        if (mbuf_copydata(m, off, chunk, tmp) != 0) break;
        off += chunk;
        for (size_t i = 0; i < chunk; ++i) {
            uint8_t b = tmp[i];
            if (cl->rxPos == 0u) {
                if (b != kH4Cmd) continue;
                cl->rxBuf[0] = b;
                cl->rxPos = 1u;
                cl->rxNeed = 4u;
            } else {
                if (cl->rxPos < sizeof(cl->rxBuf)) {
                    cl->rxBuf[cl->rxPos++] = b;
                } else {
                    cl->rxPos = 0u;
                    cl->rxNeed = 0u;
                    continue;
                }
                if (cl->rxPos == 4u) {
                    uint32_t plen = cl->rxBuf[3];
                    cl->rxNeed = 4u + plen;
                    if (cl->rxNeed > sizeof(cl->rxBuf)) {
                        cl->rxPos = 0u;
                        cl->rxNeed = 0u;
                        continue;
                    }
                }
                if (cl->rxPos == cl->rxNeed) {
                    uint32_t fullLen = cl->rxNeed;
                    cl->rxPos = 0u;
                    cl->rxNeed = 0u;
                    btUartHandleH4Cmd(kctlref, cl, cl->rxBuf, fullLen);
                }
            }
        }
    }
    mbuf_freem(m);
    return 0;
}

static errno_t btUartCtlGetOpt(kern_ctl_ref /*kctlref*/, uint32_t /*unit*/, void *unitinfo,
                               int /*opt*/, void *data, size_t *len) {
    BtUartClient *cl = reinterpret_cast<BtUartClient *>(unitinfo);
    if (!len) return EINVAL;
    size_t copyLen = *len;
    if (copyLen > sizeof(cl->termios)) copyLen = sizeof(cl->termios);
    if (data && copyLen > 0u) {
        if (cl) {
            memcpy(data, cl->termios, copyLen);
        } else {
            bzero(data, copyLen);
        }
    }
    *len = copyLen;
    return 0;
}

static errno_t btUartCtlSetOpt(kern_ctl_ref /*kctlref*/, uint32_t /*unit*/, void *unitinfo,
                               int /*opt*/, void *data, size_t len) {
    BtUartClient *cl = reinterpret_cast<BtUartClient *>(unitinfo);
    if (cl && data && len > 0u) {
        size_t copyLen = (len > sizeof(cl->termios)) ? sizeof(cl->termios) : len;
        memcpy(cl->termios, data, copyLen);
    }
    return 0;
}

static void registerBtUartControl(BtState *st) {
    if (gBtUartCtlRef) return;
    struct kern_ctl_reg reg;
    bzero(&reg, sizeof(reg));
    snprintf(reg.ctl_name, sizeof(reg.ctl_name), "%s", "com.apple.uart.bluetooth");
    /* PERIDOT_F323_CTL_SOCK_STREAM: BlueTool opens socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL);
     * XNU kern_control requires CTL_FLAG_REG_SOCK_STREAM (0x4) or connect() fails with EPROTOTYPE.
     * Keep CTL_FLAG_PRIVILEGED unset because BlueTool runs as UserName=mobile. */
    reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
    reg.ctl_sendsize = 64u * 1024u;
    reg.ctl_recvsize = 64u * 1024u;
    reg.ctl_connect = btUartCtlConnect;
    reg.ctl_disconnect = btUartCtlDisconnect;
    reg.ctl_send = btUartCtlSend;
    reg.ctl_getopt = btUartCtlGetOpt;
    reg.ctl_setopt = btUartCtlSetOpt;
    errno_t rc = ctl_register(&reg, &gBtUartCtlRef);
    btLogf(st, "[bt-uart] ctl_register(com.apple.uart.bluetooth) rc=%d ref=%p\n",
           rc, (void *)gBtUartCtlRef);
}

/* ---- PERIDOT_F322_BT_DEV_POWER: /dev/btpoweroff, /dev/btwake, /dev/btreset ----
 * Under bt-transport-override=1 (H4 UART), BlueTool's "power off" checks
 * access("/dev/btpoweroff", F_OK) and open("/dev/btpoweroff", O_RDONLY) instead of
 * AppleBTMgmtUC. Providing these 0666 pseudo char devices (with PAC-exact cdevsw
 * callbacks) lets BlueTool (running as mobile) pass "power off" and proceed to
 * device -D (com.apple.uart.bluetooth) and its Broadcom boot sequence. */
static int btPwrDevOpen(dev_t dev, int /*flags*/, int /*devtype*/, struct proc * /*p*/) {
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    if (st && st->bridge) {
        uint32_t cnt = ++st->bridge->pwrDevOpens;
        if (cnt <= 16u) {
            btLogf(st, "[bt-dev] open minor=%u (cnt=%u)\n", (unsigned)minor(dev), cnt);
        }
    }
    return 0;
}

static int btPwrDevClose(dev_t dev, int /*flags*/, int /*devtype*/, struct proc * /*p*/) {
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    if (st && st->bridge) {
        uint32_t cnt = ++st->bridge->pwrDevCloses;
        if (cnt <= 16u) {
            btLogf(st, "[bt-dev] close minor=%u (cnt=%u)\n", (unsigned)minor(dev), cnt);
        }
    }
    return 0;
}

static int btPwrDevRdWrt(dev_t /*dev*/, struct uio * /*uio*/, int /*ioflag*/) { return 0; }
static int btPwrDevIoctl(dev_t /*dev*/, u_long /*cmd*/, caddr_t /*data*/, int /*fflag*/, struct proc * /*p*/) { return 0; }
static int btPwrDevStop(struct tty * /*tp*/, int /*rw*/) { return 0; }
static int btPwrDevReset(int /*uban*/) { return 0; }
static int btPwrDevSelect(dev_t /*dev*/, int /*which*/, void * /*wql*/, struct proc * /*p*/) { return 1; }
static int btPwrDevMmap(void) { return -1; }
static void btPwrDevStrategy(struct buf * /*bp*/) {}
static int btPwrDevRsvd(void) { return 0; }

static void registerBtPowerDevices(BtState *st) {
    if (__atomic_exchange_n(&gBtPwrDevReg, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    struct cdevsw csw;
    bzero(&csw, sizeof(csw));
    csw.d_open       = btPwrDevOpen;
    csw.d_close      = btPwrDevClose;
    csw.d_read       = btPwrDevRdWrt;
    csw.d_write      = btPwrDevRdWrt;
    csw.d_ioctl      = btPwrDevIoctl;
    csw.d_stop       = btPwrDevStop;
    csw.d_reset      = btPwrDevReset;
    csw.d_ttys       = nullptr;
    csw.d_select     = btPwrDevSelect;
    csw.d_mmap       = btPwrDevMmap;
    csw.d_strategy   = btPwrDevStrategy;
    csw.d_reserved_1 = btPwrDevRsvd;
    csw.d_reserved_2 = btPwrDevRsvd;
    csw.d_type       = 0;

    int major = cdevsw_add(-1, &csw);
    if (major < 0) {
        btLogf(st, "[bt-dev] cdevsw_add FAILED rc=%d\n", major);
        return;
    }
    void *n0 = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "btpoweroff");
    void *n1 = devfs_make_node(makedev(major, 1), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "btwake");
    void *n2 = devfs_make_node(makedev(major, 2), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "btreset");
    btLogf(st, "[bt-dev] devfs registered major=%d btpoweroff=%d btwake=%d btreset=%d\n",
           major, n0 ? 1 : 0, n1 ? 1 : 0, n2 ? 1 : 0);
}

static void registerAppleBTHciServices(BtState *st) {
    const uint8_t btMacMsb[6] = { 0x02u, 0x86u, 0x35u, 0x67u, 0x50u, 0x02u };
    OSData *macData = OSData::withBytes(btMacMsb, 6u);
    OSDictionary *pipesDict = buildAppleBTPipesDict();

    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        if (macData) chosen->setProperty("mac-address-bluetooth0", macData);
        chosen->release();
    }

    IOService *platform = IOService::getPlatform();
    IORegistryEntry *armIo = IORegistryEntry::fromPath("/arm-io", gIODTPlane);

    IOService *btNub = new IOService;
    if (btNub && btNub->init()) {
        btNub->setName("bluetooth");
        btNub->setName("bluetooth", gIODTPlane);
        if (macData) btNub->setProperty("local-mac-address", macData);
        if (gQcaBtMode == 1u) {
            const uint32_t enc = 1u;
            const uint32_t spd = 3200000u;
            OSData *dtData = OSData::withBytes("bluetooth", 10u);
            OSData *encData = OSData::withBytes(&enc, 4u);
            OSData *spdData = OSData::withBytes(&spd, 4u);
            if (dtData) { btNub->setProperty("device_type", dtData); dtData->release(); }
            if (encData) { btNub->setProperty("transport-encoding", encData); encData->release(); }
            if (spdData) { btNub->setProperty("transport-speed", spdData); spdData->release(); }
        }
        if (pipesDict && gQcaBtMode == 0u) btNub->setProperty("pipes", pipesDict);
        if (platform) btNub->attach(platform);
        if (armIo) btNub->attachToParent(armIo, gIODTPlane);
        btNub->registerService();

        if (gQcaBtMode == 0u) {
            AppleBTHci *hciSvc = new AppleBTHci;
        if (hciSvc && hciSvc->init()) {
            hciSvc->setName("AppleBTHci");
            hciSvc->setName("AppleBTHci", gIODTPlane);
            if (macData) hciSvc->setProperty("local-mac-address", macData);
            if (pipesDict) hciSvc->setProperty("pipes", pipesDict);
            if (hciSvc->attach(btNub)) {
                hciSvc->attachToParent(btNub, gIODTPlane);
                if (!hciSvc->start(btNub)) {
                    hciSvc->detach(btNub);
                } else {
                    btLogf(st, "[bt-hci] Registered IORegistry bluetooth + AppleBTHci (mac=02:86:35:67:50:02)\n");
                }
            }
            hciSvc->release();
        } else if (hciSvc) {
            hciSvc->release();
        }

        AppleBTMgmt *mgmtSvc = new AppleBTMgmt;
        if (mgmtSvc && mgmtSvc->init()) {
            mgmtSvc->setName("AppleBTMgmt");
            mgmtSvc->setName("AppleBTMgmt", gIODTPlane);
            if (mgmtSvc->attach(btNub)) {
                mgmtSvc->attachToParent(btNub, gIODTPlane);
                if (!mgmtSvc->start(btNub)) {
                    mgmtSvc->detach(btNub);
                } else {
                    btLogf(st, "[bt-mgmt] Registered IORegistry AppleBTMgmt\n");
                }
            }
            mgmtSvc->release();
        } else if (mgmtSvc) {
            mgmtSvc->release();
        }
        } else {
            btLogf(st, "[bt-qca] Registered IORegistry /arm-io/bluetooth (enc=1 spd=3200000)\n");
        }
        btNub->release();
    } else if (btNub) {
        btNub->release();
    }

    /* PERIDOT_F320_CENTAURI_VENDOR: Register plain IOService named "centauri" with
     * OSString ModuleVendor="USI" (no custom OSMetaClass, zero kext conflict).
     * libMobileGestalt copyWifiVendor() checks IOServiceNameMatching("centauri") +
     * "ModuleVendor" FIRST and returns "USI" immediately before ever touching AppleOLYHAL. */
    if (platform) {
        IOService *centauriSvc = new IOService;
        if (centauriSvc && centauriSvc->init()) {
            centauriSvc->setName("centauri");
            centauriSvc->setProperty("ModuleVendor", "USI");
            if (centauriSvc->attach(platform)) {
                centauriSvc->registerService();
                btLogf(st, "[bt-hci] Registered IORegistry centauri (ModuleVendor=USI)\n");
            }
            centauriSvc->release();
        } else if (centauriSvc) {
            centauriSvc->release();
        }
    }

    /* PERIDOT_F324_BT_ACIPC_HANDOFF: keep AppleOLYHAL/Module/ACIPC published so MobileGestalt/daemons never abort. */
    if (platform) {
        IOService *olySvc = new IOService;
        if (olySvc && olySvc->init()) {
            olySvc->setName("AppleOLYHAL");
            olySvc->setName("AppleOLYHAL", gIODTPlane);
            OSDictionary *hwId = OSDictionary::withCapacity(2);
            if (hwId) {
                OSNumber *chipNum = OSNumber::withNumber((unsigned long long)4387ULL, 64);
                OSString *stepStr = OSString::withCString("C2");
                if (chipNum) { hwId->setObject("C", chipNum); chipNum->release(); }
                if (stepStr) { hwId->setObject("s", stepStr); stepStr->release(); }
                olySvc->setProperty("HWIdentifiers", hwId);
                hwId->release();
            }
            if (olySvc->attach(platform)) {
                olySvc->attachToParent(platform, gIODTPlane);
                olySvc->registerService();
                btLogf(st, "[bt-acipc] Registered IORegistry AppleOLYHAL (HWIdentifiers C=4387 s=C2)\n");
            }
            olySvc->release();
        } else if (olySvc) {
            olySvc->release();
        }

        AppleBluetoothModule *modSvc = new AppleBluetoothModule;
        if (modSvc && modSvc->init()) {
            modSvc->setName("AppleBluetoothModule");
            if (modSvc->attach(platform)) {
                if (!modSvc->start(platform)) modSvc->detach(platform);
                else btLogf(st, "[bt-mod] Registered IORegistry AppleBluetoothModule\n");
            }
            modSvc->release();
        } else if (modSvc) {
            modSvc->release();
        }

        static const char *const kAcipcProtos[2] = { "rom", "hci" };
        for (uint32_t pi = 0; pi < 2u; pi++) {
            AppleConvergedIPCInterface *ifc = new AppleConvergedIPCInterface;
            if (ifc && ifc->init()) {
                ifc->setName(pi == 0u ? "AppleConvergedIPCInterface-rom" : "AppleConvergedIPCInterface-hci");
                ifc->setProperty("ACIPCInterfaceProtocol", kAcipcProtos[pi]);
                ifc->setProperty("ACIPCInterfaceTransport", "userclient");
                ifc->setProperty("ACIPCInterfaceUnit", (unsigned long long)pi, 32);
                if (ifc->attach(platform)) {
                    if (!ifc->start(platform)) ifc->detach(platform);
                }
                ifc->release();
            } else if (ifc) {
                ifc->release();
            }
        }
        btLogf(st, "[bt-acipc] Registered IORegistry AppleConvergedIPCInterface (rom + hci, transport=userclient)\n");
    }

    if (armIo) armIo->release();
    if (pipesDict) pipesDict->release();
    if (macData) macData->release();
}

namespace {
static void btRegisterAllServices(BtState *st) {
    registerAppleBTHciServices(st);
    if (gQcaBtMode == 0u) {
        registerBtUartControl(st);
        registerBtPowerDevices(st);
    }
}
} /* namespace */

extern "C" void peridot_bt_start(void) {
    if (__atomic_exchange_n(&gBtProbed, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    uint32_t qcaArg = 0u;
    if (PE_parse_boot_argn("bluetooth", &qcaArg, sizeof(qcaArg)) && qcaArg == 1u) {
        gQcaBtMode = 1u;
    }

    BtState *st = reinterpret_cast<BtState *>(IOMallocData(sizeof(BtState)));
    if (!st) {
        native_bt_stats[1] = (uint32_t)-12;
        return;
    }
    bzero(st, sizeof(BtState));
    st->lock = IOLockAlloc();

    BtHciBridge *br = reinterpret_cast<BtHciBridge *>(IOMallocData(sizeof(BtHciBridge)));
    if (br) {
        bzero(br, sizeof(BtHciBridge));
        br->uartLock = IOLockAlloc();
        br->rxLock   = IOLockAlloc();
        br->txIoLock = IOLockAlloc();
        br->rxIoLock = IOLockAlloc();
        st->bridge = br;
    }
    __atomic_store_n(&gBt, st, __ATOMIC_RELEASE);

    /* Runtime IORegistry / kern_control / devfs registration is deferred to btWorker
     * after bsd_init completes kern_control_init() and devfs_init(). */
    thread_t th = nullptr;
    if (kernel_thread_start(btWorker, st, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    } else {
        st->lastErr = -1;
        syncStats(st);
    }
}

extern "C" uint32_t peridot_bt_status_text(char *buf, uint32_t cap) {
    if (!buf || !cap) return 0u;
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    if (!st) {
        return (uint32_t)snprintf(buf, cap, "BT-f334: not-started(st=%u)", native_bt_stats[0]);
    }
    BtHciBridge *br = st->bridge;
    int n = snprintf(buf, cap,
        "BT-f334: stg=%u err=%d b=%u soc=%x p=%x bd=%02X:%02X:%02X:%02X:%02X:%02X fw=%s(%u/%u) tx=%u rx=%u ble=%u(%u) uc=%u/%u/%u/%u/%u/%u mg=%u vs=%u qd=%u mod=%u/%u ac=%u/%u/%u/%u bs=%u/%u/%u/%02x acl=%u/%u drp=%u ar=%u u=%u/%u qbt=%u/%u/%u,%u,%u,%u",
        st->stage, st->lastErr, st->curBaud,
        st->socId, st->patchVer,
        st->bdAddr[5], st->bdAddr[4], st->bdAddr[3], st->bdAddr[2], st->bdAddr[1], st->bdAddr[0],
        st->fwPart[0] ? st->fwPart : "-", st->tlvChunks, st->nvmChunks,
        st->txBytes, st->rxBytes, st->bleDevCount, st->bleAdvTotal,
        br ? br->ucAttachCnt : 0u, br ? br->ucOpenCnt : 0u, br ? br->ucCloseCnt : 0u,
        br ? br->hciTxPkts : 0u, br ? br->hciRxPkts : 0u, br ? br->ucReadCnt : 0u,
        br ? br->mgmtCalls : 0u,
        br ? br->hciVsSynth : 0u, br ? br->hciQcaDiagDrops : 0u,
        br ? br->btModAttachCnt : 0u, br ? br->btModFlrCnt : 0u,
        br ? br->acipcAttachCnt : 0u, br ? br->acipcImgCnt : 0u,
        br ? br->acipcWrCnt : 0u, br ? br->acipcRdCnt : 0u,
        br ? br->bleBridgeOnCnt : 0u, br ? (uint32_t)br->bleExtScanEnabled : 0u,
        br ? br->bleAdvRxCnt : 0u, br ? (uint32_t)br->bleExtScanLastSt : 0u,
        br ? br->aclTxCnt : 0u, br ? br->aclRxCnt : 0u, br ? br->hciRxDrops : 0u,
        br ? br->advRandReplayCnt : 0u, br ? br->uartCmdCnt : 0u, br ? br->pwrDevOpens : 0u,
        gQbtTxBytes, gQbtRxBytes,
        qbt_transport_activity[0], qbt_transport_activity[1],
        qbt_transport_activity[2], qbt_transport_activity[3]);
    if (n <= 0) return 0u;
    return ((uint32_t)n >= cap) ? (cap - 1u) : (uint32_t)n;
}

extern "C" const char *peridot_bt_get_log(uint32_t *outLen) {
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    if (!st) {
        if (outLen) *outLen = 0u;
        return nullptr;
    }
    if (outLen) *outLen = st->logLen;
    return st->logBuf;
}

extern "C" int peridot_bt_trigger_scan(uint32_t durationMs) {
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    if (!st || st->stage < 5u) return -1;
    if (durationMs < 500u) durationMs = 500u;
    if (durationMs > 10000u) durationMs = 10000u;
    __atomic_store_n(&st->scanReqMs, durationMs, __ATOMIC_RELEASE);
    return 0;
}

extern "C" void peridot_bt_get_stats(uint32_t out[16]) {
    if (!out) return;
    for (int i = 0; i < 16; ++i) out[i] = native_bt_stats[i];
}

extern "C" uint32_t peridot_bt_spatial_diag_text(char *buf, uint32_t cap) {
    if (!buf || cap < 128u) return 0u;
    BtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
    BtHciBridge *br = st ? st->bridge : nullptr;
    if (!br) return 0u;
    uint32_t pos = 0;
    int n = snprintf(buf, cap, "BT_ACL_SEC-f356(wr=%u):", br->aclSecWr);
    if (n > 0) pos = ((uint32_t)n < cap) ? (uint32_t)n : (cap - 1u);
    uint32_t stot = br->aclSecWr;
    uint32_t scnt = (stot < 24u) ? stot : 24u;
    uint32_t sstart = stot - scnt;
    for (uint32_t i = 0; i < scnt && pos + 44u < cap; ++i) {
        const BtHciBridge::BtAclSecRec &s = br->aclSecRing[(sstart + i) & 31u];
        int k = snprintf(buf + pos, cap - pos, " %us(%u/%u g%u/%u v%u d%u)",
                         (unsigned)s.sec, (unsigned)s.txPkts, (unsigned)s.rxPkts,
                         (unsigned)s.maxTxGapMs, (unsigned)s.maxRxGapMs,
                         (unsigned)s.vsCnt, (unsigned)s.drp);
        if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
    }
    if (pos + 32u < cap) {
        int k = snprintf(buf + pos, cap - pos, "\r\nBT_HCI_RING-f356(wr=%u):\r\n", br->traceWr);
        if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
    }
    uint32_t ttot = br->traceWr;
    uint32_t tcnt = (ttot < 40u) ? ttot : 40u;
    uint32_t tstart = ttot - tcnt;
    for (uint32_t i = 0; i < tcnt && pos + 72u < cap; ++i) {
        const BtHciBridge::BtTraceRec &r = br->traceRing[(tstart + i) & 63u];
        uint32_t dl = (r.len < 12u) ? (uint32_t)r.len : 12u;
        int k = snprintf(buf + pos, cap - pos, "  %ums %s l=%u [",
                         (unsigned)r.ms, r.dir ? "RX" : "TX", (unsigned)r.len);
        if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
        for (uint32_t j = 0; j < dl && pos + 5u < cap; ++j) {
            int k2 = snprintf(buf + pos, cap - pos, "%s%02x", j ? " " : "", r.data[j]);
            if (k2 > 0) pos += ((uint32_t)k2 < (cap - pos)) ? (uint32_t)k2 : (cap - pos - 1u);
        }
        if (pos + 4u < cap) {
            buf[pos++] = ']'; buf[pos++] = '\r'; buf[pos++] = '\n';
        }
    }
    if (pos + 32u < cap) {
        int k = snprintf(buf + pos, cap - pos, "BT_ACL_SIG-f357(wr=%u):\r\n", br->aclSigWr);
        if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
    }
    uint32_t atot = br->aclSigWr;
    uint32_t acnt = (atot < 48u) ? atot : 48u;
    uint32_t astart = atot - acnt;
    for (uint32_t i = 0; i < acnt && pos + 96u < cap; ++i) {
        const BtHciBridge::BtAclSigRec &r = br->aclSigRing[(astart + i) & 63u];
        int k = snprintf(buf + pos, cap - pos, "  %u..%ums %s h=%03x cid=%04x l=%u x%u [",
                         (unsigned)r.firstMs, (unsigned)r.lastMs, r.dir ? "RX" : "TX",
                         (unsigned)r.handle, (unsigned)r.cid, (unsigned)r.len, (unsigned)r.rep);
        if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
        uint32_t dl = (r.plen <= 20u) ? (uint32_t)r.plen : 20u;
        for (uint32_t j = 0; j < dl && pos + 5u < cap; ++j) {
            int k2 = snprintf(buf + pos, cap - pos, "%s%02x", j ? " " : "", r.p[j]);
            if (k2 > 0) pos += ((uint32_t)k2 < (cap - pos)) ? (uint32_t)k2 : (cap - pos - 1u);
        }
        if (pos + 4u < cap) {
            buf[pos++] = ']'; buf[pos++] = '\r'; buf[pos++] = '\n';
        }
    }
    buf[pos] = '\0';
    return pos;
}

extern "C" uint32_t peridot_bt_crash_scan_text(char *buf, uint32_t cap) {
    if (!buf || cap < 128u) return 0u;
    vfs_context_t ctx = vfs_context_current();
    const char *dirs[3];
    dirs[0] = "/private/var/mobile/Library/Logs/CrashReporter";
    dirs[1] = "/Library/Logs/CrashReporter";
    dirs[2] = "/private/var/logs/CrashReporter";
    uint32_t pos = 0;
    int n = snprintf(buf, cap, "CRASH_SCAN-f356:\r\n");
    if (n > 0) pos = ((uint32_t)n < cap) ? (uint32_t)n : (cap - 1u);

    char *dbuf = reinterpret_cast<char *>(IOMallocData(4096u));
    if (!dbuf) return pos;

    char pickPath[2][256];
    pickPath[0][0] = '\0';
    pickPath[1][0] = '\0';
    uint32_t picked = 0;

    for (unsigned di = 0; di < 3u && pos + 64u < cap; ++di) {
        vnode_t dir = NULLVP;
        if (vnode_lookup(dirs[di], 0, &dir, ctx) != 0 || !dir) continue;
        if (vnode_vtype(dir) != VDIR) { vnode_put(dir); continue; }
        int k0 = snprintf(buf + pos, cap - pos, " DIR %s:", dirs[di]);
        if (k0 > 0) pos += ((uint32_t)k0 < (cap - pos)) ? (uint32_t)k0 : (cap - pos - 1u);
        off_t off = 0;
        uint32_t listed = 0, total = 0;
        for (int eof = 0; !eof && total < 256u;) {
            uio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
            if (!uio) break;
            uio_addiov(uio, CAST_USER_ADDR_T(dbuf), 4096u);
            int cnt = 0;
            int rerr = VNOP_READDIR(dir, uio, 0, &eof, &cnt, ctx);
            size_t got = 4096u - (size_t)uio_resid(uio);
            off = uio_offset(uio);
            uio_free(uio);
            if (rerr || !got) break;
            for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
                const struct dirent *d = reinterpret_cast<const struct dirent *>(dbuf + at);
                if (!d->d_reclen) { eof = 1; break; }
                at += d->d_reclen;
                if (!d->d_ino || d->d_namlen == 0) continue;
                if ((d->d_namlen == 1 && d->d_name[0] == '.') ||
                    (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) continue;
                total++;
                char nm[128];
                size_t nl = d->d_namlen < 127u ? d->d_namlen : 127u;
                memcpy(nm, d->d_name, nl); nm[nl] = '\0';
                if (btStrContainsI(nm, ".ips") || btStrContainsI(nm, "crash") || btStrContainsI(nm, "panic")) {
                    if (listed < 20u && pos + nl + 4u < cap) {
                        int k = snprintf(buf + pos, cap - pos, " %s", nm);
                        if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
                        listed++;
                    }
                    bool rel = btStrContainsI(nm, "audio") || btStrContainsI(nm, "media") ||
                               btStrContainsI(nm, "blue") || btStrContainsI(nm, "locat") ||
                               btStrContainsI(nm, "motion") || btStrContainsI(nm, "webkit") ||
                               btStrContainsI(nm, "safari") || btStrContainsI(nm, "spring") ||
                               btStrContainsI(nm, "backboard");
                    if (rel && btStrContainsI(nm, ".ips")) {
                        uint32_t slot = (picked < 2u) ? picked++ : 1u;
                        snprintf(pickPath[slot], sizeof(pickPath[slot]), "%s/%s", dirs[di], nm);
                    }
                }
            }
        }
        vnode_put(dir);
        if (pos + 24u < cap) {
            int ke = snprintf(buf + pos, cap - pos, " (tot=%u)\r\n", total);
            if (ke > 0) pos += ((uint32_t)ke < (cap - pos)) ? (uint32_t)ke : (cap - pos - 1u);
        }
    }
    IOFreeData(dbuf, 4096u);

    for (uint32_t pi = 0; pi < 2u && pickPath[pi][0] && pos + 256u < cap; ++pi) {
        vnode_t vp = NULLVP;
        if (vnode_lookup(pickPath[pi], 0, &vp, ctx) != 0 || !vp) continue;
        char *fbuf = reinterpret_cast<char *>(IOMallocData(16385u));
        if (!fbuf) { vnode_put(vp); continue; }
        int resid = 0;
        int rerr = vn_rdwr(UIO_READ, vp, fbuf, 16384, 0, UIO_SYSSPACE, IO_NODELOCKED,
                           vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        vnode_put(vp);
        size_t got = (rerr == 0 && resid <= 16384) ? (size_t)(16384 - (resid > 0 ? resid : 0)) : 0u;
        fbuf[got] = '\0';
        int kh = snprintf(buf + pos, cap - pos, " IPS[%u]=%s (read=%u): ", pi, pickPath[pi], (uint32_t)got);
        if (kh > 0) pos += ((uint32_t)kh < (cap - pos)) ? (uint32_t)kh : (cap - pos - 1u);
        const char *tags[3];
        tags[0] = "\"procName\"";
        tags[1] = "\"exception\"";
        tags[2] = "\"termination\"";
        for (unsigned ti = 0; ti < 3u && pos + 140u < cap; ++ti) {
            const char *p = btFindSub(fbuf, got, tags[ti]);
            if (!p) continue;
            size_t rem = got - (size_t)(p - fbuf);
            size_t sn = rem < 120u ? rem : 120u;
            for (size_t j = 0; j < sn && pos + 4u < cap; ++j) {
                char ch = p[j];
                buf[pos++] = (ch >= 32 && ch < 127) ? ch : ' ';
            }
            if (pos + 4u < cap) { buf[pos++] = ' '; buf[pos++] = '|'; buf[pos++] = ' '; }
        }
        if (pos + 3u < cap) { buf[pos++] = '\r'; buf[pos++] = '\n'; }
        IOFreeData(fbuf, 16385u);
    }
    buf[pos] = '\0';
    return pos;
}

/* PERIDOT_F357_OSLOG_XRAY: read-only /private/var/db/diagnostics enumerator & chunk reader */
static uint64_t btGetFileSizeAndMtime(const char *path, vfs_context_t ctx, int64_t *outMtime) {
    if (outMtime) *outMtime = 0;
    vnode_t vp = NULLVP;
    if (vnode_lookup(path, 0, &vp, ctx) != 0 || !vp) return 0u;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_modify_time);
    uint64_t sz = 0u;
    if (vnode_getattr(vp, &va, ctx) == 0) {
        if (VATTR_IS_SUPPORTED(&va, va_data_size)) sz = va.va_data_size;
        if (outMtime && VATTR_IS_SUPPORTED(&va, va_modify_time)) *outMtime = (int64_t)va.va_modify_time.tv_sec;
    }
    vnode_put(vp);
    return sz;
}

extern "C" uint32_t peridot_oslog_list_files(char *outBuf, uint32_t cap,
                                             char bestPaths[5][256], uint32_t bestSizes[5]) {
    if (!outBuf || cap < 128u) return 0u;
    for (unsigned i = 0; i < 5u; ++i) {
        if (bestPaths) bestPaths[i][0] = '\0';
        if (bestSizes) bestSizes[i] = 0u;
    }
    vfs_context_t ctx = vfs_context_current();
    uint32_t pos = 0;
    int n = snprintf(outBuf, cap, "=== OSLOG_DIRS-f357 ===\r\n");
    if (n > 0) pos = ((uint32_t)n < cap) ? (uint32_t)n : (cap - 1u);

    char *dbuf = reinterpret_cast<char *>(IOMallocData(4096u));
    if (!dbuf) return pos;

    const char *dirs[5];
    dirs[0] = "/private/var/db/diagnostics";
    dirs[1] = "/private/var/db/diagnostics/Persist";
    dirs[2] = "/private/var/db/diagnostics/Special";
    dirs[3] = "/private/var/db/diagnostics/Signpost";
    dirs[4] = "/private/var/db/diagnostics/timesync";

    char persistBest[2][128];
    uint32_t persistSz[2] = {0u, 0u};
    int64_t persistMt[2] = {-1, -1};
    persistBest[0][0] = '\0';
    persistBest[1][0] = '\0';

    char specBest[128]; specBest[0] = '\0'; uint32_t specSz = 0u; int64_t specMt = -1;
    char signBest[128]; signBest[0] = '\0'; uint32_t signSz = 0u; int64_t signMt = -1;
    char tsBest[128];   tsBest[0]   = '\0'; uint32_t tsSz   = 0u; int64_t tsMt   = -1;

    for (unsigned di = 0; di < 5u && pos + 64u < cap; ++di) {
        vnode_t dir = NULLVP;
        int lerr = vnode_lookup(dirs[di], 0, &dir, ctx);
        if (lerr != 0 || !dir) {
            int k = snprintf(outBuf + pos, cap - pos, "DIR %s: lookup_err=%d\r\n", dirs[di], lerr);
            if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
            continue;
        }
        if (vnode_vtype(dir) != VDIR) { vnode_put(dir); continue; }
        int k0 = snprintf(outBuf + pos, cap - pos, "DIR %s:\r\n", dirs[di]);
        if (k0 > 0) pos += ((uint32_t)k0 < (cap - pos)) ? (uint32_t)k0 : (cap - pos - 1u);

        off_t off = 0;
        uint32_t total = 0;
        for (int eof = 0; !eof && total < 256u;) {
            uio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
            if (!uio) break;
            uio_addiov(uio, CAST_USER_ADDR_T(dbuf), 4096u);
            int cnt = 0;
            int rerr = VNOP_READDIR(dir, uio, 0, &eof, &cnt, ctx);
            size_t got = 4096u - (size_t)uio_resid(uio);
            off = uio_offset(uio);
            uio_free(uio);
            if (rerr || !got) break;
            for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
                const struct dirent *d = reinterpret_cast<const struct dirent *>(dbuf + at);
                if (!d->d_reclen) { eof = 1; break; }
                at += d->d_reclen;
                if (!d->d_ino || d->d_namlen == 0) continue;
                if ((d->d_namlen == 1 && d->d_name[0] == '.') ||
                    (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) continue;
                total++;
                char nm[128];
                size_t nl = d->d_namlen < 127u ? d->d_namlen : 127u;
                memcpy(nm, d->d_name, nl); nm[nl] = '\0';

                char fullp[256];
                snprintf(fullp, sizeof(fullp), "%s/%s", dirs[di], nm);
                int64_t mt = 0;
                uint64_t fsz = (di > 0u) ? btGetFileSizeAndMtime(fullp, ctx, &mt) : 0u;

                if (pos + nl + 48u < cap) {
                    int k = (di > 0u)
                        ? snprintf(outBuf + pos, cap - pos, "  %s (%llu B, mt=%lld)\r\n",
                                   nm, (unsigned long long)fsz, (long long)mt)
                        : snprintf(outBuf + pos, cap - pos, "  %s\r\n", nm);
                    if (k > 0) pos += ((uint32_t)k < (cap - pos)) ? (uint32_t)k : (cap - pos - 1u);
                }

                uint32_t sz32 = (fsz > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)fsz;
                if (di == 1u && btStrContainsI(nm, ".tracev3") && sz32 > 0u) {
                    bool newer0 = (persistBest[0][0] == '\0') || (mt > persistMt[0]) ||
                                  (mt == persistMt[0] && strcmp(nm, persistBest[0]) > 0);
                    if (newer0) {
                        memcpy(persistBest[1], persistBest[0], sizeof(persistBest[1]));
                        persistSz[1] = persistSz[0];
                        persistMt[1] = persistMt[0];
                        memcpy(persistBest[0], nm, sizeof(persistBest[0]));
                        persistSz[0] = sz32;
                        persistMt[0] = mt;
                    } else {
                        bool newer1 = (persistBest[1][0] == '\0') || (mt > persistMt[1]) ||
                                      (mt == persistMt[1] && strcmp(nm, persistBest[1]) > 0);
                        if (newer1) {
                            memcpy(persistBest[1], nm, sizeof(persistBest[1]));
                            persistSz[1] = sz32;
                            persistMt[1] = mt;
                        }
                    }
                } else if (di == 2u && btStrContainsI(nm, ".tracev3") && sz32 > 0u) {
                    if (specBest[0] == '\0' || mt > specMt || (mt == specMt && strcmp(nm, specBest) > 0)) {
                        memcpy(specBest, nm, sizeof(specBest));
                        specSz = sz32; specMt = mt;
                    }
                } else if (di == 3u && btStrContainsI(nm, ".tracev3") && sz32 > 0u) {
                    if (signBest[0] == '\0' || mt > signMt || (mt == signMt && strcmp(nm, signBest) > 0)) {
                        memcpy(signBest, nm, sizeof(signBest));
                        signSz = sz32; signMt = mt;
                    }
                } else if (di == 4u && btStrContainsI(nm, ".timesync") && sz32 > 0u) {
                    if (tsBest[0] == '\0' || mt > tsMt || (mt == tsMt && strcmp(nm, tsBest) > 0)) {
                        memcpy(tsBest, nm, sizeof(tsBest));
                        tsSz = sz32; tsMt = mt;
                    }
                }
            }
        }
        vnode_put(dir);
    }
    IOFreeData(dbuf, 4096u);

    if (bestPaths && bestSizes) {
        if (persistBest[0][0]) {
            snprintf(bestPaths[0], 256u, "%s/%s", dirs[1], persistBest[0]);
            bestSizes[0] = persistSz[0];
        }
        if (persistBest[1][0] && persistSz[0] < 393216u) {
            snprintf(bestPaths[1], 256u, "%s/%s", dirs[1], persistBest[1]);
            bestSizes[1] = persistSz[1];
        }
        if (specBest[0]) {
            snprintf(bestPaths[2], 256u, "%s/%s", dirs[2], specBest);
            bestSizes[2] = specSz;
        }
        if (signBest[0]) {
            snprintf(bestPaths[3], 256u, "%s/%s", dirs[3], signBest);
            bestSizes[3] = signSz;
        }
        if (tsBest[0]) {
            snprintf(bestPaths[4], 256u, "%s/%s", dirs[4], tsBest);
            bestSizes[4] = tsSz;
        }
    }
    outBuf[pos] = '\0';
    return pos;
}

extern "C" int peridot_oslog_read_chunk(const char *path, uint64_t offset,
                                        uint8_t *dst, uint32_t len, uint32_t *outGot) {
    if (outGot) *outGot = 0u;
    if (!path || !dst || len == 0u) return EINVAL;
    if (len > 65536u) len = 65536u;
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULLVP;
    int err = vnode_lookup(path, 0, &vp, ctx);
    if (err != 0 || !vp) return err ? err : ENOENT;
    int resid = 0;
    int rerr = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(dst), (int)len, (off_t)offset,
                       UIO_SYSSPACE, IO_NODELOCKED, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    vnode_put(vp);
    if (rerr == 0 && outGot) {
        int r = (resid > 0) ? resid : 0;
        *outGot = (r <= (int)len) ? (uint32_t)((int)len - r) : 0u;
    }
    return rerr;
}
