/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F254_AUDIO_HAL: Native PeridotAudio IOService + PeridotAudioUserClient
 * paired with arm64e CoreAudio AudioServerPlugIn (PeridotAudio.driver) mounted over
 * /System/Library/Audio/Plug-Ins/HAL via bindfs MNT_UNION.
 */
#include "PeridotAudioAbi.h"
#include "PeridotAudioReach.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <vm/vm_map.h>
#include <stdint.h>
#include <string.h>

extern "C" {
typedef struct _vm_map *vm_map_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef int vm_prot_t;
vm_map_t get_task_map(task_t task);
int vm_map_page_size(vm_map_t map);
int hclk_snprintf(char *buf, size_t size, const char *fmt, ...) __asm("_snprintf");
kern_return_t mach_vm_protect(vm_map_t map, mach_vm_address_t start, mach_vm_size_t size,
                              boolean_t set_maximum, vm_prot_t new_protection);
/* copyin/copyout already declared by <libkern/copyio.h> */

extern volatile uint32_t peridot_display_off __attribute__((weak_import));
volatile int32_t native_audio_stats[16];
char native_audio_text[96];
volatile void *native_audio_diag_ptr = nullptr;

static char *gAudioLogRing = nullptr;
static constexpr uint32_t kAudioLogCap = 8192u;
static uint32_t gAudioLogHead = 0u;
static uint32_t gAudioLogTotal = 0u;
static char gAudioPinnedXray[200];
static uint32_t gHclk16kLogCnt;
static constexpr uint32_t kHclk16kLogMax = 32u;
/* STAGE1B_HCLK_PIN: zero-initialized __bss pinned telemetry (never evicted by IO_WAVE) */
static uint32_t gHclk16kOkCnt;
static uint32_t gHclk16kSkipCnt;
static uint64_t gHclk16kOkAddr[4];
static uint64_t gHclk16kSkipAddr[4];
static uint32_t gHclk16kSkipHits[4];
static uint32_t gHclk16kSkipWord[4];

static void audioLogAppendUnlocked(const char *msg, uint32_t len) {
    bool isXray = false;
    if (msg && len >= 5u) {
        for (uint32_t j = 0; j + 5u <= len; ++j) {
            if (msg[j] == 'X' && msg[j+1] == 'R' && msg[j+2] == 'A' && msg[j+3] == 'Y' && msg[j+4] == '(') { isXray = true; break; }
        }
    }
    if (isXray) {
        uint32_t cpy = 0u;
        while (cpy < len && cpy + 3u < sizeof(gAudioPinnedXray) && msg[cpy] != '\0') {
            gAudioPinnedXray[cpy] = msg[cpy];
            ++cpy;
        }
        gAudioPinnedXray[cpy] = '\r';
        gAudioPinnedXray[cpy + 1u] = '\n';
        gAudioPinnedXray[cpy + 2u] = '\0';
    }
    if (!gAudioLogRing || !msg || len == 0u) return;
    if (len > 190u) len = 190u;
    for (uint32_t i = 0; i < len; ++i) {
        char c = msg[i];
        if (c == '\0') break;
        if (c < 0x20 && c != '\t') c = ' ';
        gAudioLogRing[gAudioLogHead] = c;
        gAudioLogHead = (gAudioLogHead + 1u) % kAudioLogCap;
        gAudioLogTotal++;
    }
    gAudioLogRing[gAudioLogHead] = '\r';
    gAudioLogHead = (gAudioLogHead + 1u) % kAudioLogCap;
    gAudioLogTotal++;
    gAudioLogRing[gAudioLogHead] = '\n';
    gAudioLogHead = (gAudioLogHead + 1u) % kAudioLogCap;
    gAudioLogTotal++;
}

static IOLock *gAudioLogLock = nullptr;

static void audioLogAppend(const char *msg, uint32_t len) {
    if (!gAudioLogLock) return;
    IOLockLock(gAudioLogLock);
    audioLogAppendUnlocked(msg, len);
    IOLockUnlock(gAudioLogLock);
}

static uint32_t audioLogDumpUnlocked(char *out, uint32_t cap) {
    if (!out || cap < 2u || !gAudioLogRing || gAudioLogTotal == 0u) return 0u;
    uint32_t pos = 0u;
    if (gAudioPinnedXray[0] != '\0') {
        uint32_t xlen = static_cast<uint32_t>(strlen(gAudioPinnedXray));
        if (xlen + 1u < cap) {
            memcpy(out, gAudioPinnedXray, xlen);
            pos = xlen;
        }
    }
    if (pos + 2u < cap) {
        uint32_t rcap = (cap - 1u) - pos;
        int hn = hclk_snprintf(
            out + pos, static_cast<size_t>(rcap),
            "HCLK16K_PIN: ok=%u skip=%u ok0=%llx ok1=%llx sk0=%llx(h=%u,w=%x) sk1=%llx(h=%u,w=%x) sk2=%llx sk3=%llx\r\n",
            static_cast<unsigned>(gHclk16kOkCnt),
            static_cast<unsigned>(gHclk16kSkipCnt),
            static_cast<unsigned long long>(gHclk16kOkAddr[0]),
            static_cast<unsigned long long>(gHclk16kOkAddr[1]),
            static_cast<unsigned long long>(gHclk16kSkipAddr[0]),
            static_cast<unsigned>(gHclk16kSkipHits[0]),
            static_cast<unsigned>(gHclk16kSkipWord[0]),
            static_cast<unsigned long long>(gHclk16kSkipAddr[1]),
            static_cast<unsigned>(gHclk16kSkipHits[1]),
            static_cast<unsigned>(gHclk16kSkipWord[1]),
            static_cast<unsigned long long>(gHclk16kSkipAddr[2]),
            static_cast<unsigned long long>(gHclk16kSkipAddr[3]));
        if (hn > 0) {
            pos += (static_cast<uint32_t>(hn) < rcap) ? static_cast<uint32_t>(hn) : (rcap - 1u);
        }
    }
    if (pos + 2u < cap) {
        uint32_t rcap = (cap - 1u) - pos;
        uint32_t rn = peridot_audioreach_route_diag(out + pos, rcap);
        if (rn < rcap) pos += rn;
    }
    uint32_t rem = (cap - 1u) - pos;
    uint32_t avail = gAudioLogTotal < kAudioLogCap ? gAudioLogTotal : kAudioLogCap;
    uint32_t start = (gAudioLogTotal < kAudioLogCap) ? 0u : gAudioLogHead;
    uint32_t toCopy = avail < rem ? avail : rem;
    if (avail > toCopy) {
        start = (start + (avail - toCopy)) % kAudioLogCap;
    }
    for (uint32_t i = 0; i < toCopy; ++i) {
        out[pos + i] = gAudioLogRing[(start + i) % kAudioLogCap];
    }
    out[pos + toCopy] = '\0';
    return pos + toCopy;
}

uint32_t peridot_audio_log_dump(char *out, uint32_t cap) {
    if (!gAudioLogLock) return 0u;
    IOLockLock(gAudioLogLock);
    uint32_t n = audioLogDumpUnlocked(out, cap);
    IOLockUnlock(gAudioLogLock);
    return n;
}
}

