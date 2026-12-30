// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../NativeLatchGuard.h"
#include <cassert>
#include <cstdio>

namespace {

constexpr uint64_t ms = 1000000;
constexpr uint64_t frame120 = 8333333;

// Use the driver's deadline and hardware-pending policy with a depth-two
// queue. A true CTL read is the only way to complete a flip.
struct Display {
    native_latch::Guard guard{};
    uint64_t submittedAt = 0;
    unsigned queued = 0;
    unsigned flips = 0;
    unsigned retires = 0;
    bool primaryArmed = false;
    bool flushPending = false;
    bool gateHeld = false;
    bool powered = true;
    bool stopped = false;

    void flip(uint64_t now)
    {
        ++flips;
        submittedAt = now;
        flushPending = true;
        primaryArmed = true;
        guard.begin(now + 20 * ms);
    }

    void poll(uint64_t now, bool backup)
    {
        if (gateHeld || !powered || stopped || !guard.active) return;
        if (backup ? !guard.ready(now) : !primaryArmed) return;
        if (backup) primaryArmed = false;
        using native_latch::GuardPoll;
        switch (native_latch::guardPoll(flushPending, now - submittedAt)) {
        case GuardPoll::Fast:
            if (backup) guard.due = now + 5 * ms;
            break;
        case GuardPoll::Slow:
            guard.due = now + 20 * ms;
            break;
        case GuardPoll::Stop:
            guard.due = 0;
            break;
        case GuardPoll::Confirmed:
            primaryArmed = false;
            guard.revoke();
            ++retires;
            if (--queued) flip(now);
            break;
        }
    }

    void cancel()
    {
        guard.revoke();
        primaryArmed = false;
        queued = 0;
    }
};

void missingPrimary(unsigned target, unsigned loss)
{
    Display display;
    display.retires = 3; // prior blanks
    uint64_t now = 0;
    for (unsigned flip = 1; flip < target; ++flip) {
        display.queued = 1;
        display.flip(now);
        display.flushPending = false;
        display.poll(now + frame120, false);
        now += frame120;
    }
    display.queued = 1;
    display.flip(now);
    if (loss == 2) display.poll(now + 150000, false); // fine rearm dropped
    display.primaryArmed = false; // initial arm or expiry dropped otherwise
    ++display.queued; // next frame is already staged and fenced
    const auto old = display.guard.epoch;
    display.flushPending = false;
    display.poll(now + frame120, false);
    assert(display.retires == target + 2 && display.queued == 2);
    display.poll(now + 20 * ms, true);
    assert(display.retires == target + 3 && display.queued == 1);
    assert(display.guard.epoch == old + 1 && display.flips == target + 1);
    // An old guard event arrives while the next flip uses the same slot.
    display.flushPending = false;
    display.poll(now + 20 * ms + 1, true);
    assert(display.retires == target + 3);
    display.poll(now + 20 * ms + frame120, false);
    display.poll(now + 40 * ms, true);
    assert(display.retires == target + 4 && !display.queued);
}

void lateAndCancelled()
{
    Display display;
    display.queued = 1;
    display.flip(0);
    display.gateHeld = true;
    display.poll(20 * ms, true);
    assert(display.guard.due == 20 * ms && !display.retires);
    display.gateHeld = false;
    display.powered = false;
    display.flushPending = false;
    display.poll(21 * ms, true);
    assert(!display.retires);
    display.powered = true;
    display.flushPending = true;
    display.poll(50 * ms, true);
    assert(display.guard.due == 70 * ms && !display.retires);
    display.poll(250 * ms, true);
    assert(display.queued == 1 && display.guard.active && !display.guard.due && !display.retires);
    display.cancel();
    display.flushPending = false;
    display.poll(251 * ms, true);
    display.stopped = true;
    display.poll(251 * ms, false);
    assert(!display.retires && !display.queued && !display.guard.active);
}

} // namespace

int main()
{
    const unsigned targets[] = {54, 267};
    for (unsigned target : targets) {
        for (unsigned loss = 0; loss < 3; ++loss) missingPrimary(target, loss);
    }
    lateAndCancelled();
    std::puts("Latch guard deadline, lost progress, and cancellation checks passed");
}
