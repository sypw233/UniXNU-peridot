// SPDX-License-Identifier: BSD-2-Clause-Patent
// Peridot (SM8635) board adapter connecting pure-kernel NativeIOA2Audio
// (Speaker, Receiver, HPMic, Actuator) to PeridotAudioReach (AudioReach GPR +
// AW88261 + WCD9375) and PeridotHaptics (AW86927).
// Activated by boot-arg peridot-ioa2=1 (skips legacy userspace PeridotAudio HAL).
#include "NativeIOA2Audio.h"
#include "PeridotAudioReach.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern volatile int32_t native_haptics_stats[10] __attribute__((weak_import));
extern volatile int32_t native_ioa2_reg_stage __attribute__((weak_import));
extern volatile uint32_t native_gpu_dcvs[15] __attribute__((weak_import));
extern int peridot_haptics_tap(uint32_t gain, uint32_t loops) __attribute__((weak_import));
extern void peridot_haptics_stop(void) __attribute__((weak_import));

// [0] stage (-N=err, 1=started, 2=published, 3=running)
// [1] pub_err, [2] spk_starts, [3] rcv_starts, [4] mic_starts, [5] act_starts
// [6] out_frames_k, [7] in_frames_k, [8] out_dma_wraps, [9] act_taps, [10] spk_vol, [11] peak_out
volatile int32_t peridot_ioa2_stats[12];
}

