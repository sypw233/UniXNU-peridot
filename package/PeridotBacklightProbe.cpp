/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Registers PeridotBacklightBase OSMetaClass (whose static ctor is moved out of __mod_init_func
 * via macho_late_init.py) and starts the AppleARMBacklight DSI service when peridot-backlight>=1. */
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_backlight_static_init(void) __asm__("__GLOBAL__sub_I_PeridotBacklight.cpp");
extern "C" void peridot_backlight_start(uint32_t mode);
extern "C" { extern volatile int32_t native_backlight_stats[16]; }

extern "C" void peridot_backlight_probe(void) {
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("peridot-backlight", &mode, sizeof(mode)) || mode == 0u || native_backlight_stats[0]) {
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        native_backlight_stats[0] = -10;
        return;
    }
    peridot_backlight_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        native_backlight_stats[0] = -11;
        return;
    }
    peridot_backlight_start(mode);
}
