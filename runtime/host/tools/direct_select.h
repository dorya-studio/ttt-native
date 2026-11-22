// SPDX-License-Identifier: GPL-3.0-or-later
//
// The direct way to VS character select (rt-boot --lobby):
// the first match of a lobby run starts at VS character select without the VS-select snapshot file (vs_snap.h) and
// without the autopilot's presses through the title and the main menu (O3b). Each peer runs the boot alone, as
// fast as it can and with no input on either pad, and two writes at VBLANK hooks take the game from the boot's
// end to the main menu and from there to game_start (the game's own code makes every other step):
//
//  1. The boot (scene 0, 0x3bd550) sets its pending scene u8 0x5f2d09 = 2 (the title) in substate 1 and enters
//     it in substate 6 (scene = pending, no transition). At a hook in substates 2-5 the pending scene becomes 3,
//     the main menu (0x3c12b8), which initialises itself in its substate 0 (the title, its attract demo and the
//     title's movies never run).
//  2. In the main menu's substate 1 (input) the hook writes what the menu's own confirm of VS BATTLE with Cross
//     on pad port 0 writes there (0x3c12b8 at 0x3c17f0-0x3c18fc): the confirm flag 0x5f358e toggled (0x3b4158)
//     and copied to 0x5f2da0, 0x5f2ddc = 0 (VS with two pads), the joined-pad table of 0x3c0fb0 (pads 0-3
//     cleared by 0x3b4090 / 0x3b3fc0, then pad 0 on side 0: 0x3b3ea0, 0x3b3ed8, 0x3b3dd0, the side's word
//     0x5f24b0), the mask u16 0x5f3654 = 1, the scroll 0x5f2dd8 = 0, the mode u16 0x5f3656 = 1 (VS), 0x3a9638's
//     resets, the fade u16 0x5f3650 = 0x80 and substate 3. The menu then runs its substates 3 and 4 as after a
//     real confirm: the second pad (port 1) joins side 1 (0x3b3ea0 ... 0x3b4180, mask 3), 0x3b4178(0) and
//     game_start(1, 3) (0x3be0a8: the session 0x444298 for VS, scene 4); the match flow's substate 0 enters
//     character select (scene 5) with port 0 on side 0 (P1) and port 1 on side 1 (P2), as the autopilot's way.
//     [V the decompiled code at 0x3c12b8, 0x3c0fb0, 0x3b3*, 0x3b4*, 0x3bd550; the store widths from the
//     translated module's listing]
//
// Both peers do the same writes at the same VBLANKs from guest words that are equal on both (the boot has no
// input), so the two simulations stay one, as the online rules' writes (online_play.h VsRules). The session's
// start point for it is (kFrame, kTag): every frame before kFrame is played alone on both sides with no input
// (no exchange, unpaced), the exchange starts at kFrame, and its state hashes compare the two from there (a
// difference is a desync, as anywhere). The machine's own snapshot of the select (taken when the autopilot,
// finished at once, sees VS select) is the rematches' start point as before.
#pragma once

#include <cstdint>
#include <cstdio>

namespace rt::boot::online {

class DirectSelect {
public:
	// The start point both O5h peers offer for the first match (net_session.h StartPoint): VBLANK kFrame, a
	// marker in place of the state hash (the state there is not known before the run; the session's hashes
	// check it from kFrame on). kFrame leaves a margin after the select (reached at VBLANK 200 with the R7
	// module: the main menu at 174, its confirm at 175, game_start at 176) for a longer boot of another
	// module; the run is unpaced, so the margin costs little. Should the select come later, the autopilot
	// (the room creator's presses, exchanged) goes on from wherever the game is at kFrame.
	static constexpr uint64_t kFrame = 240;
	static constexpr uint64_t kTag = 0x4f35682d44697231ull;  // "O5h-Dir1"

	// Guest words.
	static constexpr uint32_t kScene = 0x005f2420u;      // u16 scene id, u16 substate at +2
	static constexpr uint32_t kPending = 0x005f2d09u;    // u8: the scene a transition (or the boot's end) enters
	static constexpr uint32_t kMode = 0x00444298u;       // u8: the session's mode id (1 VS)
	static constexpr uint32_t kMenuMask = 0x005f3654u;   // u16: the joined-pad mask of the menu's confirm
	static constexpr uint32_t kMenuMode = 0x005f3656u;   // u16: the confirmed mode id
	static constexpr uint32_t kMenuFade = 0x005f3650u;   // u16
	static constexpr uint32_t kMenuScroll = 0x005f2dd8u; // u16
	static constexpr uint32_t kConfirmFlag = 0x005f358eu;// u16 (0x3b4158 toggles it)
	static constexpr uint32_t kConfirmCopy = 0x005f2da0u;// u16 (0x3b4148's value)
	static constexpr uint32_t kMenuDdc = 0x005f2ddcu;    // u32 (0 for VS with two pads)
	static constexpr uint32_t kPadSide = 0x008d46b8u;    // per pad port (stride 8): u16 side, u16 default side,
	                                                     // u16 joined, u16 (0x3b3fc0)
	static constexpr uint32_t kSideList = 0x008d46d8u;   // per side (stride 6): u16 first pad, u16 pad, u16 count-1
	static constexpr uint32_t kSideWord = 0x005f24b0u;   // u16 per side
	static constexpr uint32_t kMultitap = 0x005f345cu;   // u32: 4 ports when != 0 (0x399fe0)
	static constexpr uint32_t kPortSlot = 0x00506500u;   // s16 per port: the pad slot (0x399f78)
	static constexpr uint32_t kSlotState = 0x008b9480u;  // per slot (stride 0x24): u16 0x30 when connected
	static constexpr uint16_t kVs = 1;

