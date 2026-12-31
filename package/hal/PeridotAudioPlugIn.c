/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F259_AUDIO_HAL: arm64e CoreAudio AudioServerPlugIn for Peridot (SM8635) on iOS 27.0.1 (24A446).
 * Full-duplex Thunderbolt-transport device (1 output 2ch 48kHz + 1 input 1ch 48kHz),
 * empty box/clock/custom lists, Raw clock algorithm, BufferFrameSize, and 64-entry COM4 property trace.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <mach-o/loader.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <unistd.h>

#include "../PeridotAudioAbi.h"

/* iOS SDK hides macOS DataSource FourCC enum names, though VirtualAudio queries them directly */
#ifndef kAudioDevicePropertyDataSource
#define kAudioDevicePropertyDataSource                   'ssrc'
#define kAudioDevicePropertyDataSources                  'ssc#'
#define kAudioDevicePropertyDataSourceNameForIDCFString  'lscn'
#endif


#define kObjPlugIn    kAudioObjectPlugInObject /* 1 */
#define kObjDevice    2u
#define kObjOutStream 3u
#define kObjInStream  4u
#define kObjOutVolume 5u
#define kObjOutMute     6u
/* PERIDOT_F496_HAL_HPMIC_DEVICE: dedicated built-in microphone device for VirtualAudio Device_HPMic_Aspen */
#define kObjMicDevice   7u
#define kObjMicInStream 8u
/* PERIDOT_F498_HAL_HPMIC_CONTROLS: expose AudioServerPlugIn input DataSource/Volume/Mute controls on HPMic */
#define kObjMicDataSource 9u
#define kObjMicVolume     10u
#define kObjMicMute       11u
/* PERIDOT_F506_HAL_RECEIVER: expose Built-In Receiver output device for PhoneCall routing */
#define kObjReceiverDevice    12u
#define kObjReceiverOutStream 13u
#define kObjReceiverVolume    14u
#define kObjReceiverMute      15u
#define kPeridotRcvDataSourceIrcv 0x69726376u /* 'ircv' - Internal Receiver */
#define kPeridotClsSelectorControl   0x736c6374u /* 'slct' kAudioSelectorControlClassID */
#define kPeridotClsDataSourceControl 0x64737263u /* 'dsrc' kAudioDataSourceControlClassID */
#define kPeridotSelCurrentItem       0x73636369u /* 'scci' kAudioSelectorControlPropertyCurrentItem */
#define kPeridotSelAvailableItems    0x73636169u /* 'scai' kAudioSelectorControlPropertyAvailableItems */
#define kPeridotSelItemName          0x7363696eu /* 'scin' kAudioSelectorControlPropertyItemName */
#define kPeridotSelItemKind          0x636c6b6bu /* 'clkk' kAudioSelectorControlPropertyItemKind */
#define kMicVolMinDb (-96.0f)
#define kMicVolMaxDb (48.0f)
/* PERIDOT_F499_HAL_HPMIC_MULTIDS: multi-item current DataSource array for AudioSelectorControl 'scci' */
#define kPeridotMaxCurDataSources 8u
/* PERIDOT_F516_AUDIO_CLKDOM_DECLICK: shared clock domain + short-gap crossfade declick */
#define kPeridotSharedClockDomain 0x5044434bu /* 'PDCK' */
/* PERIDOT_F497_HAL_HPMIC_4CH_4DS: D17AP (AID8002 / d17ap.adt) 4ch + 4 built-in mic DataSources + 44.1/48 kHz */
#define kPeridotMicChannels       4u
#define kPeridotMicDataSourceImic 0x696d6963u /* 'imic' - Bottom */
#define kPeridotMicDataSourceSmic 0x736d6963u /* 'smic' - Back   */
#define kPeridotMicDataSourceFmic 0x666d6963u /* 'fmic' - Front  */
#define kPeridotMicDataSourceLmic 0x6c6d6963u /* 'lmic' - Bottom 2 */
#define kPeridotMicDataSourceImi1 0x696d6931u /* 'imi1' */
static const UInt32 kPeridotMicDataSources[4] = {
    kPeridotMicDataSourceImic,
    kPeridotMicDataSourceSmic,
    kPeridotMicDataSourceFmic,
    kPeridotMicDataSourceLmic,
};
#ifndef kAudioStreamTerminalTypeMicrophone
#define kAudioStreamTerminalTypeMicrophone 0x6d69636du /* 'micm' */
#endif
#ifndef kAudioChannelLabel_Mono
#define kAudioChannelLabel_Mono 42u
#endif

/* Private iOS 27 VirtualAudio / CoreAudio HAL selectors */
#define kPropVirtualAudioAccs 0x61636373u /* 'accs' */
#define kPropDeviceStreamConfig  0x736c6179u /* 'slay' */
#define kPropVirtualAudioAuto 0x6175746fu /* 'auto' */
#define kPropCalcBufferFrames 0x6366737au /* 'cfsz' kAudioDevicePropertyCalculateBufferFrameSize */

#ifndef kAudioObjectPropertyCustomPropertyInfoList
#define kAudioObjectPropertyCustomPropertyInfoList 0x63757374u /* 'cust' */
#endif
#ifndef kAudioPlugInPropertyBoxList
#define kAudioPlugInPropertyBoxList 0x626f7823u /* 'box#' */
#endif
#ifndef kAudioPlugInPropertyClockDeviceList
#define kAudioPlugInPropertyClockDeviceList 0x636c6b23u /* 'clk#' */
#endif
#ifndef kAudioPlugInPropertyTranslateUIDToBox
#define kAudioPlugInPropertyTranslateUIDToBox 0x75696462u /* 'uidb' */
#endif
#ifndef kAudioPlugInPropertyTranslateUIDToClockDevice
#define kAudioPlugInPropertyTranslateUIDToClockDevice 0x75696463u /* 'uidc' */
#endif

#ifndef kAudioDevicePropertyBufferFrameSize
#define kAudioDevicePropertyBufferFrameSize 0x6673697au /* 'fsiz' */
#endif
#ifndef kAudioDevicePropertyBufferFrameSizeRange
#define kAudioDevicePropertyBufferFrameSizeRange 0x66737a23u /* 'fsz#' */
#endif

#define kVolMinDb (-60.0f)
#define kVolMaxDb (0.0f)

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef gHost = NULL;
static io_connect_t gConn = IO_OBJECT_NULL;
static volatile PeridotAudioControl *gCtrl = NULL;
static volatile PeridotAudioDiag *gDiag = NULL;
static int16_t *gRing = NULL;
/* PERIDOT_F495_HAL_MIC_CAPTURE: shared mono S16LE capture ring state */
static int16_t *gInRing = NULL;
static uint64_t gInReadCursor = 0ULL;
static uint32_t gInPrimed = 0u;
static _Atomic uint32_t gInCycles = 0u;
static _Atomic uint32_t gInNzCycles = 0u;
static _Atomic uint32_t gInPeak = 0u;
static _Atomic uint32_t gInLogCnt = 0u;

static _Atomic uint32_t gRefCount = 1u;
static uint32_t gIOClients = 0u;
static uint32_t gMicIOClients = 0u;
static uint32_t gRcvIOClients = 0u;
static Float32  gRcvVolScalar = 0.85f;
static UInt32   gRcvMuteValue = 0u;
static UInt32   gRcvOutStreamActive = 1u;
static UInt32   gRcvBufferFrames = PERIDOT_AUDIO_PERIOD_FRAMES;
static uint64_t gRcvStartHost = 0ULL;
static uint64_t gRcvSeed = 1ULL;
static Float32  gVolumeScalar = 0.75f;
static UInt32   gMuteValue = 0u;
static UInt32   gOutStreamActive = 1u;
static UInt32   gInStreamActive  = 1u;
static UInt32   gMicInStreamActive = 1u;
static UInt32   gMicBufferFrames = PERIDOT_AUDIO_PERIOD_FRAMES;
static UInt32   gMicDataSource = kPeridotMicDataSourceImic;
static UInt32   gMicCurDataSources[kPeridotMaxCurDataSources] = { kPeridotMicDataSourceImic };
static UInt32   gMicCurDataSourceCount = 1u;
static Float32  gMicVolumeDb = 0.0f;
static UInt32   gMicMuteValue = 0u;
static Float64  gMicSampleRate = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
static uint64_t gMicFracQ16 = 0ULL;
static _Atomic uint32_t gMicHas0LogCnt = 0u;
static _Atomic uint32_t gMicPropLogCnt = 0u;
static _Atomic uint32_t gMicCtrlLogCnt = 0u;
static uint64_t gMicStartHost = 0ULL;
static uint64_t gMicSeed = 1ULL;
#define kPeridotInChannels 4u
#define kPeridotZtsPeriodFrames 32768u
static UInt32   gBufferFrames = 512u;
static uint64_t gFallbackStartHost = 0ULL;
static uint64_t gFallbackSeed = 1ULL;
static _Atomic uint32_t gZtsLogCnt = 0u;
static _Atomic uint32_t gWillDoLogCnt = 0u;
static _Atomic uint32_t gDoIoLogCnt = 0u;
static _Atomic uint32_t gNzLogCnt = 0u;
static _Atomic uint32_t gMuteLogCnt = 0u;
static _Atomic uint32_t gXrayStarted = 0u;
static _Atomic uint32_t gSessCycles = 0u;
static _Atomic uint32_t gSessNzCycles = 0u;
static _Atomic uint32_t gSessPeak = 0u;
/* PERIDOT_F514_AUDIO_XRAY: Lightweight WriteMix continuity & envelope blackbox (zero locks, zero allocs) */
static uint64_t gWavePrevEnd = 0ULL;
static uint32_t gWaveHasPrev = 0u;
static int16_t  gWaveLastL = 0;
static int16_t  gWaveLastR = 0;
static uint32_t gWaveWinCnt = 0u;
static uint32_t gWaveWinNz = 0u;
static uint32_t gWaveWinZRun = 0u;
static uint32_t gWaveWinMaxZRun = 0u;
static uint32_t gWaveWinGap = 0u;
static uint32_t gWaveWinGapF = 0u;
static uint32_t gWaveWinOvlp = 0u;
static uint32_t gWaveWinPk = 0u;
static uint32_t gWavePairPk = 0u;
static uint32_t gWaveLogs = 0u;
static char gWaveBar[33];
static _Atomic uint32_t gFirstIoLogged = 0u;

static void halLog(const char *fmt, ...) {
    if (gConn == IO_OBJECT_NULL) return;
    char msg[192];
    uint64_t t = mach_absolute_time();
    uint64_t sec = t / 19200000ULL;
    uint64_t ms = (t % 19200000ULL) / 19200ULL;
    int off = snprintf(msg, sizeof(msg), "[%llu.%03llu p=%d] ", (unsigned long long)sec, (unsigned long long)ms, (int)getpid());
    if (off < 0 || off >= (int)sizeof(msg)) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg + off, sizeof(msg) - (size_t)off, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t tot = (size_t)off + (size_t)n;
    if (tot >= sizeof(msg)) tot = sizeof(msg) - 1u;
    msg[tot] = '\0';
    IOConnectCallStructMethod(gConn, PeridotAudioSelLog, msg, tot + 1u, NULL, NULL);
}

typedef OSStatus (*fn_AOGetPropSize_t)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *);
typedef OSStatus (*fn_AOGetPropData_t)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *, void *);

static void fourccToStr(uint32_t v, char out[5]) {
    out[0] = (char)((v >> 24) & 0xffu);
    out[1] = (char)((v >> 16) & 0xffu);
    out[2] = (char)((v >> 8) & 0xffu);
    out[3] = (char)(v & 0xffu);
    for (int i = 0; i < 4; ++i) {
        if ((unsigned char)out[i] < 0x20u || (unsigned char)out[i] > 0x7eu) out[i] = '?';
    }
    out[4] = '\0';
}

