// SPDX-License-Identifier: BSD-2-Clause-Patent
// Peridot (Xiaomi Poco F6 / Redmi Turbo 3, SM8635) wall clock for ArmDTPlatform.
// Ported from UniXNU-sheng BoardClock.cpp and verified against peridot.dts:
//   qcom,spmi@c42d000 (cnfg=0xc42d000, core=0xc400000, chnls=0xc500000, obsrvr=0xc440000, ee=0)
//   qcom,pmk8550@0: rtc@6100 (PPID 0x061, ctrl 0x46 bit 7, counter 0x48..0x4b)
//                   sdam@7100 (PPID 0x071, offset cell 0xbc..0xbf LE32)
// Default mode is 3 (measure | useStored; read-only). The stored offset cell is read
// but never written; persisting to PMIC SDAM requires explicit opt-in via boot-arg
// board-clock=<N> with bit 2 (kStore) set.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include "BoardClock.h"

extern "C" {
void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds)) __attribute__((weak_import));
volatile uint32_t native_board_clock[16];
void peridot_board_clock_probe(void);
uint32_t peridot_board_clock_status_text(char *buf, uint32_t cap);
}

namespace {
constexpr uint64_t kSpmiCore = 0xc400000, kSpmiObs = 0xc440000, kSpmiChn = 0xc500000, kSpmiCnfg = 0xc42d000;
enum : uint32_t { kMeasure = 1, kUseStored = 2, kStore = 4, kDefaultMode = kMeasure | kUseStored };
enum : uint32_t { kRegistered = 1, kMapped = 2, kAsked = 4, kWasSet = 8, kNoArbiter = 0x10 };

struct Window { IOMemoryMap *map; volatile uint32_t *va; };
Window gCore, gCnfg, gObs, gChannel;
br_arbiter gArbiter;
int gRtc = -1, gSdam = -1, gRtcOwner = -1, gSdamOwner = -1;
uint32_t gMode;
bool gModeRead, gOpened;
uint32_t gOffset;
volatile uint8_t gBusy;

void flag(uint32_t bit) { native_board_clock[0] = native_board_clock[0] | bit; }

bool mapWindow(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

uint32_t clockMode() {
    if (!gModeRead) {
        uint32_t value = kDefaultMode;
        PE_parse_boot_argn("board-clock", &value, sizeof(value));
        gMode = value;
        gModeRead = true;
        native_board_clock[1] = value;
        native_board_clock[4] = BC_NOT_TRIED;
        native_board_clock[12] = BC_NOT_TRIED;
    }
    return gMode;
}

bool enter() {
    for (unsigned i = 0; i < 2000; ++i) {
        if (!__atomic_test_and_set(&gBusy, __ATOMIC_ACQUIRE)) return true;
        IODelay(10);
    }
    return false;
}
void leave() { __atomic_clear(&gBusy, __ATOMIC_RELEASE); }

bool openArbiter() {
    if (gOpened) return gRtc >= 0;
    gOpened = true;
    gArbiter.ee = 0;
    if (!mapWindow(gCore, kSpmiCore, 0x3000) || !mapWindow(gCnfg, kSpmiCnfg, 0x4000)) { flag(kNoArbiter); return false; }
    gArbiter.core = gCore.va;
    gArbiter.cnfg = gCnfg.va;
    const uint32_t version = gCore.va[0], apids = gCore.va[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN || !apids || apids > 1024 ||
        !mapWindow(gObs, kSpmiObs, ((uint64_t)BR_OBS_APID_STRIDE * apids + 0xfff) & ~0xfffull)) { flag(kNoArbiter); return false; }
    gRtc = bc_find(&gArbiter, apids, BC_RTC_PPID, &gRtcOwner);
    gSdam = bc_find(&gArbiter, apids, BC_SDAM_PPID, &gSdamOwner);
    native_board_clock[2] = gRtc < 0 ? 0xffff : (uint32_t)gRtc | (uint32_t)gRtcOwner << 16;
    native_board_clock[3] = gSdam < 0 ? 0xffff : (uint32_t)gSdam | (uint32_t)gSdamOwner << 16;
    if ((gMode & kStore) && gSdam >= 0 && gSdamOwner == gArbiter.ee)
        mapWindow(gChannel, kSpmiChn + (uint64_t)BR_CHNL_APID_STRIDE * (uint32_t)gSdam, BR_CHNL_APID_STRIDE);
    flag(kMapped);
    return gRtc >= 0;
}

int clockRead(uint64_t *seconds) {
    const uint32_t m = clockMode();
    flag(kAsked);
    if (!m || !seconds || !enter()) return 1;
    const bool first = native_board_clock[4] == BC_NOT_TRIED;
    uint32_t counter = 0, cell = 0;
    uint64_t now = 0;
    int rc = openArbiter() ? bc_counter(gObs.va, &gArbiter, gRtc, &counter) : 1;
    if (!rc && gOffset) {
        rc = bc_time(counter, gOffset, &now);
    } else if (!rc) {
        rc = gSdam < 0 ? 1 : bc_read_stable(gObs.va, &gArbiter, gSdam, BC_OFFSET_CELL, 4, &cell);
        if (!rc) rc = bc_cell(counter, cell, UINT32_MAX);
        if (!rc) rc = bc_time(counter, cell, &now);
        if (!rc && !(m & kUseStored)) now = 0;
    }
    if (first) {
        native_board_clock[5] = counter;
        native_board_clock[6] = cell;
        native_board_clock[4] = (uint32_t)rc;
        native_board_clock[7] = (uint32_t)now;
    }
    leave();
    if (rc || !now) return 1;
    *seconds = now;
    return 0;
}

void clockSet(uint64_t seconds) {
    const uint32_t m = clockMode();
    flag(kWasSet);
    native_board_clock[8] = native_board_clock[8] + 1;
    native_board_clock[9] = (uint32_t)seconds;
    if (!m || !enter()) return;
    uint32_t counter = 0, offset = 0, cell = 0;
    int rc = openArbiter() ? bc_counter(gObs.va, &gArbiter, gRtc, &counter) : 1;
    native_board_clock[10] = counter;
    if (!rc) rc = bc_offset(seconds, counter, &offset);
    native_board_clock[11] = offset;
    if (rc) { leave(); return; }
    gOffset = offset;
    if (gSdam >= 0 && !bc_read_stable(gObs.va, &gArbiter, gSdam, BC_OFFSET_CELL, 4, &cell)) {
        const int held = bc_cell(counter, cell, seconds + BC_SET_BACK);
        native_board_clock[13] = cell;
        native_board_clock[15] = held == BC_OK ? offset - cell : 0;
        if (m & kStore) {
            uint32_t after = cell;
            const int stored = held == BC_FOREIGN ? BC_FOREIGN : cell == offset ? BC_CURRENT : gSdamOwner != gArbiter.ee ? BC_NOT_OWNER :
                               !gChannel.va ? 1 : bc_store(gObs.va, gChannel.va, &gArbiter, gSdam, gSdamOwner, offset, &after);
            native_board_clock[12] = (uint32_t)stored;
            native_board_clock[13] = after;
            if (stored == BC_OK) native_board_clock[14] = native_board_clock[14] + 1;
        }
    }
    leave();
}

void registerClock() {
    if ((native_board_clock[0] & kRegistered) || !armdt_platform_clock_register) return;
    armdt_platform_clock_register(clockRead, clockSet);
    flag(kRegistered);
}

struct Registration { Registration() { registerClock(); } } gRegistration;

// Howard Hinnant's civil-from-days algorithm for UTC formatting without libc gmtime.
void unixToUtc(uint64_t secs, unsigned &Y, unsigned &M, unsigned &D, unsigned &h, unsigned &m, unsigned &s) {
    s = (unsigned)(secs % 60u); secs /= 60u;
    m = (unsigned)(secs % 60u); secs /= 60u;
    h = (unsigned)(secs % 24u);
    int64_t z = (int64_t)(secs / 24u) + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    D = doy - (153u * mp + 2u) / 5u + 1u;
    M = mp < 10u ? mp + 3u : mp - 9u;
    Y = (unsigned)(y + (M <= 2u ? 1 : 0));
}
}  // namespace

extern "C" void peridot_usb_probe(void) __attribute__((weak_import));
extern "C" void peridot_bt_probe(void) __attribute__((weak_import));
extern "C" void peridot_camera_probe(void) __attribute__((weak_import));

extern "C" void peridot_board_clock_probe(void) {
    registerClock();
    clockMode();
    if (&peridot_usb_probe) {
        peridot_usb_probe();
    }
    if (&peridot_bt_probe) {
        peridot_bt_probe();
    }
    if (&peridot_camera_probe) {
        peridot_camera_probe();
    }
}

extern "C" uint32_t peridot_board_clock_status_text(char *buf, uint32_t cap) {
    if (!buf || cap < 2u) return 0u;
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    unsigned Y = 1970, M = 1, D = 1, h = 0, m = 0, s = 0;
    unixToUtc((uint64_t)sec, Y, M, D, h, m, s);
    uint32_t v[16];
    for (unsigned i = 0; i < 16; ++i) v[i] = native_board_clock[i];
    int n = snprintf(buf, cap,
        "CLOCK: %04u-%02u-%02u %02u:%02u:%02u UTC (epoch=%lu) m=%u st=%x rtc=%u/%u sdam=%u/%u boot(rc=%u cnt=%u cell=%u t=%u) set(n=%u s=%u st_rc=%u n_st=%u)",
        Y, M, D, h, m, s, (unsigned long)sec,
        v[1], v[0], v[2] & 0xffffu, v[2] >> 16, v[3] & 0xffffu, v[3] >> 16,
        v[4], v[5], v[6], v[7], v[8], v[9], v[12], v[14]);
    if (n < 0) return 0u;
    return (uint32_t)n >= cap ? (cap - 1u) : (uint32_t)n;
}
