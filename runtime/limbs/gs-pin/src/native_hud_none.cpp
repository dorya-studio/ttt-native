// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw without a native HUD drawer (the D3D11 backend): HwOptions::native_hud installs
// nothing and rt-boot keeps the game's sprite packets.
#include "native_hud.h"

namespace rt::gs {

NativeHud* native_hud_create(const HwOptions&) { return nullptr; }
void native_hud_destroy(NativeHud*) {}
void native_hud_push(NativeHud*, const HudSprite&) {}
void native_hud_marker(NativeHud*, GSState*, uint64_t) {}
HudStats native_hud_stats(NativeHud*) { return {}; }

}  // namespace rt::gs
