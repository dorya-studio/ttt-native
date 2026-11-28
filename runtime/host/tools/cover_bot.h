// SPDX-License-Identifier: GPL-3.0-or-later
//
// The coverage bot (rt-boot --cover-bot SPEC).
// An offline VS session that walks every character and every stage with no one at the keyboard, so that
// the logic hash (logic_hash.h) can be checked drawn against skipped (and through forced rollbacks) over
// the whole roster:
//
//  - the boot to VS character select: the lobby's autopilot (online_play.h Autopilot) on pad 1;
//  - at each character select both pads pick two characters by the select's own cursor: the cursor
//    (side context +4, 0x4497ac + side * 0x1c) walks the select grid 0x449508 (36 cells of 12 bytes:
//    +1..+4 the neighbour up, down, left, right; u16 +6 the character id, 0x36 an empty cell that a move
//    passes over, 0x37 the random cell; 0x3cdb30) to the planned cell by the shortest path, then a
//    face button confirms (Square, Cross, Triangle, Circle, L1: the costume, 0x3cdf30); the plan takes
//    the grid's character cells in order, four picks a match, one confirm button per pass over the
//    cells (5 x 34 picks, 43 matches: every character with every button);
//  - the online VS rules (online_play.h VsRules: no handicap or stage step) but the health (SPEC
//    health=H, 40 % by default: shorter rounds) and the stage:
//    the stage step's row (u16 0x5f2e5e) is set to the match's row of 0x449210 (0-19, then again), so
//    the match flow's 0x3c38c8 takes that stage instead of the random pick;
//  - both fighters the game's CPU AI (online_play.h CpuControl, mask 3, the AI level of SPEC);
//  - with SPEC rounds=N (1-5) the match length, rounds to win (online_play.h RoundRule, as a room's);
//    without it the game's own setting.
//
// Everything it writes is a function of guest memory at the VBLANK and the bot's count of selects, so a
// --replay of its --record with the same --cover-bot gives the same run (the sync test, --rollback-test,
// re-runs it: the writes happen outside rounds, where nothing is re-run).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>

#include "online_play.h"

namespace rt::boot::cover {

constexpr uint32_t kGrid = 0x00449508u, kGridStride = 12u;
constexpr int kCells = 36;
constexpr uint16_t kEmpty = 0x36, kRandom = 0x37;
constexpr uint32_t kCursor = 0x004497acu;  // side context +4 (online_play.h kSelectState + 4)
constexpr uint32_t kPicks = 0x004496c8u;   // the select's picks: side * 0x60 + pick * 0xc: {u32 id, u32 costume, u16}
constexpr uint32_t kStageRows = 20;         // 0x449210's rows 0-19 (row 20 is RANDOM)

class CoverBot {
public:
	int matches = 20;     // stop after this many matches (the select after the last one ends the run)
	int first_row = 0;    // the first match's stage row
	int level = (4 << 8) | 7;  // the AI level (CpuControl::parse_level)
	int pick_offset = 0;  // the plan starts at this pick (a second run covers other cells and buttons)
	int health = 40;      // the VS handicap (life %, 1-150; 0x3c5368): shorter rounds than the online 100
	int rounds = 0;       // rounds to win (online_play.h RoundRule; 0: the game's own)

	// Parses "matches=N,stage=R,level=L:S,offset=K,health=H,rounds=W" (any subset). False on a bad item.
	bool parse(const std::string& spec) {
		size_t p = 0;
		while (p < spec.size()) {
			size_t e = spec.find(',', p);
			if (e == std::string::npos) e = spec.size();
			const std::string item = spec.substr(p, e - p);
			p = e + 1;
			const size_t eq = item.find('=');
			if (eq == std::string::npos) return false;
			const std::string k = item.substr(0, eq), v = item.substr(eq + 1);
			if (k == "matches") matches = std::atoi(v.c_str());
			else if (k == "stage") first_row = std::atoi(v.c_str());
			else if (k == "offset") pick_offset = std::atoi(v.c_str());
			else if (k == "health") health = std::atoi(v.c_str());
			else if (k == "rounds") {
				rounds = std::atoi(v.c_str());
				if (rounds < online::RoundRule::kMin || rounds > online::RoundRule::kMax) return false;
			}
			else if (k == "level") {
				level = online::CpuControl::parse_level(v.c_str());
				if (level < 0) return false;
			} else return false;
		}
		return matches > 0 && health >= 1 && health <= 150;
	}

