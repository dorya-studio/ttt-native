// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's GS-thread drawer of the HUD sprites (internal; gs_hw.h HudSprite). The
// Metal one is native_hud_metal.mm; other backends have none (native_hud_create returns null and
// rt-boot keeps the game's packets).
#pragma once

#include "rt_gs_hw/gs_hw.h"

#include <cstdint>

class GSState;

namespace rt::gs {

NativeHud* native_hud_create(const HwOptions& opt);
void native_hud_destroy(NativeHud* d);
// Guest thread: queue a sprite (in sequence order).
void native_hud_push(NativeHud* d, const HudSprite& s);
// GS thread: the marker write of a sprite.
void native_hud_marker(NativeHud* d, GSState* gs, uint64_t value);
HudStats native_hud_stats(NativeHud* d);

}  // namespace rt::gs
