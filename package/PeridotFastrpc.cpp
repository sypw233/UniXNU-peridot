// SPDX-License-Identifier: BSD-2-Clause-Patent
// PERIDOT_F349_SENSOR_FASTRPC (f349c): SM8635 (Peridot) ADSP FastRPC for sensorspd
// - Configures Apps SMMU 3-level Stage-1 context bank for cb12 (sensorspd):
//     iommus = <&apps_smmu 0x1005 0x80>, <&apps_smmu 0x1045 0x20>
//   mapping 36-bit XNU RAM (0x8_xxxx_xxxx..0x9_xxxx_xxxx) into 32-bit IOVA 0x2000_0000..0x2002_ffff
//   (exact proven 3-level Stage-1 recipe from PeridotWpssProbe.cpp / TouchProbe.cpp)
// - Encodes smmu.sid = (0x1005 & 0xf) = 5 into upper 32 bits of every DSP address
//   (verified in stock frpc-adsprpc.ko: 0x14294 `and w8, w8, #0xf` + 0xca30 `add x11, x9, x8, lsl #32`):
//     dsp_addr = (5ULL << 32) | iova32  (e.g. 0x00000005_20000000)
// - Dual concurrent RPC invoke slots (slot 0: main tid=1, slot 1: reverse-RPC listener tid=2)
// - Runs sensorspd bring-up matching stock sscrpcd + libsdsprpc.so:
//     1) FASTRPC_INIT_CREATE_STATIC("sensorspd")     (handle=1, sc=0x08030000)
//     2) adsp_listener_init2                         (handle=3, sc=0x02000000)
//     2b) Start background adsp_listener_next2 thread (slot 1, tid=2, handle=3, sc=0x04020200)
//     3) remote_handle_open("adsp_default_listener") (handle=0, sc=0x00020100)
//     4) adsp_default_listener_register              (handle=listener, sc=0x00000000)
// - Serves apps_std reverse RPC against PeridotSensorCfgData.h (ROM) + 256 KiB heap RAM-FS
// - Triggers peridot_sensor_reprobe() automatically once sensorspd listener & registry load
// - All mutable state is heap-allocated (__DATA,__data == 0 B).

#include "PeridotFastrpc.h"
#include "PeridotAdsp.h"
#include "PeridotQcomBus.h"
#include "PeridotSensor.h"
#include "PeridotSensorCfgData.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

extern "C" int frpc_vsnprintf(char *buf, size_t sz, const char *fmt, va_list ap) __asm("_vsnprintf");
extern "C" int frpc_snprintf(char *buf, size_t sz, const char *fmt, ...) __asm("_snprintf");

namespace {

// Apps SMMU (SM8635) constants — matches DTS reg = <0x15000000 0x100000>
constexpr uint64_t kAppsSmmuBase = 0x15000000ull;
constexpr uint64_t kAppsSmmuSize = 0x00100000ull;

// DTS qcom,msm_fastrpc_compute_cb12 (pd-type=2, sensorspd):
//   iommus = <0x129 0x1005 0x80 0x129 0x1045 0x20>;
//   qcom,iommu-dma-addr-pool = <0x10000000 0xf0000000>;
// Stock frpc-adsprpc.ko (0x14294 + 0xca30): sid = (0x1005 & 0xf) = 5; dsp_addr = (5ULL << 32) | iova32
constexpr uint64_t kCb12SidPrefix  = 5ull << 32;
constexpr uint16_t kCb12Sid0       = 0x1005u;
constexpr uint16_t kCb12Mask0      = 0x0080u;
constexpr uint16_t kCb12Sid1       = 0x1045u;
constexpr uint16_t kCb12Mask1      = 0x0020u;

// Stage-1 3-level (T0SZ=28, 36-bit VA): L1[0]=0..1GiB, L2[0x100]=0x2000_0000..0x201f_ffff (2MiB)
constexpr uint64_t kPtAddrMask     = 0x0000fffffffff000ull;
constexpr uint64_t kPtTableDesc    = 0x0000000000000003ull;
constexpr uint64_t kPtPageAttrs    = 0x0000000000000743ull; // Valid+Page | Attr0(WBWA) | AP=01 | SH=IS | AF=1

constexpr uint64_t kIovaBase       = 0x20000000ull;
// Slot 0 (main tid=1):  L3[0]=meta0 (4K), L3[1..7]=small0 (7x4K)
// Slot 1 (next2 tid=2): L3[8]=meta1 (4K), L3[9..15]=small1 (7x4K)
// Large slabs (next2):  L3[16..31]=rxSlab (64K), L3[32..47]=txSlab (64K)
constexpr uint64_t kSlot0MetaIova  = kIovaBase + 0x00000ull;
constexpr uint64_t kSlot0SmallIova = kIovaBase + 0x01000ull;
constexpr uint64_t kSlot1MetaIova  = kIovaBase + 0x08000ull;
constexpr uint64_t kSlot1SmallIova = kIovaBase + 0x09000ull;
constexpr uint64_t kRxSlabIova     = kIovaBase + 0x10000ull;
constexpr uint64_t kTxSlabIova     = kIovaBase + 0x20000ull;
constexpr uint32_t kSmallSlots     = 7u;
constexpr uint32_t kLargeSlabSz    = 65536u;

// FastRPC handles & scalars (verified against frpc-adsprpc.ko & libsdsprpc.so)
constexpr uint32_t kSensorsTgid        = 1001u;
constexpr uint32_t kHandleOpen         = 0u;
constexpr uint32_t kHandleInit         = 1u;
constexpr uint32_t kHandleListener     = 3u;
constexpr uint64_t kSensorsPd          = 2ull;        // FASTRPC_INIT_ATTACH_SENSORS -> fl->pd = 2
constexpr uint32_t kScInitAttach       = 0x00010000u; // method=0, in=1, out=0 (fastrpc_init_attach_process)
constexpr uint32_t kScListenerInit2    = 0x03000000u; // method=3, in=0, out=0 (libsdsprpc.so 0x4e1e8)
constexpr uint32_t kScListenerNext2    = 0x04020200u; // method=4, in=2, out=2
constexpr uint32_t kScRemoteOpen       = 0x00020200u; // method=0, in=2, out=2 (libsdsprpc.so 0x46b78)
constexpr uint32_t kScDefaultRegister  = 0x00000000u; // method=0, in=0, out=0

constexpr uint32_t kLocalAppsStdHandle = 0x00000101u;
constexpr uint32_t kLocalAppsMemHandle = 0x00000102u;

// AEE error codes
constexpr int32_t kAeeSuccess          = 0;
constexpr int32_t kAeeFailed           = -1;
constexpr int32_t kAeeBadParm          = 0x0eu;
constexpr int32_t kAeeUnsupported      = 0x14u;
constexpr int32_t kAeeNoSuch           = 0x27u;

// RAM-FS & FD table limits
constexpr uint32_t kMaxRamFiles        = 256u;
constexpr uint32_t kMaxRamFileSz       = 32768u;
constexpr uint32_t kMaxRamTotal        = 2097152u;
constexpr uint32_t kMaxOpenFds         = 64u;
constexpr uint32_t kMaxOpenDirs        = 16u;
constexpr uint32_t kPathMax            = 192u;
constexpr uint32_t kLogCap             = 16384u;

struct __attribute__((packed)) SmqMsg {
    uint32_t pid;
    uint32_t tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
};
static_assert(sizeof(SmqMsg) == 40u, "SmqMsg must be 40 bytes");

struct __attribute__((packed)) SmqInvokeRsp {
    uint64_t ctx;
    int32_t  retval;
    uint32_t flags;
};

struct __attribute__((packed)) RemoteBuf64 {
    uint64_t pv;
    uint64_t len;
};

struct __attribute__((packed)) SmqInvokeBuf {
    uint32_t num;
    uint32_t pgidx;
};

struct __attribute__((packed)) SmqPhyPage {
    uint64_t addr;
    uint64_t size;
};

struct MmioWin {
    IOMemoryDescriptor *desc;
    IOMemoryMap        *map;
    volatile uint8_t   *va;
    uint64_t            size;
};

struct DmaBuf {
    IOBufferMemoryDescriptor *desc;
    uint8_t                  *va;
    uint64_t                  pa;
    uint32_t                  size;
};

struct InvokeSlot {
    DmaBuf   metaBuf;
    DmaBuf   smallBuf;
    uint64_t metaIova;
    uint64_t smallIova;
    uint64_t pendingCtx;
    int32_t  pendingRetval;
    uint32_t pendingFlags;
    bool     pendingActive;
    bool     pendingDone;
};

struct RamFile {
    bool     used;
    char     path[kPathMax];
    uint8_t *data;
    uint32_t size;
    uint32_t cap;
};

struct OpenFile {
    bool     used;
    bool     isRom;
    bool     writable;
    bool     eof;
    int32_t  err;
    uint32_t index;
    uint32_t pos;
};

struct OpenDir {
    bool     used;
    char     prefix[kPathMax];
    uint32_t cursor;
};

struct ArgSpec {
    void    *ptr;
    uint32_t len;
    uint8_t  kind; // 0=small slot, 1=rxSlab, 2=txSlab
};

struct RevBuf {
    uint8_t *ptr;
    uint32_t len;
};

struct FastrpcState {
    IOLock             *lock;
    PeridotAdspChannel *chan;

    // SMMU 3-level Stage-1 (32-bit IOVA 0x2000_0000..0x2002_ffff -> 36-bit XNU RAM PA)
    MmioWin    smmuW;
    DmaBuf     ptL1;
    DmaBuf     ptL2;
    DmaBuf     ptL3;
    InvokeSlot slots[2];
    DmaBuf     rxSlab;
    DmaBuf     txSlab;
    uint32_t   smmuBank;
    uint32_t   smmuSlot0;
    uint32_t   smmuSlot1;
    uint32_t   cbOff;
    uint32_t   smmuFaults;
    uint32_t   lastFsr;
    uint64_t   lastFar;
    bool       smmuReady;

