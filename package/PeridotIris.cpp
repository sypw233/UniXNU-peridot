// SPDX-License-Identifier: BSD-2-Clause-Patent
// PERIDOT_F385_IRIS_BRINGUP: SM8635 (cliffs / Poco F6) Qualcomm Iris VPU30 Bring-up + HFI2 Handshake
//
// Verified hardware parameters (stock Poco F6 vendor_boot DTB + msm_video.ko + videocc-volcano.ko):
//   - Core MMIO:   0x0aa00000 size 0x000f0000 (qcom,cliffs-vidc)
//   - VideoCC:     0x0aaf0000 size 0x00010000 (videocc-volcano.ko)
//   - GCC:         0x00100000 size 0x00080000 (gcc_video_axi0_clk=0x32018, qmip ahb=0x3200c/0x32010)
//   - Apps SMMU:   0x15000000 size 0x00100000
//       non_secure_cb:       SID=0x1940, ACTLR=0x103, IOVA 0x25800000..0xe0000000 (+ dev regions 0xffade000..0xffae0fff)
//       non_secure_pixel_cb: SID=0x1947, ACTLR=0x103, IOVA 0x00100000..0xe0000000
//   - Firmware:    /private/var/ngpu/firmware/vpu30_2v.mbn (ELF32 relocatable, 2.33 MiB)
//   - Carveout:    video_region @ 0x9899c000 size 0x00800000 (8 MiB), TrustZone PAS_ID = 9
//   - IRQ:         GIC SPI 174 (0xae) -> INTID 206 (level-high)
//   - UBWC cliffs: max_ch=8, mal=32, hbb=16, swzl1=0, swzl2=1, swzl3=1, bank_spread=1
//
// Strict invariant: __DATA,__data == 0 bytes (all mutable globals zero-initialized in __BSS).

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/OSKextLib.h>
#include <libkern/copyio.h>
#include <mach/kmod.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>

extern "C" {
#include "qcom/QcomMdt.h"
#include "qcom/QcomRpmh.h"
#include "qcom/QcomScm.h"
#include "PeridotQcomBus.h"
#include "PeridotIris.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_iris_service_static_init(void) __asm__("__GLOBAL__sub_I_PeridotIrisService.cpp");

int iris_vsnprintf(char *buf, size_t sz, const char *fmt, va_list ap) __asm("_vsnprintf");
int iris_snprintf(char *buf, size_t sz, const char *fmt, ...) __asm("_snprintf");
extern int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
}

#include "PeridotIrisTestStream.h"

namespace {

// ---- Physical bases & constants ----
constexpr uint64_t kCmdDbBase       = 0x81c60000ull;
constexpr uint32_t kCmdDbSize       = 0x00020000u;
constexpr uint64_t kGccBase         = 0x00100000ull;
constexpr uint32_t kGccSize         = 0x00080000u;
constexpr uint64_t kVidcBase        = 0x0aa00000ull;
constexpr uint32_t kVidcSize        = 0x000f0000u;
constexpr uint64_t kVideoCcBase     = 0x0aaf0000ull;
constexpr uint32_t kVideoCcSize     = 0x00010000u;
constexpr uint64_t kAppsSmmuBase    = 0x15000000ull;
constexpr uint32_t kAppsSmmuSize    = 0x00100000u;
constexpr uint64_t kVideoRegionBase = 0x9899c000ull;
constexpr uint32_t kVideoRegionSize = 0x00800000u;

constexpr uint32_t kPasVideo        = 9u;
constexpr uint32_t kVidcSpi         = 174u;           // 0xae
constexpr uint32_t kVidcGicIrq      = 32u + kVidcSpi; // 206

constexpr uint16_t kSidNonSecure    = 0x1940u;
constexpr uint16_t kSidPixel        = 0x1947u;
constexpr uint32_t kVidcActlr       = 0x00000103u;

// UC_REGION & HFI2 shared queues (matches stock msm_video.ko cliffs layout: 800 KiB x 3 + 4 KiB hdr + 4 KiB SFR < 3 MiB)
constexpr uint32_t kUcRegionIova    = 0x25800000u;
constexpr uint32_t kUcRegionSize    = 0x00300000u; // 3 MiB
constexpr uint32_t kHfiQueueBytes   = 0x000c8000u; // 800 KiB per queue
constexpr uint32_t kHfiNumQueues    = 3u;
constexpr uint32_t kHfiTableAligned = 0x00259000u; // ALIGN(456 + 3 * 0xc8000, 4096) = 2,461,696 B
constexpr uint32_t kSfrOffset       = kHfiTableAligned; // 0x25a59000
constexpr uint32_t kSfrSize         = 0x00001000u;
constexpr uint32_t kMmapOffset      = kSfrOffset + kSfrSize; // 0x25a5a000 (4 KiB MMAP_BUF)
constexpr uint32_t kHfiMaxPktSize   = 4096u;

// QCOM SCM Memory Protection service for TZBSP_MEM_PROTECT_VIDEO_VAR
// Stock cliffs_context_bank_table: non_secure start=0x25800000, secure_nonpixel=[0x01000000, size=0x24800000]
constexpr uint32_t kScmSvcMp          = 0x0cu;
constexpr uint32_t kScmMpVideoVar     = 0x08u;
constexpr uint32_t kCpStart           = 0x00000000u;
constexpr uint32_t kCpSize            = 0x25800000u;
constexpr uint32_t kCpNonPixelStart   = 0x01000000u;
constexpr uint32_t kCpNonPixelSize    = 0x24800000u;

// Stock cliffs_device_region_table (3 x 4 KiB MMIO pages mapped into SID 0x1940 Stage-1)
constexpr uint32_t kDevRegionIovaBase = 0xffade000u;
constexpr uint32_t kDevRegionSize     = 0x00003000u;
constexpr uint64_t kDevRegionPa0      = 0x17421000ull; // IOVA 0xffade000
constexpr uint64_t kDevRegionPa1      = 0x00508000ull; // IOVA 0xffadf000
constexpr uint64_t kDevRegionPa2      = 0x0aae0000ull; // IOVA 0xffae0000

// SMMU Stage-1 4K LPAE descriptors (proven PeridotWpssProbe / TouchProbe recipe)
constexpr uint64_t kPtAddrMask      = 0x0000fffffffff000ull;
constexpr uint64_t kPtTableDesc     = 0x3ull;
constexpr uint64_t kPtPageAttrs     = 0x0000000000000743ull; // Valid+Page | Attr0(WBWA) | AP=01 | SH=IS | AF=1
constexpr uint64_t kPtDeviceAttrs   = 0x0000000000000747ull; // Valid+Page | Attr1(Device-nGnRnE) | AP=01 | SH=IS | AF=1

// GCC video offsets (SM8635 cliffs / SM8650)
constexpr uint32_t kGccVideoBcr     = 0x32000u;
constexpr uint32_t kGccVideoAhb     = 0x32004u; // GCC_VIDEO_AHB_CLK (critical CBCR!)
constexpr uint32_t kGccQmipVcodec   = 0x3200cu;
constexpr uint32_t kGccQmipVCpu     = 0x32010u;
constexpr uint32_t kGccVideoAxi0    = 0x32018u;
constexpr uint32_t kGccVideoXo      = 0x32030u; // GCC_VIDEO_XO_CLK (critical CBCR!)

// VideoCC offsets (verified from stock videocc-volcano.ko & vendor_boot DTB)
constexpr uint32_t kVccPll0Mode     = 0x0000u;
constexpr uint32_t kVccPll0Opmode   = 0x0004u;
constexpr uint32_t kVccPll0Status   = 0x000cu;
constexpr uint32_t kVccPll0LVal     = 0x0010u;
constexpr uint32_t kVccPll0Alpha    = 0x0014u;
constexpr uint32_t kVccPll0UserCtl  = 0x0018u;
constexpr uint32_t kVccPll0UserCtlU = 0x001cu;
constexpr uint32_t kVccPll0CfgCtl   = 0x0020u;
constexpr uint32_t kVccPll0CfgCtlU  = 0x0024u;
constexpr uint32_t kVccPll0CfgCtlU1 = 0x0028u;
constexpr uint32_t kVccPll0TestCtl  = 0x002cu;
constexpr uint32_t kVccPll0TestCtlU = 0x0030u;
constexpr uint32_t kVccPll0TestCtl1 = 0x0034u;
constexpr uint32_t kVccPll0TestCtl2 = 0x0038u;

constexpr uint32_t kVccMvs0Rcgr     = 0x8000u;
constexpr uint32_t kVccAhbRcgr      = 0x8030u;
constexpr uint32_t kVccMvs0cGdscr   = 0x804cu;
constexpr uint32_t kVccMvs0cClk     = 0x8064u;
constexpr uint32_t kVccMvs0cDiv2    = 0x8070u;
constexpr uint32_t kVccMvs0Gdscr    = 0x80a4u;
constexpr uint32_t kVccMvs0Clk      = 0x80b8u;
constexpr uint32_t kVccMvs0Div      = 0x80c4u;
constexpr uint32_t kVccAhbClk       = 0x80f4u; // VIDEO_CC_AHB_CLK (critical CBCR!)
constexpr uint32_t kVccXoRcgr       = 0x810cu;
constexpr uint32_t kVccXoClk        = 0x8124u; // VIDEO_CC_XO_CLK (critical CBCR!)
constexpr uint32_t kVccSleepRcgr    = 0x8128u;
constexpr uint32_t kVccSleepClk     = 0x8140u; // VIDEO_CC_SLEEP_CLK (critical CBCR!)
constexpr uint32_t kVccMvs0Shift    = 0x8144u;
constexpr uint32_t kVccMvs0cShift   = 0x8148u;

// Iris VPU30/33 core registers (relative to 0x0aa00000)
constexpr uint32_t kRegCpuCsErrCode   = 0x0a0018u;
constexpr uint32_t kRegCpuCsA2hClr    = 0x0a001cu;
constexpr uint32_t kRegDevRegionAddr  = 0x0a0024u;
constexpr uint32_t kRegDevRegionSize  = 0x0a0028u;
constexpr uint32_t kRegCtrlInit       = 0x0a0048u;
constexpr uint32_t kRegCtrlStatus     = 0x0a004cu;
constexpr uint32_t kRegQtblInfo       = 0x0a0050u;
constexpr uint32_t kRegQtblAddr       = 0x0a0054u;
constexpr uint32_t kRegSfrAddr        = 0x0a005cu;
constexpr uint32_t kRegMmapAddr       = 0x0a0060u;
constexpr uint32_t kRegUcRegionAddr   = 0x0a0064u;
constexpr uint32_t kRegUcRegionSize   = 0x0a0068u;
constexpr uint32_t kRegCpuCsH2xIntEn  = 0x0a0148u;
constexpr uint32_t kRegCpuIcSoftInt   = 0x0a0150u;
constexpr uint32_t kRegCpuCsX2Rpmh    = 0x0a0168u;
constexpr uint32_t kRegWrapIntrStat   = 0x0b000cu;
constexpr uint32_t kRegWrapIntrMask   = 0x0b0010u;
constexpr uint32_t kRegWrapCorePwrSt  = 0x0b0080u;
constexpr uint32_t kRegWrapCoreClkCfg = 0x0b0088u;

// HFI Gen2 protocol definitions
constexpr uint32_t kHfiCmdInit                = 0x01000001u;
constexpr uint32_t kHfiCmdOpen                = 0x01000003u;
constexpr uint32_t kHfiCmdClose               = 0x01000004u;
constexpr uint32_t kHfiCmdStart               = 0x01000005u;
constexpr uint32_t kHfiCmdStop                = 0x01000006u;
constexpr uint32_t kHfiCmdDrain               = 0x01000007u;
constexpr uint32_t kHfiCmdResume              = 0x01000008u;
constexpr uint32_t kHfiCmdBuffer              = 0x01000009u;
constexpr uint32_t kHfiCmdSubscribeMode       = 0x0100000bu;
constexpr uint32_t kHfiCmdSettingsChange      = 0x0100000cu;

constexpr uint32_t kHfiPropImageVersion       = 0x03000001u;
constexpr uint32_t kHfiPropIfpc               = 0x03000002u;
constexpr uint32_t kHfiPropUbwcMaxChannels    = 0x03000003u;
constexpr uint32_t kHfiPropUbwcMalLength      = 0x03000004u;
constexpr uint32_t kHfiPropUbwcHbb            = 0x03000005u;
constexpr uint32_t kHfiPropUbwcSwzl1          = 0x03000006u;
constexpr uint32_t kHfiPropUbwcSwzl2          = 0x03000007u;
constexpr uint32_t kHfiPropUbwcSwzl3          = 0x03000008u;
constexpr uint32_t kHfiPropUbwcBankSpread     = 0x03000009u;
constexpr uint32_t kHfiPropDebugConfig        = 0x0300000au;
constexpr uint32_t kHfiPropDebugLogLevel      = 0x0300000bu;

constexpr uint32_t kHfiPropCodec              = 0x03000100u;
constexpr uint32_t kHfiPropColorFormat        = 0x03000101u;
constexpr uint32_t kHfiPropBitstreamRes       = 0x03000103u;
constexpr uint32_t kHfiPropLinearStrideScan   = 0x03000104u;
constexpr uint32_t kHfiPropCropOffsets        = 0x03000105u;
constexpr uint32_t kHfiPropProfile            = 0x03000107u;
constexpr uint32_t kHfiPropLevel              = 0x03000108u;
constexpr uint32_t kHfiPropStage              = 0x0300010au;
constexpr uint32_t kHfiPropPipe               = 0x0300010bu;
constexpr uint32_t kHfiPropBitDepth           = 0x0300010fu;
constexpr uint32_t kHfiPropCodedFrames        = 0x03000120u;
constexpr uint32_t kHfiPropCabacSession       = 0x03000121u;
constexpr uint32_t kHfiPropFwMinOutCount      = 0x03000124u;
constexpr uint32_t kHfiPropMaxReorderFrames   = 0x03000127u;
constexpr uint32_t kHfiPropPocType            = 0x03000128u;
constexpr uint32_t kHfiPropSignalColorInfo    = 0x03000155u;
constexpr uint32_t kHfiPropPictureType        = 0x03000162u;
constexpr uint32_t kHfiPropDecDefaultHeader   = 0x03000168u;
constexpr uint32_t kHfiPropDecStartFromRapFrame = 0x03000169u;
constexpr uint32_t kHfiPropNoOutput           = 0x0300016au;
constexpr uint32_t kHfiPropWorstCompRatio     = 0x03000174u;
constexpr uint32_t kHfiPropWorstComplexFactor = 0x03000175u;
constexpr uint32_t kHfiPropOpbEnable          = 0x03000184u;
constexpr uint32_t kHfiPropComvBufCount       = 0x03000193u;

constexpr uint32_t kHfiSessErrBegin           = 0x04000000u;
constexpr uint32_t kHfiSessErrEnd             = 0x04ffffffu;
constexpr uint32_t kHfiSysErrBegin            = 0x05000000u;
constexpr uint32_t kHfiSysErrEnd              = 0x05ffffffu;
constexpr uint32_t kHfiInfoDrainLast          = 0x06000006u;
constexpr uint32_t kHfiInfoPscLast            = 0x06000007u;

constexpr uint32_t kHfiPortNone               = 0u;
constexpr uint32_t kHfiPortBitstream          = 1u;
constexpr uint32_t kHfiPortRaw                = 2u;

constexpr uint32_t kHfiPayloadNone            = 0u;
constexpr uint32_t kHfiPayloadU32             = 1u;
constexpr uint32_t kHfiPayloadU64             = 3u;
constexpr uint32_t kHfiPayloadStructure       = 5u;
constexpr uint32_t kHfiPayloadU32Enum         = 9u;
constexpr uint32_t kHfiPayload32Packed        = 10u;
constexpr uint32_t kHfiPayloadU32Array        = 11u;
constexpr uint32_t kHfiPayload64Packed        = 13u;

constexpr uint32_t kHfiModePsc                = 1u;
constexpr uint32_t kHfiModeProperty           = 2u;

constexpr uint32_t kHfiCodecDecodeAvc         = 1u;
constexpr uint32_t kHfiColorFmtNv12           = 1u;
constexpr uint32_t kHfiBitDepth8              = (8u << 16) | 8u;

constexpr uint32_t kHfiBufBitstream           = 1u;
constexpr uint32_t kHfiBufRaw                 = 2u;
constexpr uint32_t kHfiBufDpb                 = 6u;
constexpr uint32_t kHfiBufBin                 = 7u;
constexpr uint32_t kHfiBufLine                = 8u;
constexpr uint32_t kHfiBufComv                = 10u;
constexpr uint32_t kHfiBufNonComv             = 11u;
constexpr uint32_t kHfiBufPersist             = 12u;

constexpr uint32_t kHfiBufHostFlagRelease     = 0x00000001u;
constexpr uint32_t kHfiBufHostCbNonSecure     = 0x00000200u;
constexpr uint32_t kHfiBufFwFlagReleaseDone   = 0x00000001u;

constexpr uint32_t kHfiHostFlagNone           = 0u;
constexpr uint32_t kHfiHostFlagIntrReq        = 1u << 0;
constexpr uint32_t kHfiHostFlagRespReq        = 1u << 1;
constexpr uint32_t kHfiHostFlagNonDiscard     = 1u << 2;
constexpr uint32_t kHfiHostFlagGetProp        = 1u << 3;

constexpr uint32_t kHfiFwFlagSuccess          = 1u << 0;
constexpr uint32_t kHfiFwFlagSessError        = 1u << 2;
constexpr uint32_t kHfiFwFlagSysError         = 1u << 3;

constexpr uint32_t kHfiVideoArchLx            = 1u;
constexpr uint16_t kIfaceqDfltQhdr            = 0x0101u;
constexpr uint32_t kIrisNumVppPipes           = 2u; // PROD_IRIS3_2P

// Dynamic SMMU IOVA pools (within L1[0] = 0..1 GiB, 4K aligned)
// Self-test partition: NS [0x26000000..0x29000000) (48 MiB), PXL [0x02000000..0x04000000) (32 MiB)
// User sessions (x4):  NS [0x29000000 + slot*0x05000000) (80 MiB each), PXL [0x04000000 + slot*0x0e000000) (224 MiB each)
constexpr uint32_t kNsDynIovaBase             = 0x26000000u;
constexpr uint32_t kNsDynIovaLimit            = 0x29000000u;
constexpr uint32_t kPxlDynIovaBase            = 0x02000000u;
constexpr uint32_t kPxlDynIovaLimit           = 0x04000000u;

constexpr uint32_t kUserMaxSessions           = 4u;
constexpr uint32_t kUserInSlots               = 16u;
constexpr uint32_t kUserCompletedCap          = 32u;
constexpr uint32_t kUserNsBase                = 0x29000000u;
constexpr uint32_t kUserNsStride              = 0x05000000u; // 80 MiB per session
constexpr uint32_t kUserPxlBase               = 0x04000000u;
constexpr uint32_t kUserPxlStride             = 0x0e000000u; // 224 MiB per session
constexpr uint64_t kIrisReseedTs              = 0xFFFFFFFFFFFFFFFEULL;
constexpr uint32_t kIrisMaxCacheIdr           = 512u * 1024u;

struct IrisHfiQueueHeader {
    uint32_t status;
    uint32_t start_addr;
    uint16_t queue_type;
    uint16_t header_type;
    uint32_t q_size;
    uint32_t pkt_size;
    uint32_t pkt_drop_cnt;
    uint32_t rx_wm;
    uint32_t tx_wm;
    uint32_t rx_req;
    uint32_t tx_req;
    uint32_t rx_irq_status;
    uint32_t tx_irq_status;
    uint32_t read_idx;
    uint32_t write_idx;
};

struct IrisHfiQueueTableHeader {
    uint32_t version;
    uint32_t size;
    uint32_t qhdr0_offset;
    uint32_t qhdr_size;
    uint32_t num_q;
    uint32_t num_active_q;
    uint64_t device_addr;
    char name[256];
    IrisHfiQueueHeader q_hdr[kHfiNumQueues];
};

struct IrisHfiHeader {
    uint32_t size;
    uint32_t session_id;
    uint32_t header_id;
    uint32_t reserved[4];
    uint32_t num_packets;
};

struct IrisHfiPacket {
    uint32_t size;
    uint32_t type;
    uint32_t flags;
    uint32_t payload_info;
    uint32_t port;
    uint32_t packet_id;
    uint32_t reserved[2];
};

struct IrisHfiDebugHeader {
    uint32_t size;
    uint32_t debug_level;
    uint32_t reserved[2];
};

struct IrisHfiBuffer {
    uint32_t type;
    uint32_t index;
    uint64_t base_address;
    uint32_t addr_offset;
    uint32_t buffer_size;
    uint32_t data_offset;
    uint32_t data_size;
    uint64_t timestamp;
    uint32_t flags;
    uint32_t reserved[5];
};

static_assert(sizeof(IrisHfiQueueHeader) == 56, "IrisHfiQueueHeader size mismatch");
static_assert(sizeof(IrisHfiQueueTableHeader) == 456, "IrisHfiQueueTableHeader size mismatch");
static_assert(sizeof(IrisHfiHeader) == 32, "IrisHfiHeader size mismatch");
static_assert(sizeof(IrisHfiPacket) == 32, "IrisHfiPacket size mismatch");
static_assert(sizeof(IrisHfiBuffer) == 64, "IrisHfiBuffer size mismatch");

struct IrisDmaBuf {
    IOBufferMemoryDescriptor *desc;
    uint8_t *va;
    uint32_t iova;
    uint32_t size;
    bool isPixel;
};

struct IrisPscParams {
    uint32_t bitstreamRes;
    uint32_t cropOffsets[2];
    uint32_t codedFrames;
    uint32_t bitDepth;
    uint32_t fwMinOutCount;
    uint32_t pocType;
    uint32_t profile;
    uint32_t level;
    uint32_t signalColorInfo;
    uint32_t maxReorderFrames;
};

struct IrisSessionState {
    uint32_t sessionId;
    volatile uint32_t openDone;
    volatile uint32_t startInDone;
    volatile uint32_t startOutDone;
    volatile uint32_t stopInDone;
    volatile uint32_t stopOutDone;
    volatile uint32_t drainDone;
    volatile uint32_t drainLast;
    volatile uint32_t resumeDone;
    volatile uint32_t closeDone;
    volatile uint32_t pscSeen;
    volatile uint32_t pscLast;
    volatile uint32_t sessErr;
    volatile uint32_t relBufDoneCnt;
    volatile uint32_t inBufDoneCnt;
    volatile uint32_t outBufDoneCnt;
    volatile uint32_t lastOutIndex;
    volatile uint32_t lastOutDataSize;
    volatile uint32_t lastOutFlags;
    volatile uint64_t lastOutTs;
    IrisPscParams psc;
};

enum IrisStage : uint32_t {
    StIdle    = 0,
    StWaitFw  = 1,
    StRpmh    = 2,
    StClocks  = 3,
    StSmmu    = 4,
    StPas     = 5,
    StPreset  = 6,
    StIrq     = 7,
    StBootFw  = 8,
    StHfiInit = 9,
    StReady   = 10,
};

struct Window {
    IODeviceMemory *mem;
    IOMemoryMap *map;
    volatile uint8_t *va;
    uint32_t size;
};

struct PtPage {
    IOBufferMemoryDescriptor *desc;
    uint64_t *va;
    uint64_t pa;
};

struct ScmResult {
    int64_t x0;
    uint64_t x1;
};

struct FwMemCtx {
    const uint8_t *buf;
    size_t len;
};

constexpr uint32_t kLogCap = 65536u;

struct IrisUserOutSlot {
    bool mapped;
    bool inFlight;
    bool userOwned;
    IOMemoryDescriptor *desc;
    IOMemoryMap *kmap;
    uint8_t *kva;
    uint32_t iova;
    uint32_t size;
    uint32_t strideY;
    uint32_t scanlinesY;
};

struct IrisUserSession {
    bool inUse;
    bool rawStarted;
    bool needReinit;
    uint32_t slotIdx;
    uint32_t sessionId;
    void *ownerTag;
    // Concurrency guard: holders take a reference while hfiLock is dropped in
    // sleepIrqWakeableLocked(); closing is set once teardown starts so no new
    // user-client call can acquire the session. Memory is freed only when
    // closing != 0 and refCount reaches 0.
    volatile uint32_t refCount;
    volatile uint32_t closing;

    uint32_t codec;
    uint32_t initW;
    uint32_t initH;
    uint32_t regStrideY;
    uint32_t regScanlinesY;
    uint32_t regBufSize;
    uint32_t regOutCount;

    uint32_t nsCursor;
    uint32_t nsLimit;
    uint32_t pxlCursor;
    uint32_t pxlLimit;

    // Session state flags updated by processMsgQueue
    volatile uint32_t openDone;
    volatile uint32_t startInDone;
    volatile uint32_t startOutDone;
    volatile uint32_t stopInDone;
    volatile uint32_t stopOutDone;
    volatile uint32_t drainDone;
    volatile uint32_t drainLast;
    volatile uint32_t resumeDone;
    volatile uint32_t closeDone;
    volatile uint32_t pscSeen;
    volatile uint32_t pscLast;
    volatile uint32_t sessErr;
    IrisPscParams psc;

    // NS internal buffers (SID 0x1940)
    IrisDmaBuf bPersist;
    IrisDmaBuf bBin;
    IrisDmaBuf bComv;
    IrisDmaBuf bNonComv;
    IrisDmaBuf bLine;
    IrisDmaBuf bBinOld;
    IrisDmaBuf bComvOld;
    IrisDmaBuf bNonComvOld;
    IrisDmaBuf bLineOld;

    // NS input bitstream ring (SID 0x1940)
    IrisDmaBuf inBufs[kUserInSlots];
    bool inFlight[kUserInSlots];
    uint32_t inFlightInput;

    // PXL DPB buffers (SID 0x1947)
    IrisDmaBuf dpbBufs[PERIDOT_IRIS_MAX_OUT_SLOTS];
    uint32_t dpbCount;