namespace {

constexpr vm_prot_t kVmProtRead  = 0x01;
constexpr vm_prot_t kVmProtWrite = 0x02;
constexpr vm_prot_t kVmProtExecute = 0x04;
constexpr vm_prot_t kVmProtCopy  = 0x10;

static inline bool hclkIsArm64eExecOpcode(uint32_t w) {
    if (w == 0xd503237fu || /* pacibsp */
        w == 0xd503233fu || /* paciasp */
        w == 0xd65f0fffu || /* retab   */
        w == 0xd65f0bffu || /* retaa   */
        w == 0xd50323ffu || /* autibsp */
        w == 0xd50323bfu || /* autiasp */
        w == 0xd65f03c0u || /* ret     */
        w == 0xd503245fu || /* bti c   */
        w == 0xd503249fu || /* bti j   */
        w == 0xd50324dfu) { /* bti jc  */
        return true;
    }
    if ((w & 0xffc07fffu) == 0xa9007bfdu || /* stp x29, x30, [sp, #imm]  */
        (w & 0xffc07fffu) == 0xa9807bfdu || /* stp x29, x30, [sp, #imm]! */
        (w & 0xffc07fffu) == 0xa9407bfdu) { /* ldp x29, x30, [sp, #imm]  */
        return true;
    }
    return false;
}

static inline uint64_t queryHostClockHz() {
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime(1000000000ULL, &ticks);
    return ticks ? ticks : 19200000ULL;
}

} // namespace

class PeridotAudio;
class PeridotAudioUserClient;

static PeridotAudio *gPeridotAudioInstance = nullptr;

class PeridotAudio : public IOService {
    OSDeclareDefaultStructors(PeridotAudio)

public:
    IOLock *stateLock = nullptr;
    IOBufferMemoryDescriptor *ctrlDesc = nullptr;
    IOBufferMemoryDescriptor *ringDesc = nullptr;
    IOBufferMemoryDescriptor *inRingDesc = nullptr;
    volatile PeridotAudioControl *ctrl = nullptr;
    volatile PeridotAudioDiag *diag = nullptr;
    int16_t *ringPcm = nullptr;
    int16_t *inRingPcm = nullptr;

    uint64_t hostHz = 19200000ULL;
    uint64_t startAbsTime = 0ULL;
    uint64_t lastConsumedFrame = 0ULL;
    uint64_t totalFrames = 0ULL;
    bool firstWriteSynced = false;
    volatile uint32_t wakeEvent = 0u;
    volatile uint32_t isRunning = 0u;
    volatile uint32_t isInputRunning = 0u;
    uint32_t lastInReadCycles = 0u;
    uint32_t inIdleTicks = 0u;
    uint32_t ioSeed = 1u;
    uint32_t volValue = 75u;
    uint32_t muteValue = 0u;

    static void workerEntry(void *arg, wait_result_t) {
        static_cast<PeridotAudio *>(arg)->workerLoop();
    }