    // GLINK state
    bool     chanUp;
    uint32_t rxCount;
    uint32_t txCount;
    uint32_t txFail;
    uint32_t notifCount;
    uint32_t earlyCount;
    uint64_t nextSeq;

    // Bring-up milestones
    int32_t  rcCreateStatic;
    int32_t  rcListenerInit;
    int32_t  rcOpenDefault;
    int32_t  rcRegisterDefault;
    uint32_t listenerHandle;
    bool     createStaticDone;
    bool     listenerInitDone;
    bool     registeredDone;
    bool     next2Running;

    // Reverse RPC counters
    uint32_t revTotal;
    uint32_t revOpenAppsStd;
    uint32_t revFopenOk;
    uint32_t revFopenMiss;
    uint32_t revFread;
    uint32_t revFwrite;
    uint32_t revFrename;
    uint32_t revUnknown;
    uint32_t reprobeTriggers;

    // RAM-FS + FD/DIR tables
    RamFile  ramFiles[kMaxRamFiles];
    uint32_t ramTotalBytes;
    OpenFile fds[kMaxOpenFds];
    OpenDir  dirs[kMaxOpenDirs];

    // Log ring
    char     logBuf[kLogCap];
    uint32_t logLen;
};

static FastrpcState *gRpc = nullptr;

// ---- Helpers ----
uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

void logAppend(const char *fmt, ...) {
    FastrpcState *s = gRpc;
    if (!s) return;
    char tmp[320];
    uint64_t ms = nowMs();
    int n0 = frpc_snprintf(tmp, sizeof(tmp), "[%llu.%03llu] ",
                           (unsigned long long)(ms / 1000ull),
                           (unsigned long long)(ms % 1000ull));
    if (n0 < 0) n0 = 0;
    if ((size_t)n0 >= sizeof(tmp)) n0 = (int)sizeof(tmp) - 1;
    va_list ap;
    va_start(ap, fmt);
    int n1 = frpc_vsnprintf(tmp + n0, sizeof(tmp) - (size_t)n0, fmt, ap);
    va_end(ap);
    if (n1 < 0) n1 = 0;
    size_t tot = (size_t)n0 + (size_t)n1;
    if (tot >= sizeof(tmp)) tot = sizeof(tmp) - 1;

    IOLockLock(s->lock);
    if (s->logLen + tot + 1u < kLogCap) {
        memcpy(s->logBuf + s->logLen, tmp, tot);
        s->logLen += (uint32_t)tot;
        s->logBuf[s->logLen] = '\0';
    } else if (tot + 1u < kLogCap) {
        constexpr uint32_t kKeepHead = 3072u;
        uint32_t tailSpace = kLogCap - kKeepHead - 1u;
        uint32_t keepTail = (tailSpace > (uint32_t)tot + 1024u) ? (tailSpace - (uint32_t)tot - 1024u) : 0u;
        if (s->logLen > kKeepHead + keepTail && keepTail > 0u) {
            memmove(s->logBuf + kKeepHead, s->logBuf + (s->logLen - keepTail), keepTail);
            s->logLen = kKeepHead + keepTail;
        } else {
            s->logLen = kKeepHead;
        }
        if (s->logLen + tot + 1u < kLogCap) {
            memcpy(s->logBuf + s->logLen, tmp, tot);
            s->logLen += (uint32_t)tot;
            s->logBuf[s->logLen] = '\0';
        }
    }
    IOLockUnlock(s->lock);
}

void cleanInvPoc(const void *start, size_t length) {
    if (!start || !length) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    const uintptr_t beg = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t a = beg; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapMmio(MmioWin &w, uint64_t pa, uint64_t sz) {
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)pa, (IOByteCount)sz, kIODirectionInOut);
    if (!d) return false;
    IOMemoryMap *m = d->map(kIOMapInhibitCache);
    if (!m) { d->release(); return false; }
    w.desc = d;
    w.map  = m;
    w.va   = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
    w.size = sz;
    return w.va != nullptr;
}

inline uint32_t rd32(const MmioWin &w, uint64_t off) {
    return *reinterpret_cast<volatile uint32_t *>(w.va + off);
}

inline void wr32(const MmioWin &w, uint64_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool allocDma(DmaBuf &out, uint32_t size, const char *tag) {
    // V57AP 16 KiB XNU: round DMA backing to full 16 KiB pages so SMMU page tables
    // and metadata buffers own their physical pages exclusively (no false sharing).
    const uint32_t allocSize = (size + 0x3fffu) & ~0x3fffu;
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        allocSize, 0x0000000fffffc000ull);
    if (!d) {
        logAppend("[frpc] FAIL: allocDma(%s, %u) null\r\n", tag, size);
        return false;
    }
    if (d->prepare() != kIOReturnSuccess) {
        d->release();
        logAppend("[frpc] FAIL: prepare(%s)\r\n", tag);
        return false;
    }
    void *va = d->getBytesNoCopy();
    if (!va) { d->complete(); d->release(); return false; }
    IOByteCount segLen = 0;
    uint64_t pa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!pa || segLen < allocSize || (pa & 0x3fffull) != 0ull) {
        logAppend("[frpc] FAIL: bad PA(%s) pa=0x%llx seg=%llu sz=%u\r\n",
                  tag, (unsigned long long)pa, (unsigned long long)segLen, allocSize);
        d->complete();
        d->release();
        return false;
    }
    bzero(va, allocSize);
    cleanInvPoc(va, allocSize);
    out.desc = d;
    out.va   = reinterpret_cast<uint8_t *>(va);
    out.pa   = pa;
    out.size = size;
    return true;
}

void smmuTlbInv(FastrpcState *s) {
    if (!s->smmuW.va || !s->cbOff) return;
    wr32(s->smmuW, s->cbOff + 0x610u, s->smmuBank & 0xffffu); // TLBIASID
    wr32(s->smmuW, s->cbOff + 0x7f0u, 0xffffffffu);           // TLBSYNC
    for (int i = 0; i < 1000 && (rd32(s->smmuW, s->cbOff + 0x7f4u) & 1u); ++i) {
        IODelay(1);
    }
}

void checkSmmuFault(FastrpcState *s, const char *where) {
    if (!s || !s->smmuW.va || !s->cbOff) return;
    uint32_t fsr = rd32(s->smmuW, s->cbOff + 0x58u);
    uint32_t err = fsr & 0x1ffu;
    if (err) {
        uint64_t far = (uint64_t)rd32(s->smmuW, s->cbOff + 0x60u) |
                       ((uint64_t)rd32(s->smmuW, s->cbOff + 0x64u) << 32);
        uint32_t fsynr0 = rd32(s->smmuW, s->cbOff + 0x68u);
        wr32(s->smmuW, s->cbOff + 0x58u, err);
        s->smmuFaults++;
        s->lastFsr = fsr;
        s->lastFar = far;
        logAppend("[frpc] SMMU FAULT(%s)! fsr=0x%08x far=0x%llx fsynr0=0x%08x\r\n",
                  where, fsr, (unsigned long long)far, fsynr0);
    }
}

