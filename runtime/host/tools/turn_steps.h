// SPDX-License-Identifier: GPL-3.0-or-later
//
// Online, the turned view (--net-view left): the sidesteps of the player whose camera is turned
// 180 degrees go the way his picture shows them (TTT SCPS-56002 only).
//
// The half turn swaps left/right (the pad's left/right are swapped before the exchange) and the depth
// axis: "into the screen" of the game's camera is "out of the screen" of the turned one. Up and down
// cannot be swapped on the pad (hold up jumps, hold down crouches from either side), but the game
// picks the depth direction of a step from the screen side, and that pick can be turned:
//
//   a tap of up or down starts the step's first move from the current move's cancel list (in a fight
//   standing: command 0x1010 "up" -> move 0xb7, a tap of down -> the crouch 0x63); that move's list
//   then holds two entries for the same command (neutral, 0x0210), one with requirement 0x41 and one
//   with 0x42 (the requirement's high byte, entry + 3), each starting the step to one side of the
//   fighter (0x14c / 0x14e for the tap up) [V rt-boot --trace-word over the fighter's taken entry
//   +0x4c0].
//   The requirement check 0x36a3f8 reads 0x41 as "the screen side flag is 0" and 0x42 as "it is 1"
//   (flag 0x5f3320 + side * 2, written by 0x35bf58 from the fighters' screen x +0x624: 1 when the
//   fighter stands right of the other). The fighter's move then steps along its own left or right, so
//   from the left of the screen 0x41's step goes into the screen and from the right 0x42's.
//
//   Before them the same groups hold 0x43 / 0x44 (the same flag test and the fighter's angle +0x40
//   above 0x4000) -> 0x152 / 0x150; the tap down's group (0x47be4c) has the four with the moves
//   exchanged (0x47c32a for the tap up; both in the shared table, so every character steps this way).
//
// For the turned port's fighter the screen side the player sees is the other one, so the rule here
// gives that fighter the other entry: the override slot of cancel_walk 0x36a1e0(list, frame,
// player, other) exchanges the codes 0x41 / 0x42 and 0x43 / 0x44 in the list (and in the shared
// groups the list includes, 0x8004 -> 0x479d60 up to 0x8005) for the one call
// (Host::call_translated), then puts the bytes back, also in the fighter's copy of the taken entry
// (+0x4c0). Nothing else changes: the side flag keeps its value for the forward/back mapping
// (0x36e188), the other side-dependent requirements (tag-ins 0x54-0x5b, 0x5e) and the opponent; up
// and down stay jump and crouch (a tap of down starts from the crouch 0x63, a held up goes on from
// 0xb7 into the jump); a CPU-played fighter (+0x420 = 2) keeps the game's pick.
//
// Lockstep: the rule changes guest state, so both peers apply it for the same ports: the turned ports
// are agreed at the handshake (net_session.h, the extension block) and set from the session's first
// VBLANK on both sides. Without a turned port nothing is installed (or only --combo-window's widening,
// which shares the slot and runs first).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "combo_window.h"
#include "rc_abi.h"
#include "rt_host/host.h"
#include "rt_mem.h"

namespace rt::boot {

class TurnSteps {
public:
	static constexpr uint32_t kCancelWalk = ComboWindow::kCancelWalk;  // 0x36a1e0
	static constexpr uint32_t kShared = ComboWindow::kShared;          // 0x479d60
	static constexpr uint32_t kEntry = ComboWindow::kEntry;            // 14 bytes
	static constexpr uint32_t kMaxEntries = 1024;
	// Requirement codes in pairs: screen side flag 0 / 1 (0x41 / 0x42), and the same with the
	// fighter's angle +0x40 above 0x4000 (0x43 / 0x44).
	static constexpr uint8_t partner(uint8_t code) {
		return code == 0x41 ? 0x42 : code == 0x42 ? 0x41 : code == 0x43 ? 0x44 : code == 0x44 ? 0x43 : 0;
	}
	// The requirement byte (entry + 3: flag 0x80 and the code) with the code's partner; b when none.
	static constexpr uint8_t turned(uint8_t b) {
		return partner(b & 0x7f) ? uint8_t((b & 0x80) | partner(b & 0x7f)) : b;
	}

	// combo: --combo-window's widening (shares the slot), or null.
	TurnSteps(rt::host::Host& h, ComboWindow* combo, bool log) : h_(h), combo_(combo), log_(log) {}

