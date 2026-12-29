/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F296_THERMAL_SCHED / PERIDOT_F297_THERMAL_LATE_INIT:
 * Registers PeridotThermal OSMetaClass (moved out of __mod_init_func via macho_late_init.py)
 * via preModLoad -> static_init -> postModLoad before instantiating PeridotThermal IOService. */
#include "PeridotThermal.h"
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <stdint.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_thermal_static_init(void) __asm__("__GLOBAL__sub_I_PeridotThermal.cpp");
extern "C" { extern volatile int32_t native_thermal_stats[16]; }

extern "C" void peridot_thermal_probe(void) {
    if (native_thermal_stats[0] != 0) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        native_thermal_stats[0] = -10;
        return;
    }
    peridot_thermal_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        native_thermal_stats[0] = -11;
        return;
    }
    peridot_thermal_start();
}
