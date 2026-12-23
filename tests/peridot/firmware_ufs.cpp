#include <cassert>
#include <cstdint>
#include <map>
#include "SmmuTakeover.h"
#include "../../scripts/peridot_ufs.h"

int main() {
    std::map<unsigned, uint32_t> saved = {
        {0x20, 0x40000004}, {0x24, 8}, {0x28, 0x1222},
        {0x804, 0x80000060}, {0xc04, 1}, {0x1004, 0x10000}, {0x1804, 1}, {0x3000, 0}
    };
    auto regs = saved;
    auto check = [&](uint64_t dma=0x100001000ULL, uint64_t size=4096) {
        uint32_t report[3] = {};
        auto err = peridotFirmwareUfs(dma, size, [&](unsigned offset) {
            auto it = regs.find(offset);
            return it == regs.end() ? 0U : it->second;
        }, report);
        if (!err) assert(report[0] == 0x10001 && report[1] == 0x10000 && report[2] == 0);
        return err;
    };
    assert(!check());
    assert(check(0,0));
    assert(check((1ULL << 40)-1));
    regs[0x1804] = 0;
    assert(check());
    assert(!check(0xfffff000));
    for (auto [reg, value] : std::map<unsigned, uint32_t>{
          {0x20, 0}, {0x24, 0}, {0x28, 0}, {0x3000, 1}, {0x1004, 0},
          {0x800, 0x80000060}, {0x808, 0x80000060}, {0xc04, 0x20001}}) {
        regs = saved;
        regs[reg] = value;
        assert(check());
    }
    regs = saved;
    regs[0x804] = 0;
    assert(check());
    regs[0x804] = 0x80010060;
    assert(check());
}