    IOReturn handleStartOutput() {
        IOLockLock(stateLock);
        uint64_t now = mach_absolute_time();
        ioSeed++;
        startAbsTime = now;
        lastConsumedFrame = 0ULL;
        firstWriteSynced = false;
        if (ringPcm) {
            bzero(ringPcm, PERIDOT_AUDIO_RING_BYTES);
        }
        if (ctrl) {
            ctrl->out_start_host = now;
            ctrl->out_write_frame = 0ULL;
            ctrl->out_read_frame = 0ULL;
            ctrl->out_first_write_frame = UINT64_MAX;
            ctrl->io_seed = ioSeed;
            ctrl->flags |= PeridotAudioFlagOutputRunning;
        }
        __atomic_store_n(&isRunning, 1u, __ATOMIC_RELEASE);
        native_audio_stats[3] = 1;
        __atomic_fetch_add(&native_audio_stats[4], 1, __ATOMIC_RELAXED);
        IOLockUnlock(stateLock);
        peridot_audioreach_prewarm();
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&wakeEvent)));
        return kIOReturnSuccess;
    }

    IOReturn handleStopOutput() {
        IOLockLock(stateLock);
        if (isRunning && ctrl) {
            uint64_t wrFrame = __atomic_load_n(&ctrl->out_write_frame, __ATOMIC_ACQUIRE);
            if (wrFrame > lastConsumedFrame && (wrFrame - lastConsumedFrame) <= 2400ULL) {
                consumeRingSpan(lastConsumedFrame, wrFrame);
                totalFrames += (wrFrame - lastConsumedFrame);
                lastConsumedFrame = wrFrame;
                __atomic_store_n(&ctrl->out_read_frame, wrFrame, __ATOMIC_RELEASE);
                native_audio_stats[12] = static_cast<int32_t>(totalFrames / 1000ULL);
            }
        }
        __atomic_store_n(&isRunning, 0u, __ATOMIC_RELEASE);
        if (ctrl) {
            ctrl->flags &= ~PeridotAudioFlagOutputRunning;
        }
        native_audio_stats[3] = 0;
        __atomic_fetch_add(&native_audio_stats[5], 1, __ATOMIC_RELAXED);
        IOLockUnlock(stateLock);
        peridot_audioreach_flush();
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&wakeEvent)));
        return kIOReturnSuccess;
    }

    /* PERIDOT_F495_HAL_MIC_CAPTURE: non-blocking capture start/stop */
    IOReturn handleStartInput() {
        IOLockLock(stateLock);
        uint64_t now = mach_absolute_time();
        if (ctrl) {
            ctrl->in_start_host = now;
            ctrl->in_read_frame = __atomic_load_n(&ctrl->in_write_frame, __ATOMIC_ACQUIRE);
            __atomic_store_n(&ctrl->in_req_active, 1u, __ATOMIC_RELEASE);
            ctrl->flags |= PeridotAudioFlagInputRunning;
            lastInReadCycles = __atomic_load_n(&ctrl->in_read_cycles, __ATOMIC_RELAXED);
        }
        inIdleTicks = 0u;
        __atomic_store_n(&isInputRunning, 1u, __ATOMIC_RELEASE);
        IOLockUnlock(stateLock);
        peridot_audioreach_request_capture(1u);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&wakeEvent)));
        return kIOReturnSuccess;
    }

    IOReturn handleStopInput() {
        IOLockLock(stateLock);
        __atomic_store_n(&isInputRunning, 0u, __ATOMIC_RELEASE);
        inIdleTicks = 0u;
        if (ctrl) {
            __atomic_store_n(&ctrl->in_req_active, 0u, __ATOMIC_RELEASE);
            ctrl->flags &= ~PeridotAudioFlagInputRunning;
        }
        IOLockUnlock(stateLock);
        peridot_audioreach_request_capture(0u);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&wakeEvent)));
        return kIOReturnSuccess;
    }

    IOReturn handleSetVolume(uint32_t vol, uint32_t mute) {
        IOLockLock(stateLock);
        if (vol > 100u) vol = 100u;
        volValue = vol;
        muteValue = mute ? 1u : 0u;
        if (ctrl) {
            ctrl->vol_0_100 = volValue;
            ctrl->mute = muteValue;
            if (muteValue) ctrl->flags |= PeridotAudioFlagMuted;
            else ctrl->flags &= ~PeridotAudioFlagMuted;
        }
        native_audio_stats[6] = static_cast<int32_t>(volValue);
        native_audio_stats[7] = static_cast<int32_t>(muteValue);
        IOLockUnlock(stateLock);
        return kIOReturnSuccess;
    }

    void consumeRingSpan(uint64_t fromFrame, uint64_t toFrame) {
        if (!ringPcm || toFrame <= fromFrame) return;
        uint64_t count = toFrame - fromFrame;
        if (count > PERIDOT_AUDIO_RING_FRAMES) count = PERIDOT_AUDIO_RING_FRAMES;
        uint32_t peak = 0u;
        bool anyNz = false;
        int16_t tmpBuf[512 * 2];
        uint32_t tmpPos = 0u;
        for (uint64_t i = 0; i < count; ++i) {
            uint32_t idx = static_cast<uint32_t>((fromFrame + i) & PERIDOT_AUDIO_RING_MASK) * PERIDOT_AUDIO_CHANNELS;
            int32_t l = ringPcm[idx];
            int32_t r = ringPcm[idx + 1u];
            ringPcm[idx] = 0;
            ringPcm[idx + 1u] = 0;
            tmpBuf[tmpPos * 2u]      = static_cast<int16_t>(l);
            tmpBuf[tmpPos * 2u + 1u] = static_cast<int16_t>(r);
            if (++tmpPos == 512u) {
                peridot_audioreach_feed_pcm(tmpBuf, tmpPos);
                tmpPos = 0u;
            }
            uint32_t al = static_cast<uint32_t>(l < 0 ? -l : l);
            uint32_t ar = static_cast<uint32_t>(r < 0 ? -r : r);
            uint32_t m = al > ar ? al : ar;
            if (m) {
                anyNz = true;
                if (m > peak) peak = m;
            }
        }
        if (tmpPos > 0u) {
            peridot_audioreach_feed_pcm(tmpBuf, tmpPos);
        }
        if (anyNz) {
            __atomic_fetch_add(&native_audio_stats[13], 1, __ATOMIC_RELAXED);
            if (static_cast<int32_t>(peak) > native_audio_stats[14]) {
                native_audio_stats[14] = static_cast<int32_t>(peak);
            }
        }
    }

    void sleepWakeableMs(uint32_t ms) {
        assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&wakeEvent)),
                            THREAD_UNINT, ms, 1000u * NSEC_PER_USEC);
        thread_block(THREAD_CONTINUE_NULL);
    }

    void workerLoop() {
        peridot_audioreach_init();
        for (;;) {
            if (__atomic_load_n(&isRunning, __ATOMIC_ACQUIRE)) {
                /* PERIDOT_F515_AUDIO_WAKE_FEED: copy ring PCM under stateLock, then feed ADSP outside stateLock */
                int16_t localBuf[512 * 2];
                for (uint32_t batch = 0u; batch < 4u; ++batch) {
                    uint32_t taken = 0u;
                    uint32_t bPeak = 0u;
                    bool bNz = false;
                    IOLockLock(stateLock);
                    if (isRunning && ctrl && ringPcm) {
                        uint64_t wrFrame = __atomic_load_n(&ctrl->out_write_frame, __ATOMIC_ACQUIRE);
                        if (!firstWriteSynced && wrFrame > 0ULL) {
                            uint64_t firstWr = __atomic_load_n(&ctrl->out_first_write_frame, __ATOMIC_ACQUIRE);
                            if (firstWr != UINT64_MAX && firstWr <= wrFrame) {
                                lastConsumedFrame = firstWr;
                            }
                            firstWriteSynced = true;
                        }
                        if (firstWriteSynced && wrFrame < lastConsumedFrame &&
                            (lastConsumedFrame - wrFrame) >= 256ULL) {
                            /* PERIDOT_F512_AUDIO_SMOOTH: recover cleanly if mSampleTime jumps backwards */
                            lastConsumedFrame = (wrFrame > 256ULL) ? (wrFrame - 256ULL) : 0ULL;
                        }
                        if (firstWriteSynced && wrFrame > lastConsumedFrame) {
                            uint64_t pending = wrFrame - lastConsumedFrame;
                            if (pending > (PERIDOT_AUDIO_RING_FRAMES / 2u)) {
                                lastConsumedFrame = wrFrame - 1024ULL;
                                pending = 1024ULL;
                            }
                            uint32_t fifoFree = peridot_audioreach_fifo_free();
                            if (fifoFree > 0u) {
                                uint64_t take = pending < static_cast<uint64_t>(fifoFree) ? pending : static_cast<uint64_t>(fifoFree);
                                if (take > 512ULL) take = 512ULL;
                                for (uint64_t i = 0ULL; i < take; ++i) {
                                    uint32_t idx = static_cast<uint32_t>((lastConsumedFrame + i) & PERIDOT_AUDIO_RING_MASK) * PERIDOT_AUDIO_CHANNELS;
                                    int32_t l = ringPcm[idx];
                                    int32_t r = ringPcm[idx + 1u];
                                    ringPcm[idx] = 0;
                                    ringPcm[idx + 1u] = 0;
                                    localBuf[i * 2u]      = static_cast<int16_t>(l);
                                    localBuf[i * 2u + 1u] = static_cast<int16_t>(r);
                                    uint32_t al = static_cast<uint32_t>(l < 0 ? -l : l);
                                    uint32_t ar = static_cast<uint32_t>(r < 0 ? -r : r);
                                    uint32_t m = al > ar ? al : ar;
                                    if (m) {
                                        bNz = true;
                                        if (m > bPeak) bPeak = m;
                                    }
                                }
                                taken = static_cast<uint32_t>(take);
                                lastConsumedFrame += take;
                                totalFrames += take;
                                __atomic_store_n(&ctrl->out_read_frame, lastConsumedFrame, __ATOMIC_RELEASE);
                                native_audio_stats[12] = static_cast<int32_t>(totalFrames / 1000ULL);
                                if (bNz) {
                                    __atomic_fetch_add(&native_audio_stats[13], 1, __ATOMIC_RELAXED);
                                    if (static_cast<int32_t>(bPeak) > native_audio_stats[14]) {
                                        native_audio_stats[14] = static_cast<int32_t>(bPeak);
                                    }
                                }
                            }
                        }
                    }
                    IOLockUnlock(stateLock);
                    if (taken == 0u) break;
                    peridot_audioreach_feed_pcm(localBuf, taken);
                    if (taken < 512u) break;
                }
                if (ctrl) {
                    if (__atomic_load_n(&ctrl->in_req_active, __ATOMIC_ACQUIRE) != 0u &&
                        __atomic_load_n(&isInputRunning, __ATOMIC_ACQUIRE) == 0u) {
                        (void)handleStartInput();
                    } else if (__atomic_load_n(&isInputRunning, __ATOMIC_ACQUIRE) != 0u) {
                        const uint32_t curCyc = __atomic_load_n(&ctrl->in_read_cycles, __ATOMIC_RELAXED);
                        if (__atomic_load_n(&ctrl->in_req_active, __ATOMIC_ACQUIRE) == 0u) {
                            (void)handleStopInput();
                        } else if (curCyc != lastInReadCycles) {
                            lastInReadCycles = curCyc;
                            inIdleTicks = 0u;
                        } else if (++inIdleTicks >= 500u) {
                            (void)handleStopInput();
                        }
                    }
                }
                peridot_audioreach_poll();
                if (__atomic_load_n(&isRunning, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&isInputRunning, __ATOMIC_ACQUIRE)) {
                    sleepWakeableMs(1u);
                }
            } else {
                if (ctrl) {
                    if (__atomic_load_n(&ctrl->in_req_active, __ATOMIC_ACQUIRE) != 0u &&
                        __atomic_load_n(&isInputRunning, __ATOMIC_ACQUIRE) == 0u) {
                        (void)handleStartInput();
                    } else if (__atomic_load_n(&isInputRunning, __ATOMIC_ACQUIRE) != 0u) {
                        const uint32_t curCyc = __atomic_load_n(&ctrl->in_read_cycles, __ATOMIC_RELAXED);
                        if (__atomic_load_n(&ctrl->in_req_active, __ATOMIC_ACQUIRE) == 0u) {
                            (void)handleStopInput();
                        } else if (curCyc != lastInReadCycles) {
                            lastInReadCycles = curCyc;
                            inIdleTicks = 0u;
                        } else if (++inIdleTicks >= 500u) {
                            (void)handleStopInput();
                        }
                    }
                }
                peridot_audioreach_poll();
                if (!__atomic_load_n(&isRunning, __ATOMIC_ACQUIRE)) {
                    if (__atomic_load_n(&isInputRunning, __ATOMIC_ACQUIRE)) {
                        sleepWakeableMs(1u);
                    } else {
                        /* PERIDOT_F305_AUDIO_IDLE_POLL: 200ms while screen off & idle (startIO wakes via wakeEvent in 0ms) */
                        const bool dispOff = (&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
                        sleepWakeableMs(dispOff ? 200u : 25u);
                    }
                }
            }
            if (diag) {
                native_audio_stats[11] = static_cast<int32_t>(
                    (diag->host_clock_status & 0xffu) |
                    ((diag->hal_io_cycles & 0xffffffu) << 8));
                native_audio_stats[15] = static_cast<int32_t>(diag->hal_zts_calls);
            }
        }
    }

    bool startAudio(uint32_t /*mode*/) {
        hostHz = queryHostClockHz();
        native_audio_stats[6] = static_cast<int32_t>(volValue);
        native_audio_stats[7] = static_cast<int32_t>(muteValue);
        strlcpy(native_audio_text, "PeridotAudio:init", sizeof(native_audio_text));

        stateLock = IOLockAlloc();
        gAudioLogLock = IOLockAlloc();
        if (!stateLock || !gAudioLogLock) {
            native_audio_stats[0] = -2;
            return false;
        }
        gAudioLogRing = static_cast<char *>(IOMalloc(kAudioLogCap));
        if (gAudioLogRing) {
            bzero(gAudioLogRing, kAudioLogCap);
        }

        const int runtimePageSize = vm_map_page_size(get_task_map(kernel_task));
        const size_t sharedPageBytes = (runtimePageSize >= 4096 && (runtimePageSize & (runtimePageSize - 1)) == 0)
            ? static_cast<size_t>(runtimePageSize) : 16384u;
        ctrlDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            sharedPageBytes, sharedPageBytes);
        ringDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            PERIDOT_AUDIO_RING_BYTES, sharedPageBytes);
        inRingDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            PERIDOT_AUDIO_IN_RING_BYTES, sharedPageBytes);
        if (!ctrlDesc || !ringDesc || !inRingDesc) {
            native_audio_stats[0] = -3;
            return false;
        }

        bzero(ctrlDesc->getBytesNoCopy(), sharedPageBytes);
        bzero(ringDesc->getBytesNoCopy(), PERIDOT_AUDIO_RING_BYTES);
        bzero(inRingDesc->getBytesNoCopy(), PERIDOT_AUDIO_IN_RING_BYTES);
        uint8_t *ctrlBase = reinterpret_cast<uint8_t *>(ctrlDesc->getBytesNoCopy());
        ctrl = reinterpret_cast<volatile PeridotAudioControl *>(ctrlBase);
        diag = reinterpret_cast<volatile PeridotAudioDiag *>(ctrlBase + PERIDOT_AUDIO_DIAG_OFFSET);
        native_audio_diag_ptr = const_cast<PeridotAudioDiag *>(diag);
        ringPcm = reinterpret_cast<int16_t *>(ringDesc->getBytesNoCopy());
        inRingPcm = reinterpret_cast<int16_t *>(inRingDesc->getBytesNoCopy());
        peridot_audioreach_bind_in_ring(inRingPcm, PERIDOT_AUDIO_IN_RING_MASK, &ctrl->in_write_frame, &ctrl->in_state);

        ctrl->magic               = PERIDOT_AUDIO_MAGIC;
        ctrl->version             = PERIDOT_AUDIO_VERSION;
        ctrl->sample_rate         = PERIDOT_AUDIO_SAMPLE_RATE;
        ctrl->channels            = PERIDOT_AUDIO_CHANNELS;
        ctrl->period_frames       = PERIDOT_AUDIO_PERIOD_FRAMES;
        ctrl->ring_frames         = PERIDOT_AUDIO_RING_FRAMES;
        ctrl->flags               = 0u;
        ctrl->io_seed             = ioSeed;
        ctrl->host_clock_hz       = hostHz;
        ctrl->ticks_per_frame_q32 = (hostHz << 32) / PERIDOT_AUDIO_SAMPLE_RATE;
        ctrl->out_start_host      = mach_absolute_time();
        ctrl->vol_0_100           = volValue;
        ctrl->mute                = muteValue;
        native_audio_stats[0] = 1;

        retain();
        thread_t t = nullptr;
        if (kernel_thread_start(&PeridotAudio::workerEntry, this, &t) != KERN_SUCCESS || !t) {
            release();
            native_audio_stats[0] = -4;
            return false;
        }
        thread_deallocate(t);
        native_audio_stats[0] = 2;

        setName(PERIDOT_AUDIO_CLASS);
        setProperty("IOClass", PERIDOT_AUDIO_CLASS);
        setProperty("IOUserClientClass", "PeridotAudioUserClient");
        /* PERIDOT_F255_AUDIO_HAL_UUID: least-privilege allowlist only (never "*"). */
        setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");
        setProperty("SampleRate", PERIDOT_AUDIO_SAMPLE_RATE, 32);
        setProperty("Channels", PERIDOT_AUDIO_CHANNELS, 32);
        setProperty("HostClockHz", hostHz, 64);

        __atomic_store_n(&gPeridotAudioInstance, this, __ATOMIC_RELEASE);
        strlcpy(native_audio_text, "PeridotAudio:HAL-f282", sizeof(native_audio_text));

        registerService();
        native_audio_stats[0] = 3;
        return true;
    }
};

