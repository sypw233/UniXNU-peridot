/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F252_P4_AUDIO: Registers IOAudio2Device + IOAudio2DeviceUserClient OSMetaClasses
 * (moved out of __mod_init_func via macho_late_init.py) and starts Speaker service when peridot-audio>=1. */
#include "PeridotAudioReach.h"
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_audio_static_init(void) __asm__("__GLOBAL__sub_I_PeridotAudio.cpp");

extern "C" void peridot_audio_probe(void) {
    uint32_t ioa2 = 0;
    if (PE_parse_boot_argn("peridot-ioa2", &ioa2, sizeof(ioa2)) && ioa2 == 1u) return;
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("peridot-audio", &mode, sizeof(mode)) || mode == 0u || native_audio_stats[0]) {
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        native_audio_stats[0] = -10;
        return;
    }
    peridot_audio_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        native_audio_stats[0] = -11;
        return;
    }
    peridot_audio_start(mode);
}
