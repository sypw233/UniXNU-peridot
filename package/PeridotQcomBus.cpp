// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone shared Qualcomm platform bus for Peridot (SM8635) subsystems.
// Extracted from CheeseMashiro-UniXNU-peridot kits/peridot/PeridotWpssProbe.cpp
// so Batch 4 (ADSP + Battery) builds cleanly without pulling in Batch 6 WPSS/Wi-Fi.
//
// Shared global hardware resources serialized here:
//   - SMEM:      0x81d00000 (size 0x200000), TCSR hwlock 3 at 0x01f43000
//   - IPCC:      0x00406000 (SPI 229 -> INTID 261)
//   - AOSS QMP:  0x0c300000 (size 0x1000)
//   - Apps RSC:  0x17a20000 (DRV 2, TCS 1 @ +0xd00, SPI 5 -> INTID 37)

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
#include "PeridotQcomBus.h"
#include "qcom/QcomQmp.h"
#include "qcom/QcomRpmh.h"
#include "qcom/QcomScm.h"
#include "qcom/QcomSmem.h"

extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*fn)(void *), void *ctx,
                             uint32_t *readback, uint64_t *router) __attribute__((weak_import));
}

namespace {

constexpr uint64_t kSmemBase   = 0x81d00000ull;
constexpr uint64_t kSmemSize   = 0x00200000ull;
constexpr uint64_t kMutexBase  = 0x01f40000ull + 3ull * 0x1000ull;
constexpr uint64_t kIpccBase   = 0x00406000ull;
constexpr uint64_t kAossBase   = 0x0c300000ull;
constexpr uint64_t kRscDrvBase = 0x17a20000ull;
constexpr uint32_t kRscTcsOff  = 0xd00u;

constexpr uint32_t kIpccClientAop  = QCOM_IPCC_CLIENT_AOP;
constexpr uint32_t kIpccClientWpss = 24u;
constexpr uint32_t kSpiIpcc        = 229u;
constexpr uint32_t kSpiRsc         = 5u;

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

uint32_t rd32(const Window &w, uint64_t off) {
    return *reinterpret_cast<volatile uint32_t *>(w.va + off);
}

void wr32(const Window &w, uint64_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

Window gSmemW{}, gMutexW{}, gIpccW{}, gAossW{}, gRscW{};
QcomSmem gSmem{};
QcomQmp gQmp{};
QcomRscLayout gRscLayout{};

int gRscTcs = -1;
uint32_t gRscIrqBit = 0;
volatile uint32_t gRscDone = 0;
volatile uint32_t gIpccIrqCnt = 0;
volatile uint32_t gRscIrqCnt = 0;
volatile uint32_t gAopWake = 0;
volatile uint32_t gBusReady = 0;
volatile uint32_t gWpssBringupDone = 0;
volatile uint32_t gLocksInitSpin = 0;
volatile uint32_t gLocksReady = 0;

IOLock *gBusInitLock = nullptr;
IOLock *gSmemLock = nullptr;
IOLock *gQmpLock = nullptr;
IOLock *gRpmhLock = nullptr;
IOLock *gSmmuLock = nullptr;

PeridotIpccCb gLpassIpccCb = nullptr;
void *gLpassIpccCtx = nullptr;
PeridotIpccCb gMpssIpccCb = nullptr;
void *gMpssIpccCtx = nullptr;
PeridotIpccCb gWpssIpccCb = nullptr;
void *gWpssIpccCtx = nullptr;

void ensureLocks() {
    if (__atomic_load_n(&gLocksReady, __ATOMIC_ACQUIRE)) return;
    while (__atomic_exchange_n(&gLocksInitSpin, 1u, __ATOMIC_ACQ_REL)) {
        IODelay(1);
    }
    if (!__atomic_load_n(&gLocksReady, __ATOMIC_ACQUIRE)) {
        if (!gBusInitLock) gBusInitLock = IOLockAlloc();
        if (!gSmemLock) gSmemLock = IOLockAlloc();
        if (!gQmpLock) gQmpLock = IOLockAlloc();
        if (!gRpmhLock) gRpmhLock = IOLockAlloc();
        if (!gSmmuLock) gSmmuLock = IOLockAlloc();
        __atomic_store_n(&gLocksReady, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gLocksInitSpin, 0u, __ATOMIC_RELEASE);
}

void ringIpcc(uint32_t client, uint32_t sig) {
    wr32(gIpccW, QCOM_IPCC_SEND, qcom_ipcc_id(client, sig));
}

void kickAop(void *) {
    ringIpcc(kIpccClientAop, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

bool lockSmem() {
    for (unsigned i = 0; i < 1000; ++i) {
        wr32(gMutexW, 0, 1);
        if (rd32(gMutexW, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}

void unlockSmem() {
    wr32(gMutexW, 0, 0);
}

void ipccIrq(void *) {
    uint32_t wpssEv = 0;
    uint32_t lpassEv = 0;
    uint32_t mpssEv = 0;
    bool aopEv = false;
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t id = rd32(gIpccW, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr32(gIpccW, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(kIpccClientWpss, QCOM_IPCC_SIGNAL_SMP2P)) {
            wpssEv |= PERIDOT_WPSS_EV_SMP2P;
        } else if (id == qcom_ipcc_id(kIpccClientWpss, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            wpssEv |= PERIDOT_WPSS_EV_GLINK;
        } else if (id == qcom_ipcc_id(kIpccClientAop, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            wpssEv |= PERIDOT_WPSS_EV_AOP;
            aopEv = true;
        } else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) {
            lpassEv |= PERIDOT_LPASS_EV_SMP2P;
        } else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            lpassEv |= PERIDOT_LPASS_EV_GLINK;
        } else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_MPSS, QCOM_IPCC_SIGNAL_SMP2P)) {
            mpssEv |= PERIDOT_MPSS_EV_SMP2P;
        } else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_MPSS, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            mpssEv |= PERIDOT_MPSS_EV_GLINK;
        }
    }
    __atomic_fetch_add(&gIpccIrqCnt, 1u, __ATOMIC_RELAXED);
    if (aopEv) {
        __atomic_fetch_add(&gAopWake, 1u, __ATOMIC_RELEASE);
        thread_wakeup(const_cast<uint32_t *>(&gAopWake));
    }
    if (wpssEv) {
        PeridotIpccCb cb = __atomic_load_n(&gWpssIpccCb, __ATOMIC_ACQUIRE);
        if (cb) cb(wpssEv, __atomic_load_n(&gWpssIpccCtx, __ATOMIC_ACQUIRE));
    }
    if (lpassEv) {
        PeridotIpccCb cb = __atomic_load_n(&gLpassIpccCb, __ATOMIC_ACQUIRE);
        if (cb) cb(lpassEv, __atomic_load_n(&gLpassIpccCtx, __ATOMIC_ACQUIRE));
    }
    if (mpssEv) {
        PeridotIpccCb cb = __atomic_load_n(&gMpssIpccCb, __ATOMIC_ACQUIRE);
        if (cb) cb(mpssEv, __atomic_load_n(&gMpssIpccCtx, __ATOMIC_ACQUIRE));
    }
}

void rscIrq(void *) {
    const uint32_t st = rd32(gRscW, kRscTcsOff + gRscLayout.irq_status) & gRscIrqBit;
    if (!st) return;
    wr32(gRscW, kRscTcsOff + gRscLayout.irq_clear, st);
    __atomic_fetch_or(&gRscDone, st, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gRscIrqCnt, 1u, __ATOMIC_RELAXED);
    thread_wakeup(const_cast<uint32_t *>(&gRscDone));
}

int rpmhSendBatch(const uint32_t *addrs, const uint32_t *vals, unsigned count) {
    if (!addrs || !vals || !count || count > 4u) return -22;
    if (gRpmhLock) IOLockLock(gRpmhLock);
    if (gRscTcs < 0) {
        gRscTcs = 1;
        gRscIrqBit = 1u << gRscTcs;
        wr32(gRscW, kRscTcsOff + 0u, rd32(gRscW, kRscTcsOff + 0u) | gRscIrqBit);
    }
    QcomRpmhWrite writes[24];
    const unsigned n = qcom_rpmh_active_request(&gRscLayout, static_cast<unsigned>(gRscTcs), addrs, vals, count, writes, 24);
    if (!n) {
        if (gRpmhLock) IOLockUnlock(gRpmhLock);
        return -22;
    }
    __atomic_store_n(&gRscDone, 0u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < n; ++i) wr32(gRscW, kRscTcsOff + writes[i].offset, writes[i].value);
    uint64_t deadline = 0;
    clock_interval_to_deadline(100u, kMillisecondScale, &deadline);
    while (!(__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & gRscIrqBit) && mach_absolute_time() < deadline) {
        assert_wait_timeout(const_cast<uint32_t *>(&gRscDone), THREAD_UNINT, 20u, kMillisecondScale);
        if (__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & gRscIrqBit) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            break;
        }
        thread_block(THREAD_CONTINUE_NULL);
    }
    bool done = (__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & gRscIrqBit) != 0u;
    if (!done && (rd32(gRscW, kRscTcsOff + gRscLayout.irq_status) & gRscIrqBit)) {
        wr32(gRscW, kRscTcsOff + gRscLayout.irq_clear, gRscIrqBit);
        done = true;
    }
    const unsigned m = qcom_rpmh_finish(&gRscLayout, static_cast<unsigned>(gRscTcs), writes, 24);
    for (unsigned i = 0; i < m; ++i) wr32(gRscW, kRscTcsOff + writes[i].offset, writes[i].value);
    if (gRpmhLock) IOLockUnlock(gRpmhLock);
    return done ? 0 : -110;
}

}  // namespace

extern "C" bool peridot_qcom_bus_ensure(void) {
    if (__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return true;
    ensureLocks();
    if (gBusInitLock) IOLockLock(gBusInitLock);
    if (__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) {
        if (gBusInitLock) IOLockUnlock(gBusInitLock);
        return true;
    }
    bool ok = mapWindow(gSmemW, kSmemBase, kSmemSize) &&
              mapWindow(gMutexW, kMutexBase, 0x1000) &&
              mapWindow(gIpccW, kIpccBase, 0x1000) &&
              mapWindow(gAossW, kAossBase, 0x1000) &&
              mapWindow(gRscW, kRscDrvBase, 0x10000);
    if (ok) {
        gSmem = { gSmemW.va, static_cast<uint32_t>(kSmemSize) };
        gRscLayout = qcom_rsc_layout(rd32(gRscW, 0));
        if (!armcpu_spi_attach) {
            ok = false;
        } else {
            int irc = kIOReturnNotReady;
            for (unsigned tries = 0; tries < 240u; ++tries) {
                irc = armcpu_spi_attach(32u + kSpiIpcc, false, ipccIrq, nullptr, nullptr, nullptr);
                if (irc != kIOReturnNotReady) break;
                IOSleep(100);
            }
            if (irc != kIOReturnSuccess) {
                ok = false;
            } else {
                (void)armcpu_spi_attach(32u + kSpiRsc, false, rscIrq, nullptr, nullptr, nullptr);
                wr32(gIpccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(kIpccClientAop, QCOM_IPCC_SIGNAL_GLINK_QMP));
            }
        }
    }
    if (ok) __atomic_store_n(&gBusReady, 1u, __ATOMIC_RELEASE);
    if (gBusInitLock) IOLockUnlock(gBusInitLock);
    return ok;
}

extern "C" void peridot_qcom_mark_wpss_done(void) {
    __atomic_store_n(&gWpssBringupDone, 1u, __ATOMIC_RELEASE);
    thread_wakeup(const_cast<uint32_t *>(&gWpssBringupDone));
}

extern "C" void peridot_qcom_wait_wpss_done(uint32_t timeoutMs) {
    if (__atomic_load_n(&gWpssBringupDone, __ATOMIC_ACQUIRE)) return;
    uint32_t wpssMode = 0;
    if (!PE_parse_boot_argn("peridot-wpss", &wpssMode, sizeof(wpssMode)) || wpssMode == 0u) {
        return;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    while (!__atomic_load_n(&gWpssBringupDone, __ATOMIC_ACQUIRE) && mach_absolute_time() < deadline) {
        assert_wait_timeout(const_cast<uint32_t *>(&gWpssBringupDone), THREAD_UNINT, 100u, kMillisecondScale);
        if (__atomic_load_n(&gWpssBringupDone, __ATOMIC_ACQUIRE)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            break;
        }
        thread_block(THREAD_CONTINUE_NULL);
    }
}

extern "C" volatile uint8_t *peridot_qcom_smem_base(uint32_t *outSize) {
    if (outSize) *outSize = __atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE) ? static_cast<uint32_t>(kSmemSize) : 0u;
    return __atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE) ? gSmemW.va : nullptr;
}

extern "C" int peridot_qcom_smem_alloc(uint16_t remotePid, uint16_t item, uint32_t size) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return -19;
    QcomSmemPartition part = {};
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, remotePid, &part) != QcomSmemOk) return -2;
    if (gSmemLock) IOLockLock(gSmemLock);
    int rc = -16;
    if (lockSmem()) {
        rc = qcom_smem_alloc(&gSmem, &part, item, size);
        unlockSmem();
    }
    if (gSmemLock) IOLockUnlock(gSmemLock);
    return (rc == QcomSmemExists) ? 0 : rc;
}

