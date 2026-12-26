// SPDX-License-Identifier: BSD-2-Clause-Patent
// Peridot board probe for AppleKeyStoreState (aks=1, aks-sls=3).
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" IOService *native_keyevents_allocate(void);

static IOService *activeKeyStoreService;
static volatile uint32_t gAksOpened;
static volatile uint32_t gAksRefused;
static volatile uint32_t gAksCalls;
static volatile uint32_t gAksLastSelector;
static volatile int32_t gAksLastResult;

extern "C" bool native_aks_state_enabled(void) {
    unsigned enabled = 0;
    PE_parse_boot_argn("aks", &enabled, sizeof(enabled));
    return enabled == 1;
}

extern "C" uint32_t native_aks_lock_state(void) {
    unsigned sls = 3;
    PE_parse_boot_argn("aks-sls", &sls, sizeof(sls));
    return sls;
}

extern "C" void native_keyevents_open_refused(void) {
    __atomic_add_fetch(&gAksRefused, 1u, __ATOMIC_RELAXED);
}

extern "C" void native_aks_opened(void) {
    uint32_t n = __atomic_add_fetch(&gAksOpened, 1u, __ATOMIC_RELAXED);
    if (n <= 4) {
        printf("peridot-aks: userclient opened #%u\n", n);
    }
}

extern "C" void native_aks_call(uint32_t selector, int32_t result) {
    __atomic_add_fetch(&gAksCalls, 1u, __ATOMIC_RELAXED);
    gAksLastSelector = selector;
    gAksLastResult = result;
}

extern "C" void native_aks_call_detail(uint32_t selector, uint32_t scalar_in_count, uint64_t scalar_in0, int32_t result) {
    (void)selector;
    (void)scalar_in_count;
    (void)scalar_in0;
    (void)result;
}

extern "C" int native_aks_per_user_not_found(void) {
    return 0;
}

extern "C" int native_aks_soft_screen_lock(void) {
    return 0;
}

extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    static const uint8_t id[16] = {
        0x50, 0x45, 0x52, 0x49, 0x44, 0x4f, 0x54, 0x27,
        0x24, 0x41, 0x34, 0x34, 0x36, 0x41, 0x4b, 0x53
    };
    if (!out || capacity < sizeof(id)) return 0;
    memcpy(out, id, sizeof(id));
    return sizeof(id);
}

extern "C" void native_keystore_probe(void) {
    if (activeKeyStoreService || !native_aks_state_enabled()) return;
    IOService *parent = IOService::getResourceService();
    if (!parent) return;
    IOService *svc = native_keyevents_allocate();
    if (!svc) return;
    if (!svc->init()) {
        svc->release();
        return;
    }
    if (!svc->attach(parent)) {
        svc->release();
        return;
    }
    if (!svc->start(parent)) {
        svc->detach(parent);
        svc->release();
        return;
    }
    activeKeyStoreService = svc;
    printf("peridot-aks: AppleKeyStore published (aks=1 sls=%u)\n", native_aks_lock_state());
}
