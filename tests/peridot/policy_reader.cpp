#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <vector>
#include "../../kits/VerifiedRoot/include/verified_root.h"
constexpr unsigned kDataMax = 131072;
#include "../../scripts/peridot_policy.h"

int main() {
    constexpr unsigned header = VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
    uint8_t scratch[kDataMax], manifest[header];
    memset(manifest, 0x83, header);
    for (unsigned bytes : {32u, 4096u, kDataMax - header, kDataMax, kDataMax * 2 + 32}) {
        for (unsigned prefix : {0u, header}) {
            const unsigned size = prefix + bytes;
            std::vector<uint8_t> disk((size + 4095) & ~4095u, 0xee), output(bytes + 1, 0x55);
            memcpy(disk.data(), manifest, prefix);
            for (unsigned i = 0; i < bytes; ++i) disk[prefix + i] = i % 251;
            bool fail = false;
            auto read = [&](uint64_t lba, unsigned blocks, uint8_t *dst) {
                assert(lba >= 17 && blocks && blocks * 4096 <= kDataMax);
                assert((lba - 17 + blocks) * 4096 <= disk.size());
                memcpy(dst, disk.data() + (lba - 17) * 4096, blocks * 4096);
                return !fail;
            };
            auto run = [&](unsigned length) {
                return peridotReadPolicy(17 * 4096, length, manifest, output.data(), bytes, scratch, read);
            };
            assert(run(size) && output.back() == 0x55);
            assert(!memcmp(output.data(), disk.data() + prefix, bytes));
            assert(!run(size - 1) && !run(size + 1));
            fail = true;
            assert(!run(size));
            fail = false;
            if (prefix) {
                disk[header - 1] ^= 1;
                assert(!run(size));
            }
        }
    }
    puts("PASS: table and envelope, sector and DMA boundaries, corrupt header, length and I/O failure");
}