OSDefineMetaClassAndStructors(PeridotAudio, IOService)

class PeridotAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PeridotAudioUserClient)

public:
    PeridotAudio *owner = nullptr;
    task_t clientTask = nullptr;
    IOLock *lifecycleLock = nullptr;

    PeridotAudio *retainOwner() {
        if (!lifecycleLock) return nullptr;
        IOLockLock(lifecycleLock);
        PeridotAudio *inst = owner;
        if (inst) inst->retain();
        IOLockUnlock(lifecycleLock);
        return inst;
    }

    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
            return false;
        }
        clientTask = owningTask;
        return true;
    }

    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        PeridotAudio *inst = __atomic_load_n(&gPeridotAudioInstance, __ATOMIC_ACQUIRE);
        if (!inst || provider != static_cast<IOService *>(inst)) return false;
        lifecycleLock = IOLockAlloc();
        if (!lifecycleLock) return false;
        IOLockLock(lifecycleLock);
        owner = inst;
        owner->retain();
        IOLockUnlock(lifecycleLock);
        __atomic_fetch_add(&native_audio_stats[1], 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&native_audio_stats[2], 1, __ATOMIC_RELAXED);
        return true;
    }

    void free(void) override {
        if (lifecycleLock) {
            IOLockFree(lifecycleLock);
            lifecycleLock = nullptr;
        }
        IOUserClient::free();
    }

    IOReturn clientClose(void) override {
        PeridotAudio *inst = nullptr;
        if (lifecycleLock) {
            IOLockLock(lifecycleLock);
            inst = owner;
            owner = nullptr;
            IOLockUnlock(lifecycleLock);
        }
        if (inst) {
            int32_t prev = __atomic_fetch_sub(&native_audio_stats[2], 1, __ATOMIC_ACQ_REL);
            if (prev == 1) {
                inst->handleStopOutput();
                inst->handleStopInput();
            }
            inst->release();
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientDied(void) override {
        return clientClose();
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        PeridotAudio *inst = retainOwner();
        if (!inst || !memory) {
            if (inst) inst->release();
            return kIOReturnBadArgument;
        }
        IOReturn ret = kIOReturnUnsupported;
        if (options) *options = 0;
        if (type == PeridotAudioMemControl) {
            if (!inst->ctrlDesc) {
                ret = kIOReturnNoMemory;
            } else {
                inst->ctrlDesc->retain();
                *memory = inst->ctrlDesc;
                native_audio_stats[10] = (native_audio_stats[10] & 0xffff0000) | ((native_audio_stats[10] + 1) & 0xffff);
                ret = kIOReturnSuccess;
            }
        } else if (type == PeridotAudioMemOutRing) {
            if (!inst->ringDesc) {
                ret = kIOReturnNoMemory;
            } else {
                inst->ringDesc->retain();
                *memory = inst->ringDesc;
                __atomic_fetch_add(&native_audio_stats[10], (1 << 16), __ATOMIC_RELAXED);
                ret = kIOReturnSuccess;
            }
        } else if (type == PeridotAudioMemInRing) {
            if (!inst->inRingDesc) {
                ret = kIOReturnNoMemory;
            } else {
                inst->inRingDesc->retain();
                *memory = inst->inRingDesc;
                ret = kIOReturnSuccess;
            }
        }
        inst->release();
        return ret;
    }

    IOReturn handleSetHostClock(user_addr_t userAddr) {
        /* STAGE1_16K_HCLK_SAFE: Never call mach_vm_protect(VM_PROT_COPY) on a 16 KiB page sharing __TEXT,__text! */
        if (!owner || !clientTask || !userAddr || (userAddr & 7ULL) != 0ULL) {
            return kIOReturnBadArgument;
        }
        double curVal = 0.0;
        if (copyin(userAddr, &curVal, sizeof(curVal)) != 0) {
            return kIOReturnVMError;
        }
        const double targetHz = static_cast<double>(owner->hostHz);
        if (targetHz <= 0.0) {
            return kIOReturnInternalError;
        }
        const double invTarget = 1.0 / targetHz;
        if ((curVal >= targetHz - 100.0 && curVal <= targetHz + 100.0) ||
            (curVal >= invTarget - 1e-11 && curVal <= invTarget + 1e-11)) {
            if (owner->ctrl) owner->ctrl->flags |= PeridotAudioFlagHostClkPatched;
            return kIOReturnSuccess;
        }
        double writeVal = 0.0;
        uint32_t isInv = 0u;
        if (curVal >= 23999000.0 && curVal <= 24001000.0) {
            writeVal = targetHz;
            isInv = 0u;
        } else if (curVal >= 4.1665e-8 && curVal <= 4.1668e-8) {
            writeVal = invTarget;
            isInv = 1u;
        } else {
            return kIOReturnBadArgument;
        }
        vm_map_t map = get_task_map(clientTask);
        if (!map) return kIOReturnVMError;
        uint64_t pageSz = static_cast<uint64_t>(vm_map_page_size(map));
        if (pageSz < 4096ULL || (pageSz & (pageSz - 1ULL)) != 0ULL) {
            return kIOReturnVMError;
        }
        mach_vm_address_t page = static_cast<mach_vm_address_t>(userAddr) & ~(pageSz - 1ULL);
        if (pageSz > 4096ULL) {
            void *scanBuf = IOMallocData(static_cast<size_t>(pageSz));
            if (!scanBuf) {
                uint32_t _si = __atomic_fetch_add(&gHclk16kSkipCnt, 1u, __ATOMIC_RELAXED);
                if (_si < 4u) {
                    gHclk16kSkipAddr[_si] = static_cast<uint64_t>(userAddr);
                    gHclk16kSkipHits[_si] = 0u;
                    gHclk16kSkipWord[_si] = 0xdead0001u;
                }
                if (gHclk16kLogCnt < kHclk16kLogMax) {
                    gHclk16kLogCnt++;
                    char lb[160];
                    int ln = hclk_snprintf(lb, sizeof(lb), "[HCLK16K] SKIP_EXEC addr=0x%llx pg=0x%llx hits=0 w=0xdead0001",
                                           static_cast<unsigned long long>(userAddr),
                                           static_cast<unsigned long long>(page));
                    if (ln > 0) audioLogAppend(lb, static_cast<uint32_t>(ln));
                }
                return kIOReturnSuccess;
            }
            int copyRc = copyin(static_cast<user_addr_t>(page), scanBuf, static_cast<size_t>(pageSz));
            uint32_t execHits = 0u;
            uint32_t firstW = 0u;
            if (copyRc == 0) {
                const uint32_t *words = reinterpret_cast<const uint32_t *>(scanBuf);
                const uint32_t nWords = static_cast<uint32_t>(pageSz / 4ULL);
                for (uint32_t i = 0u; i < nWords; ++i) {
                    if (hclkIsArm64eExecOpcode(words[i])) {
                        if (execHits == 0u) firstW = words[i];
                        execHits++;
                    }
                }
            }
            IOFreeData(scanBuf, static_cast<size_t>(pageSz));
            if (copyRc != 0 || execHits > 0u) {
                uint32_t _si = __atomic_fetch_add(&gHclk16kSkipCnt, 1u, __ATOMIC_RELAXED);
                if (_si < 4u) {
                    gHclk16kSkipAddr[_si] = static_cast<uint64_t>(userAddr);
                    gHclk16kSkipHits[_si] = execHits;
                    gHclk16kSkipWord[_si] = (copyRc != 0) ? 0xdead0002u : firstW;
                }
                if (gHclk16kLogCnt < kHclk16kLogMax) {
                    gHclk16kLogCnt++;
                    char lb[160];
                    int ln = hclk_snprintf(lb, sizeof(lb), "[HCLK16K] SKIP_EXEC addr=0x%llx pg=0x%llx hits=%u w=0x%08x",
                                           static_cast<unsigned long long>(userAddr),
                                           static_cast<unsigned long long>(page),
                                           static_cast<unsigned>(execHits),
                                           static_cast<unsigned>(copyRc != 0 ? 0xdead0002u : firstW));
                    if (ln > 0) audioLogAppend(lb, static_cast<uint32_t>(ln));
                }
                /* Return success so userspace PeridotAudioPlugIn skips its broken 4 KiB vm_protect fallback! */
                return kIOReturnSuccess;
            }
        }
        /* Query the real region protection: never strip write/execute from a 16 KiB
         * page that also contains other globals or __TEXT code. */
        mach_vm_address_t regionAddr = page;
        mach_vm_size_t regionSize = 0;
        vm_region_basic_info_data_64_t rinfo;
        bzero(&rinfo, sizeof(rinfo));
        mach_msg_type_number_t rcount = VM_REGION_BASIC_INFO_COUNT_64;
        kern_return_t rkr = mach_vm_region(map, &regionAddr, &regionSize, VM_REGION_BASIC_INFO_64,
                                           reinterpret_cast<vm_region_info_t>(&rinfo), &rcount, NULL);
        if (rkr != KERN_SUCCESS || regionAddr > page || regionSize < pageSz ||
            (page - regionAddr) > (regionSize - pageSz)) {
            return kIOReturnVMError;
        }
        const vm_prot_t origProt = rinfo.protection;
        if (origProt & kVmProtExecute) {
            uint32_t _xi = __atomic_fetch_add(&gHclk16kSkipCnt, 1u, __ATOMIC_RELAXED);
            if (_xi < 4u) {
                gHclk16kSkipAddr[_xi] = static_cast<uint64_t>(userAddr);
                gHclk16kSkipHits[_xi] = 1u;
                gHclk16kSkipWord[_xi] = 0xdead0003u;
            }
            return kIOReturnNotWritable;
        }
        kern_return_t kr = mach_vm_protect(map, page, pageSz, FALSE, origProt | kVmProtWrite | kVmProtCopy);
        if (kr != KERN_SUCCESS) {
            kr = mach_vm_protect(map, page, pageSz, FALSE, origProt | kVmProtWrite);
            if (kr != KERN_SUCCESS) {
                return kIOReturnNotWritable;
            }
        }
        if (copyout(&writeVal, userAddr, sizeof(writeVal)) != 0) {
            mach_vm_protect(map, page, pageSz, FALSE, origProt);
            return kIOReturnVMError;
        }
        mach_vm_protect(map, page, pageSz, FALSE, origProt);
        {
            uint32_t _oi = __atomic_fetch_add(&gHclk16kOkCnt, 1u, __ATOMIC_RELAXED);
            if (_oi < 4u) {
                gHclk16kOkAddr[_oi] = static_cast<uint64_t>(userAddr);
            }
        }
        if (gHclk16kLogCnt < kHclk16kLogMax) {
            gHclk16kLogCnt++;
            char lb[160];
            int ln = hclk_snprintf(lb, sizeof(lb), "[HCLK16K] PATCH_OK addr=0x%llx pg=0x%llx inv=%u",
                                   static_cast<unsigned long long>(userAddr),
                                   static_cast<unsigned long long>(page),
                                   static_cast<unsigned>(isInv));
            if (ln > 0) audioLogAppend(lb, static_cast<uint32_t>(ln));
        }
        if (owner->ctrl) owner->ctrl->flags |= PeridotAudioFlagHostClkPatched;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch * /*dispatch*/,
                            OSObject * /*target*/, void * /*reference*/) override {
        PeridotAudio *inst = retainOwner();
        if (!inst) return kIOReturnNotOpen;
        __atomic_fetch_add(&native_audio_stats[8], 1, __ATOMIC_RELAXED);
        native_audio_stats[9] = static_cast<int32_t>((selector & 0xffu) | ((native_audio_stats[8] & 0xffffu) << 8));

        IOReturn ret = kIOReturnUnsupported;
        switch (selector) {
        case PeridotAudioSelStartOutput:
            ret = inst->handleStartOutput();
            break;

        case PeridotAudioSelStopOutput:
            ret = inst->handleStopOutput();
            break;

        case PeridotAudioSelStartInput:
            ret = inst->handleStartInput();
            break;

        case PeridotAudioSelStopInput:
            ret = inst->handleStopInput();
            break;

        case PeridotAudioSelSetHostClock:
            if (!args || args->scalarInputCount < 1u || !args->scalarInput) {
                ret = kIOReturnBadArgument;
            } else {
                ret = handleSetHostClock(static_cast<user_addr_t>(args->scalarInput[0]));
            }
            break;

        case PeridotAudioSelSetVolume: {
            uint32_t v = 75u, m = 0u;
            if (args && args->scalarInputCount >= 2u && args->scalarInput) {
                v = static_cast<uint32_t>(args->scalarInput[0]);
                m = static_cast<uint32_t>(args->scalarInput[1]);
            }
            ret = inst->handleSetVolume(v, m);
            break;
        }

        case PeridotAudioSelLog:
            if (args && args->structureInput && args->structureInputSize > 0u) {
                audioLogAppend(static_cast<const char *>(args->structureInput), args->structureInputSize);
            }
            ret = kIOReturnSuccess;
            break;

        default:
            ret = kIOReturnUnsupported;
            break;
        }
        inst->release();
        return ret;
    }
};

OSDefineMetaClassAndStructors(PeridotAudioUserClient, IOUserClient)

extern "C" void peridot_audio_start(uint32_t mode) {
    PeridotAudio *dev = new PeridotAudio;
    if (!dev || !dev->init() || !dev->attach(IOService::getPlatform())) {
        if (dev) dev->release();
        native_audio_stats[0] = -1;
        return;
    }
    if (!dev->startAudio(mode)) {
        dev->detach(IOService::getPlatform());
        dev->release();
        return;
    }
    dev->release();
}
