/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Registers PeridotBt OSMetaClasses (moved out of __mod_init_func via macho_late_init.py)
 * synchronously via preModLoad -> static_init -> postModLoad during bsd_init (matching
 * PeridotThermalProbe/PeridotAudioProbe/PeridotBatteryProbe so OSMetaClass::preModLoad
 * never races with concurrent OSKext loads), then hands off runtime registration + bring-up
 * to peridot_bt_start() (which defers ctl_register / devfs_make_node onto btWorker). */
#include "PeridotBt.h"
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_bt_static_init(void) __asm__("__GLOBAL__sub_I_PeridotBt.cpp");
extern "C" void peridot_bt_start(void);
extern "C" { extern volatile uint32_t native_bt_stats[16]; }

extern "C" void peridot_bt_probe(void) {
    uint32_t mode = 0u;
    if (!PE_parse_boot_argn("peridot-bt", &mode, sizeof(mode)) || mode == 0u || native_bt_stats[0] != 0u) {
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        native_bt_stats[0] = 0xFAu;
        return;
    }
    peridot_bt_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        native_bt_stats[0] = 0xFBu;
        return;
    }
    peridot_bt_start();
}
