// SPDX-License-Identifier: BSD-2-Clause-Patent
// Peridot (SM8635) ADSP (LPASS) Remoteproc + GLINK Transport (P5 Battery + future P4 Audio)
//
// Hardware facts (verified from stock peridot.dtb):
// - remoteproc-adsp@03000000 (qcom,cliffs-adsp-pas)
// - adspslpi_region@9d400000 size 0x3800000 (56 MiB), PAS_ID = 1
// - q6_adsp_dtb_region@a0c00000 size 0x80000 (512 KiB), PAS_ID = 36
// - Proxy rails: lcx.lvl (phandle 0x185) + lmx.lvl (phandle 0x186) via shared RPMh RSC
// - AOSS QMP load_state: "{class: image, res: load_state, name: adsp, val: on}"
// - SMEM remote-pid = 2 (APPS<->ADSP private partition); global crash reason item = 423
// - SMP2P: in = 443 (0x1bb, ADSP->APPS slave-kernel), out = 429 (0x1ad, APPS->ADSP master-kernel)
// - IPCC client = 3 (QCOM_IPCC_CLIENT_LPASS), signal 0 = GLINK, signal 2 = SMP2P (shared SPI 229)
// - GLINK SMEM items: 478 (desc), 479 (APPS->ADSP tx), 480 (ADSP->APPS rx)
// - All large state (QcomGlink, QcomSmp2p, client table) is heap-allocated via IOMallocData()
//   to keep kernel __DATA/__BSS minimal.

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern "C" {
#include "qcom/FatVolume.h"
#include "qcom/QcomMdt.h"
#include "qcom/QcomRpmh.h"
#include "qcom/QcomScm.h"
#include "qcom/QcomSmem.h"
#include "qcom/QcomSmp2p.h"
#include "qcom/QcomGlink.h"
#include "PeridotQcomBus.h"
#include "PeridotAdsp.h"

int adsp_snprintf(char *buf, size_t sz, const char *fmt, ...) __asm("_snprintf");
/* UFS read-only partition provider: drivers/ShengUfs/NativeUfs.cpp (ShengUfs feed,
 * libShengSourceStorage.a, force-loaded by the kernel link). Weak imports keep this
 * object linkable without that feed; peridot_adsp_probe() is fail-closed for
 * peridot-adsp>=2 if either symbol is missing, while peridot-adsp=1 remains a
 * read-only survey that never touches UFS. */
extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
}

extern "C" {
volatile int32_t native_adsp_stats[16];
char native_adsp_text[96];
}

namespace {

enum Stage {
    StMapped = 1,
    StSurveyed = 2,
    StFirmware = 3,
    StSmp2p = 4,
    StDoorbells = 5,
    StLoadState = 6,
    StRails = 7,
    StDtb = 8,
    StLoaded = 9,
    StStarted = 10,
    StReady = 11,
    StGlink = 12,
    StChannel = 13,
};

constexpr uint64_t kCmdDbBase = 0x81c60000ull;
constexpr uint64_t kCmdDbSize = 0x20000ull;
// PERIDOT_F234_HOS3_ADSP_MAP: verified against stock OS3.0.305.0.WNPCNXM vendor_boot.img DTB & NON-HLOS.bin adsp.mdt (span=0x4500000)
constexpr uint64_t kAdspBase  = 0x9d400000ull;
constexpr uint64_t kAdspSize  = 0x4500000ull;
constexpr uint64_t kDtbBase   = 0xa1900000ull;
constexpr uint64_t kDtbSize   = 0x80000ull;

constexpr uint32_t kPasAdsp       = 1u;
constexpr uint32_t kPasDtb        = 36u;
constexpr uint16_t kRemotePid     = 2u;
constexpr uint16_t kItemSmp2pIn   = 443u; // 0x1bb (ADSP->APPS)
constexpr uint16_t kItemSmp2pOut  = 429u; // 0x1ad (APPS->ADSP)
constexpr uint16_t kItemCrash     = 423u;
constexpr uint16_t kItemGlinkDesc = 478u;
constexpr uint16_t kItemGlinkTx   = 479u;
constexpr uint16_t kItemGlinkRx   = 480u;
constexpr uint32_t kGlinkFifoSz   = 0x4000u;

constexpr uint32_t kFatalBit    = 1u << 0;
constexpr uint32_t kReadyBit    = 1u << 1;
constexpr uint32_t kHandoverBit = 1u << 2;

constexpr uint32_t kEvSmp2p = 1u << 0;
constexpr uint32_t kEvGlink = 1u << 1;
constexpr uint32_t kEvSend  = 1u << 2;

constexpr unsigned kMaxClients = 6u;
constexpr unsigned kQueueSlots = 32u; /* PERIDOT_F513_ADSP_Q32 */

struct Window {
    IOMemoryMap *map;
    volatile uint8_t *va;
};

bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, size);
    w.map = mem ? mem->map(kIOMapAnywhere | cache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void unmapWindow(Window &w) {
    if (w.map) w.map->release();
    w = {};
}

uint32_t rd32(const Window &w, uint64_t off) {
    return *reinterpret_cast<volatile uint32_t *>(w.va + off);
}

void fail(int step, int error) {
    native_adsp_stats[1] = error;
    native_adsp_stats[0] = -step;
}

void setStage(int value) {
    native_adsp_stats[0] = value;
}

void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix && prefix[at] && at < sizeof(native_adsp_text) - 1; ++at) {
        native_adsp_text[at] = prefix[at];
    }
    for (size_t i = 0; text && text[i] && at < sizeof(native_adsp_text) - 1; ++i) {
        native_adsp_text[at++] = text[i];
    }
    native_adsp_text[at] = 0;
}

