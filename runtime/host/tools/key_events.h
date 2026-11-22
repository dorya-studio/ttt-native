// SPDX-License-Identifier: GPL-3.0-or-later
//
// The OS's own time of each key event (rt-boot --latency-*; key_events.cpp). macOS only; the
// other systems return nothing and rt-boot falls back to SDL's event timestamps.
#pragma once

#include <vector>

namespace rt::boot {

// Once, on the main thread, after the window exists.
void key_events_start();
// The key down/up times (steady_clock seconds, time_since_epoch; auto-repeats left out) since
// the previous call, oldest first.
std::vector<double> key_events_take();

}  // namespace rt::boot
