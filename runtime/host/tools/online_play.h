// SPDX-License-Identifier: GPL-3.0-or-later
//
// The game side of an online match started from the lobby.
// Everything here changes only this side's own pad before it enters the lockstep exchange, from
// guest memory that is equal on both peers at the VBLANK it is read, so both simulations stay
// one: the record holds what was sent.
//
//  - The autopilot (the room's P1 only, pad port 0): from the boot to VS character select. It
//    presses Start at the title and in an attract demo (not during the boot's logos and loads,
//    nor in the transitions: with the input delay a press lands VBLANKs later); in the main
//    menu (scene 3) it moves the cursor (0x5f2d0e) to VS BATTLE (the mode table 0x51b8b0's row 1,
//    always the visible list's second item: rows 8-10 are the hidden ones) and confirms with
//    Cross, which gives port 0 side 0 and the other pad side 1 (0x3c0fb0, 0x3c12b8). It ends when
//    the session's mode (0x444298) is VS (1) in the match flow or character select (scenes 4,
//    5). The P2 side sends nothing meanwhile. After kGiveUp VBLANKs it stops (the players then
//    navigate themselves).
//  - The masks (both sides, after the autopilot): Select never (Select+Start, 0x3b5130, goes back
//    to the main menu from the match flow and from character select), Start outside character
//    select (the pause menu's quit, 0x36f138 returning 6, ends the match flow to scene 3).
//  - The view: the room's creator is P1 (port 0, the left side in the game), the other P2;
//    each player's left/right choice only turns his own view (the opposite camera, view_flip.h)
//    when it differs from his side in the game.
//  - O3e, the CPU player (rt-boot --online-cpu): a side whose fights the game's own CPU AI plays,
//    in both simulations (CpuControl below), and whose character picks a bot makes on that side's
//    pad (CpuPicker), sent like a human's.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <random>
#include <vector>

namespace rt::boot::online {

// Guest words the autopilot and the masks read.
constexpr uint32_t kSceneWord = 0x005f2420u;  // scene id (low 16), substate (high 16)
constexpr uint32_t kMenuCursor = 0x005f2d0eu; // byte: the main menu's cursor (visible list index)
constexpr uint32_t kMenuScroll = 0x005f2dd8u; // u16: the menu's scroll animation (input ignored while != 0)
constexpr uint32_t kSessionMode = 0x00444298u;// byte: the session's mode id (1 = VS BATTLE)
constexpr int kVsMenuIndex = 1;
// Character select (scene 5): each side's state in the select's context 0x449788 (0x3ce4c8: +0x20
// + side * 0x1c; 1 picking characters, 3 the handicap, 4 team battle's team size (mode 2 only; VS
// takes its round count from the options), 6 the stage step and done) and the number of characters
// it has picked (u16 per side).
constexpr uint32_t kSelectState = 0x004497a8u, kSelectStride = 0x1cu;
constexpr uint32_t kSelectPicks = 0x005f2aa8u;

// Raw pad bits (rt::pad::Button).
constexpr uint16_t kSelect = 0x0001, kStart = 0x0008, kUp = 0x0010, kRight = 0x0020, kDown = 0x0040, kTriangle = 0x1000,
                   kCircle = 0x2000, kCross = 0x4000, kSquare = 0x8000;

struct GuestView {
	uint16_t scene = 0, sub = 0;
	uint8_t cursor = 0;
	uint16_t scroll = 0;
	uint8_t mode = 0;
	uint32_t sel_state[2] = {0, 0};  // character select: kSelectState per side
	uint16_t sel_picks[2] = {0, 0};  // kSelectPicks per side
};

class Autopilot {
public:
	static constexpr uint64_t kGiveUp = 7200;  // two minutes of VBLANKs

	// `delay`: the session's input delay; a press made at VBLANK v reaches the game at v + delay,
	// so every wait after a press covers it (a press must never land in the scene after the one it
	// was meant for: a Start for the title landing on the menu's first frame confirms its item).
	explicit Autopilot(int delay = 2) : settle_(delay + 6) {}