struct Message {
    uint32_t length;
    uint8_t data[PERIDOT_ADSP_MAX_MESSAGE];
};

} // namespace

struct PeridotAdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    PeridotAdspClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    Message *queue;
    uint32_t head, count;
};

namespace {

// All heavy ADSP runtime state is heap-allocated to keep __DATA/__BSS tiny.
struct AdspState {
    QcomSmp2p p2p;
    QcomGlink glink;
    QcomRpmhResource lcx;
    QcomRpmhResource lmx;
    PeridotAdspChannel clients[kMaxClients];
    int stopEntry;
    uint32_t slaveBits;
    bool glinkStarted;
    bool railsValid;
    bool handedOver;
    volatile uint32_t pending;
    uint32_t clientCount;
};

AdspState *gSt = nullptr;
IOLock *gClientLock = nullptr;

void wake(uint32_t bits) {
    if (!gSt) return;
    __atomic_fetch_or(&gSt->pending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gSt->pending);
}

void lpassIpccCb(uint32_t evMask, void *) {
    uint32_t bits = 0;
    if (evMask & PERIDOT_LPASS_EV_SMP2P) bits |= kEvSmp2p;
    if (evMask & PERIDOT_LPASS_EV_GLINK) bits |= kEvGlink;
    native_adsp_stats[2] = native_adsp_stats[2] + 1;
    if (bits) wake(bits);
}

uint32_t waitEvents(uint32_t ms) {
    uint32_t bits = __atomic_exchange_n(&gSt->pending, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)&gSt->pending, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gSt->pending, 0, __ATOMIC_ACQ_REL);
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gSt->pending, 0, __ATOMIC_ACQ_REL);
}

void kickGlink(void *) {
    peridot_qcom_ipcc_send(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

void kickSmp2p() {
    peridot_qcom_ipcc_send(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);
}

// ---- TrustZone SCM PAS ----
struct ScmResult { int64_t x0; uint64_t x1; };

ScmResult scmCall(uint32_t cmd, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c, bool record = true) {
    ScmResult res = { -1, 0 };
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, cmd), sess = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = 0;
            register uint64_t x6 __asm__("x6") = sess;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            res = { (int64_t)x0, x1 };
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000) break;
            fn = QCOM_SCM_INTERRUPTED;
            sess = x6;
        }
        if (res.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    if (record) {
        native_adsp_stats[13] = (int32_t)res.x0;
        native_adsp_stats[14] = (int32_t)res.x1;
    }
    return res;
}

bool scmOk(const ScmResult &r) { return r.x0 == 0 && r.x1 == 0; }

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void readCrashReason() {
    uint32_t sz = 0;
    volatile uint8_t *p = peridot_qcom_smem_find_global(kItemCrash, &sz);
    if (!p || !sz) return;
    char txt[80];
    size_t n = 0;
    for (; n < sizeof(txt) - 1 && n < sz; ++n) {
        char c = (char)p[n];
        if (!c) break;
        txt[n] = (c >= 32 && c < 127) ? c : '.';
    }
    txt[n] = 0;
    if (n) note("crash: ", txt);
}

int voteRails(uint32_t lcxIdx, uint32_t lmxIdx) {
    if (!gSt->railsValid) return 0;
    const uint32_t addrs[2] = { gSt->lcx.address, gSt->lmx.address };
    const uint32_t vals[2]  = { lcxIdx, lmxIdx };
    int rc = peridot_qcom_rpmh_send(addrs, vals, 2);
    uint32_t rscIrqs = peridot_qcom_rsc_irq_count() & 0xffffu;
    native_adsp_stats[15] = (int32_t)((lcxIdx & 0xffu) | ((lmxIdx & 0xffu) << 8) | (rscIrqs << 16));
    return rc;
}