bool setupCb12SmmuStage1Locked(FastrpcState *s) {
    if (!allocDma(s->ptL1, 4096u, "ptL1") ||
        !allocDma(s->ptL2, 4096u, "ptL2") ||
        !allocDma(s->ptL3, 4096u, "ptL3")) {
        return false;
    }
    s->slots[0].metaIova  = kSlot0MetaIova;
    s->slots[0].smallIova = kSlot0SmallIova;
    s->slots[1].metaIova  = kSlot1MetaIova;
    s->slots[1].smallIova = kSlot1SmallIova;

    if (!allocDma(s->slots[0].metaBuf, 4096u, "meta0") ||
        !allocDma(s->slots[0].smallBuf, kSmallSlots * 4096u, "small0") ||
        !allocDma(s->slots[1].metaBuf, 4096u, "meta1") ||
        !allocDma(s->slots[1].smallBuf, kSmallSlots * 4096u, "small1") ||
        !allocDma(s->rxSlab, kLargeSlabSz, "rxSlab") ||
        !allocDma(s->txSlab, kLargeSlabSz, "txSlab")) {
        return false;
    }

    uint64_t *l1 = reinterpret_cast<uint64_t *>(s->ptL1.va);
    uint64_t *l2 = reinterpret_cast<uint64_t *>(s->ptL2.va);
    uint64_t *l3 = reinterpret_cast<uint64_t *>(s->ptL3.va);

    // Slot 0: L3[0] = meta0, L3[1..7] = small0
    l3[0] = (s->slots[0].metaBuf.pa & kPtAddrMask) | kPtPageAttrs;
    for (uint32_t i = 0; i < kSmallSlots; ++i) {
        l3[1u + i] = ((s->slots[0].smallBuf.pa + (uint64_t)i * 4096ull) & kPtAddrMask) | kPtPageAttrs;
    }
    // Slot 1: L3[8] = meta1, L3[9..15] = small1
    l3[8] = (s->slots[1].metaBuf.pa & kPtAddrMask) | kPtPageAttrs;
    for (uint32_t i = 0; i < kSmallSlots; ++i) {
        l3[9u + i] = ((s->slots[1].smallBuf.pa + (uint64_t)i * 4096ull) & kPtAddrMask) | kPtPageAttrs;
    }
    // Large slabs: L3[16..31] = rxSlab (64K), L3[32..47] = txSlab (64K)
    for (uint32_t i = 0; i < 16u; ++i) {
        l3[16u + i] = ((s->rxSlab.pa + (uint64_t)i * 4096ull) & kPtAddrMask) | kPtPageAttrs;
    }
    for (uint32_t i = 0; i < 16u; ++i) {
        l3[32u + i] = ((s->txSlab.pa + (uint64_t)i * 4096ull) & kPtAddrMask) | kPtPageAttrs;
    }

    // L2[0x100] covers 0x2000_0000..0x201f_ffff (0x20000000 >> 21 == 0x100)
    l2[0x100u] = (s->ptL3.pa & kPtAddrMask) | kPtTableDesc;
    l1[0]      = (s->ptL2.pa & kPtAddrMask) | kPtTableDesc;

    cleanInvPoc(s->ptL3.va, 4096u);
    cleanInvPoc(s->ptL2.va, 4096u);
    cleanInvPoc(s->ptL1.va, 4096u);

    if (!mapMmio(s->smmuW, kAppsSmmuBase, kAppsSmmuSize)) {
        logAppend("[frpc] FAIL: map Apps SMMU\r\n");
        return false;
    }

    uint32_t idr0 = rd32(s->smmuW, 0x20u);
    uint32_t idr1 = rd32(s->smmuW, 0x24u);
    uint32_t idr2 = rd32(s->smmuW, 0x28u);
    unsigned smrCnt = idr0 & 0xffu;
    if (smrCnt > 128u) smrCnt = 128u;
    unsigned banks = idr1 & 0xffu;
    unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t oas = (idr2 >> 4) & 0x7u;
    if (!smrCnt || banks < 6u || banks > 128u || pages > 128u) {
        logAppend("[frpc] FAIL: bad SMMU IDR0=%x IDR1=%x\r\n", idr0, idr1);
        return false;
    }

    // Pick highest unused context bank with SCTLR.M == 0 and no SMR pointing to it,
    // keeping banks-1 reserved for the shared SmmuBypass.h bypass bank (SCTLR=0).
    int chosenBank = -1;
    for (int b = (int)banks - 2; b >= 4; --b) {
        bool inUse = false;
        for (unsigned i = 0; i < smrCnt; ++i) {
            uint32_t smr = rd32(s->smmuW, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) continue;
            uint32_t s2cr = rd32(s->smmuW, 0xc00u + 4u * i);
            if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xffu) == (uint32_t)b) {
                inUse = true;
                break;
            }
        }
        if (inUse) continue;
        uint32_t cb = (pages + (unsigned)b) * 4096u;
        if (cb + 0x1000u > kAppsSmmuSize) continue;
        uint32_t sctlr = rd32(s->smmuW, cb);
        if (sctlr & 1u) continue;
        chosenBank = b;
        break;
    }
    if (chosenBank < 0) {
        logAppend("[frpc] FAIL: no free SMMU bank\r\n");
        return false;
    }

    s->smmuBank = (uint32_t)chosenBank;
    s->cbOff    = (pages + (unsigned)chosenBank) * 4096u;

    // Program 3-level Stage-1 context bank (identical to proven PeridotWpssProbe.cpp / TouchProbe.cpp)
    uint32_t cb = s->cbOff;
    uint32_t bank = s->smmuBank;
    wr32(s->smmuW, cb + 0x00u, 0u);
    wr32(s->smmuW, 0x1800u + 4u * bank, 1u);          // CBA2R: VA64=1
    wr32(s->smmuW, 0x1000u + 4u * bank, 0x0001f300u); // CBAR: S1_TRANS_S2_BYPASS | MEMATTR=0xf | BPSHCFG=3
    wr32(s->smmuW, cb + 0x10u, oas | (1u << 4) | (7u << 15));
    wr32(s->smmuW, cb + 0x30u, (2u << 30) | 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
    uint64_t ttbr0 = ((uint64_t)(bank & 0xffffu) << 48) | (s->ptL1.pa & kPtAddrMask);
    wr32(s->smmuW, cb + 0x20u, (uint32_t)ttbr0);
    wr32(s->smmuW, cb + 0x24u, (uint32_t)(ttbr0 >> 32));
    wr32(s->smmuW, cb + 0x28u, 0u);
    wr32(s->smmuW, cb + 0x2cu, 0u);
    wr32(s->smmuW, cb + 0x38u, 0x000000ffu);          // MAIR0: Attr0=Normal WBWA
    wr32(s->smmuW, cb + 0x3cu, 0u);
    wr32(s->smmuW, cb + 0x58u, 0xffffffffu);          // clear FSR
    smmuTlbInv(s);
    wr32(s->smmuW, cb + 0x00u, 0x1107u);              // SCTLR: ASIDPNE | HUPCF | AFE | TRE | M

    struct SidSpec { uint16_t sid; uint16_t mask; };
    static const SidSpec kSids[2] = {
        { kCb12Sid0, kCb12Mask0 }, // 0x1005 / 0x80
        { kCb12Sid1, kCb12Mask1 }, // 0x1045 / 0x20
    };

    uint32_t installed = 0u;
    uint32_t outSlots[2] = { 0xffu, 0xffu };
    for (uint32_t k = 0; k < 2u; ++k) {
        uint16_t sid = kSids[k].sid;
        uint16_t smask = kSids[k].mask;
        bool conflict = false;
        uint32_t freeSlot = 0xffffffffu;
        for (unsigned i = 0; i < smrCnt; ++i) {
            uint32_t smr = rd32(s->smmuW, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                freeSlot = i; // picks highest free slot
                continue;
            }
            uint32_t emask = (smr >> 16) & 0x7fffu;
            if ((((smr ^ sid) & 0xffffu) & ~(emask | smask)) == 0u) {
                conflict = true;
                outSlots[k] = i;
                logAppend("[frpc] WARN: SID 0x%x overlaps existing SMR[%u]=0x%08x S2CR=0x%08x\r\n",
                          sid, i, smr, rd32(s->smmuW, 0xc00u + 4u * i));
                break;
            }
        }
        if (conflict) {
            return false; // never create SMCF or steal unknown bank
        }
        if (freeSlot == 0xffffffffu) {
            logAppend("[frpc] FAIL: no free SMR slot for SID 0x%x\r\n", sid);
            return false;
        }
        uint32_t wantSmr = 0x80000000u | (static_cast<uint32_t>(smask) << 16u) | sid;
        wr32(s->smmuW, 0x0c00u + 4u * freeSlot, bank);
        wr32(s->smmuW, 0x0800u + 4u * freeSlot, wantSmr);
        outSlots[k] = freeSlot;
        installed |= (1u << k);
    }
    __asm__ volatile("dsb sy; isb" ::: "memory");

    s->smmuSlot0 = outSlots[0];
    s->smmuSlot1 = outSlots[1];
    uint32_t rCtl = rd32(s->smmuW, cb + 0x00u);
    s->smmuReady = (installed == 3u) && ((rCtl & 1u) == 1u);
    logAppend("[frpc] cb12 SMMU S1 %s: bank=%u slots=%u,%u CTL=%04x meta0Dsp=0x%llx pa=0x%llx\r\n",
              s->smmuReady ? "OK" : "FAIL", bank, s->smmuSlot0, s->smmuSlot1, rCtl,
              (unsigned long long)(kCb12SidPrefix | kSlot0MetaIova),
              (unsigned long long)s->slots[0].metaBuf.pa);
    return s->smmuReady;
}

bool setupCb12SmmuStage1(FastrpcState *s) {
    peridot_qcom_smmu_lock();
    bool ok = setupCb12SmmuStage1Locked(s);
    peridot_qcom_smmu_unlock();
    return ok;
}


// ---- GLINK callbacks ----
void onGlinkState(void *ctx, int up) {
    FastrpcState *s = reinterpret_cast<FastrpcState *>(ctx);
    if (!s) return;
    __atomic_store_n(&s->chanUp, (up != 0), __ATOMIC_RELEASE);
    logAppend("[frpc] GLINK fastrpcglink-apps-dsp state=%d\r\n", up);
    IOLockLock(s->lock);
    thread_wakeup(&s->chanUp);
    IOLockUnlock(s->lock);
}

void onGlinkRx(void *ctx, const uint8_t *data, uint32_t len) {
    FastrpcState *s = reinterpret_cast<FastrpcState *>(ctx);
    if (!s || !data) return;
    uint32_t idx = __atomic_fetch_add(&s->rxCount, 1u, __ATOMIC_RELAXED);

    if (len == 8u) {
        __atomic_fetch_add(&s->earlyCount, 1u, __ATOMIC_RELAXED);
        uint64_t earlyCtx = 0;
        memcpy(&earlyCtx, data, 8u);
        if (idx < 24u) {
            logAppend("[frpc] RX#%u early(8B) ctx=0x%llx\r\n", idx, (unsigned long long)earlyCtx);
        }
        return;
    }

    if (len < sizeof(SmqInvokeRsp)) {
        if (idx < 24u) {
            logAppend("[frpc] RX#%u short len=%u\r\n", idx, len);
        }
        return;
    }

    SmqInvokeRsp rsp = {};
    memcpy(&rsp, data, sizeof(rsp));

    if ((rsp.ctx & 0xffffffffull) == 0xabcdabcdull) {
        __atomic_fetch_add(&s->notifCount, 1u, __ATOMIC_RELAXED);
        uint32_t w4 = 0, w5 = 0;
        if (len >= 24u) {
            memcpy(&w4, data + 16u, 4u);
            memcpy(&w5, data + 20u, 4u);
        }
        logAppend("[frpc] RX#%u NOTIF len=%u ctx=0x%llx ret=%d flg=0x%x w4=0x%x w5=0x%x\r\n",
                  idx, len, (unsigned long long)rsp.ctx, rsp.retval, rsp.flags, w4, w5);
        return;
    }

    if (idx < 20u) {
        logAppend("[frpc] RX#%u rsp len=%u ctx=0x%llx ret=0x%x flg=0x%x\r\n",
                  idx, len, (unsigned long long)rsp.ctx, (unsigned)rsp.retval, rsp.flags);
    }

    bool matched = false;
    IOLockLock(s->lock);
    for (uint32_t k = 0; k < 2u; ++k) {
        InvokeSlot &sl = s->slots[k];
        if (sl.pendingActive && rsp.ctx == sl.pendingCtx) {
            sl.pendingRetval = rsp.retval;
            sl.pendingFlags  = rsp.flags;
            sl.pendingDone   = true;
            thread_wakeup(&sl.pendingDone);
            matched = true;
            break;
        }
    }
    IOLockUnlock(s->lock);

    if (!matched && idx < 32u) {
        logAppend("[frpc] RX#%u unmatched ctx=0x%llx\r\n", idx, (unsigned long long)rsp.ctx);
    }
}