    // PXL zero-copy user IOSurface output slots (SID 0x1947)
    IrisUserOutSlot outSlots[PERIDOT_IRIS_MAX_OUT_SLOTS];
    uint32_t inFlightOutput;

    // Completed frame ring (produced by processMsgQueue, consumed by user Submit/Poll/Drain)
    PeridotIrisCompletedFrame compRing[kUserCompletedCap];
    uint32_t compHead;
    uint32_t compTail;
    uint32_t lastCompIdx;
    bool hasLastComp;

    // Diagnostics & 2nd-PSC counters
    uint32_t inSubCnt;
    uint32_t inDoneCnt;
    uint32_t outDoneCnt;
    uint32_t dpbRetCnt;
    uint32_t dpbPendingRequeue;
    uint32_t needDbgDump;
    uint32_t comvCap;
    volatile uint32_t relBufDoneCnt;
    uint8_t *lastIdrBuf;
    uint32_t lastIdrCap;
    uint32_t lastIdrLen;
    uint32_t rawPendingRequeue;
    uint32_t reseedLogCnt;
    bool needIdrReseed;
    uint32_t pscCount;
    uint32_t lastMsgPkt;
    uint32_t msgLogCnt;
    uint32_t busyLogCnt;
    uint32_t lastDrainSubCnt;
    uint32_t drainLogCnt;
};

struct IrisState {
    IOLock *logLock;
    IOLock *hfiLock;
    volatile uint32_t irqWakeEvt;
    char logBuf[kLogCap];
    uint32_t logLen;

    volatile uint32_t stage;
    volatile int32_t lastErr;
    volatile uint32_t irqCount;
    volatile uint32_t lastIntrStatus;
    volatile uint32_t ctrlStatus;
    volatile uint32_t hfiInitOk;
    volatile uint32_t hfiVerOk;
    volatile uint32_t smmuNsBank;
    volatile uint32_t smmuNsSlot;
    volatile uint32_t smmuPxlBank;
    volatile uint32_t smmuPxlSlot;
    volatile uint32_t smmuLastFsr;
    volatile uint32_t smmuPxlLastFsr;
    volatile int32_t pasRc0;
    volatile uint32_t pasRc1;

    // Self-test status
    volatile int32_t selftestRc;
    volatile uint32_t selftestRun;
    volatile uint32_t selftestY;
    volatile uint32_t selftestU;
    volatile uint32_t selftestV;

    char fwVersion[96];
    char sfrMsg[96];

    Window gccW;
    Window vccW;
    Window vidcW;
    Window smmuW;
    uint32_t nsCbOff;
    uint32_t pxlCbOff;

    // SMMU Stage-1 page tables for SID 0x1940 (non_secure_cb)
    PtPage nsL1;
    PtPage nsL2Lo;        // L1[0] -> 0x0000_0000..0x3fff_ffff
    PtPage nsL3Q0;        // L2[0x12c] -> 0x2580_0000..0x259f_ffff (2 MiB)
    PtPage nsL3Q1;        // L2[0x12d] -> 0x25a0_0000..0x25bf_ffff (1 MiB used)
    PtPage nsL2Hi;        // L1[3] -> 0xc000_0000..0xffff_ffff
    PtPage nsL3Dev;       // L2[0x1fd] -> 0xffa0_0000..0xffbf_ffff (dev regions @ 0xde/0xdf/0xe0)
    PtPage nsL3Dyn[512];  // On-demand L3 tables for L1[0] NS dynamic pool (0x2600_0000..0x3eff_ffff)
    uint32_t nsNextIova;

    // SMMU Stage-1 page tables for SID 0x1947 (non_secure_pixel_cb)
    PtPage pxlL1;
    PtPage pxlL2Lo;       // L1[0] -> 0x0000_0000..0x3fff_ffff
    PtPage pxlL3Dyn[512]; // On-demand L3 tables for L1[0] Pixel dynamic pool (0x0200_0000..0x3eff_ffff)
    uint32_t pxlNextIova;

    // 3 MiB UC_REGION (CPU VA contiguous, VPU IOVA contiguous @ 0x25800000)
    IOBufferMemoryDescriptor *ucDesc;
    IOMemoryMap *ucMap;
    uint8_t *ucVa;
    bool ucUncached;

    // HFI2 packet sequence numbers & scratch buffer
    uint32_t headerId;
    uint32_t packetId;
    uint8_t pktScratch[kHfiMaxPktSize];

    // Active self-test session state
    IrisSessionState sess;
    uint32_t nextSessionId;

    // Multi-session userspace HW decode pool
    IrisUserSession *uSess[kUserMaxSessions];
    uint32_t userLogCount;
    volatile uint32_t activeUserSessions;
    volatile uint64_t totalHwFrames;
    volatile uint32_t armedReady;

    // Cached firmware image (kept until Step 3 PAS load finishes)
    uint8_t *fwBuf;
    size_t   fwLen;
    volatile uint32_t stepIdx;
    volatile uint32_t stepBusy;

    // RPMh resources
    QcomRpmhResource mmcx;
    QcomRpmhResource mxc;
    bool hasMmcx;
    bool hasMxc;
};

// Zero-initialized __BSS globals ONLY!
IrisState *gIris;
volatile uint32_t gIrisProbed;

// ---- Helpers ----
void logf(const char *fmt, ...) {
    IrisState *s = gIris;
    if (!s) return;
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = iris_vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    uint32_t len = ((uint32_t)n >= sizeof(tmp)) ? (uint32_t)(sizeof(tmp) - 1u) : (uint32_t)n;
    if (s->logLock) IOLockLock(s->logLock);
    if (s->logLen + len + 1u < kLogCap) {
        memcpy(s->logBuf + s->logLen, tmp, len);
        s->logLen += len;
        s->logBuf[s->logLen] = '\0';
    }
    if (s->logLock) IOLockUnlock(s->logLock);
}

void cleanInvalToPoc(const void *start, size_t length) {
    if (!start || !length) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

inline void ucSyncBeforeRead(const IrisState *s, const void *start, size_t length) {
    if (!s->ucUncached) {
        cleanInvalToPoc(start, length);
    } else {
        __asm__ volatile("dmb ld" ::: "memory");
    }
}

inline void ucSyncAfterWrite(const IrisState *s, const void *start, size_t length) {
    if (!s->ucUncached) {
        cleanInvalToPoc(start, length);
    } else {
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

bool mapWindow(Window &w, uint64_t phys, uint32_t size, IOOptionBits opts = kIOMapInhibitCache) {
    w.mem = IODeviceMemory::withRange(phys, size);
    if (!w.mem) return false;
    w.map = w.mem->map(opts);
    if (!w.map) {
        w.mem->release();
        w.mem = nullptr;
        return false;
    }
    w.va = reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress());
    w.size = size;
    return w.va != nullptr;
}

void unmapWindow(Window &w) {
    if (w.map) { w.map->release(); w.map = nullptr; }
    if (w.mem) { w.mem->release(); w.mem = nullptr; }
    w.va = nullptr;
    w.size = 0;
}

inline uint32_t rd32(const Window &w, uint32_t off) {
    if (!w.va || off + 4u > w.size) return 0u;
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(w.va + off);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

inline void wr32(const Window &w, uint32_t off, uint32_t val) {
    if (!w.va || off + 4u > w.size) return;
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool allocSingle4kPage(PtPage &out) {
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        4096u, 0x0000000fffffffffull);
    if (!d) return false;
    if (d->prepare() != kIOReturnSuccess) { d->release(); return false; }
    void *va = d->getBytesNoCopy();
    if (!va) { d->complete(); d->release(); return false; }
    bzero(va, 4096u);
    cleanInvalToPoc(va, 4096u);
    IOByteCount segLen = 0;
    uint64_t pa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!pa || segLen < 4096u) { d->complete(); d->release(); return false; }
    out.desc = d;
    out.va = reinterpret_cast<uint64_t *>(va);
    out.pa = pa;
    return true;
}

ScmResult scmCallSvc(uint32_t svc, uint32_t cmd, uint32_t arginfo,
                     uint64_t a, uint64_t b, uint64_t c, uint64_t d = 0) {
    ScmResult res = { -1, 0 };
    for (unsigned busy = 0; busy < 20u; ++busy) {
        uint64_t fn = qcom_scm_fn(svc, cmd);
        uint64_t sess = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = d;
            register uint64_t x6 __asm__("x6") = sess;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            res = { (int64_t)x0, x1 };
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000u) break;
            fn = QCOM_SCM_INTERRUPTED;
            sess = x6;
        }
        if (res.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    if (gIris) {
        gIris->pasRc0 = (int32_t)res.x0;
        gIris->pasRc1 = (uint32_t)res.x1;
    }
    return res;
}

ScmResult scmCall(uint32_t cmd, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c) {
    return scmCallSvc(QCOM_SCM_SVC_PIL, cmd, arginfo, a, b, c, 0);
}

bool scmOk(const ScmResult &r) { return r.x0 == 0 && r.x1 == 0; }

int fwMemReadCb(void *ctx, uint64_t off, void *to, size_t len) {
    const FwMemCtx *fc = reinterpret_cast<const FwMemCtx *>(ctx);
    if (!fc || !fc->buf || off + len > fc->len) return -1;
    memcpy(to, fc->buf + off, len);
    return 0;
}

// ---- Stage 1: Load vpu30_2v.mbn from /private/var/ngpu/firmware/vpu30_2v.mbn ----
bool loadFirmwareFile(uint8_t **outBuf, size_t *outLen) {
    static const char kFwPath[] = "/private/var/ngpu/firmware/vpu30_2v.mbn";
    constexpr size_t kMaxFw = 4u * 1024u * 1024u;
    constexpr size_t kChunk = 128u * 1024u;

    for (unsigned attempt = 0; attempt < 60u; ++attempt) {
        vfs_context_t ctx = vfs_context_current();
        vnode_t vp = NULLVP;
        int err = vnode_open(kFwPath, FREAD, 0, 0, &vp, ctx);
        if (err == 0 && vp) {
            uint8_t *buf = reinterpret_cast<uint8_t *>(IOMallocData(kMaxFw));
            if (!buf) {
                vnode_close(vp, FREAD, ctx);
                logf("[iris] S1 FAIL: IOMallocData(%zu) OOM\n", kMaxFw);
                return false;
            }
            size_t total = 0;
            int rerr = 0;
            while (total < kMaxFw) {
                size_t want = (kMaxFw - total < kChunk) ? (kMaxFw - total) : kChunk;
                int resid = 0;
                rerr = vn_rdwr(UIO_READ, vp, reinterpret_cast<char *>(buf + total), (int)want,
                               (off_t)total, UIO_SYSSPACE, 0,
                               vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
                if (rerr != 0) break;
                size_t got = want - (size_t)resid;
                total += got;
                if (got < want) break;
            }
            vnode_close(vp, FREAD, ctx);
            if (rerr != 0 || total < 1024u) {
                IOFreeData(buf, kMaxFw);
                logf("[iris] S1 FAIL: vn_rdwr err=%d total=%zu\n", rerr, total);
                return false;
            }
            *outBuf = buf;
            *outLen = total;
            logf("[iris] S1 OK: loaded %s (%zu B) on try %u\n", kFwPath, total, attempt);
            return true;
        }
        IOSleep(1000);
    }
    logf("[iris] S1 FAIL: %s not found after 60s\n", kFwPath);
    return false;
}

// ---- Stage 2: RPMh rails (mmcx.lvl + mxc.lvl) ----
void voteVideoRails(IrisState *s) {
    (void)peridot_qcom_bus_ensure();
    Window dbW = {};
    uint8_t *db = reinterpret_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db || !mapWindow(dbW, kCmdDbBase, kCmdDbSize)) {
        if (db) IOFreeData(db, kCmdDbSize);
        logf("[iris] S2 WARN: cmd-db map failed, continuing\n");
        return;
    }
    for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
        uint32_t v = rd32(dbW, i);
        memcpy(db + i, &v, 4u);
    }
    unmapWindow(dbW);

    s->hasMmcx = (qcom_cmd_db_find(db, kCmdDbSize, "mmcx.lvl", &s->mmcx) == QcomRpmhOk);
    s->hasMxc  = (qcom_cmd_db_find(db, kCmdDbSize, "mxc.lvl", &s->mxc) == QcomRpmhOk);
    IOFreeData(db, kCmdDbSize);

    uint32_t addrs[2] = { 0u, 0u };
    uint32_t vals[2]  = { 0u, 0u };
    unsigned cnt = 0;
    if (s->hasMmcx) {
        uint32_t idx = 0;
        if (qcom_rpmh_level_index(&s->mmcx, 0xffffffffu, &idx) == QcomRpmhOk) {
            addrs[cnt] = s->mmcx.address;
            vals[cnt]  = idx;
            cnt++;
            logf("[iris] S2: mmcx.lvl addr=0x%x lvls=%u vote=%u\n", s->mmcx.address, s->mmcx.level_count, idx);
        }
    } else {
        logf("[iris] S2: mmcx.lvl not in cmd-db\n");
    }
    if (s->hasMxc) {
        uint32_t idx = 0;
        if (qcom_rpmh_level_index(&s->mxc, 0xffffffffu, &idx) == QcomRpmhOk) {
            addrs[cnt] = s->mxc.address;
            vals[cnt]  = idx;
            cnt++;
            logf("[iris] S2: mxc.lvl addr=0x%x lvls=%u vote=%u\n", s->mxc.address, s->mxc.level_count, idx);
        }
    }
    if (cnt > 0u) {
        int rc = peridot_qcom_rpmh_send(addrs, vals, cnt);
        logf("[iris] S2: peridot_qcom_rpmh_send(%u) rc=%d\n", cnt, rc);
    }
}

// ---- Stage 3: GCC & VideoCC Clocks + PLL0 (Lucid Ole) + GDSCs ----
bool pollMask(const Window &w, uint32_t off, uint32_t mask, uint32_t expect, unsigned maxUs, uint32_t *outVal) {
    uint32_t v = 0;
    for (unsigned t = 0; t <= maxUs; t += 10u) {
        v = rd32(w, off);
        if ((v & mask) == expect) {
            if (outVal) *outVal = v;
            return true;
        }
        IODelay(10);
    }
    if (outVal) *outVal = v;
    return false;
}

bool configureRcg(const Window &w, uint32_t cmdOff, uint32_t cfgVal) {
    uint32_t oldCfg = rd32(w, cmdOff + 4u);
    uint32_t newCfg = (oldCfg & ~0x71fu) | (cfgVal & 0x71fu);
    wr32(w, cmdOff + 4u, newCfg);
    uint32_t cmd = rd32(w, cmdOff);
    wr32(w, cmdOff, cmd | 1u);
    uint32_t endVal = 0;
    bool ok = pollMask(w, cmdOff, 1u, 0u, 5000u, &endVal);
    if (!ok) {
        logf("[iris] S3 WARN: RCG 0x%x update timeout cmd=0x%08x cfg=0x%08x->0x%08x\n", cmdOff, endVal, oldCfg, newCfg);
    }
    return ok;
}

bool enableGdsc(const Window &w, uint32_t gdscrOff, const char *name) {
    uint32_t before = rd32(w, gdscrOff);
    uint32_t cfgBefore = rd32(w, gdscrOff + 4u);
    // Clear SW_COLLAPSE (bit 0) and HW_CONTROL (bit 1) so SW brings domain up cleanly first
    uint32_t target = before & ~0x3u;
    wr32(w, gdscrOff, target);

    bool ok = false;
    uint32_t g = 0, cfg = 0;
    for (unsigned t = 0; t < 20000u; t += 20u) {
        g = rd32(w, gdscrOff);
        cfg = rd32(w, gdscrOff + 4u);
        if ((g & (1u << 31)) || (cfg & (1u << 31))) {
            ok = true;
            break;
        }
        IODelay(20);
    }
    logf("[iris] S3 GDSC %s(0x%x): pre=%08x/%08x post=%08x/%08x %s\n",
         name, gdscrOff, before, cfgBefore, g, cfg, ok ? "ON" : "TIMEOUT");
    return ok;
}

bool enableBranchClk(const Window &w, uint32_t cbcrOff, const char *name, bool waitOff) {
    uint32_t pre = rd32(w, cbcrOff);
    wr32(w, cbcrOff, pre | 1u);
    uint32_t post = rd32(w, cbcrOff);
    bool ok = true;
    if (waitOff) {
        ok = pollMask(w, cbcrOff, 1u << 31, 0u, 5000u, &post);
    } else {
        IODelay(50);
        post = rd32(w, cbcrOff);
    }
    logf("[iris] S3 CLK %s(0x%x): pre=%08x post=%08x %s\n",
         name, cbcrOff, pre, post, ok ? "OK" : "HALT");
    return ok;
}

bool enableGccAndProbeVideocc(IrisState *s) {
    if (!mapWindow(s->gccW, kGccBase, kGccSize) ||
        !mapWindow(s->vccW, kVideoCcBase, kVideoCcSize)) {
        logf("[iris] S3a FAIL: map GCC/VideoCC failed\n");
        return false;
    }

    // Dump all GCC 0x32000..0x3203c BEFORE writing anything
    logf("[iris] S3a GCC dump 0x32000..0x3201c: %08x %08x %08x %08x %08x %08x %08x %08x\n",
         rd32(s->gccW, 0x32000u), rd32(s->gccW, 0x32004u), rd32(s->gccW, 0x32008u), rd32(s->gccW, 0x3200cu),
         rd32(s->gccW, 0x32010u), rd32(s->gccW, 0x32014u), rd32(s->gccW, 0x32018u), rd32(s->gccW, 0x3201cu));
    logf("[iris] S3a GCC dump 0x32020..0x3203c: %08x %08x %08x %08x %08x %08x %08x %08x\n",
         rd32(s->gccW, 0x32020u), rd32(s->gccW, 0x32024u), rd32(s->gccW, 0x32028u), rd32(s->gccW, 0x3202cu),
         rd32(s->gccW, 0x32030u), rd32(s->gccW, 0x32034u), rd32(s->gccW, 0x32038u), rd32(s->gccW, 0x3203cu));

    uint32_t bcr = rd32(s->gccW, kGccVideoBcr);
    if (bcr & 1u) {
        wr32(s->gccW, kGccVideoBcr, bcr & ~1u);
        IODelay(50);
    }

    // Enable GCC_VIDEO_AHB_CLK (0x32004) + QMI AHB + AXI0; only enable XO CBCR if its value looks like a halted CBCR (0x80000000)
    bool ahbOk = enableBranchClk(s->gccW, kGccVideoAhb, "gcc_video_ahb", true);
    uint32_t xoPre = rd32(s->gccW, kGccVideoXo);
    if ((xoPre & 0x80000001u) == 0x80000000u) {
        enableBranchClk(s->gccW, kGccVideoXo, "gcc_video_xo_32030", true);
    } else {
        uint32_t xo28 = rd32(s->gccW, 0x32028u);
        uint32_t xo2c = rd32(s->gccW, 0x3202cu);
        logf("[iris] S3a NOTE: 0x32030=%08x (not 0x80000000), 0x32028=%08x 0x3202c=%08x\n", xoPre, xo28, xo2c);
        if ((xo28 & 0x80000001u) == 0x80000000u) enableBranchClk(s->gccW, 0x32028u, "gcc_video_xo_32028", true);
        if ((xo2c & 0x80000001u) == 0x80000000u) enableBranchClk(s->gccW, 0x3202cu, "gcc_video_xo_3202c", true);
    }
    enableBranchClk(s->gccW, kGccQmipVcodec, "gcc_qmip_vcodec", false);
    enableBranchClk(s->gccW, kGccQmipVCpu,   "gcc_qmip_vcpu",   false);
    enableBranchClk(s->gccW, kGccVideoAxi0,  "gcc_video_axi0",  false);

    // Read-only probe of videocc@0xaaf0000 to verify bus is alive before writing!
    logf("[iris] S3a VCC RO probe: pll0=%08x/%08x/%08x mvs0rcg=%08x/%08x g0c=%08x/%08x g0=%08x/%08x\n",
         rd32(s->vccW, kVccPll0Mode), rd32(s->vccW, kVccPll0Status), rd32(s->vccW, kVccPll0LVal),
         rd32(s->vccW, kVccMvs0Rcgr), rd32(s->vccW, kVccMvs0Rcgr + 4u),
         rd32(s->vccW, kVccMvs0cGdscr), rd32(s->vccW, kVccMvs0cGdscr + 4u),
         rd32(s->vccW, kVccMvs0Gdscr), rd32(s->vccW, kVccMvs0Gdscr + 4u));
    logf("[iris] S3a VCC CBCRs RO: ahb80f4=%08x xo8124=%08x slp8140=%08x mvs0c8064=%08x mvs0_80b8=%08x\n",
         rd32(s->vccW, kVccAhbClk), rd32(s->vccW, kVccXoClk), rd32(s->vccW, kVccSleepClk),
         rd32(s->vccW, kVccMvs0cClk), rd32(s->vccW, kVccMvs0Clk));
    return ahbOk;
}

bool enableVideoCcClocksAndGdsc(IrisState *s) {
    // 2. VideoCC PLL0 (Lucid Ole @ 0x0000 -> 604.8 MHz from 19.2 MHz XO)
    uint32_t pllMode = rd32(s->vccW, kVccPll0Mode);
    logf("[iris] S3b PLL0 pre: mode=%08x op=%08x st=%08x lval=%08x\n",
         pllMode, rd32(s->vccW, kVccPll0Opmode), rd32(s->vccW, kVccPll0Status), rd32(s->vccW, kVccPll0LVal));
    if ((pllMode & ((1u << 31) | 1u)) != ((1u << 31) | 1u)) {
        wr32(s->vccW, kVccPll0LVal,     (0x44u << 24) | (0x44u << 16) | 0x1fu);
        wr32(s->vccW, kVccPll0Alpha,    0x00008000u);
        wr32(s->vccW, kVccPll0CfgCtl,   0x20485699u);
        wr32(s->vccW, kVccPll0CfgCtlU,  0x00182261u);
        wr32(s->vccW, kVccPll0CfgCtlU1, 0x82aa299cu);
        wr32(s->vccW, kVccPll0UserCtl,  0x00000000u);
        wr32(s->vccW, kVccPll0UserCtlU, 0x00000005u);
        wr32(s->vccW, kVccPll0TestCtl,  0x00000000u);
        wr32(s->vccW, kVccPll0TestCtlU, 0x00000003u);
        wr32(s->vccW, kVccPll0TestCtl1, 0x00009000u);
        wr32(s->vccW, kVccPll0TestCtl2, 0x00000034u);

        wr32(s->vccW, kVccPll0Mode, pllMode & ~1u);
        wr32(s->vccW, kVccPll0Opmode, 0u);
        wr32(s->vccW, kVccPll0Mode, (pllMode & ~1u) | (1u << 2));
        IODelay(20);

        wr32(s->vccW, kVccPll0Opmode, 1u);
        uint32_t mPost = 0;
        bool locked = pollMask(s->vccW, kVccPll0Mode, 1u << 31, 1u << 31, 10000u, &mPost);
        uint32_t uctl = rd32(s->vccW, kVccPll0UserCtl);
        wr32(s->vccW, kVccPll0UserCtl, uctl | 1u);
        wr32(s->vccW, kVccPll0Mode, rd32(s->vccW, kVccPll0Mode) | 1u);
        logf("[iris] S3b PLL0 %s: mode=%08x op=%08x st=%08x uctl=%08x\n",
             locked ? "LOCKED" : "TIMEOUT",
             rd32(s->vccW, kVccPll0Mode), rd32(s->vccW, kVccPll0Opmode),
             rd32(s->vccW, kVccPll0Status), rd32(s->vccW, kVccPll0UserCtl));
        if (!locked) return false;
    }

    // 3. Configure VideoCC RCGs & enable critical VideoCC CBCRs (matches stock video_cc_volcano_probe!)
    configureRcg(s->vccW, kVccAhbRcgr,   0x00000001u);
    configureRcg(s->vccW, kVccXoRcgr,    0x00000001u);
    configureRcg(s->vccW, kVccSleepRcgr, 0x00000001u);
    configureRcg(s->vccW, kVccMvs0Rcgr,  (1u << 8) | 1u);
    enableBranchClk(s->vccW, kVccAhbClk,   "vcc_ahb_clk",   true);
    enableBranchClk(s->vccW, kVccSleepClk, "vcc_sleep_clk", false);
    enableBranchClk(s->vccW, kVccXoClk,    "vcc_xo_clk",    true);
    logf("[iris] S3b RCG/DIV: mvs0=%08x/%08x ahb=%08x div0c=%08x div0=%08x\n",
         rd32(s->vccW, kVccMvs0Rcgr), rd32(s->vccW, kVccMvs0Rcgr + 4u),
         rd32(s->vccW, kVccAhbRcgr), rd32(s->vccW, kVccMvs0cDiv2), rd32(s->vccW, kVccMvs0Div));

    // 4. Power on MVS0C (iris-ctl) and MVS0 (vcodec) GDSCs
    bool g0c = enableGdsc(s->vccW, kVccMvs0cGdscr, "mvs0c_iris_ctl");
    bool g0  = enableGdsc(s->vccW, kVccMvs0Gdscr,  "mvs0_vcodec");

    // 5. Enable MVS0C & MVS0 branch clocks (+ shift clocks)
    bool c0c = enableBranchClk(s->vccW, kVccMvs0cClk,   "mvs0c_clk", true);
    bool c0  = enableBranchClk(s->vccW, kVccMvs0Clk,    "mvs0_clk",  true);
    enableBranchClk(s->vccW, kVccMvs0cShift, "mvs0c_shift", false);
    enableBranchClk(s->vccW, kVccMvs0Shift,  "mvs0_shift",  false);

    return g0c && g0 && c0c && c0;
}

// ---- Stage 4: Apps SMMU Stage-1 3-level CBs for SID 0x1940 & SID 0x1947 ----
void smmuTlbInvalidateCb(const Window &smmuW, uint32_t cbOff, uint32_t bank) {
    wr32(smmuW, cbOff + 0x610u, bank & 0xffffu); // TLBIASID
    wr32(smmuW, cbOff + 0x7f0u, 0xffffffffu);    // TLBSYNC
    for (int i = 0; i < 1000 && (rd32(smmuW, cbOff + 0x7f4u) & 1u); ++i) {
        IODelay(1);
    }
}

void checkIrisSmmuFault(IrisState *s, const char *where) {
    if (!s->smmuW.va) return;
    if (s->nsCbOff) {
        uint32_t fsr = rd32(s->smmuW, s->nsCbOff + 0x58u);
        uint32_t err = fsr & 0x1ffu;
        if (err) {
            uint64_t far = (uint64_t)rd32(s->smmuW, s->nsCbOff + 0x60u) |
                           ((uint64_t)rd32(s->smmuW, s->nsCbOff + 0x64u) << 32);
            uint32_t fsynr0 = rd32(s->smmuW, s->nsCbOff + 0x68u);
            s->smmuLastFsr = fsr;
            wr32(s->smmuW, s->nsCbOff + 0x58u, err);
            logf("[iris] SMMU FAULT(%s) NS: fsr=%08x far=0x%llx fsynr0=%08x\n",
                 where, fsr, (unsigned long long)far, fsynr0);
        }
    }
    if (s->pxlCbOff) {
        uint32_t fsr = rd32(s->smmuW, s->pxlCbOff + 0x58u);
        uint32_t err = fsr & 0x1ffu;
        if (err) {
            uint64_t far = (uint64_t)rd32(s->smmuW, s->pxlCbOff + 0x60u) |
                           ((uint64_t)rd32(s->smmuW, s->pxlCbOff + 0x64u) << 32);
            uint32_t fsynr0 = rd32(s->smmuW, s->pxlCbOff + 0x68u);
            s->smmuPxlLastFsr = fsr;
            wr32(s->smmuW, s->pxlCbOff + 0x58u, err);
            logf("[iris] SMMU FAULT(%s) PXL: fsr=%08x far=0x%llx fsynr0=%08x\n",
                 where, fsr, (unsigned long long)far, fsynr0);
        }
    }
}

static inline uint32_t alignUp32(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

bool smmuMapDescriptor(IrisState *s, bool isPixel, uint32_t iova, IOMemoryDescriptor *desc, uint32_t sizeBytes) {
    if (!s || !desc || sizeBytes == 0u || (iova & 0xfffu) != 0u) return false;
    uint32_t alignedSize = alignUp32(sizeBytes, 4096u);
    uint32_t pages = alignedSize / 4096u;
    PtPage &l2 = isPixel ? s->pxlL2Lo : s->nsL2Lo;
    PtPage *l3Arr = isPixel ? s->pxlL3Dyn : s->nsL3Dyn;
    if (!l2.va) return false;

    uint32_t lastL2 = 0xffffffffu;
    for (uint32_t pg = 0; pg < pages; ++pg) {
        uint32_t vaCur = iova + pg * 4096u;
        if (vaCur >= 0x40000000u) return false;
        uint32_t l2Idx = (vaCur >> 21) & 0x1ffu;
        uint32_t l3Idx = (vaCur >> 12) & 0x1ffu;
        if (!l3Arr[l2Idx].va) {
            if (!allocSingle4kPage(l3Arr[l2Idx])) return false;
            l2.va[l2Idx] = (l3Arr[l2Idx].pa & kPtAddrMask) | kPtTableDesc;
            cleanInvalToPoc(&l2.va[l2Idx], 8u);
        }
        IOByteCount segLen = 0;
        uint64_t pa = desc->getPhysicalSegment((IOByteCount)pg * 4096u, &segLen, kIOMemoryMapperNone);
        if (!pa || segLen < 4096u) return false;
        l3Arr[l2Idx].va[l3Idx] = (pa & kPtAddrMask) | kPtPageAttrs;
        if (l2Idx != lastL2) {
            if (lastL2 != 0xffffffffu) cleanInvalToPoc(l3Arr[lastL2].va, 4096u);
            lastL2 = l2Idx;
        }
    }
    if (lastL2 != 0xffffffffu) cleanInvalToPoc(l3Arr[lastL2].va, 4096u);
    smmuTlbInvalidateCb(s->smmuW, isPixel ? s->pxlCbOff : s->nsCbOff,
                        isPixel ? s->smmuPxlBank : s->smmuNsBank);
    return true;
}

void smmuUnmapRange(IrisState *s, bool isPixel, uint32_t iova, uint32_t sizeBytes) {
    if (!s || !s->smmuW.va || sizeBytes == 0u || (iova & 0xfffu) != 0u) return;
    uint32_t pages = alignUp32(sizeBytes, 4096u) / 4096u;
    PtPage *l3Arr = isPixel ? s->pxlL3Dyn : s->nsL3Dyn;
    uint32_t lastL2 = 0xffffffffu;
    for (uint32_t pg = 0; pg < pages; ++pg) {
        uint32_t vaCur = iova + pg * 4096u;
        if (vaCur >= 0x40000000u) break;
        uint32_t l2Idx = (vaCur >> 21) & 0x1ffu;
        uint32_t l3Idx = (vaCur >> 12) & 0x1ffu;
        if (l3Arr[l2Idx].va) {
            l3Arr[l2Idx].va[l3Idx] = 0ull;
            if (l2Idx != lastL2) {
                if (lastL2 != 0xffffffffu) cleanInvalToPoc(l3Arr[lastL2].va, 4096u);
                lastL2 = l2Idx;
            }
        }
    }
    if (lastL2 != 0xffffffffu) cleanInvalToPoc(l3Arr[lastL2].va, 4096u);
    smmuTlbInvalidateCb(s->smmuW, isPixel ? s->pxlCbOff : s->nsCbOff,
                        isPixel ? s->smmuPxlBank : s->smmuNsBank);
}

bool allocDmaBufAt(IrisState *s, IrisDmaBuf &buf, uint32_t sizeBytes, bool isPixel,
                   uint32_t &cursor, uint32_t limit, uint8_t fillByte = 0u) {
    bzero(&buf, sizeof(buf));
    uint32_t alignedSize = alignUp32(sizeBytes, 4096u);
    if (cursor + alignedSize > limit) {
        logf("[iris] allocDmaBufAt OOM IOVA: pxl=%u cur=0x%x sz=0x%x lim=0x%x\n",
             isPixel ? 1u : 0u, cursor, alignedSize, limit);
        return false;
    }
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut, alignedSize, 0x0000000fffffffffull);
    if (!d || d->prepare() != kIOReturnSuccess) {
        if (d) d->release();
        logf("[iris] allocDmaBufAt OOM mem: sz=%u\n", alignedSize);
        return false;
    }
    uint8_t *va = reinterpret_cast<uint8_t *>(d->getBytesNoCopy());
    if (!va) {
        d->complete();
        d->release();
        return false;
    }
    memset(va, fillByte, alignedSize);
    cleanInvalToPoc(va, alignedSize);

    uint32_t iova = cursor;
    if (!smmuMapDescriptor(s, isPixel, iova, d, alignedSize)) {
        d->complete();
        d->release();
        logf("[iris] allocDmaBufAt SMMU map FAIL: pxl=%u iova=0x%x sz=%u\n", isPixel ? 1u : 0u, iova, alignedSize);
        return false;
    }
    cursor += alignedSize + 4096u; // 4K guard page between buffers
    buf.desc = d;
    buf.va = va;
    buf.iova = iova;
    buf.size = alignedSize;
    buf.isPixel = isPixel;
    return true;
}

bool allocDmaBuf(IrisState *s, IrisDmaBuf &buf, uint32_t sizeBytes, bool isPixel, uint8_t fillByte = 0u) {
    uint32_t &cursor = isPixel ? s->pxlNextIova : s->nsNextIova;
    uint32_t limit = isPixel ? kPxlDynIovaLimit : kNsDynIovaLimit;
    if (cursor == 0u) cursor = isPixel ? kPxlDynIovaBase : kNsDynIovaBase;
    return allocDmaBufAt(s, buf, sizeBytes, isPixel, cursor, limit, fillByte);
}

void freeDmaBuf(IrisState *s, IrisDmaBuf &buf) {
    if (buf.iova && buf.size) {
        smmuUnmapRange(s, buf.isPixel, buf.iova, buf.size);
    }
    if (buf.desc) {
        buf.desc->complete();
        buf.desc->release();
    }
    bzero(&buf, sizeof(buf));
}

bool programStage1Cb(const Window &smmuW, uint32_t cbOff, uint32_t bank, uint32_t oas,
                     uint64_t l1Pa, uint32_t slot, uint16_t sid) {
    wr32(smmuW, cbOff + 0x00u, 0u);                  // SCTLR = 0
    wr32(smmuW, 0x1800u + 4u * bank, 1u);            // CBA2R: VA64=1
    wr32(smmuW, 0x1000u + 4u * bank, 0x0001f300u);   // CBAR: S1_TRANS_S2_BYPASS | MEMATTR=0xf | BPSHCFG=3
    wr32(smmuW, cbOff + 0x04u, kVidcActlr);          // ACTLR = 0x103 (stock cliffs DTS)
    wr32(smmuW, cbOff + 0x10u, oas | (1u << 4) | (7u << 15)); // TCR2: PASIZE=oas, AS=1, SEP=7
    wr32(smmuW, cbOff + 0x30u, (2u << 30) | 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23)); // TCR: T0SZ=28 (36b), 4K
    uint64_t ttbr0 = ((uint64_t)(bank & 0xffffu) << 48) | (l1Pa & kPtAddrMask);
    wr32(smmuW, cbOff + 0x20u, (uint32_t)ttbr0);
    wr32(smmuW, cbOff + 0x24u, (uint32_t)(ttbr0 >> 32));
    wr32(smmuW, cbOff + 0x28u, 0u);
    wr32(smmuW, cbOff + 0x2cu, 0u);
    wr32(smmuW, cbOff + 0x38u, 0x000000ffu);         // MAIR0: Attr0=Normal WBWA, Attr1=Device-nGnRnE
    wr32(smmuW, cbOff + 0x3cu, 0u);
    wr32(smmuW, cbOff + 0x58u, 0xffffffffu);         // Clear FSR
    smmuTlbInvalidateCb(smmuW, cbOff, bank);
    wr32(smmuW, cbOff + 0x00u, 0x1107u);             // SCTLR: ASIDPNE | HUPCF | AFE | TRE | M

    wr32(smmuW, 0x0c00u + 4u * slot, bank);
    wr32(smmuW, 0x0800u + 4u * slot, 0x80000000u | sid);

    uint32_t rSmr = rd32(smmuW, 0x0800u + 4u * slot);
    uint32_t rS2c = rd32(smmuW, 0x0c00u + 4u * slot);
    uint32_t rCtl = rd32(smmuW, cbOff + 0x00u);
    return (rSmr == (0x80000000u | sid)) && (rS2c == bank) && ((rCtl & 1u) == 1u);
}

struct IrisAppsSmmuGuard {
    IrisAppsSmmuGuard() { peridot_qcom_apps_smmu_lock(); }
    ~IrisAppsSmmuGuard() { peridot_qcom_apps_smmu_unlock(); }
};

bool setupIrisSmmuAndQueues(IrisState *s) {
    // 1. Allocate page-table pages for SID 0x1940 (NS) and SID 0x1947 (Pixel)
    if (!allocSingle4kPage(s->nsL1)   || !allocSingle4kPage(s->nsL2Lo) ||
        !allocSingle4kPage(s->nsL3Q0) || !allocSingle4kPage(s->nsL3Q1) ||
        !allocSingle4kPage(s->nsL2Hi) || !allocSingle4kPage(s->nsL3Dev) ||
        !allocSingle4kPage(s->pxlL1)  || !allocSingle4kPage(s->pxlL2Lo)) {
        logf("[iris] S4 FAIL: alloc SMMU page tables\n");
        return false;
    }
    s->nsNextIova = kNsDynIovaBase;
    s->pxlNextIova = kPxlDynIovaBase;

    // 2. Allocate 3 MiB UC_REGION (non-contiguous physically, contiguous in CPU VA and VPU IOVA)
    s->ucDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut,
        kUcRegionSize, 0x0000000fffffffffull);
    if (!s->ucDesc || s->ucDesc->prepare() != kIOReturnSuccess) {
        logf("[iris] S4 FAIL: alloc 3MiB UC_REGION\n");
        return false;
    }
    void *wbVa = s->ucDesc->getBytesNoCopy();
    if (!wbVa) {
        logf("[iris] S4 FAIL: ucVa null\n");
        return false;
    }
    // Zero & completely flush/invalidate WB alias before switching to Non-Cacheable (WC) mapping!
    // Prevents ARM64 64-byte cache-line clobbering between host write_idx/read_idx and FW read_idx/write_idx!
    bzero(wbVa, kUcRegionSize);
    cleanInvalToPoc(wbVa, kUcRegionSize);
    s->ucMap = s->ucDesc->map(kIOMapAnywhere | kIOMapWriteCombineCache);
    if (s->ucMap) {
        s->ucVa = reinterpret_cast<uint8_t *>(s->ucMap->getVirtualAddress());
        s->ucUncached = true;
    } else {
        s->ucVa = reinterpret_cast<uint8_t *>(wbVa);
        s->ucUncached = false;
    }
    logf("[iris] S4: UC_REGION mapped %s va=0x%llx\n",
         s->ucUncached ? "WC(NC)" : "WB(fallback)",
         (unsigned long long)(uintptr_t)s->ucVa);