// ---- UFS FAT16 firmware reader (supports split .b00/.bNN, .mdt+.bNN, and monolithic .mbn) ----
struct UfsPartCtx {
    uint32_t lun;
    uint64_t first;
    uint64_t cachedLba;
    uint8_t block[4096];
};

int ufsPartReadCb(void *context, uint64_t offset, void *to, size_t length) {
    UfsPartCtx *p = reinterpret_cast<UfsPartCtx *>(context);
    uint8_t *out = reinterpret_cast<uint8_t *>(to);
    while (length) {
        uint64_t lba = offset >> 12;
        size_t inBlk = (size_t)(offset & 4095ull);
        size_t take = 4096u - inBlk;
        if (take > length) take = length;
        if (inBlk == 0 && length >= 4096u) {
            uint32_t n = (uint32_t)(length >> 12);
            if (n > 64u) n = 64u;
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return -1;
            take = (size_t)n << 12;
        } else {
            if (p->cachedLba != lba) {
                if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) return -1;
                p->cachedLba = lba;
            }
            memcpy(out, p->block + inBlk, take);
        }
        offset += take;
        out += take;
        length -= take;
    }
    return 0;
}

struct ModemFs {
    UfsPartCtx ufs;
    FatVolume vol;
    bool mounted;
};

struct AdspImage {
    ModemFs *fs;
    bool splitMode;
    FatFile monoFile;
    QcomMdtSplit split;
    FatFile pieces[QCOM_MDT_MAX_SEGMENTS];
    uint8_t pieceOk[QCOM_MDT_MAX_SEGMENTS];
    QcomMdtImage mdt;
    uint64_t fileSize;
    IOBufferMemoryDescriptor *meta;
};

int pieceReadCb(void *ctx, unsigned piece, uint64_t off, void *to, size_t len) {
    AdspImage *img = reinterpret_cast<AdspImage *>(ctx);
    if (piece >= QCOM_MDT_MAX_SEGMENTS || !img->pieceOk[piece]) return -1;
    return fat_read(&img->fs->vol, &img->pieces[piece], off, to, len) == FatOk ? 0 : -1;
}

int imgMdtRead(void *ctx, uint64_t off, void *to, size_t len) {
    AdspImage *img = reinterpret_cast<AdspImage *>(ctx);
    if (img->splitMode) {
        return qcom_mdt_split_read(&img->split, pieceReadCb, img, off, to, len) == QcomMdtOk ? 0 : -1;
    }
    return fat_read(&img->fs->vol, &img->monoFile, off, to, len) == FatOk ? 0 : -1;
}

bool mountModemFs(ModemFs *fs) {
    if (!native_ufs_part_find || !native_ufs_part_read) return false;
    static const char *const kParts[2] = { "modem_a", "modem_b" };
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(kParts[i], &fs->ufs.lun, &fs->ufs.first, &blocks)) continue;
        fs->ufs.cachedLba = UINT64_MAX;
        if (fat_mount(&fs->vol, blocks * 4096ull, ufsPartReadCb, &fs->ufs) == FatOk) {
            fs->mounted = true;
            return true;
        }
    }
    return false;
}

int openAdspImage(ModemFs *fs, const char *baseName, AdspImage *img) {
    bzero(img, sizeof(*img));
    img->fs = fs;
    char path[96];

    // 1) Try split firmware: image/<base>.b00 (or image/<base>.mdt) + image/<base>.bNN
    FatFile hdrFile = {};
    bool haveSplit = false;
    adsp_snprintf(path, sizeof(path), "image/%s.b00", baseName);
    if (fat_open(&fs->vol, path, &hdrFile) == FatOk && hdrFile.size >= 64u && hdrFile.size <= 131072u) {
        haveSplit = true;
    } else {
        adsp_snprintf(path, sizeof(path), "image/%s.mdt", baseName);
        if (fat_open(&fs->vol, path, &hdrFile) == FatOk && hdrFile.size >= 64u && hdrFile.size <= 131072u) {
            haveSplit = true;
        }
    }

    if (haveSplit) {
        uint8_t *hdr = reinterpret_cast<uint8_t *>(IOMallocData(hdrFile.size));
        if (!hdr) return -12;
        int rc = (fat_read(&fs->vol, &hdrFile, 0, hdr, hdrFile.size) == FatOk) ? 0 : -5;
        if (!rc && qcom_mdt_split(&img->split, hdr, hdrFile.size) != QcomMdtOk) rc = -6;
        IOFreeData(hdr, hdrFile.size);
        if (!rc) {
            img->splitMode = true;
            img->pieces[0] = hdrFile;
            img->pieceOk[0] = 1;
            for (unsigned i = 1; i < img->split.count; ++i) {
                if (!img->split.piece[i].size) continue;
                adsp_snprintf(path, sizeof(path), "image/%s.b%02u", baseName, i);
                if (fat_open(&fs->vol, path, &img->pieces[i]) != FatOk) {
                    rc = -(100 + (int)i);
                    break;
                }
                img->pieceOk[i] = 1;
            }
            if (!rc) {
                img->fileSize = img->split.size;
                int prc = qcom_mdt_parse(&img->mdt, img->split.size, imgMdtRead, img);
                if (prc == QcomMdtOk) return 0;
                rc = 1000 - prc;
            }
        }
        return rc;
    }

    // 2) Fallback: monolithic image/<base>.mbn
    adsp_snprintf(path, sizeof(path), "image/%s.mbn", baseName);
    if (fat_open(&fs->vol, path, &img->monoFile) == FatOk && img->monoFile.size >= 64u) {
        img->splitMode = false;
        img->fileSize = img->monoFile.size;
        int prc = qcom_mdt_parse(&img->mdt, img->fileSize, imgMdtRead, img);
        return (prc == QcomMdtOk) ? 0 : (1000 - prc);
    }

    note("fw-missing: ", baseName);
    return -2;
}

