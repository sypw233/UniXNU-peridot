// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone QSH/ADSP Sensor IOHIDDevice bridge for Peridot (SM8635).
// Extracted strictly from CheeseMashiro-UniXNU-peridot kits/peridot/PeridotHidInput.cpp
// (sensor descriptors, report encoders, lock-free seqlock sink & 6-Axis Mahony thread L1872-2185).
//
// STRICT ISOLATION:
//   - Zero touch digitizer code, zero consumer button/SPMI code, zero HUD code.
//   - Distinct class name (PeridotSensorHid) and late-init symbol
//     (__GLOBAL__sub_I_PeridotSensorHid.cpp) so it coexists safely with
//     drivers/ShengHidInput/NativeHidInput.cpp and package/HidInputProbe.cpp.
//   - Does NOT touch TouchBoard.h, TouchProbe.cpp, HidInputProbe.cpp, or NativeHidInput.cpp.

#include "OriginalHidDeviceABI.h"
#include "PeridotSensorHid.h"
#include "PeridotSensor.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSKextLib.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

#include "UkeClassRegistration.h"

#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_sensor_hid_static_init(void) __asm__("__GLOBAL__sub_I_PeridotSensorHid.cpp");
extern "C" int sns_hid_snprintf(char *, size_t, const char *, ...) __asm("_snprintf");
extern "C" void peridot_sensor_set_hid_sink(peridot_sensor_hid_sink_t sink, void *ctx) __attribute__((weak_import));
extern "C" void peridot_power_note_orient_change(void) __attribute__((weak_import));
extern "C" volatile uint32_t peridot_display_off __attribute__((weak_import));
/* Counts preModLoad calls that found sKextLock held by another thread; defined
 * in the kernel by UniXNU/patches/xnu-12377/native-modload-lock-order.patch. */
extern "C" volatile uint32_t native_modload_kext_waits __attribute__((weak_import));

extern "C" {
volatile uint32_t peridot_sns_hid_stage = 0;
volatile int32_t  peridot_sns_hid_load_status = -1;
volatile uint32_t peridot_sns_hid_pers_ok = 0;
volatile uint32_t peridot_sns_hid_parent_is_res = 0;
volatile uint32_t peridot_sns_hid_desc_calls = 0;
volatile uint32_t peridot_sns_hid_substage = 0;
volatile int32_t  peridot_sns_hid_waits = -1;
volatile int32_t  peridot_sns_hid_match_ok = -1;
volatile uint32_t peridot_sns_hid_match_ms = 0;

volatile uint32_t native_hid_as_ok = 0;
volatile uint32_t native_hid_gs_ok = 0;
volatile uint32_t native_hid_os_ok = 0;
volatile uint32_t native_hid_dm_ok = 0;
volatile uint32_t native_hid_prx_ok = 0;
volatile uint32_t native_hid_als_ok = 0;

volatile uint32_t native_hid_as_evdrv = 0;
volatile uint32_t native_hid_gs_evdrv = 0;
volatile uint32_t native_hid_os_evdrv = 0;
volatile uint32_t native_hid_dm_evdrv = 0;
volatile uint32_t native_hid_prx_evdrv = 0;
volatile uint32_t native_hid_als_evdrv = 0;

volatile uint32_t native_hid_as_open = 0;
volatile uint32_t native_hid_gs_open = 0;
volatile uint32_t native_hid_os_open = 0;
volatile uint32_t native_hid_dm_open = 0;
volatile uint32_t native_hid_prx_open = 0;
volatile uint32_t native_hid_als_open = 0;

volatile uint32_t native_hid_accel_reports = 0;
volatile uint32_t native_hid_gyro_reports = 0;
volatile uint32_t native_hid_orient_reports = 0;
volatile uint32_t native_hid_dm_reports = 0;
volatile uint32_t native_hid_prx_reports = 0;
volatile uint32_t native_hid_als_reports = 0;
volatile uint32_t native_hid_prx_ev_dispatched = 0;
volatile uint32_t native_hid_als_ev_dispatched = 0;

volatile int32_t  native_hid_last_ahr = 0;
volatile int32_t  native_hid_last_ghr = 0;
volatile int32_t  native_hid_last_ohr = 0;
volatile int32_t  native_hid_last_dmhr = 0;
volatile int32_t  native_hid_last_prxhr = 0;
volatile int32_t  native_hid_last_alshr = 0;

volatile int32_t  native_hid_last_ax = 0;
volatile int32_t  native_hid_last_ay = 0;
volatile int32_t  native_hid_last_az = 0;
volatile int32_t  native_hid_last_gx = 0;
volatile int32_t  native_hid_last_gy = 0;
volatile int32_t  native_hid_last_gz = 0;

volatile uint32_t native_hid_cur_orient = 0;
volatile uint32_t native_hid_orient_changes = 0;
volatile uint32_t native_hid_orient_ts_lo = 0;
volatile uint32_t native_hid_os_ri = 0;
volatile uint32_t native_hid_os_bi = 0;

volatile int32_t  native_hid_dm_qx_m = 0;
volatile int32_t  native_hid_dm_qy_m = 0;
volatile int32_t  native_hid_dm_qz_m = 0;
volatile int32_t  native_hid_dm_qw_m = 0;

volatile uint32_t native_hid_cur_lux = 0;
volatile uint32_t native_hid_als_ch0 = 0;
volatile uint32_t native_hid_als_ch1 = 0;
volatile uint32_t native_hid_prx_mode = 0;
volatile uint32_t native_hid_prx_sp_cnt = 0;
volatile uint32_t native_hid_cur_prox = 0;
volatile uint32_t native_hid_prx_reason = 0;
}