    // Populate L3_Q0 (512 pages: 0x25800000..0x259fffff) and L3_Q1 (256 pages: 0x25a00000..0x25afffff)
    const uint32_t totalPages = kUcRegionSize / 4096u; // 768
    for (uint32_t pg = 0; pg < totalPages; ++pg) {
        IOByteCount segLen = 0;
        uint64_t pa = s->ucDesc->getPhysicalSegment((IOByteCount)pg * 4096u, &segLen, kIOMemoryMapperNone);
        if (!pa || segLen < 4096u) {
            logf("[iris] S4 FAIL: getPhysicalSegment pg=%u pa=0x%llx len=%llu\n",
                 pg, (unsigned long long)pa, (unsigned long long)segLen);
            return false;
        }
        uint64_t pte = (pa & kPtAddrMask) | kPtPageAttrs;
        if (pg < 512u) {
            s->nsL3Q0.va[pg] = pte;
        } else {
            s->nsL3Q1.va[pg - 512u] = pte;
        }
    }

    // Populate L3_Dev (cliffs_device_region_table: 3 x 4K MMIO pages @ 0xffade000..0xffae0fff)
    s->nsL3Dev.va[0xdeu] = (kDevRegionPa0 & kPtAddrMask) | kPtDeviceAttrs;
    s->nsL3Dev.va[0xdfu] = (kDevRegionPa1 & kPtAddrMask) | kPtDeviceAttrs;
    s->nsL3Dev.va[0xe0u] = (kDevRegionPa2 & kPtAddrMask) | kPtDeviceAttrs;

    // Wire L2 and L1
    s->nsL2Lo.va[0x12cu] = (s->nsL3Q0.pa & kPtAddrMask) | kPtTableDesc;
    s->nsL2Lo.va[0x12du] = (s->nsL3Q1.pa & kPtAddrMask) | kPtTableDesc;
    s->nsL2Hi.va[0x1fdu] = (s->nsL3Dev.pa & kPtAddrMask) | kPtTableDesc;
    s->nsL1.va[0]        = (s->nsL2Lo.pa & kPtAddrMask) | kPtTableDesc;
    s->nsL1.va[3]        = (s->nsL2Hi.pa & kPtAddrMask) | kPtTableDesc;
    s->pxlL1.va[0]       = (s->pxlL2Lo.pa & kPtAddrMask) | kPtTableDesc;

    cleanInvalToPoc(s->nsL3Q0.va,  4096u);
    cleanInvalToPoc(s->nsL3Q1.va,  4096u);
    cleanInvalToPoc(s->nsL3Dev.va, 4096u);
    cleanInvalToPoc(s->nsL2Lo.va,  4096u);
    cleanInvalToPoc(s->nsL2Hi.va,  4096u);
    cleanInvalToPoc(s->nsL1.va,    4096u);
    cleanInvalToPoc(s->pxlL2Lo.va, 4096u);
    cleanInvalToPoc(s->pxlL1.va,   4096u);

    // 3. Initialize HFI2 Queue Table Header + 3 queues + SFR
    IrisHfiQueueTableHeader *qtbl = reinterpret_cast<IrisHfiQueueTableHeader *>(s->ucVa);
    qtbl->version      = 0u;
    qtbl->size         = sizeof(IrisHfiQueueTableHeader);
    qtbl->qhdr0_offset = sizeof(IrisHfiQueueTableHeader) - (kHfiNumQueues * sizeof(IrisHfiQueueHeader));
    qtbl->qhdr_size    = sizeof(IrisHfiQueueHeader);
    qtbl->num_q        = kHfiNumQueues;
    qtbl->num_active_q = kHfiNumQueues;
    qtbl->device_addr  = (uint64_t)kUcRegionIova;
    memcpy(qtbl->name, "iris-hfi-queues", 16u);

    for (uint32_t qid = 0; qid < kHfiNumQueues; ++qid) {
        IrisHfiQueueHeader *qh = &qtbl->q_hdr[qid];
        uint32_t qOff = (uint32_t)sizeof(IrisHfiQueueTableHeader) + qid * kHfiQueueBytes;
        qh->status        = 1u;
        qh->start_addr    = kUcRegionIova + qOff;
        qh->queue_type    = (uint16_t)qid;
        qh->header_type   = kIfaceqDfltQhdr;
        qh->q_size        = kHfiQueueBytes / sizeof(uint32_t);
        qh->pkt_size      = 0u; // variable packet size
        qh->pkt_drop_cnt  = 0u;
        qh->rx_wm         = 1u;
        qh->tx_wm         = 1u;
        qh->rx_req        = (qid == 2u) ? 0u : 1u; // DBGQ does not request IRQ
        qh->tx_req        = 0u;
        qh->rx_irq_status = 0u;
        qh->tx_irq_status = 0u;
        qh->read_idx      = 0u;
        qh->write_idx     = 0u;
    }

    // Write SFR size into first word of SFR buffer
    *reinterpret_cast<uint32_t *>(s->ucVa + kSfrOffset) = kSfrSize;

    // Populate MMAP_BUF (matches stock msm_video.ko venus_hfi_queue_init + cliffs_device_region_table)
    uint32_t *mmapW = reinterpret_cast<uint32_t *>(s->ucVa + kMmapOffset);
    mmapW[0x00u / 4u] = 1u;             // version = 1
    mmapW[0x2cu / 4u] = 0xffae0000u;    // dev[0] (id=1, PA 0x0aae0000)
    mmapW[0x30u / 4u] = 0x00001000u;
    mmapW[0x4cu / 4u] = 0xffadf000u;    // dev[1] (id=2, PA 0x00508000)
    mmapW[0x50u / 4u] = 0x00001000u;
    mmapW[0x54u / 4u] = 0xffade000u;    // dev[2] (id=3, PA 0x17421000)
    mmapW[0x58u / 4u] = 0x00001000u;

    ucSyncAfterWrite(s, s->ucVa, kUcRegionSize);

    // 4. Map Apps SMMU & pick 2 free high Context Banks + 2 SMR slots
    if (!mapWindow(s->smmuW, kAppsSmmuBase, kAppsSmmuSize)) {
        logf("[iris] S4 FAIL: map Apps SMMU\n");
        return false;
    }
    // Serialize context-bank / SMR allocation with PeridotIpa (shared Apps SMMU).
    IrisAppsSmmuGuard smmuGuard;
    uint32_t idr0 = rd32(s->smmuW, 0x20u);
    uint32_t idr1 = rd32(s->smmuW, 0x24u);
    uint32_t idr2 = rd32(s->smmuW, 0x28u);
    unsigned smrCnt = idr0 & 0xffu;
    if (smrCnt > 128u) smrCnt = 128u;
    unsigned banks = idr1 & 0xffu;
    unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t oas = (idr2 >> 4) & 0x7u;

    uint64_t usedLo = 0, usedHi = 0;
    for (unsigned i = 0; i < smrCnt; ++i) {
        uint32_t smr = rd32(s->smmuW, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        unsigned b = rd32(s->smmuW, 0xc00u + 4u * i) & 0xffu;
        if (b < 64u) usedLo |= (1ull << b);
        else if (b < 128u) usedHi |= (1ull << (b - 64u));
    }

    // Reserve the last Context Bank (banks - 1) for qcom/SmmuBypass.h shared bypass streams (UFS/Touch/etc.)
    int chosenBanks[2] = { -1, -1 };
    for (int k = 0; k < 2; ++k) {
        for (int b = (int)banks - 2; b >= 4; --b) {
            if (k == 1 && b == chosenBanks[0]) continue;
            bool used = (b < 64) ? ((usedLo >> b) & 1ull) : ((usedHi >> (b - 64)) & 1ull);
            if (used) continue;
            uint32_t cb = (pages + (unsigned)b) * 4096u;
            if (cb + 0x1000u > kAppsSmmuSize) continue;
            if (!(rd32(s->smmuW, cb) & 1u)) {
                chosenBanks[k] = b;
                break;
            }
        }
    }
    if (chosenBanks[0] < 0 || chosenBanks[1] < 0) {
        logf("[iris] S4 FAIL: no free SMMU banks (%d,%d)\n", chosenBanks[0], chosenBanks[1]);
        return false;
    }

    const uint16_t sids[2] = { kSidNonSecure, kSidPixel };
    unsigned slots[2] = { 0xffffffffu, 0xffffffffu };
    for (int k = 0; k < 2; ++k) {
        for (unsigned i = 0; i < smrCnt; ++i) {
            uint32_t smr = rd32(s->smmuW, 0x800u + 4u * i);
            if ((smr & 0x80000000u) && ((smr & 0x7fffu) == sids[k])) {
                slots[k] = i;
                break;
            }
        }
        if (slots[k] == 0xffffffffu) {
            for (int i = (int)smrCnt - 1; i >= 0; --i) {
                if (k == 1 && (unsigned)i == slots[0]) continue;
                if (!(rd32(s->smmuW, 0x800u + 4u * (unsigned)i) & 0x80000000u)) {
                    slots[k] = (unsigned)i;
                    break;
                }
            }
        }
        if (slots[k] == 0xffffffffu) {
            logf("[iris] S4 FAIL: no free SMR slot for SID 0x%x\n", sids[k]);
            return false;
        }
    }

    s->smmuNsBank  = (uint32_t)chosenBanks[0];
    s->smmuPxlBank = (uint32_t)chosenBanks[1];
    s->smmuNsSlot  = slots[0];
    s->smmuPxlSlot = slots[1];
    s->nsCbOff     = (pages + s->smmuNsBank) * 4096u;
    s->pxlCbOff    = (pages + s->smmuPxlBank) * 4096u;

    bool ok0 = programStage1Cb(s->smmuW, s->nsCbOff,  s->smmuNsBank,  oas, s->nsL1.pa,  s->smmuNsSlot,  kSidNonSecure);
    bool ok1 = programStage1Cb(s->smmuW, s->pxlCbOff, s->smmuPxlBank, oas, s->pxlL1.pa, s->smmuPxlSlot, kSidPixel);
    logf("[iris] S4 SMMU %s: NS(sid=0x%x b=%u s=%u ok=%u) PXL(sid=0x%x b=%u s=%u ok=%u) uc=0x%x\n",
         (ok0 && ok1) ? "OK" : "FAIL",
         kSidNonSecure, s->smmuNsBank, s->smmuNsSlot, ok0 ? 1u : 0u,
         kSidPixel, s->smmuPxlBank, s->smmuPxlSlot, ok1 ? 1u : 0u, kUcRegionIova);
    return ok0 && ok1;
}

// ---- Stage 5: TrustZone SCM PAS (PAS_ID = 9 @ video_region 0x9899c000) ----
bool loadAndAuthFirmware(IrisState *s, const uint8_t *fwBuf, size_t fwLen) {
    FwMemCtx fctx = { fwBuf, fwLen };
    QcomMdtImage mdt;
    bzero(&mdt, sizeof(mdt));
    int prc = qcom_mdt_parse(&mdt, fwLen, fwMemReadCb, &fctx);
    if (prc != QcomMdtOk) {
        logf("[iris] S5 FAIL: qcom_mdt_parse rc=%d\n", prc);
        return false;
    }
    uint64_t span = qcom_mdt_span(&mdt);
    logf("[iris] S5 MDT: elf64=%u segs=%u hash=%d reloc=%u min=0x%llx max=0x%llx span=0x%llx\n",
         mdt.elf64, mdt.count, mdt.hash, mdt.relocatable,
         (unsigned long long)mdt.min_address, (unsigned long long)mdt.max_address, (unsigned long long)span);
    if (span == 0 || span > kVideoRegionSize) {
        logf("[iris] S5 FAIL: MDT span 0x%llx > video_region 0x%x\n", (unsigned long long)span, kVideoRegionSize);
        return false;
    }

    // 1. Metadata buffer -> QCOM_SCM_PAS_INIT_IMAGE(9, metaPa)
    const uint64_t metaBytes = qcom_mdt_metadata_size(&mdt);
    IOBufferMemoryDescriptor *metaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        metaBytes, 0xfffffffffffff000ull);
    if (!metaDesc || metaDesc->prepare() != kIOReturnSuccess) {
        if (metaDesc) metaDesc->release();
        logf("[iris] S5 FAIL: alloc metadata (%llu B)\n", (unsigned long long)metaBytes);
        return false;
    }
    uint8_t *metaVa = reinterpret_cast<uint8_t *>(metaDesc->getBytesNoCopy());
    if (qcom_mdt_metadata(&mdt, fwMemReadCb, &fctx, metaVa, metaBytes) != QcomMdtOk) {
        metaDesc->complete();
        metaDesc->release();
        logf("[iris] S5 FAIL: qcom_mdt_metadata\n");
        return false;
    }
    cleanInvalToPoc(metaVa, metaBytes);
    uint64_t metaPa = metaDesc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);

    ScmResult rInit = scmCall(QCOM_SCM_PAS_INIT_IMAGE,
                              qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0),
                              kPasVideo, metaPa, 0);
    metaDesc->complete();
    metaDesc->release();
    if (!scmOk(rInit)) {
        logf("[iris] S5 FAIL: PAS_INIT_IMAGE(9) x0=%lld x1=0x%llx\n",
             (long long)rInit.x0, (unsigned long long)rInit.x1);
        return false;
    }
    logf("[iris] S5: PAS_INIT_IMAGE(9) OK\n");

    // 2. PAS_MEM_SETUP(9, video_region, span)
    if (mdt.relocatable) {
        ScmResult rMem = scmCall(QCOM_SCM_PAS_MEM_SETUP,
                                 qcom_scm_args(3, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL),
                                 kPasVideo, kVideoRegionBase, span);
        if (!scmOk(rMem)) {
            logf("[iris] S5 FAIL: PAS_MEM_SETUP(9) x0=%lld x1=0x%llx\n",
                 (long long)rMem.x0, (unsigned long long)rMem.x1);
            return false;
        }
        logf("[iris] S5: PAS_MEM_SETUP(9, 0x%llx, 0x%llx) OK\n",
             (unsigned long long)kVideoRegionBase, (unsigned long long)span);
    }

    // 3. Copy LOAD segments into video_region @ 0x9899c000
    Window regW = {};
    if (!mapWindow(regW, kVideoRegionBase, kVideoRegionSize, kIOMapWriteCombineCache)) {
        logf("[iris] S5 FAIL: map video_region 0x%llx\n", (unsigned long long)kVideoRegionBase);
        return false;
    }
    for (unsigned i = 0; i < mdt.count; ++i) {
        const QcomMdtSegment &seg = mdt.segment[i];
        if (!seg.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&mdt, i, kVideoRegionBase, kVideoRegionSize, &at) != QcomMdtOk) {
            unmapWindow(regW);
            logf("[iris] S5 FAIL: qcom_mdt_place seg=%u\n", i);
            return false;
        }
        uint8_t *dst = const_cast<uint8_t *>(regW.va) + at;
        if (seg.file_size > 0u) {
            if (seg.file_offset + seg.file_size > fwLen) {
                unmapWindow(regW);
                logf("[iris] S5 FAIL: seg=%u out of bounds\n", i);
                return false;
            }
            memcpy(dst, fwBuf + seg.file_offset, (size_t)seg.file_size);
        }
        if (seg.memory_size > seg.file_size) {
            bzero(dst + seg.file_size, (size_t)(seg.memory_size - seg.file_size));
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    unmapWindow(regW);

    // 4. PAS_AUTH_AND_RESET(9)
    ScmResult rAuth = scmCall(QCOM_SCM_PAS_AUTH_AND_RESET,
                              qcom_scm_args(1, QCOM_SCM_VAL, 0, 0),
                              kPasVideo, 0, 0);
    if (!scmOk(rAuth)) {
        logf("[iris] S5 FAIL: PAS_AUTH_AND_RESET(9) x0=%lld x1=0x%llx\n",
             (long long)rAuth.x0, (unsigned long long)rAuth.x1);
        return false;
    }
    logf("[iris] S5 OK: PAS_AUTH_AND_RESET(9) succeeded!\n");

    // 5. TZBSP_MEM_PROTECT_VIDEO_VAR: programs WRAPPER+0x102c/0x1030 (CP_NONPIXEL start/end)
    //    Required by vpu30_2v.mbn Xtensa MPU map check (xthal_check_map monotonic address order)!
    ScmResult rMp = scmCallSvc(kScmSvcMp, kScmMpVideoVar, 4u /* 4 x QCOM_SCM_VAL */,
                               kCpStart, kCpSize, kCpNonPixelStart, kCpNonPixelSize);
    logf("[iris] S5: MEM_PROTECT_VIDEO_VAR(0,0x%x,0x%x,0x%x) x0=%lld x1=0x%llx\n",
         kCpSize, kCpNonPixelStart, kCpNonPixelSize,
         (long long)rMp.x0, (unsigned long long)rMp.x1);
    if (!scmOk(rMp)) {
        return false;
    }
    return true;
}