	enum class Step { Boot, Menu, Wait, Done, Failed };
	Step step() const { return step_; }
	bool done() const { return step_ == Step::Done; }
	uint64_t select_vb() const { return select_vb_; }

	// One VBLANK hook of the run before kFrame (after the VBLANK's work: the game waits for the next frame).
	// read(addr, size) -> value, write(addr, size, value).
	template <class Read, class Write>
	void apply(uint64_t vb, Read&& read, Write&& write) {
		const uint32_t sw = uint32_t(read(kScene, 4));
		const uint16_t scene = uint16_t(sw), sub = uint16_t(sw >> 16);
		switch (step_) {
		case Step::Boot:
			// The boot's substates 2-5 (its pending scene is set; substate 6 enters it).
			if (scene == 0 && sub >= 2 && sub <= 5 && read(kPending, 1) == 2) {
				write(kPending, 1, 3);
				step_ = Step::Menu;
				std::printf("direct select vblank %llu: the boot goes to the main menu\n", (unsigned long long)vb);
				std::fflush(stdout);
			} else if (scene != 0) {
				fail(vb, scene, sub, "the boot ended before the pending scene could be set");
			}
			break;
		case Step::Menu:
			if (scene == 3 && sub == 1) {
				if (!confirm(read, write)) {
					fail(vb, scene, sub, "not two pads on ports 0 and 1");
					break;
				}
				step_ = Step::Wait;
				std::printf("direct select vblank %llu: VS BATTLE confirmed for pad ports 0 and 1\n", (unsigned long long)vb);
				std::fflush(stdout);
			} else if (scene != 3 && scene != 0) {
				fail(vb, scene, sub, "the boot did not enter the main menu");
			}
			break;
		case Step::Wait:
			if (scene == 5 && read(kMode, 1) == kVs) {
				step_ = Step::Done;
				select_vb_ = vb;
				std::printf("direct select vblank %llu: VS character select\n", (unsigned long long)vb);
				std::fflush(stdout);
			} else if (scene == 3 && sub == 4 && read(kMenuMask, 2) == 0) {
				// (never seen: a menu frame ran over the hook and cleared the mask) the confirm again
				confirm(read, write);
			} else if (scene != 3 && scene != 4 && scene != 5) {
				fail(vb, scene, sub, "the menu did not start VS");
			}
			break;
		case Step::Done:
		case Step::Failed:
			break;
		}
	}

private:
	template <class Read>
	static bool connected(Read&& read, uint32_t port) {
		const int16_t slot = int16_t(read(kPortSlot + 2 * port, 2));
		return slot >= 0 && read(kSlotState + uint32_t(slot) * 0x24u, 2) == 0x30;
	}
	// The menu's confirm of VS BATTLE with pad port 0 (the comments name the game's functions).
	template <class Read, class Write>
	static bool confirm(Read&& read, Write&& write) {
		if (read(kMultitap, 4) != 0 || !connected(read, 0) || !connected(read, 1)) return false;
		// 0x3b4158 (the confirm button), 0x3b4148
		const uint32_t flag = (read(kConfirmFlag, 2) ^ 1u) & 0xffffu;
		write(kConfirmFlag, 2, flag);
		write(kConfirmCopy, 2, flag);
		write(kMenuDdc, 4, 0);
		// 0x3c0fb0 with two pads: 0x3b4090(0), 0x3b4090(1); 0x3b3fc0(0, port, 0) for ports 0-3
		for (uint32_t s = 0; s < 2; ++s)
			for (uint32_t k = 0; k < 3; ++k) write(kSideList + 6 * s + 2 * k, 2, 0xffffu);
		for (uint32_t p = 0; p < 4; ++p) {
			write(kPadSide + 8 * p, 2, 0xffffu);
			write(kPadSide + 8 * p + 2, 2, p & 1u);
			write(kPadSide + 8 * p + 4, 2, 0);
			write(kPadSide + 8 * p + 6, 2, 0);
		}
		// port 0 pressed, side 0 (the first connected port is 0): 0x3b3ea0(0, 0, 0), 0x3b3ea0(1, 0, 0),
		// 0x3b3ed8(0, 1), 0x3b3dd0(1, 0) (side 0's count -1 -> 0, its pads [0] = port 0), the side's word
		write(kPadSide + 2, 2, 0);
		write(kPadSide, 2, 0);
		write(kPadSide + 4, 2, 1);
		write(kSideList + 4, 2, 0);
		write(kSideList, 2, 0);
		write(kSideList + 2, 2, 0);
		write(kSideWord, 2, 1);
		// 0x3c12b8's confirm: the mask, substate 3, the scroll, the mode, 0x3a9638, the fade
		write(kMenuMask, 2, 1);
		write(kScene + 2, 2, 3);
		write(kMenuScroll, 2, 0);
		write(kMenuMode, 2, kVs);
		write(0x005f3512u, 1, 0);
		write(0x008c6520u, 4, 0);
		for (uint32_t a = 0x005f34f8u; a <= 0x005f350cu; a += 4) write(a, 4, 0);
		write(0x005f3510u, 1, 0);
		write(0x005f3511u, 1, 0);
		write(kMenuFade, 2, 0x80);
		return true;
	}
	void fail(uint64_t vb, uint16_t scene, uint16_t sub, const char* why) {
		step_ = Step::Failed;
		std::printf("direct select FAILED at vblank %llu (scene 0x%x sub 0x%x): %s; the autopilot goes on at the "
		            "start point\n",
		            (unsigned long long)vb, scene, sub, why);
		std::fflush(stdout);
	}
	Step step_ = Step::Boot;
	uint64_t select_vb_ = 0;
};

}  // namespace rt::boot::online