namespace {

// PERIDOT_F351_SENSOR_MOTION: Apple SPU Accelerometer (0xFF00/0x03, Report ID 3, 7 B in milli-g).
static const uint8_t gAccelDesc[] = {
    0x06, 0x00, 0xFF,       // Usage Page (0xFF00, AppleVendor)
    0x09, 0x03,             // Usage (0x03, Apple SPU Accelerometer)
    0xA1, 0x01,             // Collection (Application)
    0x85, 0x03,             //   Report ID (3)
    0x05, 0x20,             //   Usage Page (Sensor)
    0x16, 0x80, 0xC1,       //   Logical Min (-16000)
    0x26, 0x80, 0x3E,       //   Logical Max (+16000)
    0x36, 0x80, 0xC1,       //   Physical Min (-16000)
    0x46, 0x80, 0x3E,       //   Physical Max (+16000)
    0x55, 0x0D,             //   Unit Exponent (-3 => 10^-3 g)
    0x65, 0x00,             //   Unit (None => HUTRR39b default g)
    0x75, 0x10,             //   Report Size (16)
    0x95, 0x03,             //   Report Count (3)
    0x0A, 0x53, 0x04,       //   Usage (Acceleration Axis X)
    0x0A, 0x54, 0x04,       //   Usage (Acceleration Axis Y)
    0x0A, 0x55, 0x04,       //   Usage (Acceleration Axis Z)
    0x81, 0x02,             //   Input (Data,Var,Abs)
    0xC0,                   // End Collection
};

// PERIDOT_F351_SENSOR_MOTION: Apple SPU Gyroscope (0xFF00/0x09, Report ID 4, 13 B in milli-deg/s).
static const uint8_t gGyroDesc[] = {
    0x06, 0x00, 0xFF,       // Usage Page (0xFF00, AppleVendor)
    0x09, 0x09,             // Usage (0x09, Apple SPU Gyroscope)
    0xA1, 0x01,             // Collection (Application)
    0x85, 0x04,             //   Report ID (4)
    0x05, 0x20,             //   Usage Page (Sensor)
    0x17, 0x80, 0x7B, 0xE1, 0xFF, //   Logical Min (-2000000)
    0x27, 0x80, 0x84, 0x1E, 0x00, //   Logical Max (+2000000)
    0x37, 0x80, 0x7B, 0xE1, 0xFF, //   Physical Min (-2000000)
    0x47, 0x80, 0x84, 0x1E, 0x00, //   Physical Max (+2000000)
    0x55, 0x0D,             //   Unit Exponent (-3 => 10^-3 deg/s)
    0x65, 0x00,             //   Unit (None => HUTRR39b default deg/s)
    0x75, 0x20,             //   Report Size (32)
    0x95, 0x03,             //   Report Count (3)
    0x0A, 0x57, 0x04,       //   Usage (Angular Velocity Axis X)
    0x0A, 0x58, 0x04,       //   Usage (Angular Velocity Axis Y)
    0x0A, 0x59, 0x04,       //   Usage (Angular Velocity Axis Z)
    0x81, 0x02,             //   Input (Data,Var,Abs)
    0xC0,                   // End Collection
};

// PERIDOT_F351/F352: Device Orientation (0x20/0x8A, Report ID 5, 10 B = mask + le64 mono_ts).
static const uint8_t gOrientDesc[] = {
    0x05, 0x20,             // Usage Page (Sensor)
    0x09, 0x8A,             // Usage (Orientation: Device Orientation)
    0xA1, 0x01,             // Collection (Application)
    0x85, 0x05,             //   Report ID (5)
    0x06, 0x0C, 0xFF,       //   Usage Page (0xFF0C, AppleVendorSensor)
    0x19, 0x64,             //   Usage Minimum (0x64 = Unknown)
    0x29, 0x6A,             //   Usage Maximum (0x6A = FaceDown)
    0x15, 0x00,             //   Logical Min (0)
    0x25, 0x01,             //   Logical Max (1)
    0x75, 0x01,             //   Report Size (1)
    0x95, 0x07,             //   Report Count (7)
    0x81, 0x02,             //   Input (Data,Var,Abs)
    0x95, 0x01,             //   Report Count (1) padding
    0x81, 0x03,             //   Input (Const,Var,Abs)
    0x06, 0x00, 0xFF,       //   Usage Page (0xFF00, kHIDPage_AppleVendor)
    0x09, 0x23,             //   Usage (0x0023, kHIDUsage_AppleVendor_Message)
    0xA1, 0x00,             //   Collection (Physical)
    0x06, 0x15, 0xFF,       //     Usage Page (0xFF15, AppleVendorSensorTimestamp)
    0x09, 0x02,             //     Usage (0x0002, AOO Timestamp)
    0x15, 0x00,             //     Logical Min (0)
    0x26, 0xFF, 0x00,       //     Logical Max (255)
    0x75, 0x08,             //     Report Size (8)
    0x95, 0x08,             //     Report Count (8 -> 64-bit / 8-byte OSData)
    0x81, 0x02,             //     Input (Data,Var,Abs)
    0xC0,                   //   End Collection
    0xC0,                   // End Collection
};

// PERIDOT_F359_SPU_DEVMOTION6: 6-Axis DeviceMotion (0xFF0C/0x05, Report ID 6, 61 B).
static const uint8_t gDevMotionDesc[] = {
    0x06, 0x0C, 0xFF,       // Usage Page (0xFF0C, AppleVendorSensor)
    0x09, 0x05,             // Usage (0x05, Apple SPU 6-Axis DeviceMotion)
    0xA1, 0x01,             // Collection (Application)
    0x85, 0x06,             //   Report ID (6)
    0x06, 0x00, 0xFF,       //   Usage Page (0xFF00, kHIDPage_AppleVendor)
    0x09, 0x23,             //   Usage (0x0023, kHIDUsage_AppleVendor_Message)
    0xA1, 0x00,             //   Collection (Physical)
    0x06, 0x0C, 0xFF,       //     Usage Page (0xFF0C, AppleVendorSensor)
    0x09, 0x05,             //     Usage (0x05, 6-Axis DeviceMotion payload)
    0x15, 0x00,             //     Logical Min (0)
    0x26, 0xFF, 0x00,       //     Logical Max (255)
    0x75, 0x08,             //     Report Size (8)
    0x95, 0x3C,             //     Report Count (60 bytes)
    0x81, 0x02,             //     Input (Data,Var,Abs)
    0xC0,                   //   End Collection
    0xC0,                   // End Collection
};

// PERIDOT_F528_ALS_PROX_HID: Proximity (0xFF00/0x08, Report ID 7, 33 B).
static const uint8_t gProxDesc[] = {
    0x06, 0x00, 0xFF,       // Usage Page (0xFF00, AppleVendor)
    0x09, 0x08,             // Usage (0x08, AppleVendor Proximity)
    0xA1, 0x01,             // Collection (Application)
    0x85, 0x07,             //   Report ID (7)
    0x06, 0x00, 0xFF,       //   Usage Page (0xFF00, kHIDPage_AppleVendor)
    0x09, 0x23,             //   Usage (0x0023, kHIDUsage_AppleVendor_Message)
    0xA1, 0x00,             //   Collection (Physical)
    0x06, 0x00, 0xFF,       //     Usage Page (0xFF00, AppleVendor)
    0x09, 0x08,             //     Usage (0x08, Proximity Event Payload)
    0x15, 0x00,             //     Logical Min (0)
    0x26, 0xFF, 0x00,       //     Logical Max (255)
    0x75, 0x08,             //     Report Size (8)
    0x95, 0x20,             //     Report Count (32 bytes => IOHIDEvent _capacity >= 64 B)
    0x81, 0x02,             //     Input (Data,Var,Abs)
    0xC0,                   //   End Collection
    0xC0,                   // End Collection
};

// PERIDOT_F528_ALS_PROX_HID: Ambient Light Sensor (0xFF00/0x04, Report ID 8, 65 B).
static const uint8_t gAlsDesc[] = {
    0x06, 0x00, 0xFF,       // Usage Page (0xFF00, AppleVendor)
    0x09, 0x04,             // Usage (0x04, AppleVendor AmbientLightSensor)
    0xA1, 0x01,             // Collection (Application)
    0x85, 0x08,             //   Report ID (8)
    0x06, 0x00, 0xFF,       //   Usage Page (0xFF00, kHIDPage_AppleVendor)
    0x09, 0x23,             //   Usage (0x0023, kHIDUsage_AppleVendor_Message)
    0xA1, 0x00,             //   Collection (Physical)
    0x06, 0x00, 0xFF,       //     Usage Page (0xFF00, AppleVendor)
    0x09, 0x04,             //     Usage (0x04, ALS Event Payload)
    0x15, 0x00,             //     Logical Min (0)
    0x26, 0xFF, 0x00,       //     Logical Max (255)
    0x75, 0x08,             //     Report Size (8)
    0x95, 0x40,             //     Report Count (64 bytes => IOHIDEvent _capacity >= 96 B)
    0x81, 0x02,             //     Input (Data,Var,Abs)
    0xC0,                   //   End Collection
    0xC0,                   // End Collection
};

enum : uint32_t {
    kAccelReportBytes     = 7u,
    kGyroReportBytes      = 13u,
    kOrientReportBytes    = 10u,
    kDevMotionReportBytes = 61u,
    kProxReportBytes      = 33u,
    kAlsReportBytes       = 65u,
    kMaxSnsReportBytes    = 65u,
};

// Pure-integer IEEE-754 double bit encoder (zero FP/NEON registers in XNU kernel).
static inline uint64_t peridotU32ToF64Bits(uint32_t v) {
    if (v == 0u) return 0ULL;
    const int msb = 31 - __builtin_clz(v);
    const uint64_t exp = (uint64_t)(msb + 1023);
    const uint64_t frac = ((uint64_t)v ^ (1ULL << msb)) << (52 - msb);
    return (exp << 52) | frac;
}

// Pure-integer (zero FP/NEON register) Q24 fixed-point math for 6-Axis Mahony attitude fusion.
static inline uint64_t peridotIsqrt64(uint64_t n) {
    if (n == 0u) return 0u;
    uint64_t x = 1ULL << ((63 - __builtin_clzll(n)) / 2 + 1);
    for (int i = 0; i < 8; ++i) {
        uint64_t nx = (x + n / x) >> 1;
        if (nx >= x) break;
        x = nx;
    }
    return x;
}

static inline uint32_t peridotQ24ToF32Bits(int64_t val) {
    if (val == 0) return 0u;
    uint32_t sign = 0u;
    uint64_t u = (val < 0) ? (uint64_t)(-val) : (uint64_t)val;
    if (val < 0) sign = 0x80000000u;
    int msb = 63 - __builtin_clzll(u);
    int exp = (msb - 24) + 127;
    if (exp <= 0) return 0u;
    if (exp >= 255) return sign | 0x7f800000u;
    uint32_t mant = 0u;
    if (msb >= 23) {
        mant = (uint32_t)((u >> (msb - 23)) & 0x7fffffULL);
    } else {
        mant = (uint32_t)((u << (23 - msb)) & 0x7fffffULL);
    }
    return sign | ((uint32_t)exp << 23) | mant;
}

static inline void peridotPutLe32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)((v >> 8) & 0xffu);
    dst[2] = (uint8_t)((v >> 16) & 0xffu);
    dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

struct SensorSeqSlot {
    volatile uint32_t seq;
    volatile int32_t  x;
    volatile int32_t  y;
    volatile int32_t  z;
};

static SensorSeqSlot gSnsLatestAccel = { 0, 0, 0, 0 };
static SensorSeqSlot gSnsLatestGyro  = { 0, 0, 0, 0 };
static SensorSeqSlot gSnsLatestAls   = { 0, 0, 0, 0 };
static SensorSeqSlot gSnsLatestProx  = { 0, 0, 0, 0 };
static uint32_t      gSnsWakeToken   = 0;