// ---- HFI2 queue I/O ----
bool hfiQueueWrite(IrisState *s, const void *pkt, uint32_t pktSize) {
    IrisHfiQueueTableHeader *qtbl = reinterpret_cast<IrisHfiQueueTableHeader *>(s->ucVa);
    volatile IrisHfiQueueHeader *qh = &qtbl->q_hdr[0]; // CMDQ
    ucSyncBeforeRead(s, &qtbl->q_hdr[0], sizeof(IrisHfiQueueHeader));

    uint32_t wIdx = qh->write_idx * 4u;
    uint32_t rIdx = qh->read_idx * 4u;
    uint32_t empty = (wIdx < rIdx) ? (rIdx - wIdx) : (kHfiQueueBytes - (wIdx - rIdx));
    if (empty <= pktSize || (pktSize & 3u) != 0u) return false;

    uint8_t *qBase = s->ucVa + sizeof(IrisHfiQueueTableHeader); // CMDQ start
    qh->tx_req = 0u;
    uint32_t newW = wIdx + pktSize;
    if (newW < kHfiQueueBytes) {
        memcpy(qBase + wIdx, pkt, pktSize);
        ucSyncAfterWrite(s, qBase + wIdx, pktSize);
    } else {
        uint32_t tail = kHfiQueueBytes - wIdx;
        uint32_t rem  = pktSize - tail;
        memcpy(qBase + wIdx, pkt, tail);
        ucSyncAfterWrite(s, qBase + wIdx, tail);
        if (rem) {
            memcpy(qBase, reinterpret_cast<const uint8_t *>(pkt) + tail, rem);
            ucSyncAfterWrite(s, qBase, rem);
        }
        newW = rem;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    qh->write_idx = newW / 4u;
    ucSyncAfterWrite(s, &qtbl->q_hdr[0], sizeof(IrisHfiQueueHeader));
    __asm__ volatile("dsb sy" ::: "memory");
    // Ring Xtensa doorbell
    wr32(s->vidcW, kRegCpuIcSoftInt, 1u);
    return true;
}

bool hfiQueueRead(IrisState *s, uint32_t qid, void *outPkt, uint32_t outCap, uint32_t *outSize) {
    IrisHfiQueueTableHeader *qtbl = reinterpret_cast<IrisHfiQueueTableHeader *>(s->ucVa);
    volatile IrisHfiQueueHeader *qh = &qtbl->q_hdr[qid];
    ucSyncBeforeRead(s, &qtbl->q_hdr[qid], sizeof(IrisHfiQueueHeader));

    uint32_t wIdx = qh->write_idx * 4u;
    uint32_t rIdx = qh->read_idx * 4u;
    uint32_t rxReq = (qid == 1u) ? 1u : 0u; // MSGQ=1, DBGQ=0
    if (rIdx == wIdx) {
        if (qh->rx_req != rxReq) {
            qh->rx_req = rxReq;
            ucSyncAfterWrite(s, &qtbl->q_hdr[qid], sizeof(IrisHfiQueueHeader));
        }
        return false;
    }

    uint8_t *qBase = s->ucVa + sizeof(IrisHfiQueueTableHeader) + qid * kHfiQueueBytes;
    ucSyncBeforeRead(s, qBase + rIdx, 64u);
    uint32_t pktSize = *reinterpret_cast<volatile uint32_t *>(qBase + rIdx);
    if (pktSize == 0u || pktSize > outCap || pktSize > kHfiQueueBytes) {
        logf("[iris] HFI q%u bad pktSize=%u (r=%u w=%u)\n", qid, pktSize, rIdx, wIdx);
        qh->read_idx = wIdx / 4u;
        qh->rx_req = rxReq;
        ucSyncAfterWrite(s, &qtbl->q_hdr[qid], sizeof(IrisHfiQueueHeader));
        return false;
    }

    uint32_t newR = rIdx + pktSize;
    if (newR < kHfiQueueBytes) {
        ucSyncBeforeRead(s, qBase + rIdx, pktSize);
        memcpy(outPkt, qBase + rIdx, pktSize);
    } else {
        uint32_t tail = kHfiQueueBytes - rIdx;
        uint32_t rem  = pktSize - tail;
        ucSyncBeforeRead(s, qBase + rIdx, tail);
        memcpy(outPkt, qBase + rIdx, tail);
        if (rem) {
            ucSyncBeforeRead(s, qBase, rem);
            memcpy(reinterpret_cast<uint8_t *>(outPkt) + tail, qBase, rem);
        }
        newR = rem;
    }
    __asm__ volatile("dmb ld" ::: "memory");
    qh->rx_req = rxReq;
    qh->read_idx = newR / 4u;
    ucSyncAfterWrite(s, &qtbl->q_hdr[qid], sizeof(IrisHfiQueueHeader));
    if (outSize) *outSize = pktSize;
    return true;
}

void hfiInitHeader(IrisHfiHeader *hdr, uint32_t sessionId, uint32_t headerId) {
    bzero(hdr, sizeof(*hdr));
    hdr->size        = sizeof(*hdr);
    hdr->session_id  = sessionId;
    hdr->header_id   = headerId;
    hdr->num_packets = 0u;
}

void hfiAppendPacket(IrisHfiHeader *hdr, uint32_t type, uint32_t flags,
                     uint32_t payloadInfo, uint32_t port, uint32_t packetId,
                     const void *payload, uint32_t payloadSize) {
    uint8_t *base = reinterpret_cast<uint8_t *>(hdr);
    IrisHfiPacket *pkt = reinterpret_cast<IrisHfiPacket *>(base + hdr->size);
    uint32_t pktSize = (uint32_t)sizeof(IrisHfiPacket) + payloadSize;
    bzero(pkt, pktSize);
    pkt->size         = pktSize;
    pkt->type         = type;
    pkt->flags        = flags;
    pkt->payload_info = payloadInfo;
    pkt->port         = port;
    pkt->packet_id    = packetId;
    if (payload && payloadSize > 0u) {
        memcpy(reinterpret_cast<uint8_t *>(pkt) + sizeof(IrisHfiPacket), payload, payloadSize);
    }
    hdr->num_packets++;
    hdr->size += pktSize;
}

void flushSfrAndDebug(IrisState *s) {
    // Check SFR buffer (dump up to 1024 bytes in 180-byte chunks so Err_Fatal reason is NEVER truncated!)
    ucSyncBeforeRead(s, s->ucVa + kSfrOffset, kSfrSize);
    const char *sfrStr = reinterpret_cast<const char *>(s->ucVa + kSfrOffset + 4u);
    if (sfrStr[0] != '\0') {
        size_t total = 0;
        while (total < 1024u && total < kSfrSize - 4u && sfrStr[total] != '\0') ++total;
        size_t sn = (total < sizeof(s->sfrMsg) - 1u) ? total : (sizeof(s->sfrMsg) - 1u);
        for (size_t i = 0; i < sn; ++i) {
            char c = sfrStr[i];
            s->sfrMsg[i] = (c >= 32 && c < 127) ? c : ' ';
        }
        s->sfrMsg[sn] = '\0';

        for (size_t off = 0; off < total; off += 180u) {
            char chunk[184];
            size_t len = (total - off > 180u) ? 180u : (total - off);
            for (size_t i = 0; i < len; ++i) {
                char c = sfrStr[off + i];
                chunk[i] = (c >= 32 && c < 127) ? c : ' ';
            }
            chunk[len] = '\0';
            logf("[iris] SFR[%zu]: %s\n", off, chunk);
        }
    }
    // Drain DBGQ (up to 256 entries)
    uint32_t sz = 0;
    for (unsigned i = 0; i < 256u; ++i) {
        if (!hfiQueueRead(s, 2u, s->pktScratch, sizeof(s->pktScratch) - 1u, &sz)) break;
        if (sz <= sizeof(IrisHfiDebugHeader) + 1u) continue;
        s->pktScratch[sz] = '\0';
        const char *msg = reinterpret_cast<const char *>(s->pktScratch + sizeof(IrisHfiDebugHeader));
        while (*msg != '\0' && (static_cast<unsigned char>(*msg) < 32u || static_cast<unsigned char>(*msg) >= 127u)) ++msg;
        if (*msg != '\0') logf("[iris-fw] %s\n", msg);
    }
}

void irisIrqHandler(void *arg) {
    IrisState *s = reinterpret_cast<IrisState *>(arg);
    if (!s || !s->vidcW.va) return;
    uint32_t st = rd32(s->vidcW, kRegWrapIntrStat);
    s->lastIntrStatus = st;
    __atomic_fetch_add(&s->irqCount, 1u, __ATOMIC_RELAXED);
    // Clear A2H soft interrupt so level-high GIC SPI de-asserts immediately!
    wr32(s->vidcW, kRegCpuCsA2hClr, 1u);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&s->irqWakeEvt)));
}

bool annexBHasIdr(const uint8_t *buf, uint32_t len) {
    if (!buf || len < 5u) return false;
    uint32_t lim = (len < 4096u) ? len : 4096u;
    for (uint32_t i = 0u; i + 4u < lim; ++i) {
        if (buf[i] == 0u && buf[i + 1u] == 0u) {
            uint32_t scLen = 0u;
            if (buf[i + 2u] == 1u) scLen = 3u;
            else if (buf[i + 2u] == 0u && buf[i + 3u] == 1u) scLen = 4u;
            if (scLen > 0u && i + scLen < len) {
                uint8_t nalType = buf[i + scLen] & 0x1fu;
                if (nalType == 5u) return true;
                i += scLen;
            }
        }
    }
    return false;
}

IrisUserSession *findUserSessionById(IrisState *s, uint32_t sessionId) {
    if (!s || sessionId == 0u) return nullptr;
    for (uint32_t i = 0; i < kUserMaxSessions; ++i) {
        IrisUserSession *u = s->uSess[i];
        if (u && u->inUse && u->sessionId == sessionId) return u;
    }
    return nullptr;
}

void processMsgQueue(IrisState *s) {
    uint32_t sz = 0;
    for (unsigned loops = 0; loops < 128u; ++loops) {
        if (!hfiQueueRead(s, 1u, s->pktScratch, sizeof(s->pktScratch), &sz)) break;
        if (sz < sizeof(IrisHfiHeader)) continue;
        const IrisHfiHeader *hdr = reinterpret_cast<const IrisHfiHeader *>(s->pktScratch);
        IrisUserSession *us = findUserSessionById(s, hdr->session_id);
        const bool isSelfTest = (hdr->session_id != 0u && hdr->session_id == s->sess.sessionId);
        const bool verboseLog = (us == nullptr); // Keep 60fps user sessions silent on per-frame traffic!

        if (verboseLog) {
            logf("[iris] MSGQ hdr: sz=%u sess=0x%x hid=%u npkt=%u\n",
                 hdr->size, hdr->session_id, hdr->header_id, hdr->num_packets);
        }
        if (us) {
            us->hasLastComp = false;
        }

        uint32_t off = sizeof(IrisHfiHeader);
        for (uint32_t i = 0; i < hdr->num_packets && off + sizeof(IrisHfiPacket) <= sz; ++i) {
            const IrisHfiPacket *pkt = reinterpret_cast<const IrisHfiPacket *>(s->pktScratch + off);
            if (pkt->size < sizeof(IrisHfiPacket) || off + pkt->size > sz) break;
            const uint8_t *pay = reinterpret_cast<const uint8_t *>(pkt) + sizeof(IrisHfiPacket);
            uint32_t payLen = pkt->size - (uint32_t)sizeof(IrisHfiPacket);
            uint32_t p0 = (payLen >= 4u) ? *reinterpret_cast<const uint32_t *>(pay) : 0u;
            uint32_t p1 = (payLen >= 8u) ? *reinterpret_cast<const uint32_t *>(pay + 4u) : 0u;

            if (verboseLog) {
                logf("[iris]   pkt[%u]: type=0x%08x flg=0x%x pinfo=%u port=%u pid=%u sz=%u p0=0x%x\n",
                     i, pkt->type, pkt->flags, pkt->payload_info, pkt->port, pkt->packet_id, pkt->size, p0);
            }

            if (pkt->type == kHfiCmdInit) {
                if ((pkt->flags & kHfiFwFlagSuccess) && !(pkt->flags & kHfiFwFlagSysError)) {
                    s->hfiInitOk = 1u;
                } else {
                    s->lastErr = -201;
                }
            } else if (pkt->type == kHfiPropImageVersion) {
                uint32_t n = 0;
                uint32_t lim = (payLen < sizeof(s->fwVersion) - 1u) ? payLen : (uint32_t)(sizeof(s->fwVersion) - 1u);
                for (uint32_t k = 0; k < lim; ++k) {
                    uint8_t c = pay[k];
                    if (c == 0) {
                        if (n > 0u && s->fwVersion[n - 1u] != ' ') s->fwVersion[n++] = ' ';
                    } else if (c >= 32 && c < 127) {
                        s->fwVersion[n++] = (char)c;
                    }
                }
                while (n > 0u && s->fwVersion[n - 1u] == ' ') --n;
                s->fwVersion[n] = '\0';
                s->hfiVerOk = 1u;
                logf("[iris] FW VERSION: %s\n", s->fwVersion);
            } else if (pkt->type > kHfiSysErrBegin && pkt->type < kHfiSysErrEnd) {
                logf("[iris] SYS_ERROR pkt=0x%08x\n", pkt->type);
                s->lastErr = -202;
            } else if (pkt->type == kHfiCmdOpen) {
                if (us) {
                    if ((pkt->flags & kHfiFwFlagSuccess) && !(pkt->flags & kHfiFwFlagSessError)) us->openDone = 1u;
                    else us->sessErr = 0x1001u;
                } else {
                    if ((pkt->flags & kHfiFwFlagSuccess) && !(pkt->flags & kHfiFwFlagSessError)) s->sess.openDone = 1u;
                    else s->sess.sessErr = 0x1001u;
                }
            } else if (us) {
                us->lastMsgPkt = pkt->type;
                if (pkt->type > kHfiSessErrBegin && pkt->type < kHfiSessErrEnd) {
                    logf("[iris] UC sess=0x%x SESS_ERROR pkt=0x%08x port=%u\n", us->sessionId, pkt->type, pkt->port);
                    us->sessErr = pkt->type;
                } else if (pkt->type == kHfiCmdStart) {
                    if (!(pkt->flags & kHfiFwFlagSuccess)) us->sessErr = 0x1002u;
                    else if (pkt->port == kHfiPortBitstream) us->startInDone = 1u;
                    else if (pkt->port == kHfiPortRaw) us->startOutDone = 1u;
                } else if (pkt->type == kHfiCmdStop) {
                    if (pkt->port == kHfiPortBitstream) us->stopInDone = 1u;
                    else if (pkt->port == kHfiPortRaw) us->stopOutDone = 1u;
                } else if (pkt->type == kHfiCmdDrain) {
                    us->drainDone = 1u;
                } else if (pkt->type == kHfiCmdResume) {
                    if (pkt->flags & kHfiFwFlagSuccess) us->resumeDone = 1u;
                    else us->sessErr = 0x1003u;
                } else if (pkt->type == kHfiCmdClose) {
                    us->closeDone = 1u;
                } else if (pkt->type == kHfiCmdSettingsChange) {
                    us->pscCount++;
                    us->pscSeen = 1u;
                } else if (pkt->type == kHfiInfoPscLast) {
                    us->pscLast = 1u;
                } else if (pkt->type == kHfiInfoDrainLast) {
                    us->drainLast = 1u;
                } else if (pkt->type == kHfiPropBitstreamRes && payLen >= 4u) {
                    us->psc.bitstreamRes = p0;
                } else if (pkt->type == kHfiPropCropOffsets && payLen >= 8u) {
                    us->psc.cropOffsets[0] = p0;
                    us->psc.cropOffsets[1] = p1;
                } else if (pkt->type == kHfiPropCodedFrames && payLen >= 4u) {
                    us->psc.codedFrames = p0;
                } else if (pkt->type == kHfiPropBitDepth && payLen >= 4u) {
                    us->psc.bitDepth = p0;
                } else if (pkt->type == kHfiPropFwMinOutCount && payLen >= 4u) {
                    us->psc.fwMinOutCount = p0;
                } else if (pkt->type == kHfiPropPocType && payLen >= 4u) {
                    us->psc.pocType = p0;
                } else if (pkt->type == kHfiPropProfile && payLen >= 4u) {
                    us->psc.profile = p0;
                } else if (pkt->type == kHfiPropLevel && payLen >= 4u) {
                    us->psc.level = p0;
                } else if (pkt->type == kHfiPropSignalColorInfo && payLen >= 4u) {
                    us->psc.signalColorInfo = p0;
                } else if (pkt->type == kHfiPropMaxReorderFrames && payLen >= 4u) {
                    us->psc.maxReorderFrames = p0;
                } else if (pkt->type == kHfiPropPictureType && payLen >= 4u) {
                    if (us->hasLastComp) {
                        PeridotIrisCompletedFrame &cf = us->compRing[us->lastCompIdx];
                        cf.picType = p0;
                        if (p0 & 0x01u) cf.flags |= 1u; // IDR keyframe
                    }
                } else if (pkt->type == kHfiCmdBuffer && payLen >= sizeof(IrisHfiBuffer)) {
                    const IrisHfiBuffer *hb = reinterpret_cast<const IrisHfiBuffer *>(pay);
                    if (hb->flags & kHfiBufFwFlagReleaseDone) {
                        us->relBufDoneCnt = us->relBufDoneCnt + 1u;
                    }
                    if (hb->type == kHfiBufBitstream) {
                        us->inDoneCnt++;
                        if (hb->index < kUserInSlots && us->inFlight[hb->index]) {
                            us->inFlight[hb->index] = false;
                            if (us->inFlightInput > 0u) us->inFlightInput--;
                        }
                    } else if (hb->type == kHfiBufDpb) {
                        us->dpbRetCnt++;
                        if (!(hb->flags & kHfiBufFwFlagReleaseDone) && us->rawStarted &&
                            hb->index < us->dpbCount && hb->index < 32u && us->dpbBufs[hb->index].iova) {
                            us->dpbPendingRequeue |= (1u << hb->index);
                        }
                    } else if (hb->type == kHfiBufRaw) {
                        if (hb->index < PERIDOT_IRIS_MAX_OUT_SLOTS && us->outSlots[hb->index].inFlight) {
                            us->outSlots[hb->index].inFlight = false;
                            if (us->inFlightOutput > 0u) us->inFlightOutput--;
                        }
                        if (hb->flags & 0x10000000u) us->drainLast = 1u;
                        if (hb->flags & 0x20000000u) us->pscLast = 1u;
                        if (hb->data_size > 0u && !(hb->flags & kHfiBufFwFlagReleaseDone) &&
                            hb->index < PERIDOT_IRIS_MAX_OUT_SLOTS && us->outSlots[hb->index].mapped) {
                            if (hb->timestamp == kIrisReseedTs) {
                                us->rawPendingRequeue |= (1u << hb->index);
                                if (us->reseedLogCnt < 4u) {
                                    us->reseedLogCnt++;
                                    logf("[iris] DROP_RESEED s=0x%x sl=%u\n", us->sessionId, hb->index);
                                }
                                off += pkt->size;
                                continue;
                            }
                            // Invalidate CPU cache over the decoded NV12 surface so GPU/CPU observe DMA writes!
                            if (us->outSlots[hb->index].kva) {
                                cleanInvalToPoc(us->outSlots[hb->index].kva, us->outSlots[hb->index].size);
                                if (us->outDoneCnt < 3u) {
                                    const IrisUserOutSlot &psl = us->outSlots[hb->index];
                                    const uint8_t *pk = psl.kva;
                                    uint32_t yPlaneSz = psl.strideY * psl.scanlinesY;
                                    uint32_t cy = (psl.scanlinesY / 2u) * psl.strideY + (psl.strideY / 2u);
                                    uint32_t cuv = yPlaneSz + (psl.scanlinesY / 4u) * psl.strideY + ((psl.strideY / 2u) & ~1u);
                                    uint8_t y0 = pk[0];
                                    uint8_t yc = (cy < psl.size) ? pk[cy] : 0u;
                                    uint8_t uc = (cuv + 1u < psl.size) ? pk[cuv] : 0u;
                                    uint8_t vc = (cuv + 1u < psl.size) ? pk[cuv + 1u] : 0u;
                                    logf("[iris] F%u s=0x%x sl=%u dsz=%u yuv=%02x/%02x/%02x y0=%02x ts=%llu fl=0x%x dpbR=%u mr=0x%x\n",
                                         us->outDoneCnt, us->sessionId, hb->index, hb->data_size, yc, uc, vc, y0,
                                         (unsigned long long)hb->timestamp, hb->flags, us->dpbRetCnt, us->psc.maxReorderFrames);
                                }
                            }
                            uint32_t nextHead = (us->compHead + 1u) % kUserCompletedCap;
                            if (nextHead != us->compTail) {
                                PeridotIrisCompletedFrame &cf = us->compRing[us->compHead];
                                cf.slotId      = hb->index;
                                cf.dataSize    = hb->data_size;
                                cf.picType     = 0u;
                                cf.flags       = (hb->flags & 0x10000000u) ? 4u : 0u;
                                cf.timestampNs = hb->timestamp;
                                us->outSlots[hb->index].userOwned = true;
                                us->lastCompIdx = us->compHead;
                                us->hasLastComp = true;
                                us->compHead    = nextHead;
                                us->outDoneCnt++;
                                __atomic_fetch_add(&s->totalHwFrames, 1ull, __ATOMIC_RELAXED);
                            }
                        }
                    }
                }
            } else if (isSelfTest) {
                if (pkt->type > kHfiSessErrBegin && pkt->type < kHfiSessErrEnd) {
                    logf("[iris] SESS_ERROR pkt=0x%08x port=%u\n", pkt->type, pkt->port);
                    s->sess.sessErr = pkt->type;
                } else if (pkt->type == kHfiCmdStart) {
                    if (!(pkt->flags & kHfiFwFlagSuccess)) s->sess.sessErr = 0x1002u;
                    else if (pkt->port == kHfiPortBitstream) s->sess.startInDone = 1u;
                    else if (pkt->port == kHfiPortRaw) s->sess.startOutDone = 1u;
                } else if (pkt->type == kHfiCmdStop) {
                    if (pkt->port == kHfiPortBitstream) s->sess.stopInDone = 1u;
                    else if (pkt->port == kHfiPortRaw) s->sess.stopOutDone = 1u;
                } else if (pkt->type == kHfiCmdDrain) {
                    s->sess.drainDone = 1u;
                } else if (pkt->type == kHfiCmdResume) {
                    if (pkt->flags & kHfiFwFlagSuccess) s->sess.resumeDone = 1u;
                    else s->sess.sessErr = 0x1003u;
                } else if (pkt->type == kHfiCmdClose) {
                    s->sess.closeDone = 1u;
                } else if (pkt->type == kHfiCmdSettingsChange) {
                    s->sess.pscSeen = 1u;
                } else if (pkt->type == kHfiInfoPscLast) {
                    s->sess.pscLast = 1u;
                } else if (pkt->type == kHfiInfoDrainLast) {
                    s->sess.drainLast = 1u;
                } else if (pkt->type == kHfiPropBitstreamRes && payLen >= 4u) {
                    s->sess.psc.bitstreamRes = p0;
                } else if (pkt->type == kHfiPropCropOffsets && payLen >= 8u) {
                    s->sess.psc.cropOffsets[0] = p0;
                    s->sess.psc.cropOffsets[1] = p1;
                } else if (pkt->type == kHfiPropCodedFrames && payLen >= 4u) {
                    s->sess.psc.codedFrames = p0;
                } else if (pkt->type == kHfiPropBitDepth && payLen >= 4u) {
                    s->sess.psc.bitDepth = p0;
                } else if (pkt->type == kHfiPropFwMinOutCount && payLen >= 4u) {
                    s->sess.psc.fwMinOutCount = p0;
                } else if (pkt->type == kHfiPropPocType && payLen >= 4u) {
                    s->sess.psc.pocType = p0;
                } else if (pkt->type == kHfiPropProfile && payLen >= 4u) {
                    s->sess.psc.profile = p0;
                } else if (pkt->type == kHfiPropLevel && payLen >= 4u) {
                    s->sess.psc.level = p0;
                } else if (pkt->type == kHfiPropSignalColorInfo && payLen >= 4u) {
                    s->sess.psc.signalColorInfo = p0;
                } else if (pkt->type == kHfiPropMaxReorderFrames && payLen >= 4u) {
                    s->sess.psc.maxReorderFrames = p0;
                } else if (pkt->type == kHfiCmdBuffer && payLen >= sizeof(IrisHfiBuffer)) {
                    const IrisHfiBuffer *hb = reinterpret_cast<const IrisHfiBuffer *>(pay);
                    logf("[iris]   BUF_DONE: type=%u idx=%u addr=0x%llx dsz=%u flg=0x%x ts=%llu\n",
                         hb->type, hb->index, (unsigned long long)hb->base_address,
                         hb->data_size, hb->flags, (unsigned long long)hb->timestamp);
                    if (hb->flags & kHfiBufFwFlagReleaseDone) {
                        s->sess.relBufDoneCnt = s->sess.relBufDoneCnt + 1u;
                    }
                    if (hb->type == kHfiBufBitstream) {
                        s->sess.inBufDoneCnt = s->sess.inBufDoneCnt + 1u;
                    } else if (hb->type == kHfiBufRaw) {
                        if (hb->data_size > 0u) {
                            s->sess.lastOutIndex    = hb->index;
                            s->sess.lastOutDataSize = hb->data_size;
                            s->sess.lastOutFlags    = hb->flags;
                            s->sess.lastOutTs       = hb->timestamp;
                            s->sess.outBufDoneCnt   = s->sess.outBufDoneCnt + 1u;
                        }
                        if (hb->flags & 0x10000000u) s->sess.drainLast = 1u;
                        if (hb->flags & 0x20000000u) s->sess.pscLast = 1u;
                    }
                }
            }
            off += pkt->size;
        }
    }
}

