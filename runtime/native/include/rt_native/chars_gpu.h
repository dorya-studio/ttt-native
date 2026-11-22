// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native: TTT's fighters skinned on the GPU. The record
// chains of a mesh list (one skin_mesh_draw 0x343bd0 call) are read once per character load into
// static arrays: every vertex record with its influences resolved from palette slots to the
// player's bone ids, every strip with the vertex program its group picked, the strips expanded
// to triangles, the strips grouped into runs of equal GS state. Per frame only the player's bones
// (0xc0 bytes each, player + 0xdb0) and the pass constants change. `skin_gpu_vertex` is the C++
// form of the vertex shader (skin_programs.cpp's math, as rt_native/skin_msl.h's shader text, reached through the static
// arrays), so the arrays can be checked against the record walk without a GPU.
//
// The GS state of the strips is not drawn here: build_gpu_list also writes the state writes of
// the list (ALPHA_2 and CLAMP_2 of the group headers, TEX0_2 and PRIM of the strips) as A+D qwords
// with a marker write (register kMarkerReg) after each run, the "marker stream" that replaces the
// list's GIF packets. A GS that sees the marker draws the run with the state the writes before it
// left (runtime/render's marker handler; in the reference build, rt_gs_hw's external draw of
// local ARMSX2 patch 0005), so CLUT loads, texture lookups and the GS
// registers after the list are those of the emulated stream.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rt_native/chars.h"

namespace rt::native {

// The A+D register of the marker writes: unused by the GS (0x63-0x7f are not registers).
constexpr uint32_t kMarkerReg = 0x7e;
// The marker's value: magic in bits 56-63, the batch sequence in bits 16-47, the run in 0-15.
constexpr uint64_t kMarkerMagic = 0xa5ull << 56;
inline uint64_t marker_value(uint32_t seq, uint32_t run) {
	return kMarkerMagic | uint64_t(seq) << 16 | (run & 0xffffu);
}
inline bool marker_parse(uint64_t v, uint32_t* seq, uint32_t* run) {
	if ((v >> 56) != (kMarkerMagic >> 56)) return false;
	*seq = uint32_t(v >> 16);
	*run = uint32_t(v & 0xffffu);
	return true;
}

// One vertex record (160 bytes, the layout of the Metal shader's GpuVertex).
struct GpuVertex {
	float stq[4];      // record qword 0: S, T, 1.0, word 3 (as float: the depth bias)
	float n[4][4];     // normal of each influence (zero past nb)
	float p[4][4];     // position * weight, weight (zero past nb)
	uint32_t bone[4];  // the bone id of each influence; kNoBone ends the list (influences 1-3)
};
static_assert(sizeof(GpuVertex) == 160, "the shader's layout");
constexpr uint32_t kNoBone = 0xffffffffu;

// One strip: its vertex program and the specular constants of its group (16 bytes).
struct GpuStrip {
	uint32_t prog = 0;   // 0 diffuse (0x0000), 1 specular (0x0250 and 0x0750), 3 environment map (0x0c30)
	float spec = 0;      // VF6.x
	uint32_t power = 0;  // VI6 & 0xff
	uint32_t first = 0;  // its first vertex in GpuList::verts
};
static_assert(sizeof(GpuStrip) == 16, "the shader's layout");

// One triangle of a strip: vertices i-2, i-1, i (indices into verts) and the strip (16 bytes).
struct GpuTri {
	uint32_t v[3];
	uint32_t strip;
};
static_assert(sizeof(GpuTri) == 16, "the shader's layout");

// A run of consecutive strips drawn with one GS state.
struct GpuRun {
	uint32_t first_tri = 0, tris = 0;
	uint32_t first_strip = 0, strips = 0;
};

struct GpuList {
	uint64_t key = 0;
	std::vector<GpuVertex> verts;
	std::vector<GpuStrip> strips;
	std::vector<GpuTri> tris;
	std::vector<GpuRun> runs;
	// The marker stream: A+D qwords (value, register) without GIF tags.
	std::vector<Qw> ad;
	// Per strip: the packet qword of its first vertex in skin_mesh_list's packet (the CPU check).
	std::vector<uint32_t> packet_first;
	uint32_t packet_qwords = 0;
	uint32_t max_bone = 0;            // the highest bone id any vertex or bone list names
	int32_t slot_bone[20];            // the palette left: slot k holds bone slot_bone[k] (-1: untouched)
	uint64_t in_qwc = 0, out_qwc = 0; // the entries' record and packet qwords (the guest cost fit)
	uint32_t entries = 0;
	WalkStats stats;
};

// The cache key of a mesh list: its address, the entry table and the first qword of every
// chunk (a reload at the same address with other data changes it).
uint64_t gpu_list_key(const EeImage& ee, uint32_t list);

// Reads the mesh list's records into `out`. False (with out->stats.error) when the list uses
// something the static form cannot hold: a palette offset that is not a slot, a slot that no
// bone list of this list filled (it would read the palette an earlier call left).
bool build_gpu_list(const EeImage& ee, uint32_t list, GpuList* out);

// The pass constants (VU0 data memory and VF8-VF11 as render_player_pass left them).
struct GpuPass {
	float q0[4], q1[4];  // clip scale xyz, colour limit; environment scale (z), ADC word (w, bits)
	float l[4][4];       // data 0x080-0x0b0: three light directions, the eye vector
	float env[3][4];     // data 0xfc0-0xfdf: the environment matrix rows 0-2
	float vf[4][4];      // VF8-VF11: three light colours and the ambient
	uint32_t mode[4];    // mode[0] bit 0: SkinRegs::spec_is_diffuse (the specular strips run the diffuse program)
};
static_assert(sizeof(GpuPass) == 224, "the shader's layout");
GpuPass gpu_pass_from(const Vu0Mem& m, const SkinRegs& r);

// The vertex shader in C++: vertex `v` of strip `s` with `bones` (12 qwords per bone id, as in
// EE memory). `judge` gets the vertex's six guard-band judgements (CLIP bits); `before` is the
// judgements of the two vertices before it in the list (0x0250 skips its highlight when any is
// set; the first two vertices of a list see 0, where the game sees the previous call's). The
// XYZF2 qword's ADC word is left 0: a triangle is dropped when its three vertices' judgements
// are not all zero (and the ADC word of data 0x01c has bit 15).
void skin_gpu_vertex(const GpuList& g, uint32_t s, uint32_t v, const float* bones, const GpuPass& p, uint32_t before,
                     SkinOut* out, uint32_t* judge);

}  // namespace rt::native