// Sensor-only IOHIDEventDriver vtable wrapper for ALS (type 12) and Proximity (type 14)
// in-place event conversion. Never installed on the touch digitizer event driver.
namespace sns_event_hook {
enum { kSlots = 256, kDispatch = 198, kGetType = 18, kSlotSetProperties = 44u };
using DispatchFn = void (*)(IOService *, OSObject *, IOOptionBits);
using SetPropertiesFn = IOReturn (*)(IOService *, OSObject *);
static DispatchFn originalDispatch = nullptr;
static SetPropertiesFn originalSetProperties = nullptr;
static void **gWrappedTable = nullptr;
static void **gOrigTable = nullptr;
static IOService *gAlsEventDriver = nullptr;
static IOService *gProxEventDriver = nullptr;

#if __has_feature(ptrauth_calls)
enum : uint16_t {
    kDivSetProperties  = 0x7c85,
    kDivDispatch       = 0x1134,
    kDivGetType        = 0x8758,
    kVptrDiscriminator = 0xcda1
};

static void **vtableOf(void *object) {
    return reinterpret_cast<void **>(
        ptrauth_auth_data(*reinterpret_cast<void **>(object),
                          ptrauth_key_process_independent_data,
                          ptrauth_blend_discriminator(object, kVptrDiscriminator)));
}

template <typename R, typename... A>
static R call(void *object, unsigned slot, uint16_t diversity, A... args) {
    using Fn = R (*)(void *, A...);
    void **entry = vtableOf(object) + slot;
    void *fn = ptrauth_auth_and_resign(
        *entry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(entry, diversity),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(fn)(object, args...);
}

static const uint16_t kSlotDiversity[] = {
    0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
    0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
    0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
    0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
    0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
    0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
    0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
    0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
    0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
    0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
    0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
    0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
    0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
    0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
    0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
    0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
    0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
    0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
    0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots = sizeof(kSlotDiversity) / sizeof(kSlotDiversity[0]);
static_assert(kDriverSlots == 220 && kDriverSlots > kDispatch && kDriverSlots <= kSlots, "IOHIDEventDriver slot table mismatch");
#else
enum : uint16_t { kDivGetType = 0 };
template <typename R, typename... A>
static R call(void *object, unsigned slot, uint16_t, A... args) {
    return reinterpret_cast<R (*)(void *, A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object, args...);
}
#endif

static void dispatch(IOService *self, OSObject *event, IOOptionBits options) {
    if (event && self == __atomic_load_n(&gAlsEventDriver, __ATOMIC_ACQUIRE) &&
        call<uint32_t, IOOptionBits>(event, kGetType, kDivGetType, 0) == 1u) {
        uint8_t *evBytes = reinterpret_cast<uint8_t *>(event);
        uint8_t *dataPtr = *reinterpret_cast<uint8_t **>(evBytes + 16u);
        const size_t cap = *reinterpret_cast<size_t *>(evBytes + 40u);
        if (dataPtr && cap >= 80u) {
            const uint32_t lux = __atomic_load_n(&native_hid_cur_lux, __ATOMIC_RELAXED);
            const uint32_t ch0 = __atomic_load_n(&native_hid_als_ch0, __ATOMIC_RELAXED);
            const uint32_t ch1 = __atomic_load_n(&native_hid_als_ch1, __ATOMIC_RELAXED);
            const uint64_t f64 = peridotU32ToF64Bits(lux);
            *reinterpret_cast<uint64_t *>(evBytes + 64u) = 0x1000ULL; // (1ULL << 12)
            *reinterpret_cast<uint32_t *>(evBytes + 72u) = 0u;
            bzero(dataPtr, 80u);
            *reinterpret_cast<uint32_t *>(dataPtr + 0u)  = 80u;
            *reinterpret_cast<uint32_t *>(dataPtr + 4u)  = 12u; // kIOHIDEventTypeAmbientLightSensor
            *reinterpret_cast<uint32_t *>(dataPtr + 16u) = lux;
            *reinterpret_cast<uint32_t *>(dataPtr + 20u) = ch0;
            *reinterpret_cast<uint32_t *>(dataPtr + 24u) = ch1;
            *reinterpret_cast<uint64_t *>(dataPtr + 64u) = f64;
            *reinterpret_cast<uint64_t *>(dataPtr + 72u) = f64;
            __atomic_fetch_add(&native_hid_als_ev_dispatched, 1u, __ATOMIC_RELAXED);
        }
    } else if (event && self == __atomic_load_n(&gProxEventDriver, __ATOMIC_ACQUIRE) &&
               call<uint32_t, IOOptionBits>(event, kGetType, kDivGetType, 0) == 1u) {
        uint8_t *evBytes = reinterpret_cast<uint8_t *>(event);
        uint8_t *dataPtr = *reinterpret_cast<uint8_t **>(evBytes + 16u);
        const size_t cap = *reinterpret_cast<size_t *>(evBytes + 40u);
        if (dataPtr && cap >= 24u) {
            const bool near = (__atomic_load_n(&native_hid_cur_prox, __ATOMIC_ACQUIRE) != 0u);
            *reinterpret_cast<uint64_t *>(evBytes + 64u) = 0x4000ULL; // (1ULL << 14)
            *reinterpret_cast<uint32_t *>(evBytes + 72u) = 0u;
            bzero(dataPtr, 24u);
            *reinterpret_cast<uint32_t *>(dataPtr + 0u)  = 24u;
            *reinterpret_cast<uint32_t *>(dataPtr + 4u)  = 14u; // kIOHIDEventTypeProximity
            *reinterpret_cast<uint16_t *>(dataPtr + 16u) = near ? 0x0040u : 0x0000u;
            *reinterpret_cast<uint32_t *>(dataPtr + 20u) = near ? 100u : 1000u;
            __atomic_fetch_add(&native_hid_prx_ev_dispatched, 1u, __ATOMIC_RELAXED);
        }
    }
    originalDispatch(self, event, options);
}

static IOReturn setProperties(IOService *self, OSObject *properties) {
    if (self && self == __atomic_load_n(&gProxEventDriver, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&native_hid_prx_sp_cnt, 1u, __ATOMIC_RELAXED);
        if (OSDictionary *dict = OSDynamicCast(OSDictionary, properties)) {
            OSObject *dmObj = dict->getObject("DetectionMode");
            if (!dmObj) dmObj = dict->getObject("ProxDetectionMode");
            if (!dmObj) dmObj = dict->getObject("ProximityDetectionMode");
            if (OSNumber *n = OSDynamicCast(OSNumber, dmObj)) {
                __atomic_store_n(&native_hid_prx_mode, n->unsigned32BitValue(), __ATOMIC_RELEASE);
                self->setProperty("DetectionMode", n);
                if (originalSetProperties) (void)originalSetProperties(self, properties);
                return kIOReturnSuccess;
            }
        }
    }
    return originalSetProperties ? originalSetProperties(self, properties) : kIOReturnUnsupported;
}

static void installOnDriver(IOService *driver, uint32_t roleTag) {
    if (!driver || (roleTag != 1u && roleTag != 2u)) return;
    static volatile int lockFlag = 0;
    while (__atomic_exchange_n(&lockFlag, 1, __ATOMIC_ACQ_REL)) { IOSleep(1); }
#if __has_feature(ptrauth_calls)
    const OSMetaClass *meta = driver->getMetaClass();
    const char *name = meta ? meta->getClassName() : nullptr;
    if (!name || (strcmp(name, "IOHIDEventDriver") && strcmp(name, "AppleUserHIDEventService"))) {
        __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE);
        return;
    }
    void **table = vtableOf(driver);
    if (table == gWrappedTable && gWrappedTable != nullptr) {
        if (roleTag == 1u) __atomic_store_n(&gAlsEventDriver, driver, __ATOMIC_RELEASE);
        else __atomic_store_n(&gProxEventDriver, driver, __ATOMIC_RELEASE);
        __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE);
        return;
    }
    if (!gWrappedTable) {
        if (kSlotDiversity[kDispatch] != kDivDispatch ||
            kSlotDiversity[kSlotSetProperties] != kDivSetProperties) {
            __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE);
            return;
        }
        void **copy = static_cast<void **>(IOMalloc(kDriverSlots * sizeof(void *)));
        if (!copy) { __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE); return; }
        unsigned copied = 0;
        for (unsigned i = 0; i < kDriverSlots; ++i) {
            void *entry = table[i];
            void *function = entry ? ptrauth_strip(entry, ptrauth_key_function_pointer) : nullptr;
            if (!entry || ptrauth_sign_unauthenticated(
                    function, ptrauth_key_function_pointer,
                    ptrauth_blend_discriminator(&table[i], kSlotDiversity[i])) != entry) {
                copied = 0;
                break;
            }
            if (i == kDispatch) {
                originalDispatch = reinterpret_cast<DispatchFn>(
                    ptrauth_sign_unauthenticated(function, ptrauth_key_function_pointer, 0));
                function = ptrauth_strip(reinterpret_cast<void *>(&dispatch), ptrauth_key_function_pointer);
            } else if (i == kSlotSetProperties) {
                originalSetProperties = reinterpret_cast<SetPropertiesFn>(
                    ptrauth_sign_unauthenticated(function, ptrauth_key_function_pointer, 0));
                function = ptrauth_strip(reinterpret_cast<void *>(&setProperties), ptrauth_key_function_pointer);
            }
            copy[i] = ptrauth_sign_unauthenticated(
                function, ptrauth_key_function_pointer,
                ptrauth_blend_discriminator(&copy[i], kSlotDiversity[i]));
            copied = i + 1;
        }
        if (copied != kDriverSlots || !originalDispatch || !originalSetProperties) {
            originalDispatch = nullptr;
            originalSetProperties = nullptr;
            IOFree(copy, kDriverSlots * sizeof(void *));
            __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE);
            return;
        }
        gOrigTable = table;
        gWrappedTable = copy;
    } else if (table != gOrigTable) {
        __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE);
        return;
    }
    if (roleTag == 1u) __atomic_store_n(&gAlsEventDriver, driver, __ATOMIC_RELEASE);
    else __atomic_store_n(&gProxEventDriver, driver, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ish" ::: "memory");
    *reinterpret_cast<void **>(driver) = ptrauth_sign_unauthenticated(
        gWrappedTable, ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(driver, kVptrDiscriminator));
#else
    if (!gWrappedTable) {
        uintptr_t *table = *reinterpret_cast<uintptr_t **>(driver);
        uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
        if (!copy) { __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE); return; }
        memcpy(copy, table, kSlots * sizeof(uintptr_t));
        originalDispatch = reinterpret_cast<DispatchFn>(copy[kDispatch]);
        originalSetProperties = reinterpret_cast<SetPropertiesFn>(copy[kSlotSetProperties]);
        copy[kDispatch] = reinterpret_cast<uintptr_t>(&dispatch);
        copy[kSlotSetProperties] = reinterpret_cast<uintptr_t>(&setProperties);
        gWrappedTable = reinterpret_cast<void **>(copy);
    }
    if (roleTag == 1u) __atomic_store_n(&gAlsEventDriver, driver, __ATOMIC_RELEASE);
    else __atomic_store_n(&gProxEventDriver, driver, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ish" ::: "memory");
    *reinterpret_cast<void ***>(driver) = gWrappedTable;
#endif
    __atomic_store_n(&lockFlag, 0, __ATOMIC_RELEASE);
}

static void installAls(IOService *driver) { installOnDriver(driver, 1u); }
static void installProx(IOService *driver) { installOnDriver(driver, 2u); }
} // namespace sns_event_hook

} // namespace

// First accelerometer start only. Keep the result after later roles replace call=.
static uint32_t gAccelStart;
static inline void accelStartMark(uint32_t step) {
    __atomic_store_n(&gAccelStart, step, __ATOMIC_RELAXED);
}

class PeridotSensorHid final : public IOHIDDevice {
    OSDeclareDefaultStructors(PeridotSensorHid)
public:
    enum Role : uint8_t {
        kRoleAccel        = 0,
        kRoleGyro         = 1,
        kRoleOrientation  = 2,
        kRoleDeviceMotion = 3,
        kRoleProximity    = 4,
        kRoleAls          = 5,
    };

private:
    IOWorkLoop *workLoop = nullptr;
    IOCommandGate *gate = nullptr;
    IOBufferMemoryDescriptor *snsBuf = nullptr;
    volatile bool running = false;
    Role role = kRoleAccel;
    bool propsPublished = false;

    static IOReturn gatedReportAction(OSObject *owner, void *arg0, void *arg1, void *, void *) {
        PeridotSensorHid *self = static_cast<PeridotSensorHid *>(owner);
        IOMemoryDescriptor *desc = static_cast<IOMemoryDescriptor *>(arg0);
        if (!self || !desc || !self->running) return kIOReturnNotReady;
        if (!self->propsPublished) self->ensureBackboardProperties();
        IOReturn r = self->handleReport(desc, kIOHIDReportTypeInput, 0);
        const uintptr_t kind = reinterpret_cast<uintptr_t>(arg1);
        if (kind == 0u) {
            native_hid_last_ahr = (int32_t)r;
            __atomic_fetch_add(&native_hid_accel_reports, 1, __ATOMIC_RELAXED);
        } else if (kind == 1u) {
            native_hid_last_ghr = (int32_t)r;
            __atomic_fetch_add(&native_hid_gyro_reports, 1, __ATOMIC_RELAXED);
        } else if (kind == 2u) {
            native_hid_last_ohr = (int32_t)r;
            __atomic_fetch_add(&native_hid_orient_reports, 1, __ATOMIC_RELAXED);
        } else if (kind == 3u) {
            native_hid_last_dmhr = (int32_t)r;
            __atomic_fetch_add(&native_hid_dm_reports, 1, __ATOMIC_RELAXED);
        } else if (kind == 4u) {
            native_hid_last_prxhr = (int32_t)r;
            __atomic_fetch_add(&native_hid_prx_reports, 1, __ATOMIC_RELAXED);
        } else if (kind == 5u) {
            native_hid_last_alshr = (int32_t)r;
            __atomic_fetch_add(&native_hid_als_reports, 1, __ATOMIC_RELAXED);
        }
        return r;
    }

public:
    void configureRole(Role r) { role = r; }

