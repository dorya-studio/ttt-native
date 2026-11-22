// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --state-probe FILE[@EVERY] (measurement only, off by default; the online-versus study).
// Every EVERY VBLANKs (default 1), at the
// VBLANK checkpoint on the guest thread, it writes one line about the guest-visible memory a
// save state would hold: EE RAM (32 MiB), scratchpad, VU0/VU1 micro and data memory, the GS
// privileged block, IOP RAM (2 MiB) and SPU2 RAM (2 MiB), plus the EE register file:
//   - hashes: the whole set, EE RAM without the two MFIFO rings (0x200000-0x340000, render
//     packets only), and the guest clock in cycles;
//   - the 4 KiB pages changed since the previous probe (ring pages counted apart);
//   - the wall time of an incremental save (compare and copy the changed pages), a full save
//     (one memcpy of everything) and a full restore (memcpy back the same bytes, so the run is
//     unchanged), and of the hash itself.
// Nothing it does changes guest state: the restore writes back the bytes just copied. The kernel,
// timer, DMAC/VIF/GIF, IOP and sound objects are not covered (small; they need serializers).
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "rc_abi.h"
#include "rt_mem.h"

namespace rt::boot {

class StateProbe {
public:
	struct Region {
		const char* name;
		uint8_t* p;
		uint32_t size;
	};

	static constexpr uint32_t kPage = 4096;
	static constexpr uint32_t kRingLo = 0x200000, kRingHi = 0x340000;  // GIF + VIF1 MFIFO rings

	bool open(const std::string& spec) {
		std::string path = spec;
		const size_t at = spec.rfind('@');
		if (at != std::string::npos) {
			every_ = std::max<uint64_t>(1, std::strtoull(spec.c_str() + at + 1, nullptr, 0));
			path = spec.substr(0, at);
		}
		f_ = std::fopen(path.c_str(), "w");
		if (!f_) return false;
		std::fprintf(f_, "# vblank cycles h_all h_logic dirty_pages dirty_ring_pages bytes save_dirty_us save_full_us "
		                 "restore_us hash_us scene\n");
		return true;
	}
	bool on() const { return f_ != nullptr; }

	void add(const char* name, uint8_t* p, uint32_t size) {
		if (p && size) regions_.push_back({name, p, size});
	}

	// At a VBLANK checkpoint (guest thread).
	void probe(uint64_t vb, uint64_t cycles, const RcEe& c, uint32_t scene) {
		if (!f_ || vb % every_ != 0) return;
		if (prev_.empty()) {
			size_t total = 0;
			for (const Region& r : regions_) total += r.size;
			prev_.resize(total);
			full_.resize(total);
			size_t o = 0;
			for (const Region& r : regions_) {
				std::memcpy(prev_.data() + o, r.p, r.size);
				o += r.size;
			}
			bytes_ = total;
		}
		using clk = std::chrono::steady_clock;
		auto us = [](clk::time_point a, clk::time_point b) {
			return std::chrono::duration<double, std::micro>(b - a).count();
		};
		// Incremental save: the pages changed since the previous probe.
		uint64_t dirty = 0, dirty_ring = 0;
		const auto t0 = clk::now();
		size_t o = 0;
		for (const Region& r : regions_) {
			const bool ram = std::strcmp(r.name, "ram") == 0;
			for (uint32_t a = 0; a < r.size; a += kPage) {
				const uint32_t n = std::min(kPage, r.size - a);
				if (std::memcmp(prev_.data() + o + a, r.p + a, n) != 0) {
					std::memcpy(prev_.data() + o + a, r.p + a, n);
					++dirty;
					if (ram && a >= kRingLo && a < kRingHi) ++dirty_ring;
				}
			}
			o += r.size;
		}
		const auto t1 = clk::now();
		// Full save and full restore (the same bytes back).
		o = 0;
		for (const Region& r : regions_) {
			std::memcpy(full_.data() + o, r.p, r.size);
			o += r.size;
		}
		const auto t2 = clk::now();
		o = 0;
		for (const Region& r : regions_) {
			std::memcpy(r.p, full_.data() + o, r.size);
			o += r.size;
		}
		const auto t3 = clk::now();
		// Hashes: everything (memory and the EE registers without pc), and EE RAM without the rings.
		RcEe regs = c;
		regs.pc = 0;
		uint64_t h_all = hash(reinterpret_cast<const uint8_t*>(&regs), offsetof(RcEe, vtab_r), kSeed);
		uint64_t h_logic = kSeed;
		for (const Region& r : regions_) {
			h_all = hash(r.p, r.size, h_all);
			if (std::strcmp(r.name, "ram") == 0) {
				h_logic = hash(r.p, kRingLo, h_logic);
				h_logic = hash(r.p + kRingHi, r.size - kRingHi, h_logic);
			}
		}
		const auto t4 = clk::now();
		std::fprintf(f_, "%llu %llu %016llx %016llx %llu %llu %zu %.1f %.1f %.1f %.1f %x\n", (unsigned long long)vb,
		             (unsigned long long)cycles, (unsigned long long)h_all, (unsigned long long)h_logic,
		             (unsigned long long)dirty, (unsigned long long)dirty_ring, bytes_, us(t0, t1), us(t1, t2),
		             us(t2, t3), us(t3, t4), scene);
	}

	void close() {
		if (f_) std::fclose(f_);
		f_ = nullptr;
	}
	~StateProbe() { close(); }

private:
	static constexpr uint64_t kSeed = 0x9e3779b97f4a7c15ull;
	// Four multiply-rotate lanes over 8-byte words (not cryptographic; equal inputs, equal hashes).
	static uint64_t hash(const uint8_t* p, size_t n, uint64_t seed) {
		constexpr uint64_t k = 0xff51afd7ed558ccdull;
		uint64_t a = seed, b = seed ^ 0x1234567ull, c = seed + k, d = ~seed;
		size_t i = 0;
		for (; i + 32 <= n; i += 32) {
			uint64_t w[4];
			std::memcpy(w, p + i, 32);
			a = ((a ^ w[0]) * k);
			a = (a << 31) | (a >> 33);
			b = ((b ^ w[1]) * k);
			b = (b << 31) | (b >> 33);
			c = ((c ^ w[2]) * k);
			c = (c << 31) | (c >> 33);
			d = ((d ^ w[3]) * k);
			d = (d << 31) | (d >> 33);
		}
		uint64_t h = a ^ (b * 3) ^ (c * 5) ^ (d * 7) ^ n;
		for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
		h ^= h >> 29;
		return h * k;
	}

	std::FILE* f_ = nullptr;
	uint64_t every_ = 1;
	std::vector<Region> regions_;
	std::vector<uint8_t> prev_, full_;
	size_t bytes_ = 0;
};

}  // namespace rt::boot