// ---- H.264 Internal & Pixel Buffer Size Formulas (aligned with iris_vpu_buffer.c / VPU30) ----
static inline uint32_t divUp32(uint32_t a, uint32_t b) { return (a + b - 1u) / b; }

uint32_t calcH264BinSize(uint32_t w, uint32_t h) {
    uint32_t aw = alignUp32(w, 16u);
    uint32_t ah = alignUp32(h, 16u);
    uint32_t thresh = 1280u * 736u;
    uint32_t yuv = ((aw * ah) <= thresh) ? ((thresh * 3u) >> 1) : ((aw * ah * 3u) >> 1);
    uint32_t hdr = alignUp32(yuv / kIrisNumVppPipes, 256u) * kIrisNumVppPipes;
    uint32_t res = alignUp32((yuv * 3u) / kIrisNumVppPipes, 256u) * kIrisNumVppPipes;
    return alignUp32(hdr + res, 4096u);
}

uint32_t calcH264ComvSize(uint32_t w, uint32_t h, uint32_t comvCount) {
    uint32_t mbW = divUp32(w, 16u);
    uint32_t mbH = divUp32(h, 16u);
    uint32_t colZeroW = alignUp32(mbW << 2, 16u);
    uint32_t colMvW   = alignUp32(mbW << 7, 16u);
    uint32_t colZero  = alignUp32(alignUp32(colZeroW * ((mbH + 1u) >> 1), 64u) << 1, 512u);
    uint32_t colloc   = alignUp32(alignUp32(colMvW * ((mbH + 1u) >> 1), 64u) << 1, 512u);
    colloc += colZero + 512u;
    uint32_t szMainline = alignUp32(colloc * comvCount + 512u, 4096u);
    // Stock cliffs msm_vidc_decoder_comv_size_iris33 uses ALIGN(ALIGN(w*16,256)*mbH, 512)*count + 512
    uint32_t stockPer = alignUp32(alignUp32(w * 16u, 256u) * mbH, 512u);
    uint32_t szStock  = alignUp32(stockPer * comvCount + 512u, 4096u);
    return (szStock > szMainline) ? szStock : szMainline;
}

uint32_t calcH264NonComvSize(uint32_t h) {
    uint32_t ah = alignUp32(h, 32u);
    uint32_t slices = divUp32(ah, 16u) * 48u;
    if (slices > 1800u) slices = 1800u;
    uint32_t bse = slices * 128u;
    uint32_t vpp = slices * 512u;
    if (vpp > (1u << 20)) vpp = (1u << 20);
    uint32_t sz = alignUp32(bse, 256u) + alignUp32(vpp, 256u) + alignUp32(32u * 2048u, 256u);
    return alignUp32(sz, 4096u);
}

uint32_t calcH264LineSize(uint32_t w, uint32_t h, bool isOpb) {
    uint32_t aw = alignUp32(w, 16u);
    uint32_t ah = alignUp32(h, 16u);
    uint32_t mbW = divUp32(w, 16u);
    uint32_t mbH = divUp32(h, 16u);
    uint32_t sz =
        alignUp32(640u * aw * 3u, 256u) +
        alignUp32(64u * mbW, 256u) +
        alignUp32(64u * mbH, 256u) * kIrisNumVppPipes +
        alignUp32(16u * mbW, 256u) +
        alignUp32(16u * mbH, 256u) * kIrisNumVppPipes +
        alignUp32(384u * mbW, 256u) +
        alignUp32(mbW << 7, 256u) +
        alignUp32(ah * 32u, 256u) * 2u +
        alignUp32(divUp32(w, 64u) * divUp32(h, 64u) * 128u, 256u);
    sz = alignUp32(sz, 256u);
    if (isOpb) {
        uint32_t topY = alignUp32((alignUp32(w, 32u) / 32u) * 256u, 256u) + 31u * 256u;
        uint32_t altY = 32u * alignUp32(h, 8u);
        if (altY > topY) topY = altY;
        uint32_t llb = alignUp32((alignUp32(h, 8u) / 2u) * 64u, 32u);
        sz += topY * 2u + llb * 2u;
    }
    return alignUp32(sz, 4096u);
}

uint32_t calcH264PersistSize() {
    return alignUp32(512u * 288u + 3328u * 66u + 32u * 4096u, 4096u);
}

uint32_t calcUbwcNv12Size(uint32_t w, uint32_t h) {
    uint32_t yMeta  = alignUp32(alignUp32(divUp32(w, 32u), 64u) * alignUp32(divUp32(h, 8u), 16u), 4096u);
    uint32_t yData  = alignUp32(alignUp32(w, 128u) * alignUp32(h, 32u), 4096u);
    uint32_t uvW    = (w + 1u) >> 1;
    uint32_t uvH    = (h + 1u) >> 1;
    uint32_t uvMeta = alignUp32(alignUp32(divUp32(uvW, 16u), 64u) * alignUp32(divUp32(uvH, 8u), 16u), 4096u);
    uint32_t uvData = alignUp32(alignUp32(w, 128u) * alignUp32(uvH, 32u), 4096u);
    return yMeta + yData + uvMeta + uvData;
}

uint32_t calcLinearNv12Size(uint32_t w, uint32_t h, uint32_t *outStride, uint32_t *outScanline) {
    uint32_t stride = alignUp32(w, 128u);
    uint32_t scanline = alignUp32(h, 32u);
    if (outStride) *outStride = stride;
    if (outScanline) *outScanline = scanline;
    return alignUp32(stride * scanline + stride * (scanline / 2u), 4096u);
}

// ---- HFI2 Session Packet Helpers ----
bool hfiSendSingle(IrisState *s, uint32_t sessId, uint32_t pktType, uint32_t flags,
                   uint32_t payloadInfo, uint32_t port, const void *payload, uint32_t payloadSize) {
    IrisHfiHeader *hdr = reinterpret_cast<IrisHfiHeader *>(s->pktScratch);
    hfiInitHeader(hdr, sessId, s->headerId++);
    hfiAppendPacket(hdr, pktType, flags, payloadInfo, port, s->packetId++, payload, payloadSize);
    return hfiQueueWrite(s, hdr, hdr->size);
}

bool hfiSendPropU32(IrisState *s, uint32_t sessId, uint32_t propType, uint32_t port,
                    uint32_t payloadInfo, uint32_t val) {
    return hfiSendSingle(s, sessId, propType, kHfiHostFlagNone, payloadInfo, port, &val, sizeof(val));
}

bool hfiSendPropU64Pair(IrisState *s, uint32_t sessId, uint32_t propType, uint32_t port,
                        uint32_t lo, uint32_t hi) {
    uint32_t pair[2] = { lo, hi };
    return hfiSendSingle(s, sessId, propType, kHfiHostFlagNone, kHfiPayload64Packed, port, pair, sizeof(pair));
}

bool hfiQueueBuf(IrisState *s, uint32_t sessId, uint32_t bufType, uint32_t port,
                 uint32_t index, uint32_t iova, uint32_t bufSize, uint32_t dataSize, uint64_t ts) {
    IrisHfiBuffer hb;
    bzero(&hb, sizeof(hb));
    hb.type         = bufType;
    hb.index        = index;
    hb.base_address = (uint64_t)iova;
    hb.addr_offset  = 0u;
    hb.buffer_size  = (bufType == kHfiBufBitstream) ? alignUp32(bufSize, 256u) : bufSize;
    hb.data_offset  = 0u;
    hb.data_size    = dataSize;
    hb.timestamp    = ts;
    hb.flags        = kHfiBufHostCbNonSecure;
    return hfiSendSingle(s, sessId, kHfiCmdBuffer, kHfiHostFlagIntrReq,
                         kHfiPayloadStructure, port, &hb, sizeof(hb));
}

bool hfiReleaseBuf(IrisState *s, uint32_t sessId, uint32_t bufType, uint32_t port,
                   uint32_t index, uint32_t iova, uint32_t bufSize) {
    IrisHfiBuffer hb;
    bzero(&hb, sizeof(hb));
    hb.type         = bufType;
    hb.index        = index;
    hb.base_address = (uint64_t)iova;
    hb.addr_offset  = 0u;
    hb.buffer_size  = bufSize;
    hb.flags        = kHfiBufHostCbNonSecure | kHfiBufHostFlagRelease;
    return hfiSendSingle(s, sessId, kHfiCmdBuffer, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                         kHfiPayloadStructure, port, &hb, sizeof(hb));
}

bool waitCond(IrisState *s, const volatile uint32_t *flag, uint32_t maxMs) {
    for (uint32_t ms = 0; ms < maxMs; ms += 5u) {
        processMsgQueue(s);
        if (*flag || s->sess.sessErr || s->lastErr != 0) break;
        IOSleep(5);
    }
    return (*flag != 0u) && (s->sess.sessErr == 0u);
}

// ---- Kernel H.264 64x64 Red Frame Hardware Decode Self-Test ----
int runH264SelfTest(IrisState *s) {
    if (s->stage != StReady) {
        logf("[iris] SELFTEST FAIL: core not ready (stg=%u err=%d)\n", s->stage, s->lastErr);
        return -10;
    }
    s->selftestRun = s->selftestRun + 1u;
    s->selftestRc = -999;
    s->selftestY = 0u;
    s->selftestU = 0u;
    s->selftestV = 0u;

    bzero(&s->sess, sizeof(s->sess));
    if (s->nextSessionId < 0x1001u) s->nextSessionId = 0x1001u;
    uint32_t sid = s->nextSessionId++;
    s->sess.sessionId = sid;

    // Reset dynamic IOVA cursors for clean deterministic mapping
    s->nsNextIova  = kNsDynIovaBase;
    s->pxlNextIova = kPxlDynIovaBase;

    logf("[iris] SELFTEST #%u START: sess=0x%x stream=64x64_red (%zu B)\n",
         s->selftestRun, sid, sizeof(kIrisTest64x64RedH264));

    IrisDmaBuf bPersist = {}, bBin = {}, bComv = {}, bNonComv = {}, bLine = {}, bIn = {};
    IrisDmaBuf bBinOld = {}, bComvOld = {}, bNonComvOld = {}, bLineOld = {};
    constexpr uint32_t kMaxTestOut = 24u;
    IrisDmaBuf bDpb[kMaxTestOut] = {};
    IrisDmaBuf bRaw[kMaxTestOut] = {};
    int rc = 0;

    // 1. HFI_CMD_OPEN (hdr.session_id = 0, payload = sid)
    if (!hfiSendSingle(s, 0u, kHfiCmdOpen, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                       kHfiPayloadU32, kHfiPortNone, &sid, sizeof(sid)) ||
        !waitCond(s, &s->sess.openDone, 1000u)) {
        logf("[iris] SELFTEST FAIL: OPEN timeout/err (sessErr=0x%x)\n", s->sess.sessErr);
        rc = -101;
        goto cleanup;
    }
    logf("[iris] SELFTEST: OPEN OK (sess=0x%x)\n", sid);

    // 2. Session codec + default header + stage/pipe + initial 64x64 input config
    hfiSendPropU32(s, sid, kHfiPropCodec,            kHfiPortNone,      kHfiPayloadU32Enum, kHfiCodecDecodeAvc);
    hfiSendPropU32(s, sid, kHfiPropDecDefaultHeader, kHfiPortBitstream, kHfiPayloadU32,     0u);
    hfiSendPropU32(s, sid, kHfiPropStage,            kHfiPortNone,      kHfiPayloadU32,     2u);
    hfiSendPropU32(s, sid, kHfiPropPipe,             kHfiPortNone,      kHfiPayloadU32,     kIrisNumVppPipes);

    {
        const uint32_t initW = 64u, initH = 64u;
        s->sess.psc.bitstreamRes    = (initW << 16) | initH;
        s->sess.psc.cropOffsets[0]  = 0u;
        s->sess.psc.cropOffsets[1]  = 0u;
        s->sess.psc.codedFrames     = 1u;
        s->sess.psc.bitDepth        = kHfiBitDepth8;
        s->sess.psc.fwMinOutCount   = 4u;
        s->sess.psc.pocType         = 0u;
        s->sess.psc.profile         = 0u;
        s->sess.psc.level           = 0u;
        s->sess.psc.signalColorInfo = 0u;
        s->sess.psc.maxReorderFrames = 0u;

        hfiSendPropU32(s, sid, kHfiPropBitstreamRes,     kHfiPortBitstream, kHfiPayloadU32,      s->sess.psc.bitstreamRes);
        hfiSendPropU64Pair(s, sid, kHfiPropCropOffsets,  kHfiPortBitstream, 0u, 0u);
        hfiSendPropU32(s, sid, kHfiPropCodedFrames,      kHfiPortBitstream, kHfiPayloadU32,      1u);
        hfiSendPropU32(s, sid, kHfiPropBitDepth,         kHfiPortBitstream, kHfiPayloadU32,      kHfiBitDepth8);
        hfiSendPropU32(s, sid, kHfiPropFwMinOutCount,    kHfiPortBitstream, kHfiPayloadU32,      4u);
        hfiSendPropU32(s, sid, kHfiPropPocType,          kHfiPortBitstream, kHfiPayloadU32,      0u);
        hfiSendPropU32(s, sid, kHfiPropSignalColorInfo,  kHfiPortBitstream, kHfiPayload32Packed, 0u);
        hfiSendPropU32(s, sid, kHfiPropMaxReorderFrames, kHfiPortBitstream, kHfiPayloadU32,      0u);
    }

    // 3. Allocate & queue PERSIST + initial input internal buffers (all in SID 0x1940 NS CB)
    {
        const uint32_t initComvCount = 4u;
        uint32_t szPersist = calcH264PersistSize();
        uint32_t szBin     = calcH264BinSize(64u, 64u);
        uint32_t szComv    = calcH264ComvSize(64u, 64u, initComvCount);
        uint32_t szNonComv = calcH264NonComvSize(64u);
        uint32_t szLine    = calcH264LineSize(64u, 64u, true);

        if (!allocDmaBuf(s, bPersist, szPersist, false) ||
            !allocDmaBuf(s, bBin,     szBin,     false) ||
            !allocDmaBuf(s, bComv,    szComv,    false) ||
            !allocDmaBuf(s, bNonComv, szNonComv, false) ||
            !allocDmaBuf(s, bLine,    szLine,    false) ||
            !allocDmaBuf(s, bIn,      65536u,    false)) {
            rc = -102;
            goto cleanup;
        }
        logf("[iris] SELFTEST: alloc NS bufs persist=0x%x(%uK) bin=0x%x(%uK) comv=0x%x(%uK) noncomv=0x%x(%uK) line=0x%x(%uK) in=0x%x\n",
             bPersist.iova, bPersist.size >> 10, bBin.iova, bBin.size >> 10,
             bComv.iova, bComv.size >> 10, bNonComv.iova, bNonComv.size >> 10,
             bLine.iova, bLine.size >> 10, bIn.iova);

        hfiQueueBuf(s, sid, kHfiBufPersist, kHfiPortNone,      0u, bPersist.iova, bPersist.size, 0u, 0ull);
        hfiQueueBuf(s, sid, kHfiBufBin,     kHfiPortBitstream, 0u, bBin.iova,     bBin.size,     0u, 0ull);
        hfiSendPropU32(s, sid, kHfiPropComvBufCount, kHfiPortBitstream, kHfiPayloadU32, initComvCount);
        hfiQueueBuf(s, sid, kHfiBufComv,    kHfiPortBitstream, 0u, bComv.iova,    bComv.size,    0u, 0ull);
        hfiQueueBuf(s, sid, kHfiBufNonComv, kHfiPortBitstream, 0u, bNonComv.iova, bNonComv.size, 0u, 0ull);
        hfiQueueBuf(s, sid, kHfiBufLine,    kHfiPortBitstream, 0u, bLine.iova,    bLine.size,    0u, 0ull);
    }

    // 4. Subscribe PSC + Input properties (Linux mainline iris_hfi_gen2: NO Android fence/meta props!) + START(BITSTREAM)
    {
        const uint32_t pscSub[10] = {
            kHfiModePsc,
            kHfiPropBitstreamRes, kHfiPropCropOffsets, kHfiPropCodedFrames,
            kHfiPropFwMinOutCount, kHfiPropPocType, kHfiPropProfile,
            kHfiPropLevel, kHfiPropSignalColorInfo, kHfiPropMaxReorderFrames
        };
        const uint32_t inPropSub[2] = {
            kHfiModeProperty,
            kHfiPropNoOutput
        };
        hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                      kHfiPayloadU32Array, kHfiPortBitstream, pscSub, sizeof(pscSub));
        hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                      kHfiPayloadU32Array, kHfiPortBitstream, inPropSub, sizeof(inPropSub));
        if (!hfiSendSingle(s, sid, kHfiCmdStart, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                           kHfiPayloadNone, kHfiPortBitstream, nullptr, 0u) ||
            !waitCond(s, &s->sess.startInDone, 1000u)) {
            logf("[iris] SELFTEST FAIL: START(BITSTREAM) timeout/err (sessErr=0x%x)\n", s->sess.sessErr);
            rc = -103;
            goto cleanup;
        }
        logf("[iris] SELFTEST: START(BITSTREAM) OK\n");
    }

    // 5. Queue the 64x64 solid red Annex-B IDR stream!
    memcpy(bIn.va, kIrisTest64x64RedH264, sizeof(kIrisTest64x64RedH264));
    cleanInvalToPoc(bIn.va, sizeof(kIrisTest64x64RedH264));
    hfiQueueBuf(s, sid, kHfiBufBitstream, kHfiPortBitstream, 0u, bIn.iova, bIn.size,
                (uint32_t)sizeof(kIrisTest64x64RedH264), 1000000ull);

    // Wait for PSC (or initial header parse). Note: if stream matches initial 64x64 params,
    // wait up to 500ms for PSC; either way proceed to start RAW port!
    waitCond(s, &s->sess.pscSeen, 500u);
    checkIrisSmmuFault(s, "after_in_qbuf");
    if (s->sess.sessErr) {
        logf("[iris] SELFTEST FAIL: sessErr=0x%x after input qbuf\n", s->sess.sessErr);
        rc = -104;
        goto cleanup;
    }

    {
        uint32_t decW = (s->sess.psc.bitstreamRes >> 16) & 0xffffu;
        uint32_t decH = s->sess.psc.bitstreamRes & 0xffffu;
        if (decW == 0u || decH == 0u) { decW = 64u; decH = 64u; }
        uint32_t minOut = s->sess.psc.fwMinOutCount;
        if (minOut < 4u) minOut = 4u;
        if (minOut > kMaxTestOut) minOut = kMaxTestOut;
        uint32_t stride = 0u, scanline = 0u;
        uint32_t szRaw = calcLinearNv12Size(decW, decH, &stride, &scanline);
        uint32_t szDpb = calcUbwcNv12Size(decW, decH);
        logf("[iris] SELFTEST: psc=%u/%u res=%ux%u minOut=%u stride=%u scan=%u raw=%u dpb=%u\n",
             s->sess.pscSeen, s->sess.pscLast, decW, decH, minOut, stride, scanline, szRaw, szDpb);

        // 5b. Stock msm_vidc_process_streamon_output DRC flow:
        //     Request delayed release of old input internal buffers (keep mapped until cleanup!) ->
        //     allocate & queue new internal buffers for PSC params + set STAGE/PIPE!
        if (s->sess.pscSeen) {
            hfiReleaseBuf(s, sid, kHfiBufBin,     kHfiPortBitstream, 0u, bBin.iova,     bBin.size);
            hfiReleaseBuf(s, sid, kHfiBufComv,    kHfiPortBitstream, 0u, bComv.iova,    bComv.size);
            hfiReleaseBuf(s, sid, kHfiBufNonComv, kHfiPortBitstream, 0u, bNonComv.iova, bNonComv.size);
            hfiReleaseBuf(s, sid, kHfiBufLine,    kHfiPortBitstream, 0u, bLine.iova,    bLine.size);
            // Keep old buffers mapped until FW completes delayed release on START(RAW)/RESUME
            bBinOld = bBin; bComvOld = bComv; bNonComvOld = bNonComv; bLineOld = bLine;
            bzero(&bBin, sizeof(bBin)); bzero(&bComv, sizeof(bComv));
            bzero(&bNonComv, sizeof(bNonComv)); bzero(&bLine, sizeof(bLine));

            uint32_t szBin2     = calcH264BinSize(decW, decH);
            uint32_t szComv2    = calcH264ComvSize(decW, decH, minOut);
            uint32_t szNonComv2 = calcH264NonComvSize(decH);
            uint32_t szLine2    = calcH264LineSize(decW, decH, true);
            if (!allocDmaBuf(s, bBin,     szBin2,     false) ||
                !allocDmaBuf(s, bComv,    szComv2,    false) ||
                !allocDmaBuf(s, bNonComv, szNonComv2, false) ||
                !allocDmaBuf(s, bLine,    szLine2,    false)) {
                rc = -104;
                goto cleanup;
            }
            logf("[iris] SELFTEST: DRC re-alloc NS bufs bin=0x%x(%uK) comv=0x%x(%uK,n=%u) noncomv=0x%x(%uK) line=0x%x(%uK)\n",
                 bBin.iova, bBin.size >> 10, bComv.iova, bComv.size >> 10, minOut,
                 bNonComv.iova, bNonComv.size >> 10, bLine.iova, bLine.size >> 10);

            hfiQueueBuf(s, sid, kHfiBufBin,     kHfiPortBitstream, 0u, bBin.iova,     bBin.size,     0u, 0ull);
            hfiSendPropU32(s, sid, kHfiPropComvBufCount, kHfiPortBitstream, kHfiPayloadU32, minOut);
            hfiQueueBuf(s, sid, kHfiBufComv,    kHfiPortBitstream, 0u, bComv.iova,    bComv.size,    0u, 0ull);
            hfiQueueBuf(s, sid, kHfiBufNonComv, kHfiPortBitstream, 0u, bNonComv.iova, bNonComv.size, 0u, 0ull);
            hfiQueueBuf(s, sid, kHfiBufLine,    kHfiPortBitstream, 0u, bLine.iova,    bLine.size,    0u, 0ull);
            hfiSendPropU32(s, sid, kHfiPropStage, kHfiPortNone, kHfiPayloadU32, 2u);
            hfiSendPropU32(s, sid, kHfiPropPipe,  kHfiPortNone, kHfiPayloadU32, kIrisNumVppPipes);
            flushSfrAndDebug(s);
        }

        // 6. Configure RAW output port (OPB=1 split mode, linear NV12, stride/scanline - exact stock payload_info!)
        hfiSendPropU32(s, sid, kHfiPropOpbEnable,    kHfiPortRaw, kHfiPayloadU32, 1u);
        hfiSendPropU32(s, sid, kHfiPropColorFormat,  kHfiPortRaw, kHfiPayloadU32Enum, kHfiColorFmtNv12);
        {
            uint32_t stridePair[2] = { (stride << 16) | scanline, (stride << 16) | (scanline / 2u) };
            hfiSendSingle(s, sid, kHfiPropLinearStrideScan, kHfiHostFlagNone, kHfiPayloadU64,
                          kHfiPortRaw, stridePair, sizeof(stridePair));
        }

        // Subscribe RAW PSC & mirror PSC properties onto RAW port with exact payload_info types observed from FW!
        const uint32_t pscSub[10] = {
            kHfiModePsc,
            kHfiPropBitstreamRes, kHfiPropCropOffsets, kHfiPropCodedFrames,
            kHfiPropFwMinOutCount, kHfiPropPocType, kHfiPropProfile,
            kHfiPropLevel, kHfiPropSignalColorInfo, kHfiPropMaxReorderFrames
        };
        hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                      kHfiPayloadU32Array, kHfiPortRaw, pscSub, sizeof(pscSub));
        hfiSendPropU32(s, sid, kHfiPropBitstreamRes,     kHfiPortRaw, kHfiPayload32Packed, s->sess.psc.bitstreamRes);
        {
            uint32_t cropPair[2] = { s->sess.psc.cropOffsets[0], s->sess.psc.cropOffsets[1] };
            hfiSendSingle(s, sid, kHfiPropCropOffsets, kHfiHostFlagNone, kHfiPayloadU64,
                          kHfiPortRaw, cropPair, sizeof(cropPair));
        }
        hfiSendPropU32(s, sid, kHfiPropCodedFrames,      kHfiPortRaw, kHfiPayload32Packed, s->sess.psc.codedFrames);
        hfiSendPropU32(s, sid, kHfiPropFwMinOutCount,    kHfiPortRaw, kHfiPayloadU32,      s->sess.psc.fwMinOutCount);
        hfiSendPropU32(s, sid, kHfiPropPocType,          kHfiPortRaw, kHfiPayloadU32,      s->sess.psc.pocType);
        hfiSendPropU32(s, sid, kHfiPropProfile,          kHfiPortRaw, kHfiPayloadU32Enum,  s->sess.psc.profile);
        hfiSendPropU32(s, sid, kHfiPropLevel,            kHfiPortRaw, kHfiPayloadU32Enum,  s->sess.psc.level);
        hfiSendPropU32(s, sid, kHfiPropSignalColorInfo,  kHfiPortRaw, kHfiPayload32Packed, s->sess.psc.signalColorInfo);
        hfiSendPropU32(s, sid, kHfiPropMaxReorderFrames, kHfiPortRaw, kHfiPayload32Packed, s->sess.psc.maxReorderFrames);

        // Subscribe RAW output properties (NO 0x0300018b HFI_PROP_FENCE!)
        const uint32_t outPropSub[5] = {
            kHfiModeProperty,
            kHfiPropWorstCompRatio, kHfiPropWorstComplexFactor, kHfiPropPictureType,
            kHfiPropCabacSession
        };
        hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                      kHfiPayloadU32Array, kHfiPortRaw, outPropSub, sizeof(outPropSub));

        // 7. Allocate minOut x DPB (UBWC NV12) + minOut x RAW (linear NV12, pre-filled with 0xaa poison) in SID 0x1947 PIXEL CB!
        for (uint32_t i = 0; i < minOut; ++i) {
            if (!allocDmaBuf(s, bDpb[i], szDpb, true, 0x00u) ||
                !allocDmaBuf(s, bRaw[i], szRaw, true, 0xaau)) {
                rc = -105;
                goto cleanup;
            }
        }
        logf("[iris] SELFTEST: alloc PXL bufs dpb[0]=0x%x raw[0]=0x%x (x%u)\n",
             bDpb[0].iova, bRaw[0].iova, minOut);

        // 8. START(RAW) -> queue DPB & RAW buffers -> RESUME(DRC if PSC seen) -> DRAIN(BITSTREAM)
        if (!hfiSendSingle(s, sid, kHfiCmdStart, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                           kHfiPayloadNone, kHfiPortRaw, nullptr, 0u) ||
            !waitCond(s, &s->sess.startOutDone, 1000u)) {
            logf("[iris] SELFTEST FAIL: START(RAW) timeout/err (sessErr=0x%x)\n", s->sess.sessErr);
            rc = -106;
            goto cleanup;
        }
        for (uint32_t i = 0; i < minOut; ++i) {
            hfiQueueBuf(s, sid, kHfiBufDpb, kHfiPortRaw, i, bDpb[i].iova, bDpb[i].size, 0u, 0ull);
            hfiQueueBuf(s, sid, kHfiBufRaw, kHfiPortRaw, i, bRaw[i].iova, bRaw[i].size, 0u, 0ull);
        }
        if (s->sess.pscSeen) {
            uint32_t resumeWhat = kHfiCmdSettingsChange;
            hfiSendSingle(s, sid, kHfiCmdResume, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                          kHfiPayloadU32, kHfiPortBitstream, &resumeWhat, sizeof(resumeWhat));
            waitCond(s, &s->sess.resumeDone, 1000u);
            logf("[iris] SELFTEST: RESUME done=%u sessErr=0x%x lastErr=%d\n",
                 s->sess.resumeDone, s->sess.sessErr, s->lastErr);
            flushSfrAndDebug(s);
            if (!s->sess.resumeDone || s->sess.sessErr || s->lastErr != 0) {
                rc = -106;
                goto cleanup;
            }
        }
        hfiSendSingle(s, sid, kHfiCmdDrain,
                      kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                      kHfiPayloadNone, kHfiPortBitstream, nullptr, 0u);

        // 9. Wait for decoded RAW frame!
        waitCond(s, &s->sess.outBufDoneCnt, 2000u);
        checkIrisSmmuFault(s, "after_decode");
        flushSfrAndDebug(s);

        if (s->sess.outBufDoneCnt == 0u || s->sess.lastOutIndex >= minOut) {
            logf("[iris] SELFTEST FAIL: no RAW output (inDone=%u outDone=%u sessErr=0x%x drain=%u/%u)\n",
                 s->sess.inBufDoneCnt, s->sess.outBufDoneCnt, s->sess.sessErr,
                 s->sess.drainDone, s->sess.drainLast);
            rc = -107;
            goto cleanup;
        }

        // 10. Invalidate CPU cache & inspect decoded NV12 pixels!
        IrisDmaBuf &outB = bRaw[s->sess.lastOutIndex];
        cleanInvalToPoc(outB.va, outB.size);
        const uint8_t *yPlane  = outB.va;
        const uint8_t *uvPlane = outB.va + (size_t)stride * scanline;
        uint8_t y00 = yPlane[0];
        uint8_t yC  = yPlane[32u * stride + 32u];
        uint8_t y63 = yPlane[63u * stride + 63u];
        uint8_t u00 = uvPlane[0];
        uint8_t v00 = uvPlane[1];
        uint8_t uC  = uvPlane[16u * stride + 32u];
        uint8_t vC  = uvPlane[16u * stride + 33u];
        s->selftestY = yC;
        s->selftestU = uC;
        s->selftestV = vC;

        bool match = (yC >= 0x4eu && yC <= 0x54u) &&
                     (uC >= 0x57u && uC <= 0x5du) &&
                     (vC >= 0xedu && vC <= 0xf3u);
        logf("[iris] SELFTEST %s: idx=%u dsz=%u ts=%llu Y(00=%02x C=%02x 63=%02x) UV(00=%02x/%02x C=%02x/%02x) exp=(51,5a/f0)\n",
             match ? "PASS" : "PIXEL_MISMATCH",
             s->sess.lastOutIndex, s->sess.lastOutDataSize, (unsigned long long)s->sess.lastOutTs,
             y00, yC, y63, u00, v00, uC, vC);
        rc = match ? 1 : -108;
    }