    void free() override {
        if (workLoop && gate) workLoop->removeEventSource(gate);
        OSSafeReleaseNULL(gate);
        OSSafeReleaseNULL(snsBuf);
        OSSafeReleaseNULL(workLoop);
        IOHIDDevice::free();
    }

    IOWorkLoop *getWorkLoop() const override { return workLoop; }

    bool start(IOService *provider) override {
        // Each next marker also bounds the preceding call. 101..104 identify failures.
        const bool accel = role == kRoleAccel;
        if (accel) accelStartMark(1u);
        workLoop = IOWorkLoop::workLoop();
        if (accel) accelStartMark(2u);
        gate = IOCommandGate::commandGate(this);
        if (accel) accelStartMark(3u);
        snsBuf = IOBufferMemoryDescriptor::withCapacity(kMaxSnsReportBytes, kIODirectionIn);
        if (!workLoop || !gate || !snsBuf) {
            if (accel) accelStartMark(!workLoop ? 101u : (!gate ? 102u : 103u));
            return false;
        }
        if (accel) accelStartMark(4u);
        if (workLoop->addEventSource(gate) != kIOReturnSuccess) {
            if (accel) accelStartMark(104u);
            return false;
        }
        if (accel) accelStartMark(5u);

        setProperty("HIDDefaultBehavior", kOSBooleanTrue);
        setProperty("Built-In", kOSBooleanTrue);
        if (role == kRoleAccel) {
            setProperty("PrimaryUsagePage", 0xFF00u, 32);
            setProperty("PrimaryUsage", 0x0003u, 32);
            setProperty("ReportInterval", 5000u, 32);
        } else if (role == kRoleGyro) {
            setProperty("PrimaryUsagePage", 0xFF00u, 32);
            setProperty("PrimaryUsage", 0x0009u, 32);
            setProperty("ReportInterval", 5000u, 32);
        } else if (role == kRoleDeviceMotion) {
            setProperty("PrimaryUsagePage", 0xFF0Cu, 32);
            setProperty("PrimaryUsage", 0x0005u, 32);
            setProperty("ReportInterval", 10000u, 32);
            setProperty("BatchInterval", (uint64_t)0u, 32u);
            OSArray *pve = OSArray::withCapacity(1);
            OSNumber *pvn = OSNumber::withNumber((uint32_t)((0xFF0Cu << 16) | 0x0005u), 32);
            if (pve && pvn) {
                pve->setObject(pvn);
                setProperty("PrimaryVendorEvents", pve);
            }
            OSSafeReleaseNULL(pvn);
            OSSafeReleaseNULL(pve);
        } else if (role == kRoleProximity) {
            setProperty("PrimaryUsagePage", 0xFF00u, 32);
            setProperty("PrimaryUsage", 0x0008u, 32);
            setProperty("Placement", 1u, 32);
            setProperty("SupportsProximityEvents", kOSBooleanTrue);
            setProperty("ReportInterval", (uint64_t)0u, 32u);
            setProperty("BatchInterval", (uint64_t)0u, 32u);
        } else if (role == kRoleAls) {
            setProperty("PrimaryUsagePage", 0xFF00u, 32);
            setProperty("PrimaryUsage", 0x0004u, 32);
            setProperty("ReportInterval", 200000u, 32);
            setProperty("BatchInterval", (uint64_t)0u, 32u);
        } else {
            setProperty("PrimaryUsagePage", 0x0020u, 32);
            setProperty("PrimaryUsage", 0x008Au, 32);
            setProperty("ReportInterval", (uint64_t)0u, 32u);
            setProperty("BatchInterval", (uint64_t)0u, 32u);
        }
        if (accel) accelStartMark(6u);
        if (!IOHIDDevice::start(provider)) {
            // 106..108 retain the last descriptor boundary on parent failure.
            if (accel) __atomic_fetch_add(&gAccelStart, 100u, __ATOMIC_RELAXED);
            return false;
        }
        if (accel) accelStartMark(9u);
        running = true;
        return true;
    }

    void stop(IOService *provider) override {
        running = false;
        IOHIDDevice::stop(provider);
    }

    OSString *newTransportString() const override {
        return OSString::withCString("SPI");
    }