void releaseImage(AdspImage *img) {
    if (img && img->meta) {
        img->meta->release();
        img->meta = nullptr;
    }
}

int authenticateHeader(AdspImage *img, uint32_t pas, uint64_t base) {
    const uint64_t bytes = qcom_mdt_metadata_size(&img->mdt);
    img->meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        bytes, 0xfffffffffffff000ull);
    if (!img->meta || img->meta->prepare() != kIOReturnSuccess) return -12;
    uint8_t *va = static_cast<uint8_t *>(img->meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&img->mdt, imgMdtRead, img, va, bytes) != QcomMdtOk) return -5;
    cleanToPoc(va, bytes);
    const uint64_t phys = img->meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!scmOk(scmCall(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pas, phys, 0))) {
        return -1;
    }
    if (img->mdt.relocatable &&
        !scmOk(scmCall(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), pas, base, qcom_mdt_span(&img->mdt)))) {
        return -2;
    }
    return 0;
}

int loadSegments(AdspImage *img, uint64_t base, uint64_t size) {
    Window region = {};
    if (!mapWindow(region, base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256u * 1024u;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < img->mdt.count; ++i) {
        const QcomMdtSegment &s = img->mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&img->mdt, i, base, size, &at) != QcomMdtOk) { rc = -7; break; }
        uint8_t *to = const_cast<uint8_t *>(region.va) + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = (s.file_size - done < kChunk) ? (size_t)(s.file_size - done) : kChunk;
            if (imgMdtRead(img, s.file_offset + done, bounce, n) != 0) { rc = -5; break; }
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) {
            bzero(to + s.file_size, (size_t)(s.memory_size - s.file_size));
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    unmapWindow(region);
    return rc;
}

// ---- Events & GLINK service ----
void serviceSmp2p() {
    if (!gSt->p2p.in) {
        if (volatile uint8_t *in = peridot_qcom_smem_find(kRemotePid, kItemSmp2pIn, nullptr)) {
            gSt->p2p.in = reinterpret_cast<volatile uint32_t *>(in);
        } else {
            return;
        }
    }
    uint32_t val = 0, chg = 0;
    if (qcom_smp2p_service(&gSt->p2p, "slave-kernel", &val, &chg)) kickSmp2p();
    gSt->slaveBits = val;
    native_adsp_stats[3] = (int32_t)val;
    if (chg & val & kFatalBit) readCrashReason();
    if ((val & kHandoverBit) && !gSt->handedOver) {
        gSt->handedOver = true;
        (void)voteRails(0, 0);
    }
}

void clientStateCb(void *ctx, QcomGlinkChannel *, int up) {
    PeridotAdspChannel *c = static_cast<PeridotAdspChannel *>(ctx);
    if (c && c->client.state) c->client.state(c->context, up);
}

void clientReceiveCb(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    PeridotAdspChannel *c = static_cast<PeridotAdspChannel *>(ctx);
    if (c && c->client.receive) c->client.receive(c->context, data, len);
}

void applyClients() {
    if (!gSt->glinkStarted) return;
    static const QcomGlinkClient kGlue = { clientStateCb, clientReceiveCb };
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gSt->clientCount; ++i) {
        PeridotAdspChannel &c = gSt->clients[i];
        if (!c.glink) {
            c.glink = qcom_glink_channel(&gSt->glink, c.name, c.intent_size, c.intent_count,
                                         c.storage, &kGlue, &c, c.initiator);
        }
    }
    IOLockUnlock(gClientLock);
}