// ---- Synchronous FastRPC invoke over GLINK (slot 0 = main, slot 1 = next2) ----
int32_t fastrpcInvoke(FastrpcState *s, uint32_t slotIdx, uint32_t pid, uint32_t tid,
                      uint32_t handle, uint32_t sc,
                      const ArgSpec *args, uint32_t inN, uint32_t outN,
                      uint32_t timeoutMs) {
    uint32_t total = inN + outN;
    if (slotIdx >= 2u || total > 8u) return kAeeBadParm;
    InvokeSlot &sl = s->slots[slotIdx];

    uint64_t metaDspAddr = 0;
    uint64_t metaSz      = 0;

    uint8_t *slotVa[8]   = {};
    uint32_t smallIdx    = 0;

    if (total > 0u) {
        bzero(sl.metaBuf.va, 4096u);
        auto *rpra  = reinterpret_cast<RemoteBuf64 *>(sl.metaBuf.va);
        auto *list  = reinterpret_cast<SmqInvokeBuf *>(sl.metaBuf.va + (size_t)total * 16u);
        auto *pages = reinterpret_cast<SmqPhyPage *>(sl.metaBuf.va + (size_t)total * 24u);

        for (uint32_t i = 0; i < total; ++i) {
            uint32_t len = args[i].len;
            if (len == 0u) {
                rpra[i].pv    = 0;
                rpra[i].len   = 0;
                list[i].num   = 0;
                list[i].pgidx = i;
                pages[i].addr = 0;
                pages[i].size = 0;
                continue;
            }
            uint64_t bufIova = 0;
            if (args[i].kind == 1u) {
                if (len > kLargeSlabSz) return kAeeBadParm;
                slotVa[i] = s->rxSlab.va;
                bufIova   = kRxSlabIova;
            } else if (args[i].kind == 2u) {
                if (len > kLargeSlabSz) return kAeeBadParm;
                slotVa[i] = s->txSlab.va;
                bufIova   = kTxSlabIova;
            } else {
                if (len > 4096u || smallIdx >= kSmallSlots) return kAeeBadParm;
                slotVa[i] = sl.smallBuf.va + (size_t)smallIdx * 4096u;
                bufIova   = sl.smallIova + (uint64_t)smallIdx * 4096ull;
                smallIdx++;
            }

            if (i < inN) {
                if (args[i].ptr && args[i].ptr != slotVa[i]) {
                    memcpy(slotVa[i], args[i].ptr, len);
                }
            } else {
                bzero(slotVa[i], len);
            }
            uint32_t pageSz = (len + 4095u) & ~4095u;
            cleanInvPoc(slotVa[i], pageSz);

            uint64_t dspAddr = kCb12SidPrefix | (bufIova & 0xffffffffull);
            rpra[i].pv    = bufIova; // 4K-aligned (page offset 0) and non-null
            rpra[i].len   = len;
            list[i].num   = 1u;
            list[i].pgidx = i;
            pages[i].addr = dspAddr;
            pages[i].size = pageSz;
        }
        cleanInvPoc(sl.metaBuf.va, 4096u);
        metaDspAddr = kCb12SidPrefix | (sl.metaIova & 0xffffffffull);
        metaSz      = 4096u;
    }

    IOLockLock(s->lock);
    uint64_t ctx     = ((++s->nextSeq) << 6) | kSensorsPd;
    sl.pendingCtx    = ctx;
    sl.pendingRetval = kAeeFailed;
    sl.pendingFlags  = 0;
    sl.pendingDone   = false;
    sl.pendingActive = true;
    IOLockUnlock(s->lock);

    SmqMsg msg = {};
    msg.pid    = pid;
    msg.tid    = tid;
    msg.ctx    = ctx;
    msg.handle = handle;
    msg.sc     = sc;
    msg.addr   = metaDspAddr;
    msg.size   = metaSz;

    int rc = peridot_adsp_send(s->chan, &msg, sizeof(msg));
    if (rc != 0) {
        __atomic_fetch_add(&s->txFail, 1u, __ATOMIC_RELAXED);
        IOLockLock(s->lock);
        sl.pendingActive = false;
        IOLockUnlock(s->lock);
        logAppend("[frpc] TX fail rc=%d slot=%u h=%u sc=0x%08x\r\n", rc, slotIdx, handle, sc);
        return -5;
    }
    __atomic_fetch_add(&s->txCount, 1u, __ATOMIC_RELAXED);

    uint64_t deadline = 0;
    if (timeoutMs > 0u) {
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    }

    IOLockLock(s->lock);
    while (!sl.pendingDone) {
        if (timeoutMs == 0u) {
            IOLockSleep(s->lock, &sl.pendingDone, THREAD_UNINT);
        } else {
            int wr = IOLockSleepDeadline(s->lock, &sl.pendingDone, deadline, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT && !sl.pendingDone) break;
        }
    }
    bool done   = sl.pendingDone;
    int32_t ret = sl.pendingRetval;
    sl.pendingActive = false;
    IOLockUnlock(s->lock);

    checkSmmuFault(s, slotIdx ? "next2" : "main");

    if (!done) {
        return -110; // ETIMEDOUT
    }

    for (uint32_t i = inN; i < total; ++i) {
        uint32_t len = args[i].len;
        if (len > 0u && slotVa[i]) {
            uint32_t pageSz = (len + 4095u) & ~4095u;
            cleanInvPoc(slotVa[i], pageSz);
            if (args[i].ptr && args[i].ptr != slotVa[i]) {
                memcpy(args[i].ptr, slotVa[i], len);
            }
        }
    }
    return ret;
}

// ---- Virtual FS (ROM + RAM-FS) for apps_std ----
const char *basenameOf(const char *p) {
    if (!p) return "";
    const char *last = p;
    for (const char *c = p; *c; ++c) {
        if (*c == '/') last = c + 1;
    }
    return last;
}

bool endsWith(const char *s, const char *suf) {
    size_t sl = strlen(s), fl = strlen(suf);
    return sl >= fl && strcmp(s + (sl - fl), suf) == 0;
}

bool strContains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        if (strncmp(p, needle, nl) == 0) return true;
    }
    return false;
}

void normalizePath(const char *in, char *out, size_t cap) {
    if (!in || !cap) return;
    const char *src = in;
    while (src[0] == '/' && src[1] == '/') src++;
    if (strncmp(src, "/persist/sensors/", 17) == 0) {
        frpc_snprintf(out, cap, "/mnt/vendor%s", src);
    } else {
        size_t len = strlen(src);
        if (len >= cap) len = cap - 1;
        memcpy(out, src, len);
        out[len] = '\0';
    }
    size_t ol = strlen(out);
    while (ol > 1 && out[ol - 1] == '/') out[--ol] = '\0';
}