    OSString *newProductString() const override {
        switch (role) {
            case kRoleAccel:        return OSString::withCString("Peridot Accelerometer");
            case kRoleGyro:         return OSString::withCString("Peridot Gyroscope");
            case kRoleOrientation:  return OSString::withCString("Peridot Orientation");
            case kRoleDeviceMotion: return OSString::withCString("Peridot DeviceMotion 6Axis");
            case kRoleProximity:    return OSString::withCString("Peridot Proximity Sensor");
            case kRoleAls:          return OSString::withCString("Peridot Ambient Light Sensor");
        }
        return OSString::withCString("Peridot Sensor");
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override {
        // Only advance from the parent-start interval; later requests cannot overwrite it.
        uint32_t expected = 6u;
        const bool track = role == kRoleAccel && __atomic_compare_exchange_n(
            &gAccelStart, &expected, 7u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        __atomic_fetch_add(&peridot_sns_hid_desc_calls, 1, __ATOMIC_RELAXED);
        if (!descriptor) return kIOReturnBadArgument;
        const void *bytes = nullptr;
        size_t len = 0;
        switch (role) {
            case kRoleAccel:        bytes = gAccelDesc;     len = sizeof(gAccelDesc);     break;
            case kRoleGyro:         bytes = gGyroDesc;      len = sizeof(gGyroDesc);      break;
            case kRoleOrientation:  bytes = gOrientDesc;    len = sizeof(gOrientDesc);    break;
            case kRoleDeviceMotion: bytes = gDevMotionDesc; len = sizeof(gDevMotionDesc); break;
            case kRoleProximity:    bytes = gProxDesc;      len = sizeof(gProxDesc);      break;
            case kRoleAls:          bytes = gAlsDesc;       len = sizeof(gAlsDesc);       break;
        }
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(bytes, len, kIODirectionIn);
        if (!buf) return kIOReturnNoMemory;
        *descriptor = buf;
        if (track) {
            expected = 7u;
            __atomic_compare_exchange_n(&gAccelStart, &expected, 8u, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        }
        return kIOReturnSuccess;
    }

    void ensureBackboardProperties() {
        if (propsPublished) return;
        OSIterator *it1 = getChildIterator(gIOServicePlane);
        if (!it1) return;
        bool sawEventDriver = false;
        OSObject *o1 = nullptr;
        while ((o1 = it1->getNextObject())) {
            IOService *iface = OSDynamicCast(IOService, o1);
            if (!iface) continue;
            iface->setProperty("Built-In", kOSBooleanTrue);
            if (role == kRoleAccel) {
                iface->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                iface->setProperty("PrimaryUsage", 0x0003u, 32);
                iface->setProperty("ReportInterval", 5000u, 32);
            } else if (role == kRoleGyro) {
                iface->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                iface->setProperty("PrimaryUsage", 0x0009u, 32);
                iface->setProperty("ReportInterval", 5000u, 32);
            } else if (role == kRoleDeviceMotion) {
                iface->setProperty("PrimaryUsagePage", 0xFF0Cu, 32);
                iface->setProperty("PrimaryUsage", 0x0005u, 32);
                iface->setProperty("ReportInterval", 10000u, 32);
                iface->setProperty("BatchInterval", (uint64_t)0u, 32u);
            } else if (role == kRoleProximity) {
                iface->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                iface->setProperty("PrimaryUsage", 0x0008u, 32);
                iface->setProperty("Placement", 1u, 32);
                iface->setProperty("SupportsProximityEvents", kOSBooleanTrue);
                iface->setProperty("ReportInterval", (uint64_t)0u, 32u);
                iface->setProperty("BatchInterval", (uint64_t)0u, 32u);
            } else if (role == kRoleAls) {
                iface->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                iface->setProperty("PrimaryUsage", 0x0004u, 32);
                iface->setProperty("ReportInterval", 200000u, 32);
                iface->setProperty("BatchInterval", (uint64_t)0u, 32u);
            } else {
                iface->setProperty("PrimaryUsagePage", 0x0020u, 32);
                iface->setProperty("PrimaryUsage", 0x008Au, 32);
                iface->setProperty("ReportInterval", (uint64_t)0u, 32u);
                iface->setProperty("BatchInterval", (uint64_t)0u, 32u);
            }
            OSIterator *it2 = iface->getChildIterator(gIOServicePlane);
            if (it2) {
                OSObject *o2 = nullptr;
                while ((o2 = it2->getNextObject())) {
                    IOService *ev = OSDynamicCast(IOService, o2);
                    if (!ev) continue;
                    ev->setProperty("Built-In", kOSBooleanTrue);
                    if (role == kRoleAccel) {
                        ev->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                        ev->setProperty("PrimaryUsage", 0x0003u, 32);
                        ev->setProperty("ReportInterval", 5000u, 32);
                        native_hid_as_evdrv = 1;
                    } else if (role == kRoleGyro) {
                        ev->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                        ev->setProperty("PrimaryUsage", 0x0009u, 32);
                        ev->setProperty("ReportInterval", 5000u, 32);
                        native_hid_gs_evdrv = 1;
                    } else if (role == kRoleDeviceMotion) {
                        ev->setProperty("PrimaryUsagePage", 0xFF0Cu, 32);
                        ev->setProperty("PrimaryUsage", 0x0005u, 32);
                        ev->setProperty("ReportInterval", 10000u, 32);
                        ev->setProperty("BatchInterval", (uint64_t)0u, 32u);
                        native_hid_dm_evdrv = 1;
                    } else if (role == kRoleProximity) {
                        ev->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                        ev->setProperty("PrimaryUsage", 0x0008u, 32);
                        ev->setProperty("Placement", 1u, 32);
                        ev->setProperty("SupportsProximityEvents", kOSBooleanTrue);
                        ev->setProperty("ReportInterval", (uint64_t)0u, 32u);
                        ev->setProperty("BatchInterval", (uint64_t)0u, 32u);
                        sns_event_hook::installProx(ev);
                        native_hid_prx_evdrv = 1;
                    } else if (role == kRoleAls) {
                        ev->setProperty("PrimaryUsagePage", 0xFF00u, 32);
                        ev->setProperty("PrimaryUsage", 0x0004u, 32);
                        ev->setProperty("ReportInterval", 200000u, 32);
                        ev->setProperty("BatchInterval", (uint64_t)0u, 32u);
                        sns_event_hook::installAls(ev);
                        native_hid_als_evdrv = 1;
                    } else {
                        ev->setProperty("PrimaryUsagePage", 0x0020u, 32);
                        ev->setProperty("PrimaryUsage", 0x008Au, 32);
                        ev->setProperty("ReportInterval", (uint64_t)0u, 32u);
                        ev->setProperty("BatchInterval", (uint64_t)0u, 32u);
                        native_hid_os_evdrv = 1;
                    }
                    sawEventDriver = true;
                }
                it2->release();
            }
        }
        it1->release();
        if (sawEventDriver) propsPublished = true;
    }

    void sendAccelMilliG(int16_t ax, int16_t ay, int16_t az) {
        if (!running || !snsBuf || !gate || role != kRoleAccel) return;
        uint8_t *p = reinterpret_cast<uint8_t *>(snsBuf->getBytesNoCopy());
        p[0] = 3;
        p[1] = (uint8_t)((uint16_t)ax & 0xffu);
        p[2] = (uint8_t)((uint16_t)ax >> 8);
        p[3] = (uint8_t)((uint16_t)ay & 0xffu);
        p[4] = (uint8_t)((uint16_t)ay >> 8);
        p[5] = (uint8_t)((uint16_t)az & 0xffu);
        p[6] = (uint8_t)((uint16_t)az >> 8);
        snsBuf->setLength(kAccelReportBytes);
        native_hid_last_ax = ax;
        native_hid_last_ay = ay;
        native_hid_last_az = az;
        gate->runAction(&PeridotSensorHid::gatedReportAction, snsBuf, (void *)0, nullptr, nullptr);
    }

    void sendGyroMilliDps(int32_t gx, int32_t gy, int32_t gz) {
        if (!running || !snsBuf || !gate || role != kRoleGyro) return;
        uint8_t *p = reinterpret_cast<uint8_t *>(snsBuf->getBytesNoCopy());
        p[0] = 4;
        peridotPutLe32(p + 1u, (uint32_t)gx);
        peridotPutLe32(p + 5u, (uint32_t)gy);
        peridotPutLe32(p + 9u, (uint32_t)gz);
        snsBuf->setLength(kGyroReportBytes);
        native_hid_last_gx = gx;
        native_hid_last_gy = gy;
        native_hid_last_gz = gz;
        gate->runAction(&PeridotSensorHid::gatedReportAction, snsBuf, (void *)1, nullptr, nullptr);
    }

    void sendDeviceMotionV4(int64_t qx, int64_t qy, int64_t qz, int64_t qw,
                            int64_t gx, int64_t gy, int64_t gz,
                            int64_t uax, int64_t uay, int64_t uaz) {
        if (!running || !snsBuf || !gate || role != kRoleDeviceMotion) return;
        uint8_t *p = reinterpret_cast<uint8_t *>(snsBuf->getBytesNoCopy());
        bzero(p, kDevMotionReportBytes);
        p[0] = 6u;
        uint8_t *pl = p + 1;
        pl[0] = 3u;     // Apple SPU DeviceMotion payload version 3 (60 bytes)
        pl[1] = 0x00u;
        pl[2] = 0x01u;  // initialized bit (0x0100)
        peridotPutLe32(pl + 0x0Cu, peridotQ24ToF32Bits(qx));
        peridotPutLe32(pl + 0x10u, peridotQ24ToF32Bits(qy));
        peridotPutLe32(pl + 0x14u, peridotQ24ToF32Bits(qz));
        peridotPutLe32(pl + 0x18u, peridotQ24ToF32Bits(qw));
        peridotPutLe32(pl + 0x1Cu, peridotQ24ToF32Bits(gx));
        peridotPutLe32(pl + 0x20u, peridotQ24ToF32Bits(gy));
        peridotPutLe32(pl + 0x24u, peridotQ24ToF32Bits(gz));
        peridotPutLe32(pl + 0x28u, peridotQ24ToF32Bits(uax));
        peridotPutLe32(pl + 0x2Cu, peridotQ24ToF32Bits(uay));
        peridotPutLe32(pl + 0x30u, peridotQ24ToF32Bits(uaz));
        snsBuf->setLength(kDevMotionReportBytes);
        native_hid_dm_qx_m = (int32_t)((qx * 1000LL) >> 24);
        native_hid_dm_qy_m = (int32_t)((qy * 1000LL) >> 24);
        native_hid_dm_qz_m = (int32_t)((qz * 1000LL) >> 24);
        native_hid_dm_qw_m = (int32_t)((qw * 1000LL) >> 24);
        gate->runAction(&PeridotSensorHid::gatedReportAction, snsBuf, (void *)3, nullptr, nullptr);
    }

    void sendOrientationMask(uint8_t mask) {
        if (!running || !snsBuf || !gate || role != kRoleOrientation) return;
        uint8_t *p = reinterpret_cast<uint8_t *>(snsBuf->getBytesNoCopy());
        p[0] = 5;
        p[1] = (uint8_t)(mask & 0x7fu);
        static uint64_t sLastOrientTs = 0;
        uint64_t ts = mach_absolute_time();
        if (ts == 0u) ts = 1u;
        if (ts <= sLastOrientTs) ts = sLastOrientTs + 1u;
        sLastOrientTs = ts;
        for (unsigned i = 0; i < 8u; ++i) p[2u + i] = (uint8_t)((ts >> (i * 8u)) & 0xffu);
        native_hid_orient_ts_lo = (uint32_t)(ts & 0xffffffffu);
        snsBuf->setLength(kOrientReportBytes);
        gate->runAction(&PeridotSensorHid::gatedReportAction, snsBuf, (void *)2, nullptr, nullptr);
    }

    void emitOrientationEdge(uint8_t oldOri, uint8_t newOri) {
        if (newOri == 0u || newOri > 6u) return;
        const uint8_t bit = (uint8_t)(1u << newOri);
        if (oldOri == 0u || oldOri == newOri) sendOrientationMask(0u);
        sendOrientationMask(bit);
    }

    void sendProximityState(bool near, uint16_t level, uint32_t reason) {
        if (!running || !snsBuf || !gate || role != kRoleProximity) return;
        static uint32_t sPrxSeq = 0;
        const uint32_t seq = ++sPrxSeq;
        (void)level;
        __atomic_store_n(&native_hid_cur_prox, near ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&native_hid_prx_reason, reason, __ATOMIC_RELEASE);
        uint8_t *p = reinterpret_cast<uint8_t *>(snsBuf->getBytesNoCopy());
        bzero(p, kProxReportBytes);
        p[0] = 7u;
        p[1] = near ? 1u : 0u;
        peridotPutLe32(p + 5u, seq);
        peridotPutLe32(p + 9u, reason);
        snsBuf->setLength(kProxReportBytes);
        gate->runAction(&PeridotSensorHid::gatedReportAction, snsBuf, (void *)4, nullptr, nullptr);
    }

    void sendAlsSample(uint32_t lux, uint32_t rawPho, uint32_t rawIr) {
        if (!running || !snsBuf || !gate || role != kRoleAls) return;
        static uint32_t sAlsSeq = 0;
        const uint32_t seq = ++sAlsSeq;
        __atomic_store_n(&native_hid_cur_lux, lux, __ATOMIC_RELAXED);
        __atomic_store_n(&native_hid_als_ch0, rawPho, __ATOMIC_RELAXED);
        __atomic_store_n(&native_hid_als_ch1, rawIr, __ATOMIC_RELAXED);
        uint8_t *p = reinterpret_cast<uint8_t *>(snsBuf->getBytesNoCopy());
        bzero(p, kAlsReportBytes);
        p[0] = 8u;
        peridotPutLe32(p + 1u, lux);
        peridotPutLe32(p + 5u, rawPho);
        peridotPutLe32(p + 9u, rawIr);
        peridotPutLe32(p + 13u, seq);
        snsBuf->setLength(kAlsReportBytes);
        gate->runAction(&PeridotSensorHid::gatedReportAction, snsBuf, (void *)5, nullptr, nullptr);
    }

    uint32_t queryEventDriverOpen() {
        uint32_t open = 0;
        OSIterator *it1 = getChildIterator(gIOServicePlane);
        if (!it1) return 0;
        OSObject *o1 = nullptr;
        while ((o1 = it1->getNextObject()) && !open) {
            IOService *iface = OSDynamicCast(IOService, o1);
            if (!iface) continue;
            OSIterator *it2 = iface->getChildIterator(gIOServicePlane);
            if (it2) {
                OSObject *o2 = nullptr;
                while ((o2 = it2->getNextObject()) && !open) {
                    IOService *ev = OSDynamicCast(IOService, o2);
                    if (ev) {
                        if (role == kRoleOrientation) {
                            OSObject *oriObj = ev->copyProperty("ReportInterval");
                            if (OSNumber *n = OSDynamicCast(OSNumber, oriObj)) native_hid_os_ri = n->unsigned32BitValue();
                            OSSafeReleaseNULL(oriObj);
                            OSObject *obiObj = ev->copyProperty("BatchInterval");
                            if (OSNumber *n = OSDynamicCast(OSNumber, obiObj)) native_hid_os_bi = n->unsigned32BitValue();
                            OSSafeReleaseNULL(obiObj);
                        } else if (role == kRoleProximity) {
                            OSObject *dmObj = ev->copyProperty("DetectionMode");
                            if (OSNumber *n = OSDynamicCast(OSNumber, dmObj)) {
                                __atomic_store_n(&native_hid_prx_mode, n->unsigned32BitValue(), __ATOMIC_RELAXED);
                            }
                            OSSafeReleaseNULL(dmObj);
                        }
                        if (ev->isOpen()) open = 1;
                    }
                }
                it2->release();
            }
        }
        it1->release();
        return open;
    }
};

OSDefineMetaClassAndStructors(PeridotSensorHid, IOHIDDevice)

static PeridotSensorHid *activeAccelDevice = nullptr;
static PeridotSensorHid *activeGyroDevice = nullptr;
static PeridotSensorHid *activeOrientDevice = nullptr;
static PeridotSensorHid *activeDevMotionDevice = nullptr;
static PeridotSensorHid *activeProxDevice = nullptr;
static PeridotSensorHid *activeAlsDevice = nullptr;

// Lock-free O(1) sink invoked from ADSP GLINK RX callback; never blocks or acquires IOWorkLoop.
static void sensorSinkThunk(uint32_t kind, int32_t x, int32_t y, int32_t z, void *) {
    SensorSeqSlot *slot = (kind == 0u) ? &gSnsLatestAccel
                        : (kind == 1u) ? &gSnsLatestGyro
                        : (kind == 2u) ? &gSnsLatestAls
                        : &gSnsLatestProx;
    uint32_t s = __atomic_load_n(&slot->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->seq, s + 1u, __ATOMIC_RELAXED);
    __asm__ volatile("dmb ish" ::: "memory");
    slot->x = x;
    slot->y = y;
    slot->z = z;
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&slot->seq, s + 2u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gSnsWakeToken);
}

static bool readSeqSlot(const SensorSeqSlot *slot, uint32_t &lastSeq, int32_t &ox, int32_t &oy, int32_t &oz) {
    for (int tries = 0; tries < 4; ++tries) {
        uint32_t s1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u || s1 == lastSeq) return false;
        __asm__ volatile("dmb ish" ::: "memory");
        int32_t x = slot->x;
        int32_t y = slot->y;
        int32_t z = slot->z;
        __asm__ volatile("dmb ish" ::: "memory");
        uint32_t s2 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            lastSeq = s1;
            ox = x; oy = y; oz = z;
            return true;
        }
    }
    return false;
}

