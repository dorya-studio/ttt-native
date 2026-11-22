// SPDX-License-Identifier: GPL-3.0-or-later
//
// The logic-state hash (the rollback session's desync check). StateHash (state_hash.h) hashes the whole
// machine: a frame whose render phase is skipped (a rollback's re-run) differs from a drawn one in
// the render side (render buffers, the scratchpad, VU1, some words of stage objects ...), so it
// cannot tell a desync from a skipped frame. This hash covers a positive list of the game's logic
// state instead:
//   - the guest clock and main's gp, sp and ra (the other registers are dead at the vsync wait and
//     hold what the render phase left in them: see compute());
//   - libc rand()'s state as the game's logic sees it (SimSkip::game_rand: with --render-model the
//     render phase steps a copy of it, so inside that window the game's value is kept by the host);
//   - the EE RAM ranges of defaults(): the ELF's writable data (.data, .sdata, .sbss) but the render
//     words, the effect pool, the fighters' block (motion arrays, the four fighter structs, voices,
//     the AI, pads, effect lists) and the per-fighter hide counters, at fixed addresses (the
//     derivation and its checks are in the note: word diffs of drawn against skipped runs and of a
//     fight's frames against each other).
// Not covered (on purpose): the MFIFO rings, the render buffers, the scratchpad, VU0 data and VU1,
// IOP RAM (sound and file I/O), the stacks, and the load areas of .bss (stage- and
// character-dependent contents that hold render copies too).
//
// `rt-boot --logic-hash FILE[@N]` writes "VBLANK CYCLES HASH SCENE" lines like --state-hash (with
// --state-hash-parts, " l" and each range's own hash too). RT_DBG_LOGIC_RANGES=FILE replaces the
// list ("LO HI NAME" per line, hex, HI exclusive) for derivation runs.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "rc_abi.h"
#include "state_hash.h"

namespace rt::boot {

class LogicHash {
public:
	struct Range {
		uint32_t lo, hi;  // guest EE RAM addresses, hi exclusive
		std::string name;
	};
	static constexpr uint32_t kImpurePtr = 0x004f22e0u;  // libc's _impure_ptr (read at 0x417c50)
	static constexpr uint32_t kRandOff = 0xa8u;          // rand()'s 64-bit state in the reent struct

	LogicHash() : ranges_(defaults()) {}

	static std::vector<Range> defaults();

	bool load(const std::string& path, std::string* why) {
		std::FILE* f = std::fopen(path.c_str(), "r");
		if (!f) {
			*why = "cannot read " + path;
			return false;
		}
		ranges_.clear();
		char line[256];
		while (std::fgets(line, sizeof line, f)) {
			unsigned lo = 0, hi = 0;
			char name[128] = "";
			if (line[0] == '#') continue;
			if (std::sscanf(line, "%x %x %127s", &lo, &hi, name) >= 2 && hi > lo) ranges_.push_back({lo, hi, name});
		}
		std::fclose(f);
		return true;
	}
	const std::vector<Range>& ranges() const { return ranges_; }
	size_t bytes() const {
		size_t n = 0;
		for (const Range& r : ranges_) n += r.hi - r.lo;
		return n;
	}

