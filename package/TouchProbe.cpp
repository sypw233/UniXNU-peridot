// SPDX-License-Identifier: BSD-2-Clause-Patent
// Default-off peridot touch bring-up: GENI SE4 SPI, Goodix Berlin-D, RPMh supplies, TLMM pins.
// `peridot-touch=<n>`: 1 power and pins, 2 clocks, 3 GENI identity and chip probe, 4 report processing.
// `peridot-touch-hz=N`, `peridot-touch-flip=N` (1 mirror x, 2 mirror y), `peridot-touch-ms=N`.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "TouchKernelLibc.h"
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
extern "C" {
#include "GeniSpi.h"
#include "GoodixBerlin.h"
#include "TouchBoard.h"
}

extern "C" {
uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
volatile uint32_t native_touch_seq, native_touch_count, native_touch_stage_req, native_touch_stage_done,
    native_touch_frames, native_touch_valid;
volatile int native_touch_error;
volatile int native_touch_last_x = -1, native_touch_last_y = -1;
volatile int native_touch_xs[TB_TOUCH_SLOTS], native_touch_ys[TB_TOUCH_SLOTS], native_touch_ids[TB_TOUCH_SLOTS];
// [0]=ctrl [1]=loops [2]=poll_errs [3]=recovers [4]=last_poll [5]=swipes
// [6]=tx_phys_pfn [7]=rx_phys_pfn [8]=snap_irq [9]=snap_dma_tx [10]=snap_dma_rx [11]=snap_status
// [12]=gpio129_low [13]=fts_read_ok [14]=fts_non_ff [15]=fts_sample_b0_b3
volatile uint32_t native_touch_diag[16];
void peridot_power_note_touch_activity(void) __attribute__((weak_import));
}

namespace {

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

bool mapRegion(uint64_t phys, uint64_t length, Region &region)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);

    if (!memory) {
        return false;
    }
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}

uint32_t rd32(uintptr_t base, uint32_t reg)
{
    return *reinterpret_cast<volatile uint32_t *>(base + reg);
}

void wr32(uintptr_t base, uint32_t reg, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

Region gGcc, gTlmm, gWrapper, gSe, gRsc, gCmdDb, gSmmu;
OSSharedPtr<IOBufferMemoryDescriptor> gDmaTx, gDmaRx;
uintptr_t gcc, tlmm, se, rsc, cmd_db;
struct geni_spi gSpi;
struct goodix_berlin_chip gChip;
uint32_t gSeSourceHz, gSeClockSelect;
unsigned gFlip;
enum TouchController { kCtrlNone = 0, kCtrlFocalTech = 1, kCtrlGoodix = 2 };
TouchController gController = kCtrlNone;
void (*gTouchSink)(void *);
void *gTouchSinkContext;
volatile uint32_t gRemoteTouchActive = 0u;
volatile uint32_t gRemoteTouchDirty = 0u;
volatile int32_t  gRemoteTouchX = 0;
volatile int32_t  gRemoteTouchY = 0;
volatile uint64_t gRemoteTouchDeadlineMs = 0ULL;
uint64_t touchNowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void cacheClean(void *, void *virt, size_t len)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void cacheCleanInval(void *, void *virt, size_t len)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool smmuBypassStream(uint16_t stream)
{
    if (!gSmmu.va && !mapRegion(TB_APPS_SMMU_BASE, TB_APPS_SMMU_SIZE, gSmmu)) {
        return false;
    }
    uintptr_t smmu = gSmmu.va;
    uint32_t idr0 = rd32(smmu, 0x20);
    uint32_t idr1 = rd32(smmu, 0x24);
    unsigned count = idr0 & 0xffu;
    if (count > 128) {
        count = 128;
    }
    unsigned banks = idr1 & 0xffu;
    unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (!count || banks < 2 || banks > 128 || (pages + banks) * 4096u > TB_APPS_SMMU_SIZE) {
        return false;
    }
    uint64_t usedLo = 0, usedHi = 0;
    unsigned slot = ~0u;
    bool reuse = false;
    for (unsigned i = 0; i < count; i++) {
        uint32_t smr = rd32(smmu, 0x800 + 4 * i);
        if (!(smr & 0x80000000u)) {
            if (slot == ~0u) {
                slot = i;
            }
            continue;
        }
        uint32_t s2cr = rd32(smmu, 0xc00 + 4 * i);
        uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((smr ^ stream) & 0xffffu & ~mask) == 0 && mask == 0) {
            slot = i;
            if (((s2cr >> 16) & 3u) == 0) {
                unsigned existingBank = s2cr & 0xffu;
                uintptr_t cb = (pages + existingBank) * 4096u;
                if (existingBank < banks && (rd32(smmu, cb) & 1u) == 0 && rd32(smmu, 0x1800 + 4 * existingBank) == 1u) {
                    return true;
                }
            }
            reuse = true;
            continue;
        }
        if (((s2cr >> 16) & 3u) == 0) {
            unsigned b = s2cr & 0xffu;
            if (b < 64) {
                usedLo |= (1ULL << b);
            } else if (b < 128) {
                usedHi |= (1ULL << (b - 64));
            }
        }
    }
    if (slot == ~0u) {
        return false;
    }
    unsigned bank = ~0u;
    for (int b = static_cast<int>(banks) - 1; b >= 0; b--) {
        bool used = (b < 64) ? ((usedLo & (1ULL << b)) != 0) : ((usedHi & (1ULL << (b - 64))) != 0);
        if (used) {
            continue;
        }
        uintptr_t cb = (pages + static_cast<unsigned>(b)) * 4096u;
        if ((rd32(smmu, cb) & 1u) == 0) {
            bank = static_cast<unsigned>(b);
            break;
        }
    }
    if (bank == ~0u) {
        return false;
    }
    uintptr_t cb = (pages + bank) * 4096u;
    wr32(smmu, cb, 0);
    wr32(smmu, 0x1800 + 4 * bank, 1);
    wr32(smmu, 0x1000 + 4 * bank, 0x10000);
    wr32(smmu, 0xc00 + 4 * slot, bank);
    if (!reuse) {
        wr32(smmu, 0x800 + 4 * slot, 0x80000000u | stream);
    }
    uint32_t smrRb = rd32(smmu, 0x800 + 4 * slot);
    uint32_t s2crRb = rd32(smmu, 0xc00 + 4 * slot);
    printf("tp:smmu %x s%u b%u\n", stream, slot, bank);
    return smrRb == (0x80000000u | stream) && s2crRb == bank;
}

