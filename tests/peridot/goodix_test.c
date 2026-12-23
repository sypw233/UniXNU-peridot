/* Test the unmodified Goodix Berlin report decoder with a simulated SPI bus. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "GoodixBerlin.h"

static uint8_t frame[8 + GOODIX_BERLIN_MAX_TOUCHES * 8 + 2];
static const uint32_t base = 0x1000;
static unsigned reads, acks;

static bool transfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    (void)ctx;
    assert(len >= 5);
    uint32_t addr = (uint32_t)tx[1] << 24 | tx[2] << 16 | tx[3] << 8 | tx[4];
    if (tx[0] == 0xf0) {
        assert(addr == base && len == 6 && !rx && !tx[5]);
        ++acks;
        return true;
    }
    assert(tx[0] == 0xf1 && rx && len >= 8);
    assert(addr >= base && addr - base + len - 8 <= sizeof frame);
    memcpy(rx + 8, frame + (addr - base), len - 8);
    ++reads;
    return true;
}

static void put16(uint8_t *p, unsigned x)
{
    p[0] = x & 255;
    p[1] = x >> 8;
}

static void checksum(uint8_t *data, unsigned n)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < n; ++i) sum += data[i];
    put16(data + n, sum);
}

int main(void)
{
    struct goodix_berlin_bus bus = {.transfer = transfer};
    struct goodix_berlin_chip chip = {.bus = &bus, .touch_address = base};
    struct goodix_berlin_contact contacts[GOODIX_BERLIN_MAX_TOUCHES];
    unsigned count = 99;
    assert(goodix_berlin_poll(&chip, contacts, &count) == GOODIX_BERLIN_POLL_IDLE);
    assert(!count && !acks);
    for (unsigned n = 0; n <= GOODIX_BERLIN_MAX_TOUCHES; ++n) {
        memset(frame, 0, sizeof frame);
        frame[0] = GOODIX_BERLIN_STATUS_TOUCH;
        frame[2] = n;
        checksum(frame, 6);
        for (unsigned i = 0; i < n; ++i) {
            uint8_t *p = frame + 8 + i * 8;
            p[0] = i << 4;
            put16(p + 2, 19520 - i);
            put16(p + 4, 43392 - i);
        }
        checksum(frame + 8, n * 8);
        reads = acks = 0;
        assert(goodix_berlin_poll(&chip, contacts, &count) == GOODIX_BERLIN_POLL_TOUCH);
        assert(count == n && acks == 1 && reads == (n > 2 ? 2u : 1u));
        for (unsigned i = 0; i < n; ++i) {
            assert(contacts[i].id == i && contacts[i].x == 19520 - i);
            assert(contacts[i].y == 43392 - i);
        }
    }
    frame[10] ^= 1;
    assert(goodix_berlin_poll(&chip, contacts, &count) == GOODIX_BERLIN_POLL_ERROR);
    assert(!count);
    frame[0] = GOODIX_BERLIN_STATUS_REQUEST;
    frame[2] = GOODIX_BERLIN_REQUEST_RESET;
    checksum(frame, 6);
    assert(goodix_berlin_poll(&chip, contacts, &count) == GOODIX_BERLIN_POLL_RESET);
    puts("PASS: Goodix SPI simulation (idle, 0..10 contacts, bad checksum, reset)");
}