int findRamFile(FastrpcState *s, const char *normPath) {
    for (uint32_t i = 0; i < kMaxRamFiles; ++i) {
        if (s->ramFiles[i].used && strcmp(s->ramFiles[i].path, normPath) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int findRomFile(const char *normPath) {
    for (uint32_t i = 0; i < kPeridotSensorRomFileCount; ++i) {
        if (strcmp(kPeridotSensorRomFiles[i].path, normPath) == 0) return (int)i;
    }
    const char *base = basenameOf(normPath);
    if (strncmp(normPath, "/vendor/etc/sensors/config/", 27) == 0 ||
        strncmp(normPath, "/odm/etc/sensors/config/", 24) == 0 ||
        strncmp(normPath, "/vendor/etc/sensors/", 20) == 0 ||
        normPath[0] != '/') {
        for (uint32_t i = 0; i < kPeridotSensorRomFileCount; ++i) {
            if (strcmp(basenameOf(kPeridotSensorRomFiles[i].path), base) == 0) {
                return (int)i;
            }
        }
    }
    if (strcmp(base, "sns_reg_config") == 0 || strcmp(base, "json.lst") == 0 || endsWith(base, ".json")) {
        if (!strContains(normPath, "/persist/")) {
            for (uint32_t i = 0; i < kPeridotSensorRomFileCount; ++i) {
                if (strcmp(basenameOf(kPeridotSensorRomFiles[i].path), base) == 0) {
                    return (int)i;
                }
            }
        }
    }
    return -1;
}

int createOrTruncRamFile(FastrpcState *s, const char *normPath, bool trunc) {
    int idx = findRamFile(s, normPath);
    if (idx >= 0) {
        if (trunc) s->ramFiles[idx].size = 0;
        return idx;
    }
    for (uint32_t i = 0; i < kMaxRamFiles; ++i) {
        if (!s->ramFiles[i].used) {
            s->ramFiles[i].used = true;
            frpc_snprintf(s->ramFiles[i].path, kPathMax, "%s", normPath);
            s->ramFiles[i].data = nullptr;
            s->ramFiles[i].size = 0;
            s->ramFiles[i].cap  = 0;
            return (int)i;
        }
    }
    return -1;
}

bool ramFileEnsureCap(FastrpcState *s, RamFile &rf, uint32_t need) {
    if (need <= rf.cap) return true;
    if (need > kMaxRamFileSz) return false;
    uint32_t newCap = rf.cap ? rf.cap : 512u;
    while (newCap < need) newCap <<= 1;
    if (newCap > kMaxRamFileSz) newCap = kMaxRamFileSz;
    if (s->ramTotalBytes + (newCap - rf.cap) > kMaxRamTotal) return false;

    uint8_t *nb = reinterpret_cast<uint8_t *>(IOMallocData(newCap));
    if (!nb) return false;
    if (rf.data && rf.size > 0u) memcpy(nb, rf.data, rf.size);
    if (rf.data && rf.cap > 0u) IOFreeData(rf.data, rf.cap);
    s->ramTotalBytes += (newCap - rf.cap);
    rf.data = nb;
    rf.cap  = newCap;
    return true;
}

int allocFd(FastrpcState *s) {
    for (uint32_t i = 0; i < kMaxOpenFds; ++i) {
        if (!s->fds[i].used) {
            bzero(&s->fds[i], sizeof(s->fds[i]));
            s->fds[i].used = true;
            return (int)(i + 1u);
        }
    }
    return -1;
}

OpenFile *getFd(FastrpcState *s, uint32_t fd) {
    if (fd == 0u || fd > kMaxOpenFds) return nullptr;
    OpenFile *f = &s->fds[fd - 1u];
    return f->used ? f : nullptr;
}

const uint8_t *fdData(FastrpcState *s, const OpenFile *f, uint32_t *outLen) {
    if (f->isRom) {
        const PeridotRomFile &rf = kPeridotSensorRomFiles[f->index];
        *outLen = rf.size;
        return rf.data;
    } else {
        const RamFile &rf = s->ramFiles[f->index];
        *outLen = rf.size;
        return rf.data;
    }
}

int32_t vfsOpen(FastrpcState *s, const char *rawPath, const char *mode, uint32_t *outFd) {
    char path[kPathMax];
    normalizePath(rawPath, path, sizeof(path));

    bool wantWrite  = (mode && (strContains(mode, "w") || strContains(mode, "a") || strContains(mode, "+")));
    bool wantTrunc  = (mode && strContains(mode, "w"));
    bool wantAppend = (mode && strContains(mode, "a"));

    if (wantWrite) {
        int ridx = createOrTruncRamFile(s, path, wantTrunc);
        if (ridx < 0) return kAeeFailed;
        if (!wantTrunc && s->ramFiles[ridx].size == 0u) {
            int romIdx = findRomFile(path);
            if (romIdx >= 0 && ramFileEnsureCap(s, s->ramFiles[ridx], kPeridotSensorRomFiles[romIdx].size)) {
                memcpy(s->ramFiles[ridx].data, kPeridotSensorRomFiles[romIdx].data, kPeridotSensorRomFiles[romIdx].size);
                s->ramFiles[ridx].size = kPeridotSensorRomFiles[romIdx].size;
            }
        }
        int fd = allocFd(s);
        if (fd < 0) return kAeeFailed;
        OpenFile *of = &s->fds[fd - 1];
        of->isRom    = false;
        of->writable = true;
        of->index    = (uint32_t)ridx;
        of->pos      = wantAppend ? s->ramFiles[ridx].size : 0u;
        *outFd = (uint32_t)fd;
        s->revFopenOk++;
        if (s->revFopenOk <= 48u) {
            logAppend("[frpc] fopen W ok fd=%u path='%s' mode='%s'\r\n", *outFd, path, mode ? mode : "");
        }
        return kAeeSuccess;
    }

    int ridx = findRamFile(s, path);
    if (ridx >= 0) {
        int fd = allocFd(s);
        if (fd < 0) return kAeeFailed;
        OpenFile *of = &s->fds[fd - 1];
        of->isRom = false;
        of->index = (uint32_t)ridx;
        *outFd = (uint32_t)fd;
        s->revFopenOk++;
        if (s->revFopenOk <= 48u) {
            logAppend("[frpc] fopen RAM ok fd=%u path='%s' sz=%u\r\n", *outFd, path, s->ramFiles[ridx].size);
        }
        return kAeeSuccess;
    }

    int romIdx = findRomFile(path);
    if (romIdx >= 0) {
        int fd = allocFd(s);
        if (fd < 0) return kAeeFailed;
        OpenFile *of = &s->fds[fd - 1];
        of->isRom = true;
        of->index = (uint32_t)romIdx;
        *outFd = (uint32_t)fd;
        s->revFopenOk++;
        if (s->revFopenOk <= 48u) {
            logAppend("[frpc] fopen ROM ok fd=%u path='%s'->'%s' sz=%u\r\n",
                      *outFd, path, kPeridotSensorRomFiles[romIdx].path,
                      kPeridotSensorRomFiles[romIdx].size);
        }
        return kAeeSuccess;
    }

    s->revFopenMiss++;
    if (s->revFopenMiss <= 48u) {
        logAppend("[frpc] fopen MISS path='%s' mode='%s'\r\n", path, mode ? mode : "");
    }
    return kAeeNoSuch;
}

bool isKnownVirtualDir(const char *normPath) {
    return strcmp(normPath, "/vendor/etc/sensors") == 0 ||
           strcmp(normPath, "/vendor/etc/sensors/config") == 0 ||
           strcmp(normPath, "/odm/etc/sensors") == 0 ||
           strcmp(normPath, "/odm/etc/sensors/config") == 0 ||
           strcmp(normPath, "/mnt/vendor/persist/sensors") == 0 ||
           strcmp(normPath, "/mnt/vendor/persist/sensors/registry") == 0 ||
           strcmp(normPath, "/mnt/vendor/persist/sensors/registry/registry") == 0 ||
           strcmp(normPath, "/sys/devices/soc0") == 0;
}

// ---- apps_std reverse RPC dispatcher (method IDs & layouts verified from libsdsprpc.so) ----
inline uint32_t rdU32(const uint8_t *p) { uint32_t v = 0; memcpy(&v, p, 4u); return v; }
inline uint64_t rdU64(const uint8_t *p) { uint64_t v = 0; memcpy(&v, p, 8u); return v; }
inline void wrU32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4u); }
inline void wrU64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8u); }

void copySafeCstr(const RevBuf &b, char *dst, size_t cap) {
    if (!cap) return;
    if (!b.ptr || b.len == 0u) { dst[0] = '\0'; return; }
    size_t n = b.len;
    if (n >= cap) n = cap - 1;
    memcpy(dst, b.ptr, n);
    dst[n] = '\0';
}

