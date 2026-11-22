// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --measure-fn ADDR[,ADDR...] (N12a step 4's effects inventory): each listed game
// function runs translated through its override slot (rc-codegen --override ADDR) and is
// measured inclusively: calls, guest EE cycles, host wall time and the guest VU1 starts and
// XGKICKs made inside it, from VBLANK FROM on (--measure-fn LIST@FROM). The game is unchanged
// (Host::call_translated). Numbers only.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "rt_host/host.h"

namespace rt::boot {

class NativeMeasure {
public:
	explicit NativeMeasure(rt::host::Host& h) : h_(h) {}
	// Parses "0x3ab5c8,0x346cd8" and installs the overrides; false (and `why`) when an address
	// has no slot.
	bool install(std::string list, std::string* why) {
		const size_t amp = list.rfind('@');
		if (amp != std::string::npos) {
			from_ = std::strtoull(list.c_str() + amp + 1, nullptr, 0);
			list.resize(amp);
		}
		size_t at = 0;
		while (at < list.size()) {
			const size_t comma = list.find(',', at);
			const std::string a = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
			at = comma == std::string::npos ? list.size() : comma + 1;
			if (a.empty()) continue;
			fns_.push_back(Fn{uint32_t(std::strtoul(a.c_str(), nullptr, 0))});
		}
		for (size_t i = 0; i < fns_.size(); ++i) {
			const uint32_t pc = fns_[i].pc;
			if (!h_.set_override(pc, [this, i](RcEe* c, uint32_t depth) { return call(c, depth, i); })) {
				char b[64];
				std::snprintf(b, sizeof b, "no override slot for 0x%08x", pc);
				*why = b;
				return false;
			}
		}
		return true;
	}
	std::atomic<uint64_t> vblank{0};
	std::string report(uint64_t last_vblank) const {
		const uint64_t vblanks = last_vblank > from_ ? last_vblank - from_ : 0;
		std::string r;
		char b[300];
		for (const Fn& f : fns_) {
			const double per = vblanks ? 1.0 / double(vblanks) : 0.0;
			std::snprintf(b, sizeof b,
			              "measure_fn 0x%08x calls %llu guest_cycles %llu wall_ms %.1f vu1_starts %llu xgkicks %llu "
			              "per_vblank cycles %.0f wall_us %.1f vu1_starts %.1f\n",
			              f.pc, (unsigned long long)f.calls, (unsigned long long)f.cycles, double(f.ns) * 1e-6,
			              (unsigned long long)f.starts, (unsigned long long)f.kicks, double(f.cycles) * per,
			              double(f.ns) * 1e-3 * per, double(f.starts) * per);
			r += b;
		}
		return r;
	}

private:
	struct Fn {
		uint32_t pc = 0;
		uint64_t calls = 0, cycles = 0, ns = 0, starts = 0, kicks = 0;
	};
	int call(RcEe* c, uint32_t depth, size_t i) {
		Fn& f = fns_[i];
		if (vblank.load() < from_) {
			h_.call_translated(c, f.pc, depth);
			return 0;
		}
		const uint64_t s0 = h_.stats().vu1_starts, k0 = h_.stats().vu1_xgkicks, c0 = h_.clock_cycles();
		const auto t0 = std::chrono::steady_clock::now();
		const bool ok = h_.call_translated(c, f.pc, depth);
		f.ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		f.cycles += h_.clock_cycles() - c0;
		f.starts += h_.stats().vu1_starts - s0;
		f.kicks += h_.stats().vu1_xgkicks - k0;
		++f.calls;
		(void)ok;
		return 0;
	}
	rt::host::Host& h_;
	std::vector<Fn> fns_;
	uint64_t from_ = 0;
};

}  // namespace rt::boot
