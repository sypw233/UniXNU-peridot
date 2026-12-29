/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F254_AUDIO_HAL: Shared kernel/userland ABI for PeridotAudio IOService + CoreAudio HAL */
/* PERIDOT_F259_HAL_TRACE: Adds 64-entry property/lifecycle trace ring inside PeridotAudioDiag */
#ifndef PERIDOT_AUDIO_ABI_H
#define PERIDOT_AUDIO_ABI_H

#include <stdint.h>

#define PERIDOT_AUDIO_CLASS           "PeridotAudio"
#define PERIDOT_AUDIO_MAGIC           0x50444155u /* 'PDAU' */
#define PERIDOT_AUDIO_VERSION         2u

#define PERIDOT_AUDIO_SAMPLE_RATE     48000u
#define PERIDOT_AUDIO_CHANNELS        2u
#define PERIDOT_AUDIO_IN_CHANNELS     2u /* PERIDOT_F522_DUALMIC_AEC: ch0=Bottom(AMIC1), ch1=Top(AMIC3) */
#define PERIDOT_AUDIO_PERIOD_FRAMES   480u        /* 10 ms at 48 kHz */
#define PERIDOT_AUDIO_RING_FRAMES     65536u      /* power of two; 1.365 s at 48 kHz */
#define PERIDOT_AUDIO_RING_MASK       (PERIDOT_AUDIO_RING_FRAMES - 1u)
#define PERIDOT_AUDIO_RING_BYTES      (PERIDOT_AUDIO_RING_FRAMES * PERIDOT_AUDIO_CHANNELS * sizeof(int16_t)) /* 262144 B */
#define PERIDOT_AUDIO_LEAD_FRAMES     1920u       /* 40 ms initial lead */
/* PERIDOT_F522_DUALMIC_AEC: Stereo 2ch S16LE capture ring (65536 frames * 2ch * 2B = 256 KiB, 1.365 s @ 48 kHz) */
#define PERIDOT_AUDIO_IN_RING_FRAMES  65536u
#define PERIDOT_AUDIO_IN_RING_MASK    (PERIDOT_AUDIO_IN_RING_FRAMES - 1u)
#define PERIDOT_AUDIO_IN_RING_BYTES   (PERIDOT_AUDIO_IN_RING_FRAMES * PERIDOT_AUDIO_IN_CHANNELS * sizeof(int16_t))

#define PERIDOT_AUDIO_TRACE_CAP       96u

enum {
    PeridotAudioFlagOutputRunning  = 1u << 0,
    PeridotAudioFlagInputRunning   = 1u << 1,
    PeridotAudioFlagMuted          = 1u << 2,
    PeridotAudioFlagHostClkPatched = 1u << 3,
};

enum {
    PeridotAudioMemControl = 0u,
    PeridotAudioMemOutRing = 1u,
    PeridotAudioMemInRing  = 2u,
};

enum {
    PeridotAudioSelStartOutput  = 0u,
    PeridotAudioSelStopOutput   = 1u,
    PeridotAudioSelStartInput   = 2u,
    PeridotAudioSelStopInput    = 3u,
    PeridotAudioSelSetHostClock = 4u,
    PeridotAudioSelSetVolume    = 5u, /* scalar[0]=vol_0_100, scalar[1]=mute_0_1 */
    PeridotAudioSelLog          = 6u, /* structIn: UTF-8 diag line */
};

enum {
    PeridotTraceOpHasFalse  = 1u,
    PeridotTraceOpGetSize   = 2u,
    PeridotTraceOpGetData   = 3u,
    PeridotTraceOpSetData   = 4u,
    PeridotTraceOpAddClient = 5u,
    PeridotTraceOpRemClient = 6u,
    PeridotTraceOpStartIO   = 7u,
    PeridotTraceOpStopIO    = 8u,
    PeridotTraceOpInit      = 9u,
};

typedef struct PeridotAudioControl {
    uint32_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t period_frames;
    uint32_t ring_frames;
    uint32_t flags;
    uint32_t io_seed;
    uint64_t ticks_per_frame_q32; /* (host_hz << 32) / 48000 */
    uint64_t host_clock_hz;       /* 19200000 on SM8635 */
    uint64_t out_start_host;      /* mach_absolute_time() when output started */
    uint64_t out_write_frame;     /* HAL write cursor (frames) */
    uint64_t out_read_frame;      /* kernel consumer cursor (frames) */
    uint32_t vol_0_100;           /* 0..100 */
    uint32_t mute;                /* 0/1 */
    uint64_t out_first_write_frame; /* UINT64_MAX until first WriteMix after START_IO */
    /* PERIDOT_F495_HAL_MIC_CAPTURE: SPSC mono S16LE capture ring control (appended to preserve offsets) */
    uint64_t in_start_host;
    uint64_t in_write_frame;
    uint64_t in_read_frame;
    uint32_t in_req_active;
    uint32_t in_state;       /* 0=idle, 1=starting, 2=running, 3=error */
    uint32_t in_read_cycles;
    uint32_t in_io_nonzero;
    uint32_t in_io_peak;
    uint32_t in_io_peak_ch1;
} PeridotAudioControl;

typedef struct PeridotAudioTraceEntry {
    uint32_t op;     /* PeridotTraceOp* | (scope_byte << 8) */
    uint32_t obj;    /* AudioObjectID */
    uint32_t sel;    /* 4CC selector */
    uint32_t status; /* OSStatus or count */
} PeridotAudioTraceEntry;

typedef struct PeridotAudioDiag {
    uint32_t hal_init_count;
    uint32_t hal_open_err;
    uint32_t host_clock_status;   /* 1=patched_kern, 2=patched_user, 3=already_ok, >=10=err */
    uint32_t hal_start_io_count;
    uint32_t hal_stop_io_count;
    uint32_t hal_io_cycles;
    uint32_t hal_io_nonzero;
    uint32_t hal_io_peak;
    uint64_t hal_io_frames;
    uint32_t hal_vol_sets;
    uint32_t hal_mute_sets;
    uint32_t hal_zts_calls;
    uint32_t hal_last_prop;
    uint32_t hal_add_client;
    uint32_t hal_rem_client;
    uint32_t trace_head;
    uint32_t trace_err_count;
    PeridotAudioTraceEntry trace[PERIDOT_AUDIO_TRACE_CAP];
} PeridotAudioDiag;

#define PERIDOT_AUDIO_DIAG_OFFSET 2048u

#endif /* PERIDOT_AUDIO_ABI_H */
