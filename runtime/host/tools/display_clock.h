// SPDX-License-Identifier: GPL-3.0-or-later
//
// The display's refresh clock for rt-boot's display pacer (pacer.h DisplayPacer;
// display_clock.cpp). macOS: a CVDisplayLink; Windows (PI4): the compositor's timing
// (DwmGetCompositionTimingInfo); elsewhere start() fails and the pacer takes its grid from the
// frames' presented times.
#pragma once

namespace rt::boot {

bool display_clock_start();
// The latest refresh the link reported (steady_clock seconds, time_since_epoch) and the refresh
// period (s); false until the first callback.
bool display_clock_now(double* vsync, double* period);
void display_clock_stop();
// PI4: the pacer's sleep of `s` seconds, ended within about 0.1 ms. Windows: a high-resolution
// waitable timer to 0.7 ms before the end, then yields (sleep_for there overshoots by 1-2 ms,
// which moves the VBLANKs off their phase); elsewhere std::this_thread::sleep_for.
void precise_sleep(double s);

}  // namespace rt::boot