// V57AP is a 16 KiB page kernel: the SE DMA master resolves whole pages, so TX
// and RX each own one full page instead of sharing one 4 KiB granule of the same
// physical page (whose cache lines the CPU and the engine then fight over).
constexpr size_t kDmaBufBytes = 16384;

bool allocDmaBuf(OSSharedPtr<IOBufferMemoryDescriptor> &holder, uint8_t *&virt, uint64_t &phys)
{
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withOptions(
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kDmaBufBytes, kDmaBufBytes);
    if (!md) {
        return false;
    }
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        return false;
    }
    IOByteCount segLen = 0;
    phys = md->getPhysicalSegment(0, &segLen);
    virt = static_cast<uint8_t *>(md->getBytesNoCopy());
    if (!phys || !virt || segLen < kDmaBufBytes) {
        md->complete(kIODirectionInOut);
        md->release();
        return false;
    }
    holder = OSSharedPtr<IOBufferMemoryDescriptor>(md, OSNoRetain);
    return true;
}

constexpr uint32_t kGccVote = TB_GCC_VOTE_ENABLE;
constexpr uint32_t kGccGpll0Enable = TB_GCC_GPLL0_ENABLE;
constexpr uint32_t kGccGpll0Mode = TB_GCC_GPLL0_MODE;
constexpr uint32_t kS4Rcg = TB_S4_RCG;

uint32_t ioRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t value) { wr32(reinterpret_cast<uintptr_t>(ctx), reg, value); }
void ioDelayUs(void *, unsigned us) { IODelay(us); }

void gpioConfigure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
    wr32(tlmm, tb_tlmm_ctl(pin), pull | function << 2 | (ma / 2 - 1) << 6 | (output ? 1u << 9 : 0));
}

void gpioSet(unsigned pin, bool high) { wr32(tlmm, tb_tlmm_ctl(pin) + 4, high ? 2 : 0); }

// ---- RPMh (RSC v3.0) -----------------------------------------------------------------------------

#define TCS_ID                  0
#define TCS(reg)                (rsc + 0xd00 + 672 * TCS_ID + (reg))
#define TCS_COMMON(reg)         (rsc + 0xd00 + (reg))
#define TCS_IRQ_ENABLE          0x00
#define TCS_IRQ_STATUS          0x04
#define TCS_IRQ_CLEAR           0x08
#define TCS_WAIT_FOR_COMPLETION 0x20
#define TCS_CONTROL             0x24
#define TCS_CONTROL_ENABLE      (1u << 16)
#define TCS_CONTROL_TRIGGER     (1u << 24)
#define TCS_CMD_ENABLE          0x2c
#define TCS_CMD_MSGID(n)        (0x34 + 24 * (n))
#define TCS_CMD_ADDR(n)         (TCS_CMD_MSGID(n) + 4)
#define TCS_CMD_DATA(n)         (TCS_CMD_MSGID(n) + 8)
#define MSGID_WRITE_4_BYTES     0x10008
#define MSGID_RESPONSE          0x100
#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

struct cmd_db_slave {
    uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
    uint32_t version;
    uint8_t magic[4];
    struct cmd_db_slave slave[8];
    uint32_t checksum, reserved;
};
struct cmd_db_entry {
    char id[8];
    uint32_t priority[2];
    uint32_t address;
    uint16_t length, offset;
};

uint32_t rpmhAddress(const char *name)
{
    const struct cmd_db_header *db = reinterpret_cast<const struct cmd_db_header *>(cmd_db);
    const uint8_t *data = reinterpret_cast<const uint8_t *>(db + 1);
    char id[8] = {};

    if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
        printf("peridot-touch: no command database (magic %02x %02x %02x %02x)\n", db->magic[0], db->magic[1],
            db->magic[2], db->magic[3]);
        return 0;
    }
    for (unsigned i = 0; i < 7 && name[i]; i++) {
        id[i] = name[i];
    }
    for (unsigned s = 0; s < 8; s++) {
        const struct cmd_db_slave *slave = &db->slave[s];
        const struct cmd_db_entry *entry;

        if (slave->id == 0 || (uint32_t)slave->header_offset >= TB_CMD_DB_SIZE - 0x1000 || slave->count > 512) {
            continue;
        }
        entry = reinterpret_cast<const struct cmd_db_entry *>(data + slave->header_offset);
        for (unsigned i = 0; i < slave->count; i++) {
            if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
                return entry[i].address;
            }
        }
    }
    return 0;
}

bool rpmhWait(uint32_t reg, uint32_t mask, uint32_t value, const char *what)
{
    for (int i = 0; i < 2000; i++) {
        if ((rd32(TCS_COMMON(reg), 0) & mask) == value) {
            return true;
        }
        IODelay(100);
    }
    printf("peridot-touch: RPMh timeout waiting for %s (register %#x = %#x)\n", what, reg, rd32(TCS_COMMON(reg), 0));
    return false;
}

