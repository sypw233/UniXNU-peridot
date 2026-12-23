// SPDX-License-Identifier: MIT
#pragma once
#include <cmath>

namespace framepacing {
// All values use the host's monotonic seconds. A display which was idle keeps
// QuartzCore's original answer. Keep each display's scheduling history separate.
inline double nextWakeup(double grid, double now, double began, double refresh) {
    if (!std::isfinite(grid) || !std::isfinite(now) || !std::isfinite(began) ||
        !std::isfinite(refresh) || grid <= 0 || began <= 0 || refresh <= 0 ||
        now < began || now - began > 1.0) return grid;
    const double due = began + refresh - 0.0005;
    const double ahead = began + 1.25 * refresh + 0.001;
    if (now < due) return due < grid ? due : grid;
    return now > ahead ? now : ahead;
}
} // namespace framepacing