void pumpSends() {
    const uint32_t count = __atomic_load_n(&gSt->clientCount, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; ++i) {
        PeridotAdspChannel &c = gSt->clients[i];
        if (!c.glink || !c.glink->up) continue;
        for (;;) {
            IOLockLock(gClientLock);
            if (!c.count) { IOLockUnlock(gClientLock); break; }
            Message *m = &c.queue[c.head];
            IOLockUnlock(gClientLock);
            if (qcom_glink_send(&gSt->glink, c.glink, m->data, m->length) != QcomGlinkOk) break;
            IOLockLock(gClientLock);
            c.head = (c.head + 1u) % kQueueSlots;
            c.count--;
            IOLockUnlock(gClientLock);
        }
    }
}

void serviceGlink() {
    if (!gSt->glinkStarted) return;
    if (!gSt->glink.rx.data) {
        uint32_t sz = 0;
        if (volatile uint8_t *rx = peridot_qcom_smem_find(kRemotePid, kItemGlinkRx, &sz)) {
            qcom_glink_set_rx(&gSt->glink, rx, sz);
        }
    }
    qcom_glink_poll(&gSt->glink);
    pumpSends();
    uint32_t up = 0;
    const uint32_t count = __atomic_load_n(&gSt->clientCount, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; ++i) {
        if (gSt->clients[i].glink && gSt->clients[i].glink->up) up |= 1u << i;
    }
    native_adsp_stats[9]  = (int32_t)gSt->glink.rx_messages;
    native_adsp_stats[10] = (int32_t)gSt->glink.tx_messages;
    native_adsp_stats[11] = (int32_t)(up | ((uint32_t)gSt->glink.version_agreed << 14) | ((uint32_t)gSt->glink.broken << 15));
    native_adsp_stats[12] = (int32_t)gSt->glink.unknown_opens;
    if (gSt->glink.unknown_opens && (!native_adsp_text[0] || strncmp(native_adsp_text, "open: ", 6) == 0)) note("open: ", gSt->glink.unknown_names[0] ? gSt->glink.unknown_names : gSt->glink.last_unknown);
    if (gSt->glink.version_agreed && native_adsp_stats[0] >= StReady && native_adsp_stats[0] < StGlink) {
        setStage(StGlink);
    }
    if (up && native_adsp_stats[0] >= StGlink) {
        setStage(StChannel);
    }
}

void service(uint32_t bits) {
    if (bits & (kEvSmp2p | kEvGlink)) serviceSmp2p();
    if (bits & (kEvGlink | kEvSend)) {
        applyClients();
        serviceGlink();
    }
}

template <typename F>
bool waitUntil(uint32_t ms, F done) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t leftNs = 0;
        absolutetime_to_nanoseconds(deadline - now, &leftNs);
        service(waitEvents((uint32_t)(leftNs / 1000000ull) + 1u));
    }
    return true;
}

void survey() {
    uint32_t smemSz = 0;
    volatile uint8_t *smemBase = peridot_qcom_smem_base(&smemSz);
    QcomSmem smem = { smemBase, smemSz };
    QcomSmemPartition part = {}, glob = {};
    int32_t bits = 0;
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) == QcomSmemOk) {
        bits |= 1 << 8;
        const uint16_t ids[5] = { kItemSmp2pIn, kItemSmp2pOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx };
        for (unsigned i = 0; i < 5; ++i) {
            if (peridot_qcom_smem_find(kRemotePid, ids[i], nullptr)) bits |= 1 << i;
        }
    }
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &glob) == QcomSmemOk) {
        bits |= 1 << 9;
    }
    native_adsp_stats[4] = bits;
    native_adsp_stats[3] = -1;
    if (volatile uint8_t *in = peridot_qcom_smem_find(kRemotePid, kItemSmp2pIn, nullptr)) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0;
        view.remote_pid = kRemotePid;
        const int idx = (qcom_smp2p_check_in(view.in, 0, kRemotePid) == 0)
                            ? qcom_smp2p_find_in(&view, "slave-kernel") : -1;
        if (idx >= 0) native_adsp_stats[3] = (int32_t)qcom_smp2p_in_value(&view, idx);
    }
    native_adsp_stats[5] = (int32_t)peridot_qcom_aoss_status();
    native_adsp_stats[6] = (int32_t)peridot_qcom_rsc_drv_id();
    readCrashReason();
}

void shutdownDsp(bool dtb, bool adsp) {
    if (adsp) (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0, false);
    if (dtb)  (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtb, 0, 0, false);
}