static void dumpAudioSystemOnce(const char *tag) {
    fn_AOGetPropSize_t pGetSize = (fn_AOGetPropSize_t)dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyDataSize");
    fn_AOGetPropData_t pGetData = (fn_AOGetPropData_t)dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyData");
    if (!pGetSize || !pGetData) {
        halLog("XRAY(%s): no AudioObjectGetPropertyData sym", tag);
        return;
    }
    AudioObjectPropertyAddress aDefOut = { 0x644f7574u /* 'dOut' */, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioObjectPropertyAddress aSysOut = { 0x734f7574u /* 'sOut' */, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioObjectPropertyAddress aDefIn  = { 0x64496e20u /* 'dIn ' */, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioObjectPropertyAddress aDevs   = { 0x64657623u /* 'dev#' */, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioObjectID defOut = 0u, sysOut = 0u, defIn = 0u;
    UInt32 sz = sizeof(AudioObjectID);
    OSStatus s1 = pGetData(1u, &aDefOut, 0u, NULL, &sz, &defOut);
    sz = sizeof(AudioObjectID);
    OSStatus s2 = pGetData(1u, &aSysOut, 0u, NULL, &sz, &sysOut);
    sz = sizeof(AudioObjectID);
    OSStatus sIn = pGetData(1u, &aDefIn, 0u, NULL, &sz, &defIn);
    UInt32 devSz = 0u;
    OSStatus s3 = pGetSize(1u, &aDevs, 0u, NULL, &devSz);
    UInt32 nDevs = (s3 == 0 && devSz <= 64u * sizeof(AudioObjectID)) ? (devSz / sizeof(AudioObjectID)) : 0u;
    {
        typedef uint32_t (*fn_nrc_t)(const char *, int *);
        typedef uint32_t (*fn_ngs_t)(int, uint64_t *);
        typedef uint32_t (*fn_ncn_t)(int);
        fn_nrc_t pReg = (fn_nrc_t)dlsym(RTLD_DEFAULT, "notify_register_check");
        fn_ngs_t pGet = (fn_ngs_t)dlsym(RTLD_DEFAULT, "notify_get_state");
        fn_ncn_t pCan = (fn_ncn_t)dlsym(RTLD_DEFAULT, "notify_cancel");
        uint64_t ringerSt = 999ULL, silentSt = 999ULL, lockSt = 999ULL;
        if (pReg && pGet && pCan) {
            int tok = -1;
            if (pReg("com.apple.springboard.ringerstate", &tok) == 0 && tok >= 0) { pGet(tok, &ringerSt); pCan(tok); }
            tok = -1;
            if (pReg("com.apple.mediaexperience.silentmode", &tok) == 0 && tok >= 0) { pGet(tok, &silentSt); pCan(tok); }
            tok = -1;
            if (pReg("com.apple.springboard.lockstate", &tok) == 0 && tok >= 0) { pGet(tok, &lockSt); pCan(tok); }
        }
        halLog("XRAY(%s): dOut=%u(s=%d) sOut=%u(s=%d) dIn=%u(s=%d) devs=%u(s=%d) ringer=%llu silent=%llu lock=%llu",
               tag, (unsigned)defOut, (int)s1, (unsigned)sysOut, (int)s2, (unsigned)defIn, (int)sIn, (unsigned)nDevs, (int)s3,
               (unsigned long long)ringerSt, (unsigned long long)silentSt, (unsigned long long)lockSt);
    }
    if (nDevs == 0u) return;
    AudioObjectID devs[64];
    sz = nDevs * sizeof(AudioObjectID);
    if (pGetData(1u, &aDevs, 0u, NULL, &sz, devs) != 0) return;
    nDevs = sz / sizeof(AudioObjectID);
    for (UInt32 i = 0; i < nDevs && i < 24u; ++i) {
        AudioObjectID d = devs[i];
        CFStringRef uid = NULL, name = NULL;
        UInt32 tr = 0u, run = 0u, alive = 0u, oSz = 0u, iSz = 0u;
        AudioObjectPropertyAddress aUid  = { kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, 0u };
        AudioObjectPropertyAddress aNam  = { kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, 0u };
        AudioObjectPropertyAddress aTr   = { kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, 0u };
        AudioObjectPropertyAddress aRun  = { kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal, 0u };
        AudioObjectPropertyAddress aAlv  = { kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, 0u };
        AudioObjectPropertyAddress aOStm = { kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, 0u };
        AudioObjectPropertyAddress aIStm = { kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, 0u };
        sz = sizeof(uid); (void)pGetData(d, &aUid, 0u, NULL, &sz, &uid);
        sz = sizeof(name); (void)pGetData(d, &aNam, 0u, NULL, &sz, &name);
        sz = sizeof(tr); (void)pGetData(d, &aTr, 0u, NULL, &sz, &tr);
        sz = sizeof(run); (void)pGetData(d, &aRun, 0u, NULL, &sz, &run);
        sz = sizeof(alive); (void)pGetData(d, &aAlv, 0u, NULL, &sz, &alive);
        (void)pGetSize(d, &aOStm, 0u, NULL, &oSz);
        (void)pGetSize(d, &aIStm, 0u, NULL, &iSz);
        char uidBuf[64] = "-", namBuf[48] = "-", trStr[5];
        if (uid) { CFStringGetCString(uid, uidBuf, sizeof(uidBuf), kCFStringEncodingUTF8); CFRelease(uid); }
        if (name) { CFStringGetCString(name, namBuf, sizeof(namBuf), kCFStringEncodingUTF8); CFRelease(name); }
        fourccToStr(tr, trStr);
        halLog("  DEV[%u] id=%u tr='%s' alv=%u run=%u o=%u i=%u uid=%s name=%s",
               (unsigned)i, (unsigned)d, trStr, (unsigned)alive, (unsigned)run,
               (unsigned)(oSz / 4u), (unsigned)(iSz / 4u), uidBuf, namBuf);
    }
}

static void *xrayThreadEntry(void *arg) {
    (void)arg;
    sleep(10);
    dumpAudioSystemOnce("t+10s");
    sleep(35);
    dumpAudioSystemOnce("t+45s");
    return NULL;
}

static const AudioStreamBasicDescription gOutStreamFormat = {
    .mSampleRate       = (Float64)PERIDOT_AUDIO_SAMPLE_RATE,
    .mFormatID         = kAudioFormatLinearPCM,
    .mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
    .mBytesPerPacket   = PERIDOT_AUDIO_CHANNELS * sizeof(Float32),
    .mFramesPerPacket  = 1u,
    .mBytesPerFrame    = PERIDOT_AUDIO_CHANNELS * sizeof(Float32),
    .mChannelsPerFrame = PERIDOT_AUDIO_CHANNELS,
    .mBitsPerChannel   = 32u,
    .mReserved         = 0u,
};

static const AudioStreamBasicDescription gInStreamFormat = {
    .mSampleRate       = (Float64)PERIDOT_AUDIO_SAMPLE_RATE,
    .mFormatID         = kAudioFormatLinearPCM,
    .mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
    .mBytesPerPacket   = kPeridotInChannels * sizeof(Float32),
    .mFramesPerPacket  = 1u,
    .mBytesPerFrame    = kPeridotInChannels * sizeof(Float32),
    .mChannelsPerFrame = kPeridotInChannels,
    .mBitsPerChannel   = 32u,
    .mReserved         = 0u,
};

static AudioStreamBasicDescription makeMicStreamFormat(Float64 sr) {
    AudioStreamBasicDescription f = {
        .mSampleRate       = sr,
        .mFormatID         = kAudioFormatLinearPCM,
        .mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
        .mBytesPerPacket   = kPeridotMicChannels * sizeof(Float32),
        .mFramesPerPacket  = 1u,
        .mBytesPerFrame    = kPeridotMicChannels * sizeof(Float32),
        .mChannelsPerFrame = kPeridotMicChannels,
        .mBitsPerChannel   = 32u,
        .mReserved         = 0u,
    };
    return f;
}

static inline uint32_t scopeTag(AudioObjectPropertyScope scope) {
    if (scope == kAudioObjectPropertyScopeInput)  return 1u;
    if (scope == kAudioObjectPropertyScopeOutput) return 2u;
    if (scope == kAudioObjectPropertyScopeGlobal) return 0u;
    return 3u;
}

static inline void traceEvent(uint32_t op, AudioObjectPropertyScope scope, AudioObjectID obj, uint32_t sel, uint32_t status) {
    volatile PeridotAudioDiag *d = gDiag;
    if (!d) return;
    /* Suppress repetitive successful 'tran'/'ltnc'/'saft'/'ring' polls so tail ring keeps real errors & IO events */
    if (op == PeridotTraceOpGetData && status == 0u &&
        (sel == 0x7472616eu || sel == 0x6c746e63u || sel == 0x73616674u || sel == 0x72696e67u)) {
        return;
    }
    if (op == PeridotTraceOpHasFalse && (sel == 0x74617073u /* 'taps' */ || sel == 0x61657245u /* 'aerE' */)) {
        return;
    }
    uint32_t idx = __atomic_fetch_add((uint32_t *)&d->trace_head, 1u, __ATOMIC_RELAXED);
    uint32_t slot = (idx < 48u) ? idx : (48u + ((idx - 48u) % (PERIDOT_AUDIO_TRACE_CAP - 48u)));
    volatile PeridotAudioTraceEntry *e = &d->trace[slot];
    e->op     = (op & 0xffu) | ((scopeTag(scope) & 0xffu) << 8);
    e->obj    = obj;
    e->sel    = sel;
    e->status = status;
    if (status != 0u && op != PeridotTraceOpInit && op != PeridotTraceOpAddClient &&
        op != PeridotTraceOpRemClient && op != PeridotTraceOpStartIO && op != PeridotTraceOpStopIO) {
        __atomic_fetch_add((uint32_t *)&d->trace_err_count, 1u, __ATOMIC_RELAXED);
    }
}

static inline Float32 scalarToDb(Float32 s) {
    if (s <= 0.0f) return kVolMinDb;
    if (s >= 1.0f) return kVolMaxDb;
    return kVolMinDb + s * (kVolMaxDb - kVolMinDb);
}

static inline Float32 dbToScalar(Float32 db) {
    if (db <= kVolMinDb) return 0.0f;
    if (db >= kVolMaxDb) return 1.0f;
    return (db - kVolMinDb) / (kVolMaxDb - kVolMinDb);
}

static inline Float32 micScalarToDb(Float32 s) {
    if (s <= 0.0f) return kMicVolMinDb;
    if (s >= 1.0f) return kMicVolMaxDb;
    return kMicVolMinDb + s * (kMicVolMaxDb - kMicVolMinDb);
}

static inline Float32 micDbToScalar(Float32 db) {
    if (db <= kMicVolMinDb) return 0.0f;
    if (db >= kMicVolMaxDb) return 1.0f;
    return (db - kMicVolMinDb) / (kMicVolMaxDb - kMicVolMinDb);
}

static inline CFStringRef micDataSourceName(UInt32 dsId) {
    if (dsId == kPeridotMicDataSourceSmic) return CFSTR("Back");
    if (dsId == kPeridotMicDataSourceFmic) return CFSTR("Front");
    if (dsId == kPeridotMicDataSourceLmic || dsId == 0x696d6932u) return CFSTR("Bottom 2");
    return CFSTR("Bottom");
}

static inline float scalarToGain(Float32 s) {
    if (s <= 0.0001f) return 0.0f;
    if (s >= 1.0f) return 1.0f;
    float db = scalarToDb(s);
    return powf(10.0f, db / 20.0f);
}

static uint64_t findHostClockConstAddr(void) {
    void *sym = dlsym(RTLD_DEFAULT, "AudioGetHostClockFrequency");
    if (!sym) return 0ULL;
    uintptr_t fn = (uintptr_t)ptrauth_strip(sym, ptrauth_key_function_pointer);
    const uint32_t *insns = (const uint32_t *)fn;
    uint64_t regs[32];
    uint8_t valid[32];
    memset(regs, 0, sizeof(regs));
    memset(valid, 0, sizeof(valid));

    for (uint32_t i = 0; i < 24u; ++i) {
        uint32_t w = insns[i];
        uint64_t pc = (uint64_t)(uintptr_t)&insns[i];
        if ((w & 0x9f000000u) == 0x90000000u) {
            uint32_t rd = w & 0x1fu;
            int64_t immhi = (int64_t)((w >> 5) & 0x7ffffu);
            if (immhi & (1LL << 18)) immhi |= ~((1LL << 19) - 1);
            int64_t immlo = (int64_t)((w >> 29) & 0x3u);
            int64_t imm = ((immhi << 2) | immlo) << 12;
            regs[rd] = (pc & ~0xfffULL) + (uint64_t)imm;
            valid[rd] = 1u;
            continue;
        }
        if ((w & 0xffc00000u) == 0x91000000u) {
            uint32_t rd = w & 0x1fu;
            uint32_t rn = (w >> 5) & 0x1fu;
            uint32_t imm12 = (w >> 10) & 0xfffu;
            if (valid[rn]) {
                regs[rd] = regs[rn] + imm12;
                valid[rd] = 1u;
            }
            continue;
        }
        if ((w & 0xffc00000u) == 0xfd400000u) {
            uint32_t rn = (w >> 5) & 0x1fu;
            uint32_t imm12 = (w >> 10) & 0xfffu;
            if (valid[rn]) {
                uint64_t addr = regs[rn] + ((uint64_t)imm12 * 8ULL);
                if ((addr & 7ULL) == 0ULL) {
                    double v = *(const double *)(uintptr_t)addr;
                    if (v > 18000000.0 && v < 25000000.0) {
                        return addr;
                    }
                }
            }
        }
        if ((w & 0xff000000u) == 0x5c000000u) {
            int64_t imm19 = (int64_t)((w >> 5) & 0x7ffffu);
            if (imm19 & (1LL << 18)) imm19 |= ~((1LL << 19) - 1);
            uint64_t addr = pc + (uint64_t)(imm19 << 2);
            if ((addr & 7ULL) == 0ULL) {
                double v = *(const double *)(uintptr_t)addr;
                if (v > 18000000.0 && v < 25000000.0) {
                    return addr;
                }
            }
        }
        if (w == 0xd65f03c0u || w == 0xd65f0fffu) break;
    }
    return 0ULL;
}

/* PERIDOT_F513_AUDIO_CLOCK9_PAIR: Patch both forward (24 MHz -> 19.2 MHz) and reciprocal (1/24 MHz -> 1/19.2 MHz) host clock constants across all 9 audio frameworks */
static uint32_t gClockPatchedMask = 0u;
static uint32_t gClockPatchLoggedInit = 0u;

static uint64_t halPageSize(void) {
    static uint64_t cached = 0u;
    if (cached == 0u) {
        long sz = getpagesize();
        if (sz >= 4096 && (sz & (sz - 1)) == 0) {
            cached = (uint64_t)sz;
        } else {
            cached = 16384u;
        }
    }
    return cached;
}

static int patchSingleHostClockAddr(uint64_t addr, double target, int isInv) {
    if (!addr || (addr & 7ULL) != 0ULL) return 0;
    if (target <= 0.0) return 0;
    const double want = isInv ? (1.0 / target) : target;
    const double tol = isInv ? 1e-11 : 100.0;
    double cur = *(const double *)(uintptr_t)addr;
    if (fabs(cur - want) < tol) return 1;
    if (isInv) {
        if (cur < 4.1665e-8 || cur > 4.1668e-8) return 0;
    } else {
        if (cur < 23999000.0 || cur > 24001000.0) return 0;
    }
    if (gConn != IO_OBJECT_NULL) {
        uint64_t inScalar = addr;
        kern_return_t kr = IOConnectCallScalarMethod(gConn, PeridotAudioSelSetHostClock, &inScalar, 1u, NULL, NULL);
        if (kr == KERN_SUCCESS) return 2;
    }
    const uint64_t pgSz = halPageSize();
    mach_vm_address_t page = (mach_vm_address_t)(addr & ~(pgSz - 1ULL));
    mach_vm_address_t regionAddr = page;
    mach_vm_size_t regionSize = 0;
    vm_region_basic_info_data_64_t info;
    memset(&info, 0, sizeof(info));
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &regionAddr, &regionSize, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &count, &object) != KERN_SUCCESS) {
        return 0;
    }
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    if (regionAddr > page || regionSize < (mach_vm_size_t)pgSz ||
        (page - regionAddr) > (regionSize - (mach_vm_size_t)pgSz)) {
        return 0;
    }
    const vm_prot_t origProt = info.protection;
    if (origProt & VM_PROT_EXECUTE) return 0;
    if (mach_vm_protect(mach_task_self(), page, (mach_vm_size_t)pgSz, FALSE,
                        origProt | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
        *(double *)(uintptr_t)addr = want;
        mach_vm_protect(mach_task_self(), page, (mach_vm_size_t)pgSz, FALSE, origProt);
        return 2;
    }
    return 0;
}

static void patchAudioFrameworkClocks(double target) {
    static const char *const kClockFrameworks[9] = {
        "CoreAudio",
        "AudioToolboxCore",
        "AudioToolbox",
        "AVFAudio",
        "libAudioDSP.dylib",
        "AudioDSPGraph",
        "libEmbeddedSystemAUs.dylib",
        "VoiceProcessor",
        "libAudioDSPCore.dylib",
    };
    if (gClockPatchedMask == 0x1FFu || target <= 0.0) return;

    const double invTarget = 1.0 / target;
    uint32_t newlyFwd = 0u;
    uint32_t newlyInv = 0u;
    const uint32_t imgCount = _dyld_image_count();
    for (uint32_t i = 0u; i < imgCount; ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        const char *slash = strrchr(name, '/');
        const char *base = slash ? (slash + 1) : name;

        int bit = -1;
        for (int b = 0; b < 9; ++b) {
            if (strcmp(base, kClockFrameworks[b]) == 0) {
                bit = b;
                break;
            }
        }
        if (bit < 0 || (gClockPatchedMask & (1u << (uint32_t)bit)) != 0u) continue;

        const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        const uint64_t slide = (uint64_t)_dyld_get_image_vmaddr_slide(i);

        uint64_t execLo[32];
        uint64_t execHi[32];
        uint32_t execCnt = 0u;

        /* Pass 1: collect all executable section page ranges */
        const uint8_t *cmdPtr = (const uint8_t *)(mh + 1);
        for (uint32_t c = 0u; c < mh->ncmds; ++c) {
            const struct load_command *lc = (const struct load_command *)cmdPtr;
            if (lc->cmdsize < sizeof(struct load_command)) break;
            if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
                const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
                const struct section_64 *sects = (const struct section_64 *)(seg + 1);
                for (uint32_t s = 0u; s < seg->nsects; ++s) {
                    const uint32_t fl = sects[s].flags;
                    if ((fl & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0u &&
                        sects[s].size > 0ULL && execCnt < 32u) {
                        uint64_t sStart = sects[s].addr + slide;
                        uint64_t sEnd = sStart + sects[s].size - 1ULL;
                        const uint64_t pgMask = ~(halPageSize() - 1ULL);
                        execLo[execCnt] = sStart & pgMask;
                        execHi[execCnt] = sEnd & pgMask;
                        execCnt++;
                    }
                }
            }
            cmdPtr += lc->cmdsize;
        }

        /* Pass 2: scan __TEXT,__const for 8-byte aligned 24M and 1/24M doubles off executable pages */
        int hitOk = 0;
        cmdPtr = (const uint8_t *)(mh + 1);
        for (uint32_t c = 0u; c < mh->ncmds; ++c) {
            const struct load_command *lc = (const struct load_command *)cmdPtr;
            if (lc->cmdsize < sizeof(struct load_command)) break;
            if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
                const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
                const struct section_64 *sects = (const struct section_64 *)(seg + 1);
                for (uint32_t s = 0u; s < seg->nsects; ++s) {
                    if (strncmp(sects[s].segname, "__TEXT", 16) == 0 &&
                        strncmp(sects[s].sectname, "__const", 16) == 0 &&
                        sects[s].size >= 8ULL) {
                        uint64_t secStart = sects[s].addr + slide;
                        uint64_t secEnd = secStart + sects[s].size;
                        uint64_t cur = (secStart + 7ULL) & ~7ULL;
                        while (cur + 8ULL <= secEnd) {
                            double v = *(const double *)(uintptr_t)cur;
                            int isFwdMatch = (v > 23999000.0 && v < 24001000.0);
                            int isInvMatch = (v > 4.1665e-8 && v < 4.1668e-8);
                            if (fabs(v - target) < 100.0 || fabs(v - invTarget) < 1e-11) {
                                hitOk = 1;
                            } else if (isFwdMatch || isInvMatch) {
                                uint64_t pg = cur & ~(halPageSize() - 1ULL);
                                int inExec = 0;
                                for (uint32_t e = 0u; e < execCnt; ++e) {
                                    if (pg >= execLo[e] && pg <= execHi[e]) {
                                        inExec = 1;
                                        break;
                                    }
                                }
                                if (!inExec) {
                                    int r = patchSingleHostClockAddr(cur, target, isInvMatch);
                                    if (r == 2) {
                                        hitOk = 1;
                                        if (isInvMatch) newlyInv++; else newlyFwd++;
                                    } else if (r == 1) {
                                        hitOk = 1;
                                    }
                                }
                            }
                            cur += 8ULL;
                        }
                    }
                }
            }
            cmdPtr += lc->cmdsize;
        }
        if (hitOk) {
            gClockPatchedMask |= (1u << (uint32_t)bit);
        }
    }

    if (newlyFwd > 0u || newlyInv > 0u || gClockPatchLoggedInit == 0u) {
        gClockPatchLoggedInit = 1u;
        halLog("CLK_PATCH mask=0x%03x fwd=%u inv=%u", (unsigned)gClockPatchedMask, (unsigned)newlyFwd, (unsigned)newlyInv);
    }
}

static void patchHostClockFrequency(void) {
    double target = gCtrl ? (double)gCtrl->host_clock_hz : 19200000.0;
    void *sym = dlsym(RTLD_DEFAULT, "AudioGetHostClockFrequency");
    uintptr_t fn = sym ? (uintptr_t)ptrauth_strip(sym, ptrauth_key_function_pointer) : 0u;
    uint64_t addr = findHostClockConstAddr();
    if (!addr) {
        if (gDiag) gDiag->host_clock_status = 10u;
    } else {
        const uint64_t pgSz = halPageSize();
        const uint64_t pgMask = ~(pgSz - 1ULL);
        double cur = *(const double *)(uintptr_t)addr;
        if (fabs(cur - target) < 100.0) {
            if (gDiag) gDiag->host_clock_status = 3u;
        } else if (fn && ((addr & pgMask) == ((uint64_t)fn & pgMask))) {
            if (gDiag) gDiag->host_clock_status = 12u;
        } else if (gConn != IO_OBJECT_NULL) {
            uint64_t inScalar = addr;
            kern_return_t kr = IOConnectCallScalarMethod(gConn, PeridotAudioSelSetHostClock, &inScalar, 1u, NULL, NULL);
            if (kr == KERN_SUCCESS) {
                if (gDiag) gDiag->host_clock_status = 1u;
            } else {
                vm_address_t page = (vm_address_t)(addr & pgMask);
                if (vm_protect(mach_task_self(), page, (vm_size_t)pgSz, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
                    *(double *)(uintptr_t)addr = target;
                    vm_protect(mach_task_self(), page, (vm_size_t)pgSz, FALSE, VM_PROT_READ);
                    if (gDiag) gDiag->host_clock_status = 2u;
                } else {
                    if (gDiag) gDiag->host_clock_status = 11u;
                }
            }
        } else {
            vm_address_t page = (vm_address_t)(addr & pgMask);
            if (vm_protect(mach_task_self(), page, (vm_size_t)pgSz, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
                *(double *)(uintptr_t)addr = target;
                vm_protect(mach_task_self(), page, (vm_size_t)pgSz, FALSE, VM_PROT_READ);
                if (gDiag) gDiag->host_clock_status = 2u;
            } else {
                if (gDiag) gDiag->host_clock_status = 11u;
            }
        }
    }
    patchAudioFrameworkClocks(target);
}

static void connectKernelService(void) {
    if (gConn != IO_OBJECT_NULL) return;
    CFMutableDictionaryRef match = IOServiceMatching(PERIDOT_AUDIO_CLASS);
    if (!match) return;
    io_service_t svc = IOServiceGetMatchingService(0, match);
    if (svc == IO_OBJECT_NULL) return;

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) return;

    mach_vm_address_t ctrlAddr = 0, ringAddr = 0;
    mach_vm_size_t ctrlSize = 0, ringSize = 0;
    kr = IOConnectMapMemory64(conn, PeridotAudioMemControl, mach_task_self(), &ctrlAddr, &ctrlSize, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || ctrlSize < 4096u) {
        IOServiceClose(conn);
        return;
    }
    kr = IOConnectMapMemory64(conn, PeridotAudioMemOutRing, mach_task_self(), &ringAddr, &ringSize, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || ringSize < PERIDOT_AUDIO_RING_BYTES) {
        IOConnectUnmapMemory64(conn, PeridotAudioMemControl, mach_task_self(), ctrlAddr);
        IOServiceClose(conn);
        return;
    }

    gConn = conn;
    gCtrl = (volatile PeridotAudioControl *)(uintptr_t)ctrlAddr;
    gDiag = (volatile PeridotAudioDiag *)(uintptr_t)(ctrlAddr + PERIDOT_AUDIO_DIAG_OFFSET);
    gRing = (int16_t *)(uintptr_t)ringAddr;
    mach_vm_address_t inRingAddr = 0;
    mach_vm_size_t inRingSize = 0;
    if (IOConnectMapMemory64(conn, PeridotAudioMemInRing, mach_task_self(), &inRingAddr, &inRingSize, kIOMapAnywhere) == KERN_SUCCESS &&
        inRingSize >= PERIDOT_AUDIO_IN_RING_BYTES) {
        gInRing = (int16_t *)(uintptr_t)inRingAddr;
    } else {
        gInRing = NULL;
    }
    if (gDiag) {
        gDiag->hal_init_count += 1u;
    }
}

static AudioServerPlugInDriverInterface gDriverInterface;
static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;

static HRESULT STDMETHODCALLTYPE pdQueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    (void)inDriver;
    if (!outInterface) return kAudioHardwareIllegalOperationError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (!req) return kAudioHardwareIllegalOperationError;
    Boolean match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (match) {
        atomic_fetch_add(&gRefCount, 1u);
        *outInterface = &gDriverInterfacePtr;
        return S_OK;
    }
    *outInterface = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE pdAddRef(void *inDriver) {
    (void)inDriver;
    return (ULONG)(atomic_fetch_add(&gRefCount, 1u) + 1u);
}

static ULONG STDMETHODCALLTYPE pdRelease(void *inDriver) {
    (void)inDriver;
    uint32_t prev = atomic_fetch_sub(&gRefCount, 1u);
    return (ULONG)(prev > 0u ? prev - 1u : 0u);
}

/* Lock the plugin's Mach-O segments into RAM to avoid IO-thread page faults (proven 24A446 requirement). */
static __attribute__((unused)) void mlockPluginImage(void) {
    Dl_info info;
    if (!dladdr((const void *)&mlockPluginImage, &info) || !info.dli_fbase) return;
    const struct mach_header_64 *mh = (const struct mach_header_64 *)info.dli_fbase;
    if (mh->magic != MH_MAGIC_64) return;
    const uint8_t *lc_ptr = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; ++i) {
        const struct load_command *lc = (const struct load_command *)lc_ptr;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (seg->vmsize > 0 && seg->vmsize <= (4u << 20) &&
                (strncmp(seg->segname, "__TEXT", 16) == 0 ||
                 strncmp(seg->segname, "__DATA", 16) == 0 ||
                 strncmp(seg->segname, "__DATA_CONST", 16) == 0)) {
                (void)mlock((const uint8_t *)info.dli_fbase + seg->vmaddr, (size_t)seg->vmsize);
            }
        }
        lc_ptr += lc->cmdsize;
    }
}

static OSStatus STDMETHODCALLTYPE pdInitialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    pthread_mutex_lock(&gLock);
    gHost = inHost;
    /* f262: mlockPluginImage disabled to match healthy f258 20-thread audiomxd */
    connectKernelService();
    patchHostClockFrequency();
    if (gCtrl && gCtrl->vol_0_100 <= 100u) {
        gVolumeScalar = (Float32)gCtrl->vol_0_100 / 100.0f;
        gMuteValue = gCtrl->mute ? 1u : 0u;
    }
    traceEvent(PeridotTraceOpInit, kAudioObjectPropertyScopeGlobal, kObjPlugIn, 0x696e6974u /* 'init' */,
               gDiag ? gDiag->host_clock_status : 0u);
    CFPreferencesSetAppValue(CFSTR("DisableAudioProcessing"), NULL, CFSTR("com.apple.audio.virtualaudio"));
    CFPreferencesSetAppValue(CFSTR("DisableOutputProcessing"), NULL, CFSTR("com.apple.audio.virtualaudio"));
    CFPreferencesAppSynchronize(CFSTR("com.apple.audio.virtualaudio"));
    Boolean vaKeyOk = false;
    Boolean vaDspOff = CFPreferencesGetAppBooleanValue(CFSTR("DisableOutputProcessing"), CFSTR("com.apple.audio.virtualaudio"), &vaKeyOk);
    halLog("INIT hclk=%u hz=%llu vaDspOff=%d(ok=%d)", gDiag ? gDiag->host_clock_status : 0u,
           (unsigned long long)(gCtrl ? gCtrl->host_clock_hz : 0ULL), (int)vaDspOff, (int)vaKeyOk);
    if (atomic_exchange(&gXrayStarted, 1u) == 0u) {
        pthread_t th;
        if (pthread_create(&th, NULL, xrayThreadEntry, NULL) == 0) {
            pthread_detach(th);
        }
    }
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdCreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDesc,
                                                 const AudioServerPlugInClientInfo *inClient, AudioObjectID *outDev) {
    (void)inDriver; (void)inDesc; (void)inClient; (void)outDev;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE pdDestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev) {
    (void)inDriver; (void)inDev;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE pdAddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                    const AudioServerPlugInClientInfo *inClient) {
    (void)inDriver;
    if (inDev != kObjDevice && inDev != kObjMicDevice && inDev != kObjReceiverDevice) return kAudioHardwareBadObjectError;
    if (gDiag) __atomic_fetch_add((uint32_t *)&gDiag->hal_add_client, 1u, __ATOMIC_RELAXED);
    traceEvent(PeridotTraceOpAddClient, kAudioObjectPropertyScopeGlobal, inDev, 0x61646463u /* 'addc' */,
               inClient ? (uint32_t)inClient->mProcessID : 0u);
    {
        char bid[64] = "-";
        if (inClient && inClient->mBundleID) {
            CFStringGetCString(inClient->mBundleID, bid, sizeof(bid), kCFStringEncodingUTF8);
        }
        halLog("ADD_CLI dev=%u cid=%u pid=%d bid=%s", (unsigned)inDev,
               inClient ? (unsigned)inClient->mClientID : 0u,
               inClient ? (int)inClient->mProcessID : -1, bid);
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdRemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                       const AudioServerPlugInClientInfo *inClient) {
    (void)inDriver;
    if (inDev != kObjDevice && inDev != kObjMicDevice && inDev != kObjReceiverDevice) return kAudioHardwareBadObjectError;
    if (gDiag) __atomic_fetch_add((uint32_t *)&gDiag->hal_rem_client, 1u, __ATOMIC_RELAXED);
    traceEvent(PeridotTraceOpRemClient, kAudioObjectPropertyScopeGlobal, inDev, 0x72656d63u /* 'remc' */,
               inClient ? (uint32_t)inClient->mProcessID : 0u);
    halLog("REM_CLI dev=%u cid=%u pid=%d", (unsigned)inDev,
           inClient ? (unsigned)inClient->mClientID : 0u,
           inClient ? (int)inClient->mProcessID : -1);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdPerformConfigChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                        UInt64 inAction, void *inInfo) {
    (void)inDriver; (void)inAction; (void)inInfo;
    return (inDev == kObjDevice || inDev == kObjMicDevice || inDev == kObjReceiverDevice) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static OSStatus STDMETHODCALLTYPE pdAbortConfigChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                      UInt64 inAction, void *inInfo) {
    (void)inDriver; (void)inAction; (void)inInfo;
    return (inDev == kObjDevice || inDev == kObjMicDevice || inDev == kObjReceiverDevice) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static Boolean hasPlugInProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioObjectPropertyCustomPropertyInfoList:
    case kAudioPlugInPropertyDeviceList:
    case kAudioPlugInPropertyBoxList:
    case kAudioPlugInPropertyClockDeviceList:
    case kAudioPlugInPropertyTranslateUIDToDevice:
    case kAudioPlugInPropertyTranslateUIDToBox:
    case kAudioPlugInPropertyTranslateUIDToClockDevice:
    case kAudioPlugInPropertyResourceBundle:
        return true;
    default:
        return false;
    }
}