	// `ram`: EE RAM (ram_size bytes); `rand_state`: the game's rand() state (SimSkip::game_rand).
	// The 8 bytes of rand()'s state in RAM are left out of the ranges and hashed as rand_state.
	uint64_t compute(uint64_t cycles, const RcEe& c, const uint8_t* ram, uint32_t ram_size, uint64_t rand_state,
	                 std::string* parts = nullptr) const {
		// The registers: at the VBLANK checkpoint main waits in vsync_wait, and main's loop carries
		// no state in registers from one frame to the next (0x357e08: every local is set again
		// before it is read). What the render phase leaves in them is dead and differs: HI/LO, f0-f19,
		// FCR31.C (OPT1), the GPRs' upper halves (124104: a1's for 193 VBLANKs), even callee-saved s1
		// (144957: 2 drawn, 4 skipped for 1,343 VBLANKs, the count of a render loop). So only the
		// stack, global and return pointers are hashed: where main stands.
		const uint64_t where[3] = {c.gpr[28].lo, c.gpr[29].lo, c.gpr[31].lo};
		uint64_t h = StateHash::mix_block(reinterpret_cast<const uint8_t*>(where), sizeof where, cycles ^ kSeed);
		h = StateHash::mix_block(reinterpret_cast<const uint8_t*>(&rand_state), 8, h);
		uint32_t rp = 0;
		std::memcpy(&rp, ram + (kImpurePtr & (ram_size - 1)), 4);
		const uint32_t ra = (rp & 0x1FFFFFFFu) + kRandOff;
		if (parts) *parts = " l";
		for (const Range& r : ranges_) {
			if (r.hi > ram_size) continue;
			uint64_t x = 0;
			if (ra >= r.lo && ra + 8 <= r.hi) {
				x = StateHash::mix_block(ram + r.lo, ra - r.lo, r.lo);
				x = StateHash::mix_block(ram + ra + 8, r.hi - ra - 8, x);
			} else {
				x = StateHash::mix_block(ram + r.lo, r.hi - r.lo, r.lo);
			}
			h = StateHash::mix_block(reinterpret_cast<const uint8_t*>(&x), 8, h);
			if (parts) {
				char b[24];
				std::snprintf(b, sizeof b, "%016llx,", (unsigned long long)x);
				*parts += b;
			}
		}
		if (parts && parts->back() == ',') parts->pop_back();
		return h;
	}

private:
	static constexpr uint64_t kSeed = 0x3c6ef372fe94f82bull;
	std::vector<Range> ranges_;
};

// The list: spans of
// logic state at fixed addresses, less the holes of render state inside them. A hole is a global
// that only the skipped part of the render phase references (the decompiled code's call graph: the fighters' and
// the stage's passes, not the effects pass) or a word that drawn and render-skipped runs were seen
// to leave apart; each is widened to its object.
inline std::vector<LogicHash::Range> LogicHash::defaults() {
	struct Span {
		uint32_t lo, hi;
		const char* name;
	};
	static const Span spans[] = {
	    // .data: sound commands 0x43ef00, camera, session 0x444298, unlocks 0x442700, the save
	    // blocks, libc (rand()'s reent struct 0x4f1ff0) ...
	    {0x0041e100u, 0x004f2760u, "data"},
	    // .sdata/.sbss: the globals (scene 0x5f2420, frame counter 0x5f2418, draw flags 0x5f3300,
	    // effect counts 0x5f34c8 ...)
	    {0x005f2400u, 0x005f3910u, "sdata"},
	    // the effect pool: 512 objects of 0x160 at *(0x5f2620) = 0x769d10 (kept by the skip: sim_skip.h)
	    {0x00769d10u, 0x00795d10u, "fx_pool"},
	    // the fighters' block: per-fighter motion arrays (0x856e00, 0x8713d0, 0x874850; 0x365040-),
	    // the four fighter structs 0x875e40 (stride 0xb8a0), voices 0x8a4100 (0x376268), the AI's
	    // state 0x8a42d0- and 0x8b4000- (0x379e70-0x382xxx), pads 0x8b9490, file slots 0x8b9540, the
	    // effect lists 0x8bbe10 and buckets 0x8bc0d0, the effect list 0x8d32a0
	    {0x00856e00u, 0x008d3600u, "fighters"},
	    // the per-fighter hide counters of 0x3d73e0
	    {0x01fb36d0u, 0x01fb3700u, "hide"},
	};
	static const Span holes[] = {
	    {0x0041e200u, 0x0041e220u, "a render word 0x41e214 (124104)"},
	    {0x0041e9c0u, 0x0041ea00u, "the MFIFO controller block (map.md section 5)"},
	    {0x0043be00u, 0x0043be40u, "a matrix only render_player 0x343578 writes"},
	    {0x0045cf00u, 0x0045d210u, "the packet templates of 0x350958 and render 0x351108's words (220115)"},
	    {0x0045da40u, 0x0045dab0u, "render 0x351108's words"},
	    {0x0045efe0u, 0x0045f000u, "the stage pass 0x3e2de8's words"},
	    {0x0045f230u, 0x0045f240u, "the stage pass 0x3e2de8's word"},
	    {0x00465890u, 0x004658a0u, "render 0x3426f8/0x342c78's word"},
	    {0x004f1f40u, 0x004f1f50u, "render 0x34b048's word"},
	    {0x005f3144u, 0x005f3154u, "the lights of 0x3430c0 (render, the stage pass)"},
	    {0x005f3348u, 0x005f334cu, "upload_texture_set 0x362820's last id"},
	    {0x005f36f0u, 0x005f3710u, "0x3d6000's words (render)"},
	    {0x005f386cu, 0x005f3870u, "a stage effect counter (0x3ec500)"},
	    {0x008c6520u, 0x008c65c0u, "the overlay block of 0x3a96e8/0x3a9670 (render)"},
	    {0x008d26a8u, 0x008d26b0u, "render 0x3aab30's words"},
	};
	// In each of the four fighter structs (0x875e40, stride 0xb8a0), words the render phase writes and
	// the logic later overwrites (drawn and skipped apart, then equal again; the logic unchanged):
	// two 0x40-byte blocks used as scratch for one frame now and then (124104 VBLANK 4,440: 64-bit
	// words drawn, floats skipped) and a float beside them (+0x1edc: -0.0 skipped, 182951 VBLANK
	// 12,478); three records of matrices at +0x57f0-0x5b9f and records of 0x80 at +0xa080-0xa2ff
	// (a recorded play, VBLANK 16,248-16,296). The coverage bot's runs (cover_bot.h):
	// two floats +0x1e18/+0x1e1c, +0.0 in one run and -0.0 in the other for a single VBLANK (9 of 172,745
	// round VBLANKs of the coverage run, fighters 0 and 1, five stages), equal again at the next one.
	static const uint32_t fighter_holes[][2] = {{0x1e18u, 0x1e20u}, {0x1ed0u, 0x1ee0u}, {0x4a30u, 0x4a70u}, {0x50f0u, 0x5130u},
	                                            {0x57f0u, 0x5ba0u}, {0xa080u, 0xa300u}};
	std::vector<Span> hs(std::begin(holes), std::end(holes));
	for (uint32_t k = 0; k < 4; ++k)
		for (const auto& fh : fighter_holes)
			hs.push_back({0x00875e40u + k * 0xb8a0u + fh[0], 0x00875e40u + k * 0xb8a0u + fh[1], "fighter scratch"});
	std::sort(hs.begin(), hs.end(), [](const Span& x, const Span& y) { return x.lo < y.lo; });
	std::vector<Range> out;
	for (const Span& sp : spans) {
		uint32_t at = sp.lo;
		int part = 0;
		for (const Span& h : hs) {
			if (h.hi <= sp.lo || h.lo >= sp.hi) continue;
			if (h.lo > at) out.push_back({at, h.lo, std::string(sp.name) + std::to_string(part++)});
			at = h.hi;
		}
		if (sp.hi > at) out.push_back({at, sp.hi, std::string(sp.name) + std::to_string(part)});
	}
	return out;
}

}  // namespace rt::boot