bool startAdsp() {
    // If ABL/UEFI already booted ADSP and slave-kernel READY is set, attach directly to SMP2P + GLINK!
    if (native_adsp_stats[3] > 0 && ((uint32_t)native_adsp_stats[3] & kReadyBit)) {
        note("attached: ", "already-ready");
        if (peridot_qcom_smem_alloc(kRemotePid, kItemSmp2pOut, QCOM_SMP2P_ITEM_BYTES) == 0) {
            if (volatile uint8_t *outPtr = peridot_qcom_smem_find(kRemotePid, kItemSmp2pOut, nullptr)) {
                qcom_smp2p_init_out(&gSt->p2p, reinterpret_cast<volatile uint32_t *>(outPtr), 0, kRemotePid);
                gSt->stopEntry = qcom_smp2p_add_entry(&gSt->p2p, "master-kernel");
            }
        }
        peridot_qcom_ipcc_register_lpass(lpassIpccCb, nullptr);
        peridot_qcom_ipcc_enable_lpass();
        gSt->handedOver = true;
        setStage(StReady);
        return true;
    }

    ModemFs *fs = reinterpret_cast<ModemFs *>(IOMallocData(sizeof(ModemFs)));
    AdspImage *dtb = reinterpret_cast<AdspImage *>(IOMallocData(sizeof(AdspImage)));
    AdspImage *adsp = reinterpret_cast<AdspImage *>(IOMallocData(sizeof(AdspImage)));
    if (!fs || !dtb || !adsp) {
        if (fs) IOFreeData(fs, sizeof(ModemFs));
        if (dtb) IOFreeData(dtb, sizeof(AdspImage));
        if (adsp) IOFreeData(adsp, sizeof(AdspImage));
        fail(StFirmware, -12);
        return false;
    }
    bzero(fs, sizeof(ModemFs));

    bool mounted = false;
    for (unsigned tries = 0; tries < 20u; ++tries) {
        if (mountModemFs(fs)) { mounted = true; break; }
        IOSleep(500);
    }
    int rc = mounted ? 0 : -19;
    if (!rc) rc = openAdspImage(fs, "adsp_dtb", dtb);
    if (!rc) rc = openAdspImage(fs, "adsp", adsp);
    if (rc) {
        fail(StFirmware, rc);
        IOFreeData(adsp, sizeof(AdspImage));
        IOFreeData(dtb, sizeof(AdspImage));
        IOFreeData(fs, sizeof(ModemFs));
        return false;
    }
    native_adsp_stats[7] = (int32_t)(adsp->fileSize >> 10);
    setStage(StFirmware);

    // 1) SMP2P outbound item before ADSP boot
    rc = peridot_qcom_smem_alloc(kRemotePid, kItemSmp2pOut, QCOM_SMP2P_ITEM_BYTES);
    volatile uint8_t *outPtr = rc ? nullptr : peridot_qcom_smem_find(kRemotePid, kItemSmp2pOut, nullptr);
    if (rc || !outPtr) {
        fail(StSmp2p, rc ? rc : -2);
        IOFreeData(adsp, sizeof(AdspImage)); IOFreeData(dtb, sizeof(AdspImage)); IOFreeData(fs, sizeof(ModemFs));
        return false;
    }
    qcom_smp2p_init_out(&gSt->p2p, reinterpret_cast<volatile uint32_t *>(outPtr), 0, kRemotePid);
    gSt->stopEntry = qcom_smp2p_add_entry(&gSt->p2p, "master-kernel");
    setStage(StSmp2p);

    // 2) Register & enable LPASS IPCC doorbells on shared SPI 229
    peridot_qcom_ipcc_register_lpass(lpassIpccCb, nullptr);
    peridot_qcom_ipcc_enable_lpass();
    kickSmp2p();
    setStage(StDoorbells);

    // 3) AOSS QMP load_state for adsp (serialized with WPSS)
    rc = peridot_qcom_qmp_send("{class: image, res: load_state, name: adsp, val: on}");
    native_adsp_stats[5] = (int32_t)peridot_qcom_aoss_status();
    if (rc != 0) {
        fail(StLoadState, rc);
        IOFreeData(adsp, sizeof(AdspImage)); IOFreeData(dtb, sizeof(AdspImage)); IOFreeData(fs, sizeof(ModemFs));
        return false;
    }
    setStage(StLoadState);

    // 4) Proxy RPMh rails: lcx.lvl + lmx.lvl (verified phandles 0x185/0x186 in stock peridot.dtb)
    {
        Window dbW = {};
        uint8_t *db = reinterpret_cast<uint8_t *>(IOMallocData(kCmdDbSize));
        bool ok = db && mapWindow(dbW, kCmdDbBase, kCmdDbSize);
        if (ok) {
            for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
                uint32_t v = rd32(dbW, i);
                memcpy(db + i, &v, 4);
            }
            unmapWindow(dbW);
        }
        uint32_t lcxIdx = 0, lmxIdx = 0;
        if (!ok ||
            qcom_cmd_db_find(db, kCmdDbSize, "lcx.lvl", &gSt->lcx) != QcomRpmhOk ||
            qcom_cmd_db_find(db, kCmdDbSize, "lmx.lvl", &gSt->lmx) != QcomRpmhOk ||
            qcom_rpmh_level_index(&gSt->lcx, 0xffffffffu, &lcxIdx) != QcomRpmhOk ||
            qcom_rpmh_level_index(&gSt->lmx, 0xffffffffu, &lmxIdx) != QcomRpmhOk) {
            if (db) IOFreeData(db, kCmdDbSize);
            fail(StRails, -2);
            IOFreeData(adsp, sizeof(AdspImage)); IOFreeData(dtb, sizeof(AdspImage)); IOFreeData(fs, sizeof(ModemFs));
            return false;
        }
        IOFreeData(db, kCmdDbSize);
        gSt->railsValid = true;
        rc = voteRails(lcxIdx, lmxIdx);
        if (rc != 0) {
            fail(StRails, rc);
            IOFreeData(adsp, sizeof(AdspImage)); IOFreeData(dtb, sizeof(AdspImage)); IOFreeData(fs, sizeof(ModemFs));
            return false;
        }
    }
    setStage(StRails);

    // 5) Authenticate & boot adsp_dtb (PAS=36 @ 0xa0c00000) FIRST
    if ((rc = authenticateHeader(dtb, kPasDtb, kDtbBase)) ||
        (rc = loadSegments(dtb, kDtbBase, kDtbSize)) ||
        (rc = scmOk(scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasDtb, 0, 0)) ? 0 : -3)) {
        fail(StDtb, rc);
        (void)voteRails(0, 0);
        releaseImage(dtb);
        IOFreeData(adsp, sizeof(AdspImage)); IOFreeData(dtb, sizeof(AdspImage)); IOFreeData(fs, sizeof(ModemFs));
        return false;
    }
    setStage(StDtb);

    // 6) Authenticate & load adsp (PAS=1 @ 0x9d400000)
    if ((rc = authenticateHeader(adsp, kPasAdsp, kAdspBase)) ||
        (rc = loadSegments(adsp, kAdspBase, kAdspSize))) {
        fail(StLoaded, rc);
        shutdownDsp(true, false);
        (void)voteRails(0, 0);
        releaseImage(dtb); releaseImage(adsp);
        IOFreeData(adsp, sizeof(AdspImage)); IOFreeData(dtb, sizeof(AdspImage)); IOFreeData(fs, sizeof(ModemFs));
        return false;
    }
    setStage(StLoaded);

    const uint64_t began = mach_absolute_time();
    if (!scmOk(scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0))) {
        fail(StStarted, -3);
        shutdownDsp(true, false);
        (void)voteRails(0, 0);
        releaseImage(dtb); releaseImage(adsp);
        IOFreeData(adsp, sizeof(AdspImage)); IOFreeData(dtb, sizeof(AdspImage)); IOFreeData(fs, sizeof(ModemFs));
        return false;
    }
    setStage(StStarted);

    const bool ready = waitUntil(5000u, [] { return (gSt->slaveBits & (kReadyBit | kFatalBit)) != 0; });
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    native_adsp_stats[8] = (int32_t)(ns / 1000000ull);
    releaseImage(dtb);
    releaseImage(adsp);
    IOFreeData(adsp, sizeof(AdspImage));
    IOFreeData(dtb, sizeof(AdspImage));
    IOFreeData(fs, sizeof(ModemFs));

    if (!ready || (gSt->slaveBits & kFatalBit)) {
        readCrashReason();
        fail(StReady, ready ? -5 : -60);
        shutdownDsp(true, true);
        if (!gSt->handedOver) (void)voteRails(0, 0);
        return false;
    }
    setStage(StReady);
    return true;
}

