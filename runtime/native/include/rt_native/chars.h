// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native: TTT's characters drawn natively.
//
// The CPU half, portable (Linux, macOS, Windows): it reads the character models and bones from EE
// main memory, walks the record chains as `skin_mesh_draw` 0x343bd0 does, skins every vertex with
// the three skinning programs (diffuse 0x0000, diffuse + specular 0x0250, environment map 0x0c30;
// skin_programs.cpp, a clean-room implementation of their specification) and produces the GIF packet the EE would have sent,
// decoded into GS register writes. A draw list (triangles with their GS state) feeds the renderers:
// rt_native_metal on Apple (chars_metal.h) and, for checks, rt_gs SoftGs.
//
// Game-specific by design: the addresses below are TTT's (SCPS-560.02).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rt::native {

// TTT's addresses and offsets (as the game's functions at 0x343578 and 0x357e08 use them).
namespace ttt {
constexpr uint32_t kPlayers = 0x00875e40;      // player structs, kPlayerStride apart
constexpr uint32_t kPlayerStride = 0xb8a0;
constexpr uint32_t kPlayerCount = 0x005f3300;  // s32: players in the array
constexpr uint32_t kSkipGroup1 = 0x005f2fc0;   // s32: 1 skips mesh group 1 (lists 5-9 of a pass)
constexpr uint32_t kModelTable = 0x01fa7868;   // u32[model id]: the model's container
constexpr uint32_t kOffActive = 0x127;         // u8: drawn
constexpr uint32_t kOffModelId = 0x22;         // u16
constexpr uint32_t kOffBones = 0xdb0;          // 0xc0 bytes per bone
}  // namespace ttt

// A texture decoded to 8-bit R, G, B, A (GS alpha: 0x80 = 1.0) for one TEX0 (and TEXA).
struct DecodedTexture {
	uint32_t width = 0, height = 0;
	std::vector<uint32_t> rgba;  // R | G << 8 | B << 16 | A << 24
};

struct Qw {
	uint32_t w[4] = {0, 0, 0, 0};
};

// EE main memory (a 32 MiB image). Addresses are masked to the physical RAM (KSEG0/1 and the
// mirrors); the scratchpad is not here.
class EeImage {
public:
	EeImage() = default;
	EeImage(const uint8_t* ram, size_t size) : ram_(ram), size_(size) {}
	bool ok(uint32_t addr, size_t bytes) const {
		const size_t a = addr & 0x01ffffffu;
		return ram_ && a + bytes <= size_ && (addr & 0x0e000000u) == 0;
	}
	uint32_t u32(uint32_t addr) const;
	uint16_t u16(uint32_t addr) const;
	uint8_t u8(uint32_t addr) const;
	Qw qw(uint32_t addr) const;

private:
	const uint8_t* ram_ = nullptr;
	size_t size_ = 0;
};

// VU0 data memory (4 KiB) as the skinning programs read it: qword 0 the clip scale (xyz) and
// the colour limit (w), qword 1 the ADC word (w) and the environment scale (z), qwords 8-11 the
// pass's light directions and eye vector, qwords 12+ the bone palette (12 qwords per bone),
// qwords 252-255 the environment matrix.
struct Vu0Mem {
	uint32_t w[1024] = {};
	const float* q(uint32_t qword) const { return reinterpret_cast<const float*>(&w[(qword & 0xffu) * 4u]); }
	uint32_t* qu(uint32_t qword) { return &w[(qword & 0xffu) * 4u]; }
};

// The VU0 registers the EE sets for a pass (VF8-VF11: three light colours and the ambient) and
// for a 0x0250 strip (VF6.x the specular strength, VI6 & 255 the power: 2^VI6).
struct SkinRegs {
	float vf8[4] = {}, vf9[4] = {}, vf10[4] = {}, vf11[4] = {};
	float vf6[4] = {};
	uint32_t vi6 = 0;
	uint32_t clip = 0;  // VI18 (CLIP): the last three guard-band judgements, carried from vertex to vertex
	// VU0 micro memory holds the other overlay, whose 0x0250 is a copy of the diffuse program
	// 0x0000 (the character select loads it): the specular strips are skinned as diffuse ones.
	bool spec_is_diffuse = false;
};
// Whether VU0 micro memory (4 KiB) holds that overlay: its pair at 0x0250 equals the one at 0x0000
// (the specular program's first pair loads from another palette row).
bool spec_is_diffuse_overlay(const uint8_t* micro);

// One vertex record (2 + 2 * nb qwords).
struct SkinIn {
	float stq[4] = {};     // q0: S, T, 1.0, and word 3 (nb in its low 3 bits)
	uint32_t vi[4] = {};   // q1: palette qword offsets of the bones (0 ends the list)
	float n[4][4] = {};    // normal of each influence
	float p[4][4] = {};    // position * weight, weight
	uint32_t nb = 0;
};

// The three qwords the EE writes into the GIF packet for one vertex: STQ, RGBAQ, XYZF2 (PACKED).
struct SkinOut {
	Qw stq, rgba, xyz;
};

enum class SkinProgram : uint32_t { kDiffuse = 0x0000, kSpecular = 0x0250, kUnused0750 = 0x0750, kEnvMap = 0x0c30 };

// One vertex of a program (skin_programs.cpp): host single precision in the caller's floating-point
// mode (rt-boot: round toward zero with denormals flushed as the VU, or IEEE), the fused
// multiply-adds explicit; r.clip is the clip history, updated.
void skin_vertex(SkinProgram prog, const Vu0Mem& m, SkinRegs& r, const SkinIn& in, SkinOut* out);