cleanup:
    flushSfrAndDebug(s);
    if (s->sess.openDone) {
        if (s->sess.startOutDone) {
            hfiSendSingle(s, sid, kHfiCmdStop, kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                          kHfiPayloadNone, kHfiPortRaw, nullptr, 0u);
            waitCond(s, &s->sess.stopOutDone, 500u);
        }
        if (s->sess.startInDone) {
            hfiSendSingle(s, sid, kHfiCmdStop, kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                          kHfiPayloadNone, kHfiPortBitstream, nullptr, 0u);
            waitCond(s, &s->sess.stopInDone, 500u);
        }
        hfiSendSingle(s, sid, kHfiCmdClose, kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                      kHfiPayloadNone, kHfiPortNone, nullptr, 0u);
        waitCond(s, &s->sess.closeDone, 500u);
    }
    for (unsigned i = 0; i < kMaxTestOut; ++i) {
        freeDmaBuf(s, bRaw[i]);
        freeDmaBuf(s, bDpb[i]);
    }
    freeDmaBuf(s, bIn);
    freeDmaBuf(s, bLine);
    freeDmaBuf(s, bNonComv);
    freeDmaBuf(s, bComv);
    freeDmaBuf(s, bBin);
    freeDmaBuf(s, bLineOld);
    freeDmaBuf(s, bNonComvOld);
    freeDmaBuf(s, bComvOld);
    freeDmaBuf(s, bBinOld);
    freeDmaBuf(s, bPersist);
    s->nsNextIova  = kNsDynIovaBase;
    s->pxlNextIova = kPxlDynIovaBase;
    checkIrisSmmuFault(s, "selftest_end");
    s->selftestRc = rc;
    return rc;
}

int runStep1Gcc(IrisState *s) {
    s->stage = StRpmh;
    voteVideoRails(s);
    s->stage = StClocks;
    if (!enableGccAndProbeVideocc(s)) {
        logf("[iris] STEP1 WARN: gcc_video_ahb did not clear CLK_OFF\n");
        s->lastErr = -31;
        return -31;
    }
    logf("[iris] STEP1 OK: RPMH + GCC enabled, VideoCC probed\n");
    return 0;
}

int runStep2VideoCc(IrisState *s) {
    if (!s->vccW.va) { logf("[iris] STEP2 FAIL: run STEP1 first\n"); return -32; }
    if (!enableVideoCcClocksAndGdsc(s)) {
        logf("[iris] STEP2 FAIL: PLL0/GDSC/MVS0 clocks did not all come ON (stopping safely before vidc MMIO!)\n");
        s->lastErr = -32;
        return -32;
    }
    logf("[iris] STEP2 OK: VideoCC PLL0 + GDSCs + MVS0C/MVS0 clocks all ON!\n");
    return 0;
}

int runStep3Pas(IrisState *s) {
    if (!s->fwBuf || s->fwLen == 0u) { logf("[iris] STEP3 FAIL: fwBuf empty\n"); return -5; }
    s->stage = StPas;
    bool pasOk = loadAndAuthFirmware(s, s->fwBuf, s->fwLen);
    if (!pasOk) {
        s->lastErr = -5;
        return -5;
    }
    IOFreeData(s->fwBuf, 4u * 1024u * 1024u);
    s->fwBuf = nullptr;
    logf("[iris] STEP3 OK: PAS_AUTH_AND_RESET(9) succeeded!\n");
    return 0;
}

int runStep4PresetAndIrq(IrisState *s) {
    s->stage = StPreset;
    if (!mapWindow(s->vidcW, kVidcBase, kVidcSize)) {
        logf("[iris] STEP4 FAIL: map vidc 0x%llx\n", (unsigned long long)kVidcBase);
        s->lastErr = -6;
        return -6;
    }
    // Read-only probe of wrapper & cpu registers first (strictly NS-accessible registers only!)
    uint32_t pwrSt  = rd32(s->vidcW, kRegWrapCorePwrSt);
    uint32_t clkCfg = rd32(s->vidcW, kRegWrapCoreClkCfg);
    uint32_t imask  = rd32(s->vidcW, kRegWrapIntrMask);
    uint32_t cst0   = rd32(s->vidcW, kRegCtrlStatus);
    logf("[iris] STEP4 VIDC RO: pwrSt=%08x clkCfg=%08x imask=%08x cst=%08x\n",
         pwrSt, clkCfg, imask, cst0);

    // Stock cliffs_reg_preset_table (5 entries from msm_video.ko):
    wr32(s->vidcW, kRegWrapCoreClkCfg, clkCfg & ~0x11u);
    wr32(s->vidcW, 0x010830u, 0x33332222u);
    wr32(s->vidcW, 0x010834u, 0x44444444u);
    wr32(s->vidcW, 0x010838u, 0x00001022u);
    wr32(s->vidcW, 0x0a013cu, 0x00000099u);
    wr32(s->vidcW, kRegWrapIntrMask, imask & ~0x0cu);
    logf("[iris] STEP4 presets OK: imask=%08x->%08x\n", imask, rd32(s->vidcW, kRegWrapIntrMask));

    s->stage = StIrq;
    if (armcpu_spi_attach) {
        int irc = armcpu_spi_attach(kVidcGicIrq, false, irisIrqHandler, s, nullptr, nullptr);
        logf("[iris] STEP4 IRQ: armcpu_spi_attach(%u, level) rc=%d\n", kVidcGicIrq, irc);
    }
    return 0;
}

int runStep5BootAndHfi(IrisState *s) {
    if (!s->vidcW.va) { logf("[iris] STEP5 FAIL: run STEP4 first\n"); return -8; }
    s->stage = StBootFw;
    // Exact stock __boot_firmware_iris33 register sequence (note: NO write to 0x0a0058, DO write 0x0a0060 MMAP_ADDR)
    wr32(s->vidcW, kRegUcRegionAddr,  kUcRegionIova);
    wr32(s->vidcW, kRegUcRegionSize,  kUcRegionSize);
    wr32(s->vidcW, kRegQtblAddr,      kUcRegionIova);
    wr32(s->vidcW, kRegQtblInfo,      1u);
    wr32(s->vidcW, kRegMmapAddr,      kUcRegionIova + kMmapOffset);
    wr32(s->vidcW, kRegDevRegionAddr, kDevRegionIovaBase);
    wr32(s->vidcW, kRegDevRegionSize, kDevRegionSize);
    wr32(s->vidcW, kRegSfrAddr,       kUcRegionIova + kSfrOffset + 1u);
    wr32(s->vidcW, kRegCtrlInit,      1u);

    uint32_t cst = 0;
    bool bootOk = false;
    for (unsigned tries = 0; tries < 2000u; ++tries) {
        cst = rd32(s->vidcW, kRegCtrlStatus);
        if ((cst & 0xfeu) != 0u) {
            logf("[iris] S8 FAIL: CTRL_STATUS error=0x%08x init=0x%08x err18=0x%08x try=%u\n",
                 cst, rd32(s->vidcW, kRegCtrlInit), rd32(s->vidcW, kRegCpuCsErrCode), tries);
            break;
        }
        if (cst & 1u) {
            bootOk = true;
            break;
        }
        IODelay(100);
    }
    s->ctrlStatus = cst;
    checkIrisSmmuFault(s, "boot_fw");
    if (!bootOk) {
        flushSfrAndDebug(s);
        logf("[iris] S8 FAIL: boot_firmware timeout/err cst=0x%08x intr=%08x\n",
             cst, rd32(s->vidcW, kRegWrapIntrStat));
        s->lastErr = -8;
        return -8;
    }
    wr32(s->vidcW, kRegCpuCsH2xIntEn, 1u);
    wr32(s->vidcW, kRegCpuCsX2Rpmh,   0u);
    logf("[iris] S8 OK: VPU firmware booted! CTRL_STATUS=0x%08x\n", cst);

    s->stage = StHfiInit;
    IrisHfiHeader *hdr = reinterpret_cast<IrisHfiHeader *>(s->pktScratch);
    hfiInitHeader(hdr, 0u, s->headerId++);
    uint32_t v = kHfiVideoArchLx;
    hfiAppendPacket(hdr, kHfiCmdInit,
                    kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                    kHfiPayloadU32, kHfiPortNone, s->packetId++, &v, sizeof(v));
    const uint32_t ubwcProps[7][2] = {
        { kHfiPropUbwcMaxChannels, 8u },
        { kHfiPropUbwcMalLength,   32u },
        { kHfiPropUbwcHbb,         16u },
        { kHfiPropUbwcSwzl1,       0u },
        { kHfiPropUbwcSwzl2,       1u },
        { kHfiPropUbwcSwzl3,       1u },
        { kHfiPropUbwcBankSpread,  1u },
    };
    for (unsigned i = 0; i < 7u; ++i) {
        uint32_t pv = ubwcProps[i][1];
        hfiAppendPacket(hdr, ubwcProps[i][0], kHfiHostFlagNone,
                        kHfiPayloadU32, kHfiPortNone, s->packetId++, &pv, sizeof(pv));
    }
    if (!hfiQueueWrite(s, hdr, hdr->size)) {
        logf("[iris] S9 FAIL: hfiQueueWrite(SYS_INIT)\n");
        s->lastErr = -9;
        return -9;
    }
    logf("[iris] S9: sent HFI_CMD_INIT (%u B, %u pkts), waiting MSGQ...\n", hdr->size, hdr->num_packets);

    for (unsigned ms = 0; ms < 2000u && !s->hfiInitOk && s->lastErr == 0; ms += 10u) {
        processMsgQueue(s);
        if (s->hfiInitOk || s->lastErr != 0) break;
        IOSleep(10);
    }
    checkIrisSmmuFault(s, "sys_init");
    flushSfrAndDebug(s);
    if (!s->hfiInitOk) {
        logf("[iris] S9 FAIL: SYS_INIT timeout/err err=%d irqs=%u intr=%08x\n",
             s->lastErr, s->irqCount, s->lastIntrStatus);
        if (s->lastErr == 0) s->lastErr = -90;
        return s->lastErr;
    }

    hfiInitHeader(hdr, 0u, s->headerId++);
    hfiAppendPacket(hdr, kHfiPropImageVersion,
                    kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagGetProp,
                    kHfiPayloadNone, kHfiPortNone, s->packetId++, nullptr, 0u);
    if (hfiQueueWrite(s, hdr, hdr->size)) {
        for (unsigned ms = 0; ms < 1000u && !s->hfiVerOk; ms += 10u) {
            processMsgQueue(s);
            if (s->hfiVerOk) break;
            IOSleep(10);
        }
    }
    // Disable intra-frame power collapse so firmware keeps VCODEC powered continuously in SW GDSC mode
    hfiInitHeader(hdr, 0u, s->headerId++);
    uint32_t ifpcOff = 0u;
    hfiAppendPacket(hdr, kHfiPropIfpc, kHfiHostFlagNone,
                    kHfiPayloadU32, kHfiPortNone, s->packetId++, &ifpcOff, sizeof(ifpcOff));
    (void)hfiQueueWrite(s, hdr, hdr->size);

    // Enable firmware DBGQ logging: ERROR (0x08) | FATAL (0x10) only so 60fps streaming has zero debug overhead
    hfiInitHeader(hdr, 0u, s->headerId++);
    uint32_t dbgCfg = 0u;
    uint32_t dbgLvl = 0x18u; // HFI_DEBUG_MSG_ERROR | HFI_DEBUG_MSG_FATAL
    hfiAppendPacket(hdr, kHfiPropDebugConfig, kHfiHostFlagNone,
                    kHfiPayloadU32Enum, kHfiPortNone, s->packetId++, &dbgCfg, sizeof(dbgCfg));
    hfiAppendPacket(hdr, kHfiPropDebugLogLevel, kHfiHostFlagNone,
                    kHfiPayloadU32Enum, kHfiPortNone, s->packetId++, &dbgLvl, sizeof(dbgLvl));
    (void)hfiQueueWrite(s, hdr, hdr->size);

    flushSfrAndDebug(s);

    s->stage = StReady;
    logf("[iris] S10 READY! irqs=%u ver='%s'\n", s->irqCount, s->fwVersion[0] ? s->fwVersion : "-");
    return 0;
}

void irisWorkerThread(void *arg, wait_result_t) {
    (void)arg;

    // Wait 5s after boot so bsd_init finishes, the BootLog ring and the USB CDC
    // console are up, and ADSP/WPSS/UFS/OwnerData settle cleanly. The >64 KiB
    // IrisState allocation, both IOLocks and the firmware/SMMU/mailbox work all
    // run here in a normal kernel thread, never inside peridot_iris_probe(),
    // which bsd_init still calls from bsd_autoconf().
    IOSleep(5000);

    IrisState *s = reinterpret_cast<IrisState *>(IOMallocData(sizeof(IrisState)));
    if (!s) return;
    bzero(s, sizeof(IrisState));
    s->logLock = IOLockAlloc();
    s->hfiLock = IOLockAlloc();
    if (!s->logLock || !s->hfiLock) {
        if (s->logLock) IOLockFree(s->logLock);
        if (s->hfiLock) IOLockFree(s->hfiLock);
        IOFreeData(s, sizeof(IrisState));
        return;
    }
    gIris = s;

    logf("[iris] f393 on-demand worker start (SM8635 cliffs VPU30 vpu30_2v.mbn + PeridotIrisUserClient)\n");

    s->stage = StWaitFw;
    if (!loadFirmwareFile(&s->fwBuf, &s->fwLen)) {
        s->lastErr = -1;
        return;
    }

    peridot_qcom_wait_wpss_done(15000u);

    s->stage = StSmmu;
    if (!setupIrisSmmuAndQueues(s)) {
        s->lastErr = -4;
        if (s->fwBuf) {
            IOFreeData(s->fwBuf, 4u * 1024u * 1024u);
            s->fwBuf = nullptr;
            s->fwLen = 0u;
        }
        return;
    }

    __atomic_store_n(&s->armedReady, 1u, __ATOMIC_RELEASE);
    // Publish the IOService only after firmware + SMMU are armed so no user
    // client can reach a session before ARMED.
    if (void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name)) {
        peridot_iris_service_static_init();
        if (OSMetaClass::postModLoad(h) == 0) {
            peridot_iris_service_start();
        }
    }
    // Keep VPU30 powered off during early boot (matches stock Runtime PM; zero conflict with Display/GPU/ADSP boot!)
    logf("[iris] ARMED (on-demand ready, fw=%zuB). Press [V] or open PeridotIris IOUserClient!\n", s->fwLen);
}

int ensureIrisReady(IrisState *s) {
    if (s->stage == StReady) return 0;
    if (!s->smmuW.va) return -2;
    if (s->stepIdx < 1u) {
        int rc = runStep1Gcc(s);
        if (rc != 0) return rc;
        s->stepIdx = 1u;
    }
    if (s->stepIdx < 2u) {
        int rc = runStep2VideoCc(s);
        if (rc != 0) return rc;
        s->stepIdx = 2u;
    }
    if (s->stepIdx < 3u) {
        int rc = runStep3Pas(s);
        if (rc != 0) return rc;
        s->stepIdx = 3u;
    }
    if (s->stepIdx < 4u) {
        int rc = runStep4PresetAndIrq(s);
        if (rc != 0) return rc;
        s->stepIdx = 4u;
    }
    if (s->stepIdx < 5u) {
        int rc = runStep5BootAndHfi(s);
        if (rc != 0) return rc;
        s->stepIdx = 5u;
    }
    return (s->stage == StReady) ? 0 : -8;
}

void sleepIrqWakeableLocked(IrisState *s, uint32_t ms) {
    IOLockUnlock(s->hfiLock);
    assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&s->irqWakeEvt)),
                        THREAD_UNINT, ms, 1000u * NSEC_PER_USEC);
    thread_block(THREAD_CONTINUE_NULL);
    IOLockLock(s->hfiLock);
}

bool userSessionClosing(const IrisUserSession *us) {
    return __atomic_load_n(&us->closing, __ATOMIC_ACQUIRE) != 0u;
}

// Caller holds hfiLock. Returns a referenced session or nullptr if the id is
// unknown, owned by another client, or already closing.
IrisUserSession *acquireUserSessionLocked(IrisState *s, uint32_t sessionId, void *ownerTag) {
    IrisUserSession *us = findUserSessionById(s, sessionId);
    if (!us || us->ownerTag != ownerTag || userSessionClosing(us)) return nullptr;
    __atomic_fetch_add(&us->refCount, 1u, __ATOMIC_ACQ_REL);
    return us;
}

// Caller holds hfiLock. Drops one reference; frees the session once closing
// has been requested and the last holder is gone.
void releaseUserSessionLocked(IrisUserSession *us) {
    if (!us) return;
    if (__atomic_sub_fetch(&us->refCount, 1u, __ATOMIC_ACQ_REL) == 0u && userSessionClosing(us)) {
        IOFreeData(us, sizeof(IrisUserSession));
    }
}