bool startGlink() {
    int rc = peridot_qcom_smem_alloc(kRemotePid, kItemGlinkDesc, 32u);
    if (!rc) rc = peridot_qcom_smem_alloc(kRemotePid, kItemGlinkTx, kGlinkFifoSz);
    uint32_t txSz = 0;
    volatile uint8_t *desc = peridot_qcom_smem_find(kRemotePid, kItemGlinkDesc, nullptr);
    volatile uint8_t *txf  = peridot_qcom_smem_find(kRemotePid, kItemGlinkTx, &txSz);
    if (rc || !desc || !txf) {
        fail(StGlink, rc ? rc : -2);
        return false;
    }
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo tx = { &d[1], &d[0], txf, txSz };
    const QcomGlinkFifo rx = { &d[3], &d[2], nullptr, 0 };
    qcom_glink_init(&gSt->glink, tx, rx, kickGlink, nullptr);
    gSt->glinkStarted = true;
    applyClients();
    serviceGlink();
    return true;
}

void adspThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "peridot-adsp");
    uint32_t mode = 0;
    PE_parse_boot_argn("peridot-adsp", &mode, sizeof(mode));

    // Wait for WPSS bringup so boot-time UFS/QMP/SCM are cleanly serialized (max 15s)
    peridot_qcom_wait_wpss_done(15000u);

    if (!peridot_qcom_bus_ensure()) {
        fail(StMapped, -12);
        return;
    }
    setStage(StMapped);
    survey();
    setStage(StSurveyed);
    if (mode < 2u || !startAdsp() || !startGlink()) return;

    for (;;) {
        bool pending = false;
        const uint32_t count = __atomic_load_n(&gSt->clientCount, __ATOMIC_ACQUIRE);
        for (unsigned i = 0; i < count; ++i) {
            pending |= (gSt->clients[i].count != 0);
        }
        service(waitEvents(pending ? 1000u : 3600u * 1000u) | (pending ? kEvSend : 0u));
    }
}

} // namespace