bool rpmhWrite(const uint32_t *address, const uint32_t *data, unsigned count)
{
    uint32_t irqEnable = rd32(TCS_COMMON(TCS_IRQ_ENABLE), 0);
    uint32_t irqBit = 1u << TCS_ID;
    bool done;

    wr32(TCS(TCS_CMD_ENABLE), 0, 0);
    wr32(TCS(TCS_WAIT_FOR_COMPLETION), 0, 0);
    wr32(TCS(TCS_CONTROL), 0, rd32(TCS(TCS_CONTROL), 0) & ~TCS_CONTROL_TRIGGER);
    wr32(TCS(TCS_CONTROL), 0, rd32(TCS(TCS_CONTROL), 0) & ~TCS_CONTROL_ENABLE);
    wr32(TCS_COMMON(TCS_IRQ_CLEAR), 0, irqBit);
    for (unsigned i = 0; i < count; i++) {
        wr32(TCS(TCS_CMD_MSGID(i)), 0, MSGID_WRITE_4_BYTES | MSGID_RESPONSE);
        wr32(TCS(TCS_CMD_ADDR(i)), 0, address[i]);
        wr32(TCS(TCS_CMD_DATA(i)), 0, data[i]);
    }
    wr32(TCS(TCS_WAIT_FOR_COMPLETION), 0, (1u << count) - 1);
    wr32(TCS(TCS_CMD_ENABLE), 0, (1u << count) - 1);
    wr32(TCS_COMMON(TCS_IRQ_ENABLE), 0, irqEnable | irqBit);
    wr32(TCS(TCS_CONTROL), 0, TCS_CONTROL_ENABLE);
    wr32(TCS(TCS_CONTROL), 0, TCS_CONTROL_ENABLE | TCS_CONTROL_TRIGGER);
    done = rpmhWait(TCS_IRQ_STATUS, irqBit, irqBit, "the request");
    wr32(TCS(TCS_CONTROL), 0, rd32(TCS(TCS_CONTROL), 0) & ~TCS_CONTROL_TRIGGER);
    wr32(TCS(TCS_CONTROL), 0, rd32(TCS(TCS_CONTROL), 0) & ~TCS_CONTROL_ENABLE);
    wr32(TCS(TCS_CMD_ENABLE), 0, 0);
    wr32(TCS(TCS_WAIT_FOR_COMPLETION), 0, 0);
    wr32(TCS_COMMON(TCS_IRQ_CLEAR), 0, irqBit);
    wr32(TCS_COMMON(TCS_IRQ_ENABLE), 0, irqEnable);
    return done;
}

bool regulatorOn(const char *name, uint32_t millivolts)
{
    uint32_t base = rpmhAddress(name);
    uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
    uint32_t data[3] = { millivolts, 1, VRM_MODE_LDO_HPM };

    if (base == 0 || (base >> 16 & 0xf) != 4) {
        printf("peridot-touch: RPMh has no regulator \"%s\" (address %#x)\n", name, base);
        return false;
    }
    if (!rpmhWrite(address, data, 3)) {
        return false;
    }
    printf("peridot-touch: %s on (%u mV)\n", name, millivolts);
    return true;
}

bool rpmhMaps()
{
    if (!rsc && !mapRegion(TB_RSC_BASE, TB_RSC_SIZE, gRsc)) {
        return false;
    }
    if (!cmd_db && !mapRegion(TB_CMD_DB_BASE, TB_CMD_DB_SIZE, gCmdDb)) {
        return false;
    }
    rsc = gRsc.va;
    cmd_db = gCmdDb.va;
    return rsc != 0 && cmd_db != 0;
}

// ---- board power and clocks ---------------------------------------------------------------------

bool powerOn()
{
    gpioSet(TB_GPIO_RESET, false);
    gpioConfigure(TB_GPIO_RESET, 0, 3, 8, true);
    gpioConfigure(TB_GPIO_INT, 0, 3, 8, false);
    if (!rpmhMaps()) {
        printf("peridot-touch: cannot map the RPMh\n");
        return false;
    }
    if (!regulatorOn("ldob23", 1800)) {
        return false;
    }
    IOSleep(3);
    if (!regulatorOn("ldob13", 3300)) {
        return false;
    }
    IOSleep(10);
    gpioSet(TB_GPIO_RESET, false);
    IOSleep(15);
    gpioSet(TB_GPIO_RESET, true);
    IOSleep(100);
    return true;
}