int32_t handleAppsStd(FastrpcState *s, uint32_t sc, RevBuf *inB, uint32_t inN, RevBuf *outB, uint32_t outN) {
    uint32_t method = (sc >> 24) & 0x1fu;

    switch (method) {
    case 0: { // fopen
        if (inN < 3u || outN < 1u || inB[0].len < 8u || outB[0].len < 4u) return kAeeBadParm;
        char name[kPathMax], mode[16];
        copySafeCstr(inB[1], name, sizeof(name));
        copySafeCstr(inB[2], mode, sizeof(mode));
        uint32_t fd = 0;
        int32_t rc = vfsOpen(s, name, mode, &fd);
        if (rc == kAeeSuccess) wrU32(outB[0].ptr, fd);
        return rc;
    }
    case 1: { // freopen
        if (inN < 3u || outN < 1u || inB[0].len < 12u || outB[0].len < 4u) return kAeeBadParm;
        uint32_t oldFd = rdU32(inB[0].ptr);
        if (OpenFile *of = getFd(s, oldFd)) of->used = false;
        char name[kPathMax], mode[16];
        copySafeCstr(inB[1], name, sizeof(name));
        copySafeCstr(inB[2], mode, sizeof(mode));
        uint32_t fd = 0;
        int32_t rc = vfsOpen(s, name, mode, &fd);
        if (rc == kAeeSuccess) wrU32(outB[0].ptr, fd);
        return rc;
    }
    case 2:  // fflush
    case 23: // fsync
        return kAeeSuccess;
    case 3: { // fclose
        if (inN < 1u || inB[0].len < 4u) return kAeeBadParm;
        uint32_t fd = rdU32(inB[0].ptr);
        if (OpenFile *of = getFd(s, fd)) of->used = false;
        return kAeeSuccess;
    }
    case 4: { // fread
        if (inN < 1u || outN < 2u || inB[0].len < 8u || outB[0].len < 8u) return kAeeBadParm;
        uint32_t fd = rdU32(inB[0].ptr);
        uint32_t req = rdU32(inB[0].ptr + 4u);
        OpenFile *of = getFd(s, fd);
        if (!of) return kAeeBadParm;
        uint32_t sz = 0;
        const uint8_t *data = fdData(s, of, &sz);
        if (req > outB[1].len) req = outB[1].len;
        uint32_t avail = (of->pos < sz) ? (sz - of->pos) : 0u;
        uint32_t take = (req < avail) ? req : avail;
        if (take > 0u && data && outB[1].ptr) {
            memcpy(outB[1].ptr, data + of->pos, take);
            of->pos += take;
        }
        uint32_t eof = (take < req || of->pos >= sz) ? 1u : 0u;
        of->eof = (eof != 0u);
        wrU32(outB[0].ptr, take);
        wrU32(outB[0].ptr + 4u, eof);
        s->revFread++;
        return kAeeSuccess;
    }
    case 5: { // fwrite
        if (inN < 2u || outN < 1u || inB[0].len < 8u || outB[0].len < 8u) return kAeeBadParm;
        uint32_t fd  = rdU32(inB[0].ptr);
        uint32_t len = rdU32(inB[0].ptr + 4u);
        OpenFile *of = getFd(s, fd);
        if (!of || of->isRom || !of->writable) return kAeeBadParm;
        if (len > inB[1].len) len = inB[1].len;
        RamFile &rf = s->ramFiles[of->index];
        uint32_t endPos = of->pos + len;
        if (!ramFileEnsureCap(s, rf, endPos)) return kAeeFailed;
        if (len > 0u && inB[1].ptr) {
            memcpy(rf.data + of->pos, inB[1].ptr, len);
            of->pos = endPos;
            if (endPos > rf.size) rf.size = endPos;
        }
        wrU32(outB[0].ptr, len);
        wrU32(outB[0].ptr + 4u, 0u);
        s->revFwrite++;
        return kAeeSuccess;
    }
    case 8: { // ftell
        if (inN < 1u || outN < 1u || inB[0].len < 4u || outB[0].len < 4u) return kAeeBadParm;
        OpenFile *of = getFd(s, rdU32(inB[0].ptr));
        if (!of) return kAeeBadParm;
        wrU32(outB[0].ptr, of->pos);
        return kAeeSuccess;
    }
    case 9: { // fseek
        if (inN < 1u || inB[0].len < 12u) return kAeeBadParm;
        OpenFile *of = getFd(s, rdU32(inB[0].ptr));
        if (!of) return kAeeBadParm;
        int32_t off = (int32_t)rdU32(inB[0].ptr + 4u);
        uint32_t whence = rdU32(inB[0].ptr + 8u);
        uint32_t sz = 0;
        (void)fdData(s, of, &sz);
        int64_t base = (whence == 0u) ? 0 : (whence == 1u ? (int64_t)of->pos : (int64_t)sz);
        int64_t np = base + off;
        if (np < 0) np = 0;
        if (np > (int64_t)sz) np = (int64_t)sz;
        of->pos = (uint32_t)np;
        of->eof = false;
        return kAeeSuccess;
    }
    case 10: { // flen
        if (inN < 1u || outN < 1u || inB[0].len < 4u || outB[0].len < 8u) return kAeeBadParm;
        OpenFile *of = getFd(s, rdU32(inB[0].ptr));
        if (!of) return kAeeBadParm;
        uint32_t sz = 0;
        (void)fdData(s, of, &sz);
        wrU64(outB[0].ptr, (uint64_t)sz);
        return kAeeSuccess;
    }
    case 11: { // rewind
        if (inN < 1u || inB[0].len < 4u) return kAeeBadParm;
        OpenFile *of = getFd(s, rdU32(inB[0].ptr));
        if (!of) return kAeeBadParm;
        of->pos = 0;
        of->eof = false;
        return kAeeSuccess;
    }
    case 12: { // feof
        if (inN < 1u || outN < 1u || inB[0].len < 4u || outB[0].len < 4u) return kAeeBadParm;
        OpenFile *of = getFd(s, rdU32(inB[0].ptr));
        if (!of) return kAeeBadParm;
        wrU32(outB[0].ptr, of->eof ? 1u : 0u);
        return kAeeSuccess;
    }
    case 13: { // ferror
        if (inN < 1u || outN < 1u || inB[0].len < 4u || outB[0].len < 4u) return kAeeBadParm;
        OpenFile *of = getFd(s, rdU32(inB[0].ptr));
        if (!of) return kAeeBadParm;
        wrU32(outB[0].ptr, (uint32_t)of->err);
        return kAeeSuccess;
    }
    case 14: { // clearerr
        if (inN < 1u || inB[0].len < 4u) return kAeeBadParm;
        if (OpenFile *of = getFd(s, rdU32(inB[0].ptr))) { of->err = 0; of->eof = false; }
        return kAeeSuccess;
    }
    case 16: { // getenv
        if (inN < 2u || outN < 2u || inB[0].len < 8u || outB[0].len < 4u) return kAeeBadParm;
        char name[64];
        copySafeCstr(inB[1], name, sizeof(name));
        const char *val = nullptr;
        if (strcmp(name, "ADSP_LIBRARY_PATH") == 0 || strcmp(name, "DSP_LIBRARY_PATH") == 0) {
            val = "/vendor/etc/sensors;/odm/etc/sensors/config;/vendor/etc/sensors/config;/vendor/dsp/adsp";
        }
        if (s->revTotal <= 48u) {
            logAppend("[frpc] getenv '%s' -> %s\r\n", name, val ? "HIT" : "NONE");
        }
        if (!val) return kAeeNoSuch;
        uint32_t vlen = (uint32_t)strlen(val) + 1u;
        wrU32(outB[0].ptr, vlen);
        if (outB[1].ptr && outB[1].len > 0u) {
            uint32_t cpy = (vlen < outB[1].len) ? vlen : outB[1].len;
            memcpy(outB[1].ptr, val, cpy);
            outB[1].ptr[cpy - 1u] = '\0';
        }
        return kAeeSuccess;
    }
    case 19: { // fopen_with_env
        if (inN < 5u || outN < 1u || inB[0].len < 16u || outB[0].len < 4u) return kAeeBadParm;
        char name[kPathMax], mode[16];
        copySafeCstr(inB[3], name, sizeof(name));
        copySafeCstr(inB[4], mode, sizeof(mode));
        uint32_t fd = 0;
        int32_t rc = vfsOpen(s, name, mode, &fd);
        if (rc == kAeeSuccess) wrU32(outB[0].ptr, fd);
        return rc;
    }
    case 20: { // fgets
        if (inN < 1u || outN < 2u || inB[0].len < 8u || outB[0].len < 4u) return kAeeBadParm;
        uint32_t fd = rdU32(inB[0].ptr);
        uint32_t maxLen = rdU32(inB[0].ptr + 4u);
        OpenFile *of = getFd(s, fd);
        if (!of) return kAeeBadParm;
        if (maxLen > outB[1].len) maxLen = outB[1].len;
        uint32_t sz = 0;
        const uint8_t *data = fdData(s, of, &sz);
        if (of->pos >= sz || maxLen == 0u) {
            of->eof = true;
            wrU32(outB[0].ptr, 1u);
            if (outB[1].ptr && outB[1].len > 0u) outB[1].ptr[0] = '\0';
            return kAeeSuccess;
        }
        uint32_t i = 0;
        while (i + 1u < maxLen && of->pos < sz) {
            uint8_t ch = data[of->pos++];
            outB[1].ptr[i++] = ch;
            if (ch == '\n') break;
        }
        outB[1].ptr[i] = '\0';
        uint32_t eof = (i == 0u) ? 1u : 0u;
        of->eof = (eof != 0u);
        wrU32(outB[0].ptr, eof);
        s->revFread++;
        return kAeeSuccess;
    }
    case 22: { // fileExists
        if (inN < 2u || outN < 1u || outB[0].len < 1u) return kAeeBadParm;
        char raw[kPathMax], norm[kPathMax];
        copySafeCstr(inB[1], raw, sizeof(raw));
        normalizePath(raw, norm, sizeof(norm));
        bool ex = (findRamFile(s, norm) >= 0) || (findRomFile(norm) >= 0) || isKnownVirtualDir(norm);
        outB[0].ptr[0] = ex ? 1u : 0u;
        if (s->revTotal <= 48u) {
            logAppend("[frpc] fileExists '%s' -> %d\r\n", norm, ex ? 1 : 0);
        }
        return kAeeSuccess;
    }
    case 24: { // fremove
        if (inN < 2u) return kAeeBadParm;
        char raw[kPathMax], norm[kPathMax];
        copySafeCstr(inB[1], raw, sizeof(raw));
        normalizePath(raw, norm, sizeof(norm));
        int ridx = findRamFile(s, norm);
        if (ridx >= 0) {
            if (s->ramFiles[ridx].data && s->ramFiles[ridx].cap > 0u) {
                IOFreeData(s->ramFiles[ridx].data, s->ramFiles[ridx].cap);
                s->ramTotalBytes -= s->ramFiles[ridx].cap;
            }
            bzero(&s->ramFiles[ridx], sizeof(s->ramFiles[ridx]));
            return kAeeSuccess;
        }
        return kAeeNoSuch;
    }
    case 26: { // opendir
        if (inN < 2u || outN < 1u || outB[0].len < 8u) return kAeeBadParm;
        char raw[kPathMax], norm[kPathMax];
        copySafeCstr(inB[1], raw, sizeof(raw));
        normalizePath(raw, norm, sizeof(norm));
        for (uint32_t i = 0; i < kMaxOpenDirs; ++i) {
            if (!s->dirs[i].used) {
                s->dirs[i].used = true;
                frpc_snprintf(s->dirs[i].prefix, kPathMax, "%s", norm);
                s->dirs[i].cursor = 0;
                wrU64(outB[0].ptr, 0x2001ull + i);
                if (s->revTotal <= 48u) logAppend("[frpc] opendir '%s' -> h=0x%x\r\n", norm, 0x2001u + i);
                return kAeeSuccess;
            }
        }
        return kAeeFailed;
    }
    case 27: { // closedir
        if (inN < 1u || inB[0].len < 8u) return kAeeBadParm;
        uint64_t dh = rdU64(inB[0].ptr);
        if (dh >= 0x2001ull && dh < 0x2001ull + kMaxOpenDirs) {
            s->dirs[dh - 0x2001ull].used = false;
        }
        return kAeeSuccess;
    }
    case 28: { // readdir
        if (inN < 1u || outN < 1u || inB[0].len < 8u || outB[0].len < 264u) return kAeeBadParm;
        uint64_t dh = rdU64(inB[0].ptr);
        if (dh < 0x2001ull || dh >= 0x2001ull + kMaxOpenDirs || !s->dirs[dh - 0x2001ull].used) {
            return kAeeBadParm;
        }
        OpenDir &od = s->dirs[dh - 0x2001ull];
        bzero(outB[0].ptr, 264u);
        size_t plen = strlen(od.prefix);
        uint32_t totalEntries = kPeridotSensorRomFileCount + kMaxRamFiles;
        while (od.cursor < totalEntries) {
            uint32_t c = od.cursor++;
            const char *fp = nullptr;
            if (c < kPeridotSensorRomFileCount) {
                fp = kPeridotSensorRomFiles[c].path;
            } else {
                const RamFile &rf = s->ramFiles[c - kPeridotSensorRomFileCount];
                if (rf.used) fp = rf.path;
            }
            if (!fp) continue;
            if (strncmp(fp, od.prefix, plen) == 0 && fp[plen] == '/' && !strContains(fp + plen + 1, "/")) {
                wrU32(outB[0].ptr, c + 100u);
                frpc_snprintf(reinterpret_cast<char *>(outB[0].ptr + 4u), 256u, "%s", fp + plen + 1);
                wrU32(outB[0].ptr + 260u, 0u);
                return kAeeSuccess;
            }
        }
        wrU32(outB[0].ptr + 260u, 1u);
        return kAeeSuccess;
    }
    case 29: // mkdir
    case 30: // rmdir
        return kAeeSuccess;
    case 31: { // QAIC ext dispatch (libsdsprpc.so 0x51368: ext=in[0][0], 31=apps_std_stat)
        if (inN < 1u || inB[0].len < 4u) return kAeeBadParm;
        uint32_t ext = rdU32(inB[0].ptr);
        if ((ext == 31u || ext == 0u) && inN >= 2u && outN >= 1u && outB[0].len >= 96u) {
            char raw[kPathMax], norm[kPathMax];
            copySafeCstr(inB[1], raw, sizeof(raw));
            normalizePath(raw, norm, sizeof(norm));
            bzero(outB[0].ptr, outB[0].len);
            uint64_t fsz = 0;
            uint64_t fino = 1u;
            uint32_t fmode = 0;
            int ridx = findRamFile(s, norm);
            if (ridx >= 0) {
                fsz = s->ramFiles[ridx].size;
                fino = 200u + (uint64_t)ridx;
                fmode = 0100644u;
            } else {
                int romIdx = findRomFile(norm);
                if (romIdx >= 0) {
                    fsz = kPeridotSensorRomFiles[romIdx].size;
                    fino = 100u + (uint64_t)romIdx;
                    fmode = 0100444u;
                } else if (isKnownVirtualDir(norm)) {
                    fsz = 4096u;
                    fino = 50u;
                    fmode = 0040755u;
                } else {
                    if (s->revTotal <= 64u) logAppend("[frpc] stat MISS raw='%s' norm='%s'\r\n", raw, norm);
                    return kAeeNoSuch;
                }
            }
            // Exact apps_std_STAT layout verified from libsdsprpc.so 0x54744..0x54768:
            // +0x00=0, +0x08=dev, +0x10=ino, +0x18=mode(u32), +0x1c=nlink(u32), +0x20=rdev, +0x28=size(u64), +0x30/40/50=times
            wrU64(outB[0].ptr + 0x00u, 0ull);
            wrU64(outB[0].ptr + 0x08u, 1ull);
            wrU64(outB[0].ptr + 0x10u, fino);
            wrU32(outB[0].ptr + 0x18u, fmode);
            wrU32(outB[0].ptr + 0x1cu, 1u);
            wrU64(outB[0].ptr + 0x20u, 0ull);
            wrU64(outB[0].ptr + 0x28u, fsz);
            wrU64(outB[0].ptr + 0x30u, 1700000000ull);
            wrU64(outB[0].ptr + 0x40u, 1700000000ull);
            wrU64(outB[0].ptr + 0x50u, 1700000000ull);
            if (s->revTotal <= 64u) logAppend("[frpc] stat HIT '%s' sz=%llu mode=0%o\r\n", norm, (unsigned long long)fsz, fmode);
            return kAeeSuccess;
        }
        if (ext == 32u && inB[0].len >= 12u) { // apps_std_ftrunc(fd, offset)
            uint32_t fd = rdU32(inB[0].ptr + 4u);
            int32_t off = (int32_t)rdU32(inB[0].ptr + 8u);
            OpenFile *of = getFd(s, fd);
            if (!of || of->isRom || off < 0) return kAeeBadParm;
            RamFile &rf = s->ramFiles[of->index];
            if ((uint32_t)off <= rf.size) {
                rf.size = (uint32_t)off;
            } else if (ramFileEnsureCap(s, rf, (uint32_t)off)) {
                bzero(rf.data + rf.size, (uint32_t)off - rf.size);
                rf.size = (uint32_t)off;
            } else {
                return kAeeFailed;
            }
            return kAeeSuccess;
        }
        if (ext == 33u && inN >= 3u) { // apps_std_frename(oldpath, newpath)
            char rawOld[kPathMax], normOld[kPathMax];
            char rawNew[kPathMax], normNew[kPathMax];
            copySafeCstr(inB[1], rawOld, sizeof(rawOld));
            copySafeCstr(inB[2], rawNew, sizeof(rawNew));
            normalizePath(rawOld, normOld, sizeof(normOld));
            normalizePath(rawNew, normNew, sizeof(normNew));
            int oldIdx = findRamFile(s, normOld);
            if (oldIdx < 0) {
                int romIdx = findRomFile(normOld);
                if (romIdx >= 0) {
                    oldIdx = createOrTruncRamFile(s, normOld, true);
                    if (oldIdx >= 0 && ramFileEnsureCap(s, s->ramFiles[oldIdx], kPeridotSensorRomFiles[romIdx].size)) {
                        memcpy(s->ramFiles[oldIdx].data, kPeridotSensorRomFiles[romIdx].data, kPeridotSensorRomFiles[romIdx].size);
                        s->ramFiles[oldIdx].size = kPeridotSensorRomFiles[romIdx].size;
                    }
                }
            }
            if (oldIdx < 0) {
                if (s->revFrename <= 24u) logAppend("[frpc] frename MISS '%s'->'%s'\r\n", normOld, normNew);
                return kAeeNoSuch;
            }
            int dstIdx = findRamFile(s, normNew);
            if (dstIdx >= 0 && dstIdx != oldIdx) {
                if (s->ramFiles[dstIdx].data && s->ramFiles[dstIdx].cap > 0u) {
                    IOFreeData(s->ramFiles[dstIdx].data, s->ramFiles[dstIdx].cap);
                    s->ramTotalBytes -= s->ramFiles[dstIdx].cap;
                }
                bzero(&s->ramFiles[dstIdx], sizeof(s->ramFiles[dstIdx]));
            }
            frpc_snprintf(s->ramFiles[oldIdx].path, kPathMax, "%s", normNew);
            s->revFrename++;
            if (s->revFrename <= 24u) {
                logAppend("[frpc] frename#%u '%s' -> '%s' sz=%u\r\n",
                          s->revFrename, basenameOf(normOld), basenameOf(normNew), s->ramFiles[oldIdx].size);
            }
            return kAeeSuccess;
        }
        s->revUnknown++;
        char extra[64] = {};
        if (inN >= 2u) copySafeCstr(inB[1], extra, sizeof(extra));
        if (s->revUnknown <= 24u) logAppend("[frpc] apps_std m=31 ext=%u in=%u out=%u s1='%s'\r\n", ext, inN, outN, extra);
        return kAeeUnsupported;
    }
    default:
        s->revUnknown++;
        if (s->revUnknown <= 32u) {
            logAppend("[frpc] apps_std UNHANDLED m=%u sc=0x%08x in=%u out=%u\r\n", method, sc, inN, outN);
        }
        return kAeeUnsupported;
    }
}

