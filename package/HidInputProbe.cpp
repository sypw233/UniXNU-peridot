// SPDX-License-Identifier: BSD-2-Clause-Patent
// Peridot IOHIDDevice touch digitizer bring-up probe (ShengHidInput + Goodix Berlin-D).
#include <IOKit/IOService.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "UkeClassRegistration.h"

extern "C" kmod_info_t g_kernel_kmod_info;

extern "C" void native_hid_input_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" IOService *native_hid_power_key_allocate(void) __attribute__((weak_import));
extern "C" void peridot_hid_buttons_static_init(void) __asm__("__GLOBAL__sub_I_PeridotHidButtons.cpp") __attribute__((weak_import));
extern "C" IOService *peridot_hid_buttons_allocate(void) __attribute__((weak_import));
extern "C" uint32_t peridot_hid_buttons_ready(void) __attribute__((weak_import));
extern "C" int peridot_hid_buttons_inject(uint32_t mask) __attribute__((weak_import));
extern "C" void peridot_buttons_probe(void) __attribute__((weak_import));
extern "C" void peridot_haptics_probe(void) __attribute__((weak_import));
extern "C" void peridot_usb_xdci_probe(void) __attribute__((weak_import));
extern "C" void peridot_ioa2_probe(void) __attribute__((weak_import));

namespace {
// Return a retained driver so it survives iterator teardown and concurrent detach.
IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth)
{
    if (!parent || !depth) {
        return nullptr;
    }
    OSIterator *children = parent->getChildIterator(gIOServicePlane);
    if (!children) {
        return nullptr;
    }
    IORegistryEntry *driver = nullptr;
    while (OSObject *child = children->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) {
            continue;
        }
        if (entry->metaCast("IOHIDEventDriver")) {
            entry->retain();
            driver = entry;
            break;
        }
        driver = findEventDriver(entry, depth - 1);
        if (driver) {
            break;
        }
    }
    children->release();
    return driver;
}

bool setDigitizerProperties(IORegistryEntry *entry)
{
    return entry->setProperty("Built-In", kOSBooleanTrue) &&
           entry->setProperty("DisplayIntegrated", kOSBooleanTrue) &&
           entry->setProperty("PrimaryUsagePage", 0x0dULL, 32) &&
           entry->setProperty("PrimaryUsage", 4ULL, 32);
}

bool publishDigitizer(IORegistryEntry *driver)
{
    // The first-publish callback can race the probe thread. Avoid duplicate
    // property-change notifications and retry if the interface is still attaching.
    static IORegistryEntry *publishedFor = nullptr;
    static bool publishing = false;
    if (__atomic_test_and_set(&publishing, __ATOMIC_ACQUIRE)) {
        return false;
    }
    if (publishedFor != driver) {
        IORegistryEntry *interface = driver->getParentEntry(gIOServicePlane);
        if (interface && setDigitizerProperties(interface) && setDigitizerProperties(driver)) {
            driver->retain();
            OSSafeReleaseNULL(publishedFor);
            publishedFor = driver;
            printf("hid:pub %p\n", driver);
        }
    }
    const bool published = publishedFor == driver;
    __atomic_clear(&publishing, __ATOMIC_RELEASE);
    return published;
}

void digitizerPairGuard(IOService *touch)
{
    for (unsigned attempt = 0; attempt < 750; ++attempt) {
        if (IORegistryEntry *driver = findEventDriver(touch, 4)) {
            const bool published = publishDigitizer(driver);
            driver->release();
            if (published) {
                return;
            }
        }
        IOSleep(20);
    }
}
}  // namespace

