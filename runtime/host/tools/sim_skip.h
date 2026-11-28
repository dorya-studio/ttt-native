// SPDX-License-Identifier: GPL-3.0-or-later
//
// Re-simulation without drawing, measured (online versus; measurement only, off by
// default). A rollback re-runs late frames
// without drawing them; this answers what that costs and what it changes:
//
//   --sim-skip LIST@VB   from VBLANK VB on, at each VBLANK checkpoint (the main loop's vsync wait,
//                        before its render phase):
//       draw   the four per-frame draw flags 0x5f3300-0x5f330c are cleared, so the render phase
//              draws no stage, fighters or overlays (no packets, no VU1, no GS submission); the
//              game's logic phase writes them again (scene_set_draw_flags 0x357cd0) before the next
//       audio  the SPU2 limb is not rendered (rt-boot's audio_vblank; the HLE still ticks)
//       fight  draw, only in a round (scene 4 substate 8), where a rollback session re-runs frames
//       resim  draw, only in --rollback-bench's re-run VBLANKs (the first passes are drawn)
//   --render-model CYCLES[:END]  (a simulation
//                        profile key): the render phase's guest time and the frame's are a fixed
//                        model in every frame, drawn or skipped, so that a skipped frame (a
//                        rollback's re-run) leaves the clock, the RNG and every register but HI/LO
//                        as the drawn frame does: see SimSkip::model
//                        Also:
//                        with the model, the render phase has its own rand(): see SimSkip::rng_open
//   --render-cycles FILE     writes "VBLANK CYCLES": the guest cycles from the VBLANK checkpoint to
//                        the end of 0x3a9670, the render phase's last call (override slot 0x3a9670)
//   --sim-skip-charge FILE    with draw: at the end of 0x3a9670 charges the cycles a --render-cycles
//                        file of the drawn run holds for that VBLANK, so the frame's guest time is
//                        the drawn run's (the vsync wait steps the RNG 0x35cc98 once per pass, so
//                        guest time is game state: map.md, 0x39b498)
//   --state-pages FILE@N      every N VBLANKs a binary record: u64 VBLANK, u64 cycles, u32 pages,
//                        then one u64 hash per 4 KiB page of EE RAM (which state a skip changed)
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

#include "rt_host/host.h"
#include "rt_mem.h"
#include "state_hash.h"

namespace rt::boot {

class SimSkip {
public:
	static constexpr uint32_t kRenderLast = 0x003a9670;  // the render phase's last call in main 0x357e08
	static constexpr uint32_t kDrawFlags = 0x005f3300;   // 0x5f3300, 04, 08, 0c

	bool draw = false, audio = false;
	bool resim_only = false;  // item "resim": draw is skipped only in --rollback-bench's re-runs
	bool in_resim = false;    // set by rt-boot at each VBLANK checkpoint
	bool fight_only = false;  // item "fight": only in a round (scene 4, substate 8: 0x5f2420)
	static constexpr uint32_t kSceneWord = 0x005f2420u;
	uint64_t from = 0;
	// OPT1 (--render-model CYCLES[:END]): the render phase's guest time is CYCLES in every frame, drawn
	// or not: at the end of 0x3a9670 the clock is charged up to the VBLANK checkpoint's + CYCLES. END:
	// the frame's end too: main's read of RCNT0 after sceGsSyncPath (into 0x5f2408) sees the VBLANK
	// checkpoint's clock + END, so a drawn frame's DMA tail in the logic phase (the MFIFO end handlers,
	// the path sync) leaves the vsync wait's start, and with it the RNG 0x5f3334, as a skipped one's.
	uint64_t model = 0, model_end = 0;
	// OPT1b: the render phase's own rand() (with the model; profile key render_rng). libc rand()
	// (0x417c50) steps one 64-bit LCG state at *(_impure_ptr 0x4f22e0) + 0xa8 that the logic (the
	// CPU's AI, the effects, the face timers) draws from: a rand() call in the render phase would make
	// a skipped frame leave the game's sequence behind. So from main's RCNT0 reset at the end of the
	// vsync wait (0x39b498: the render phase's start) to the end of 0x3a9670 (its last call) the state
	// holds a render-only value, derived from the game's state and the frame counter 0x5f2418 (logic
	// state: the same drawn or skipped), and the game's value is put back at the end. A safeguard:
	// no replay of the note has a rand() call in that window (the summary's "render-rng ... used").
	bool render_rng = false;
	static constexpr uint32_t kImpurePtr = 0x004f22e0u, kRandOff = 0xa8u, kFrameCounter = 0x005f2418u;
	static constexpr uint32_t kRand = 0x00417c50u;
	static constexpr uint32_t kRcnt0 = 0x10000000u;
	static constexpr uint32_t kBusyWaitEnd = 0x724;  // main's wait for RCNT0 after the render phase