// ---- Background reverse-RPC listener thread (slot 1, tid=2) ----
void fastrpcNext2Worker(void *arg, wait_result_t) {
    FastrpcState *s = reinterpret_cast<FastrpcState *>(arg);
    if (!s) return;

    uint32_t prevCtx = 0u;
    int32_t  prevRes = -1;
    uint32_t prevOutLen = 0;

    s->next2Running = true;
    logAppend("[frpc] next2 thread started (slot=1 rxCap=%u)\r\n", kLargeSlabSz);

    for (;;) {
        uint32_t in0[4] = { prevCtx, (uint32_t)prevRes, prevOutLen, kLargeSlabSz };
        uint32_t out0[4] = { 0, 0, 0, 0 };

        ArgSpec args[4] = {
            { in0,          16u,          0u },
            { s->txSlab.va, prevOutLen,   2u },
            { out0,         16u,          0u },
            { s->rxSlab.va, kLargeSlabSz, 1u },
        };

        int32_t nrc = fastrpcInvoke(s, 1u, kSensorsTgid, 2u, kHandleListener, kScListenerNext2, args, 2u, 2u, 0u);
        if (nrc == -110) {
            continue;
        }
        if (nrc != 0) {
            logAppend("[frpc] next2 err=%d (0x%x); sleep 500ms\r\n", nrc, (unsigned)nrc);
            prevCtx = 0u;
            prevRes = -1;
            prevOutLen = 0;
            IOSleep(500);
            continue;
        }

        uint32_t ctx    = out0[0];
        uint32_t handle = out0[1];
        uint32_t sc     = out0[2];
        uint32_t reqLen = out0[3];
        uint32_t inN    = (sc >> 16) & 0xffu;
        uint32_t outN   = (sc >> 8)  & 0xffu;
        uint32_t method = (sc >> 24) & 0xffu;

        s->revTotal++;
        if (s->revTotal <= 64u) {
            logAppend("[frpc] REV#%u ctx=0x%x h=0x%x sc=0x%08x (m=%u in=%u out=%u) req=%u\r\n",
                      s->revTotal, ctx, handle, sc, method, inN, outN, reqLen);
        }

        if (reqLen > kLargeSlabSz || inN > 16u || outN > 16u) {
            logAppend("[frpc] REV#%u invalid reqLen=%u in=%u out=%u\r\n", s->revTotal, reqLen, inN, outN);
            prevCtx = ctx;
            prevRes = kAeeBadParm;
            prevOutLen = 0;
            continue;
        }

        RevBuf inB[16]  = {};
        RevBuf outB[16] = {};
        uint32_t pos = 0;
        bool unpackOk = true;
        for (uint32_t i = 0; i < inN; ++i) {
            if (pos + 4u > kLargeSlabSz) { unpackOk = false; break; }
            uint32_t blen = rdU32(s->rxSlab.va + pos);
            pos += 4u;
            inB[i].len = blen;
            if (blen > 0u) {
                pos = (pos + 7u) & ~7u;
                if (pos + blen > kLargeSlabSz) { unpackOk = false; break; }
                inB[i].ptr = s->rxSlab.va + pos;
                pos += blen;
            }
        }
        for (uint32_t j = 0; j < outN && unpackOk; ++j) {
            if (pos + 4u > kLargeSlabSz) { unpackOk = false; break; }
            outB[j].len = rdU32(s->rxSlab.va + pos);
            pos += 4u;
        }

        if (!unpackOk) {
            logAppend("[frpc] REV#%u unpack overflow\r\n", s->revTotal);
            prevCtx = ctx;
            prevRes = kAeeBadParm;
            prevOutLen = 0;
            continue;
        }

        uint32_t outPos = 0;
        bool packOk = true;
        for (uint32_t j = 0; j < outN; ++j) {
            if (outPos + 4u > kLargeSlabSz) { packOk = false; break; }
            wrU32(s->txSlab.va + outPos, outB[j].len);
            outPos += 4u;
            if (outB[j].len > 0u) {
                outPos = (outPos + 7u) & ~7u;
                if (outPos + outB[j].len > kLargeSlabSz) { packOk = false; break; }
                outB[j].ptr = s->txSlab.va + outPos;
                bzero(outB[j].ptr, outB[j].len);
                outPos += outB[j].len;
            }
        }

        if (!packOk) {
            logAppend("[frpc] REV#%u outBufs overflow\r\n", s->revTotal);
            prevCtx = ctx;
            prevRes = kAeeBadParm;
            prevOutLen = 0;
            continue;
        }

        int32_t res = kAeeUnsupported;
        if (handle == 0u) {
            if (method == 0u && inN >= 2u && outN >= 1u && outB[0].len >= 4u) {
                char mod[96];
                copySafeCstr(inB[1], mod, sizeof(mod));
                logAppend("[frpc] REV open mod='%s'\r\n", mod);
                if (strContains(mod, "apps_std")) {
                    wrU32(outB[0].ptr, kLocalAppsStdHandle);
                    s->revOpenAppsStd++;
                    res = kAeeSuccess;
                } else if (strContains(mod, "apps_mem")) {
                    wrU32(outB[0].ptr, kLocalAppsMemHandle);
                    res = kAeeSuccess;
                } else {
                    res = kAeeNoSuch;
                }
            } else if (method == 1u) {
                res = kAeeSuccess;
            } else {
                s->revUnknown++;
                logAppend("[frpc] REV h=0 unknown m=%u sc=0x%08x\r\n", method, sc);
                res = kAeeUnsupported;
            }
        } else if (handle == kLocalAppsStdHandle) {
            res = handleAppsStd(s, sc, inB, inN, outB, outN);
        } else {
            s->revUnknown++;
            if (s->revUnknown <= 32u) {
                logAppend("[frpc] REV unknown h=0x%x m=%u sc=0x%08x\r\n", handle, method, sc);
            }
            res = kAeeUnsupported;
        }

        prevCtx    = ctx;
        prevRes    = res;
        prevOutLen = (res == kAeeSuccess) ? outPos : 0u;

        if (s->revTotal == 8u || s->revTotal == 40u || s->revTotal == 120u || s->revTotal == 300u) {
            s->reprobeTriggers++;
            (void)peridot_sensor_reprobe();
        }
    }
}