bool clocksOn()
{
    wr32(gcc, kGccGpll0Enable, rd32(gcc, kGccGpll0Enable) | 1u);
    for (int i = 0; i < 1000 && !(rd32(gcc, kGccGpll0Mode) & (1u << 31)); i++) {
        IODelay(10);
    }
    wr32(gcc, kGccVote, rd32(gcc, kGccVote) | TB_VOTE_CORE_2X | TB_VOTE_CORE | TB_VOTE_M_AHB | TB_VOTE_S_AHB);
    if (rd32(gcc, kS4Rcg + TB_RCG_DFSR_CMD) & 1u) {
        for (uint32_t level = 0; level < TB_DFS_LEVELS; level++) {
            uint32_t cfg = rd32(gcc, kS4Rcg + TB_RCG_PERF_CFG(level));
            uint32_t m = rd32(gcc, kS4Rcg + TB_RCG_PERF_M(level));
            uint32_t n = rd32(gcc, kS4Rcg + TB_RCG_PERF_N(level));
            uint64_t hz = tb_rcg_rate(cfg, m, n);

            if (hz >= 4000000 && level < 8 && (gSeSourceHz == 0 || hz < gSeSourceHz)) {
                gSeSourceHz = static_cast<uint32_t>(hz);
                gSeClockSelect = level;
            }
        }
        if (gSeSourceHz == 0) {
            printf("peridot-touch: the SE4 DFS table has no usable rate\n");
            return false;
        }
    } else {
        wr32(gcc, kS4Rcg + TB_RCG_CFG, (rd32(gcc, kS4Rcg + TB_RCG_CFG) & ~0x371fu) | 1u);
        wr32(gcc, kS4Rcg + TB_RCG_CMD, rd32(gcc, kS4Rcg + TB_RCG_CMD) | 1u);
        for (int i = 0; i < 500 && (rd32(gcc, kS4Rcg + TB_RCG_CMD) & 1u); i++) {
            IODelay(10);
        }
        if (rd32(gcc, kS4Rcg + TB_RCG_CMD) & 1u) {
            printf("peridot-touch: the SE4 clock does not take its configuration\n");
            return false;
        }
        gSeSourceHz = 19200000;
        gSeClockSelect = 0;
    }
    wr32(gcc, kGccVote, rd32(gcc, kGccVote) | TB_VOTE_SE4);
    for (int i = 0; i < 1000; i++) {
        if (!(rd32(gcc, TB_HALT_SE4) & TB_CBCR_CLK_OFF)) {
            printf("peridot-touch: SE4 source %u Hz, DFS level %u\n", gSeSourceHz, gSeClockSelect);
            return true;
        }
        IODelay(10);
    }
    printf("peridot-touch: SE4 clock stays off (%#x), wrapper %#x %#x %#x %#x\n", rd32(gcc, TB_HALT_SE4),
        rd32(gcc, TB_HALT_CORE_2X), rd32(gcc, TB_HALT_CORE), rd32(gcc, TB_HALT_M_AHB), rd32(gcc, TB_HALT_S_AHB));
    return false;
}

bool geniSetup(unsigned hz)
{
    struct geni_io seIo = { reinterpret_cast<void *>(gSe.va), ioRd, ioWr, ioDelayUs };
    struct geni_io wrapperIo = { reinterpret_cast<void *>(gWrapper.va), ioRd, ioWr, ioDelayUs };

    for (unsigned pin = TB_GPIO_MISO; pin <= TB_GPIO_CS; pin++) {
        gpioConfigure(pin, TB_FUNC_QUP0_SE4, 0, 6, false);
    }
    gSpi = {};
    gSpi.se = seIo;
    gSpi.wrapper = wrapperIo;
    gSpi.poll_limit = 5000;
    gSpi.poll_only = 1;
    int rc = geni_spi_read_info(&gSpi);

    printf("peridot-touch: GENI firmware %#x, protocol %u, FIFO disable %#x, params %#x, QUP %#x\n",
        gSpi.info.fw_revision, gSpi.info.protocol, gSpi.info.if_disable, gSpi.info.hw_param0, gSpi.info.qup_hw_version);
    if (rc) {
        printf("peridot-touch: GENI read_info failed (%d)\n", rc);
        return false;
    }
    if (gSpi.info.protocol != GENI_PROTO_SPI) {
        printf("peridot-touch: SE4 is not configured for SPI (%u)\n", gSpi.info.protocol);
        return false;
    }
    if (gSpi.info.fifo_disabled) {
        uint8_t *txVirt = nullptr, *rxVirt = nullptr;
        uint64_t txPhys = 0, rxPhys = 0;
        if (!smmuBypassStream(TB_SE4_SMMU_STREAM) ||
            !allocDmaBuf(gDmaTx, txVirt, txPhys) || !allocDmaBuf(gDmaRx, rxVirt, rxPhys)) {
            printf("tp:dma err\n");
            return false;
        }
        gSpi.use_dma = 1;
        gSpi.dma.ctx = nullptr;
        gSpi.dma.clean = cacheClean;
        gSpi.dma.clean_inval = cacheCleanInval;
        gSpi.dma.inval = cacheCleanInval;
        gSpi.dma.tx_virt = txVirt;
        gSpi.dma.rx_virt = rxVirt;
        gSpi.dma.tx_phys = txPhys;
        gSpi.dma.rx_phys = rxPhys;
        gSpi.dma.size = kDmaBufBytes;
        native_touch_diag[6] = static_cast<uint32_t>(txPhys >> 12);
        native_touch_diag[7] = static_cast<uint32_t>(rxPhys >> 12);
        printf("tp:dma %llx %llx\n", txPhys, rxPhys);
    }
    rc = geni_spi_init(&gSpi);
    if (!rc) {
        rc = geni_spi_set_clock(&gSpi, hz, gSeSourceHz, gSeClockSelect);
    }
    if (!rc) {
        rc = geni_spi_setup(&gSpi, TB_SPI_MODE, 0);
    }
    if (rc) {
        printf("peridot-touch: GENI SPI setup failed (%d)\n", rc);
        return false;
    }
    printf("peridot-touch: GENI SPI at %u Hz\n", hz);
    return true;
}

bool busTransfer(void *, const uint8_t *tx, uint8_t *rx, size_t length)
{
    return geni_spi_transfer(&gSpi, tx, rx, length, 0) == 0;
}

void busDelay(void *, unsigned ms) { IODelay(ms * 1000); }

void chipReset(void *)
{
    gpioSet(TB_GPIO_RESET, false);
    IOSleep(10);
    gpioSet(TB_GPIO_RESET, true);
    IOSleep(120);
}

struct goodix_berlin_bus gBus = {
    nullptr, busTransfer, busDelay, chipReset,
};

