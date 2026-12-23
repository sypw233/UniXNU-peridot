// SPDX-License-Identifier: MIT
#include "../FramePacing.h"
#include <cassert>
#include <limits>
#include <cstdio>
#include <initializer_list>
int main() {
    using framepacing::nextWakeup;
    const double hz = 1.0/120.0, began = 100;
    // Advance a refresh-grid answer after a heavy update, preserving idle answers.
    assert(nextWakeup(100.0167,100.002,began,hz) < 100.009);
    assert(nextWakeup(100.006,100.002,began,hz) == 100.006);
    assert(nextWakeup(100.025,100.014,began,hz) == 100.014);
    assert(nextWakeup(100.025,100.009,began,hz) > 100.010);
    assert(nextWakeup(102,101.1,began,hz) == 102);
    assert(nextWakeup(101,100,0,hz) == 101);
    assert(nextWakeup(101,99,began,hz) == 101);
    assert(nextWakeup(0,100,began,hz) == 0);
    assert(nextWakeup(101,100,began,0) == 101);
    assert(nextWakeup(101,100,began,std::numeric_limits<double>::quiet_NaN()) == 101);
    // One display's update never supplies the other's timestamp.
    assert(nextWakeup(100.02,100.014,100.013,hz) == 100.02);
    for (unsigned rate : {60u,90u,120u,144u,240u}) {
        const double frame = 1.0/rate;
        const double wake = nextWakeup(100+2*frame,100.001,began,frame);
        assert(wake > 100.001 && wake < 100+frame);
    }
    puts("PASS: 120 Hz pacing, refresh variants, stale/idle timestamps and invalid inputs");
}