bool waitUserCondLocked(IrisState *s, IrisUserSession *us, const volatile uint32_t *flag, uint32_t maxMs,
                        bool ignoreClosing = false) {
    for (uint32_t elapsed = 0u; elapsed < maxMs; elapsed += 2u) {
        if (!ignoreClosing && userSessionClosing(us)) return false;
        processMsgQueue(s);
        if (!ignoreClosing && userSessionClosing(us)) return false;
        if (*flag || us->sessErr || s->lastErr != 0) break;
        sleepIrqWakeableLocked(s, 2u);
    }
    if (!ignoreClosing && userSessionClosing(us)) return false;
    processMsgQueue(s);
    if (!ignoreClosing && userSessionClosing(us)) return false;
    return (*flag != 0u) && (us->sessErr == 0u) && (s->lastErr == 0);
}

int ensureIrisReadyLocked(IrisState *s) {
    if (s->stage == StReady) return 0;
    // Wait up to 5s for irisWorkerThread to finish S1 (firmware read) + S4 (SMMU setup)
    for (uint32_t ms = 0u; ms < 5000u && !__atomic_load_n(&s->armedReady, __ATOMIC_ACQUIRE); ms += 20u) {
        if (s->lastErr != 0) return s->lastErr;
        IOLockUnlock(s->hfiLock);
        IOSleep(20);
        IOLockLock(s->hfiLock);
    }
    if (!__atomic_load_n(&s->armedReady, __ATOMIC_ACQUIRE)) return -2;
    return ensureIrisReady(s);
}

void popCompletedFramesLocked(IrisUserSession *us, PeridotIrisSubmitOut *out) {
    out->numCompleted = 0u;
    while (us->compTail != us->compHead && out->numCompleted < PERIDOT_IRIS_MAX_BATCH_FRAMES) {
        out->frames[out->numCompleted++] = us->compRing[us->compTail];
        us->compTail = (us->compTail + 1u) % kUserCompletedCap;
    }
    out->inFlightInput  = us->inFlightInput;
    out->inFlightOutput = us->inFlightOutput;
    uint32_t w = (us->psc.bitstreamRes >> 16) & 0xffffu;
    uint32_t h = us->psc.bitstreamRes & 0xffffu;
    out->decodedWidth    = w ? w : us->initW;
    out->decodedHeight   = h ? h : us->initH;
    out->cropLeftTop     = us->psc.cropOffsets[0];
    out->cropRightBottom = us->psc.cropOffsets[1];
}

void destroyUserSessionLocked(IrisState *s, IrisUserSession *us) {
    if (!s || !us) return;
    // Exactly one caller wins teardown; concurrent CloseSession / clientDied
    // calls become no-ops instead of double-freeing the session.
    if (__atomic_exchange_n(&us->closing, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    __atomic_fetch_add(&us->refCount, 1u, __ATOMIC_ACQ_REL);
    uint32_t sid = us->sessionId;
    // The session stays in s->uSess during the HFI handshake so processMsgQueue()
    // can still route STOP/CLOSE replies, but acquireUserSessionLocked() rejects
    // it because closing == 1. It is unlinked only after teardown completes.
    if (us->openDone && s->stage == StReady && s->lastErr == 0) {
        if (us->startOutDone) {
            us->stopOutDone = 0u;
            hfiSendSingle(s, sid, kHfiCmdStop, kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                          kHfiPayloadNone, kHfiPortRaw, nullptr, 0u);
            waitUserCondLocked(s, us, &us->stopOutDone, 500u, true);
        }
        if (us->startInDone) {
            us->stopInDone = 0u;
            hfiSendSingle(s, sid, kHfiCmdStop, kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                          kHfiPayloadNone, kHfiPortBitstream, nullptr, 0u);
            waitUserCondLocked(s, us, &us->stopInDone, 500u, true);
        }
        us->closeDone = 0u;
        hfiSendSingle(s, sid, kHfiCmdClose, kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                      kHfiPayloadNone, kHfiPortNone, nullptr, 0u);
        waitUserCondLocked(s, us, &us->closeDone, 500u, true);
    }

    for (uint32_t i = 0u; i < PERIDOT_IRIS_MAX_OUT_SLOTS; ++i) {
        IrisUserOutSlot &sl = us->outSlots[i];
        if (sl.mapped && sl.iova && sl.size) {
            smmuUnmapRange(s, true, sl.iova, sl.size);
        }
        if (sl.kmap) sl.kmap->release();
        if (sl.desc) {
            sl.desc->complete(kIODirectionInOut);
            sl.desc->release();
        }
        bzero(&sl, sizeof(sl));
        freeDmaBuf(s, us->dpbBufs[i]);
    }
    for (uint32_t i = 0u; i < kUserInSlots; ++i) {
        freeDmaBuf(s, us->inBufs[i]);
    }
    freeDmaBuf(s, us->bLine);
    freeDmaBuf(s, us->bNonComv);
    freeDmaBuf(s, us->bComv);
    freeDmaBuf(s, us->bBin);
    freeDmaBuf(s, us->bLineOld);
    freeDmaBuf(s, us->bNonComvOld);
    freeDmaBuf(s, us->bComvOld);
    freeDmaBuf(s, us->bBinOld);
    freeDmaBuf(s, us->bPersist);
    if (us->lastIdrBuf && us->lastIdrCap > 0u) {
        IOFreeData(us->lastIdrBuf, us->lastIdrCap);
        us->lastIdrBuf = nullptr;
        us->lastIdrCap = 0u;
        us->lastIdrLen = 0u;
    }

    uint32_t idx = us->slotIdx;
    if (idx < kUserMaxSessions && s->uSess[idx] == us) {
        s->uSess[idx] = nullptr;
    }
    if (s->activeUserSessions > 0u) {
        s->activeUserSessions = s->activeUserSessions - 1u;
    }
    checkIrisSmmuFault(s, "uc_close");
    logf("[iris] UC close sess=0x%x sub=%u inD=%u outD=%u (active=%u totalHw=%llu)\n",
         sid, us->inSubCnt, us->inDoneCnt, us->outDoneCnt,
         s->activeUserSessions, (unsigned long long)s->totalHwFrames);
    releaseUserSessionLocked(us);
}

int32_t userStartRawAfterPscLocked(IrisState *s, IrisUserSession *us) {
    if (userSessionClosing(us)) return PeridotIrisErrBadArg;
    uint32_t sid = us->sessionId;
    uint32_t decW = (us->psc.bitstreamRes >> 16) & 0xffffu;
    uint32_t decH = us->psc.bitstreamRes & 0xffffu;
    if (decW == 0u || decH == 0u) { decW = us->initW; decH = us->initH; }
    uint32_t minOut = us->psc.fwMinOutCount;
    if (minOut < 4u) minOut = 4u;
    if (minOut > PERIDOT_IRIS_MAX_OUT_SLOTS) minOut = PERIDOT_IRIS_MAX_OUT_SLOTS;

    uint32_t reqStride = 0u, reqScan = 0u;
    uint32_t reqRawSz = calcLinearNv12Size(decW, decH, &reqStride, &reqScan);
    if (us->regOutCount < minOut || us->regStrideY < reqStride ||
        us->regScanlinesY < reqScan || us->regBufSize < reqRawSz) {
        logf("[iris] UC PSC needReinit: dec=%ux%u minOut=%u reg=%ux%u(cnt=%u sz=%u)\n",
             decW, decH, minOut, us->regStrideY, us->regScanlinesY, us->regOutCount, us->regBufSize);
        us->needReinit = true;
        return PeridotIrisStatusNeedReinit;
    }

    uint32_t dpbCnt = minOut + 4u;
    if (dpbCnt > PERIDOT_IRIS_MAX_OUT_SLOTS) dpbCnt = PERIDOT_IRIS_MAX_OUT_SLOTS;

    // 1. Reuse init NS internal buffers when resolution & COMV capacity already suffice;
    //    otherwise wait for all 4 RELEASE_DONE ACKs before queuing resized buffers!
    const bool reuseInt = (decW <= us->initW && decH <= us->initH && dpbCnt <= us->comvCap &&
                           us->bBin.iova && us->bComv.iova && us->bNonComv.iova && us->bLine.iova);
    if (!reuseInt) {
        us->relBufDoneCnt = 0u;
        hfiReleaseBuf(s, sid, kHfiBufBin,     kHfiPortBitstream, 0u, us->bBin.iova,     us->bBin.size);
        hfiReleaseBuf(s, sid, kHfiBufComv,    kHfiPortBitstream, 0u, us->bComv.iova,    us->bComv.size);
        hfiReleaseBuf(s, sid, kHfiBufNonComv, kHfiPortBitstream, 0u, us->bNonComv.iova, us->bNonComv.size);
        hfiReleaseBuf(s, sid, kHfiBufLine,    kHfiPortBitstream, 0u, us->bLine.iova,    us->bLine.size);
        for (uint32_t ms = 0u; ms < 50u && us->relBufDoneCnt < 4u && !us->sessErr && s->lastErr == 0; ms += 2u) {
            if (userSessionClosing(us)) return PeridotIrisErrBadArg;
            processMsgQueue(s);
            if (userSessionClosing(us)) return PeridotIrisErrBadArg;
            if (us->relBufDoneCnt >= 4u) break;
            sleepIrqWakeableLocked(s, 2u);
            if (userSessionClosing(us)) return PeridotIrisErrBadArg;
        }
        if (userSessionClosing(us)) return PeridotIrisErrBadArg;
        logf("[iris] UC sess=0x%x PSC relDone=%u/4\n", sid, us->relBufDoneCnt);
        us->bBinOld = us->bBin; us->bComvOld = us->bComv; us->bNonComvOld = us->bNonComv; us->bLineOld = us->bLine;
        bzero(&us->bBin, sizeof(us->bBin)); bzero(&us->bComv, sizeof(us->bComv));
        bzero(&us->bNonComv, sizeof(us->bNonComv)); bzero(&us->bLine, sizeof(us->bLine));

        uint32_t szBin     = calcH264BinSize(decW, decH);
        uint32_t szComv    = calcH264ComvSize(decW, decH, dpbCnt);
        uint32_t szNonComv = calcH264NonComvSize(decH);
        uint32_t szLine    = calcH264LineSize(decW, decH, true);
        if (!allocDmaBufAt(s, us->bBin,     szBin,     false, us->nsCursor, us->nsLimit) ||
            !allocDmaBufAt(s, us->bComv,    szComv,    false, us->nsCursor, us->nsLimit) ||
            !allocDmaBufAt(s, us->bNonComv, szNonComv, false, us->nsCursor, us->nsLimit) ||
            !allocDmaBufAt(s, us->bLine,    szLine,    false, us->nsCursor, us->nsLimit)) {
            return PeridotIrisErrHw;
        }

        hfiQueueBuf(s, sid, kHfiBufBin,     kHfiPortBitstream, 0u, us->bBin.iova,     us->bBin.size,     0u, 0ull);
        hfiSendPropU32(s, sid, kHfiPropComvBufCount, kHfiPortBitstream, kHfiPayloadU32, dpbCnt);
        hfiQueueBuf(s, sid, kHfiBufComv,    kHfiPortBitstream, 0u, us->bComv.iova,    us->bComv.size,    0u, 0ull);
        hfiQueueBuf(s, sid, kHfiBufNonComv, kHfiPortBitstream, 0u, us->bNonComv.iova, us->bNonComv.size, 0u, 0ull);
        hfiQueueBuf(s, sid, kHfiBufLine,    kHfiPortBitstream, 0u, us->bLine.iova,    us->bLine.size,    0u, 0ull);
        us->comvCap = dpbCnt;
    }
    hfiSendPropU32(s, sid, kHfiPropStage, kHfiPortNone, kHfiPayloadU32, 2u);
    hfiSendPropU32(s, sid, kHfiPropPipe,  kHfiPortNone, kHfiPayloadU32, kIrisNumVppPipes);

    // 2. Configure RAW output port (use exact caller-registered IOSurface stride/scanline!)
    hfiSendPropU32(s, sid, kHfiPropOpbEnable,   kHfiPortRaw, kHfiPayloadU32, 1u);
    hfiSendPropU32(s, sid, kHfiPropColorFormat, kHfiPortRaw, kHfiPayloadU32Enum, kHfiColorFmtNv12);
    {
        uint32_t sp[2] = {
            (us->regStrideY << 16) | us->regScanlinesY,
            (us->regStrideY << 16) | (us->regScanlinesY / 2u)
        };
        hfiSendSingle(s, sid, kHfiPropLinearStrideScan, kHfiHostFlagNone, kHfiPayloadU64,
                      kHfiPortRaw, sp, sizeof(sp));
    }

    // Align RAW PSC subscribe + mirror strictly with Linux mainline iris_hfi_gen2_command.c L969-1045!
    const uint32_t pscSub[11] = {
        kHfiModePsc,
        kHfiPropBitstreamRes, kHfiPropCropOffsets, kHfiPropCodedFrames,
        kHfiPropBitDepth, kHfiPropFwMinOutCount, kHfiPropPocType,
        kHfiPropSignalColorInfo, kHfiPropProfile, kHfiPropLevel,
        kHfiPropMaxReorderFrames
    };
    hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                  kHfiPayloadU32Array, kHfiPortRaw, pscSub, sizeof(pscSub));
    hfiSendPropU32(s, sid, kHfiPropBitstreamRes,     kHfiPortRaw, kHfiPayload32Packed, us->psc.bitstreamRes);
    hfiSendPropU64Pair(s, sid, kHfiPropCropOffsets,  kHfiPortRaw, us->psc.cropOffsets[0], us->psc.cropOffsets[1]);
    hfiSendPropU32(s, sid, kHfiPropCodedFrames,      kHfiPortRaw, kHfiPayload32Packed, us->psc.codedFrames);
    hfiSendPropU32(s, sid, kHfiPropBitDepth,         kHfiPortRaw, kHfiPayloadU32,      us->psc.bitDepth ? us->psc.bitDepth : kHfiBitDepth8);
    hfiSendPropU32(s, sid, kHfiPropFwMinOutCount,    kHfiPortRaw, kHfiPayloadU32,      us->psc.fwMinOutCount);
    hfiSendPropU32(s, sid, kHfiPropPocType,          kHfiPortRaw, kHfiPayloadU32,      us->psc.pocType);
    hfiSendPropU32(s, sid, kHfiPropSignalColorInfo,  kHfiPortRaw, kHfiPayload32Packed, us->psc.signalColorInfo);
    hfiSendPropU32(s, sid, kHfiPropProfile,          kHfiPortRaw, kHfiPayloadU32Enum,  us->psc.profile);
    hfiSendPropU32(s, sid, kHfiPropLevel,            kHfiPortRaw, kHfiPayloadU32Enum,  us->psc.level);
    hfiSendPropU32(s, sid, kHfiPropMaxReorderFrames, kHfiPortRaw, kHfiPayload32Packed, us->psc.maxReorderFrames);

    // Output properties (strictly NO 0x0300018b Android Fence!)
    const uint32_t outPropSub[5] = {
        kHfiModeProperty,
        kHfiPropWorstCompRatio, kHfiPropWorstComplexFactor, kHfiPropPictureType,
        kHfiPropCabacSession
    };
    hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                  kHfiPayloadU32Array, kHfiPortRaw, outPropSub, sizeof(outPropSub));

    // 3. Allocate dpbCnt x DPB (UBWC NV12) in session PXL IOVA partition
    uint32_t szDpb = calcUbwcNv12Size(decW, decH);
    for (uint32_t i = 0u; i < dpbCnt; ++i) {
        if (!allocDmaBufAt(s, us->dpbBufs[i], szDpb, true, us->pxlCursor, us->pxlLimit)) {
            return PeridotIrisErrHw;
        }
    }
    us->dpbCount = dpbCnt;

    // 4. START(RAW) -> Queue all DPB + registered user RAW IOSurface slots -> RESUME(PSC)!
    us->startOutDone = 0u;
    if (!hfiSendSingle(s, sid, kHfiCmdStart, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                       kHfiPayloadNone, kHfiPortRaw, nullptr, 0u) ||
        !waitUserCondLocked(s, us, &us->startOutDone, 1000u)) {
        logf("[iris] UC sess=0x%x START(RAW) fail err=0x%x\n", sid, us->sessErr);
        return PeridotIrisErrHw;
    }
    for (uint32_t i = 0u; i < dpbCnt; ++i) {
        hfiQueueBuf(s, sid, kHfiBufDpb, kHfiPortRaw, i, us->dpbBufs[i].iova, us->dpbBufs[i].size, 0u, 0ull);
    }
    for (uint32_t i = 0u; i < PERIDOT_IRIS_MAX_OUT_SLOTS; ++i) {
        IrisUserOutSlot &sl = us->outSlots[i];
        if (sl.mapped && !sl.inFlight) {
            if (hfiQueueBuf(s, sid, kHfiBufRaw, kHfiPortRaw, i, sl.iova, sl.size, 0u, 0ull)) {
                sl.inFlight = true;
                us->inFlightOutput++;
            }
        }
    }

    us->resumeDone = 0u;
    uint32_t resumeWhat = kHfiCmdSettingsChange;
    if (!hfiSendSingle(s, sid, kHfiCmdResume, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                       kHfiPayloadU32, kHfiPortBitstream, &resumeWhat, sizeof(resumeWhat)) ||
        !waitUserCondLocked(s, us, &us->resumeDone, 1000u)) {
        logf("[iris] UC sess=0x%x RESUME(PSC) fail err=0x%x\n", sid, us->sessErr);
        flushSfrAndDebug(s);
        return PeridotIrisErrHw;
    }

    us->pscSeen = 0u;
    us->rawStarted = true;
    logf("[iris] UC sess=0x%x STREAMING! dec=%ux%u minOut=%u dpb=%uK raw=%uK(x%u) reusedInt=%u prof=0x%x lvl=0x%x poc=%u mr=0x%x\n",
         sid, decW, decH, minOut, szDpb >> 10, us->regBufSize >> 10, us->regOutCount,
         reuseInt ? 1u : 0u, us->psc.profile, us->psc.level, us->psc.pocType, us->psc.maxReorderFrames);
    return PeridotIrisOk;
}

} // namespace

extern "C" void peridot_iris_uc_get_info(PeridotIrisInfoOut *out) {
    if (!out) return;
    bzero(out, sizeof(*out));
    out->abiVersion = PERIDOT_IRIS_ABI_VERSION;
    IrisState *s = gIris;
    if (!s) return;
    out->stage          = s->stage;
    out->ready          = (__atomic_load_n(&s->armedReady, __ATOMIC_ACQUIRE) != 0u && s->lastErr == 0) ? 1u : 0u;
    out->activeSessions = s->activeUserSessions;
    out->decodedFrames  = __atomic_load_n(&s->totalHwFrames, __ATOMIC_ACQUIRE);
    out->smmuFsrNs      = s->smmuLastFsr;
    out->smmuFsrPxl     = s->smmuPxlLastFsr;
    strlcpy(out->fwVersion, s->fwVersion[0] ? s->fwVersion : "armed", sizeof(out->fwVersion));
}

extern "C" int32_t peridot_iris_uc_open_session(void *ownerTag, const PeridotIrisOpenIn *in, PeridotIrisOpenOut *out) {
    if (!in || !out) return PeridotIrisErrBadArg;
    bzero(out, sizeof(*out));
    IrisState *s = gIris;
    if (!s || !s->hfiLock) { out->status = PeridotIrisErrNotReady; return out->status; }
    if (in->codec != PeridotIrisCodecAvc || in->width < 64u || in->height < 64u ||
        in->width > 4096u || in->height > 2304u) {
        out->status = PeridotIrisErrBadArg;
        return out->status;
    }

    IOLockLock(s->hfiLock);
    int rdy = ensureIrisReadyLocked(s);
    if (rdy != 0) {
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrNotReady;
        return out->status;
    }

    int freeIdx = -1;
    for (uint32_t i = 0u; i < kUserMaxSessions; ++i) {
        if (!s->uSess[i]) { freeIdx = (int)i; break; }
    }
    if (freeIdx < 0) {
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrNoSlot;
        return out->status;
    }

    IrisUserSession *us = reinterpret_cast<IrisUserSession *>(IOMallocData(sizeof(IrisUserSession)));
    if (!us) {
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrNoSlot;
        return out->status;
    }
    bzero(us, sizeof(*us));
    if (s->nextSessionId < 0x1001u) s->nextSessionId = 0x1001u;
    uint32_t sid = s->nextSessionId++;
    us->inUse     = true;
    us->slotIdx   = (uint32_t)freeIdx;
    us->sessionId = sid;
    us->ownerTag  = ownerTag;
    us->codec     = in->codec;
    us->initW     = alignUp32(in->width, 16u);
    us->initH     = alignUp32(in->height, 16u);
    us->nsCursor  = kUserNsBase + us->slotIdx * kUserNsStride;
    us->nsLimit   = us->nsCursor + kUserNsStride;
    us->pxlCursor = kUserPxlBase + us->slotIdx * kUserPxlStride;
    us->pxlLimit  = us->pxlCursor + kUserPxlStride;
    us->refCount  = 1u; // reference held by this call until it returns
    us->closing   = 0u;

    s->uSess[us->slotIdx] = us;
    s->activeUserSessions = s->activeUserSessions + 1u;

    // 1. HFI_CMD_OPEN
    if (!hfiSendSingle(s, 0u, kHfiCmdOpen, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                       kHfiPayloadU32, kHfiPortNone, &sid, sizeof(sid)) ||
        !waitUserCondLocked(s, us, &us->openDone, 1000u)) {
        logf("[iris] UC OPEN fail sess=0x%x err=0x%x\n", sid, us->sessErr);
        destroyUserSessionLocked(s, us);
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrHw;
        return out->status;
    }

    // 2. Initial codec & bitstream properties (fwMinOutCount=4 forces clean PSC on first IDR!)
    hfiSendPropU32(s, sid, kHfiPropCodec,            kHfiPortNone,      kHfiPayloadU32Enum, kHfiCodecDecodeAvc);
    hfiSendPropU32(s, sid, kHfiPropDecDefaultHeader,     kHfiPortBitstream, kHfiPayloadU32,      0u);
    hfiSendPropU32(s, sid, kHfiPropDecStartFromRapFrame, kHfiPortBitstream, kHfiPayloadU32,      1u);
    hfiSendPropU32(s, sid, kHfiPropStage,                kHfiPortNone,      kHfiPayloadU32,      2u);
    hfiSendPropU32(s, sid, kHfiPropPipe,                 kHfiPortNone,      kHfiPayloadU32,      kIrisNumVppPipes);

    us->psc.bitstreamRes    = (us->initW << 16) | us->initH;
    us->psc.codedFrames     = 1u;
    us->psc.bitDepth        = kHfiBitDepth8;
    us->psc.fwMinOutCount   = 4u;
    hfiSendPropU32(s, sid, kHfiPropBitstreamRes,         kHfiPortBitstream, kHfiPayload32Packed, us->psc.bitstreamRes);
    hfiSendPropU64Pair(s, sid, kHfiPropCropOffsets,      kHfiPortBitstream, 0u, 0u);
    hfiSendPropU32(s, sid, kHfiPropCodedFrames,          kHfiPortBitstream, kHfiPayload32Packed, 1u);
    hfiSendPropU32(s, sid, kHfiPropBitDepth,             kHfiPortBitstream, kHfiPayloadU32,      kHfiBitDepth8);
    hfiSendPropU32(s, sid, kHfiPropFwMinOutCount,        kHfiPortBitstream, kHfiPayloadU32,      4u);
    hfiSendPropU32(s, sid, kHfiPropPocType,              kHfiPortBitstream, kHfiPayloadU32,      0u);
    hfiSendPropU32(s, sid, kHfiPropSignalColorInfo,      kHfiPortBitstream, kHfiPayload32Packed, 0u);
    hfiSendPropU32(s, sid, kHfiPropMaxReorderFrames,     kHfiPortBitstream, kHfiPayload32Packed, 0u);

    // 3. Allocate PERSIST + initial NS internal buffers (sized for reuse across PSC) + BITSTREAM ring
    uint32_t initComvCap = (us->initW * us->initH > 1920u * 1088u) ? 10u : 20u;
    us->comvCap = initComvCap;
    uint32_t szPersist = calcH264PersistSize();
    uint32_t szBin     = calcH264BinSize(us->initW, us->initH);
    uint32_t szComv    = calcH264ComvSize(us->initW, us->initH, initComvCap);
    uint32_t szNonComv = calcH264NonComvSize(us->initH);
    uint32_t szLine    = calcH264LineSize(us->initW, us->initH, true);
    uint32_t inSlotSz  = (us->initW * us->initH > 1920u * 1088u) ? (2u * 1024u * 1024u) : (1024u * 1024u);

    bool okAlloc =
        allocDmaBufAt(s, us->bPersist, szPersist, false, us->nsCursor, us->nsLimit) &&
        allocDmaBufAt(s, us->bBin,     szBin,     false, us->nsCursor, us->nsLimit) &&
        allocDmaBufAt(s, us->bComv,    szComv,    false, us->nsCursor, us->nsLimit) &&
        allocDmaBufAt(s, us->bNonComv, szNonComv, false, us->nsCursor, us->nsLimit) &&
        allocDmaBufAt(s, us->bLine,    szLine,    false, us->nsCursor, us->nsLimit);
    for (uint32_t i = 0u; okAlloc && i < kUserInSlots; ++i) {
        okAlloc = allocDmaBufAt(s, us->inBufs[i], inSlotSz, false, us->nsCursor, us->nsLimit);
    }
    if (!okAlloc) {
        destroyUserSessionLocked(s, us);
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrHw;
        return out->status;
    }

    hfiQueueBuf(s, sid, kHfiBufPersist, kHfiPortNone,      0u, us->bPersist.iova, us->bPersist.size, 0u, 0ull);
    hfiQueueBuf(s, sid, kHfiBufBin,     kHfiPortBitstream, 0u, us->bBin.iova,     us->bBin.size,     0u, 0ull);
    hfiSendPropU32(s, sid, kHfiPropComvBufCount, kHfiPortBitstream, kHfiPayloadU32, initComvCap);
    hfiQueueBuf(s, sid, kHfiBufComv,    kHfiPortBitstream, 0u, us->bComv.iova,    us->bComv.size,    0u, 0ull);
    hfiQueueBuf(s, sid, kHfiBufNonComv, kHfiPortBitstream, 0u, us->bNonComv.iova, us->bNonComv.size, 0u, 0ull);
    hfiQueueBuf(s, sid, kHfiBufLine,    kHfiPortBitstream, 0u, us->bLine.iova,    us->bLine.size,    0u, 0ull);

    const uint32_t pscSub[11] = {
        kHfiModePsc,
        kHfiPropBitstreamRes, kHfiPropCropOffsets, kHfiPropCodedFrames,
        kHfiPropBitDepth, kHfiPropFwMinOutCount, kHfiPropPocType,
        kHfiPropSignalColorInfo, kHfiPropProfile, kHfiPropLevel,
        kHfiPropMaxReorderFrames
    };
    const uint32_t inPropSub[2] = { kHfiModeProperty, kHfiPropNoOutput };
    hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                  kHfiPayloadU32Array, kHfiPortBitstream, pscSub, sizeof(pscSub));
    hfiSendSingle(s, sid, kHfiCmdSubscribeMode, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                  kHfiPayloadU32Array, kHfiPortBitstream, inPropSub, sizeof(inPropSub));

    if (!hfiSendSingle(s, sid, kHfiCmdStart, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                       kHfiPayloadNone, kHfiPortBitstream, nullptr, 0u) ||
        !waitUserCondLocked(s, us, &us->startInDone, 1000u)) {
        logf("[iris] UC START(BITSTREAM) fail sess=0x%x err=0x%x\n", sid, us->sessErr);
        destroyUserSessionLocked(s, us);
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrHw;
        return out->status;
    }

    uint32_t strideY = 0u, scanlinesY = 0u;
    uint32_t outSz = calcLinearNv12Size(us->initW, us->initH, &strideY, &scanlinesY);
    out->sessionId     = sid;
    out->alignedWidth  = strideY;
    out->alignedHeight = scanlinesY;
    out->strideY       = strideY;
    out->scanlinesY    = scanlinesY;
    out->outputBufSize = outSz;
    out->minOutCount   = 20u; // covers H.264 max DPB 18 + 2 render headroom (<= PERIDOT_IRIS_MAX_OUT_SLOTS=24)
    out->status        = PeridotIrisOk;

    logf("[iris] UC open OK sess=0x%x %ux%u (stride=%u scan=%u sz=%uK)\n",
         sid, in->width, in->height, strideY, scanlinesY, outSz >> 10);
    releaseUserSessionLocked(us);
    IOLockUnlock(s->hfiLock);
    return PeridotIrisOk;
}