// ---- FocalTech FT3683G SPI V2 (TianMa panel on peridot) -----------------------------------------

uint16_t ftsCrcKermit(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? static_cast<uint16_t>((crc >> 1) ^ 0x8408u) : static_cast<uint16_t>(crc >> 1);
        }
    }
    return crc;
}

bool ftsReadReg(uint8_t addr, uint8_t *out, size_t len)
{
    if (!out || !len || len > 128) {
        return false;
    }
    uint8_t tx[144] = {};
    uint8_t rx[144] = {};
    constexpr size_t kDp = 7; // 4-byte header + 3 dummy bytes
    size_t total = kDp + len + 2;

    tx[0] = addr;
    tx[1] = 0xa0u; // READ_CMD (0x80) | DATA_CRC_EN (0x20)
    tx[2] = static_cast<uint8_t>((len >> 8) & 0xffu);
    tx[3] = static_cast<uint8_t>(len & 0xffu);

    for (int attempt = 0; attempt < 2; attempt++) {
        memset(rx, 0, total);
        if (geni_spi_transfer(&gSpi, tx, rx, total, 0) == 0 && (rx[3] & 0xa0u) == 0) {
            uint16_t calc = ftsCrcKermit(rx + kDp, len);
            uint16_t got = static_cast<uint16_t>(rx[kDp + len]) | (static_cast<uint16_t>(rx[kDp + len + 1]) << 8);
            if (calc == got) {
                memcpy(out, rx + kDp, len);
                IODelay(20);
                return true;
            }
        }
        IODelay(20);
    }
    return false;
}

bool ftsProbe()
{
    uint8_t idH = 0, idL = 0, fw = 0;
    if (!ftsReadReg(0xa3, &idH, 1) || !ftsReadReg(0x9f, &idL, 1)) {
        return false;
    }
    uint16_t chipId = (static_cast<uint16_t>(idH) << 8) | idL;
    if (chipId == 0x5672u || chipId == 0x5662u || chipId == 0x5652u) {
        ftsReadReg(0xa6, &fw, 1);
        printf("tp:fts %04x fw %02x\n", chipId, fw);
        gChip.max_x = TB_TOUCH_MAX_X;
        gChip.max_y = TB_TOUCH_MAX_Y;
        gController = kCtrlFocalTech;
        native_touch_stage_done = 3;
        return true;
    }
    printf("tp:id %04x\n", chipId);
    return false;
}

enum goodix_berlin_poll ftsPoll(struct goodix_berlin_contact *contacts, unsigned *countOut)
{
    uint8_t buf[84] = {};
    if (!ftsReadReg(0x01, buf, sizeof(buf))) {
        return GOODIX_BERLIN_POLL_ERROR;
    }
    native_touch_diag[13] = native_touch_diag[13] + 1;
    uint32_t sample = (static_cast<uint32_t>(buf[0]) << 24) | (static_cast<uint32_t>(buf[1]) << 16) |
                      (static_cast<uint32_t>(buf[2]) << 8) | static_cast<uint32_t>(buf[3]);
    if (buf[1] == 0xffu && buf[2] == 0xffu && buf[3] == 0xffu && buf[4] == 0xffu) {
        if (!native_touch_diag[15]) {
            native_touch_diag[15] = sample;
        }
        *countOut = 0;
        return GOODIX_BERLIN_POLL_IDLE;
    }
    native_touch_diag[14] = native_touch_diag[14] + 1;
    native_touch_diag[15] = sample;
    uint8_t etype = (buf[1] >> 4) & 0x0fu;
    unsigned active = 0;
    if (etype == 0x02u) {
        unsigned eventNum = buf[1] & 0x0fu;
        if (eventNum == 0 || eventNum > TB_TOUCH_SLOTS) {
            *countOut = 0;
            return GOODIX_BERLIN_POLL_IDLE;
        }
        for (unsigned i = 0; i < eventNum; i++) {
            unsigned base = 8u * i + 4u;
            unsigned id = buf[base + 2] >> 4;
            unsigned flag = buf[base + 0] >> 6;
            if (id >= TB_TOUCH_SLOTS) {
                continue;
            }
            if (flag == 0 || flag == 2) { // DOWN or CONTACT
                uint32_t x = ((static_cast<uint32_t>(buf[base + 0] & 0x0fu)) << 12) |
                             ((static_cast<uint32_t>(buf[base + 1])) << 4) |
                             ((static_cast<uint32_t>(buf[base + 4] >> 4)) & 0x0fu);
                uint32_t y = ((static_cast<uint32_t>(buf[base + 2] & 0x0fu)) << 12) |
                             ((static_cast<uint32_t>(buf[base + 3])) << 4) |
                             (static_cast<uint32_t>(buf[base + 4]) & 0x0fu);
                contacts[active].id = static_cast<uint8_t>(id);
                contacts[active].x = static_cast<uint16_t>(x > 65535u ? 65535u : x);
                contacts[active].y = static_cast<uint16_t>(y > 65535u ? 65535u : y);
                active++;
            }
        }
    } else if (etype == 0x00u) {
        unsigned fingerNum = buf[1] & 0x0fu;
        if (fingerNum > TB_TOUCH_SLOTS) {
            *countOut = 0;
            return GOODIX_BERLIN_POLL_IDLE;
        }
        for (unsigned i = 0; i < TB_TOUCH_SLOTS; i++) {
            unsigned base = 6u * i + 2u;
            unsigned id = buf[base + 2] >> 4;
            if (id >= TB_TOUCH_SLOTS) {
                break;
            }
            unsigned flag = buf[base + 0] >> 6;
            if (flag == 0 || flag == 2) {
                uint32_t x = (((static_cast<uint32_t>(buf[base + 0] & 0x0fu)) << 8) | buf[base + 1]) * 16u;
                uint32_t y = (((static_cast<uint32_t>(buf[base + 2] & 0x0fu)) << 8) | buf[base + 3]) * 16u;
                contacts[active].id = static_cast<uint8_t>(id);
                contacts[active].x = static_cast<uint16_t>(x > 65535u ? 65535u : x);
                contacts[active].y = static_cast<uint16_t>(y > 65535u ? 65535u : y);
                active++;
            }
        }
    } else {
        *countOut = 0;
        return GOODIX_BERLIN_POLL_IDLE;
    }
    *countOut = active;
    return active ? GOODIX_BERLIN_POLL_TOUCH : GOODIX_BERLIN_POLL_IDLE;
}