extern "C" PeridotAdspChannel *peridot_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count,
                                                    int initiator, const PeridotAdspClient *client, void *context) {
    if (!gSt || !gClientLock || !name || !client || !intent_size || !intent_count ||
        intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS) {
        return nullptr;
    }
    uint8_t *storage = static_cast<uint8_t *>(IOMallocData((vm_size_t)intent_size * intent_count));
    Message *queue = static_cast<Message *>(IOMallocData(sizeof(Message) * kQueueSlots));
    IOLockLock(gClientLock);
    PeridotAdspChannel *c = (gSt->clientCount < kMaxClients && storage && queue) ? &gSt->clients[gSt->clientCount] : nullptr;
    if (c) {
        bzero(c, sizeof(*c));
        strlcpy(c->name, name, sizeof(c->name));
        c->intent_size = intent_size;
        c->intent_count = intent_count;
        c->initiator = initiator;
        c->client = *client;
        c->context = context;
        c->storage = storage;
        c->queue = queue;
        __atomic_store_n(&gSt->clientCount, gSt->clientCount + 1u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gClientLock);
    if (!c) {
        if (storage) IOFreeData(storage, (vm_size_t)intent_size * intent_count);
        if (queue) IOFreeData(queue, sizeof(Message) * kQueueSlots);
        return nullptr;
    }
    wake(kEvSend);
    return c;
}

extern "C" int peridot_adsp_send(PeridotAdspChannel *c, const void *data, uint32_t length) {
    if (!gSt || !gClientLock || !c || !data || !length) return -2;
    if (length > PERIDOT_ADSP_MAX_MESSAGE) return -1;
    IOLockLock(gClientLock);
    if (c->count == kQueueSlots) {
        IOLockUnlock(gClientLock);
        return -1;
    }
    Message &m = c->queue[(c->head + c->count) % kQueueSlots];
    memcpy(m.data, data, length);
    m.length = length;
    c->count++;
    IOLockUnlock(gClientLock);
    wake(kEvSend);
    return 0;
}

static uint32_t gAdspProbed = 0u;

extern "C" void peridot_adsp_probe(void) {
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("peridot-adsp", &mode, sizeof(mode)) || !mode || native_adsp_stats[0]) return;
    if (__atomic_exchange_n(&gAdspProbed, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    /* mode=1 is a read-only survey (no UFS access). Firmware load (mode>=2) needs the
     * ShengUfs partition provider; fail closed instead of starting a loader that can
     * never mount modem_a/modem_b. */
    if (mode >= 2u && (!native_ufs_part_find || !native_ufs_part_read)) {
        fail(StMapped, -13);
        IOLog("peridot-adsp: mode=%u requires native_ufs_part_find/read (ShengUfs feed); refusing to start\n", mode);
        return;
    }
    gClientLock = IOLockAlloc();
    gSt = reinterpret_cast<AdspState *>(IOMallocData(sizeof(AdspState)));
    if (!gClientLock || !gSt) {
        fail(StMapped, -12);
        return;
    }
    bzero(gSt, sizeof(AdspState));
    gSt->stopEntry = -1;
    thread_t thread = nullptr;
    if (kernel_thread_start(adspThread, nullptr, &thread) != KERN_SUCCESS) {
        fail(StMapped, -7);
        return;
    }
    thread_deallocate(thread);
}