extern "C" {
volatile uint32_t native_hid_input_events[8];
volatile int native_hid_input_results[8];
char native_hid_input_registry[2048];
char native_hid_input_props[1024];
volatile uint32_t native_touch_hid_reports;

static void (*gButtonsSink)(void *, uint32_t) = nullptr;
static void *gButtonsSinkCtx = nullptr;
void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *ctx) {
    gButtonsSinkCtx = ctx;
    __atomic_store_n(&gButtonsSink, sink, __ATOMIC_RELEASE);
}
int peridot_remote_button(uint32_t mask) {
    int ok = 0;
    if (&peridot_hid_buttons_ready && &peridot_hid_buttons_inject && peridot_hid_buttons_ready()) {
        ok = peridot_hid_buttons_inject(mask & 0x0eu);
    }
    void (*sink)(void *, uint32_t) = __atomic_load_n(&gButtonsSink, __ATOMIC_ACQUIRE);
    if (sink && (!ok || (mask & 1u))) {
        sink(gButtonsSinkCtx, ok ? (mask & 1u) : mask);
        ok = 1;
    }
    return ok;
}
uint32_t peridot_remote_button_ready(void) {
    if (&peridot_hid_buttons_ready && peridot_hid_buttons_ready()) return 1u;
    return (__atomic_load_n(&gButtonsSink, __ATOMIC_ACQUIRE) != nullptr) ? 1u : 0u;
}

bool native_hid_input_requested(void)
{
    unsigned v = 0;
    return (PE_parse_boot_argn("offline-hid-input", &v, sizeof(v)) && v == 1) ||
           (PE_parse_boot_argn("touch-hid", &v, sizeof(v)) && v == 1);
}

void native_hid_input_observed(unsigned stage, int status)
{
    if (stage < 8) {
        native_hid_input_events[stage] = native_hid_input_events[stage] + 1;
        native_hid_input_results[stage] = status;
    }
}

void native_hid_live_checkpoint(IOService *service)
{
    native_hid_input_observed(7, service ? 0 : -1);
    // The keyboard timer also calls this checkpoint.
    if (service && service->getProperty("DisplayIntegrated") == kOSBooleanTrue) {
        if (IORegistryEntry *driver = findEventDriver(service, 4)) {
            publishDigitizer(driver);
            driver->release();
        }
    }
}
}

