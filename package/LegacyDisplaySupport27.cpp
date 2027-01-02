// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board support for the peridot iOS 27 Legacy display binding.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("peridot-fb: default surface factory failed\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("peridot-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
extern "C" {char boot_progress_ext[8][48];}
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
// A weak definition leaves a dyld weak-bind import even in a kernel with
// no Adreno provider. Resolve the GOP-only fallback locally in that build.
#if !defined(PERIDOT_HAS_ADRENO)
extern "C" bool native_adreno_fences(uint32_t *,uint32_t *) {return false;}
#endif
extern "C" bool native_adreno_both_rings_fences(uint32_t *,uint32_t *,uint32_t *,uint32_t *) {return false;}
extern "C" uint32_t native_adreno_ring_done_lockfree(unsigned) {return 0;}
extern "C" void native_adreno_scanout_released(uint32_t) {}
extern "C" bool native_dpu_query_ubwc_surface(void *,uint32_t *,uint32_t *,uint32_t *,uint32_t *,uint64_t *,uint64_t *,uint32_t *,uint32_t *) {return false;}
extern "C" bool native_dpu_retain_ubwc_companion(void *,uint32_t,void **) {return false;}
extern "C" void native_dpu_set_scanout_slot(unsigned,uint32_t) {}
extern "C" bool native_dpu_ubwc_companion_matches(void *,void *) {return false;}
extern "C" bool native_dpu_ubwc_ready(void) {return false;}
extern "C" void native_legacy_gpu_fence_irq(uint32_t) {}
extern "C" OSObject *native_legacy_surface_copy_value(OSObject *,const char *,uint32_t *) {return nullptr;}
extern "C" void peridot_backlight_set_level(uint32_t raw) __attribute__((weak_import));
extern "C" void peridot_backlight_set_nits(uint32_t nits_q16) __attribute__((weak_import));
extern "C" void qcom_dsi_backlight_set_level(uint32_t raw) { if (&peridot_backlight_set_level) peridot_backlight_set_level(raw); }
extern "C" void qcom_dsi_backlight_set_nits(uint32_t nits_q16) { if (&peridot_backlight_set_nits) peridot_backlight_set_nits(nits_q16); }
extern "C" void sheng_backlight_set_level(uint32_t raw) { if (&peridot_backlight_set_level) peridot_backlight_set_level(raw); }
extern "C" void sheng_display_standby_notify(bool) {}
extern "C" void sheng_display_standby_wait_awake(uint32_t) {}
extern "C" void sheng_dpu_vblank_arm(bool) {}
extern "C" uint64_t sheng_dpu_vblank_last_abs(void) {return 0;}
extern "C" int sheng_dpu_vblank_register(void (*)(void *), void *) {return -1;}
extern "C" void sheng_gpu_note_display_wait(uint32_t) {}
extern "C" bool sheng_sched_has_active_gpu_render(void) {return false;}
