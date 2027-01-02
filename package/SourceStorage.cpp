// SPDX-License-Identifier: BSD-2-Clause-Patent
// Start the source-built UFS adapter after the original storage family loads.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void source_storage_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void source_storage_ufs_init(void) __asm__("__GLOBAL__sub_I_NativeUfs.cpp");
extern "C" void source_storage_ram_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");
extern "C" IOService *native_ufs_source_create(void);
extern "C" bool native_source_root_policies_load(void);
// NativeUfs records how far root start got and the last soft-failure reason.
extern "C" volatile uint32_t native_ufs_root_step;
extern "C" const char *volatile native_ufs_root_failure;

// NativeUfs polls the optional board diagnostic during window reads. The
// minimal kernel does not include it; a weak definition keeps the archive
// linkable and is replaced when the diagnostic component is built in.
extern "C" __attribute__((weak)) void boot_progress_poll(void) {}

// Optional sheng diagnostics (BootLog.c, BootDiagExport.c) reference rings and
// hooks that only the sheng board components define. Weak zero definitions keep
// the source archive linkable on boards that do not build those components.
extern "C" {
__attribute__((weak)) volatile uint32_t native_touch_report_count = 0;
__attribute__((weak)) volatile uint64_t *native_touch_report_ring = nullptr;
__attribute__((weak)) void *sheng_ipc_trace_task = nullptr;
__attribute__((weak)) void *sheng_ipc_trace_task2 = nullptr;
__attribute__((weak)) void (*sheng_ipc_send_hook)(uint32_t, void *, uint32_t) = nullptr;
__attribute__((weak)) void (*sheng_contig_hook)(unsigned int, int, uint64_t, uint64_t, const uintptr_t *, unsigned int) = nullptr;
__attribute__((weak)) volatile uint32_t sheng_idle_sigp_cleared = 0;
__attribute__((weak)) volatile uint32_t sheng_idle_sigp_refused = 0;
__attribute__((weak)) volatile uint32_t sheng_idle_enter[8] = {};
__attribute__((weak)) volatile uint32_t sheng_idle_disallowed[8] = {};
}
// Starts the sheng-log writer (BootLog.c). These used to be weak definitions in this
// object; in the RELEASE link the weak boot_log_tick() stub won over BootLog.c's strong
// definition, so the writer never started. Import the symbols weakly instead: the
// diagnostic archive provides them when BootLog.c is built in, and a board without the
// optional diagnostics resolves them to null and skips the call.
extern "C" void boot_log_tick(unsigned) __attribute__((weak_import));
extern "C" volatile uint32_t boot_log_state __attribute__((weak_import));
extern "C" volatile uint32_t boot_log_rounds __attribute__((weak_import));
extern "C" volatile uint32_t boot_log_errors __attribute__((weak_import));
extern "C" const char *volatile boot_log_open_refusal __attribute__((weak_import));
static inline uint32_t boot_log_state_now(void) { return &boot_log_state ? boot_log_state : 0; }
static inline uint32_t boot_log_rounds_now(void) { return &boot_log_rounds ? boot_log_rounds : 0; }
static inline uint32_t boot_log_errors_now(void) { return &boot_log_errors ? boot_log_errors : 0; }
static inline const char *boot_log_refusal_now(void) { return &boot_log_open_refusal ? boot_log_open_refusal : nullptr; }

// The writer is diagnostic infrastructure.  Losing or stalling it must never
// stop a boot that can otherwise make progress.  `sheng-log-panic=1` is an
// explicit opt-in for runs that want the old fail-fast behaviour.
static bool boot_log_panic_on_stall(void)
{
    uint32_t value = 0;
    return PE_parse_boot_argn("sheng-log-panic", &value, sizeof(value)) && value == 1;
}

static void boot_log_check(void *, wait_result_t)
{
    unsigned waited = 0;
    for (; waited < 30 && !boot_log_rounds_now(); ++waited) {
        if (boot_log_state_now() == 3) break;
        IOSleep(1000);
    }
    if (!boot_log_rounds_now()) {
        if (boot_log_panic_on_stall())
            panic("SourceStorage: sheng-log has no log (state %u, rounds %u, errors %u, open: %s)", boot_log_state_now(),
                  boot_log_rounds_now(), boot_log_errors_now(), boot_log_refusal_now() ? boot_log_refusal_now() : "no refusal");
        return;
    }
    uint32_t last = boot_log_rounds_now();
    for (unsigned still = 0; boot_log_state_now() == 2; IOSleep(1000)) {
        const uint32_t now = boot_log_rounds_now();
        still = now == last ? still + 1 : 0;
        last = now;
        if (still >= 20) {
            if (boot_log_panic_on_stall())
                panic("SourceStorage: sheng-log writer stalled for 20 s after %u rounds (errors %u)", now, boot_log_errors_now());
            return;
        }
    }
}

