// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_gs_hw's asset-keyed replacement textures (HwOptions::asset_textures_dir, gs_hw.h): the GS
// thread's map of local memory to the assets uploaded there, and the pin's external replacement
// (local ARMSX2 patch 0006, GSTextureCache::SetExternalReplacement) that composes a texture from
// their images. Internal to rt_gs_hw; compiled against the pin's headers (reference build only).
#pragma once

#include "rt_gs_hw/gs_hw.h"

#include <string>

class GSState;

namespace rt::gs {

class AssetMap;

// Opens the pack folder (HwOptions::asset_textures_dir; its file names are indexed once), starts
// the workers (unless asset_sync) and installs the pin's external replacement; nullptr when the
// folder holds no image.
AssetMap* asset_map_create(const HwOptions& hw, std::string* error);
void asset_map_destroy(AssetMap* m);
// GS thread, in stream order: an upload's data is in local memory.
void asset_map_note(AssetMap* m, GSState* gs, const AssetNote& n);
// GS thread, at each VBLANK: swaps finished textures in, closes the frame's replacement time.
void asset_map_vsync(AssetMap* m);
AssetStats asset_map_stats(AssetMap* m);  // after a sync

}  // namespace rt::gs