	// "draw,audio@1600"
	bool parse(std::string v, std::string* why) {
		const size_t at = v.rfind('@');
		if (at != std::string::npos) {
			from = std::strtoull(v.c_str() + at + 1, nullptr, 0);
			v.resize(at);
		}
		size_t p = 0;
		while (p <= v.size()) {
			size_t e = v.find(',', p);
			if (e == std::string::npos) e = v.size();
			const std::string item = v.substr(p, e - p);
			p = e + 1;
			if (item == "draw") draw = true;
			else if (item == "audio") audio = true;
			else if (item == "resim") draw = resim_only = true;
			else if (item == "fight") draw = fight_only = true;
			else if (!item.empty()) {
				*why = "unknown item " + item + " (want draw, audio, resim, fight)";
				return false;
			}
		}
		return true;
	}
	bool skip_draw(uint64_t vb) const {
		return draw && vb >= from && (!resim_only || in_resim) && (!fight_only || in_fight_);
	}
	bool skip_audio(uint64_t vb) const { return audio && vb >= from; }

	// The 0x3a9670 override for --render-cycles / --sim-skip-charge.
	bool install(rt::host::Host& h, const std::string& record, const std::string& charge, std::string* why) {
		if (record.empty() && charge.empty() && !model) return true;
		if (!record.empty()) {
			rec_ = std::fopen(record.c_str(), "w");
			if (!rec_) {
				*why = "cannot write " + record;
				return false;
			}
		}
		if (!charge.empty()) {
			std::FILE* f = std::fopen(charge.c_str(), "r");
			if (!f) {
				*why = "cannot read " + charge;
				return false;
			}
			unsigned long long vb = 0, cyc = 0;
			while (std::fscanf(f, "%llu %llu", &vb, &cyc) == 2) want_[vb] = cyc;
			std::fclose(f);
		}
		h_ = &h;
		if (!h.set_override(kRenderLast, [this](RcEe* c, uint32_t depth) { return render_last(c, depth); })) {
			*why = "the module has no override slot for 0x3a9670";
			return false;
		}
		if (model_end) h.before_timer_read = [this](RcEe* c, uint32_t a) { timer_read(c, a); };
		if (render_rng)
			h.before_timer_write = [this](RcEe*, uint32_t a, uint64_t) {
				if (a == kRcnt0 && !rng_open_) rng_open();
			};
		// Measurement (needs a module with an override slot on rand 0x417c50, which the game's
		// modules do not have): RT_DBG_RAND_TRACE=FILE writes "VBLANK RA THREAD WINDOW SKIP" per call.
		if (const char* t = std::getenv("RT_DBG_RAND_TRACE")) {
			trace_ = std::fopen(t, "w");
			if (!trace_ || !h.set_override(kRand, [this](RcEe* c, uint32_t depth) {
				    std::fprintf(trace_, "%llu %08x %d %d %d", (unsigned long long)vb_, uint32_t(c->pc),
				                 h_->kernel().current_thread(), rng_open_ ? 1 : 0, skip_draw(vb_) ? 1 : 0);
				    // the callers above: words on the stack that look like return addresses into .text
				    const uint32_t sp = uint32_t(c->gpr[29].lo);
				    int n = 0;
				    for (uint32_t a = sp; a < sp + 0x200 && n < 4; a += 4) {
					    const uint32_t w = h_->read32(a);
					    if (w >= 0x00340008u && w < 0x0041e0d4u && (w & 3) == 0 &&
					        (h_->read32(w - 8) >> 26) == 3) {  // after a JAL
						    std::fprintf(trace_, " %08x", w);
						    ++n;
					    }
				    }
				    std::fputc('\n', trace_);
				    h_->call_translated(c, kRand, depth);
				    return 0;
			    })) {
				*why = "RT_DBG_RAND_TRACE: cannot write the file or the module has no override slot for 0x417c50";
				return false;
			}
		}
		return true;
	}