	// The turned pad ports (bit 0 P1, bit 1 P2); 0 removes the rule (the slot goes back to
	// --combo-window's override, or to none). False when the module has no slot.
	bool set_ports(uint8_t mask) {
		ports_ = mask & 3u;
		if (ports_) return h_.set_override(kCancelWalk, [this](RcEe* c, uint32_t d) { return walk(c, d); });
		if (combo_) return combo_->install();
		h_.set_override(kCancelWalk, nullptr);
		return true;
	}
	uint8_t ports() const { return ports_; }
	uint64_t walks() const { return walks_; }      // walks of a turned fighter's list with a step entry
	uint64_t taken() const { return taken_; }      // of those, walks that took such an entry

private:
	int walk(RcEe* c, uint32_t depth) {
		if (combo_) combo_->widen(c);
		RtMem* m = h_.mem();
		const uint32_t list = uint32_t(c->gpr[4].lo), player = uint32_t(c->gpr[6].lo);
		if (list == 0 || player == 0) return 1;
		const uint32_t port = uint32_t(rt_mem_read(m, player + 0x428, 4));
		if (port > 1 || !(ports_ & (1u << port))) return 1;
		if (rt_mem_read(m, player + 0x420, 4) == 2) return 1;  // the game's CPU plays it
		if (depth + 1u >= RC_MAX_DEPTH) return 1;              // call_translated would unwind
		// The requirement bytes (entry + 3) with code 0x41 or 0x42 in this walk's entries.
		std::vector<uint32_t>& at = at_;
		at.clear();
		auto scan = [&](uint32_t e) {
			const uint8_t b = uint8_t(rt_mem_read(m, e + 3, 1));
			if (turned(b) != b) at.push_back(e + 3);
		};
		uint32_t p = list;
		for (uint32_t n = 0; n < kMaxEntries; ++n, p += kEntry) {
			const uint32_t cmd = uint32_t(rt_mem_read(m, p, 2));
			if (cmd == 0x8000u) break;
			if (cmd == 0x8005u) continue;
			if (cmd != 0x8004u) {
				scan(p);
				continue;
			}
			uint32_t s = kShared + uint32_t(rt_mem_read(m, p + 6, 2)) * kEntry;
			for (uint32_t k = 0; k < kMaxEntries; ++k, s += kEntry) {
				const uint32_t sc = uint32_t(rt_mem_read(m, s, 2));
				if (sc == 0x8005u || sc == 0x8000u) break;
				scan(s);
			}
		}
		if (at.empty()) return 1;
		std::sort(at.begin(), at.end());
		at.erase(std::unique(at.begin(), at.end()), at.end());  // a shared group included twice
		for (uint32_t a : at) rt_mem_write(m, a, 1, turned(uint8_t(rt_mem_read(m, a, 1))));
		const bool back = h_.call_translated(c, kCancelWalk, depth);  // false: unwound, c->pc carries it on
		for (uint32_t a : at) rt_mem_write(m, a, 1, turned(uint8_t(rt_mem_read(m, a, 1))));  // back
		++walks_;
		// The fighter's copy of the taken entry (0x36ce28: +0x4c0, flag +0x4ce) gets the game's byte.
		const uint32_t e = uint32_t(c->gpr[2].lo);  // the walker's result: the taken entry or the end
		if (back && e && rt_mem_read(m, e, 2) != 0x8000u) {
			for (uint32_t a : at)
				if (a == e + 3) {
					rt_mem_write(m, player + 0x4c3, 1, rt_mem_read(m, a, 1));
					++taken_;
					if (log_)
						std::printf("turn_steps port %u entry 0x%08x cmd 0x%04x req 0x%02x (the game's 0x%02x) -> move 0x%04x\n",
						            port, e, uint32_t(rt_mem_read(m, e, 2)), uint32_t(turned(uint8_t(rt_mem_read(m, a, 1)))),
						            uint32_t(rt_mem_read(m, a, 1)), uint32_t(rt_mem_read(m, e + 6, 2)));
				}
		}
		return 0;
	}

	rt::host::Host& h_;
	ComboWindow* combo_;
	bool log_;
	uint8_t ports_ = 0;
	uint64_t walks_ = 0, taken_ = 0;
	std::vector<uint32_t> at_;
};

}  // namespace rt::boot