static Boolean hasDeviceProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioObjectPropertyControlList:
    case kAudioObjectPropertyCustomPropertyInfoList:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyRelatedDevices:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyStreams:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioDevicePropertyIsHidden:
    case kPropDeviceStreamConfig:
        return true;
    case kAudioDevicePropertyDataSource:
    case kAudioDevicePropertyDataSources:
    case kAudioDevicePropertyDataSourceNameForIDCFString:
    case kAudioDevicePropertyPreferredChannelsForStereo:
        return a->mScope != kAudioObjectPropertyScopeInput;
    case kAudioDevicePropertyPreferredChannelLayout:
    case kAudioDevicePropertyZeroTimeStampPeriod:
    case kAudioDevicePropertyClockAlgorithm:
    case kAudioDevicePropertyClockIsStable:
    case kAudioDevicePropertyBufferFrameSize:
    case kAudioDevicePropertyBufferFrameSizeRange:
    case kPropCalcBufferFrames:
    case kPropVirtualAudioAccs:
    case kPropVirtualAudioAuto:
        return true;
    default:
        return false;
    }
}

static Boolean hasMicDeviceProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioObjectPropertyControlList:
    case kAudioObjectPropertyCustomPropertyInfoList:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyRelatedDevices:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyStreams:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioDevicePropertyIsHidden:
    case kPropDeviceStreamConfig:
    case kAudioDevicePropertyZeroTimeStampPeriod:
    case kAudioDevicePropertyClockAlgorithm:
    case kAudioDevicePropertyClockIsStable:
    case kAudioDevicePropertyBufferFrameSize:
    case kAudioDevicePropertyBufferFrameSizeRange:
    case kPropCalcBufferFrames:
    case kPropVirtualAudioAccs:
    case kPropVirtualAudioAuto:
        return true;
    case kAudioDevicePropertyDataSource:
    case kAudioDevicePropertyDataSources:
    case kAudioDevicePropertyDataSourceNameForIDCFString:
    case kAudioDevicePropertyPreferredChannelLayout:
        return a->mScope != kAudioObjectPropertyScopeOutput;
    case kAudioDevicePropertyPreferredChannelsForStereo:
        return false;
    default:
        return false;
    }
}

static Boolean hasStreamProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyCustomPropertyInfoList:
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioStreamPropertyIsActive:
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        return true;
    default:
        return false;
    }
}

static Boolean hasVolumeProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyCustomPropertyInfoList:
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioControlPropertyScope:
    case kAudioControlPropertyElement:
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue:
    case kAudioLevelControlPropertyDecibelRange:
    case kAudioLevelControlPropertyConvertScalarToDecibels:
    case kAudioLevelControlPropertyConvertDecibelsToScalar:
        return true;
    default:
        return false;
    }
}

