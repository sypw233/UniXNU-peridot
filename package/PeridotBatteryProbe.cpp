/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Registers PeridotBattery OSMetaClass (whose static ctor is moved out of __mod_init_func
 * via macho_late_init.py) and starts the IOPMPowerSource service when peridot-battery=1. */
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_battery_static_init(void) __asm__("__GLOBAL__sub_I_PeridotBattery.cpp");
extern "C" void peridot_battery_start(void);
extern "C" {
volatile int32_t native_battery_stats[16];
volatile int32_t native_charger_stats[16];
volatile int32_t native_usb_phy_stats[4];
volatile int32_t native_wall_charger_stats[16];
}

extern "C" void peridot_battery_probe(void) {
    uint32_t enabled = 0;
    if (!PE_parse_boot_argn("peridot-battery", &enabled, sizeof(enabled)) || enabled != 1u || native_battery_stats[0]) {
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        native_battery_stats[0] = -10;
        return;
    }
    peridot_battery_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        native_battery_stats[0] = -11;
        return;
    }
    peridot_battery_start();
}
