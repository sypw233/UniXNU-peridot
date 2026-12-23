// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8635 single-CPU bring-up. Read the EPSS tables without changing votes.
// Register layout follows Qualcomm cpufreq-hw (EPSS) and sheng CpuFreqProbe.
#include <IOKit/IOPMGR.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void peridot_power_init(void) __asm__("__GLOBAL__sub_I_PeridotPower.cpp");
static const OSMetaClass *originalParent;

class ApplePMGR : public IOPMGR {
    OSDeclareAbstractStructors(ApplePMGR)
    unsigned char storage[0x738d8 - sizeof(IOPMGR)];
};
extern "C" IOService *peridot_pmgr_nub_create(IORegistryEntry *, ApplePMGR *);

class PeridotPower final : public ApplePMGR {
    OSDeclareDefaultStructors(PeridotPower)
public:
    void enableCPUCore(unsigned, uint64_t) override { unsupported(168); }
    void enableCPUCore(unsigned) override { unsupported(169); }
    void disableCPUCore(unsigned) override { unsupported(170); }
    void enableCPUCluster(unsigned) override { unsupported(171); }
    void disableCPUCluster(unsigned) override { unsupported(172); }
    void initCPUIdle(ml_processor_info_t *) override { unsupported(173); }
    void enterCPUIdle(UInt64 *) override { unsupported(174); }
    void exitCPUIdle(UInt64 *) override { unsupported(175); }
    void updateCPUIdle(UInt64 *) override { unsupported(176); }
    [[noreturn]] static void unsupported(unsigned slot) {
        panic("PERIDOT_PMGR_UNSUPPORTED %u", slot);
    }
    // The final fileset linker inherits the original methods explicitly
    // listed in the D17AP ABI. Unknown hardware operations stop here.
#include "PeridotPowerSlots.inc"
};
static_assert(sizeof(PeridotPower) == 0x738d8, "D17AP PMGR instance size");
PeridotPower::MetaClass PeridotPower::gMetaClass;
const OSMetaClass *const PeridotPower::metaClass = &PeridotPower::gMetaClass;
PeridotPower::MetaClass::MetaClass() : OSMetaClass("PeridotPower", originalParent, sizeof(PeridotPower)) {}
PeridotPower::PeridotPower(const OSMetaClass *meta) : ApplePMGR(meta) {}
PeridotPower::~PeridotPower() {}
const OSMetaClass *PeridotPower::getMetaClass() const { return &gMetaClass; }
OSDefineBasicStructors(PeridotPower, ApplePMGR)
void *PeridotPower::operator new(size_t size) { return OSObject::operator new(size); }
void PeridotPower::operator delete(void *p, size_t size) { OSObject::operator delete(p, size); }

static const OSMetaClass *lookup(const char *name) {
    const OSSymbol *key = OSSymbol::withCString(name);
    if (!key) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(key);
    key->release();
    return meta;
}

static bool describeDomains(IORegistryEntry *description) {
    constexpr uint64_t base[] = {0x17d91000, 0x17d92000, 0x17d93000};
    constexpr unsigned mask[] = {0x07, 0x78, 0x80};
    // Android filters its selectable frequencies through OPP, boost and
    // thermal policy. At the firmware handoff publish raw LUT rows separately
    // from the decoded XO frequencies. Never vote from these observations.
    for (unsigned d = 0; d < 3; ++d) {
        OSSharedPtr<IOMemoryDescriptor> mem(IOMemoryDescriptor::withPhysicalAddress(
            base[d], 4096, kIODirectionIn), OSNoRetain);
        OSSharedPtr<IOMemoryMap> map(mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr, OSNoRetain);
        if (!map || !map->getVirtualAddress()) panic("PERIDOT_EPSS_MAP");
        auto regs = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
        const unsigned enabled = regs[0];
        if (enabled == UINT32_MAX) panic("PERIDOT_EPSS_UNAVAILABLE");
        char key[40];
        snprintf(key, sizeof(key), "qcom,epss-domain%u-cpus", d);
        if (!description->setProperty(key, mask[d], 32)) return false;
        snprintf(key, sizeof(key), "qcom,epss-domain%u-enabled", d);
        if (!description->setProperty(key, enabled & 1, 32)) return false;
        if (!(enabled & 1)) continue;
        uint32_t rows[40] = {};
        uint32_t frequencies[40] = {};
        unsigned n = 0;
        for (unsigned i = 0; i < 40; ++i) {
            const uint32_t row = rows[i] = regs[0x100/4 + i];
            if (!(row >> 30) || !(row & 255) || row == UINT32_MAX) continue;
            frequencies[n++] = (row & 255) * 19200;
        }
        if (!n) panic("PERIDOT_EPSS_EMPTY");
        snprintf(key, sizeof(key), "qcom,epss-domain%u-lut", d);
        if (!description->setProperty(key, rows, sizeof(rows))) return false;
        snprintf(key, sizeof(key), "qcom,epss-domain%u-xo-khz", d);
        if (!description->setProperty(key, frequencies, n * sizeof(uint32_t))) return false;
    }
    return true;
}