void publish(unsigned count, const struct goodix_berlin_contact *contacts)
{
    int xs[TB_TOUCH_SLOTS], ys[TB_TOUCH_SLOTS], ids[TB_TOUCH_SLOTS];

    for (unsigned i = 0; i < count && i < TB_TOUCH_SLOTS; i++) {
        uint32_t x = contacts[i].x, y = contacts[i].y;
        uint32_t maxX = gChip.max_x ? gChip.max_x : TB_TOUCH_MAX_X;
        uint32_t maxY = gChip.max_y ? gChip.max_y : TB_TOUCH_MAX_Y;

        x = x >= maxX ? 65535 : static_cast<uint32_t>(static_cast<uint64_t>(x) * 65535 / maxX);
        y = y >= maxY ? 65535 : static_cast<uint32_t>(static_cast<uint64_t>(y) * 65535 / maxY);
        if (gFlip & 1) {
            x = 65535 - x;
        }
        if (gFlip & 2) {
            y = 65535 - y;
        }
        xs[i] = static_cast<int>(x);
        ys[i] = static_cast<int>(y);
        ids[i] = contacts[i].id;
    }
    unsigned outCount = (count < TB_TOUCH_SLOTS) ? count : TB_TOUCH_SLOTS;
    bool rActive = __atomic_load_n(&gRemoteTouchActive, __ATOMIC_ACQUIRE) != 0u;
    if (rActive && touchNowMs() < __atomic_load_n(&gRemoteTouchDeadlineMs, __ATOMIC_RELAXED) && outCount < TB_TOUCH_SLOTS) {
        xs[outCount] = static_cast<int>(__atomic_load_n(&gRemoteTouchX, __ATOMIC_RELAXED));
        ys[outCount] = static_cast<int>(__atomic_load_n(&gRemoteTouchY, __ATOMIC_RELAXED));
        ids[outCount] = 10; /* reserved remote slot: never collides with physical 0..9 */
        outCount++;
    }
    native_touch_seq = native_touch_seq + 1;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = outCount;
    for (unsigned i = 0; i < outCount && i < TB_TOUCH_SLOTS; i++) {
        native_touch_xs[i] = xs[i];
        native_touch_ys[i] = ys[i];
        native_touch_ids[i] = ids[i];
    }
    native_touch_last_x = outCount ? xs[0] : -1;
    native_touch_last_y = outCount ? ys[0] : -1;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = native_touch_seq + 1;
    if (void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE)) {
        sink(gTouchSinkContext);
    }
    if (count && peridot_power_note_touch_activity) {
        peridot_power_note_touch_activity();
    }
}

bool probeChip()
{
    gChip = {};
    gChip.bus = &gBus;
    gChip.max_x = TB_TOUCH_MAX_X;
    gChip.max_y = TB_TOUCH_MAX_Y;
    gController = kCtrlNone;
    for (int attempt = 0; attempt < 3; attempt++) {
        chipReset(nullptr);
        if (ftsProbe()) {
            return true;
        }
        if (goodix_berlin_confirm(&gChip) && goodix_berlin_probe(&gChip, true)) {
            if (gChip.max_x < 4096 || gChip.max_y < 4096) {
                gChip.max_x = TB_TOUCH_MAX_X;
                gChip.max_y = TB_TOUCH_MAX_Y;
            }
            gController = kCtrlGoodix;
            native_touch_stage_done = 3;
            return true;
        }
        printf("peridot-touch: probe %d failed\n", attempt + 1);
    }
    return false;
}

// The controller can drop off the bus after an unexpected reset. Rebuilding only
// the chip left the thread dead (native_touch_error=-9/-10 and a bare return), so
// the panel stayed unresponsive for the rest of the boot. Rebuild the whole GENI
// path (SMMU bypass + DMA buffers + engine setup) and retry with backoff instead.
void recoverTouch(unsigned hz, int failCode)
{
    for (unsigned attempt = 1;; attempt++) {
        native_touch_diag[3] = native_touch_diag[3] + 1;
        chipReset(nullptr);
        bool geni = geniSetup(hz);
        if (geni && probeChip()) {
            printf("peridot-touch: recovered on attempt %u\n", attempt);
            native_touch_diag[0] = static_cast<uint32_t>(gController);
            gSpi.snap_valid = 0;
            return;
        }
        native_touch_error = failCode;
        native_touch_diag[8] = gSpi.snap_irq;
        native_touch_diag[9] = gSpi.snap_dma_tx;
        native_touch_diag[10] = gSpi.snap_dma_rx;
        native_touch_diag[11] = gSpi.snap_status;
        printf("peridot-touch: recovery %u failed (geni=%d) dma tx=%llx rx=%llx irq=%#x\n",
            attempt, geni ? 1 : 0, gSpi.dma.tx_phys, gSpi.dma.rx_phys, gSpi.snap_irq);
        IOSleep(500);
    }
}

void touchThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "peridot-touch");
    unsigned stage = native_touch_stage_req;
    unsigned hz = TB_SPI_DEFAULT_HZ, flip = 0, interval = 8, swipeAt = 0;

    PE_parse_boot_argn("peridot-swipe-at", &swipeAt, sizeof swipeAt);
    PE_parse_boot_argn("peridot-touch-hz", &hz, sizeof hz);
    PE_parse_boot_argn("peridot-touch-flip", &flip, sizeof flip);
    PE_parse_boot_argn("peridot-touch-ms", &interval, sizeof interval);
    if (hz < 100000 || hz > TB_SPI_MAX_HZ) {
        hz = TB_SPI_DEFAULT_HZ;
    }
    if (interval < 2 || interval > 100) {
        interval = 8;
    }
    gFlip = flip;
    if (!mapRegion(TB_GCC_BASE, TB_GCC_SIZE, gGcc) || !mapRegion(TB_TLMM_BASE, 0x90000, gTlmm)) {
        native_touch_error = -12;
        return;
    }
    gcc = gGcc.va;
    tlmm = gTlmm.va;
    if (!powerOn()) {
        native_touch_error = -5;
        return;
    }
    native_touch_stage_done = 1;
    if (stage < 2) {
        return;
    }
    if (!clocksOn()) {
        native_touch_error = -6;
        return;
    }
    native_touch_stage_done = 2;
    if (stage < 3) {
        return;
    }
    if (!mapRegion(TB_QUP_WRAPPER_BASE, 0x1000, gWrapper) || !mapRegion(TB_SE_BASE, TB_SE_SIZE, gSe)) {
        native_touch_error = -12;
        return;
    }
    se = gSe.va;
    if (!geniSetup(hz)) {
        native_touch_error = -7;
        return;
    }
    if (!probeChip()) {
        native_touch_error = -8;
        native_touch_diag[8] = gSpi.snap_irq;
        native_touch_diag[9] = gSpi.snap_dma_tx;
        native_touch_diag[10] = gSpi.snap_dma_rx;
        native_touch_diag[11] = gSpi.snap_status;
        return;
    }
    native_touch_diag[0] = static_cast<uint32_t>(gController);
    if (stage < 4) {
        return;
    }
    unsigned lastCount = ~0u, errors = 0, loggedTouches = 0, idleSkip = 0, swipes = 0, tapped = 0;
    uint64_t nextSwipeNs = 0, tapAtNs = 0;
    struct goodix_berlin_contact lastPhys[TB_TOUCH_SLOTS] = {};
    unsigned lastPhysCount = 0;
    for (;;) {
        native_touch_diag[1] = native_touch_diag[1] + 1;
        native_touch_diag[5] = swipes;
        if (__atomic_load_n(&gRemoteTouchActive, __ATOMIC_ACQUIRE) &&
            touchNowMs() >= __atomic_load_n(&gRemoteTouchDeadlineMs, __ATOMIC_RELAXED)) {
            __atomic_store_n(&gRemoteTouchActive, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gRemoteTouchDirty, 1u, __ATOMIC_RELEASE);
        }
        if (__atomic_exchange_n(&gRemoteTouchDirty, 0u, __ATOMIC_ACQ_REL)) {
            publish(lastPhysCount, lastPhys);
        }
        if (swipeAt) {
            uint64_t uptimeNs = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &uptimeNs);
            uint32_t maxX = gChip.max_x ? gChip.max_x : TB_TOUCH_MAX_X;
            uint32_t maxY = gChip.max_y ? gChip.max_y : TB_TOUCH_MAX_Y;
            if (tapAtNs && uptimeNs >= tapAtNs) {
                struct goodix_berlin_contact c = {};
                c.id = 0;
                int tx = (int)(maxX * 41 / 100);
                int ty = (int)(maxY * 69 / 100);
                c.x = (uint16_t)tx;
                c.y = (uint16_t)ty;
                publish(1, &c);
                lastCount = 1;
                IOSleep(90);
                publish(0, &c);
                lastCount = 0;
                tapped = 1;
                tapAtNs = 0;
                printf("peridot-touch: synthetic tap %d,%d at %u\n", tx, ty,
                    (unsigned)(uptimeNs / 1000000000ull));
                continue;
            }
            if (!tapped && uptimeNs / 1000000000ull >= swipeAt && (!nextSwipeNs || uptimeNs >= nextSwipeNs)) {
                struct goodix_berlin_contact c = {};
                c.id = 0;
                if (swipes == 0) {
                    int x = (int)(maxX / 2);
                    int y0 = (int)maxY - 90;
                    int y1 = (int)(maxY * 25 / 100);
                    if (y0 < 1) y0 = (int)maxY - 1;
                    if (y1 < 1) y1 = 1;
                    int lastY = y0;
                    for (unsigned step = 0; step <= 30; ++step) {
                        int yy = y0 + (y1 - y0) * (int)step / 30;
                        if (yy < 0) yy = 0;
                        if (yy >= (int)maxY) yy = (int)maxY - 1;
                        c.x = (uint16_t)x;
                        c.y = (uint16_t)yy;
                        publish(1, &c);
                        lastCount = 1;
                        lastY = yy;
                        IOSleep(10);
                    }
                    c.y = (uint16_t)lastY;
                    publish(0, &c);
                    lastCount = 0;
                    swipes++;
                    printf("peridot-touch: synthetic unlock swipe %d,%d -> %d,%d at %u\n", x, y0, x, lastY,
                        (unsigned)(uptimeNs / 1000000000ull));
                    nextSwipeNs = uptimeNs + 3000000000ull;
                    continue;
                }
                int y = (int)(maxY / 2);
                bool forward = (swipes & 1u) == 0;
                int x0 = (int)(forward ? maxX * 82 / 100 : maxX * 18 / 100);
                int x1 = (int)(forward ? maxX * 18 / 100 : maxX * 82 / 100);
                int lastX = x0;
                for (unsigned step = 0; step <= 29; ++step) {
                    int x = x0 + (x1 - x0) * (int)step / 29;
                    if (x < 0) x = 0;
                    if (x >= (int)maxX) x = (int)maxX - 1;
                    c.x = (uint16_t)x;
                    c.y = (uint16_t)y;
                    publish(1, &c);
                    lastCount = 1;
                    lastX = x;
                    IOSleep(8);
                }
                c.x = (uint16_t)lastX;
                publish(0, &c);
                lastCount = 0;
                swipes++;
                printf("peridot-touch: synthetic swipe #%u %d,%d -> %d at %u\n", swipes, x0, y, lastX,
                    (unsigned)(uptimeNs / 1000000000ull));
                if (swipes >= 15) {
                    nextSwipeNs = ~0ull;
                    tapAtNs = uptimeNs + 1500000000ull;
                } else {
                    nextSwipeNs = uptimeNs + 1500000000ull;
                }
                continue;
            }
        }
        if (gController == kCtrlFocalTech && lastCount == 0) {
            bool irqLow = (rd32(tlmm, tb_tlmm_ctl(TB_GPIO_INT) + 4) & 1u) == 0;
            if (irqLow) {
                native_touch_diag[12] = native_touch_diag[12] + 1;
            }
            if (!irqLow && (++idleSkip < 8)) {
                IOSleep(16);
                continue;
            }
            idleSkip = 0;
        }
        struct goodix_berlin_contact contacts[TB_TOUCH_SLOTS] = {};
        unsigned count = 0;
        enum goodix_berlin_poll poll = (gController == kCtrlFocalTech)
            ? ftsPoll(contacts, &count)
            : goodix_berlin_poll(&gChip, contacts, &count);
        native_touch_diag[4] = static_cast<uint32_t>(poll);
        if (gSpi.snap_valid) {
            native_touch_diag[8] = gSpi.snap_irq;
            native_touch_diag[9] = gSpi.snap_dma_tx;
            native_touch_diag[10] = gSpi.snap_dma_rx;
            native_touch_diag[11] = gSpi.snap_status;
        }

        if (poll == GOODIX_BERLIN_POLL_TOUCH) {
            native_touch_valid = native_touch_valid + 1;
            native_touch_frames = native_touch_frames + 1;
            if (loggedTouches < 5) {
                loggedTouches++;
                printf("tp:c%u n=%u %u,%u\n", loggedTouches, count, contacts[0].x, contacts[0].y);
            }
            lastPhysCount = (count <= TB_TOUCH_SLOTS) ? count : TB_TOUCH_SLOTS;
            for (unsigned i = 0; i < lastPhysCount; i++) lastPhys[i] = contacts[i];
            publish(count, contacts);
            lastCount = count;
            errors = 0;
        } else if (poll == GOODIX_BERLIN_POLL_IDLE) {
            if (lastCount != 0) {
                static unsigned loggedLifts = 0;
                if (loggedLifts < 3 && lastCount != ~0u) {
                    loggedLifts++;
                    printf("tp:u%u prev=%u\n", loggedLifts, lastCount);
                }
                lastPhysCount = 0;
                publish(0, contacts);
                lastCount = 0;
            }
            errors = 0;
        } else if (poll == GOODIX_BERLIN_POLL_RESET) {
            printf("peridot-touch: the chip asked for a reset\n");
            chipReset(nullptr);
            if (!probeChip()) {
                recoverTouch(hz, -9);
            }
            lastCount = ~0u;
            errors = 0;
        } else if (++errors >= 8) {
            native_touch_diag[2] = native_touch_diag[2] + 1;
            printf("peridot-touch: %u read errors; resetting\n", errors);
            chipReset(nullptr);
            if (!probeChip()) {
                recoverTouch(hz, -10);
            }
            lastCount = ~0u;
            errors = 0;
        }
        IOSleep(interval);
    }
}

}  // namespace

