// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read complete sectors but copy only the policy table into verified storage.
template<class Read>
static bool peridotReadPolicy(uint64_t offset, uint64_t size, const uint8_t *manifest,
                              uint8_t *table, uint64_t bytes, uint8_t *scratch, Read read)
{
    constexpr unsigned header = VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
    static_assert(header < 4096 && kDataMax >= 4096 && kDataMax % 4096 == 0, "UFS geometry");
    if (!bytes || (offset & 4095) || size > UINT64_MAX - offset || size < bytes) return false;
    uint64_t skip = size - bytes;
    if (skip && skip != header) return false;
    uint64_t lba = offset / 4096;
    while (size) {
        const uint32_t chunk = size > kDataMax ? kDataMax : static_cast<uint32_t>(size);
        const uint32_t blocks = (chunk + 4095) / 4096;
        if (!read(lba, blocks, scratch)) return false;
        if (skip && memcmp(scratch, manifest, header)) return false;
        memcpy(table, scratch + skip, chunk - skip);
        table += chunk - skip;
        skip = 0;
        lba += blocks;
        size -= chunk;
    }
    return true;
}