extern "C" volatile uint8_t *peridot_qcom_smem_find(uint16_t remotePid, uint16_t item, uint32_t *outSize) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return nullptr;
    QcomSmemPartition part = {};
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, remotePid, &part) != QcomSmemOk ||
        qcom_smem_find(&gSmem, &part, item, &at, &bytes) != QcomSmemOk) {
        return nullptr;
    }
    if (outSize) *outSize = bytes;
    return gSmemW.va + at;
}

extern "C" volatile uint8_t *peridot_qcom_smem_find_global(uint16_t item, uint32_t *outSize) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return nullptr;
    QcomSmemPartition glob = {};
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &glob) != QcomSmemOk ||
        qcom_smem_find(&gSmem, &glob, item, &at, &bytes) != QcomSmemOk) {
        return nullptr;
    }
    if (outSize) *outSize = bytes;
    return gSmemW.va + at;
}

extern "C" void peridot_qcom_ipcc_register_lpass(PeridotIpccCb cb, void *ctx) {
    __atomic_store_n(&gLpassIpccCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gLpassIpccCb, cb, __ATOMIC_RELEASE);
}

extern "C" void peridot_qcom_ipcc_enable_lpass(void) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return;
    wr32(gIpccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P));
    wr32(gIpccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP));
}