extern "C" int peridot_remote_touch(int down, int x, int y) {
    if (x < 0) x = 0;
    if (x > 65535) x = 65535;
    if (y < 0) y = 0;
    if (y > 65535) y = 65535;
    if (down) {
        __atomic_store_n(&gRemoteTouchX, x, __ATOMIC_RELAXED);
        __atomic_store_n(&gRemoteTouchY, y, __ATOMIC_RELAXED);
        __atomic_store_n(&gRemoteTouchDeadlineMs, touchNowMs() + 3000ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gRemoteTouchActive, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&gRemoteTouchActive, 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gRemoteTouchDirty, 1u, __ATOMIC_RELEASE);
    return 1;
}
extern "C" uint32_t peridot_remote_touch_ready(void) {
    return (__atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE) != nullptr) ? 1u : 0u;
}
extern "C" void native_touch_set_sink(void (*sink)(void *), void *context)
{
    gTouchSinkContext = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

extern "C" void native_touch_probe(void)
{
    unsigned stage = 0;

    if (!PE_parse_boot_argn("peridot-touch", &stage, sizeof stage) || stage < 1 || native_touch_stage_req) {
        return;
    }
    if (stage > 4) {
        stage = 4;
    }
    native_touch_stage_req = stage;
    thread_t thread = nullptr;
    if (kernel_thread_start(touchThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        native_touch_error = -12;
    }
}