void fastrpcWorker(void *arg, wait_result_t) {
    FastrpcState *s = reinterpret_cast<FastrpcState *>(arg);
    if (!s) return;

    logAppend("[frpc] worker start (f349g: frename+256ramfs + qrtr-resume-fix + ATTACH_SENSORS pd=2): waiting for GLINK UP...\r\n");

    for (uint32_t i = 0; i < 150u && !__atomic_load_n(&s->chanUp, __ATOMIC_ACQUIRE); ++i) {
        IOSleep(100);
    }
    if (!__atomic_load_n(&s->chanUp, __ATOMIC_ACQUIRE)) {
        logAppend("[frpc] TIMEOUT waiting for fastrpcglink-apps-dsp UP\r\n");
        return;
    }

    // Settle delay (3s) so WPSS & AudioReach SMMU banks are completely stable first
    IOSleep(3000);

    if (!setupCb12SmmuStage1(s)) {
        return;
    }

    // Step 1: FASTRPC_INIT_ATTACH_SENSORS (slot 0, pid=0 kernel msg, tid=1, ctx|=2)
    {
        uint32_t tgid = kSensorsTgid;
        ArgSpec args[1] = {
            { &tgid, 4u, 0u },
        };
        int32_t rc = fastrpcInvoke(s, 0u, 0u, 1u, kHandleInit, kScInitAttach, args, 1u, 0u, 5000u);
        s->rcCreateStatic = rc;
        s->createStaticDone = (rc == 0);
        logAppend("[frpc] Step1 ATTACH_SENSORS(tgid=%u, pd=2) rc=%d (0x%x)\r\n", tgid, rc, (unsigned)rc);
        if (rc != 0) checkSmmuFault(s, "attach_sensors");
    }

    // Step 2: adsp_listener_init2 (slot 0, tid=1)
    {
        int32_t rc = fastrpcInvoke(s, 0u, kSensorsTgid, 1u, kHandleListener, kScListenerInit2, nullptr, 0u, 0u, 5000u);
        s->rcListenerInit = rc;
        s->listenerInitDone = (rc == 0);
        logAppend("[frpc] Step2 adsp_listener_init2 rc=%d (0x%x)\r\n", rc, (unsigned)rc);
    }

    // Step 2b: Start concurrent reverse-RPC listener thread BEFORE open/register!
    if (s->listenerInitDone) {
        thread_t nth = nullptr;
        if (kernel_thread_start(fastrpcNext2Worker, s, &nth) == KERN_SUCCESS && nth) {
            thread_deallocate(nth);
            IOSleep(100);
        } else {
            logAppend("[frpc] FAIL: start next2 thread\r\n");
        }
    }

    // Step 3: remote_handle_open("adsp_default_listener") (slot 0, tid=1, sc=0x00020200)
    {
        static const char kUri[] = "adsp_default_listener";
        uint32_t in0[2] = { (uint32_t)sizeof(kUri), 255u };
        uint32_t out0[2] = { 0u, 0u };
        char errBuf[256] = {};
        ArgSpec args[4] = {
            { in0,          8u,                       0u },
            { (void *)kUri, (uint32_t)sizeof(kUri),   0u },
            { out0,         8u,                       0u },
            { errBuf,       255u,                     0u },
        };
        int32_t rc = fastrpcInvoke(s, 0u, kSensorsTgid, 1u, kHandleOpen, kScRemoteOpen, args, 2u, 2u, 5000u);
        errBuf[255] = '\0';
        s->rcOpenDefault  = rc;
        s->listenerHandle = out0[0];
        logAppend("[frpc] Step3 open('adsp_default_listener') rc=%d (0x%x) h=0x%x err='%s'\r\n",
                  rc, (unsigned)rc, out0[0], errBuf);
    }

    // Step 4: adsp_default_listener_register (slot 0, tid=1)
    if (s->rcOpenDefault == 0 && s->listenerHandle != 0u) {
        int32_t rc = fastrpcInvoke(s, 0u, kSensorsTgid, 1u, s->listenerHandle, kScDefaultRegister, nullptr, 0u, 0u, 5000u);
        s->rcRegisterDefault = rc;
        s->registeredDone = (rc == 0);
        logAppend("[frpc] Step4 adsp_default_listener_register(h=0x%x) rc=%d (0x%x)\r\n",
                  s->listenerHandle, rc, (unsigned)rc);
    }

    // Kick delayed SUID reprobes at +1s, +3s, +8s, +15s so PeridotSensor discovers newly-initialized physical sensors!
    static const uint32_t kDelaysMs[4] = { 1000u, 2000u, 5000u, 7000u };
    for (int k = 0; k < 4; ++k) {
        IOSleep(kDelaysMs[k]);
        s->reprobeTriggers++;
        (void)peridot_sensor_reprobe();
    }
}

} // namespace

extern "C" void peridot_fastrpc_probe(void) {
    if (gRpc) return;
    uint32_t adspMode = 0, fastrpcEnable = 1;
    if (!PE_parse_boot_argn("peridot-adsp", &adspMode, sizeof(adspMode)) || adspMode < 2u) return;
    if (PE_parse_boot_argn("peridot-fastrpc", &fastrpcEnable, sizeof(fastrpcEnable)) && fastrpcEnable == 0u) return;
    FastrpcState *s = reinterpret_cast<FastrpcState *>(IOMallocData(sizeof(FastrpcState)));
    if (!s) return;
    bzero(s, sizeof(*s));
    s->lock = IOLockAlloc();
    if (!s->lock) {
        IOFreeData(s, sizeof(*s));
        return;
    }
    s->rcCreateStatic    = -1;
    s->rcListenerInit    = -1;
    s->rcOpenDefault     = -1;
    s->rcRegisterDefault = -1;
    gRpc = s;

    static const PeridotAdspClient kClient = {
        onGlinkState,
        onGlinkRx,
    };
    s->chan = peridot_adsp_channel("fastrpcglink-apps-dsp", 512u, 16u, 0, &kClient, s);
    logAppend("[frpc] registered GLINK 'fastrpcglink-apps-dsp' chan=%p\r\n", s->chan);

    thread_t th = nullptr;
    if (kernel_thread_start(fastrpcWorker, s, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    } else {
        logAppend("[frpc] FAIL: kernel_thread_start\r\n");
    }
}

extern "C" uint32_t peridot_fastrpc_status_text(char *buf, uint32_t cap) {
    if (!buf || cap < 16u) return 0u;
    FastrpcState *s = gRpc;
    if (!s) {
        int n = frpc_snprintf(buf, cap, "FASTRPC-f349: v=g uninit");
        return (n > 0) ? (uint32_t)n : 0u;
    }
    int n = frpc_snprintf(
        buf, cap,
        "FASTRPC-f349: v=g ch=%d(rx=%u tx=%u fail=%u ntf=%u) smmu=%d(b=%u flt=%u) "
        "pd=%d init=%d open=%d(h=%x) reg=%d rev=%u(std=%u ok=%u miss=%u rd=%u wr=%u rn=%u unk=%u) rp=%u",
        s->chanUp ? 1 : 0, (unsigned)s->rxCount, (unsigned)s->txCount,
        (unsigned)s->txFail, (unsigned)s->notifCount,
        s->smmuReady ? 1 : 0, s->smmuBank, s->smmuFaults,
        s->rcCreateStatic, s->rcListenerInit, s->rcOpenDefault, s->listenerHandle,
        s->rcRegisterDefault, s->revTotal, s->revOpenAppsStd,
        s->revFopenOk, s->revFopenMiss, s->revFread, s->revFwrite, s->revFrename, s->revUnknown,
        s->reprobeTriggers);
    if (n < 0) return 0u;
    return ((uint32_t)n < cap) ? (uint32_t)n : (cap - 1u);
}

extern "C" const char *peridot_fastrpc_get_log(uint32_t *outLen) {
    FastrpcState *s = gRpc;
    if (!s) {
        if (outLen) *outLen = 0u;
        return nullptr;
    }
    if (outLen) *outLen = s->logLen;
    return s->logBuf;
}
