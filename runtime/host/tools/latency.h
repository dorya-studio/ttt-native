// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's input-to-photon latency (runtime/host/README.md "rt-boot latency"): every pad-1
// button press followed from the host's key event to the display, in steady_clock seconds.
//
//   event   the key's OS time (macOS: NSEvent timestamp; else SDL's) or a --latency-probe's
//           fire time
//   poll    rt-boot read the keyboard and saw the new state
//   pad     the state is in the guest's pad buffer (rt_pad's DMA buffer, libpad reads it)
//   read    the game's first scePadRead (port 0) after that (with an override slot at 0x40d4c0;
//           else the VBLANK the buffer was written in)
//   frame   the VBLANK whose picture first shows the response: detected (a --latency-ref run's
//           frame hashes differ from this run's) or read VBLANK + --latency-game-vb
//   then that VBLANK's way on the GS thread (rt::gs::FrameTiming): vsync() submitted, GSvsync
//   done (command buffer committed), nextDrawable's wait, GPU done, presented on the display.
//
// Pure bookkeeping on times the caller passes, so the tests drive it with a synthetic clock.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

namespace rt::boot {

// One VBLANK's presentation (a copy of rt::gs::FrameTiming's fields; 0 = did not happen).
struct LatFrame {
	double submit = 0, gs_end = 0, drawable_begin = 0, drawable_end = 0, gpu_done = 0, presented = 0;
};

struct LatPress {
	uint16_t mask = 0;  // the buttons newly pressed
	bool probe = false;
	double t_event = 0, t_poll = 0, t_pad = 0, t_read = 0;
	uint64_t vb_poll = 0, vb_pad = 0, vb_read = 0, vb_frame = 0;
	bool padded = false, read = false, framed = false, detected = false, has_frame = false;
	LatFrame frame;
};

class LatencyTracker {
public:
	// Game VBLANKs from the read to the response when nothing detects it (--latency-game-vb).
	int game_vb = 4;
	// The game's pad reads are reported (a scePadRead override); otherwise read = pad.
	bool read_hook = false;
	// Frame records come (a GPU GS with frame timing); otherwise a press ends at its VBLANK.
	bool frames = false;
	// Response detection by frame hashes (--latency-ref): frame_changed() decides vb_frame.
	bool detect = false;