extern "C" void peridot_qcom_ipcc_register_mpss(PeridotIpccCb cb, void *ctx) {
    __atomic_store_n(&gMpssIpccCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gMpssIpccCb, cb, __ATOMIC_RELEASE);
}

extern "C" void peridot_qcom_ipcc_enable_mpss(void) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return;
    wr32(gIpccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_MPSS, QCOM_IPCC_SIGNAL_SMP2P));
    wr32(gIpccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_MPSS, QCOM_IPCC_SIGNAL_GLINK_QMP));
}

extern "C" void peridot_qcom_ipcc_register_wpss(PeridotIpccCb cb, void *ctx) {
    __atomic_store_n(&gWpssIpccCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gWpssIpccCb, cb, __ATOMIC_RELEASE);
}

extern "C" void peridot_qcom_ipcc_enable_wpss(void) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return;
    wr32(gIpccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(kIpccClientWpss, QCOM_IPCC_SIGNAL_SMP2P));
    wr32(gIpccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(kIpccClientWpss, QCOM_IPCC_SIGNAL_GLINK_QMP));
}

extern "C" void peridot_qcom_ipcc_send(uint32_t client, uint32_t sig) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return;
    ringIpcc(client, sig);
}

extern "C" uint32_t peridot_qcom_ipcc_irq_count(void) {
    return __atomic_load_n(&gIpccIrqCnt, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t peridot_qcom_aoss_status(void) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return 0u;
    const uint32_t up = 0xffffu;
    uint32_t st = (gQmp.state & 0xffu) |
                  ((rd32(gAossW, 0x0cu) == up ? 1u : 0u) << 8) |
                  ((rd32(gAossW, 0x24u) == up ? 1u : 0u) << 9) |
                  ((rd32(gAossW, 0x14u) == up ? 1u : 0u) << 10) |
                  ((rd32(gAossW, 0x2cu) == up ? 1u : 0u) << 11) |
                  ((rd32(gAossW, 0x00u) == 0x4d41494cu ? 1u : 0u) << 12);
    return st;
}

extern "C" int peridot_qcom_qmp_send(const char *msg) {
    if (!msg || !__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return -22;
    if (gQmpLock) IOLockLock(gQmpLock);
    auto waitAop = [](uint32_t ms, auto pred) -> bool {
        uint64_t deadline = 0;
        clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
        while (!pred()) {
            if (mach_absolute_time() >= deadline) return pred();
            const uint32_t seq = __atomic_load_n(&gAopWake, __ATOMIC_ACQUIRE);
            assert_wait_timeout(const_cast<uint32_t *>(&gAopWake), THREAD_UNINT, 20u, kMillisecondScale);
            if (__atomic_load_n(&gAopWake, __ATOMIC_ACQUIRE) != seq || pred()) {
                clear_wait(current_thread(), THREAD_AWAKENED);
                continue;
            }
            thread_block(THREAD_CONTINUE_NULL);
        }
        return true;
    };
    if (gQmp.state != QcomQmpOpen) {
        qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), 0x400u, kickAop, nullptr);
        for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase) {
            (void)waitAop(1000u, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0; });
        }
    }
    if (gQmp.state != QcomQmpOpen) {
        int st = gQmp.state ? gQmp.state : -5;
        if (gQmpLock) IOLockUnlock(gQmpLock);
        return st;
    }
    int src = qcom_qmp_send(&gQmp, msg);
    if (src != QcomQmpSending && src != QcomQmpOpen) {
        if (gQmpLock) IOLockUnlock(gQmpLock);
        return src;
    }
    bool ok = waitAop(1000u, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; });
    if (!ok) qcom_qmp_abandon(&gQmp);
    if (gQmpLock) IOLockUnlock(gQmpLock);
    return ok ? 0 : -60;
}

extern "C" int peridot_qcom_rpmh_send(const uint32_t *addrs, const uint32_t *vals, unsigned count) {
    if (!__atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE)) return -19;
    return rpmhSendBatch(addrs, vals, count);
}

extern "C" uint32_t peridot_qcom_rsc_drv_id(void) {
    return __atomic_load_n(&gBusReady, __ATOMIC_ACQUIRE) ? rd32(gRscW, 0) : 0u;
}

extern "C" uint32_t peridot_qcom_rsc_irq_count(void) {
    return __atomic_load_n(&gRscIrqCnt, __ATOMIC_ACQUIRE);
}

extern "C" void peridot_qcom_smmu_lock(void) {
    ensureLocks();
    if (gSmmuLock) IOLockLock(gSmmuLock);
}

extern "C" void peridot_qcom_smmu_unlock(void) {
    if (gSmmuLock) IOLockUnlock(gSmmuLock);
}

/* Batch 7/8 alias so PeridotIris and PeridotIpa share the exact same gSmmuLock. */
extern "C" void peridot_qcom_apps_smmu_lock(void) {
    peridot_qcom_smmu_lock();
}

extern "C" void peridot_qcom_apps_smmu_unlock(void) {
    peridot_qcom_smmu_unlock();
}
