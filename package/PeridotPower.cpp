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
    constexpr unsigned domainCpus[] = {3, 4, 1};
    unsigned cpufreqMode = 0;
    PE_parse_boot_argn("peridot-cpufreq", &cpufreqMode, sizeof(cpufreqMode));
    const bool allowWrite = cpufreqMode != 0;
    // Android filters its selectable frequencies through OPP, boost and
    // thermal policy. At the firmware handoff publish raw LUT rows separately
    // from the decoded XO frequencies. Only write REG_PERF_STATE (0x320) when
    // explicitly requested via peridot-cpufreq=<1=d0 max, 2=all max, MHz=d0>.
    // Like Uke CpuFreqProbe.cpp, when REG_DCVS_CTRL (0xb0) bit 0 is set each
    // CPU in the domain has its own perf_state row at 0x320 + 4*i; writing
    // only row 0 leaves the secondary cores at the firmware default.
    for (unsigned d = 0; d < 3; ++d) {
        OSSharedPtr<IOMemoryDescriptor> mem(IOMemoryDescriptor::withPhysicalAddress(
            base[d], 4096, allowWrite ? kIODirectionInOut : kIODirectionIn), OSNoRetain);
        OSSharedPtr<IOMemoryMap> map(mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr, OSNoRetain);
        if (!map || !map->getVirtualAddress()) panic("PERIDOT_EPSS_MAP");
        auto regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        const unsigned enabled = regs[0];
        if (enabled == UINT32_MAX) panic("PERIDOT_EPSS_UNAVAILABLE");
        char key[40];
        snprintf(key, sizeof(key), "qcom,epss-domain%u-cpus", d);
        if (!description->setProperty(key, mask[d], 32)) return false;
        snprintf(key, sizeof(key), "qcom,epss-domain%u-enabled", d);
        if (!description->setProperty(key, enabled & 1, 32)) return false;
        if (!(enabled & 1)) {
            printf("peridot-epss: d%u disabled (en=0x%x st=0x%x ps=0x%x dcvs=0x%x)\n",
                   d, enabled, regs[0x20/4], regs[0x320/4], regs[0xb0/4]);
            continue;
        }
        uint32_t rows[40] = {};
        uint32_t frequencies[40] = {};
        unsigned n = 0;
        unsigned bestIdx = 0, normalIdx = 0, targetIdx = 0;
        uint32_t bestKhz = 0, normalKhz = 0, targetKhz = 0, prevKhz = 0;
        const uint32_t capKhz = (cpufreqMode >= 100 && cpufreqMode <= 4000) ? cpufreqMode * 1000u : 0u;
        for (unsigned i = 0; i < 40; ++i) {
            const uint32_t row = rows[i] = regs[0x100/4 + i];
            if (!(row >> 30) || !(row & 255) || row == UINT32_MAX) continue;
            const uint32_t khz = (row & 255) * 19200u;
            if (n > 0 && khz == prevKhz) break;
            prevKhz = khz;
            frequencies[n++] = khz;
            if (khz > bestKhz) { bestKhz = khz; bestIdx = i; }
            // Uke skips turbo rows ((row >> 16) & 7 == 1) for the normal
            // domain vote; thermal-gated boost is not implemented here yet.
            if (((row >> 16) & 7) != 1) {
                if (khz > normalKhz) { normalKhz = khz; normalIdx = i; }
                if (capKhz && khz <= capKhz && khz >= targetKhz) { targetKhz = khz; targetIdx = i; }
            }
        }
        if (!n) panic("PERIDOT_EPSS_EMPTY");
        if (!normalKhz) { normalKhz = bestKhz; normalIdx = bestIdx; }
        if (capKhz && !targetKhz) { targetKhz = frequencies[0]; targetIdx = 0; }
        const uint32_t stBefore = regs[0x20/4];
        const uint32_t psBefore = regs[0x320/4];
        const uint32_t dcvsCtrl = regs[0xb0/4];
        const bool voteThis = (cpufreqMode == 2) || (cpufreqMode == 1 && d == 0) || (capKhz && d == 0);
        if (voteThis) {
            const unsigned idx = capKhz ? targetIdx : normalIdx;
            const uint32_t khz = capKhz ? targetKhz : normalKhz;
            regs[0x320/4] = idx;
            if (dcvsCtrl & 1) {
                for (unsigned c = 1; c < domainCpus[d]; ++c) regs[0x320/4 + c] = idx;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(200);
            const uint32_t stAfter = regs[0x20/4];
            const uint32_t psAfter = regs[0x320/4];
            printf("peridot-epss: d%u voted idx=%u (%u kHz) st=0x%x->0x%x ps=0x%x->0x%x dcvs=0x%x n=%u max=%u\n",
                   d, idx, khz, stBefore, stAfter, psBefore, psAfter, dcvsCtrl, n, bestKhz);
        } else {
            printf("peridot-epss: d%u ro st=0x%x ps=0x%x dcvs=0x%x n=%u min=%u max=%u\n",
                   d, stBefore, psBefore, dcvsCtrl, n, frequencies[0], bestKhz);
        }
        snprintf(key, sizeof(key), "qcom,epss-domain%u-lut", d);
        if (!description->setProperty(key, rows, sizeof(rows))) return false;
        snprintf(key, sizeof(key), "qcom,epss-domain%u-xo-khz", d);
        if (!description->setProperty(key, frequencies, n * sizeof(uint32_t))) return false;
    }
    if (cpufreqMode == 2) {
        // SM8635 DT qcom,dcvs/l3: l3-base=0x17d90000, LUT+0x100, shared vote+0x90.
        OSSharedPtr<IOMemoryDescriptor> mem(IOMemoryDescriptor::withPhysicalAddress(
            0x17d90000, 4096, kIODirectionInOut), OSNoRetain);
        OSSharedPtr<IOMemoryMap> map(mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr, OSNoRetain);
        if (map && map->getVirtualAddress()) {
            auto regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
            unsigned idx = 0, found = 0;
            uint32_t khzOut = 0;
            for (unsigned i = 0; i < 40; ++i) {
                const uint32_t row = regs[0x100/4 + i];
                if (!(row >> 30) || !(row & 255) || row == UINT32_MAX) continue;
                const uint32_t khz = (row & 255) * 19200u;
                if (khz >= khzOut) { khzOut = khz; idx = i; found = 1; }
            }
            if (found) {
                regs[0x90/4] = idx;
                __asm__ volatile("dsb sy" ::: "memory");
                IODelay(200);
                printf("peridot-l3: voted idx=%u (%u kHz) readback=%u\n", idx, khzOut, regs[0x90/4]);
            }
        }
    }
    return true;
}

extern "C" void sheng_pmgr_run(void) {
    unsigned mode = 0, cpus = 0;
    if (!PE_parse_boot_argn("sheng-pmgr", &mode, sizeof(mode)) || mode != 2) return;
    // Single-CPU bring-up carried cpus=1; an smp=1 boot drops that argument (the
    // arm64 topology parser rejects cpus= with cpumask and marks the config
    // modified), so accept an absent or positive cpus= and reject only cpus=0.
    if (PE_parse_boot_argn("cpus", &cpus, sizeof(cpus)) && cpus == 0)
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