static inline int16_t clampAccelMg(int64_t v) {
    if (v > 16000) return 16000;
    if (v < -16000) return -16000;
    return (int16_t)v;
}

static inline int32_t clampGyroMdps(int64_t v) {
    if (v > 2000000) return 2000000;
    if (v < -2000000) return -2000000;
    return (int32_t)v;
}

static uint8_t classifyOrientationMg(int32_t ax, int32_t ay, int32_t az, uint8_t cur) {
    int64_t mag2 = (int64_t)ax * ax + (int64_t)ay * ay + (int64_t)az * az;
    if (mag2 < 122500LL || mag2 > 4840000LL) return cur;
    int32_t aax = ax < 0 ? -ax : ax;
    int32_t aay = ay < 0 ? -ay : ay;
    int32_t aaz = az < 0 ? -az : az;

    if (cur >= 1u && cur <= 4u) {
        if (aaz > 920 && aax < 300 && aay < 300) return (az < 0) ? 5u : 6u;
    } else {
        if (aaz > 860 && aax < 340 && aay < 340) return (az < 0) ? 5u : 6u;
    }
    if (aay > 340 && aay * 20 > aax * 27) return (ay < 0) ? 1u : 2u;
    if (aax > 340 && aax * 20 > aay * 27) return (ax < 0) ? 3u : 4u;
    return cur;
}

static void sensorHidThreadThunk(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "peridot-hid-sns");
    uint32_t lastASeq = 0, lastGSeq = 0, lastAlsSeq = 0, lastProxSeq = 0;
    uint32_t prevAlsOpen = 0, prevPrxOpen = 0, prevPrxMode = 0, prevDispOff = 0;
    int32_t filtX = 0, filtY = 0, filtZ = 0;
    bool filtInit = false;
    uint8_t curOrient = 0, pendOrient = 0;
    uint32_t pendScore = 0, frameTick = 0, syncCountdown = 6000u, sinceChange = 0, prevOsOpen = 0;
    constexpr int64_t kQ24 = (1LL << 24);
    int64_t dmQx = 0, dmQy = 0, dmQz = 0, dmQw = kQ24;
    int64_t dmAccX = 0, dmAccY = 0, dmAccZ = -kQ24;
    int64_t dmGyrX = 0, dmGyrY = 0, dmGyrZ = 0;
    uint64_t dmLastNs = 0;
    uint32_t dmDiv = 0;
    bool dmHasAcc = false;

    for (;;) {
        PeridotSensorHid *adev = activeAccelDevice;
        PeridotSensorHid *gdev = activeGyroDevice;
        PeridotSensorHid *odev = activeOrientDevice;
        PeridotSensorHid *dmdev = activeDevMotionDevice;
        PeridotSensorHid *pdev = activeProxDevice;
        PeridotSensorHid *ldev = activeAlsDevice;
        if (adev) adev->ensureBackboardProperties();
        if (gdev) gdev->ensureBackboardProperties();
        if (odev) odev->ensureBackboardProperties();
        if (dmdev) dmdev->ensureBackboardProperties();
        if (pdev) pdev->ensureBackboardProperties();
        if (ldev) ldev->ensureBackboardProperties();

        bool did = false;
        int32_t rx = 0, ry = 0, rz = 0;
        if (adev && readSeqSlot(&gSnsLatestAccel, lastASeq, rx, ry, rz)) {
            int16_t ax = clampAccelMg(-((int64_t)rx * 1000LL) / 9807LL);
            int16_t ay = clampAccelMg(-((int64_t)ry * 1000LL) / 9807LL);
            int16_t az = clampAccelMg(-((int64_t)rz * 1000LL) / 9807LL);
            adev->sendAccelMilliG(ax, ay, az);
            dmAccX = (-((int64_t)rx) * kQ24) / 9807LL;
            dmAccY = (-((int64_t)ry) * kQ24) / 9807LL;
            dmAccZ = (-((int64_t)rz) * kQ24) / 9807LL;
            dmHasAcc = true;
            did = true;

            if (!filtInit) {
                filtX = ax; filtY = ay; filtZ = az; filtInit = true;
            } else {
                filtX = (filtX * 7 + ax) / 8;
                filtY = (filtY * 7 + ay) / 8;
                filtZ = (filtZ * 7 + az) / 8;
            }

            if (odev) {
                uint8_t cand = classifyOrientationMg(filtX, filtY, filtZ, curOrient);
                if (cand != 0u && cand != curOrient) {
                    if (cand == pendOrient) pendScore += 2u;
                    else { pendOrient = cand; pendScore = 2u; }
                    if (pendScore >= 24u) {
                        uint8_t oldOri = curOrient;
                        curOrient = cand;
                        pendScore = 0u;
                        sinceChange = 0u;
                        native_hid_cur_orient = curOrient;
                        __atomic_fetch_add(&native_hid_orient_changes, 1u, __ATOMIC_RELAXED);
                        if (&peridot_power_note_orient_change) peridot_power_note_orient_change();
                        odev->emitOrientationEdge(oldOri, curOrient);
                        syncCountdown = 6000u;
                    }
                } else if (pendScore > 0u) {
                    pendScore -= 1u;
                    if (pendScore == 0u) pendOrient = curOrient;
                }
            }
            if (sinceChange < 1000000u) ++sinceChange;

            if ((++frameTick % 200u) == 0u) {
                native_hid_as_open = adev->queryEventDriverOpen();
                if (gdev) native_hid_gs_open = gdev->queryEventDriverOpen();
                if (dmdev) native_hid_dm_open = dmdev->queryEventDriverOpen();
                if (pdev) {
                    uint32_t po = pdev->queryEventDriverOpen();
                    native_hid_prx_open = po;
                    const uint32_t curMode = __atomic_load_n(&native_hid_prx_mode, __ATOMIC_RELAXED);
                    if ((po && !prevPrxOpen) || (curMode != prevPrxMode && curMode != 0u)) {
                        const bool near = (__atomic_load_n(&native_hid_cur_prox, __ATOMIC_RELAXED) != 0u);
                        pdev->sendProximityState(near, near ? 100u : 998u,
                                                 __atomic_load_n(&native_hid_prx_reason, __ATOMIC_RELAXED));
                    }
                    prevPrxOpen = po;
                    prevPrxMode = curMode;
                }
                if (ldev) {
                    uint32_t lo = ldev->queryEventDriverOpen();
                    native_hid_als_open = lo;
                    const uint32_t curOff = (&peridot_display_off) ? __atomic_load_n(&peridot_display_off, __ATOMIC_RELAXED) : 0u;
                    if ((lo && !prevAlsOpen) || (prevDispOff != 0u && curOff == 0u)) {
                        ldev->sendAlsSample(__atomic_load_n(&native_hid_cur_lux, __ATOMIC_RELAXED),
                                            __atomic_load_n(&native_hid_als_ch0, __ATOMIC_RELAXED),
                                            __atomic_load_n(&native_hid_als_ch1, __ATOMIC_RELAXED));
                    }
                    prevAlsOpen = lo;
                    prevDispOff = curOff;
                }
                if (odev) {
                    uint32_t oo = odev->queryEventDriverOpen();
                    native_hid_os_open = oo;
                    if (oo && !prevOsOpen && curOrient != 0u) {
                        odev->emitOrientationEdge(curOrient, curOrient);
                        syncCountdown = 6000u;
                    }
                    prevOsOpen = oo;
                }
            }
            if (odev && curOrient != 0u) {
                if (syncCountdown == 0u) {
                    if (sinceChange >= 600u) {
                        odev->emitOrientationEdge(curOrient, curOrient);
                        syncCountdown = 6000u;
                    }
                } else {
                    --syncCountdown;
                }
            }
        }
        if (gdev && readSeqSlot(&gSnsLatestGyro, lastGSeq, rx, ry, rz)) {
            uint64_t nowNs = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);

            int32_t gx = clampGyroMdps(((int64_t)rx * 57296LL) / 1000LL);
            int32_t gy = clampGyroMdps(((int64_t)ry * 57296LL) / 1000LL);
            int32_t gz = clampGyroMdps(((int64_t)rz * 57296LL) / 1000LL);
            gdev->sendGyroMilliDps(gx, gy, gz);

            dmGyrX = ((int64_t)rx * kQ24) / 1000LL;
            dmGyrY = ((int64_t)ry * kQ24) / 1000LL;
            dmGyrZ = ((int64_t)rz * kQ24) / 1000LL;
            uint64_t dtUs = 5000ULL;
            if (dmLastNs != 0u && nowNs > dmLastNs) {
                uint64_t d = (nowNs - dmLastNs) / 1000ULL;
                if (d >= 500ULL && d <= 50000ULL) dtUs = d;
            }
            dmLastNs = nowNs;
            int64_t gxEst = (dmQy * dmQw - dmQx * dmQz) >> 23;
            int64_t gyEst = -((dmQx * dmQw + dmQy * dmQz) >> 23);
            int64_t gzEst = ((dmQx * dmQx + dmQy * dmQy) >> 23) - kQ24;
            int64_t wx = dmGyrX, wy = dmGyrY, wz = dmGyrZ;
            if (dmHasAcc) {
                int64_t ax20 = dmAccX >> 4, ay20 = dmAccY >> 4, az20 = dmAccZ >> 4;
                uint64_t n2 = (uint64_t)(ax20 * ax20 + ay20 * ay20 + az20 * az20);
                if (n2 > (1ULL << 38) && n2 < (3ULL << 40)) {
                    uint64_t an = peridotIsqrt64(n2);
                    if (an > 0u) {
                        int64_t ahx = (ax20 * kQ24) / (int64_t)an;
                        int64_t ahy = (ay20 * kQ24) / (int64_t)an;
                        int64_t ahz = (az20 * kQ24) / (int64_t)an;
                        wx += (ahy * gzEst - ahz * gyEst) >> 24;
                        wy += (ahz * gxEst - ahx * gzEst) >> 24;
                        wz += (ahx * gyEst - ahy * gxEst) >> 24;
                    }
                }
            }
            int64_t dqx = ((dmQw * wx + dmQy * wz - dmQz * wy) >> 24);
            int64_t dqy = ((dmQw * wy - dmQx * wz + dmQz * wx) >> 24);
            int64_t dqz = ((dmQw * wz + dmQx * wy - dmQy * wx) >> 24);
            int64_t dqw = ((-dmQx * wx - dmQy * wy - dmQz * wz) >> 24);
            dmQx += (dqx * (int64_t)dtUs) / 2000000LL;
            dmQy += (dqy * (int64_t)dtUs) / 2000000LL;
            dmQz += (dqz * (int64_t)dtUs) / 2000000LL;
            dmQw += (dqw * (int64_t)dtUs) / 2000000LL;
            uint64_t qn2 = (uint64_t)(dmQx * dmQx + dmQy * dmQy + dmQz * dmQz + dmQw * dmQw);
            uint64_t qn = peridotIsqrt64(qn2);
            if (qn > 1024u) {
                dmQx = (dmQx * kQ24) / (int64_t)qn;
                dmQy = (dmQy * kQ24) / (int64_t)qn;
                dmQz = (dmQz * kQ24) / (int64_t)qn;
                dmQw = (dmQw * kQ24) / (int64_t)qn;
            } else {
                dmQx = 0; dmQy = 0; dmQz = 0; dmQw = kQ24;
            }
            if (dmdev && ((++dmDiv & 1u) == 0u)) {
                int64_t uax = dmHasAcc ? (dmAccX - gxEst) : 0;
                int64_t uay = dmHasAcc ? (dmAccY - gyEst) : 0;
                int64_t uaz = dmHasAcc ? (dmAccZ - gzEst) : 0;
                dmdev->sendDeviceMotionV4(dmQx, dmQy, dmQz, dmQw,
                                          dmGyrX, dmGyrY, dmGyrZ,
                                          uax, uay, uaz);
            }
            did = true;
        }
        if (ldev && readSeqSlot(&gSnsLatestAls, lastAlsSeq, rx, ry, rz)) {
            ldev->sendAlsSample((rx > 0) ? (uint32_t)rx : 0u,
                                (ry > 0) ? (uint32_t)ry : 0u,
                                (rz > 0) ? (uint32_t)rz : 0u);
            did = true;
        }
        if (pdev && readSeqSlot(&gSnsLatestProx, lastProxSeq, rx, ry, rz)) {
            const bool near = (rx != 0);
            const uint16_t lvl = (ry >= 0 && ry <= 1000) ? (uint16_t)ry : (near ? 0u : 1000u);
            pdev->sendProximityState(near, lvl, (uint32_t)rz);
            did = true;
        }
        if (!did) {
            assert_wait_timeout((event_t)&gSnsWakeToken, THREAD_UNINT, 200u, 1000u * NSEC_PER_USEC);
            thread_block(THREAD_CONTINUE_NULL);
        }
    }
}

