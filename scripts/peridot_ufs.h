// SPDX-License-Identifier: BSD-2-Clause-Patent
// Peridot firmware can already own SID 0x60. Adapted from UniXNU-peridot
// (WaLymT), drivers/ShengUfs/SmmuTakeover.h. Never modify a firmware bank.
template<class Read>
static const char *peridotFirmwareUfs(uint64_t dma, uint64_t bytes, Read read, uint32_t *report)
{
    const uint32_t id0 = read(0x20), id1 = read(0x24), id2 = read(0x28);
    const unsigned groups = id0 & 255, banks = id1 & 255;
    const unsigned pages = 1U << (((id1 >> 28) & 7) + 1);
    if (!groups || groups > 128 || banks < 2 || banks > 128 || (id1 >> 31) ||
        (pages + banks) * 4096 > 0xd0000 || !(id0 & (1U << 30)) || !(id2 & (1U << 12)))
        return "UFS geometry";
    for (unsigned shift = 0; shift <= 8; shift += 4) {
        unsigned bits = ufsSmmuAddressBits((id2 >> shift) & 15);
        if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma)
            return "UFS DMA width";
    }
    unsigned slot = groups, bank = banks;
    for (unsigned i = 0; i < groups; ++i) {
        uint32_t smr = read(0x800 + 4*i);
        if (!(smr >> 31)) continue;
        uint32_t mask = (smr >> 16) & 0x7fff;
        if ((smr ^ 0x60U) & 0xffffU & ~mask) continue;
        if (slot != groups || mask) return "UFS ambiguous stream";
        slot = i;
        const uint32_t route = read(0xc00 + 4*i);
        bank = route & 255;
        if (((route >> 16) & 3) != 0 || bank >= banks) return "UFS route";
    }
    if (slot == groups) return "UFS missing stream";
    const uint32_t control = read((pages + bank) * 4096);
    const uint32_t cbar = read(0x1000 + 4*bank);
    const bool va64 = read(0x1800 + 4*bank) & 1U;
    if ((control & 1U) || ((cbar >> 16) & 3) != 1) return "UFS translated bank";
    if (!va64 && dma + bytes > (1ULL << 32)) return "UFS bank width";
    report[0] = slot | (bank << 16);
    report[1] = cbar;
    report[2] = control;
    return nullptr;
}