	bool done() const { return done_; }
	int selects() const { return selects_; }

	// The guest writes of this VBLANK (both runs of a pair, live or re-run alike). read(addr) -> u32.
	template <class Read, class Write>
	void apply(const online::GuestView& g, Read&& read, Write&& write) {
		if (g.mode != 1) return;
		if (g.scene == 5) {
			online::VsRules::apply(g, read, write);
			write(online::VsRules::kStageIndex, 2u, stage_row());
			for (uint32_t side = 0; side < 2; ++side) write(online::VsRules::kHandicap + side * 6u, 2u, uint32_t(health));
		}
		online::CpuControl::apply(g, 3u, level, write);
		online::RoundRule::apply(g, rounds, write);
	}

	// Every live VBLANK (not re-run frames), before apply(): the count of selects (the stage's row).
	void track(uint64_t vb, const online::GuestView& g) {
		if (g.scene != last_scene_) {
			if (g.scene == 5 && g.mode == 1) {
				++selects_;
				entered_ = vb;
				for (auto& s : side_) s = Side{};
				if (selects_ > matches) done_ = true;
			}
			if (g.scene == 4 && g.mode == 1) noted_ = false;
			last_scene_ = g.scene;
		}
	}

	// The pads of this VBLANK (out[0] pad 1, out[1] pad 2), after track(). Call once per live VBLANK.
	template <class Read>
	void pads(uint64_t vb, const online::GuestView& g, Read&& read, uint16_t out[2]) {
		out[0] = out[1] = 0;
		if (!ap_.done()) {
			out[0] = ap_.step(vb, g);
			return;
		}
		if (g.scene == 4 && g.mode == 1 && g.sub == 7 && !noted_) {
			noted_ = true;
			uint32_t c[4], k[4];
			for (uint32_t s = 0; s < 4; ++s) {
				c[s] = read(kPicks + (s >> 1) * 0x60u + (s & 1u) * 0xcu);
				k[s] = read(kPicks + (s >> 1) * 0x60u + (s & 1u) * 0xcu + 4u);
			}
			std::printf("cover match %d vblank %llu stage 0x%x row %u chars %u/%u %u/%u %u/%u %u/%u\n", selects_,
			            (unsigned long long)vb, half(read, online::VsRules::kStageId), stage_row(), c[0], k[0], c[1], k[1],
			            c[2], k[2], c[3], k[3]);
			std::fflush(stdout);
		}
		if (g.scene != 5 || g.mode != 1 || vb < entered_ + 60) return;
		if (cells_.empty()) read_cells(read);
		for (int side = 0; side < 2; ++side) out[side] = select_step(vb, g, read, side);
	}