static const OSMetaClass *storageParent;
static IOService *storageDriver;
static bool attempted;

// Used only by the deferred source IOBlockStorageDevice metaclass constructor.
// The C++ class name stays unchanged for compiler-authored arm64e discriminators.
extern "C" const OSMetaClass *native_source_storage_parent(void)
{
    if (!storageParent) panic("SourceStorage: metaclass initialized before original family");
    return storageParent;
}

// The Data seed the loader placed in /chosen/memory-map. Its disk starts after UFS, whose store window
// keeps the changed pages of the seed when the board enables persistence.
static bool wait_for_disk_media(IOService *disk, unsigned timeout_ms)
{
    for (unsigned waited = 0; waited < timeout_ms; waited += 10) {
        OSDictionary *match = IOService::serviceMatching("IOMedia");
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (it) {
            while (OSObject *obj = it->getNextObject()) {
                IOService *m = OSDynamicCast(IOService, obj);
                if (!m) continue;
                for (IOService *p = m; p; p = p->getProvider()) {
                    if (p == disk) { it->release(); return true; }
                }
            }
            it->release();
        }
        IOSleep(10);
    }
    return false;
}

static void start_data_disk(IOService *provider)
{
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    const bool seed = map && (map->getProperty("PackedRAMDisk") || map->getProperty("RAMDisk"));
    OSSafeReleaseNULL(map);
    if (!seed) return;
    IOService *disk = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NativeRamBlock"));
    if (!disk) panic("SourceStorage: cannot allocate the Data disk");
    const char *step = !disk->init() ? "init" : !disk->attach(provider) ? "attach" : !disk->start(provider) ? "start" : nullptr;
    if (step) panic("SourceStorage: Data disk %s failed", step);
    unsigned waited = 0;
    bool ready = false;
    for (; waited < 5000; waited += 25) {
        if (wait_for_disk_media(disk, 25)) { ready = true; break; }
    }
    printf("SourceStorage: Data disk started before UFS (media=%d waited=%ums)\n", ready ? 1 : 0, waited);
}

extern "C" void native_source_storage_start(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("native-source-storage", &enabled, sizeof(enabled)) || enabled != 1 || attempted)
        return;
    attempted = true;
    OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    if (status != kOSReturnSuccess)
        panic("SourceStorage: IOStorageFamily load failed %x", status);
    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    storageParent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    if (!storageParent || storageParent->getClassSize() != sizeof(IOBlockStorageDevice))
        panic("SourceStorage: original base layout %u differs from source %lu",
              storageParent ? storageParent->getClassSize() : 0, sizeof(IOBlockStorageDevice));

    // Authenticate policies before registering hardware-facing classes. The
    // firmware hands off the envelope; the trusted anchor is compiled in.
    if (!native_source_root_policies_load())
        panic("SourceStorage: root policy handoff or authentication failed");
    status = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
    if (status != kOSReturnSuccess)
        panic("SourceStorage: APFS load failed %x", status);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) panic("SourceStorage: cannot begin class registration");
    source_storage_base_init();
    source_storage_ufs_init();
    source_storage_ram_init();
    status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess)
        panic("SourceStorage: class registration failed %x", status);

    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    if (!provider) panic("SourceStorage: platform root unavailable");
    // Claim disk0 for the 46 GiB persistent Data volume before UFS registers OS windows.
    start_data_disk(provider);
    storageDriver = native_ufs_source_create();
    if (!storageDriver) panic("SourceStorage: cannot allocate UFS service");
    const char *step = !storageDriver->init() ? "init" : !storageDriver->attach(provider) ? "attach" :
                       !storageDriver->start(provider) ? "start" : nullptr;
    if (step)
        panic("SourceStorage: UFS %s failed (root step %u: %s)", step, native_ufs_root_step,
              native_ufs_root_failure ? native_ufs_root_failure : "no reason recorded");
    printf("SourceStorage: UFS started through public IOStorageFamily interface\n");
    // Start the writer as soon as NativeUfs has published the unixnu window.
    // Data-disk registration can wait for APFS and userland dependencies. If
    // it stalls, delaying this call would leave the previous boot's log on
    // disk and remove the only durable evidence for the current boot.
    if (&boot_log_tick) boot_log_tick(0);
    unsigned log = 0;
    thread_t check;
    if (PE_parse_boot_argn("sheng-log", &log, sizeof(log)) && log == 1 &&
        kernel_thread_start(boot_log_check, nullptr, &check) == KERN_SUCCESS)
        thread_deallocate(check);
}