	bool done() const { return done_; }
	bool gave_up() const { return gave_up_; }
	// O3g: the match starts at VS select (the snapshot file): nothing to do.
	void finish() { done_ = true; }
	// The buttons for VBLANK vb (P1's pad). Call every VBLANK until done().
	uint16_t step(uint64_t vb, const GuestView& g) {
		if (done_) return 0;
		if (g.scene != scene_) {
			scene_ = g.scene;
			since_ = vb;
		}
		if ((g.scene == 4 || g.scene == 5) && g.mode == 1) {
			done_ = true;
			return 0;
		}
		if (vb >= kGiveUp) {
			done_ = gave_up_ = true;
			return 0;
		}
		if (hold_ > 0) {
			--hold_;
			return held_;
		}
		if (wait_ > 0) {
			--wait_;
			return 0;
		}
		const uint64_t age = vb - since_;
		switch (g.scene) {
		case 3:  // the main menu: the cursor to VS BATTLE, then Cross
			if (g.sub != 1 || g.scroll != 0 || age < uint64_t(settle_)) return 0;
			if (g.cursor == kVsMenuIndex) return press(kCross, 2, settle_ + 40);
			return press(g.cursor > kVsMenuIndex ? kUp : kDown, 1, settle_ + 6);
		case 2:     // the title
			return age >= 30 ? press(kStart, 2, settle_ + 20) : 0;
		case 0xb:   // the attract demo
			return age >= 10 ? press(kStart, 2, settle_ + 20) : 0;
		case 4:     // a CPU demo's match (mode 9) or another mode: back out
		case 6:
		case 7:
			return g.mode == 1 || age < 10 ? 0 : press(kStart, 2, settle_ + 30);
		case 9:     // options, theater, gallery: entered by mistake; back to the menu
		case 0xc:
		case 0xd:
		case 0x10:
			if (age < 30) return 0;
			flip_ = !flip_;
			return press(flip_ ? kTriangle : kCircle, 2, settle_ + 30);
		default:    // the boot and the transitions: no input (it would land in the next scene)
			return 0;
		}
	}

private:
	uint16_t press(uint16_t b, int hold, int wait) {
		held_ = b;
		hold_ = hold - 1;
		wait_ = wait;
		return b;
	}
	int settle_;
	bool done_ = false, gave_up_ = false, flip_ = false;
	uint16_t held_ = 0, scene_ = 0xffff;
	uint64_t since_ = 0;
	int hold_ = 0, wait_ = 0;
};

// The checks' player (rt-boot --online-bot): this side's pad from the scene, so that two
// instances play whole matches with no one at the keyboard. At each character select (scene 5)
// it moves the cursor right (the match's number plus the port) times and confirms, twice (a tag
// pair; a different pair each match: the rematches' re-picks), then confirms the handicap and the
// round count as they stand (Cross every 45 VBLANKs until the select ends); in the fight (the match
// flow's substates 7 and 8) P1 low-kicks (d+4 every 16 VBLANKs), P2 stands (with `steps`, O3f: P2 taps up
// and, 32 VBLANKs later, down every 64 VBLANKs: sidesteps). With leave_after = N it asks to leave (the
// side `leaver`, port 0 or 1) at the select after N matches.
class TestBot {
public:
	int leave_after = 0;  // 0: never
	int leaver = 1;
	bool steps = false;  // O3f: P2 sidesteps in the fight
	int selects() const { return selects_; }
	uint16_t step(uint64_t vb, const GuestView& g, int port, bool* leave) {
		if (g.scene != last_scene_) {
			if (g.scene == 5) {
				++selects_;
				entered_ = vb;
			}
			last_scene_ = g.scene;
		}
		if (g.scene == 5) {
			const uint64_t t = vb - entered_;
			if (leave_after > 0 && selects_ > leave_after) {
				if (port == leaver && t >= 240 && leave) *leave = true;
				return 0;
			}
			// Right presses at t = 120 + 10 k (k < n), Cross after them; the second pick 60 later.
			const int n1 = selects_ + port, n2 = 1;
			const uint64_t c1 = 120 + 10 * uint64_t(n1), s2 = c1 + 60, c2 = s2 + 10 * uint64_t(n2);
			if (t >= 120 && t < c1) return (t - 120) % 10 < 2 ? kRight : 0;
			if (t >= c1 && t < c1 + 3) return kCross;
			if (t >= s2 && t < c2) return (t - s2) % 10 < 2 ? kRight : 0;
			if (t >= c2 && t < c2 + 3) return kCross;
			// Then the select's other steps (each side's handicap, the round count: 0x3ce4c8's
			// cases 3 and 4) take a confirm each, as they stand.
			if (t >= c2 + 60 && (t - c2 - 60) % 45 < 3) return kCross;
			return 0;
		}
		// A low kick (d+4: Down and Circle): a standing opponent blocks the jab, not this.
		if (g.scene == 4 && (g.sub == 7 || g.sub == 8) && port == 0) return vb % 16 < 2 ? uint16_t(kDown | kCircle) : 0;
		if (steps && g.scene == 4 && (g.sub == 7 || g.sub == 8) && port == 1)
			return vb % 64 < 2 ? kUp : vb % 64 >= 32 && vb % 64 < 34 ? kDown : 0;
		return 0;
	}

private:
	uint16_t last_scene_ = 0xffff;
	int selects_ = 0;
	uint64_t entered_ = 0;
};

// The game's CPU fighter for a side, in a VS match (0x36d850 reads the fighter's control
// mode +0x420: 1 the side's pad, 2 the AI 0x3829c8, which writes the fighter's input +0x432 itself
// from the fight's state and the game's random numbers). The match flow's substate 4 (0x35ab88)
// starts the fight with 0x36e220(cpu side 0, cpu side 1) from the u16 flags 0x5f24a8 / 0x5f24aa,
// which set each fighter's mode (0x36d5c8: +0x424 = 2, restored into +0x420 every round by
// 0x36d600). VS never sets them (character select's end, 0x3cf638, clears them; arcade sets the
// CPU side's). So both peers write the flag of the CPU ports at the VBLANK hooks of the match flow's
// substates 1-4 (between the select's end and the fight's start; the select's end sets substate 1
// and every later frame passes a hook before substate 4 runs), from the session's CPU mask and the
// scene word: the same write at the same VBLANK on both, and nothing else changes.
//
// The AI's difficulty (0x381f20, every round's start, 0x382388): its parameters are row L, column
// S of the table 0x43a318 (5 x 8 entries of 0x80 bytes; 0x382230), L = the session byte 0x4442a5
// (VS: 1; arcade: the options' difficulty 0x5f2458) and S = 0x4442bc (VS: 0; arcade: the stage);
// an L above 4 or S above 7 gives (1, 6). level >= 0 writes both at the same hooks.
struct CpuControl {
	static constexpr uint32_t kCpuFlags = 0x005f24a8u;  // u16 per side
	static constexpr uint32_t kAiLevel = 0x004442a5u;   // u8
	static constexpr uint32_t kAiColumn = 0x004442bcu;  // u32
	// Whether this VBLANK's hook writes (VS, the match flow before the fight).
	static bool due(const GuestView& g) { return g.mode == 1 && g.scene == 4 && g.sub >= 1 && g.sub <= 4; }
	// mask: bit per pad port (VS: port p drives side p, 0x3c0fb0 with the autopilot's confirm on
	// port 0). write(addr, size, value) writes guest memory.
	template <class Write>
	static void apply(const GuestView& g, uint8_t mask, int level, Write&& write) {
		if (!mask || !due(g)) return;
		for (uint32_t side = 0; side < 2; ++side)
			if (mask & (1u << side)) write(kCpuFlags + 2 * side, 2u, 1u);
		if (level >= 0) {
			write(kAiLevel, 1u, uint32_t(level >> 8) & 0xffu);
			write(kAiColumn, 4u, uint32_t(level) & 0xffu);
		}
	}
	// "L" or "L:S" (L 0-4, S 0-7) -> (L << 8) | S; -1 on a bad value.
	static int parse_level(const char* s) {
		char* e = nullptr;
		const long l = std::strtol(s, &e, 10);
		long c = 0;
		if (e == s || l < 0 || l > 4) return -1;
		if (*e == ':') {
			const char* s2 = e + 1;
			c = std::strtol(s2, &e, 10);
			if (e == s2 || c < 0 || c > 7) return -1;
		}
		if (*e) return -1;
		return int((l << 8) | c);
	}
};

// O3e: the CPU player's character picks (this side's pad, sent like a human's). At each character
// select it picks two characters at random (the cursor moved a random number of steps right and
// down from where it stands, then Cross; again when a pick did not take, e.g. the same character
// twice), then confirms the handicap and the round count as they stand. Elsewhere it presses
// nothing: the fight is the AI's (CpuControl). The randomness is this process's own (the presses
// travel as inputs, so the peer needs none of it).
class CpuPicker {
public:
	explicit CpuPicker(uint32_t seed = 0) : rng_(seed ? seed : std::random_device{}()) {}
	int selects() const { return selects_; }
	uint16_t step(uint64_t vb, const GuestView& g, int port) {
		if (g.scene != last_scene_) {
			if (g.scene == 5) {
				++selects_;
				entered_ = vb;
				plan_.clear();
				next_ = vb + 100;
				picks_at_plan_ = -1;
			}
			last_scene_ = g.scene;
		}
		if (g.scene != 5 || port < 0 || port > 1) return 0;
		if (hold_ > 0) {
			--hold_;
			return held_;
		}
		if (vb < next_) return 0;
		const uint32_t st = g.sel_state[port];
		const int picks = g.sel_picks[port];
		if (st == 1) {
			if (plan_.empty()) {
				if (picks == picks_at_plan_) {
					// The last Cross did not take (or not yet): one more step, then Cross.
					plan_.push_back(kRight);
				} else {
					const uint32_t r = uint32_t(rng_() & 0xffffffffu);
					const int right = int(r % 8), down = int((r >> 8) % 4);
					for (int i = 0; i < right; ++i) plan_.push_back(kRight);
					for (int i = 0; i < down; ++i) plan_.push_back(kDown);
				}
				plan_.push_back(kCross);
				picks_at_plan_ = picks;
			}
			const uint16_t b = plan_.front();
			plan_.erase(plan_.begin());
			return press(vb, b, b == kCross ? 50 : 10);
		}
		if (st == 3 || st == 4) return press(vb, kCross, 45);
		return 0;
	}

private:
	uint16_t press(uint64_t vb, uint16_t b, int wait) {
		held_ = b;
		hold_ = 1;  // two VBLANKs down
		next_ = vb + uint64_t(wait);
		return b;
	}
	std::mt19937 rng_;
	uint16_t last_scene_ = 0xffff, held_ = 0;
	int selects_ = 0, hold_ = 0, picks_at_plan_ = -1;
	uint64_t entered_ = 0, next_ = 0;
	std::vector<uint16_t> plan_;
};

// The online VS rules, applied by both simulations at the same VBLANK hooks (after the
// hash and the exchange, from guest words equal on both, like CpuControl): no handicap and no stage
// step at character select, so the health is always the default 100 % and the stage the game's own
// random pick, a new one every match. [V the decompiled code]
//  - Each side's select handler 0x3ce4c8: once a side has its characters, VS (mode 1) goes to state
//    3, the handicap (u16 0x4442da + side * 6, 1-150, default 100 from the VS set-up 0x3bdac0; the
//    fight's life = h * 140 / 100, 0x3c5368); its confirm sets 0x5f36c0 |= 1 << side, state 6 and
//    the stage name's flag (0x3c37f8: u16 0x5f2e60 = 1). In state 6 either side's left/right moves
//    the stage index u16 0x5f2e5e (21 rows of 0x449210; 0x14 = RANDOM) and a confirm sets
//    0x5f36c0 |= 4 (0x3cfed8); after that bit 0x3c3820 returns at once. The select ends at
//    0x5f36c0 == 7.
//  - The stage: the match flow's substate 1 (0x35ab88) sets 0x5f24b6 = stage_pick(0) (0x3594a8 via
//    0x3597e8; a shuffle bag of the 19 VS stages drawn with the game's rand_n 0x381ed8: never the
//    same stage twice in a row), then 0x3c38c8 overrides it only when 0x5f2e5e != 0x14.
//  - So at every hook in scene 5 with mode 1: a side in state 3 goes to 6 with its bit and bit 4 set
//    (the handicap's input never runs; the stage cursor is frozen), the index stays RANDOM, the name's
//    flag 0, the handicap 100 and its box's slide offset (u16 0x4442dc + side * 6) 0x180, off-screen.
struct VsRules {
	static constexpr uint32_t kSelectDone = 0x005f36c0u;  // u32: bit per side, bit 2 the stage step
	static constexpr uint32_t kStageIndex = 0x005f2e5eu;  // u16: the stage step's row (0x14 RANDOM)
	static constexpr uint32_t kStageShown = 0x005f2e60u;  // u16: the stage name is drawn while != 0
	static constexpr uint32_t kHandicap = 0x004442dau;    // u16 per side (stride 6): life %
	static constexpr uint32_t kHandicapBox = 0x004442dcu; // u16 per side (stride 6): the box's offset
	static constexpr uint32_t kStageId = 0x005f24b6u;     // u16: the fight's stage
	static constexpr uint32_t kRandomRow = 0x14, kFullHealth = 100, kBoxHidden = 0x180;
	static bool due(const GuestView& g) { return g.mode == 1 && g.scene == 5; }
	// read(addr) -> u32 at a word address; write(addr, size, value).
	template <class Read, class Write>
	static void apply(const GuestView& g, Read&& read, Write&& write) {
		if (!due(g)) return;
		uint32_t bits = 0;
		for (uint32_t side = 0; side < 2; ++side) {
			if (read(kSelectState + side * kSelectStride) == 3u) {
				write(kSelectState + side * kSelectStride, 4u, 6u);
				bits |= (1u << side) | 4u;
			}
			write(kHandicap + side * 6u, 2u, kFullHealth);
			write(kHandicapBox + side * 6u, 2u, kBoxHidden);
		}
		if (bits) write(kSelectDone, 4u, read(kSelectDone) | bits);
		write(kStageIndex, 2u, kRandomRow);
		write(kStageShown, 2u, 0u);
	}
};

// The room's match length (rounds to win), applied by both simulations at the same VBLANK hooks as
// VsRules and CpuControl, from the session's value (net_session.h rounds(): the host's, 0 = the game's
// own) and guest words equal on both. [V the decompiled code]
//  - The options' "rounds" item is u16 0x5f245a = rounds to win - 1 (0x3b5258 copies it from the save's
//    option byte 0x442726 at the boot).
//  - The match flow's substate 1 (0x35ab88) copies it into the session byte 0x4442b6 (session 0x444298
//    +0x1e; 0x3597e8 and 0x3594a8, mode 7 aside), and the fight's set-up 0x36e220 (substate 4) sets
//    the rounds to win u16 0x5f2470 = 0x4442b6 + 1 (at most 5), the most rounds u16 0x5f2472 = 2 x - 1,
//    and the HUD's round marks (0x3c5f68) count from 0x5f2470.
//  - So in VS (mode 1) at character select (scene 5) the hook writes the option's word (the select ends
//    many frames later: the match flow's copy takes it), and in the match flow's substates 1-4 also the
//    session byte (should a frame run substate 1 after the select's last hook, the next hook still comes
//    before substate 4). Nothing else changes: the HUD and the match's end follow from the game's code.
struct RoundRule {
	static constexpr uint32_t kOption = 0x005f245au;   // u16: the options' rounds to win - 1
	static constexpr uint32_t kSession = 0x004442b6u;  // u8: the session's copy (+0x1e)
	static constexpr uint32_t kWins = 0x005f2470u;     // u16: the fight's rounds to win (0x36e220)
	static constexpr int kMin = 1, kMax = 5;
	static bool due(const GuestView& g) {
		return g.mode == 1 && (g.scene == 5 || (g.scene == 4 && g.sub >= 1 && g.sub <= 4));
	}
	// wins: rounds to win (1-5); anything else writes nothing (the game's own setting).
	template <class Write>
	static void apply(const GuestView& g, int wins, Write&& write) {
		if (wins < kMin || wins > kMax || !due(g)) return;
		write(kOption, 2u, uint32_t(wins - 1));
		if (g.scene == 4) write(kSession, 1u, uint32_t(wins - 1));
	}
};

// This side's buttons as sent online (after the autopilot): the ways back to the menu removed.
inline uint16_t mask(uint16_t b, const GuestView& g) {
	b = uint16_t(b & ~kSelect);
	if (g.scene != 5) b = uint16_t(b & ~kStart);
	return b;
}

// Whether this player's view turns (the opposite camera): his wish (true: the left) against
// his side in the game (port 0 is the left).
inline bool view_turned(bool wants_left, int local_port) { return wants_left != (local_port == 0); }

}  // namespace rt::boot::online