extern "C" void sheng_pmgr_run(void) {
    unsigned mode = 0, cpus = 0;
    if (!PE_parse_boot_argn("sheng-pmgr", &mode, sizeof(mode)) || mode != 2) return;
    if (!PE_parse_boot_argn("cpus", &cpus, sizeof(cpus)) || cpus != 1 || originalParent)
        panic("PERIDOT_PMGR_MODE");
    if (OSKextLoadKextWithIdentifier("com.apple.driver.ApplePMGR") != kOSReturnSuccess)
        panic("PERIDOT_PMGR_LOAD_FAILED");
    const auto *base = lookup("ApplePMGRBase"), *nubMeta = lookup("ApplePMGRNub");
    originalParent = lookup("ApplePMGR");
    if (!base || !originalParent || !nubMeta || base->getSuperClass() != &IOPMGR::gMetaClass ||
        originalParent->getSuperClass() != base || nubMeta->getSuperClass() != &IOService::gMetaClass ||
        base->getClassSize() != 0x88 || originalParent->getClassSize() != sizeof(PeridotPower) ||
        nubMeta->getClassSize() != 0x740) panic("PERIDOT_PMGR_ABI");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) panic("PERIDOT_PMGR_PRELOAD");
    peridot_power_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) panic("PERIDOT_PMGR_REGISTER");
    IOService *platform = IOService::getPlatform();
    auto *provider = new PeridotPower;
    auto *description = new IORegistryEntry;
    if (!platform || !provider || !description || !provider->init() || !description->init() ||
        !provider->metaCast(originalParent)) panic("PERIDOT_PMGR_INIT");
    description->setName("peridot-epss");
    if (!describeDomains(description)) panic("PERIDOT_EPSS_TABLE");
    IOService *nub = peridot_pmgr_nub_create(description, provider);
    if (!nub || nub->getMetaClass() != nubMeta) panic("PERIDOT_PMGR_NUB");
    IOService *bound = nullptr;
    memcpy(&bound, reinterpret_cast<const char *>(nub) + 0x88, sizeof(bound));
    if (bound != provider) panic("PERIDOT_PMGR_PROVIDER");
    if (!provider->attach(platform) || !provider->start(platform)) panic("PERIDOT_PMGR_START");
    if (!nub->attach(provider) || !nub->start(provider)) panic("PERIDOT_PMGR_NUB_START");
    provider->registerService(kIOServiceSynchronous);
    nub->registerService(kIOServiceSynchronous);
    auto matching = IOService::serviceMatching("ApplePMGRNub");
    auto matched = matching ? IOService::waitForMatchingService(matching, 1000000) : nullptr;
    OSSafeReleaseNULL(matching);
    if (matched != nub || nub->getProvider() != provider || provider->getProvider() != platform ||
        !(nub->getState() & provider->getState() & kIOServiceRegisteredState)) panic("PERIDOT_PMGR_DISCOVERY");
    OSSafeReleaseNULL(matched);
    description->release();
    // Both service objects remain retained for the lifetime of the platform.
}
