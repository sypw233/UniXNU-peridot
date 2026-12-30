/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared ABI between PeridotIrisUserClient (XNU kernel) and PeridotVideoFix.mm (userspace VideoToolbox hook). */
#ifndef PERIDOT_IRIS_ABI_H
#define PERIDOT_IRIS_ABI_H

#include <stdint.h>

#define PERIDOT_IRIS_SERVICE_NAME     "PeridotIris"
#define PERIDOT_IRIS_ABI_VERSION      2u
#define PERIDOT_IRIS_MAX_OUT_SLOTS    24u
#define PERIDOT_IRIS_MAX_BATCH_FRAMES 8u

enum PeridotIrisCodec : uint32_t {
    PeridotIrisCodecAvc  = 1u,
    PeridotIrisCodecHevc = 3u,
};

enum PeridotIrisSelector : uint32_t {
    PeridotIrisSelGetInfo        = 0u,
    PeridotIrisSelOpenSession    = 1u,
    PeridotIrisSelRegisterOutput = 2u,
    PeridotIrisSelSubmitAndPoll  = 3u,
    PeridotIrisSelRequeueOutput  = 4u,
    PeridotIrisSelDrainFlush     = 5u,
    PeridotIrisSelCloseSession   = 6u,
    PeridotIrisSelUserLog        = 7u,
};

enum PeridotIrisStatus : int32_t {
    PeridotIrisOk             = 0,
    PeridotIrisStatusBusy     = 1,   /* all input slots currently in-flight; caller should retry after draining outputs */
    PeridotIrisStatusNeedReinit = 2, /* PSC reported resolution exceeding registered output buffers */
    PeridotIrisErrNotReady    = -1,
    PeridotIrisErrNoSlot      = -2,
    PeridotIrisErrBadArg      = -3,
    PeridotIrisErrHw          = -4,
    PeridotIrisErrTimeout     = -5,
    PeridotIrisErrVm          = -6,
};

struct PeridotIrisInfoOut {
    uint32_t abiVersion;
    uint32_t ready;
    uint32_t stage;
    uint32_t activeSessions;
    uint64_t decodedFrames;
    uint32_t smmuFsrNs;
    uint32_t smmuFsrPxl;
    char     fwVersion[96];
};

struct PeridotIrisOpenIn {
    uint32_t codec;          /* PeridotIrisCodec */
    uint32_t width;          /* coded/display width */
    uint32_t height;         /* coded/display height */
    uint32_t flags;          /* reserved (0) */
};

struct PeridotIrisOpenOut {
    uint32_t sessionId;
    uint32_t alignedWidth;   /* ALIGN(width, 128) for linear NV12 */
    uint32_t alignedHeight;  /* ALIGN(height, 32) for linear NV12 */
    uint32_t strideY;        /* bytes per row for Y and UV */
    uint32_t scanlinesY;     /* Y plane height in rows (UV starts at strideY * scanlinesY) */
    uint32_t outputBufSize;  /* total linear NV12 bytes required */
    uint32_t minOutCount;    /* recommended output slot count (<= PERIDOT_IRIS_MAX_OUT_SLOTS) */
    int32_t  status;         /* PeridotIrisStatus */
};

struct PeridotIrisRegOutIn {
    uint32_t sessionId;
    uint32_t slotId;         /* 0 .. PERIDOT_IRIS_MAX_OUT_SLOTS - 1 */
    uint64_t userAddr;       /* IOSurface base address in caller task */
    uint32_t bufSize;        /* total mapped size >= outputBufSize */
    uint32_t strideY;
    uint32_t scanlinesY;
    uint32_t reserved;
};

struct PeridotIrisCompletedFrame {
    uint32_t slotId;
    uint32_t dataSize;
    uint32_t picType;
    uint32_t flags;          /* bit0=keyframe, bit1=corrupt, bit2=drain_last */
    uint64_t timestampNs;    /* echoed caller frameToken / timestamp */
};

struct PeridotIrisSubmitIn {
    uint32_t sessionId;
    uint32_t dataSize;       /* Annex-B AU bytes at userAddr (0 = poll only) */
    uint64_t userAddr;       /* bitstream address in caller task */
    uint64_t timestampNs;    /* opaque frameToken echoed back in PeridotIrisCompletedFrame */
    uint32_t flags;          /* bit0=codec_config, bit1=idr */
    uint32_t waitMs;         /* max wait for >=1 completed frame or free input slot */
};

struct PeridotIrisSubmitOut {
    int32_t  status;         /* PeridotIrisStatus */
    uint32_t numCompleted;   /* 0..PERIDOT_IRIS_MAX_BATCH_FRAMES */
    uint32_t inFlightInput;
    uint32_t inFlightOutput;
    uint32_t decodedWidth;
    uint32_t decodedHeight;
    uint32_t cropLeftTop;    /* (left << 16) | top */
    uint32_t cropRightBottom;/* (right << 16) | bottom */
    PeridotIrisCompletedFrame frames[PERIDOT_IRIS_MAX_BATCH_FRAMES];
};

struct PeridotIrisUserLogIn {
    char msg[192];
};

#endif /* PERIDOT_IRIS_ABI_H */