// Reads the vertex record at `addr`; returns its size in qwords (0 when out of memory).
uint32_t read_vertex(const EeImage& ee, uint32_t addr, SkinIn* in);

struct WalkStats {
	uint32_t lists = 0, entries = 0, bone_lists = 0, groups = 0, strips = 0, vertices = 0;
	uint32_t by_program[4] = {};  // 0x0000, 0x0250, 0x0750, 0x0c30
	std::string error;            // empty: fine
};

// What skin_mesh_draw carries from record to record and from entry to entry: the vertex loop the
// last group header picked (its words 7 and 10-11; s7 and s4 in the game's code).
struct WalkState {
	uint32_t env = 0;   // group word 7: nonzero picks 0x0c30
	uint64_t spec = 0;  // group words 10-11: zero 0x0000, word 10 zero 0x0750, else 0x0250
};

// One entry of a mesh list (12 bytes at `ent`: the record chunk's address and size in qwords, and
// the qwords of GIF packet it produces): the chunk's records are walked as skin_mesh_draw does
// and its packet qwords appended to `packet`. The game sends each entry's packet with one
// fromSPR transfer behind a CNT DMAtag of that size (0x343bd0).
bool skin_mesh_entry(const EeImage& ee, uint32_t ent, uint32_t bones, Vu0Mem& m, SkinRegs& r, WalkState& ws,
                     std::vector<Qw>& packet, WalkStats& st);

// skin_mesh_draw for one mesh list: the palette in `m` is filled from `bones` (player + 0xdb0)
// as the bone-list records say, every strip is skinned, and the GIF packet qwords the EE sends
// to the GIF ring are appended to `packet` (group headers, strip headers, vertices; no DMA tags).
bool skin_mesh_list(const EeImage& ee, uint32_t list, uint32_t bones, Vu0Mem& m, SkinRegs& r,
                    std::vector<Qw>& packet, WalkStats& st);

// The mesh lists render_player_pass(player, lod) draws, in order (0 entries skipped).
std::vector<uint32_t> player_mesh_lists(const EeImage& ee, uint32_t player, uint32_t lod);

// ---- GS side ----------------------------------------------------------------------------

struct GsW {
	uint8_t reg = 0;
	uint64_t value = 0;
};

// The GS register writes of a PATH3 PACKED/REGLIST/A+D packet stream (a minimal GIF decoder:
// the subset the character packets use, plus A+D; IMAGE data is skipped).
std::vector<GsW> decode_gif(const std::vector<Qw>& packet);

// The GS state a primitive is drawn with (one context; the renderers do not switch).
struct DrawState {
	uint64_t prim = 0, tex0 = 0, tex1 = 0, clamp = 0, test = 0, alpha = 0, frame = 0, zbuf = 0;
	uint64_t xyoffset = 0, scissor = 0, texa = 0, fba = 0, pabe = 0, colclamp = 1, dthe = 0, fogcol = 0;
	bool operator==(const DrawState& o) const;
};

struct DrawVertex {
	float s = 0, t = 0, q = 1;  // STQ (FST = 0)
	uint32_t rgba = 0;          // R | G << 8 | B << 16 | A << 24
	uint32_t x = 0, y = 0, z = 0, fog = 0;  // XYZF as written (12.4 fixed point window coordinates)
};

// Triangles (3 vertices each) in drawing order, with a state per run.
struct DrawRun {
	uint32_t state = 0;  // index into DrawList::states
	uint32_t first = 0;  // first vertex (a multiple of 3)
	uint32_t count = 0;  // vertices
};
struct DrawList {
	std::vector<DrawState> states;
	std::vector<DrawVertex> verts;
	std::vector<DrawRun> runs;
	std::vector<DrawVertex> kicked;  // every vertex kicked in the context, in order (for comparisons)
	uint32_t strips = 0, kicks = 0;
};

// Builds draw lists from GS writes: tracks every register both contexts use and turns the
// kicks of primitives in `context` (0 or 1) into triangles (strips and fans expanded; ADC
// vertices queue without drawing). Other contexts and primitive types are ignored.
class DrawCollector {
public:
	explicit DrawCollector(uint32_t context) : ctx_(context) {}
	void write(const GsW& w);
	DrawList& list() { return list_; }
	// Every register value seen (the state at the end).
	const uint64_t* regs() const { return regs_; }

private:
	void kick(const DrawVertex& v, bool draw);
	uint32_t ctx_;
	uint64_t regs_[256] = {};
	DrawList list_;
	DrawVertex q_[3];
	uint32_t nq_ = 0;
	float s_ = 0, t_ = 0, qq_ = 1;
	uint32_t rgba_ = 0;
	bool have_state_ = false;
	DrawState cur_;
};

// Per-vertex comparison of two streams of kicked vertices (native against the emulation).
struct VertexDiff {
	uint64_t compared = 0, xy_exact = 0, xy_within_1 = 0, z_exact = 0, z_within_16 = 0, rgba_exact = 0,
	         rgba_within_2 = 0, stq_rel_1e5 = 0;
	uint32_t max_xy = 0, max_z = 0, max_rgba = 0;
	double max_stq_rel = 0;
};
VertexDiff compare_vertices(const std::vector<DrawVertex>& a, const std::vector<DrawVertex>& b);

}  // namespace rt::native