	// At the VBLANK checkpoint (guest thread), before anything else of the VBLANK.
	void on_vblank(rt::host::Host& h, uint64_t vb) {
		vb_ = vb;
		c0_ = h.time().now();
		c0u_ = h.time().now_units();
		in_fight_ = h.read32(kSceneWord) == 0x00080004u;
		seen_ = false;
		if (skip_draw(vb)) clear_flags(h);
	}
	// The render phase that follows draws nothing (also right after a rollback's load). With the
	// model (OPT1b) the effects pass (flag 0x5f330c: render_stage_pass0/1 0x346cd8/0x346e70 and
	// render_effect_list 0x3ab5c8) is kept: it is not side-effect free. fx_billboard_draw 0x345cc8
	// counts an off-screen effect's frames (+0xb4) and frees it after +0xb6 of them (0x346a50), the
	// passes clear the effects' bucketed flag 0x40 and the buckets (0x346840), and 0x3ab5c8 empties
	// the logic's effect list (count 0x5f2a40): the effects' update in the logic phase (0x346aa0)
	// reads all of it, and its callbacks draw from rand() (124104: one call more at VBLANK 13,076).
	//
	// The skipped stage pass also leaves the queue of sorted (transparent) stage meshes alone:
	// tasks of the logic phase append to it (`stage_mesh_queue` 0x3d5898: records of 0x160 at
	// 0x1faa410, the record count 0x5f370c, four lists of {key, record} at 0x1fb2910 + list * 0x300
	// with their counts at 0x1fb2900), and only the stage pass's `stage_mesh_queue_draw` 0x3d52d0
	// draws and empties it. Left alone, a skipped frame's entries stay queued and the next drawn
	// frame draws them too, at their old places, once more per frame skipped since: after a rollback
	// the carousel's lights (stage 3, additive) and other sorted stage meshes are drawn several
	// times over (the owner's "flashes" on the carousel stage, 2026-11-28). So a skipped render phase empties the queue as 0x3d52d0 would (the
	// counts only: the records are overwritten by the next appends). Render state only: 0x5f370c is a
	// hole of the logic hash and 0x1fb2900 lies outside its ranges (logic_hash.h); the appends read
	// the counts only to cap the queue at 0x60 records. RT_DBG_SKIP_KEEPQ=1: the old behaviour.
	void clear_flags(rt::host::Host& h) const {
		static const bool all = std::getenv("RT_DBG_SKIP_FX") != nullptr;  // measurement: OPT1's skip
		static const bool keepq = std::getenv("RT_DBG_SKIP_KEEPQ") != nullptr;
		const uint32_t end = kDrawFlags + (model && !all ? 12 : 16);
		for (uint32_t a = kDrawFlags; a < end; a += 4) rt_mem_write(h.mem(), a, 4, 0);
		if (!keepq) {
			rt_mem_write(h.mem(), kMeshQueueCount, 4, 0);
			for (uint32_t a = kMeshQueueLists; a < kMeshQueueLists + 16; a += 4) rt_mem_write(h.mem(), a, 4, 0);
		}
	}
	static constexpr uint32_t kMeshQueueCount = 0x005f370c;  // stage_mesh_queue's record count
	static constexpr uint32_t kMeshQueueLists = 0x01fb2900;  // its four lists' counts

	// Where the VBLANK's charge stands (the in-process snapshot carries it: a rollback that loads a
	// snapshot taken between a VBLANK checkpoint and that VBLANK's render phase charges that VBLANK).
	struct Mark {
		uint64_t vb = 0, c0 = 0, c0u = 0;
		bool seen = false;
		uint8_t end = 0;
		bool rng_open = false;
		uint64_t rng_game = 0, rng_r0 = 0;
	};
	Mark mark() const { return {vb_, c0_, c0u_, seen_, end_, rng_open_, rng_g_, rng_r0_}; }
	void set_mark(const Mark& m) {
		vb_ = m.vb;
		c0_ = m.c0;
		c0u_ = m.c0u;
		seen_ = m.seen;
		end_ = m.end;
		rng_open_ = m.rng_open;
		rng_g_ = m.rng_game;
		rng_r0_ = m.rng_r0;
	}
	// rand()'s state as the game's logic sees it: the kept value inside the render phase's window.
	uint64_t game_rand(rt::host::Host& h) const { return rng_open_ ? rng_g_ : rt_mem_read(h.mem(), rand_addr(h), 8); }
	uint64_t rng_windows() const { return rng_windows_; }
	uint64_t rng_used() const { return rng_used_; }