	// The grid's character cells (the plan's order) and how many picks the plan has made.
	const std::vector<int>& cells() const { return cells_; }

private:
	struct Side {
		uint64_t next = 0;  // no press before this VBLANK
		int hold = 0;
		uint16_t held = 0;
		int confirm_picks = -1;  // the pick count when the last confirm was pressed
		int tries = 0;           // confirms that did not take for this pick
		int last_picks = -1;
	};
	template <class Read>
	static uint32_t byte(Read& read, uint32_t a) {
		return (read(a & ~3u) >> (8 * (a & 3u))) & 0xffu;
	}
	template <class Read>
	static uint32_t half(Read& read, uint32_t a) {
		return (read(a & ~3u) >> (8 * (a & 3u))) & 0xffffu;
	}
	uint32_t stage_row() const {
		return uint32_t(first_row + (selects_ > 0 ? selects_ - 1 : 0)) % kStageRows;
	}
	template <class Read>
	uint16_t cell_id(Read& read, int c) const {
		return uint16_t(half(read, kGrid + uint32_t(c) * kGridStride + 6u));
	}
	template <class Read>
	int neighbour(Read& read, int c, int dir) const {  // dir 0 up, 1 down, 2 left, 3 right
		return int(byte(read, kGrid + uint32_t(c) * kGridStride + 1u + uint32_t(dir)));
	}
	template <class Read>
	void read_cells(Read& read) {
		cells_.clear();
		for (int c = 0; c < kCells; ++c) {
			const uint16_t id = cell_id(read, c);
			if (id != kEmpty && id != kRandom) cells_.push_back(c);
		}
		std::printf("cover grid %zu character cells:", cells_.size());
		for (int c : cells_) std::printf(" %d=%u", c, cell_id(read, c));
		std::printf("\n");
		std::fflush(stdout);
	}
	// Where a move goes from cell c (0x3cdb30): over empty cells; -1 when it does not move.
	template <class Read>
	int move(Read& read, int c, int dir) const {
		int u = neighbour(read, c, dir);
		for (int n = 0; n < kCells && u < kCells && cell_id(read, u) == kEmpty; ++n) u = neighbour(read, u, dir);
		if (u >= kCells || u == c || cell_id(read, u) == kEmpty || cell_id(read, u) == kRandom) return -1;
		return u;
	}
	// The first move of a shortest path from `from` to `to` (-1: none or there).
	template <class Read>
	int first_move(Read& read, int from, int to) const {
		if (from == to || from < 0 || from >= kCells) return -1;
		int first[kCells];
		for (int& f : first) f = -2;
		std::deque<int> q;
		first[from] = -1;
		q.push_back(from);
		while (!q.empty()) {
			const int c = q.front();
			q.pop_front();
			for (int d = 0; d < 4; ++d) {
				const int u = move(read, c, d);
				if (u < 0 || first[u] != -2) continue;
				first[u] = c == from ? d : first[c];
				if (u == to) return first[u];
				q.push_back(u);
			}
		}
		return -1;
	}
	template <class Read>
	uint16_t select_step(uint64_t vb, const online::GuestView& g, Read& read, int side) {
		Side& s = side_[side];
		if (s.hold > 0) {
			--s.hold;
			return s.held;
		}
		if (vb < s.next) return 0;
		const uint32_t st = g.sel_state[side];
		const int picks = g.sel_picks[side];
		if (st == 3 || st == 4) return press(s, vb, online::kCross, 45);
		if (st != 1 || picks >= 2 || cells_.empty()) return 0;
		if (s.last_picks != picks) {
			s.last_picks = picks;
			s.tries = 0;
		}
		if (s.confirm_picks == picks) ++s.tries;  // the last confirm did not take
		s.confirm_picks = -1;
		const int pick = pick_offset + (selects_ - 1) * 4 + side * 2 + picks;
		const int target = cells_[size_t(pick) % cells_.size()];
		const int cur = int(read(kCursor + uint32_t(side) * online::kSelectStride));
		if (cur != target && s.tries < 3) {
			static constexpr uint16_t kDirs[4] = {online::kUp, online::kDown, 0x0080 /*left*/, online::kRight};
			const int d = first_move(read, cur, target);
			if (d >= 0) return press(s, vb, kDirs[d], 10);
			s.tries = 3;  // no path: take the cell the cursor is on
		}
		// The costume's button (0x3cdf30: Square 0, Cross 1, Triangle 2, Circle 3, L1 4); Cross after a
		// confirm that did not take.
		// Every (cell, button) pair once in the first 5 x cells picks.
		static constexpr uint16_t kConfirm[5] = {online::kSquare, online::kCross, online::kTriangle, online::kCircle, 0x0400};
		const uint16_t b = s.tries > 0 ? online::kCross : kConfirm[(size_t(pick) / cells_.size()) % 5];
		s.confirm_picks = picks;
		return press(s, vb, b, 50);
	}
	static uint16_t press(Side& s, uint64_t vb, uint16_t b, int wait) {
		s.held = b;
		s.hold = 1;  // two VBLANKs down
		s.next = vb + uint64_t(wait);
		return b;
	}

	online::Autopilot ap_{0};
	std::vector<int> cells_;
	Side side_[2];
	uint16_t last_scene_ = 0xffff;
	int selects_ = 0;
	uint64_t entered_ = 0;
	bool done_ = false, noted_ = false;
};

}  // namespace rt::boot::cover