static Boolean hasMuteProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyCustomPropertyInfoList:
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioControlPropertyScope:
    case kAudioControlPropertyElement:
    case kAudioBooleanControlPropertyValue:
        return true;
    default:
        return false;
    }
}

static Boolean hasMicDataSourceProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyCustomPropertyInfoList:
    case kAudioControlPropertyScope:
    case kAudioControlPropertyElement:
    case kPeridotSelCurrentItem:
    case kPeridotSelAvailableItems:
    case kPeridotSelItemName:
    case kPeridotSelItemKind:
        return true;
    default:
        return false;
    }
}

static Boolean STDMETHODCALLTYPE pdHasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj,
                                               pid_t inPid, const AudioObjectPropertyAddress *inAddr) {
    (void)inDriver; (void)inPid;
    if (!inAddr) return false;
    Boolean ok = false;
    switch (inObj) {
    case kObjPlugIn:        ok = hasPlugInProperty(inAddr); break;
    case kObjDevice:
    case kObjReceiverDevice: ok = hasDeviceProperty(inAddr); break;
    case kObjMicDevice:     ok = hasMicDeviceProperty(inAddr); break;
    case kObjOutStream:
    case kObjInStream:
    case kObjMicInStream:
    case kObjReceiverOutStream: ok = hasStreamProperty(inAddr); break;
    case kObjOutVolume:
    case kObjMicVolume:
    case kObjReceiverVolume: ok = hasVolumeProperty(inAddr); break;
    case kObjOutMute:
    case kObjMicMute:
    case kObjReceiverMute:  ok = hasMuteProperty(inAddr); break;
    case kObjMicDataSource: ok = hasMicDataSourceProperty(inAddr); break;
    default:                ok = false; break;
    }
    if (!ok) {
        traceEvent(PeridotTraceOpHasFalse, inAddr->mScope, inObj, inAddr->mSelector, 1u);
        if ((inObj == kObjMicDevice || inObj == kObjMicInStream ||
             inObj == kObjMicDataSource || inObj == kObjMicVolume || inObj == kObjMicMute) &&
            inAddr->mSelector != 0x74617073u /* 'taps' */ &&
            inAddr->mSelector != 0x64727465u /* 'drte' */) {
            uint32_t hc = atomic_fetch_add(&gMicHas0LogCnt, 1u);
            if (hc < 20u) {
                char ss[5];
                fourccToStr(inAddr->mSelector, ss);
                halLog("MIC_HAS0 obj=%u sc=%u sel='%s'", (unsigned)inObj, (unsigned)scopeTag(inAddr->mScope), ss);
            }
        }
    }
    return ok;
}

