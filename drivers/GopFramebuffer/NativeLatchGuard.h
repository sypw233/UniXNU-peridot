// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace native_latch {

// All transitions are serialized by the display work loop. The event source
// does not carry a request pointer. A delayed wake may only service an active,
// due deadline, including one that has since been assigned to a newer flip.
struct Guard {
    uint64_t epoch;
    uint64_t due;
    uint64_t primaryDue;
    bool active;

    void begin(uint64_t deadline)
    {
        ++epoch;
        due = deadline;
        primaryDue = 0;
        active = true;
    }

    bool ready(uint64_t now) const { return active && due && now >= due; }

    void revoke()
    {
        due = primaryDue = 0;
        active = false;
    }
};

enum class GuardPoll { Confirmed, Fast, Slow, Stop };

inline GuardPoll guardPoll(bool pending, uint64_t elapsedNs)
{
    if (!pending) return GuardPoll::Confirmed;
    if (elapsedNs >= 250000000) return GuardPoll::Stop;
    if (elapsedNs >= 50000000) return GuardPoll::Slow;
    return GuardPoll::Fast;
}

} // namespace native_latch