	// rt-boot read the keyboard (or the probe) at `now`: `before` -> `after` (pad-1 buttons).
	void on_poll(double now, uint64_t vb, uint16_t before, uint16_t after, double t_event, bool probe) {
		const uint16_t down = uint16_t(after & ~before);
		if (!down) return;
		LatPress p;
		p.mask = down;
		p.probe = probe;
		p.t_event = t_event > 0 && t_event <= now ? t_event : now;
		p.t_poll = now;
		p.vb_poll = vb;
		open_.push_back(p);
	}
	// The pad buffer now holds `buttons` (written at `now`, VBLANK vb).
	void on_pad(double now, uint64_t vb, uint16_t buttons) {
		for (LatPress& p : open_)
			if (!p.padded && (buttons & p.mask)) {
				p.padded = true;
				p.t_pad = now;
				p.vb_pad = vb;
				if (!read_hook) {
					p.read = true;
					p.vb_read = vb;
				}
				settle(p);
			}
	}
	// The game read the pad buffer (port 0).
	void on_read(double now, uint64_t vb) {
		for (LatPress& p : open_)
			if (p.padded && !p.read) {
				p.read = true;
				p.t_read = now;
				p.vb_read = vb;
				settle(p);
			}
	}
	// --latency-ref: VBLANK vb's picture differs from the reference run's (or not).
	void frame_changed(uint64_t vb, bool differs) {
		if (!differs) return;
		for (LatPress& p : open_)
			if (p.probe && p.read && !p.framed && vb > p.vb_read) {
				p.framed = p.detected = true;
				p.vb_frame = vb;
			}
	}
	// VBLANK vb's presentation record is final.
	void on_frame(uint64_t vb, const LatFrame& f) {
		for (LatPress& p : open_)
			if (p.framed && !p.has_frame && p.vb_frame == vb) {
				p.has_frame = true;
				p.frame = f;
			}
	}
	// The presses finished by VBLANK vb (the guest's count now), one line each; also kept for
	// summary(). A press whose response was never found within 120 VBLANKs ends without it.
	std::vector<std::string> take_lines(uint64_t vb) {
		std::vector<std::string> out;
		while (!open_.empty()) {
			LatPress& p = open_.front();
			const bool done = p.framed && (frames ? p.has_frame : vb > p.vb_frame);
			const bool lost = vb > p.vb_poll + 120 + uint64_t(std::max(game_vb, 0));
			if (!done && !lost) break;
			out.push_back(line(p));
			done_.push_back(p);
			open_.pop_front();
		}
		return out;
	}
	static double ms(double a, double b) { return a > 0 && b > 0 ? (b - a) * 1000.0 : -1.0; }
	std::string line(const LatPress& p) const {
		char b[640];
		const LatFrame& f = p.frame;
		const bool fr = p.has_frame && f.presented > 0;
		std::snprintf(b, sizeof b,
		              "latency press 0x%04x%s vb %llu: event->poll %.1f ms, poll->pad %.1f ms, pad->read %s ms (%+lld vb), "
		              "read vb %llu -> frame vb %llu (%+lld vb %s) %s ms, frame: gs %s ms, drawable wait %s ms, gpu %s ms, "
		              "display %s ms; total %s ms",
		              p.mask, p.probe ? " probe" : "", (unsigned long long)p.vb_poll, ms(p.t_event, p.t_poll),
		              ms(p.t_poll, p.t_pad), num(read_hook ? ms(p.t_pad, p.t_read) : -1).c_str(),
		              (long long)(p.vb_read - p.vb_pad), (unsigned long long)p.vb_read, (unsigned long long)p.vb_frame,
		              (long long)(p.vb_frame - p.vb_read), p.detected ? "detected" : "assumed",
		              num(ms(read_hook ? p.t_read : p.t_pad, p.has_frame ? f.submit : 0)).c_str(), num(fr ? ms(f.submit, f.gs_end) : -1).c_str(),
		              num(fr ? ms(f.drawable_begin, f.drawable_end) : -1).c_str(), num(fr ? ms(f.gs_end, f.gpu_done) : -1).c_str(),
		              num(fr ? ms(f.gpu_done, f.presented) : -1).c_str(), num(fr ? ms(p.t_event, f.presented) : -1).c_str());
		return b;
	}
	// Medians over the finished presses (with a shown frame for the frame's stages).
	std::string summary() const {
		std::vector<double> ep, pp, pr, gv, rf, gs, dw, gp, dp, tot;
		for (const LatPress& p : done_) {
			ep.push_back(ms(p.t_event, p.t_poll));
			pp.push_back(ms(p.t_poll, p.t_pad));
			if (read_hook && p.read) pr.push_back(ms(p.t_pad, p.t_read));
			if (p.framed) gv.push_back(double(p.vb_frame - p.vb_read));
			const LatFrame& f = p.frame;
			if (!p.has_frame || f.presented <= 0) continue;
			rf.push_back(ms(read_hook ? p.t_read : p.t_pad, f.submit));
			gs.push_back(ms(f.submit, f.gs_end));
			if (f.drawable_begin > 0) dw.push_back(ms(f.drawable_begin, f.drawable_end));
			if (f.gpu_done > 0) gp.push_back(ms(f.gs_end, f.gpu_done)), dp.push_back(ms(f.gpu_done, f.presented));
			tot.push_back(ms(p.t_event, f.presented));
		}
		char b[640];
		std::snprintf(b, sizeof b,
		              "latency summary presses %zu shown %zu (medians, ms): event->poll %s poll->pad %s pad->read %s "
		              "game_vb %s read->frame %s gs %s drawable_wait %s gpu %s display %s total %s (p90 %s)\n",
		              done_.size(), tot.size(), num(med(ep)).c_str(), num(med(pp)).c_str(), num(med(pr)).c_str(),
		              num(med(gv)).c_str(), num(med(rf)).c_str(), num(med(gs)).c_str(), num(med(dw)).c_str(),
		              num(med(gp)).c_str(), num(med(dp)).c_str(), num(med(tot)).c_str(), num(pct(tot, 0.9)).c_str());
		return b;
	}
	const std::deque<LatPress>& done() const { return done_; }
	bool pending() const { return !open_.empty(); }

private:
	void settle(LatPress& p) const {
		if (p.read && (!detect || !p.probe) && !p.framed) {
			p.framed = true;
			p.vb_frame = p.vb_read + uint64_t(std::max(game_vb, 0));
		}
	}
	static std::string num(double v) {
		if (v < -0.5) return "n/a";
		char b[32];
		std::snprintf(b, sizeof b, "%.1f", v);
		return b;
	}
	static double pct(std::vector<double> v, double q) {
		v.erase(std::remove_if(v.begin(), v.end(), [](double x) { return x < -0.5; }), v.end());
		if (v.empty()) return -1;
		std::sort(v.begin(), v.end());
		return v[std::min(v.size() - 1, size_t(q * double(v.size())))];
	}
	static double med(const std::vector<double>& v) { return pct(v, 0.5); }
	std::deque<LatPress> open_;
	std::deque<LatPress> done_;
};

// A 64-bit hash of a frame's bytes (--frame-hashes, --latency-ref).
inline uint64_t frame_hash(const uint8_t* p, size_t n) {
	uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
	size_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t v;
		__builtin_memcpy(&v, p + i, 8);
		h = (h ^ v) * 0xff51afd7ed558ccdull;
		h ^= h >> 32;
	}
	for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
	return h;
}

}  // namespace rt::boot