static OSStatus STDMETHODCALLTYPE pdIsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj,
                                                       pid_t inPid, const AudioObjectPropertyAddress *inAddr,
                                                       Boolean *outSettable) {
    (void)inDriver; (void)inPid;
    if (!inAddr || !outSettable) return kAudioHardwareIllegalOperationError;
    *outSettable = false;
    if ((inObj == kObjDevice || inObj == kObjReceiverDevice) &&
        (inAddr->mSelector == kAudioDevicePropertyNominalSampleRate ||
         inAddr->mSelector == kAudioDevicePropertyBufferFrameSize)) {
        *outSettable = true;
    } else if (inObj == kObjMicDevice &&
               (inAddr->mSelector == kAudioDevicePropertyNominalSampleRate ||
                inAddr->mSelector == kAudioDevicePropertyBufferFrameSize ||
                (inAddr->mSelector == kAudioDevicePropertyDataSource &&
                 inAddr->mScope != kAudioObjectPropertyScopeOutput))) {
        *outSettable = true;
    } else if ((inObj == kObjOutStream || inObj == kObjInStream || inObj == kObjMicInStream || inObj == kObjReceiverOutStream) &&
               (inAddr->mSelector == kAudioStreamPropertyIsActive ||
                inAddr->mSelector == kAudioStreamPropertyVirtualFormat ||
                inAddr->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        *outSettable = true;
    } else if ((inObj == kObjOutVolume || inObj == kObjMicVolume || inObj == kObjReceiverVolume) &&
               (inAddr->mSelector == kAudioLevelControlPropertyScalarValue ||
                inAddr->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *outSettable = true;
    } else if ((inObj == kObjOutMute || inObj == kObjMicMute || inObj == kObjReceiverMute) &&
               inAddr->mSelector == kAudioBooleanControlPropertyValue) {
        *outSettable = true;
    } else if (inObj == kObjMicDataSource &&
               inAddr->mSelector == kPeridotSelCurrentItem) {
        *outSettable = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdGetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj,
                                                        pid_t inPid, const AudioObjectPropertyAddress *inAddr,
                                                        UInt32 inQualSize, const void *inQual, UInt32 *outSize) {
    (void)inDriver; (void)inPid; (void)inQualSize; (void)inQual;
    if (!inAddr || !outSize) return kAudioHardwareIllegalOperationError;
    if (inObj == kObjPlugIn) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyTranslateUIDToClockDevice:
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *outSize = 3u * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioPlugInPropertyBoxList:
        case kAudioPlugInPropertyClockDeviceList:
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObj == kObjDevice) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
        case kAudioDevicePropertyBufferFrameSize:
        case kPropCalcBufferFrames:
        case kPropVirtualAudioAccs:
        case kPropVirtualAudioAuto:
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput ||
                inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                *outSize = sizeof(AudioObjectID);
            } else {
                *outSize = 2u * sizeof(AudioObjectID);
            }
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                *outSize = 0u;
            } else {
                *outSize = 2u * sizeof(AudioObjectID);
            }
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                *outSize = sizeof(AudioObjectID);
            } else if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                *outSize = 3u * sizeof(AudioObjectID);
            } else {
                *outSize = 4u * sizeof(AudioObjectID);
            }
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyBufferFrameSizeRange:
            *outSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kPropDeviceStreamConfig:
            *outSize = (UInt32)sizeof(AudioBufferList);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDataSource:
        case kAudioDevicePropertyDataSources:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDataSourceNameForIDCFString:
            *outSize = sizeof(AudioValueTranslation);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = 2u * sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + PERIDOT_AUDIO_CHANNELS * sizeof(AudioChannelDescription));
            return kAudioHardwareNoError;
        }
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObj == kObjMicDevice) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
        case kAudioDevicePropertyBufferFrameSize:
        case kPropCalcBufferFrames:
        case kPropVirtualAudioAccs:
        case kPropVirtualAudioAuto:
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeOutput) ? 0u : (3u * sizeof(AudioObjectID));
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeOutput) ? 0u : sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeOutput) ? 0u : (4u * sizeof(AudioObjectID));
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            *outSize = 2u * sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyBufferFrameSizeRange:
            *outSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kPropDeviceStreamConfig:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeOutput)
                ? (UInt32)offsetof(AudioBufferList, mBuffers)
                : (UInt32)sizeof(AudioBufferList);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDataSource:
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                return kAudioHardwareUnknownPropertyError;
            }
            pthread_mutex_lock(&gLock);
            *outSize = gMicCurDataSourceCount * sizeof(UInt32);
            pthread_mutex_unlock(&gLock);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDataSources:
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = 4u * sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDataSourceNameForIDCFString:
            *outSize = sizeof(AudioValueTranslation);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout:
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + kPeridotMicChannels * sizeof(AudioChannelDescription));
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObj == kObjReceiverDevice) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
        case kAudioDevicePropertyBufferFrameSize:
        case kPropCalcBufferFrames:
        case kPropVirtualAudioAccs:
        case kPropVirtualAudioAuto:
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeInput) ? 0u : sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeInput) ? 0u : (2u * sizeof(AudioObjectID));
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeInput) ? 0u : (3u * sizeof(AudioObjectID));
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyBufferFrameSizeRange:
            *outSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kPropDeviceStreamConfig:
            *outSize = (inAddr->mScope == kAudioObjectPropertyScopeInput)
                ? (UInt32)offsetof(AudioBufferList, mBuffers)
                : (UInt32)sizeof(AudioBufferList);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDataSource:
        case kAudioDevicePropertyDataSources:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDataSourceNameForIDCFString:
            *outSize = sizeof(AudioValueTranslation);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = 2u * sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            *outSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + PERIDOT_AUDIO_CHANNELS * sizeof(AudioChannelDescription));
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObj == kObjOutStream || inObj == kObjInStream || inObj == kObjMicInStream || inObj == kObjReceiverOutStream) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *outSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *outSize = (inObj == kObjMicInStream)
                ? (2u * sizeof(AudioStreamRangedDescription))
                : sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObj == kObjMicDataSource) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
        case kPeridotSelItemName:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kPeridotSelCurrentItem:
            pthread_mutex_lock(&gLock);
            *outSize = gMicCurDataSourceCount * sizeof(UInt32);
            pthread_mutex_unlock(&gLock);
            return kAudioHardwareNoError;
        case kPeridotSelItemKind:
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kPeridotSelAvailableItems:
            *outSize = 4u * sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObj == kObjOutVolume || inObj == kObjMicVolume || inObj == kObjReceiverVolume) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *outSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange:
            *outSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObj == kObjOutMute || inObj == kObjMicMute || inObj == kObjReceiverMute) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetSize, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus STDMETHODCALLTYPE pdGetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj,
                                                    pid_t inPid, const AudioObjectPropertyAddress *inAddr,
                                                    UInt32 inQualSize, const void *inQual,
                                                    UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inDriver; (void)inPid;
    if (!inAddr || !outDataSize || (inDataSize > 0u && !outData)) return kAudioHardwareIllegalOperationError;
    if (gDiag) {
        gDiag->hal_last_prop = inAddr->mSelector;
        if (gDiag->trace_head < 48u && inObj >= kObjDevice) {
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
        }
    }

    if (inObj == kObjPlugIn) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioPlugInClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kAudioObjectUnknown;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("Peridot");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID devs[3] = { kObjDevice, kObjMicDevice, kObjReceiverDevice };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n > 3u) n = 3u;
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            memcpy(outData, devs, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, n);
            return kAudioHardwareNoError;
        }
        case kAudioPlugInPropertyBoxList:
        case kAudioPlugInPropertyClockDeviceList:
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            AudioObjectID res = kAudioObjectUnknown;
            if (inQualSize == sizeof(CFStringRef) && inQual) {
                CFStringRef uid = *(const CFStringRef *)inQual;
                if (uid && (CFEqual(uid, CFSTR("Speaker")) || CFEqual(uid, CFSTR("peridot-speaker")))) {
                    res = kObjDevice;
                } else if (uid && (CFEqual(uid, CFSTR("HPMic")) || CFEqual(uid, CFSTR("peridot-mic")))) {
                    res = kObjMicDevice;
                } else if (uid && (CFEqual(uid, CFSTR("Receiver")) || CFEqual(uid, CFSTR("peridot-receiver")))) {
                    res = kObjReceiverDevice;
                }
            }
            *(AudioObjectID *)outData = res;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyTranslateUIDToClockDevice:
            *(AudioObjectID *)outData = kAudioObjectUnknown;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioPlugInPropertyResourceBundle:
            *(CFStringRef *)outData = CFSTR("");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObj == kObjDevice) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioDeviceClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjPlugIn;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR("Speaker");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("Apple Inc.");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID:
            *(CFStringRef *)outData = CFSTR("Speaker");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID:
            *(CFStringRef *)outData = CFSTR("Speaker");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType:
            *(UInt32 *)outData = kAudioDeviceTransportTypeBuiltIn;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *(AudioObjectID *)outData = kObjDevice;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain:
            *(UInt32 *)outData = kPeridotSharedClockDomain;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = (gIOClients > 0u) ? 1u : 0u;
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32 *)outData = (inAddr->mScope == kAudioObjectPropertyScopeInput) ? 0u : 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency:
            *(UInt32 *)outData = 1920u; /* PERIDOT_F522_DUALMIC_AEC: 40ms output (35ms ADSP + 5ms SPF/TDM) */
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset:
            *(UInt32 *)outData = 480u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(UInt32 *)outData = kPeridotZtsPeriodFrames;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockAlgorithm:
            *(UInt32 *)outData = kAudioDeviceClockAlgorithmRaw;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockIsStable:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyBufferFrameSize:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = gBufferFrames;
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyBufferFrameSizeRange: {
            AudioValueRange *r = (AudioValueRange *)outData;
            r->mMinimum = 512.0;
            r->mMaximum = 16384.0;
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kPropCalcBufferFrames: {
            if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            UInt32 req = *(const UInt32 *)outData;
            if (req < 512u) req = 512u;
            if (req > 16384u) req = 16384u;
            *(UInt32 *)outData = req;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        }
        case kPropVirtualAudioAccs:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        case kPropVirtualAudioAuto:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams: {
            AudioObjectID *ids = (AudioObjectID *)outData;
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                ids[0] = kObjInStream;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                ids[0] = kObjOutStream;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            AudioObjectID list[2] = { kObjOutStream, kObjInStream };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n > 2u) n = 2u;
            memcpy(ids, list, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioObjectPropertyControlList: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            AudioObjectID list[2] = { kObjOutVolume, kObjOutMute };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n > 2u) n = 2u;
            memcpy(outData, list, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioObjectPropertyOwnedObjects: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID *)outData = kObjInStream;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                AudioObjectID list[3] = { kObjOutStream, kObjOutVolume, kObjOutMute };
                UInt32 n = inDataSize / sizeof(AudioObjectID);
                if (n > 3u) n = 3u;
                memcpy(outData, list, n * sizeof(AudioObjectID));
                *outDataSize = n * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            AudioObjectID list[4] = { kObjOutStream, kObjInStream, kObjOutVolume, kObjOutMute };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n > 4u) n = 4u;
            memcpy(outData, list, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyNominalSampleRate:
            *(Float64 *)outData = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            *outDataSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange *r = (AudioValueRange *)outData;
            r->mMinimum = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            r->mMaximum = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kPropDeviceStreamConfig: {
            if (inDataSize < sizeof(AudioBufferList)) return kAudioHardwareBadPropertySizeError;
            AudioBufferList *abl = (AudioBufferList *)outData;
            abl->mNumberBuffers = 1u;
            abl->mBuffers[0].mNumberChannels = (inAddr->mScope == kAudioObjectPropertyScopeInput) ? kPeridotInChannels : PERIDOT_AUDIO_CHANNELS;
            abl->mBuffers[0].mDataByteSize = 0u;
            abl->mBuffers[0].mData = NULL;
            *outDataSize = (UInt32)sizeof(AudioBufferList);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyDataSource:
        case kAudioDevicePropertyDataSources: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)outData = 'ispk';
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, kObjDevice, inAddr->mSelector, 'ispk');
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyDataSourceNameForIDCFString: {
            if (inDataSize < sizeof(AudioValueTranslation)) return kAudioHardwareBadPropertySizeError;
            AudioValueTranslation *tr = (AudioValueTranslation *)outData;
            if (tr->mOutputData && tr->mOutputDataSize >= sizeof(CFStringRef)) {
                *(CFStringRef *)tr->mOutputData = CFSTR("Internal Speaker");
                tr->mOutputDataSize = sizeof(CFStringRef);
            }
            *outDataSize = sizeof(AudioValueTranslation);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            UInt32 *ch = (UInt32 *)outData;
            ch[0] = 1u;
            ch[1] = 2u;
            *outDataSize = 2u * sizeof(UInt32);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            UInt32 nch = PERIDOT_AUDIO_CHANNELS;
            UInt32 need = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + nch * sizeof(AudioChannelDescription));
            if (inDataSize < need) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, need);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = nch;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = need;
            return kAudioHardwareNoError;
        }
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObj == kObjMicDevice) {
        if (inAddr->mSelector == kAudioDevicePropertyDataSources ||
            inAddr->mSelector == kAudioDevicePropertyDataSource ||
            inAddr->mSelector == kAudioDevicePropertyStreams ||
            inAddr->mSelector == kAudioDevicePropertyNominalSampleRate ||
            inAddr->mSelector == kAudioDevicePropertyAvailableNominalSampleRates ||
            inAddr->mSelector == kPropDeviceStreamConfig) {
            uint32_t pc = atomic_fetch_add(&gMicPropLogCnt, 1u);
            if (pc < 12u) {
                char ss[5];
                fourccToStr(inAddr->mSelector, ss);
                halLog("MIC_GET sel='%s' sc=%u sz=%u", ss, (unsigned)scopeTag(inAddr->mScope), (unsigned)inDataSize);
            }
        }
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioDeviceClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjPlugIn;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList: {
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            AudioObjectID list[3] = { kObjMicDataSource, kObjMicVolume, kObjMicMute };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            if (n > 3u) n = 3u;
            memcpy(outData, list, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR("Built-In Microphone");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("Apple Inc.");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID:
            *(CFStringRef *)outData = CFSTR("HPMic");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID:
            *(CFStringRef *)outData = CFSTR("HPMic");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType:
            *(UInt32 *)outData = kAudioDeviceTransportTypeBuiltIn;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *(AudioObjectID *)outData = kObjMicDevice;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain:
            *(UInt32 *)outData = kPeridotSharedClockDomain;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = (gMicIOClients > 0u) ? 1u : 0u;
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32 *)outData = (inAddr->mScope == kAudioObjectPropertyScopeOutput) ? 0u : 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency:
            *(UInt32 *)outData = (gMicSampleRate < 46000.0) ? 882u : 960u; /* PERIDOT_F522_DUALMIC_AEC: 20ms input */
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset:
            *(UInt32 *)outData = 480u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(UInt32 *)outData = kPeridotZtsPeriodFrames;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockAlgorithm:
            *(UInt32 *)outData = kAudioDeviceClockAlgorithmRaw;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockIsStable:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyBufferFrameSize:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = gMicBufferFrames;
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyBufferFrameSizeRange: {
            AudioValueRange *r = (AudioValueRange *)outData;
            r->mMinimum = 256.0;
            r->mMaximum = 16384.0;
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kPropCalcBufferFrames: {
            if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            UInt32 req = *(const UInt32 *)outData;
            if (req < 256u) req = 256u;
            if (req > 16384u) req = 16384u;
            *(UInt32 *)outData = req;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        }
        case kPropVirtualAudioAccs:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        case kPropVirtualAudioAuto:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)outData = kObjMicInStream;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects: {
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            AudioObjectID list[4] = { kObjMicInStream, kObjMicDataSource, kObjMicVolume, kObjMicMute };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            if (n > 4u) n = 4u;
            memcpy(outData, list, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyNominalSampleRate:
            pthread_mutex_lock(&gLock);
            *(Float64 *)outData = gMicSampleRate;
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange *r = (AudioValueRange *)outData;
            UInt32 n = inDataSize / sizeof(AudioValueRange);
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            if (n > 2u) n = 2u;
            r[0].mMinimum = 44100.0;
            r[0].mMaximum = 44100.0;
            if (n > 1u) {
                r[1].mMinimum = 48000.0;
                r[1].mMaximum = 48000.0;
            }
            *outDataSize = n * sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kPropDeviceStreamConfig: {
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                const UInt32 hdrSz = (UInt32)offsetof(AudioBufferList, mBuffers);
                if (inDataSize < hdrSz) return kAudioHardwareBadPropertySizeError;
                ((AudioBufferList *)outData)->mNumberBuffers = 0u;
                *outDataSize = hdrSz;
                return kAudioHardwareNoError;
            }
            if (inDataSize < sizeof(AudioBufferList)) return kAudioHardwareBadPropertySizeError;
            AudioBufferList *abl = (AudioBufferList *)outData;
            abl->mNumberBuffers = 1u;
            abl->mBuffers[0].mNumberChannels = kPeridotMicChannels;
            abl->mBuffers[0].mDataByteSize = 0u;
            abl->mBuffers[0].mData = NULL;
            *outDataSize = (UInt32)sizeof(AudioBufferList);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyDataSource: {
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                return kAudioHardwareUnknownPropertyError;
            }
            UInt32 cur[kPeridotMaxCurDataSources];
            pthread_mutex_lock(&gLock);
            UInt32 cnt = gMicCurDataSourceCount;
            if (cnt > kPeridotMaxCurDataSources) cnt = kPeridotMaxCurDataSources;
            if (cnt > 0u) memcpy(cur, gMicCurDataSources, cnt * sizeof(UInt32));
            pthread_mutex_unlock(&gLock);
            if (cnt == 0u) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            UInt32 n = inDataSize / sizeof(UInt32);
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            if (n > cnt) n = cnt;
            memcpy(outData, cur, n * sizeof(UInt32));
            *outDataSize = n * sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, kObjMicDevice, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyDataSources: {
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                return kAudioHardwareUnknownPropertyError;
            }
            UInt32 n = inDataSize / sizeof(UInt32);
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            if (n > 4u) n = 4u;
            memcpy(outData, kPeridotMicDataSources, n * sizeof(UInt32));
            *outDataSize = n * sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, kObjMicDevice, inAddr->mSelector, n);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyDataSourceNameForIDCFString: {
            if (inDataSize < sizeof(AudioValueTranslation)) return kAudioHardwareBadPropertySizeError;
            AudioValueTranslation *tr = (AudioValueTranslation *)outData;
            if (tr->mOutputData && tr->mOutputDataSize >= sizeof(CFStringRef)) {
                UInt32 dsId = (tr->mInputData && tr->mInputDataSize >= sizeof(UInt32))
                    ? *(const UInt32 *)tr->mInputData : kPeridotMicDataSourceImic;
                *(CFStringRef *)tr->mOutputData = micDataSourceName(dsId);
                tr->mOutputDataSize = sizeof(CFStringRef);
            }
            *outDataSize = sizeof(AudioValueTranslation);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            if (inAddr->mScope == kAudioObjectPropertyScopeOutput) {
                return kAudioHardwareUnknownPropertyError;
            }
            UInt32 need = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + kPeridotMicChannels * sizeof(AudioChannelDescription));
            if (inDataSize < need) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, need);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = kPeridotMicChannels;
            for (UInt32 ch = 0u; ch < kPeridotMicChannels; ++ch) {
                l->mChannelDescriptions[ch].mChannelLabel = (AudioChannelLabel)(0x00010000u + ch);
            }
            *outDataSize = need;
            return kAudioHardwareNoError;
        }
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObj == kObjReceiverDevice) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioDeviceClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjPlugIn;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR("Built-In Receiver");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("Apple Inc.");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID:
            *(CFStringRef *)outData = CFSTR("Receiver");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID:
            *(CFStringRef *)outData = CFSTR("Receiver");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType:
            *(UInt32 *)outData = kAudioDeviceTransportTypeBuiltIn;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *(AudioObjectID *)outData = kObjReceiverDevice;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain:
            *(UInt32 *)outData = kPeridotSharedClockDomain;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = (gRcvIOClients > 0u) ? 1u : 0u;
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            *(UInt32 *)outData = (inAddr->mScope == kAudioObjectPropertyScopeInput) ? 0u : 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency:
            *(UInt32 *)outData = 1920u; /* PERIDOT_F522_DUALMIC_AEC: 40ms output (35ms ADSP + 5ms SPF/TDM) */
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset:
            *(UInt32 *)outData = 480u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(UInt32 *)outData = kPeridotZtsPeriodFrames;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockAlgorithm:
            *(UInt32 *)outData = kAudioDeviceClockAlgorithmRaw;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockIsStable:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyBufferFrameSize:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = gRcvBufferFrames;
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyBufferFrameSizeRange: {
            AudioValueRange *r = (AudioValueRange *)outData;
            r->mMinimum = 256.0;
            r->mMaximum = 16384.0;
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kPropCalcBufferFrames: {
            if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            UInt32 req = *(const UInt32 *)outData;
            if (req < 256u) req = 256u;
            if (req > 16384u) req = 16384u;
            *(UInt32 *)outData = req;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        }
        case kPropVirtualAudioAccs:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kPropVirtualAudioAuto:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)outData = kObjReceiverOutStream;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            AudioObjectID list[2] = { kObjReceiverVolume, kObjReceiverMute };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n > 2u) n = 2u;
            memcpy(outData, list, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioObjectPropertyOwnedObjects: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                *outDataSize = 0u;
                return kAudioHardwareNoError;
            }
            AudioObjectID list[3] = { kObjReceiverOutStream, kObjReceiverVolume, kObjReceiverMute };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n > 3u) n = 3u;
            memcpy(outData, list, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyNominalSampleRate:
            *(Float64 *)outData = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            *outDataSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange *r = (AudioValueRange *)outData;
            r->mMinimum = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            r->mMaximum = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kPropDeviceStreamConfig: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                if (inDataSize < offsetof(AudioBufferList, mBuffers)) return kAudioHardwareBadPropertySizeError;
                ((AudioBufferList *)outData)->mNumberBuffers = 0u;
                *outDataSize = (UInt32)offsetof(AudioBufferList, mBuffers);
                return kAudioHardwareNoError;
            }
            if (inDataSize < sizeof(AudioBufferList)) return kAudioHardwareBadPropertySizeError;
            AudioBufferList *abl = (AudioBufferList *)outData;
            abl->mNumberBuffers = 1u;
            abl->mBuffers[0].mNumberChannels = PERIDOT_AUDIO_CHANNELS;
            abl->mBuffers[0].mDataByteSize = 0u;
            abl->mBuffers[0].mData = NULL;
            *outDataSize = (UInt32)sizeof(AudioBufferList);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyDataSource:
        case kAudioDevicePropertyDataSources: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)outData = kPeridotRcvDataSourceIrcv;
            *outDataSize = sizeof(UInt32);
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, kObjReceiverDevice, inAddr->mSelector, kPeridotRcvDataSourceIrcv);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyDataSourceNameForIDCFString: {
            if (inDataSize < sizeof(AudioValueTranslation)) return kAudioHardwareBadPropertySizeError;
            AudioValueTranslation *tr = (AudioValueTranslation *)outData;
            if (tr->mOutputData && tr->mOutputDataSize >= sizeof(CFStringRef)) {
                *(CFStringRef *)tr->mOutputData = CFSTR("Internal Receiver");
                tr->mOutputDataSize = sizeof(CFStringRef);
            }
            *outDataSize = sizeof(AudioValueTranslation);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            UInt32 *ch = (UInt32 *)outData;
            ch[0] = 1u;
            ch[1] = 2u;
            *outDataSize = 2u * sizeof(UInt32);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            if (inAddr->mScope == kAudioObjectPropertyScopeInput) {
                return kAudioHardwareUnknownPropertyError;
            }
            UInt32 nch = PERIDOT_AUDIO_CHANNELS;
            UInt32 need = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + nch * sizeof(AudioChannelDescription));
            if (inDataSize < need) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, need);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = nch;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = need;
            return kAudioHardwareNoError;
        }
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObj == kObjOutStream || inObj == kObjInStream || inObj == kObjMicInStream || inObj == kObjReceiverOutStream) {
        const bool isRcvOut = (inObj == kObjReceiverOutStream);
        const bool isMicIn = (inObj == kObjMicInStream);
        const bool isIn = (inObj == kObjInStream || isMicIn);
        AudioStreamBasicDescription micFmt = makeMicStreamFormat(gMicSampleRate);
        const AudioStreamBasicDescription *fmt = isMicIn ? &micFmt : (isIn ? &gInStreamFormat : &gOutStreamFormat);
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioStreamClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = isMicIn ? kObjMicDevice : (isRcvOut ? kObjReceiverDevice : kObjDevice);
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = isMicIn ? CFSTR("Built-In Microphone") : (isRcvOut ? CFSTR("Built-In Receiver") : (isIn ? CFSTR("Speaker Telemetry") : CFSTR("Speaker")));
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioStreamPropertyIsActive:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = isMicIn ? gMicInStreamActive : (isRcvOut ? gRcvOutStreamActive : (isIn ? gInStreamActive : gOutStreamActive));
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyDirection:
            *(UInt32 *)outData = isIn ? 1u : 0u; /* 0 = output, 1 = input */
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyTerminalType:
            *(UInt32 *)outData = isMicIn ? kAudioStreamTerminalTypeMicrophone : (isIn ? kAudioStreamTerminalTypeLine : kAudioStreamTerminalTypeSpeaker);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyStartingChannel:
            *(UInt32 *)outData = 1u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyLatency:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *(AudioStreamBasicDescription *)outData = *fmt;
            *outDataSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription *d = (AudioStreamRangedDescription *)outData;
            if (isMicIn) {
                UInt32 n = inDataSize / sizeof(AudioStreamRangedDescription);
                if (n == 0u) return kAudioHardwareBadPropertySizeError;
                if (n > 2u) n = 2u;
                d[0].mFormat = makeMicStreamFormat(44100.0);
                d[0].mSampleRateRange.mMinimum = 44100.0;
                d[0].mSampleRateRange.mMaximum = 44100.0;
                if (n > 1u) {
                    d[1].mFormat = makeMicStreamFormat(48000.0);
                    d[1].mSampleRateRange.mMinimum = 48000.0;
                    d[1].mSampleRateRange.mMaximum = 48000.0;
                }
                *outDataSize = n * sizeof(AudioStreamRangedDescription);
                return kAudioHardwareNoError;
            }
            d->mFormat = *fmt;
            d->mSampleRateRange.mMinimum = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            d->mSampleRateRange.mMaximum = (Float64)PERIDOT_AUDIO_SAMPLE_RATE;
            *outDataSize = sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        }
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObj == kObjMicDataSource) {
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kPeridotClsSelectorControl;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kPeridotClsDataSourceControl;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjMicDevice;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR("Data Source");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeInput;
            *outDataSize = sizeof(AudioObjectPropertyScope);
            return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
            *outDataSize = sizeof(AudioObjectPropertyElement);
            return kAudioHardwareNoError;
        case kPeridotSelCurrentItem: {
            UInt32 cur[kPeridotMaxCurDataSources];
            pthread_mutex_lock(&gLock);
            UInt32 cnt = gMicCurDataSourceCount;
            if (cnt > kPeridotMaxCurDataSources) cnt = kPeridotMaxCurDataSources;
            if (cnt > 0u) memcpy(cur, gMicCurDataSources, cnt * sizeof(UInt32));
            pthread_mutex_unlock(&gLock);
            if (cnt == 0u) {
                *outDataSize = 0u;
                if (atomic_fetch_add(&gMicCtrlLogCnt, 1u) < 8u) {
                    halLog("MIC_DS GET n=0");
                }
                return kAudioHardwareNoError;
            }
            UInt32 n = inDataSize / sizeof(UInt32);
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            if (n > cnt) n = cnt;
            memcpy(outData, cur, n * sizeof(UInt32));
            *outDataSize = n * sizeof(UInt32);
            if (atomic_fetch_add(&gMicCtrlLogCnt, 1u) < 8u) {
                char ss[5];
                fourccToStr(cur[0], ss);
                halLog("MIC_DS GET n=%u [0]='%s'", (unsigned)n, ss);
            }
            return kAudioHardwareNoError;
        }
        case kPeridotSelAvailableItems: {
            UInt32 n = inDataSize / sizeof(UInt32);
            if (n == 0u) return kAudioHardwareBadPropertySizeError;
            if (n > 4u) n = 4u;
            memcpy(outData, kPeridotMicDataSources, n * sizeof(UInt32));
            *outDataSize = n * sizeof(UInt32);
            if (atomic_fetch_add(&gMicCtrlLogCnt, 1u) < 8u) {
                halLog("MIC_DS GET avail n=%u", (unsigned)n);
            }
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, 0u);
            return kAudioHardwareNoError;
        }
        case kPeridotSelItemName: {
            if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            pthread_mutex_lock(&gLock);
            UInt32 dsId = (inQual && inQualSize >= sizeof(UInt32)) ? *(const UInt32 *)inQual : gMicDataSource;
            pthread_mutex_unlock(&gLock);
            *(CFStringRef *)outData = micDataSourceName(dsId);
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        }
        case kPeridotSelItemKind:
            *(UInt32 *)outData = 0u;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObj == kObjOutVolume || inObj == kObjMicVolume || inObj == kObjReceiverVolume) {
        const bool isMic = (inObj == kObjMicVolume);
        const bool isRcv = (inObj == kObjReceiverVolume);
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioLevelControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioVolumeControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = isMic ? kObjMicDevice : (isRcv ? kObjReceiverDevice : kObjDevice);
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = isMic ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
            *outDataSize = sizeof(AudioObjectPropertyScope);
            return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
            *outDataSize = sizeof(AudioObjectPropertyElement);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
            pthread_mutex_lock(&gLock);
            *(Float32 *)outData = isMic ? micDbToScalar(gMicVolumeDb) : (isRcv ? gRcvVolScalar : gVolumeScalar);
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelValue:
            pthread_mutex_lock(&gLock);
            *(Float32 *)outData = isMic ? gMicVolumeDb : scalarToDb(isRcv ? gRcvVolScalar : gVolumeScalar);
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange *r = (AudioValueRange *)outData;
            r->mMinimum = (Float64)(isMic ? kMicVolMinDb : kVolMinDb);
            r->mMaximum = (Float64)(isMic ? kMicVolMaxDb : kVolMaxDb);
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            *(Float32 *)outData = isMic ? micScalarToDb(*(const Float32 *)outData) : scalarToDb(*(const Float32 *)outData);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *(Float32 *)outData = isMic ? micDbToScalar(*(const Float32 *)outData) : dbToScalar(*(const Float32 *)outData);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObj == kObjOutMute || inObj == kObjMicMute || inObj == kObjReceiverMute) {
        const bool isMic = (inObj == kObjMicMute);
        const bool isRcv = (inObj == kObjReceiverMute);
        switch (inAddr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioBooleanControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioMuteControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = isMic ? kObjMicDevice : (isRcv ? kObjReceiverDevice : kObjDevice);
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 0u;
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = isMic ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
            *outDataSize = sizeof(AudioObjectPropertyScope);
            return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
            *outDataSize = sizeof(AudioObjectPropertyElement);
            return kAudioHardwareNoError;
        case kAudioBooleanControlPropertyValue:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = isMic ? gMicMuteValue : (isRcv ? gRcvMuteValue : gMuteValue);
            pthread_mutex_unlock(&gLock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            traceEvent(PeridotTraceOpGetData, inAddr->mScope, inObj, inAddr->mSelector, (uint32_t)kAudioHardwareUnknownPropertyError);
            return kAudioHardwareUnknownPropertyError;
        }
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus STDMETHODCALLTYPE pdSetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj,
                                                    pid_t inPid, const AudioObjectPropertyAddress *inAddr,
                                                    UInt32 inQualSize, const void *inQual,
                                                    UInt32 inDataSize, const void *inData) {
    (void)inDriver; (void)inPid; (void)inQualSize; (void)inQual;
    if (!inAddr || (!inData && inDataSize > 0u)) return kAudioHardwareIllegalOperationError;

    bool changed = false;
    bool acceptedNoop = false;
    AudioObjectPropertyAddress notifyAddrs[2];
    UInt32 notifyCount = 0u;

    pthread_mutex_lock(&gLock);
    if (inObj == kObjDevice) {
        if (inAddr->mSelector == kAudioDevicePropertyNominalSampleRate && inDataSize >= sizeof(Float64)) {
            Float64 sr = *(const Float64 *)inData;
            if (fabs(sr - (Float64)PERIDOT_AUDIO_SAMPLE_RATE) < 1.0) {
                acceptedNoop = true;
            }
        } else if (inAddr->mSelector == kAudioDevicePropertyBufferFrameSize && inDataSize >= sizeof(UInt32)) {
            UInt32 bf = *(const UInt32 *)inData;
            if (bf >= 16u && bf <= 16384u) {
                if (bf < 512u) bf = 512u;
                gBufferFrames = bf;
                changed = true;
                notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                notifyCount = 1u;
            }
        }
    } else if (inObj == kObjReceiverDevice) {
        if (inAddr->mSelector == kAudioDevicePropertyNominalSampleRate && inDataSize >= sizeof(Float64)) {
            Float64 sr = *(const Float64 *)inData;
            if (fabs(sr - (Float64)PERIDOT_AUDIO_SAMPLE_RATE) < 1.0) {
                acceptedNoop = true;
            }
        } else if (inAddr->mSelector == kAudioDevicePropertyBufferFrameSize && inDataSize >= sizeof(UInt32)) {
            UInt32 bf = *(const UInt32 *)inData;
            if (bf >= 256u && bf <= 16384u) {
                gRcvBufferFrames = bf;
                changed = true;
                notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                notifyCount = 1u;
            }
        }
    } else if (inObj == kObjMicDevice) {
        if (inAddr->mSelector == kAudioDevicePropertyNominalSampleRate && inDataSize >= sizeof(Float64)) {
            Float64 sr = *(const Float64 *)inData;
            if (fabs(sr - 48000.0) < 1.0 || fabs(sr - 44100.0) < 1.0) {
                gMicSampleRate = (sr < 46000.0) ? 44100.0 : 48000.0;
                changed = true;
                notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                notifyCount = 1u;
            }
        } else if (inAddr->mSelector == kAudioDevicePropertyBufferFrameSize && inDataSize >= sizeof(UInt32)) {
            UInt32 bf = *(const UInt32 *)inData;
            if (bf >= 256u && bf <= 16384u) {
                gMicBufferFrames = bf;
                changed = true;
                notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                notifyCount = 1u;
            }
        } else if (inAddr->mSelector == kAudioDevicePropertyDataSource &&
                   inAddr->mScope != kAudioObjectPropertyScopeOutput) {
            UInt32 n = inDataSize / sizeof(UInt32);
            if (n > kPeridotMaxCurDataSources) n = kPeridotMaxCurDataSources;
            UInt32 newItems[kPeridotMaxCurDataSources];
            if (n > 0u && inData) memcpy(newItems, inData, n * sizeof(UInt32));
            bool same = (n == gMicCurDataSourceCount);
            for (UInt32 i = 0u; same && i < n; ++i) {
                if (newItems[i] != gMicCurDataSources[i]) same = false;
            }
            if (same) {
                acceptedNoop = true;
            } else {
                if (n > 0u) memcpy(gMicCurDataSources, newItems, n * sizeof(UInt32));
                gMicCurDataSourceCount = n;
                gMicDataSource = (n > 0u) ? newItems[0] : kPeridotMicDataSourceImic;
                changed = true;
                notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain };
                notifyCount = 1u;
            }
        }
    } else if (inObj == kObjOutStream || inObj == kObjInStream || inObj == kObjMicInStream || inObj == kObjReceiverOutStream) {
        if (inAddr->mSelector == kAudioStreamPropertyIsActive && inDataSize >= sizeof(UInt32)) {
            UInt32 act = (*(const UInt32 *)inData) ? 1u : 0u;
            if (inObj == kObjOutStream) {
                gOutStreamActive = act;
            } else if (inObj == kObjReceiverOutStream) {
                gRcvOutStreamActive = act;
            } else if (inObj == kObjInStream) {
                gInStreamActive = act;
            } else {
                gMicInStreamActive = act;
            }
            changed = true;
            notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            notifyCount = 1u;
        } else if ((inAddr->mSelector == kAudioStreamPropertyVirtualFormat ||
             inAddr->mSelector == kAudioStreamPropertyPhysicalFormat) &&
            inDataSize >= sizeof(AudioStreamBasicDescription)) {
            const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)inData;
            if (f->mFormatID == kAudioFormatLinearPCM) {
                if (inObj == kObjMicInStream &&
                    (fabs(f->mSampleRate - 48000.0) < 1.0 || fabs(f->mSampleRate - 44100.0) < 1.0)) {
                    gMicSampleRate = (f->mSampleRate < 46000.0) ? 44100.0 : 48000.0;
                    acceptedNoop = true;
                } else if (fabs(f->mSampleRate - (Float64)PERIDOT_AUDIO_SAMPLE_RATE) < 1.0) {
                    acceptedNoop = true;
                }
            }
        }
    } else if (inObj == kObjOutVolume && inDataSize >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        if (inAddr->mSelector == kAudioLevelControlPropertyScalarValue) {
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            gVolumeScalar = v;
            changed = true;
        } else if (inAddr->mSelector == kAudioLevelControlPropertyDecibelValue) {
            gVolumeScalar = dbToScalar(v);
            changed = true;
        }
        if (changed) {
            if (gDiag) gDiag->hal_vol_sets += 1u;
            notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            notifyAddrs[1] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            notifyCount = 2u;
        }
    } else if (inObj == kObjOutMute && inDataSize >= sizeof(UInt32) &&
               inAddr->mSelector == kAudioBooleanControlPropertyValue) {
        gMuteValue = (*(const UInt32 *)inData) ? 1u : 0u;
        changed = true;
        if (gDiag) gDiag->hal_mute_sets += 1u;
        notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        notifyCount = 1u;
    } else if (inObj == kObjMicDataSource &&
               inAddr->mSelector == kPeridotSelCurrentItem) {
        UInt32 n = inDataSize / sizeof(UInt32);
        if (n > kPeridotMaxCurDataSources) n = kPeridotMaxCurDataSources;
        UInt32 newItems[kPeridotMaxCurDataSources];
        if (n > 0u && inData) memcpy(newItems, inData, n * sizeof(UInt32));
        bool same = (n == gMicCurDataSourceCount);
        for (UInt32 i = 0u; same && i < n; ++i) {
            if (newItems[i] != gMicCurDataSources[i]) same = false;
        }
        if (same) {
            acceptedNoop = true;
        } else {
            if (n > 0u) memcpy(gMicCurDataSources, newItems, n * sizeof(UInt32));
            gMicCurDataSourceCount = n;
            gMicDataSource = (n > 0u) ? newItems[0] : kPeridotMicDataSourceImic;
            changed = true;
            notifyAddrs[0] = (AudioObjectPropertyAddress){ kPeridotSelCurrentItem, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            notifyCount = 1u;
        }
    } else if (inObj == kObjMicVolume && inDataSize >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        Float32 newDb = gMicVolumeDb;
        bool valid = false;
        if (inAddr->mSelector == kAudioLevelControlPropertyScalarValue) {
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            newDb = micScalarToDb(v);
            valid = true;
        } else if (inAddr->mSelector == kAudioLevelControlPropertyDecibelValue) {
            if (v < kMicVolMinDb) v = kMicVolMinDb;
            if (v > kMicVolMaxDb) v = kMicVolMaxDb;
            newDb = v;
            valid = true;
        }
        if (valid) {
            if (fabsf(newDb - gMicVolumeDb) < 1e-4f) {
                acceptedNoop = true;
            } else {
                gMicVolumeDb = newDb;
                changed = true;
                notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                notifyAddrs[1] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                notifyCount = 2u;
            }
        }
    } else if (inObj == kObjReceiverVolume && inDataSize >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        if (inAddr->mSelector == kAudioLevelControlPropertyScalarValue) {
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            gRcvVolScalar = v;
            changed = true;
        } else if (inAddr->mSelector == kAudioLevelControlPropertyDecibelValue) {
            gRcvVolScalar = dbToScalar(v);
            changed = true;
        }
        if (changed) {
            notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            notifyAddrs[1] = (AudioObjectPropertyAddress){ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            notifyCount = 2u;
        }
    } else if (inObj == kObjReceiverMute && inDataSize >= sizeof(UInt32) &&
               inAddr->mSelector == kAudioBooleanControlPropertyValue) {
        gRcvMuteValue = (*(const UInt32 *)inData) ? 1u : 0u;
        changed = true;
        notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        notifyCount = 1u;
    } else if (inObj == kObjMicMute && inDataSize >= sizeof(UInt32) &&
               inAddr->mSelector == kAudioBooleanControlPropertyValue) {
        UInt32 newMute = (*(const UInt32 *)inData != 0u) ? 1u : 0u;
        if (newMute == gMicMuteValue) {
            acceptedNoop = true;
        } else {
            gMicMuteValue = newMute;
            changed = true;
            notifyAddrs[0] = (AudioObjectPropertyAddress){ kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            notifyCount = 1u;
        }
    }

    if (changed && (inObj == kObjOutVolume || inObj == kObjOutMute) && gConn != IO_OBJECT_NULL) {
        uint64_t sc[2] = { (uint64_t)(gVolumeScalar * 100.0f + 0.5f), (uint64_t)gMuteValue };
        IOConnectCallScalarMethod(gConn, PeridotAudioSelSetVolume, sc, 2u, NULL, NULL);
    }
    UInt32 logMicDsCnt = gMicCurDataSourceCount;
    UInt32 logMicDs0 = (logMicDsCnt > 0u) ? gMicCurDataSources[0] : 0u;
    UInt32 logMicDs1 = (logMicDsCnt > 1u) ? gMicCurDataSources[1] : 0u;
    Float32 logMicDb = gMicVolumeDb;
    UInt32 logMicMute = gMicMuteValue;
    AudioServerPlugInHostRef host = gHost;
    pthread_mutex_unlock(&gLock);

    traceEvent(PeridotTraceOpSetData, inAddr->mScope, inObj, inAddr->mSelector,
               (changed || acceptedNoop) ? 0u : (uint32_t)kAudioHardwareUnsupportedOperationError);
    if (inObj == kObjMicDataSource) {
        static _Atomic uint32_t sMicDsSetLog = 0u;
        if (atomic_fetch_add(&sMicDsSetLog, 1u) < 12u) {
            char s0[5], s1[5];
            fourccToStr(logMicDs0, s0);
            fourccToStr(logMicDs1, s1);
            halLog("MIC_DS SET n=%u [0]='%s' [1]='%s' chg=%d ok=%d", (unsigned)logMicDsCnt, s0, s1, changed ? 1 : 0, (changed || acceptedNoop) ? 1 : 0);
        }
    } else if (inObj == kObjMicVolume) {
        static _Atomic uint32_t sMicVolSetLog = 0u;
        if (atomic_fetch_add(&sMicVolSetLog, 1u) < 8u) {
            halLog("MIC_VOL db=%.1f ok=%d", logMicDb, (changed || acceptedNoop) ? 1 : 0);
        }
    } else if (inObj == kObjMicMute) {
        static _Atomic uint32_t sMicMuteSetLog = 0u;
        if (atomic_fetch_add(&sMicMuteSetLog, 1u) < 8u) {
            halLog("MIC_MUTE=%u ok=%d", (unsigned)logMicMute, (changed || acceptedNoop) ? 1 : 0);
        }
    } else {
        static UInt32 sLastLoggedMute = 99u;
        bool logMute = (inObj == kObjOutMute) && (gMuteValue != sLastLoggedMute || atomic_fetch_add(&gMuteLogCnt, 1u) < 3u);
        if (inObj != kObjOutMute || logMute) {
            if (inObj == kObjOutMute) sLastLoggedMute = gMuteValue;
            char ss[5];
            fourccToStr(inAddr->mSelector, ss);
            halLog("SET obj=%u sel='%s' ok=%d vol=%.2f mut=%u bf=%u", (unsigned)inObj, ss, (changed || acceptedNoop) ? 1 : 0, gVolumeScalar, (unsigned)gMuteValue, (unsigned)gBufferFrames);
        }
    }
    if (!changed && !acceptedNoop) return kAudioHardwareUnsupportedOperationError;
    if (changed && host && host->PropertiesChanged && notifyCount > 0u) {
        host->PropertiesChanged(host, inObj, notifyCount, notifyAddrs);
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdStartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev, UInt32 inClientID) {
    (void)inDriver;
    if (inDev == kObjMicDevice) {
        pthread_mutex_lock(&gLock);
        if (gConn == IO_OBJECT_NULL) {
            connectKernelService();
            patchHostClockFrequency();
        } else if (gClockPatchedMask != 0x1FFu) {
            patchHostClockFrequency();
        }
        if (gMicIOClients == 0u) {
            atomic_store(&gInCycles, 0u);
            atomic_store(&gInNzCycles, 0u);
            atomic_store(&gInPeak, 0u);
            atomic_store(&gInLogCnt, 0u);
            gInPrimed = 0u;
            gMicFracQ16 = 0ULL;
            gInReadCursor = gCtrl ? __atomic_load_n(&gCtrl->in_write_frame, __ATOMIC_ACQUIRE) : 0ULL;
            gMicStartHost = mach_absolute_time();
            gMicSeed += 1ULL;
            if (gCtrl) {
                __atomic_store_n(&gCtrl->in_req_active, 1u, __ATOMIC_RELEASE);
            }
            if (gConn != IO_OBJECT_NULL) {
                IOConnectCallScalarMethod(gConn, PeridotAudioSelStartInput, NULL, 0u, NULL, NULL);
            }
        }
        gMicIOClients += 1u;
        traceEvent(PeridotTraceOpStartIO, kAudioObjectPropertyScopeInput, kObjMicDevice, 0x73747274u /* 'strt' */, gMicIOClients);
        halLog("START_MIC cid=%u micCli=%u startHost=%llu seed=%llu", (unsigned)inClientID, (unsigned)gMicIOClients,
               (unsigned long long)gMicStartHost, (unsigned long long)gMicSeed);
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNoError;
    }
    if (inDev != kObjDevice && inDev != kObjReceiverDevice) return kAudioHardwareBadObjectError;
    const bool isRcv = (inDev == kObjReceiverDevice);
    pthread_mutex_lock(&gLock);
    if (gConn == IO_OBJECT_NULL) {
        connectKernelService();
        patchHostClockFrequency();
    } else if (gClockPatchedMask != 0x1FFu) {
        patchHostClockFrequency();
    }
    uint32_t totalOut = gIOClients + gRcvIOClients;
    if (totalOut == 0u) {
        atomic_store(&gZtsLogCnt, 0u);
        atomic_store(&gWillDoLogCnt, 0u);
        atomic_store(&gDoIoLogCnt, 0u);
        atomic_store(&gNzLogCnt, 0u);
        atomic_store(&gSessCycles, 0u);
        atomic_store(&gSessNzCycles, 0u);
        atomic_store(&gSessPeak, 0u);
        gWavePrevEnd = 0ULL;
        gWaveHasPrev = 0u;
        gWaveLastL = 0;
        gWaveLastR = 0;
        gWaveWinCnt = 0u;
        gWaveWinNz = 0u;
        gWaveWinZRun = 0u;
        gWaveWinMaxZRun = 0u;
        gWaveWinGap = 0u;
        gWaveWinGapF = 0u;
        gWaveWinOvlp = 0u;
        gWaveWinPk = 0u;
        gWavePairPk = 0u;
        gWaveLogs = 0u;
        memset(gWaveBar, '.', 32u);
        gWaveBar[32] = '\0';
        gFallbackStartHost = mach_absolute_time();
        gFallbackSeed += 1ULL;
        if (gConn != IO_OBJECT_NULL) {
            IOConnectCallScalarMethod(gConn, PeridotAudioSelStartOutput, NULL, 0u, NULL, NULL);
        }
    }
    if (isRcv) {
        gRcvIOClients += 1u;
        gRcvStartHost = gCtrl ? gCtrl->out_start_host : gFallbackStartHost;
        gRcvSeed = gCtrl ? (uint64_t)gCtrl->io_seed : gFallbackSeed;
    } else {
        gIOClients += 1u;
    }
    totalOut = gIOClients + gRcvIOClients;
    if (gDiag) gDiag->hal_start_io_count += 1u;
    traceEvent(PeridotTraceOpStartIO, kAudioObjectPropertyScopeGlobal, inDev, 0x73747274u /* 'strt' */, totalOut);
    if (isRcv) {
        halLog("START_RCV cid=%u rcvCli=%u ioCli=%u startHost=%llu seed=%u", (unsigned)inClientID,
               (unsigned)gRcvIOClients, (unsigned)gIOClients,
               (unsigned long long)gRcvStartHost, (unsigned)gRcvSeed);
    } else {
        halLog("START_IO cid=%u ioCli=%u startHost=%llu seed=%u", (unsigned)inClientID, (unsigned)gIOClients,
               (unsigned long long)(gCtrl ? gCtrl->out_start_host : gFallbackStartHost),
               (unsigned)(gCtrl ? gCtrl->io_seed : (uint32_t)gFallbackSeed));
    }
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdStopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev, UInt32 inClientID) {
    (void)inDriver;
    if (inDev == kObjMicDevice) {
        pthread_mutex_lock(&gLock);
        if (gMicIOClients > 0u) gMicIOClients -= 1u;
        if (gMicIOClients == 0u) {
            if (gCtrl) {
                __atomic_store_n(&gCtrl->in_req_active, 0u, __ATOMIC_RELEASE);
            }
            if (gConn != IO_OBJECT_NULL) {
                IOConnectCallScalarMethod(gConn, PeridotAudioSelStopInput, NULL, 0u, NULL, NULL);
            }
            halLog("STOP_MIC cid=%u cyc=%u nz=%u pk=%u", (unsigned)inClientID,
                   (unsigned)atomic_load(&gInCycles),
                   (unsigned)atomic_load(&gInNzCycles), (unsigned)atomic_load(&gInPeak));
        }
        traceEvent(PeridotTraceOpStopIO, kAudioObjectPropertyScopeInput, kObjMicDevice, 0x73746f70u /* 'stop' */, gMicIOClients);
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNoError;
    }
    if (inDev != kObjDevice && inDev != kObjReceiverDevice) return kAudioHardwareBadObjectError;
    const bool isRcv = (inDev == kObjReceiverDevice);
    pthread_mutex_lock(&gLock);
    if (isRcv) {
        if (gRcvIOClients > 0u) gRcvIOClients -= 1u;
    } else {
        if (gIOClients > 0u) gIOClients -= 1u;
    }
    uint32_t totalOut = gIOClients + gRcvIOClients;
    if (totalOut == 0u && gConn != IO_OBJECT_NULL) {
        IOConnectCallScalarMethod(gConn, PeridotAudioSelStopOutput, NULL, 0u, NULL, NULL);
    }
    if (gDiag) gDiag->hal_stop_io_count += 1u;
    traceEvent(PeridotTraceOpStopIO, kAudioObjectPropertyScopeGlobal, inDev, 0x73746f70u /* 'stop' */, totalOut);
    atomic_store(&gFirstIoLogged, 1u);
    if (isRcv) {
        halLog("STOP_RCV cid=%u rcvCli=%u ioCli=%u cyc=%u nz=%u pk=%u vol=%.2f mut=%u bf=%u",
               (unsigned)inClientID, (unsigned)gRcvIOClients, (unsigned)gIOClients,
               (unsigned)atomic_load(&gSessCycles), (unsigned)atomic_load(&gSessNzCycles),
               (unsigned)atomic_load(&gSessPeak), gRcvVolScalar, (unsigned)gRcvMuteValue, (unsigned)gRcvBufferFrames);
    } else {
        halLog("STOP_IO cid=%u ioCli=%u cyc=%u nz=%u pk=%u vol=%.2f mut=%u bf=%u",
               (unsigned)inClientID, (unsigned)gIOClients,
               (unsigned)atomic_load(&gSessCycles), (unsigned)atomic_load(&gSessNzCycles),
               (unsigned)atomic_load(&gSessPeak), gVolumeScalar, (unsigned)gMuteValue, (unsigned)gBufferFrames);
    }
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdGetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                     UInt32 inClientID, Float64 *outSampleTime,
                                                     UInt64 *outHostTime, UInt64 *outSeed) {
    (void)inDriver; (void)inClientID;
    if ((inDev != kObjDevice && inDev != kObjMicDevice && inDev != kObjReceiverDevice) || !outSampleTime || !outHostTime || !outSeed) {
        return kAudioHardwareIllegalOperationError;
    }
    uint64_t now = mach_absolute_time();
    uint64_t startHost = (inDev == kObjMicDevice)
        ? (gMicStartHost ? gMicStartHost : now)
        : (gCtrl ? gCtrl->out_start_host : gFallbackStartHost);
    uint64_t hostHz = (gCtrl && gCtrl->host_clock_hz) ? gCtrl->host_clock_hz : 19200000ULL;
    uint64_t tpfQ32 = (inDev == kObjMicDevice && gMicSampleRate < 46000.0)
        ? ((hostHz << 32) / 44100ULL)
        : ((gCtrl && gCtrl->ticks_per_frame_q32) ? gCtrl->ticks_per_frame_q32 : ((hostHz << 32) / 48000ULL));
    uint64_t seed = (inDev == kObjMicDevice)
        ? gMicSeed
        : (gCtrl ? (uint64_t)gCtrl->io_seed : gFallbackSeed);

    uint64_t periodTicks = ((__uint128_t)kPeridotZtsPeriodFrames * (__uint128_t)tpfQ32) >> 32;
    if (periodTicks == 0ULL) periodTicks = 1ULL;

    uint64_t elapsed = (now >= startHost) ? (now - startHost) : 0ULL;
    uint64_t cycles = elapsed / periodTicks;
    *outSampleTime = (Float64)(cycles * (uint64_t)kPeridotZtsPeriodFrames);
    *outHostTime   = startHost + cycles * periodTicks;
    *outSeed       = seed;
    if (gDiag) gDiag->hal_zts_calls += 1u;
    uint32_t zc = atomic_fetch_add(&gZtsLogCnt, 1u);
    if (zc < 3u && atomic_load(&gFirstIoLogged) == 0u) {
        halLog("ZTS#%u cid=%u now=%llu stH=%llu outH=%llu samp=%.0f seed=%llu pT=%llu",
               zc, (unsigned)inClientID, (unsigned long long)now, (unsigned long long)startHost,
               (unsigned long long)(*outHostTime), *outSampleTime, (unsigned long long)seed, (unsigned long long)periodTicks);
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdWillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                      UInt32 inClientID, UInt32 inOpID,
                                                      Boolean *outWillDo, Boolean *outWillDoInPlace) {
    (void)inDriver; (void)inDev; (void)inClientID;
    if (!outWillDo || !outWillDoInPlace) return kAudioHardwareIllegalOperationError;
    if (inDev == kObjMicDevice) {
        *outWillDo = (inOpID == kAudioServerPlugInIOOperationReadInput);
        *outWillDoInPlace = true;
    } else if (inDev == kObjReceiverDevice) {
        *outWillDo = (inOpID == kAudioServerPlugInIOOperationWriteMix);
        *outWillDoInPlace = true;
    } else if (inOpID == kAudioServerPlugInIOOperationWriteMix ||
               inOpID == kAudioServerPlugInIOOperationReadInput) {
        *outWillDo = true;
        *outWillDoInPlace = true;
    } else {
        *outWillDo = false;
        *outWillDoInPlace = true;
    }
    uint32_t wc = atomic_fetch_add(&gWillDoLogCnt, 1u);
    if (wc < 14u && atomic_load(&gFirstIoLogged) == 0u) {
        char opS[5];
        fourccToStr(inOpID, opS);
        halLog("WILL_DO#%u cid=%u op='%s'(0x%x) -> %u", wc, (unsigned)inClientID, opS, (unsigned)inOpID, (unsigned)(*outWillDo));
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdBeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                     UInt32 inClientID, UInt32 inOpID, UInt32 inFrames,
                                                     const AudioServerPlugInIOCycleInfo *inInfo) {
    (void)inDriver; (void)inDev; (void)inClientID; (void)inOpID; (void)inFrames; (void)inInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                  AudioObjectID inStream, UInt32 inClientID, UInt32 inOpID,
                                                  UInt32 inFrames, const AudioServerPlugInIOCycleInfo *inInfo,
                                                  void *ioMainBuf, void *ioSecBuf) {
    (void)inDriver; (void)inDev; (void)inStream; (void)inClientID; (void)ioSecBuf;
    if (inOpID == kAudioServerPlugInIOOperationReadInput) {
        if (!ioMainBuf || inFrames == 0u) return kAudioHardwareNoError;
        Float32 *dst = (Float32 *)ioMainBuf;
        if (inDev != kObjMicDevice) {
            /* Speaker Telemetry stream stays zeroed and never triggers WCD9375 mic capture */
            memset(dst, 0, (size_t)inFrames * kPeridotInChannels * sizeof(Float32));
            return kAudioHardwareNoError;
        }
        if (!gInRing || !gCtrl) {
            memset(dst, 0, (size_t)inFrames * kPeridotMicChannels * sizeof(Float32));
            return kAudioHardwareNoError;
        }
        /* Zero-syscall RT trigger: workerLoop watches in_req_active & in_read_cycles */
        if (__atomic_load_n(&gCtrl->in_req_active, __ATOMIC_RELAXED) == 0u) {
            gInPrimed = 0u;
            gInReadCursor = __atomic_load_n(&gCtrl->in_write_frame, __ATOMIC_ACQUIRE);
            __atomic_store_n(&gCtrl->in_req_active, 1u, __ATOMIC_RELEASE);
        }
        __atomic_fetch_add(&gCtrl->in_read_cycles, 1u, __ATOMIC_RELAXED);
        const bool is44k = (gMicSampleRate < 46000.0);
        const uint64_t stepQ16 = (48000ULL << 16) / 44100ULL;
        const UInt32 needIn = is44k
            ? (UInt32)((gMicFracQ16 + (uint64_t)inFrames * stepQ16) >> 16) + 1u
            : inFrames;
        const uint64_t wr = __atomic_load_n(&gCtrl->in_write_frame, __ATOMIC_ACQUIRE);
        const uint64_t avail0 = (wr >= gInReadCursor) ? (wr - gInReadCursor) : 0ULL;
        if (!gInPrimed) {
            if (avail0 < (uint64_t)needIn + 240ULL) {
                memset(dst, 0, (size_t)inFrames * kPeridotMicChannels * sizeof(Float32));
                return kAudioHardwareNoError;
            }
            if (avail0 > (uint64_t)needIn + 960ULL) {
                gInReadCursor = wr - ((uint64_t)needIn + 480ULL);
                gMicFracQ16 = 0ULL;
            }
            gInPrimed = 1u;
        }
        uint64_t avail = (wr >= gInReadCursor) ? (wr - gInReadCursor) : 0ULL;
        if (avail > 4800ULL) {
            gInReadCursor = wr - ((uint64_t)needIn + 480ULL);
            gMicFracQ16 = 0ULL;
            avail = (wr >= gInReadCursor) ? (wr - gInReadCursor) : 0ULL;
        }
        uint32_t pk0 = 0u, pk1 = 0u, pk = 0u;
        UInt32 take = 0u;
        if (is44k) {
            uint64_t posQ16 = gMicFracQ16;
            for (UInt32 i = 0u; i < inFrames; ++i) {
                const uint64_t idx0 = posQ16 >> 16;
                if (idx0 >= avail) break;
                const uint64_t idx1 = (idx0 + 1ULL < avail) ? (idx0 + 1ULL) : idx0;
                const Float32 frac = (Float32)(posQ16 & 0xFFFFULL) * (1.0f / 65536.0f);
                const uint32_t r0 = (uint32_t)((gInReadCursor + idx0) & PERIDOT_AUDIO_IN_RING_MASK) * PERIDOT_AUDIO_IN_CHANNELS;
                const uint32_t r1 = (uint32_t)((gInReadCursor + idx1) & PERIDOT_AUDIO_IN_RING_MASK) * PERIDOT_AUDIO_IN_CHANNELS;
                const int16_t s0a = gInRing[r0 + 0u];
                const int16_t s0b = gInRing[r1 + 0u];
                const int16_t s1a = gInRing[r0 + 1u];
                const int16_t s1b = gInRing[r1 + 1u];
                const Float32 f0 = ((Float32)s0a + ((Float32)s0b - (Float32)s0a) * frac) * (1.0f / 32768.0f);
                const Float32 f1 = ((Float32)s1a + ((Float32)s1b - (Float32)s1a) * frac) * (1.0f / 32768.0f);
                const UInt32 base = i * kPeridotMicChannels;
                dst[base + 0u] = f0; /* 'imic' - Bottom Main Mic (AMIC1) */
                dst[base + 1u] = f1; /* 'smic' - Top NC Mic (AMIC3) */
                dst[base + 2u] = f1; /* 'fmic' - Top NC Mic (AMIC3) */
                dst[base + 3u] = f0; /* 'lmic' - Bottom Main Mic (AMIC1) */
                const uint32_t a0 = (uint32_t)(s0a < 0 ? -s0a : s0a);
                const uint32_t a1 = (uint32_t)(s1a < 0 ? -s1a : s1a);
                if (a0 > pk0) pk0 = a0;
                if (a1 > pk1) pk1 = a1;
                posQ16 += stepQ16;
                take += 1u;
            }
            const uint64_t consumed = posQ16 >> 16;
            gInReadCursor += (consumed <= avail) ? consumed : avail;
            gMicFracQ16 = (consumed <= avail) ? (posQ16 & 0xFFFFULL) : 0ULL;
        } else {
            take = (avail < (uint64_t)inFrames) ? (UInt32)avail : inFrames;
            for (UInt32 i = 0u; i < take; ++i) {
                const uint32_t r = (uint32_t)((gInReadCursor + i) & PERIDOT_AUDIO_IN_RING_MASK) * PERIDOT_AUDIO_IN_CHANNELS;
                const int16_t s0 = gInRing[r + 0u];
                const int16_t s1 = gInRing[r + 1u];
                const Float32 f0 = (Float32)s0 * (1.0f / 32768.0f);
                const Float32 f1 = (Float32)s1 * (1.0f / 32768.0f);
                const UInt32 base = i * kPeridotMicChannels;
                dst[base + 0u] = f0; /* 'imic' - Bottom Main Mic (AMIC1) */
                dst[base + 1u] = f1; /* 'smic' - Top NC Mic (AMIC3) */
                dst[base + 2u] = f1; /* 'fmic' - Top NC Mic (AMIC3) */
                dst[base + 3u] = f0; /* 'lmic' - Bottom Main Mic (AMIC1) */
                const uint32_t a0 = (uint32_t)(s0 < 0 ? -s0 : s0);
                const uint32_t a1 = (uint32_t)(s1 < 0 ? -s1 : s1);
                if (a0 > pk0) pk0 = a0;
                if (a1 > pk1) pk1 = a1;
            }
            gInReadCursor += take;
        }
        pk = (pk0 > pk1) ? pk0 : pk1;
        if (take < inFrames) {
            memset(dst + (size_t)take * kPeridotMicChannels, 0,
                   (size_t)(inFrames - take) * kPeridotMicChannels * sizeof(Float32));
        }
        if (gMicMuteValue != 0u || gMicVolumeDb <= -90.0f) {
            memset(dst, 0, (size_t)inFrames * kPeridotMicChannels * sizeof(Float32));
            pk = 0u;
        }
        __atomic_store_n(&gCtrl->in_read_frame, gInReadCursor, __ATOMIC_RELEASE);
        atomic_fetch_add(&gInCycles, 1u);
        if (pk > 0u) {
            atomic_fetch_add(&gInNzCycles, 1u);
            __atomic_fetch_add(&gCtrl->in_io_nonzero, 1u, __ATOMIC_RELAXED);
            const uint32_t prevPk = atomic_load(&gInPeak);
            if (pk > prevPk) atomic_store(&gInPeak, pk);
            if (pk > gCtrl->in_io_peak) gCtrl->in_io_peak = pk;
            if (pk1 > gCtrl->in_io_peak_ch1) gCtrl->in_io_peak_ch1 = pk1;
            const uint32_t lc = atomic_fetch_add(&gInLogCnt, 1u);
            if (lc < 6u) {
                halLog("DO_MIC#%u fr=%u av=%llu pk=%u/%u st=%u", lc, (unsigned)inFrames,
                       (unsigned long long)avail, (unsigned)pk0, (unsigned)pk1, (unsigned)gCtrl->in_state);
            }
        }
        return kAudioHardwareNoError;
    }
    if ((inDev != kObjDevice && inDev != kObjReceiverDevice) || inOpID != kAudioServerPlugInIOOperationWriteMix || !ioMainBuf || !inInfo || !gRing) {
        return kAudioHardwareNoError;
    }
    const bool isRcvOut = (inDev == kObjReceiverDevice);
    const Float32 *src = (const Float32 *)ioMainBuf;
    uint64_t startFrame = (uint64_t)inInfo->mOutputTime.mSampleTime;
    float gain = isRcvOut
        ? (gRcvMuteValue ? 0.0f : (scalarToGain(gRcvVolScalar) * 0.5f))
        : (gMuteValue ? 0.0f : scalarToGain(gVolumeScalar));
    uint32_t peak = 0u, pkL = 0u, pkR = 0u;
    int64_t dotLR = 0;
    int anyNz = 0;

    /* PERIDOT_F516_AUDIO_CLKDOM_DECLICK: fade out tail and fade in head only across short ring gaps (1..512 frames) */
    uint32_t gapFadeIn = 0u;
    if (gWaveHasPrev && startFrame > gWavePrevEnd) {
        uint64_t gapDf = startFrame - gWavePrevEnd;
        if (gapDf <= 512ULL) {
            uint32_t fadeOut = (gapDf < 32ULL) ? (uint32_t)gapDf : 32u;
            for (uint32_t k = 0u; k < fadeOut; ++k) {
                uint32_t fi = (uint32_t)((gWavePrevEnd + (uint64_t)k) & PERIDOT_AUDIO_RING_MASK) * PERIDOT_AUDIO_CHANNELS;
                int32_t num = (int32_t)(fadeOut - 1u - k);
                gRing[fi]      = (int16_t)(((int32_t)gWaveLastL * num) / (int32_t)fadeOut);
                gRing[fi + 1u] = (int16_t)(((int32_t)gWaveLastR * num) / (int32_t)fadeOut);
            }
            gapFadeIn = (inFrames < 32u) ? (uint32_t)inFrames : 32u;
        }
    }

    /* f291 transparent soft-limiter: bit-exact linear for |x|<=0.85, smooth ceiling 0.99 (prevents float>1.0 clip) */
    const float kKnee = 0.85f;
    const float kSpan = 0.14f;
    for (UInt32 i = 0; i < inFrames; ++i) {
        uint32_t dstIdx = (uint32_t)((startFrame + i) & PERIDOT_AUDIO_RING_MASK) * PERIDOT_AUDIO_CHANNELS;
        float yl = src[i * 2u] * gain;
        float yr = src[i * 2u + 1u] * gain;
        if (i < gapFadeIn) {
            float env = (float)(i + 1u) / (float)gapFadeIn;
            yl *= env;
            yr *= env;
        }
        float axl = (yl < 0.0f) ? -yl : yl;
        if (axl > kKnee) {
            float d = axl - kKnee;
            float c = kKnee + kSpan * (d / (d + kSpan));
            yl = (yl < 0.0f) ? -c : c;
        }
        float axr = (yr < 0.0f) ? -yr : yr;
        if (axr > kKnee) {
            float d = axr - kKnee;
            float c = kKnee + kSpan * (d / (d + kSpan));
            yr = (yr < 0.0f) ? -c : c;
        }
        float fl = yl * 32767.0f;
        float fr = yr * 32767.0f;
        if (fl > 32767.0f) fl = 32767.0f; else if (fl < -32768.0f) fl = -32768.0f;
        if (fr > 32767.0f) fr = 32767.0f; else if (fr < -32768.0f) fr = -32768.0f;
        int16_t sl = (int16_t)fl;
        int16_t sr = (int16_t)fr;
        gRing[dstIdx]      = sl;
        gRing[dstIdx + 1u] = sr;
        if (i + 1u == inFrames) {
            gWaveLastL = sl;
            gWaveLastR = sr;
        }
        uint32_t al = (uint32_t)(sl < 0 ? -sl : sl);
        uint32_t ar = (uint32_t)(sr < 0 ? -sr : sr);
        if (al > pkL) pkL = al;
        if (ar > pkR) pkR = ar;
        dotLR += (int64_t)sl * (int64_t)sr;
        uint32_t m = al > ar ? al : ar;
        if (m) {
            anyNz = 1;
            if (m > peak) peak = m;
        }
    }


    atomic_fetch_add(&gSessCycles, 1u);
    if (anyNz) {
        atomic_fetch_add(&gSessNzCycles, 1u);
        uint32_t curPk = atomic_load(&gSessPeak);
        if (peak > curPk) atomic_store(&gSessPeak, peak);
    }
    if (gCtrl) {
        if (__atomic_load_n(&gCtrl->out_first_write_frame, __ATOMIC_RELAXED) == UINT64_MAX) {
            __atomic_store_n(&gCtrl->out_first_write_frame, startFrame, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&gCtrl->out_write_frame, startFrame + inFrames, __ATOMIC_RELEASE);
    }
    const int firstDone = (atomic_load(&gFirstIoLogged) != 0u);
    uint32_t dc = atomic_fetch_add(&gDoIoLogCnt, 1u);
    if (gWaveHasPrev) {
        if (startFrame > gWavePrevEnd) {
            uint64_t df = startFrame - gWavePrevEnd;
            gWaveWinGap += 1u;
            gWaveWinGapF += (df > 999999ULL) ? 999999u : (uint32_t)df;
        } else if (startFrame < gWavePrevEnd) {
            gWaveWinOvlp += 1u;
        }
    }
    gWavePrevEnd = startFrame + (uint64_t)inFrames;
    gWaveHasPrev = 1u;
    if (anyNz) {
        gWaveWinNz += 1u;
        gWaveWinZRun = 0u;
        if (peak > gWaveWinPk) gWaveWinPk = peak;
    } else {
        gWaveWinZRun += 1u;
        if (gWaveWinZRun > gWaveWinMaxZRun) gWaveWinMaxZRun = gWaveWinZRun;
    }
    if ((gWaveWinCnt & 1u) == 0u) {
        gWavePairPk = peak;
    } else {
        uint32_t bp = (peak > gWavePairPk) ? peak : gWavePairPk;
        char ch = (bp == 0u) ? '.' : ((bp < 64u) ? '_' : ((bp < 512u) ? 'o' : '#'));
        gWaveBar[(gWaveWinCnt >> 1u) & 31u] = ch;
    }
    gWaveWinCnt += 1u;
    if (gWaveWinCnt >= 64u) {
        if ((gWaveWinNz > 0u || gWaveWinGap > 0u || gWaveWinOvlp > 0u) && gWaveLogs < 24u) {
            gWaveBar[32] = '\0';
            halLog("IO_WAVE d=%u c=%u fr=%u gap=%u/%u ovlp=%u nz=%u zR=%u pk=%u bar=%s",
                   (unsigned)inDev, (unsigned)dc, (unsigned)inFrames,
                   (unsigned)gWaveWinGap, (unsigned)gWaveWinGapF, (unsigned)gWaveWinOvlp,
                   (unsigned)gWaveWinNz, (unsigned)gWaveWinMaxZRun, (unsigned)gWaveWinPk, gWaveBar);
            gWaveLogs += 1u;
        }
        gWaveWinCnt = 0u;
        gWaveWinNz = 0u;
        gWaveWinZRun = 0u;
        gWaveWinMaxZRun = 0u;
        gWaveWinGap = 0u;
        gWaveWinGapF = 0u;
        gWaveWinOvlp = 0u;
        gWaveWinPk = 0u;
        gWavePairPk = 0u;
        memset(gWaveBar, '.', 32u);
        gWaveBar[32] = '\0';
    }
    if (!firstDone && dc < 5u) {
        halLog("DO_IO#%u frames=%u samp=%llu nz=%d pk=%u gain=%.2f", dc, (unsigned)inFrames,
               (unsigned long long)startFrame, anyNz, (unsigned)peak, gain);
    }
    if (anyNz) {
        uint32_t nc = atomic_fetch_add(&gNzLogCnt, 1u);
        if (!firstDone && (nc < 8u || (peak >= 1000u && nc < 20u && (nc & 3u) == 0u))) {
            char corr = (dotLR > 0) ? '+' : ((dotLR < 0) ? '-' : '0');
            uint32_t baseIdx = (uint32_t)(startFrame & PERIDOT_AUDIO_RING_MASK) * PERIDOT_AUDIO_CHANNELS;
            uint32_t i1 = (uint32_t)((startFrame + 1u) & PERIDOT_AUDIO_RING_MASK) * PERIDOT_AUDIO_CHANNELS;
            uint32_t i2 = (uint32_t)((startFrame + 2u) & PERIDOT_AUDIO_RING_MASK) * PERIDOT_AUDIO_CHANNELS;
            halLog("DO_NZ#%u cyc=%u pkL=%u pkR=%u corr=%c s=[%d,%d|%d,%d|%d,%d]",
                   nc, dc, (unsigned)pkL, (unsigned)pkR, corr,
                   (int)gRing[baseIdx], (int)gRing[baseIdx+1u],
                   (int)gRing[i1], (int)gRing[i1+1u],
                   (int)gRing[i2], (int)gRing[i2+1u]);
        }
    }
    if (gDiag) {
        if (gDiag->hal_io_cycles == 0u) {
            traceEvent(PeridotTraceOpStartIO, kAudioObjectPropertyScopeOutput, inDev, 0x77727478u /* 'wrtx' */, inFrames);
        }
        gDiag->hal_io_cycles += 1u;
        gDiag->hal_io_frames += inFrames;
        if (anyNz) {
            if (gDiag->hal_io_nonzero == 0u) {
                traceEvent(PeridotTraceOpStartIO, kAudioObjectPropertyScopeOutput, inDev, 0x77746e7au /* 'wtnz' */, peak);
            }
            gDiag->hal_io_nonzero += 1u;
            if (peak > gDiag->hal_io_peak) gDiag->hal_io_peak = peak;
        }
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE pdEndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDev,
                                                   UInt32 inClientID, UInt32 inOpID, UInt32 inFrames,
                                                   const AudioServerPlugInIOCycleInfo *inInfo) {
    (void)inDriver; (void)inDev; (void)inClientID; (void)inOpID; (void)inFrames; (void)inInfo;
    return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    pdQueryInterface,
    pdAddRef,
    pdRelease,
    pdInitialize,
    pdCreateDevice,
    pdDestroyDevice,
    pdAddDeviceClient,
    pdRemoveDeviceClient,
    pdPerformConfigChange,
    pdAbortConfigChange,
    pdHasProperty,
    pdIsPropertySettable,
    pdGetPropertyDataSize,
    pdGetPropertyData,
    pdSetPropertyData,
    pdStartIO,
    pdStopIO,
    pdGetZeroTimeStamp,
    pdWillDoIOOperation,
    pdBeginIOOperation,
    pdDoIOOperation,
    pdEndIOOperation,
};

__attribute__((visibility("default")))
void *PeridotAudioFactory(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (inRequestedTypeUUID && CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return &gDriverInterfacePtr;
    }
    return NULL;
}