// Registers an IOHIDEventDriver matching personality containing ONLY the 6 sensor usage pairs.
// Touch (0x0D/0x04) and Consumer Buttons (0x0C/0x01) remain owned solely by ShengHidInput/HidInputProbe.
static bool registerSensorHidPersonality() {
    if (!gIOCatalogue) return false;
    OSDictionary *pers = OSDictionary::withCapacity(6);
    OSArray *pairs = OSArray::withCapacity(6);
    OSDictionary *pAccel  = OSDictionary::withCapacity(2);
    OSDictionary *pGyro   = OSDictionary::withCapacity(2);
    OSDictionary *pOrient = OSDictionary::withCapacity(2);
    OSDictionary *pDevMot = OSDictionary::withCapacity(2);
    OSDictionary *pProx   = OSDictionary::withCapacity(2);
    OSDictionary *pAls    = OSDictionary::withCapacity(2);
    OSArray *arr = OSArray::withCapacity(1);
    OSString *sBundle = OSString::withCString("com.apple.iokit.IOHIDFamily");
    OSString *sClass  = OSString::withCString("IOHIDEventDriver");
    OSString *sProv   = OSString::withCString("IOHIDInterface");
    OSString *sTrans  = OSString::withCString("SPI");
    OSNumber *nScore  = OSNumber::withNumber((uint32_t)100000u, 32);
    OSNumber *nPgFF00 = OSNumber::withNumber((uint32_t)0xFF00u, 32);
    OSNumber *nUs3    = OSNumber::withNumber((uint32_t)0x0003u, 32);
    OSNumber *nUs9    = OSNumber::withNumber((uint32_t)0x0009u, 32);
    OSNumber *nUs8    = OSNumber::withNumber((uint32_t)0x0008u, 32);
    OSNumber *nUs4    = OSNumber::withNumber((uint32_t)0x0004u, 32);
    OSNumber *nPg20   = OSNumber::withNumber((uint32_t)0x0020u, 32);
    OSNumber *nUs8A   = OSNumber::withNumber((uint32_t)0x008Au, 32);
    OSNumber *nPgFF0C = OSNumber::withNumber((uint32_t)0xFF0Cu, 32);
    OSNumber *nUs5    = OSNumber::withNumber((uint32_t)0x0005u, 32);
    bool ok = false;
    if (pers && pairs && pAccel && pGyro && pOrient && pDevMot && pProx && pAls && arr &&
        sBundle && sClass && sProv && sTrans &&
        nScore && nPgFF00 && nUs3 && nUs9 && nUs8 && nUs4 && nPg20 && nUs8A && nPgFF0C && nUs5) {
        pAccel->setObject("DeviceUsagePage", nPgFF00);  pAccel->setObject("DeviceUsage", nUs3);
        pGyro->setObject("DeviceUsagePage", nPgFF00);   pGyro->setObject("DeviceUsage", nUs9);
        pOrient->setObject("DeviceUsagePage", nPg20);   pOrient->setObject("DeviceUsage", nUs8A);
        pDevMot->setObject("DeviceUsagePage", nPgFF0C); pDevMot->setObject("DeviceUsage", nUs5);
        pProx->setObject("DeviceUsagePage", nPgFF00);   pProx->setObject("DeviceUsage", nUs8);
        pAls->setObject("DeviceUsagePage", nPgFF00);    pAls->setObject("DeviceUsage", nUs4);
        pairs->setObject(pAccel);
        pairs->setObject(pGyro);
        pairs->setObject(pOrient);
        pairs->setObject(pDevMot);
        pairs->setObject(pProx);
        pairs->setObject(pAls);
        pers->setObject("CFBundleIdentifier", sBundle);
        pers->setObject("IOClass", sClass);
        pers->setObject("IOProviderClass", sProv);
        pers->setObject("IOProbeScore", nScore);
        pers->setObject("Transport", sTrans);
        pers->setObject("DeviceUsagePairs", pairs);
        arr->setObject(pers);
        ok = gIOCatalogue->addDrivers(arr, true);
    }
    OSSafeReleaseNULL(nUs5);    OSSafeReleaseNULL(nPgFF0C);
    OSSafeReleaseNULL(nUs8A);   OSSafeReleaseNULL(nPg20);
    OSSafeReleaseNULL(nUs4);    OSSafeReleaseNULL(nUs8);
    OSSafeReleaseNULL(nUs9);    OSSafeReleaseNULL(nUs3);
    OSSafeReleaseNULL(nPgFF00); OSSafeReleaseNULL(nScore);
    OSSafeReleaseNULL(sTrans);  OSSafeReleaseNULL(sProv);
    OSSafeReleaseNULL(sClass);  OSSafeReleaseNULL(sBundle);
    OSSafeReleaseNULL(arr);
    OSSafeReleaseNULL(pAls);    OSSafeReleaseNULL(pProx);
    OSSafeReleaseNULL(pDevMot); OSSafeReleaseNULL(pOrient);
    OSSafeReleaseNULL(pGyro);   OSSafeReleaseNULL(pAccel);
    OSSafeReleaseNULL(pairs);   OSSafeReleaseNULL(pers);
    return ok;
}

// BootLog samples the last call site independently of the USB console.
// Only the bring-up thread writes this breadcrumb; it publishes no other data.
static uint32_t gSnsHidCall;
static inline void snsHidCall(uint32_t site) {
    __atomic_store_n(&gSnsHidCall, site, __ATOMIC_RELAXED);
}

static PeridotSensorHid *spawnSensorDevice(IOService *parent, PeridotSensorHid::Role role, volatile uint32_t &okFlag) {
    // 100 + 10 * Role + operation: new/init/configure/attach/start/detach/release.
    const uint32_t base = 100u + 10u * static_cast<uint32_t>(role);
    snsHidCall(base);
    PeridotSensorHid *dev = new PeridotSensorHid;
    bool att = false, started = false;
    snsHidCall(base + 1u);
    if (dev && parent && dev->init()) {
        snsHidCall(base + 2u);
        dev->configureRole(role);
        snsHidCall(base + 3u);
        att = dev->attach(parent);
        if (att) {
            snsHidCall(base + 4u);
            started = dev->start(parent);
            if (started && role == PeridotSensorHid::kRoleAccel) accelStartMark(10u);
        }
    }
    if (started) {
        okFlag = 1u;
        return dev;
    }
    if (att) {
        snsHidCall(base + 5u);
        dev->detach(parent);
    }
    snsHidCall(base + 6u);
    OSSafeReleaseNULL(dev);
    return nullptr;
}

static void sensorHidBringupThunk(void *, wait_result_t);

/* Staged telemetry for the peridot-sensor-hid=1 path. Only this boot argument
 * reaches it, so the default boot path prints nothing here. Each mark records a
 * substage number, reads the kernel's native_modload_kext_waits counter and arms
 * a one-shot delayed call that reports the current substage if the bring-up has
 * not finished after kSnsHidStallMs. The timer holds no lock and waits for
 * nothing. */
static const uint32_t kSnsHidStallMs = 8000u;
static thread_call_t gSnsHidStallCall = nullptr;
static volatile uint32_t gSnsHidDone = 0;
static volatile uint32_t gSnsHidWatchdogLost = 0;
static const char * volatile gSnsHidSubName = "none";