extern "C" int32_t peridot_iris_uc_register_output(void *ownerTag, task_t clientTask, const PeridotIrisRegOutIn *in) {
    if (!in || !clientTask || in->slotId >= PERIDOT_IRIS_MAX_OUT_SLOTS ||
        in->userAddr == 0ull || (in->userAddr & 0xfffu) != 0u || in->bufSize < 4096u || in->bufSize > 32u * 1024u * 1024u) {
        return PeridotIrisErrBadArg;
    }
    IrisState *s = gIris;
    if (!s || !s->hfiLock) return PeridotIrisErrNotReady;

    IOLockLock(s->hfiLock);
    IrisUserSession *us = acquireUserSessionLocked(s, in->sessionId, ownerTag);
    if (!us) {
        IOLockUnlock(s->hfiLock);
        return PeridotIrisErrBadArg;
    }
    IrisUserOutSlot &sl = us->outSlots[in->slotId];
    if (sl.mapped) {
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        return PeridotIrisErrBadArg;
    }
    uint32_t alignedSize = alignUp32(in->bufSize, 4096u);
    if (us->pxlCursor + alignedSize > us->pxlLimit) {
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        return PeridotIrisErrNoSlot;
    }

    IOMemoryDescriptor *desc = IOMemoryDescriptor::withAddressRange(
        (mach_vm_address_t)in->userAddr, (mach_vm_size_t)alignedSize,
        kIODirectionInOut, clientTask);
    if (!desc || desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (desc) desc->release();
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        return PeridotIrisErrVm;
    }
    IOMemoryMap *kmap = desc->map();
    uint32_t iova = us->pxlCursor;
    // A failed kernel mapping must never be cached as a null kva: later cache
    // maintenance would dereference it.
    if (!kmap || kmap->getVirtualAddress() == 0) {
        if (kmap) kmap->release();
        desc->complete(kIODirectionInOut);
        desc->release();
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        return PeridotIrisErrVm;
    }
    if (!smmuMapDescriptor(s, true, iova, desc, alignedSize)) {
        kmap->release();
        desc->complete(kIODirectionInOut);
        desc->release();
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        return PeridotIrisErrHw;
    }
    us->pxlCursor += alignedSize + 4096u;
    sl.mapped     = true;
    sl.inFlight   = false;
    sl.desc       = desc;
    sl.kmap       = kmap;
    sl.kva        = reinterpret_cast<uint8_t *>(kmap->getVirtualAddress());
    sl.iova       = iova;
    sl.size       = alignedSize;
    sl.strideY    = in->strideY;
    sl.scanlinesY = in->scanlinesY;

    // Flush dirty CPU cache lines from userspace IOSurface init (e.g. memset 0x10/0x80)
    // BEFORE VPU30 non-coherent DMA writes decoded NV12 pixels, so dc civac on completion
    // cannot write stale gray/black cache lines back over the first frames.
    if (sl.kva) {
        cleanInvalToPoc(sl.kva, sl.size);
    }

    if (us->regOutCount == 0u) {
        us->regStrideY    = in->strideY;
        us->regScanlinesY = in->scanlinesY;
        us->regBufSize    = alignedSize;
    }
    us->regOutCount++;

    // If RAW port is already running, queue this output slot right away
    if (us->rawStarted && hfiQueueBuf(s, us->sessionId, kHfiBufRaw, kHfiPortRaw, in->slotId, sl.iova, sl.size, 0u, 0ull)) {
        sl.inFlight = true;
        us->inFlightOutput++;
    }
    releaseUserSessionLocked(us);
    IOLockUnlock(s->hfiLock);
    return PeridotIrisOk;
}

extern "C" int32_t peridot_iris_uc_submit_and_poll(void *ownerTag, task_t clientTask,
                                                   const PeridotIrisSubmitIn *in, PeridotIrisSubmitOut *out) {
    if (!in || !out) return PeridotIrisErrBadArg;
    bzero(out, sizeof(*out));
    IrisState *s = gIris;
    if (!s || !s->hfiLock) { out->status = PeridotIrisErrNotReady; return out->status; }

    IOLockLock(s->hfiLock);
    IrisUserSession *us = acquireUserSessionLocked(s, in->sessionId, ownerTag);
    if (!us) {
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrBadArg;
        return out->status;
    }
    auto fail = [&](int32_t st) -> int32_t {
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        out->status = st;
        return st;
    };
    if (us->sessErr || s->lastErr != 0) {
        return fail(PeridotIrisErrHw);
    }
    if (us->needReinit) {
        return fail(PeridotIrisStatusNeedReinit);
    }

    processMsgQueue(s);
    if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);
    if (us->rawStarted && us->pscSeen && us->sessErr == 0u && s->lastErr == 0) {
        us->pscSeen = 0u;
        uint32_t nW = (us->psc.bitstreamRes >> 16) & 0xffffu;
        uint32_t nH = us->psc.bitstreamRes & 0xffffu;
        uint32_t nMin = us->psc.fwMinOutCount ? us->psc.fwMinOutCount : 4u;
        uint32_t rSt = 0u, rSc = 0u;
        uint32_t rSz = calcLinearNv12Size(nW ? nW : us->initW, nH ? nH : us->initH, &rSt, &rSc);
        logf("[iris] UC 2nd-PSC sess=0x%x cnt=%u dec=%ux%u minOut=%u\n",
             us->sessionId, us->pscCount, nW, nH, nMin);
        if (us->regOutCount < nMin || us->regStrideY < rSt || us->regScanlinesY < rSc || us->regBufSize < rSz) {
            us->needReinit = true;
            popCompletedFramesLocked(us, out);
            return fail(PeridotIrisStatusNeedReinit);
        }
        us->resumeDone = 0u;
        uint32_t resumeWhat = kHfiCmdSettingsChange;
        hfiSendSingle(s, us->sessionId, kHfiCmdResume, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                      kHfiPayloadU32, kHfiPortBitstream, &resumeWhat, sizeof(resumeWhat));
        waitUserCondLocked(s, us, &us->resumeDone, 500u);
        if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);
    }
    if (us->rawStarted && us->sessErr == 0u && s->lastErr == 0) {
        uint32_t dpbMask = us->dpbPendingRequeue;
        us->dpbPendingRequeue = 0u;
        for (uint32_t i = 0u; i < us->dpbCount && i < 32u && dpbMask != 0u; ++i) {
            if ((dpbMask & (1u << i)) && us->dpbBufs[i].iova) {
                hfiQueueBuf(s, us->sessionId, kHfiBufDpb, kHfiPortRaw,
                            i, us->dpbBufs[i].iova, us->dpbBufs[i].size, 0u, 0ull);
                dpbMask &= ~(1u << i);
            }
        }
        if (us->needDbgDump) {
            us->needDbgDump = 0u;
            flushSfrAndDebug(s);
        }
        uint32_t rawMask = us->rawPendingRequeue;
        us->rawPendingRequeue = 0u;
        for (uint32_t i = 0u; i < PERIDOT_IRIS_MAX_OUT_SLOTS && rawMask != 0u; ++i) {
            if (rawMask & (1u << i)) {
                IrisUserOutSlot &sl = us->outSlots[i];
                if (sl.mapped && !sl.inFlight && !sl.userOwned) {
                    if (hfiQueueBuf(s, us->sessionId, kHfiBufRaw, kHfiPortRaw, i, sl.iova, sl.size, 0u, 0ull)) {
                        sl.inFlight = true;
                        us->inFlightOutput++;
                    }
                }
                rawMask &= ~(1u << i);
            }
        }
        for (uint32_t i = 0u; i < PERIDOT_IRIS_MAX_OUT_SLOTS; ++i) {
            IrisUserOutSlot &sl = us->outSlots[i];
            if (sl.mapped && !sl.inFlight && !sl.userOwned) {
                if (hfiQueueBuf(s, us->sessionId, kHfiBufRaw, kHfiPortRaw, i, sl.iova, sl.size, 0u, 0ull)) {
                    sl.inFlight = true;
                    us->inFlightOutput++;
                }
            }
        }
    }

    if (in->dataSize > 0u) {
        if (!clientTask || in->userAddr == 0ull || in->dataSize > us->inBufs[0].size) {
            return fail(PeridotIrisErrBadArg);
        }
        // Find a free input bitstream slot (wait briefly if all in-flight)
        int inIdx = -1;
        uint32_t waitSlotMs = in->waitMs ? in->waitMs : 20u;
        for (uint32_t ms = 0u; ; ms += 2u) {
            if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);
            for (uint32_t i = 0u; i < kUserInSlots; ++i) {
                if (!us->inFlight[i]) { inIdx = (int)i; break; }
            }
            if (inIdx >= 0 || ms >= waitSlotMs || us->sessErr || s->lastErr != 0) break;
            sleepIrqWakeableLocked(s, 2u);
            processMsgQueue(s);
        }
        if (inIdx < 0) {
            popCompletedFramesLocked(us, out);
            return fail(PeridotIrisStatusBusy);
        }

        IrisDmaBuf &ib = us->inBufs[inIdx];
        if (copyin((user_addr_t)in->userAddr, ib.va, in->dataSize) != 0) {
            return fail(PeridotIrisErrVm);
        }
        cleanInvalToPoc(ib.va, alignUp32(in->dataSize, 64u));
        const bool isIdr = annexBHasIdr(ib.va, in->dataSize);
        if (isIdr) {
            us->needIdrReseed = false;
            if (in->dataSize <= kIrisMaxCacheIdr) {
                uint32_t needCap = alignUp32(in->dataSize, 4096u);
                if (us->lastIdrCap < needCap) {
                    if (us->lastIdrBuf && us->lastIdrCap > 0u) {
                        IOFreeData(us->lastIdrBuf, us->lastIdrCap);
                        us->lastIdrBuf = nullptr;
                        us->lastIdrCap = 0u;
                    }
                    uint8_t *nb = reinterpret_cast<uint8_t *>(IOMallocData(needCap));
                    if (nb) {
                        us->lastIdrBuf = nb;
                        us->lastIdrCap = needCap;
                    }
                }
                if (us->lastIdrBuf && us->lastIdrCap >= in->dataSize) {
                    memcpy(us->lastIdrBuf, ib.va, in->dataSize);
                    us->lastIdrLen = in->dataSize;
                } else {
                    us->lastIdrLen = 0u;
                }
            }
        } else if (us->needIdrReseed && us->rawStarted && us->lastIdrBuf && us->lastIdrLen > 0u) {
            int reseedIdx = -1;
            for (uint32_t i = 0u; i < kUserInSlots; ++i) {
                if ((int)i != inIdx && !us->inFlight[i] && us->lastIdrLen <= us->inBufs[i].size) {
                    reseedIdx = (int)i;
                    break;
                }
            }
            if (reseedIdx >= 0) {
                IrisDmaBuf &rb = us->inBufs[reseedIdx];
                memcpy(rb.va, us->lastIdrBuf, us->lastIdrLen);
                cleanInvalToPoc(rb.va, alignUp32(us->lastIdrLen, 64u));
                if (hfiQueueBuf(s, us->sessionId, kHfiBufBitstream, kHfiPortBitstream,
                                (uint32_t)reseedIdx, rb.iova, rb.size, us->lastIdrLen, kIrisReseedTs)) {
                    us->inFlight[reseedIdx] = true;
                    us->inFlightInput++;
                    us->needIdrReseed = false;
                    logf("[iris] UC sess=0x%x RESEED IDR (%u B) before non-IDR ts=%llu\n",
                         us->sessionId, us->lastIdrLen, (unsigned long long)in->timestampNs);
                }
            }
        }
        if (us->inSubCnt < 6u && in->dataSize >= 8u) {
            logf("[iris] IN%u s=0x%x sz=%u fl=0x%x ts=%llu h=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                 us->inSubCnt, us->sessionId, in->dataSize, in->flags, (unsigned long long)in->timestampNs,
                 ib.va[0], ib.va[1], ib.va[2], ib.va[3], ib.va[4], ib.va[5], ib.va[6], ib.va[7]);
        }

        if (!hfiQueueBuf(s, us->sessionId, kHfiBufBitstream, kHfiPortBitstream,
                         (uint32_t)inIdx, ib.iova, ib.size, in->dataSize, in->timestampNs)) {
            return fail(PeridotIrisErrHw);
        }
        us->inFlight[inIdx] = true;
        us->inFlightInput++;
        us->inSubCnt++;

        // First frame triggers PSC -> DRC internal buffer reconfig + START(RAW) + RESUME!
        if (!us->rawStarted) {
            if (!waitUserCondLocked(s, us, &us->pscSeen, 500u)) {
                logf("[iris] UC sess=0x%x wait PSC timeout/err (sessErr=0x%x)\n", us->sessionId, us->sessErr);
                flushSfrAndDebug(s);
                return fail(userSessionClosing(us) ? PeridotIrisErrBadArg : PeridotIrisErrTimeout);
            }
            int32_t st = userStartRawAfterPscLocked(s, us);
            if (st != PeridotIrisOk) {
                return fail(userSessionClosing(us) ? PeridotIrisErrBadArg : st);
            }
        }
    }

    // Poll / wait up to waitMs for completed frames (if none ready yet)
    uint32_t maxWait = (in->waitMs > 1000u) ? 1000u : in->waitMs;
    for (uint32_t ms = 0u; ; ms += 2u) {
        if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);
        processMsgQueue(s);
        if (us->compTail != us->compHead || ms >= maxWait || us->sessErr || s->lastErr != 0) break;
        sleepIrqWakeableLocked(s, 2u);
    }

    popCompletedFramesLocked(us, out);
    int32_t st = (us->sessErr || s->lastErr != 0) ? PeridotIrisErrHw : PeridotIrisOk;
    return fail(st);
}

extern "C" int32_t peridot_iris_uc_requeue_output(void *ownerTag, uint32_t sessionId, uint32_t slotId) {
    if (slotId >= PERIDOT_IRIS_MAX_OUT_SLOTS) return PeridotIrisErrBadArg;
    IrisState *s = gIris;
    if (!s || !s->hfiLock) return PeridotIrisErrNotReady;

    IOLockLock(s->hfiLock);
    IrisUserSession *us = acquireUserSessionLocked(s, sessionId, ownerTag);
    if (!us || !us->outSlots[slotId].mapped) {
        if (us) releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        return PeridotIrisErrBadArg;
    }
    IrisUserOutSlot &sl = us->outSlots[slotId];
    sl.userOwned = false;
    if (!sl.inFlight && us->rawStarted && us->sessErr == 0u && s->lastErr == 0) {
        if (sl.kva) {
            cleanInvalToPoc(sl.kva, sl.size);
        }
        if (hfiQueueBuf(s, us->sessionId, kHfiBufRaw, kHfiPortRaw, slotId, sl.iova, sl.size, 0u, 0ull)) {
            sl.inFlight = true;
            us->inFlightOutput++;
        }
    }
    releaseUserSessionLocked(us);
    IOLockUnlock(s->hfiLock);
    return PeridotIrisOk;
}

extern "C" int32_t peridot_iris_uc_drain_flush(void *ownerTag, uint32_t sessionId, uint32_t mode, PeridotIrisSubmitOut *out) {
    if (!out) return PeridotIrisErrBadArg;
    bzero(out, sizeof(*out));
    IrisState *s = gIris;
    if (!s || !s->hfiLock) { out->status = PeridotIrisErrNotReady; return out->status; }

    IOLockLock(s->hfiLock);
    IrisUserSession *us = acquireUserSessionLocked(s, sessionId, ownerTag);
    if (!us) {
        IOLockUnlock(s->hfiLock);
        out->status = PeridotIrisErrBadArg;
        return out->status;
    }
    auto fail = [&](int32_t st) -> int32_t {
        releaseUserSessionLocked(us);
        IOLockUnlock(s->hfiLock);
        out->status = st;
        return st;
    };
    processMsgQueue(s);
    if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);
    if (!us->rawStarted || (us->inFlightInput == 0u && us->inSubCnt == us->lastDrainSubCnt)) {
        popCompletedFramesLocked(us, out);
        return fail((us->sessErr || s->lastErr != 0) ? PeridotIrisErrHw : PeridotIrisOk);
    }

    us->drainDone = 0u;
    us->drainLast = 0u;
    hfiSendSingle(s, us->sessionId, kHfiCmdDrain,
                  kHfiHostFlagRespReq | kHfiHostFlagIntrReq | kHfiHostFlagNonDiscard,
                  kHfiPayloadNone, kHfiPortBitstream, nullptr, 0u);
    waitUserCondLocked(s, us, &us->drainLast, 800u);
    if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);
    us->lastDrainSubCnt = us->inSubCnt;

    bool r1 = false, r2 = false;
    if (mode != 0u && us->sessErr == 0u && s->lastErr == 0) {
        // After HFI_CMD_DRAIN, firmware pauses BOTH input (BITSTREAM) and output (RAW: "Waiting for output RESUME").
        // Must send HFI_CMD_RESUME(HFI_CMD_DRAIN) on BOTH ports so continuous decoding resumes cleanly!
        uint32_t what = kHfiCmdDrain;
        us->resumeDone = 0u;
        hfiSendSingle(s, us->sessionId, kHfiCmdResume, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                      kHfiPayloadU32, kHfiPortBitstream, &what, sizeof(what));
        r1 = waitUserCondLocked(s, us, &us->resumeDone, 500u);
        if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);

        if (us->sessErr == 0u && s->lastErr == 0) {
            us->resumeDone = 0u;
            hfiSendSingle(s, us->sessionId, kHfiCmdResume, kHfiHostFlagRespReq | kHfiHostFlagIntrReq,
                          kHfiPayloadU32, kHfiPortRaw, &what, sizeof(what));
            r2 = waitUserCondLocked(s, us, &us->resumeDone, 500u);
            if (userSessionClosing(us)) return fail(PeridotIrisErrBadArg);
        }

        if (r1 && r2 && us->sessErr == 0u && s->lastErr == 0 && us->lastIdrLen > 0u) {
            us->needIdrReseed = true;
        }
        // Re-queue any empty RAW slots returned during drain (e.g. 0-byte DRAIN_LAST slot)
        for (uint32_t i = 0u; i < PERIDOT_IRIS_MAX_OUT_SLOTS; ++i) {
            IrisUserOutSlot &sl = us->outSlots[i];
            if (sl.mapped && !sl.inFlight && !sl.userOwned && us->sessErr == 0u && s->lastErr == 0) {
                if (hfiQueueBuf(s, us->sessionId, kHfiBufRaw, kHfiPortRaw, i, sl.iova, sl.size, 0u, 0ull)) {
                    sl.inFlight = true;
                    us->inFlightOutput++;
                }
            }
        }
    }
    if ((us->sessErr != 0u || (!r1 || !r2)) && mode != 0u && us->drainLogCnt < 6u) {
        us->drainLogCnt++;
        logf("[iris] UC DRAIN warn sess=0x%x dl=%u r1=%u r2=%u err=0x%x\n",
             us->sessionId, us->drainLast, (uint32_t)r1, (uint32_t)r2, us->sessErr);
        flushSfrAndDebug(s);
    }

    popCompletedFramesLocked(us, out);
    return fail((us->sessErr || s->lastErr != 0) ? PeridotIrisErrHw : PeridotIrisOk);
}

extern "C" int32_t peridot_iris_uc_close_session(void *ownerTag, uint32_t sessionId) {
    IrisState *s = gIris;
    if (!s || !s->hfiLock) return PeridotIrisOk;
    IOLockLock(s->hfiLock);
    IrisUserSession *us = findUserSessionById(s, sessionId);
    if (us && us->ownerTag == ownerTag) {
        destroyUserSessionLocked(s, us);
    }
    IOLockUnlock(s->hfiLock);
    return PeridotIrisOk;
}

extern "C" void peridot_iris_uc_close_owner(void *ownerTag) {
    IrisState *s = gIris;
    if (!s || !s->hfiLock || !ownerTag) return;
    IOLockLock(s->hfiLock);
    for (uint32_t i = 0u; i < kUserMaxSessions; ++i) {
        IrisUserSession *us = s->uSess[i];
        if (us && us->ownerTag == ownerTag) {
            destroyUserSessionLocked(s, us);
        }
    }
    IOLockUnlock(s->hfiLock);
}

extern "C" void peridot_iris_uc_user_log(const char *msg) {
    IrisState *s = gIris;
    if (!s || !msg || !msg[0]) return;
    uint32_t n = __atomic_fetch_add(&s->userLogCount, 1u, __ATOMIC_RELAXED);
    if (n >= 48u) return;
    logf("[iris-u] %s\n", msg);
}

extern "C" int peridot_iris_step(void) {
    IrisState *s = gIris;
    if (!s || !s->hfiLock) return -1;
    if (__atomic_exchange_n(&s->stepBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return -16;
    IOLockLock(s->hfiLock);
    int rc = ensureIrisReadyLocked(s);
    if (rc == 0) {
        rc = runH264SelfTest(s);
    }
    IOLockUnlock(s->hfiLock);
    __atomic_store_n(&s->stepBusy, 0u, __ATOMIC_RELEASE);
    return rc;
}

extern "C" void peridot_iris_probe(void) {
    if (__atomic_exchange_n(&gIrisProbed, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    uint32_t enable = 0u;
    if (!PE_parse_boot_argn("peridot-iris", &enable, sizeof(enable)) || enable == 0u) {
        return;
    }

    // bsd_init calls this from bsd_autoconf(), before BootLog and the USB CDC
    // console exist, so nothing but the boot-argument check happens here. The
    // >64 KiB IrisState allocation, both IOLocks and all firmware/mailbox work
    // run on irisWorkerThread after its opening IOSleep (same shape as PeridotBt).
    // PeridotIris IOService registration + start stays deferred to that thread
    // until firmware load and SMMU setup (armedReady) are done.
    thread_t th = nullptr;
    if (kernel_thread_start(irisWorkerThread, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    }
}

extern "C" uint32_t peridot_iris_status_text(char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return 0u;
    IrisState *s = gIris;
    if (!s) {
        int n = iris_snprintf(buf, cap, "IRIS-f393: uninit");
        return (n > 0) ? (((uint32_t)n >= cap) ? (cap - 1u) : (uint32_t)n) : 0u;
    }
    int n = iris_snprintf(buf, cap,
        "IRIS-f393: stg=%u err=%d cst=0x%x hfi=%u/%u irq=%u fsr=%x/%x uc=%u hw=%llu test=%d(yuv=%02x/%02x/%02x) ver=%s",
        s->stage, s->lastErr, s->ctrlStatus,
        s->hfiInitOk, s->hfiVerOk, s->irqCount,
        s->smmuLastFsr, s->smmuPxlLastFsr,
        s->activeUserSessions, (unsigned long long)__atomic_load_n(&s->totalHwFrames, __ATOMIC_ACQUIRE),
        s->selftestRc, s->selftestY, s->selftestU, s->selftestV,
        s->fwVersion[0] ? s->fwVersion : (s->sfrMsg[0] ? s->sfrMsg : "-"));
    if (n < 0) return 0u;
    return ((uint32_t)n >= cap) ? (cap - 1u) : (uint32_t)n;
}

extern "C" const char *peridot_iris_get_log(uint32_t *outLen) {
    IrisState *s = gIris;
    if (!s) {
        if (outLen) *outLen = 0u;
        return nullptr;
    }
    if (outLen) *outLen = s->logLen;
    return s->logBuf;
}