namespace {

constexpr uint32_t kRingFrames = NATIVE_IOA2_RING_FRAMES;
constexpr uint32_t kRingMask = kRingFrames - 1u;
constexpr uint32_t kDmaPeriodFrames = 240u;

NativeIOA2SharedState gShared = {};
volatile int32_t gLegacySvcCounters[8] = {};
volatile bool gStarted = false;

// PeridotAudioReach's capWriteMonoRing495 writes STEREO int16 frames (* 2u),
// so stage capture in a dedicated stereo ring and downmix to mono mic_ring.
int16_t gCapStereoRing[kRingFrames * 2u] = {};
int16_t gLocalOut[512 * 2] = {};
volatile uint64_t gCapWrFrame = 0;
volatile uint32_t gCapState = 0;

// Lock-free haptic actuator bridge (never blocks ioa2TickCallback).
volatile uint32_t gActPendingAmp = 0;
volatile uint32_t gActStopReq = 0;
volatile uint32_t gActTaps = 0;

int actStart(void *) {
    return (&peridot_haptics_tap != nullptr) ? 0 : -19;
}

void actResetCancel(void *) {
    __atomic_store_n(&gActStopReq, 0u, __ATOMIC_RELEASE);
}

void actEnqueueSample(void *, uint8_t amplitude) {
    if (amplitude == 0u) return;
    uint32_t cur = __atomic_load_n(&gActPendingAmp, __ATOMIC_RELAXED);
    while (amplitude > cur) {
        if (__atomic_compare_exchange_n(&gActPendingAmp, &cur, amplitude, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

void actCancel(void *) {
    __atomic_store_n(&gActPendingAmp, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gActStopReq, 1u, __ATOMIC_RELEASE);
}

const NativeIOA2ActuatorOps kActuatorOps = {
    nullptr,
    actStart,
    actResetCancel,
    actEnqueueSample,
    actCancel,
};

void actWorkerThread(void *, wait_result_t) {
    uint64_t lastTapNs = 0;
    for (;;) {
        if (__atomic_exchange_n(&gActStopReq, 0u, __ATOMIC_ACQ_REL)) {
            if (&peridot_haptics_stop != nullptr) peridot_haptics_stop();
        }
        const uint32_t amp = __atomic_exchange_n(&gActPendingAmp, 0u, __ATOMIC_ACQ_REL);
        if (amp > 0u && &peridot_haptics_tap != nullptr &&
            (&native_haptics_stats != nullptr) &&
            __atomic_load_n(&native_haptics_stats[0], __ATOMIC_ACQUIRE) == 6) {
            uint64_t nowAbs = mach_absolute_time();
            uint64_t nowNs = 0;
            absolutetime_to_nanoseconds(nowAbs, &nowNs);
            if (nowNs >= lastTapNs + 30000000ULL) {
                uint32_t gain = 0x20u + (amp * 0x5fu) / 127u;
                if (gain > 0x7fu) gain = 0x7fu;
                if (peridot_haptics_tap(gain, 0u) == 0) {
                    const uint32_t t = __atomic_add_fetch(&gActTaps, 1u, __ATOMIC_RELAXED);
                    peridot_ioa2_stats[9] = static_cast<int32_t>(t);
                }
                nowAbs = mach_absolute_time();
                absolutetime_to_nanoseconds(nowAbs, &lastTapNs);
            }
        }
        const bool active = __atomic_load_n(&gShared.actuator_running, __ATOMIC_ACQUIRE) != 0u;
        IOSleep(active ? 8u : 60u);
    }
}

void ioa2MainThread(void *, wait_result_t) {
    peridot_ioa2_stats[0] = 1;

    // Register AudioReach GLINK channel ("adsp_apps") immediately so it catches
    // the ADSP OPEN edge (PeridotAudioReach does zero OSKext calls, so it cannot
    // contend with early GPU loading).
    peridot_audioreach_init();
    peridot_audioreach_bind_in_ring(gCapStereoRing, kRingMask, &gCapWrFrame, &gCapState);

    // Wait for GPU DCVS (after GpuPowerProbe finishes its OSKext load) or up to 16s
    // so early GPU publication never contends with IOAudio2Family registration.
    for (unsigned i = 0; i < 64u; ++i) {
        peridot_audioreach_poll();
        if (&native_gpu_dcvs && __atomic_load_n(&native_gpu_dcvs[0], __ATOMIC_ACQUIRE) != 0u) break;
        IOSleep(250u);
    }
    for (unsigned i = 0; i < 4u; ++i) {
        peridot_audioreach_poll();
        IOSleep(250u);
    }

    NativeIOA2Config cfg;
    native_ioa2_config_init_defaults(&cfg);
    native_ioa2_config_set_slew_19_2mhz(&cfg);
    cfg.initial_route = NATIVE_IOA2_ROUTE_SPEAKER;
    cfg.endpoint_mask = NATIVE_IOA2_EP_ALL;
    cfg.speaker_channels = 2u;
    cfg.receiver_channels = 1u;
    cfg.mic_channels = 1u;
    cfg.enable_actuator = (&peridot_haptics_tap != nullptr);
    cfg.actuator_ops = cfg.enable_actuator ? &kActuatorOps : nullptr;
    cfg.manufacturer = "Apple";
    cfg.service_counters = gLegacySvcCounters;

    int rc = -1;
    for (unsigned attempt = 0; attempt < 10u; ++attempt) {
        peridot_ioa2_stats[1] = (&native_ioa2_reg_stage) ? native_ioa2_reg_stage : 0;
        rc = native_ioa2_audio_publish_into(&cfg, &gShared);
        if (rc == 0) break;
        peridot_ioa2_stats[1] = (&native_ioa2_reg_stage) ? native_ioa2_reg_stage : rc;
        IOSleep(500u);
    }
    if (rc != 0) {
        peridot_ioa2_stats[0] = -2;
        peridot_ioa2_stats[1] = rc;
        printf("[peridot-ioa2] publish failed rc=%d\n", rc);
        thread_terminate(current_thread());
        return;
    }

    peridot_ioa2_stats[0] = 2;
    peridot_ioa2_stats[1] = 0;

    thread_t actThread = nullptr;
    if (cfg.enable_actuator &&
        kernel_thread_start(actWorkerThread, nullptr, &actThread) == KERN_SUCCESS) {
        thread_deallocate(actThread);
    }

    uint32_t lastOutEpoch = 0u;
    uint32_t lastInEpoch = 0u;
    uint64_t outReadPos = 0ULL;
    uint64_t outTotalFrames = 0ULL;
    uint64_t outDmaFrames = 0ULL;
    uint32_t lastWrDone = __atomic_load_n(&native_audio_dsp_stats[9], __ATOMIC_RELAXED);
    bool capRequested = false;
    uint64_t capReadFrame = 0ULL;
    uint64_t inTotalFrames = 0ULL;
    int32_t maxOutPeak = 0;

    peridot_ioa2_stats[0] = 3;

    for (;;) {
        const uint32_t spkRun = __atomic_load_n(&gShared.speaker_running, __ATOMIC_ACQUIRE);
        const uint32_t rcvRun = __atomic_load_n(&gShared.receiver_running, __ATOMIC_ACQUIRE);
        const uint32_t micRun = __atomic_load_n(&gShared.mic_running, __ATOMIC_ACQUIRE);
        const uint32_t outEpoch = __atomic_load_n(&gShared.output_epoch, __ATOMIC_ACQUIRE);
        const uint32_t inEpoch = __atomic_load_n(&gShared.input_epoch, __ATOMIC_ACQUIRE);

        peridot_ioa2_stats[2] = static_cast<int32_t>(__atomic_load_n(&gShared.speaker_starts, __ATOMIC_RELAXED));
        peridot_ioa2_stats[3] = static_cast<int32_t>(__atomic_load_n(&gShared.receiver_starts, __ATOMIC_RELAXED));
        peridot_ioa2_stats[4] = static_cast<int32_t>(__atomic_load_n(&gShared.mic_starts, __ATOMIC_RELAXED));
        peridot_ioa2_stats[5] = static_cast<int32_t>(__atomic_load_n(&gShared.actuator_starts, __ATOMIC_RELAXED));
        peridot_ioa2_stats[10] = static_cast<int32_t>(__atomic_load_n(&gShared.speaker_volume, __ATOMIC_RELAXED));

        if (outEpoch != lastOutEpoch) {
            lastOutEpoch = outEpoch;
            outReadPos = 0ULL;
            if (spkRun || rcvRun) {
                peridot_audioreach_flush();
                peridot_audioreach_prewarm();
            }
        }
        if (inEpoch != lastInEpoch) {
            lastInEpoch = inEpoch;
            capReadFrame = __atomic_load_n(&gCapWrFrame, __ATOMIC_ACQUIRE);
        }

        const bool anyOut = (spkRun != 0u) || (rcvRun != 0u);
        if (anyOut) {
            const uint32_t activeRoute = (rcvRun && !spkRun)
                ? NATIVE_IOA2_ROUTE_RECEIVER
                : NATIVE_IOA2_ROUTE_SPEAKER;
            __atomic_store_n(&gShared.active_route, activeRoute, __ATOMIC_RELEASE);

            const uint64_t cpos = native_ioa2_client_output_pos(activeRoute);
            if (cpos < outReadPos) {
                outReadPos = (cpos > 256ULL) ? (cpos - 256ULL) : 0ULL;
            }
            const int16_t *ring = (activeRoute == NATIVE_IOA2_ROUTE_RECEIVER)
                ? gShared.receiver_ring
                : gShared.speaker_ring;
            const uint32_t vol = (activeRoute == NATIVE_IOA2_ROUTE_RECEIVER)
                ? __atomic_load_n(&gShared.receiver_volume, __ATOMIC_RELAXED)
                : __atomic_load_n(&gShared.speaker_volume, __ATOMIC_RELAXED);
            const int32_t q15 = static_cast<int32_t>(native_ioa2_volume_q15(vol));

            if (ring && cpos > outReadPos) {
                uint64_t pending = cpos - outReadPos;
                if (pending > (kRingFrames / 2u)) {
                    outReadPos = cpos - 1024ULL;
                    pending = 1024ULL;
                }
                const uint32_t freeSpace = peridot_audioreach_fifo_free();
                uint64_t take = pending < freeSpace ? pending : freeSpace;
                if (take > 512ULL) take = 512ULL;
                if (take > 0ULL) {
                    __atomic_thread_fence(__ATOMIC_ACQUIRE);
                    if (activeRoute == NATIVE_IOA2_ROUTE_RECEIVER) {
                        for (uint64_t i = 0ULL; i < take; ++i) {
                            const uint32_t idx = static_cast<uint32_t>((outReadPos + i) & kRingMask);
                            int32_t s = (static_cast<int32_t>(ring[idx]) * q15) >> 15;
                            int32_t a = s < 0 ? -s : s;
                            if (a > maxOutPeak) maxOutPeak = a;
                            gLocalOut[i * 2u] = static_cast<int16_t>(s);
                            gLocalOut[i * 2u + 1u] = static_cast<int16_t>(s);
                        }
                    } else {
                        for (uint64_t i = 0ULL; i < take; ++i) {
                            const uint32_t idx = static_cast<uint32_t>((outReadPos + i) & kRingMask) * 2u;
                            int32_t l = (static_cast<int32_t>(ring[idx]) * q15) >> 15;
                            int32_t r = (static_cast<int32_t>(ring[idx + 1u]) * q15) >> 15;
                            int32_t al = l < 0 ? -l : l;
                            int32_t ar = r < 0 ? -r : r;
                            int32_t m = al > ar ? al : ar;
                            if (m > maxOutPeak) maxOutPeak = m;
                            gLocalOut[i * 2u] = static_cast<int16_t>(l);
                            gLocalOut[i * 2u + 1u] = static_cast<int16_t>(r);
                        }
                    }
                    peridot_audioreach_feed_pcm(gLocalOut, static_cast<uint32_t>(take));
                    outReadPos += take;
                    outTotalFrames += take;
                    peridot_ioa2_stats[6] = static_cast<int32_t>(outTotalFrames / 1000ULL);
                    peridot_ioa2_stats[11] = maxOutPeak;
                }
            }

            const uint32_t wrDone = __atomic_load_n(&native_audio_dsp_stats[9], __ATOMIC_RELAXED);
            if (wrDone != lastWrDone) {
                const uint32_t delta = wrDone - lastWrDone;
                lastWrDone = wrDone;
                if (delta < 1024u) {
                    outDmaFrames += static_cast<uint64_t>(delta) * kDmaPeriodFrames;
                    peridot_ioa2_stats[8] = static_cast<int32_t>(wrDone);
                    native_ioa2_on_output_dma(activeRoute, outDmaFrames, mach_absolute_time());
                }
            }
        }

        if (micRun != 0u) {
            if (!capRequested) {
                capRequested = true;
                peridot_audioreach_request_capture(1u);
            }
            const uint64_t wr = __atomic_load_n(&gCapWrFrame, __ATOMIC_ACQUIRE);
            if (gShared.mic_ring && wr > capReadFrame) {
                uint64_t avail = wr - capReadFrame;
                if (avail > (kRingFrames / 2u)) {
                    capReadFrame = wr - 1024ULL;
                    avail = 1024ULL;
                }
                for (uint64_t i = 0ULL; i < avail; ++i) {
                    const uint32_t idx = static_cast<uint32_t>((capReadFrame + i) & kRingMask);
                    const int32_t l = gCapStereoRing[idx * 2u];
                    const int32_t r = gCapStereoRing[idx * 2u + 1u];
                    gShared.mic_ring[idx] = static_cast<int16_t>((l + r) >> 1);
                }
                capReadFrame += avail;
                inTotalFrames += avail;
                peridot_ioa2_stats[7] = static_cast<int32_t>(inTotalFrames / 1000ULL);
                native_ioa2_on_input_dma(inTotalFrames, mach_absolute_time());
            }
        } else if (capRequested) {
            capRequested = false;
            peridot_audioreach_request_capture(0u);
        }

        static uint64_t sLastPollAbs = 0ULL;
        const uint64_t nowPollAbs = mach_absolute_time();
        if (sLastPollAbs == 0ULL || (nowPollAbs - sLastPollAbs) >= 384000ULL) { /* 20 ms @ 19.2 MHz */
            sLastPollAbs = nowPollAbs;
            peridot_audioreach_poll();
        }

        if (anyOut || micRun != 0u) {
            IOSleep(4u);
        } else {
            IOSleep(25u);
        }
    }
}

} // namespace

extern "C" void peridot_ioa2_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("peridot-ioa2", &enabled, sizeof(enabled)) || enabled != 1u || gStarted) {
        return;
    }
    gStarted = true;
    thread_t thread = nullptr;
    if (kernel_thread_start(ioa2MainThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        peridot_ioa2_stats[0] = -1;
    }
}