	uint64_t charged() const { return charged_; }
	uint64_t model_over() const { return over_; }
	uint64_t model_end_over() const { return end_over_; }
	uint64_t model_end_max() const { return end_max_; }
	uint64_t model_over_max() const { return over_max_; }
	uint64_t short_frames() const { return short_; }
	~SimSkip() {
		if (rec_) std::fclose(rec_);
		if (trace_) std::fclose(trace_);
	}

private:
	int render_last(RcEe* c, uint32_t depth) {
		h_->call_translated(c, kRenderLast, depth);
		if (rng_open_) rng_close();
		if (seen_) return 0;  // the first call of the VBLANK only
		seen_ = true;
		const uint64_t used = h_->clock_cycles() - c0_;
		if (rec_) std::fprintf(rec_, "%llu %llu\n", (unsigned long long)vb_, (unsigned long long)used);
		if (model) {
			if (!charge_to(c, model)) {
				++over_;
				over_max_ = std::max(over_max_, used);
			}
			end_ = model_end ? 1 : 0;
		} else if (skip_draw(vb_)) {
			const auto it = want_.find(vb_);
			if (it != want_.end() && it->second > used) {
				c->budget -= int64_t((it->second - used) * 8);  // budget units are 1/8 cycle
				charged_ += it->second - used;
			} else if (it != want_.end()) {
				++short_;
			}
		}
		return 0;
	}
	// Before a guest timer read (Host::before_timer_read). After the render phase, main reads RCNT0
	// until it is at least 0x724 (end_ 1), then once more at the frame's end (end_ 2): that read is
	// charged up to c0 + model_end. RCNT0 is not read elsewhere after game_init (the decompiled code: main,
	// vsync_wait's reset, game_init's seeds).
	void timer_read(RcEe* c, uint32_t a) {
		if (a != kRcnt0 || !end_) return;
		const uint64_t now = h_->clock_cycles();
		if (end_ == 1) {
			if (h_->time().read32(kRcnt0) >= kBusyWaitEnd) end_ = 2;
			return;
		}
		end_ = 0;
		if (!charge_to(c, model_end)) ++end_over_;
		end_max_ = std::max(end_max_, now - c0_);
	}
	// Charges the guest up to `cycles` after the VBLANK checkpoint, exactly: in budget units (1/8
	// cycle), so that the clock's remainder below a cycle is the same whatever ran before (a drawn
	// and a skipped frame end on different remainders). False when the frame is already past it.
	bool charge_to(RcEe* c, uint64_t cycles) {
		h_->clock_cycles();  // synced
		const uint64_t now = h_->time().now_units(), want = c0u_ + cycles * 8;
		if (now >= want) return false;
		c->budget -= int64_t(want - now);
		return true;
	}
	static uint32_t rand_addr(rt::host::Host& h) {
		return (h.read32(kImpurePtr) & 0x1FFFFFFFu) + kRandOff;
	}
	void rng_open() {
		const uint32_t a = rand_addr(*h_);
		rng_g_ = rt_mem_read(h_->mem(), a, 8);
		// splitmix64 of the game's state and the frame counter
		uint64_t z = rng_g_ ^ (uint64_t(h_->read32(kFrameCounter)) << 32) ^ 0x9e3779b97f4a7c15ull;
		z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
		z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
		rng_r0_ = z ^ (z >> 31);
		rt_mem_write(h_->mem(), a, 8, rng_r0_);
		rng_open_ = true;
		++rng_windows_;
	}
	void rng_close() {
		const uint32_t a = rand_addr(*h_);
		if (rt_mem_read(h_->mem(), a, 8) != rng_r0_) ++rng_used_;
		rt_mem_write(h_->mem(), a, 8, rng_g_);
		rng_open_ = false;
	}
	bool rng_open_ = false;
	uint64_t rng_g_ = 0, rng_r0_ = 0, rng_windows_ = 0, rng_used_ = 0;
	std::FILE* trace_ = nullptr;
	rt::host::Host* h_ = nullptr;
	std::FILE* rec_ = nullptr;
	std::map<uint64_t, uint64_t> want_;
	uint64_t vb_ = 0, c0_ = 0, c0u_ = 0, charged_ = 0, short_ = 0, over_ = 0, over_max_ = 0, end_over_ = 0, end_max_ = 0;
	bool seen_ = false, in_fight_ = false;
	uint8_t end_ = 0;
};

// --state-pages FILE@N (see above).
class PageDump {
public:
	bool open(const std::string& spec) {
		std::string path = spec;
		const size_t at = spec.rfind('@');
		if (at != std::string::npos) {
			every_ = std::max<uint64_t>(1, std::strtoull(spec.c_str() + at + 1, nullptr, 0));
			path.resize(at);
		}
		f_ = std::fopen(path.c_str(), "wb");
		return f_ != nullptr;
	}
	bool on() const { return f_ != nullptr; }
	void dump(uint64_t vb, uint64_t cycles, const uint8_t* ram, uint32_t size) {
		if (!f_ || vb % every_ != 0) return;
		const uint32_t pages = size / 4096;
		std::fwrite(&vb, 8, 1, f_);
		std::fwrite(&cycles, 8, 1, f_);
		std::fwrite(&pages, 4, 1, f_);
		for (uint32_t i = 0; i < pages; ++i) {
			const uint64_t h = StateHash::mix_block(ram + size_t(i) * 4096, 4096, 0);
			std::fwrite(&h, 8, 1, f_);
		}
	}
	~PageDump() {
		if (f_) std::fclose(f_);
	}

private:
	std::FILE* f_ = nullptr;
	uint64_t every_ = 1;
};

}  // namespace rt::boot