static void snsHidStandDown(void) {
    gSnsHidDone = 1u;
    if (gSnsHidStallCall != nullptr) thread_call_cancel(gSnsHidStallCall);
}

static void snsHidStallReport(thread_call_param_t, thread_call_param_t) {
    if (gSnsHidDone) return;
    printf("peridot-sns-hid: stall sub=%u (%s) stg=%u w=%d ld=%d pers=%u m=%d ms=%u parent=%u\n",
           peridot_sns_hid_substage, gSnsHidSubName, peridot_sns_hid_stage, peridot_sns_hid_waits,
           (int)peridot_sns_hid_load_status, peridot_sns_hid_pers_ok,
           peridot_sns_hid_match_ok, peridot_sns_hid_match_ms,
           peridot_sns_hid_parent_is_res);
}

static void snsHidMark(uint32_t sub, const char *what) {
    peridot_sns_hid_substage = sub;
    gSnsHidSubName = what;
    peridot_sns_hid_waits = (&native_modload_kext_waits) ? (int32_t)native_modload_kext_waits : -1;
    printf("peridot-sns-hid: sub=%u %s w=%d\n", sub, what, peridot_sns_hid_waits);
    /* Mark 11 and 12 run inside the ukeClassBegin/ukeClassEnd window, where the
     * kernel kext lock is held. They only print; the timer armed at mark 9 stays
     * pending and reports the current substage if that window never finishes. */
    if (sub == 11u || sub == 12u) return;
    if (gSnsHidStallCall == nullptr) {
        gSnsHidStallCall = thread_call_allocate(snsHidStallReport, nullptr);
    }
    if (gSnsHidStallCall == nullptr) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(kSnsHidStallMs, kMillisecondScale, &deadline);
    thread_call_cancel(gSnsHidStallCall);
    if (thread_call_enter_delayed(gSnsHidStallCall, deadline)) {
        gSnsHidWatchdogLost = gSnsHidWatchdogLost + 1u;
        printf("peridot-sns-hid: watchdog busy sub=%u lost=%u\n", sub, gSnsHidWatchdogLost);
    }
}

extern "C" void peridot_sensor_hid_probe(void) {
    if (peridot_sns_hid_stage) return;
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("peridot-sensor-hid", &enabled, sizeof(enabled)) || enabled != 1u) {
        peridot_sns_hid_stage = 1u;
        return;
    }
    /* Only the boot-argument check stays synchronous. The kext loads, deferred
     * matching and class registration run on their own thread so this call does
     * not hold the boot thread (bsd_init) on a kext load. */
    peridot_sns_hid_stage = 2u;
    thread_t bth = THREAD_NULL;
    if (kernel_thread_start(&sensorHidBringupThunk, nullptr, &bth) == KERN_SUCCESS) {
        thread_deallocate(bth);
        printf("peridot-sns-hid: bring-up thread started\n");
    } else {
        peridot_sns_hid_stage = 7u;
        printf("peridot-sns-hid: bring-up thread start failed\n");
    }
}

static void sensorHidBringupThunk(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "peridot-sns-hid");
    /* bsd_init calls peridot_sensor_hid_probe() from bsd_autoconf(), before the
     * BootLog ring and the USB CDC console exist. Wait on this normal kernel
     * thread before taking the kernel kext lock, the same way PeridotBt's
     * btWorker waits 4s before registering its services. */
    IOSleep(4000);
    snsHidMark(1u, "thread entered");

    snsHidMark(2u, "IOHIDFamily load begin");
    peridot_sns_hid_load_status = OSKext::loadKextWithIdentifier(
        "com.apple.iokit.IOHIDFamily", false, false,
        kOSKextExcludeNone, kOSKextExcludeNone);
    snsHidMark(3u, "IOHIDFamily load end");
    printf("peridot-sns-hid: IOHIDFamily load=%d\n", (int)peridot_sns_hid_load_status);
    if (peridot_sns_hid_load_status != 0) {
        peridot_sns_hid_stage = 3u;
        snsHidStandDown();
        return;
    }
    (void)OSKext::loadKextWithIdentifier(
        "com.apple.iokit.IOHIDEventDriverSafeBoot", false, false,
        kOSKextExcludeNone, kOSKextExcludeNone);
    (void)OSKext::loadKextWithIdentifier(
        "com.apple.iokit.IOHIDEventDriver", false, false,
        kOSKextExcludeNone, kOSKextExcludeNone);
    snsHidMark(4u, "event driver load end");

    snsHidMark(5u, "startDeferredMatches begin");
    IOService::startDeferredMatches();
    snsHidMark(6u, "startDeferredMatches end");

    snsHidMark(7u, "personality register begin");
    peridot_sns_hid_pers_ok = registerSensorHidPersonality() ? 1u : 0u;
    peridot_sns_hid_stage = 4u;
    snsHidMark(8u, "personality register end");
    printf("peridot-sns-hid: personality=%u\n", peridot_sns_hid_pers_ok);

    /* Register this module's classes through the same kernel entry a kext load
     * uses, so this deferred registration takes the kernel's kext lock path
     * instead of a separate one (package/UkeClassRegistration.h). Kernels
     * without the helper fall back to preModLoad/postModLoad. */
    snsHidMark(9u, "ukeClassBegin begin");
    void *handle = ukeClassBegin(g_kernel_kmod_info.name);
    if (!handle) {
        peridot_sns_hid_stage = 5u;
        snsHidMark(10u, "ukeClassBegin=null");
        printf("peridot-sns-hid: ukeClassBegin failed\n");
        snsHidStandDown();
        return;
    }
    snsHidMark(11u, "ukeClassBegin=ok");
    peridot_sensor_hid_static_init();
    snsHidMark(12u, "ukeClassEnd begin");
    OSReturn postRc = ukeClassEnd(handle);
    peridot_sns_hid_stage = 6u;
    snsHidMark(13u, "ukeClassEnd end");
    printf("peridot-sns-hid: ukeClassEnd=%d\n", (int)postRc);

    IOService *parent = nullptr;
    uint64_t matchNs = 0;
    snsHidMark(14u, "waitForMatchingService begin");
    snsHidCall(1u);
    if (OSDictionary *resMatch = IOService::serviceMatching("IOHIDResource")) {
        const uint64_t began = mach_absolute_time();
        snsHidCall(2u);
        parent = IOService::waitForMatchingService(resMatch, 5000000000ULL);
        snsHidCall(3u);
        absolutetime_to_nanoseconds(mach_absolute_time() - began, &matchNs);
        resMatch->release();
    }
    snsHidCall(0u);
    peridot_sns_hid_match_ok = parent ? 1 : 0;
    peridot_sns_hid_match_ms = (uint32_t)(matchNs / 1000000u);
    snsHidMark(15u, "waitForMatchingService end");
    printf("peridot-sns-hid: match IOHIDResource=%s %ums\n",
           parent ? "ok" : "timeout", peridot_sns_hid_match_ms);
    const bool releaseParent = (parent != nullptr);
    peridot_sns_hid_parent_is_res = releaseParent ? 1u : 0u;
    if (!parent) {
        snsHidCall(4u);
        parent = IOService::getResourceService();
        snsHidCall(0u);
    }

    snsHidMark(16u, "device create begin");
    activeAccelDevice     = spawnSensorDevice(parent, PeridotSensorHid::kRoleAccel,        native_hid_as_ok);
    activeGyroDevice      = spawnSensorDevice(parent, PeridotSensorHid::kRoleGyro,         native_hid_gs_ok);
    activeOrientDevice    = spawnSensorDevice(parent, PeridotSensorHid::kRoleOrientation,  native_hid_os_ok);
    activeDevMotionDevice = spawnSensorDevice(parent, PeridotSensorHid::kRoleDeviceMotion, native_hid_dm_ok);
    activeProxDevice      = spawnSensorDevice(parent, PeridotSensorHid::kRoleProximity,    native_hid_prx_ok);
    activeAlsDevice       = spawnSensorDevice(parent, PeridotSensorHid::kRoleAls,          native_hid_als_ok);
    snsHidCall(0u);
    snsHidMark(17u, "device create end");
    printf("peridot-sns-hid: devices as=%u gs=%u os=%u dm=%u prx=%u als=%u\n",
           native_hid_as_ok, native_hid_gs_ok, native_hid_os_ok,
           native_hid_dm_ok, native_hid_prx_ok, native_hid_als_ok);

    if (activeAccelDevice || activeGyroDevice || activeOrientDevice ||
        activeDevMotionDevice || activeProxDevice || activeAlsDevice) {
        thread_t sth = THREAD_NULL;
        snsHidCall(5u);
        if (kernel_thread_start(&sensorHidThreadThunk, nullptr, &sth) == KERN_SUCCESS) {
            snsHidCall(6u);
            thread_deallocate(sth);
        }
        if (&peridot_sensor_set_hid_sink) {
            snsHidCall(7u);
            peridot_sensor_set_hid_sink(&sensorSinkThunk, nullptr);
        }
        snsHidCall(0u);
        peridot_sns_hid_stage = 10u;
    } else {
        peridot_sns_hid_stage = 7u;
    }

    if (releaseParent) parent->release();
    snsHidMark(18u, "done");
    snsHidStandDown();
}

extern "C" uint32_t peridot_sensor_hid_status_text(char *buf, uint32_t cap) {
    if (!buf || cap < 64u) return 0u;
    int n = sns_hid_snprintf(
        buf, cap,
        "SNS-HID: stg=%u ld=%d pers=%u sub=%u call=%u as=%u/%u gs=%u/%u os=%u/%u dm=%u/%u prx=%u/%u als=%u/%u ori=%u chg=%u acc=%u",
        peridot_sns_hid_stage, peridot_sns_hid_load_status, peridot_sns_hid_pers_ok,
        peridot_sns_hid_substage, __atomic_load_n(&gSnsHidCall, __ATOMIC_RELAXED),
        native_hid_as_ok, native_hid_as_open, native_hid_gs_ok, native_hid_gs_open,
        native_hid_os_ok, native_hid_os_open, native_hid_dm_ok, native_hid_dm_open,
        native_hid_prx_ok, native_hid_prx_open, native_hid_als_ok, native_hid_als_open,
        native_hid_cur_orient, native_hid_orient_changes,
        __atomic_load_n(&gAccelStart, __ATOMIC_RELAXED));
    if (n < 0) return 0u;
    uint32_t pos = ((uint32_t)n < cap) ? (uint32_t)n : (cap - 1u);
    buf[pos] = '\0';
    return pos;
}
