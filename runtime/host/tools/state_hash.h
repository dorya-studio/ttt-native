// SPDX-License-Identifier: GPL-3.0-or-later
//
// The per-VBLANK state hash (online versus):
// a 64-bit hash of the guest state a desync would show in, taken at the VBLANK checkpoint on the
// guest thread: the guest clock, the EE register file (without pc and the host pointers), EE RAM
// without the two MFIFO rings 0x200000-0x340000 (render packets only;
// they would differ once re-simulated frames skip drawing), the scratchpad, VU0/VU1 micro and data
// memory and IOP RAM. The study's probe (state_probe.h, `h_logic`) covers the same EE RAM bytes;
// this one is built to be cheap enough for every VBLANK: eight independent multiply-rotate lanes
// over 64-byte blocks (about 1 ms for the 35 MiB on an M-series core, measured in the note).
//
// `rt-boot --state-hash FILE[@N]` writes "VBLANK CYCLES HASH SCENE" every N VBLANKs (default 1);
// tools/state_hash_cmp.py compares two such files (the first VBLANK that differs). The lockstep
// session (net_session.h) exchanges the same hash with the peer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "rc_abi.h"

namespace rt::boot {

class StateHash {
public:
	struct Region {
		const uint8_t* p;
		size_t size;
	};
	static constexpr uint32_t kRingLo = 0x200000, kRingHi = 0x340000;  // GIF + VIF1 MFIFO rings

	// `ram` is EE RAM: added without the rings. Others are added whole.
	void add_ee_ram(const uint8_t* p, size_t size) {
		if (!p || size <= kRingHi) return;
		add(p, kRingLo);
		add(p + kRingHi, size - kRingHi);
	}
	void add(const uint8_t* p, size_t size) {
		if (p && size) regions_.push_back({p, size});
	}
	// The regions again from scratch (O3e: after a machine snapshot's load, to be sure the hash
	// reads the live buffers).
	void clear() { regions_.clear(); }
	// --state-hash-parts (OPT1, to tell which part differs): " p" and, comma-separated, the hashes of
	// the registers without the temporaries, of the temporaries, then of each region in order
	// (rt-boot: EE RAM below and above the rings, the scratchpad, VU0 code and data, VU1 code and
	// data, the GS privileged block, IOP RAM). The temporaries: HI/LO, the caller-saved FPRs f0-f19
	// and FCR31's condition bit, which a skipped render phase leaves with other dead values at the
	// vsync wait (see sim_skip.h --render-model).
	std::string parts(const RcEe& c) const {
		RcEe regs;
		std::memcpy(&regs, &c, sizeof regs);
		regs.pc = 0;
		struct Tmp {
			rc_u128 hi, lo;
			uint32_t fpr[20], c;
		} t;
		std::memset(&t, 0, sizeof t);  // the padding too (hashed)
		t.hi = regs.hi;
		t.lo = regs.lo;
		std::memcpy(t.fpr, regs.fpr, sizeof t.fpr);
		t.c = regs.fcr31 & 0x00800000u;
		regs.hi = regs.lo = rc_u128{};
		std::memset(regs.fpr, 0, sizeof t.fpr);
		regs.fcr31 &= ~0x00800000u;
		const uint64_t v[2] = {mix_block(reinterpret_cast<const uint8_t*>(&regs), offsetof(RcEe, vtab_r), 0),
		                       mix_block(reinterpret_cast<const uint8_t*>(&t), sizeof t, 0)};
		std::string s = " p";
		char b[24];
		for (const uint64_t x : v) {
			std::snprintf(b, sizeof b, "%016llx,", (unsigned long long)x);
			s += b;
		}
		for (const Region& r : regions_) {
			std::snprintf(b, sizeof b, "%016llx,", (unsigned long long)mix_block(r.p, r.size, 0));
			s += b;
		}
		s.pop_back();
		return s;
	}
	size_t bytes() const {
		size_t n = 0;
		for (const Region& r : regions_) n += r.size;
		return n;
	}

	// The clock, the registers and slice `slice` of `slices` of the memory (the regions as one byte
	// range cut into `slices` pieces of whole 4 KiB pages): slices 1 hashes everything; the lockstep
	// session hashes slice vb % N at VBLANK vb, so both peers hash the same bytes and N VBLANKs cover
	// all of them (the full hash costs about 1.8 ms on the M1, a slice of 8 about 0.25 ms).
	// guest_only (O3e): without xfer_from, the host's note of the last dispatched transfer: a process
	// that loaded a machine snapshot (the guest code unwound, rt::host::Host::load_state) has another
	// one than a process that ran there from its start, with the guest state equal (found with a
	// fresh peer against a veteran's boot snapshot: equal GPRs, FPRs, VU0, memories and clock, only
	// xfer_from 0x3578a0 / 0x3578b0). Off: the hash of O3d and before (their sessions compare it).
	uint64_t compute(uint64_t cycles, const RcEe& c, uint32_t slice = 0, uint32_t slices = 1, bool guest_only = false) const {
		RcEe regs;
		std::memcpy(&regs, &c, sizeof regs);
		regs.pc = 0;
		if (guest_only) regs.xfer_from = 0;
		uint64_t h = mix_block(reinterpret_cast<const uint8_t*>(&regs), offsetof(RcEe, vtab_r), cycles ^ kSeed);
		if (slices <= 1) {
			for (const Region& r : regions_) h = mix_block(r.p, r.size, h);
			return h;
		}
		const size_t total = bytes(), pages = (total + 4095) / 4096;
		const size_t lo = pages * (slice % slices) / slices * 4096, hi = std::min(total, pages * (slice % slices + 1) / slices * 4096);
		size_t at = 0;
		for (const Region& r : regions_) {
			const size_t a = std::max(lo, at), b = std::min(hi, at + r.size);
			if (a < b) h = mix_block(r.p + (a - at), b - a, h);
			at += r.size;
		}
		return mix_block(reinterpret_cast<const uint8_t*>(&slice), sizeof slice, h);
	}

	// Eight lanes of (x ^ w) * k, rotated; folded at the end with the length. Not cryptographic:
	// equal inputs give equal hashes on every host (little-endian words, integer arithmetic only).
	static uint64_t mix_block(const uint8_t* p, size_t n, uint64_t seed) {
		constexpr uint64_t k = 0xff51afd7ed558ccdull;
		uint64_t l[8];
		for (int i = 0; i < 8; ++i) l[i] = seed + uint64_t(i) * 0x9e3779b97f4a7c15ull;
		size_t i = 0;
		for (; i + 64 <= n; i += 64) {
			uint64_t w[8];
			std::memcpy(w, p + i, 64);
			for (int j = 0; j < 8; ++j) {
				uint64_t x = (l[j] ^ w[j]) * k;
				l[j] = (x << 29) | (x >> 35);
			}
		}
		uint64_t h = seed ^ uint64_t(n);
		for (int j = 0; j < 8; ++j) {
			h ^= l[j] + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
			h *= k;
		}
		for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
		h ^= h >> 31;
		h *= 0x94d049bb133111ebull;
		h ^= h >> 29;
		return h;
	}

private:
	static constexpr uint64_t kSeed = 0x6a09e667f3bcc909ull;
	std::vector<Region> regions_;
};

}  // namespace rt::boot