namespace {
bool gHidProbed = false;

void addTouchEventDriverPersonality()
{
    if (!gIOCatalogue) {
        return;
    }
    OSDictionary *dict = OSDictionary::withCapacity(8);
    OSDictionary *pair = OSDictionary::withCapacity(2);
    OSArray *pairs = OSArray::withCapacity(1);
    OSArray *drivers = OSArray::withCapacity(1);
    OSString *bundle = OSString::withCString("com.apple.iokit.IOHIDFamily");
    OSString *ioClass = OSString::withCString("IOHIDEventDriver");
    OSString *provider = OSString::withCString("IOHIDInterface");
    OSString *transport = OSString::withCString("SPI");
    OSString *product = OSString::withCString("Offline touch digitizer");
    OSNumber *page = OSNumber::withNumber(13ULL, 32);
    OSNumber *usage = OSNumber::withNumber(4ULL, 32);
    OSNumber *score = OSNumber::withNumber(100000ULL, 32);
    if (dict && pair && pairs && drivers && bundle && ioClass && provider && transport && product && page && usage && score) {
        pair->setObject("DeviceUsagePage", page);
        pair->setObject("DeviceUsage", usage);
        pairs->setObject(pair);
        dict->setObject("CFBundleIdentifier", bundle);
        dict->setObject("IOClass", ioClass);
        dict->setObject("IOProviderClass", provider);
        dict->setObject("Transport", transport);
        dict->setObject("Product", product);
        dict->setObject("DeviceUsagePairs", pairs);
        dict->setObject("IOProbeScore", score);
        drivers->setObject(dict);
        bool ok = gIOCatalogue->addDrivers(drivers, true);
        printf("hid:cat=%u\n", ok ? 1u : 0u);
    }
    OSSafeReleaseNULL(score);
    OSSafeReleaseNULL(usage);
    OSSafeReleaseNULL(page);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(provider);
    OSSafeReleaseNULL(ioClass);
    OSSafeReleaseNULL(bundle);
    OSSafeReleaseNULL(drivers);
    OSSafeReleaseNULL(pairs);
    OSSafeReleaseNULL(pair);
    OSSafeReleaseNULL(dict);
}

void hidProbeThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "peridot-hid");
    OSReturn r1 = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    OSReturn r2 = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver");
    printf("peridot-hid: kexts IOHIDFamily=%d IOHIDEventDriver=%d\n", (int)r1, (int)r2);
    /* Register through the same kernel entry a kext load uses, so this
     * deferred registration takes the kernel's own kext lock path rather than
     * a device-side ordering (package/UkeClassRegistration.h). Kernels without
     * the helper fall back to preModLoad/postModLoad. */
    void *handle = ukeClassBegin(g_kernel_kmod_info.name);
    if (!handle) {
        printf("peridot-hid: ukeClassBegin failed\n");
        thread_terminate(current_thread());
        return;
    }
    unsigned buttonsMode = 0;
    PE_parse_boot_argn("buttons", &buttonsMode, sizeof(buttonsMode));
    native_hid_input_static_init();
    if (buttonsMode == 1u && &peridot_hid_buttons_static_init) {
        peridot_hid_buttons_static_init();
    }
    OSReturn postRc = ukeClassEnd(handle);
    if (postRc != kOSReturnSuccess) {
        printf("peridot-hid: ukeClassEnd failed=%d\n", (int)postRc);
        thread_terminate(current_thread());
        return;
    }

    IOService *parent = IOService::getResourceService();
    if (!parent) {
        printf("peridot-hid: no resource service\n");
        thread_terminate(current_thread());
        return;
    }

    if (buttonsMode == 1u && &peridot_hid_buttons_allocate) {
        IOService *btns = peridot_hid_buttons_allocate();
        bool bok = false;
        if (btns && btns->init() && btns->attach(parent)) {
            if (btns->start(parent)) { btns->registerService(); bok = true; }
            else btns->detach(parent);
        }
        printf("peridot-hid: hardware buttons started=%u\n", bok ? 1u : 0u);
        if (bok && &peridot_buttons_probe) peridot_buttons_probe();
    }
    if (&peridot_haptics_probe) peridot_haptics_probe();
    if (&peridot_usb_xdci_probe) peridot_usb_xdci_probe();
    if (&peridot_ioa2_probe) peridot_ioa2_probe();

    unsigned touchHid = 0;
    PE_parse_boot_argn("touch-hid", &touchHid, sizeof(touchHid));
    if (touchHid == 1) {
        addTouchEventDriverPersonality();
        IOService *touch = native_hid_touch_allocate();
        bool ok = false;
        if (touch && touch->init() && touch->attach(parent)) {
            if (touch->start(parent)) {
                touch->registerService();
                digitizerPairGuard(touch);
                ok = true;
            } else {
                touch->detach(parent);
            }
        }
        printf("peridot-hid: touch digitizer started=%u\n", ok ? 1u : 0u);
    }

    unsigned usbMode = 0;
    unsigned usbPkey = 0;
    PE_parse_boot_argn("peridot-usb", &usbMode, sizeof(usbMode));
    PE_parse_boot_argn("peridot-usb-pkey", &usbPkey, sizeof(usbPkey));
    /* Disabled by default until a matching IOHIDEventDriver personality exists (r12-r14 left IOHIDInterface busy=1). */
    if (usbPkey == 1u && usbMode >= 3u && &native_hid_power_key_allocate) {
        IOService *pkey = native_hid_power_key_allocate();
        bool pok = false;
        if (pkey && pkey->init() && pkey->attach(parent)) {
            if (pkey->start(parent)) { pkey->registerService(); pok = true; }
            else pkey->detach(parent);
        }
        printf("peridot-hid: consumer buttons started=%u\n", pok ? 1u : 0u);
    }
    unsigned kbdHid = 0;
    PE_parse_boot_argn("offline-hid-input", &kbdHid, sizeof(kbdHid));
    if (kbdHid == 1) {
        IOService *kbd = native_hid_input_allocate();
        bool ok = false;
        if (kbd && kbd->init() && kbd->attach(parent)) {
            if (kbd->start(parent)) {
                kbd->registerService();
                ok = true;
            } else {
                kbd->detach(parent);
            }
        }
        printf("peridot-hid: keyboard/home service started=%u\n", ok ? 1u : 0u);
    }
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void native_hid_input_probe(void)
{
    if (gHidProbed || !native_hid_input_requested()) {
        return;
    }
    gHidProbed = true;
    thread_t thread = nullptr;
    if (kernel_thread_start(hidProbeThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}
