// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_time: the EE timing model (see include/rt_time/time.h).
#include "rt_time/time.h"

#include <algorithm>
#include <limits>

namespace rt::time {

namespace {

constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();

// hRender : scanline = 15796 : 18876 = 359 : 429, the ratio of a console measurement in EE
// cycles [V pcsx2/Counters.cpp:225-231]. 858 = 2 * 429 so that half
// scanlines (the 22.5, 3.5 and 0.5 below) and hRender are whole units.
constexpr uint64_t kHrenderNum = 359;
constexpr uint64_t kHrenderDen = 429;
constexpr uint64_t kUnitScale = 2 * kHrenderDen;

bool later(const Event& a, const Event& b) {
	if (a.cycle != b.cycle)
		return a.cycle > b.cycle;
	return a.seq > b.seq;
}

}  // namespace

const char* event_name(EventKind k) {
	switch (k) {
		case EventKind::VblankStart: return "vblank-start";
		case EventKind::GsVsync: return "gs-vsync";
		case EventKind::VblankEnd: return "vblank-end";
		case EventKind::HblankStart: return "hblank-start";
		case EventKind::HblankEnd: return "hblank-end";
		case EventKind::TimerCompare: return "timer-compare";
		case EventKind::TimerOverflow: return "timer-overflow";
		case EventKind::User: return "user";
	}
	return "?";
}

VideoTiming compute_timing(const VideoMode& m) {
	// Vertical rates: NTSC 59.94 Hz interlaced, 59.83 (59.94f - 0.11f) non-interlaced; PAL 50.00 and 49.76
	// [V pcsx2/Counters.cpp:286-322, GetVerticalFrequency]. Scanlines per
	// frame: 525/526 and 625/628 [V Counters.h:85-98]. The vsync crystal is independent of the
	// GS output [V Counters.cpp:338-342].
	VideoTiming t{};
	const bool ntsc = m.standard == VideoStandard::Ntsc;
	t.field_rate_x100 = ntsc ? (m.interlaced ? 5994u : 5983u) : (m.interlaced ? 5000u : 4976u);
	t.scanlines_per_frame = ntsc ? (m.interlaced ? 525u : 526u) : (m.interlaced ? 625u : 628u);
	// One unit = 1 / (rate_x100 * scanlines * 858) EE cycles: then the field, the scanline,
	// half scanlines and hRender are all whole numbers of units (exact, no drift).
	t.units_per_cycle = uint64_t(t.field_rate_x100) * t.scanlines_per_frame * kUnitScale;
	// field = clock * 100 / rate_x100 cycles = clock * 100 * scanlines * 858 units.
	t.field = kEeClockHz * 100ull * t.scanlines_per_frame * kUnitScale;
	// scanline = frame / scanlines = 2 * field / scanlines.
	t.scanline = 2ull * kEeClockHz * 100ull * kUnitScale;
	const uint64_t half = t.scanline / 2;
	t.hrender = t.scanline / kHrenderDen * kHrenderNum;
	// VBLANK lasts 22.5 (NTSC) or 24.5 (PAL) scanlines, plus 0.5 / 1.5 when progressive; the
	// GS vsync (CSR swap, VSINT) comes 3.5 / 3 scanlines after VBLANK start, plus the same
	// extra [V Counters.cpp:218-223].
	const uint64_t extra_halves = m.interlaced ? 0 : (ntsc ? 1 : 3);
	t.blank = half * ((ntsc ? 45 : 49) + extra_halves);
	t.gs_vsync = half * ((ntsc ? 7 : 6) + extra_halves);
	t.render = t.field - t.blank;
	return t;
}

TimeModel::TimeModel(VideoMode mode) {
	set_video_mode(mode);
}

void TimeModel::build_frame() {
	frame_.clear();
	const VideoTiming& t = timing_;
	for (uint32_t k = 0; k < t.scanlines_per_frame; ++k) {
		frame_.push_back({k * t.scanline + t.hrender, kHStart, 0});
		frame_.push_back({(k + 1ull) * t.scanline, kHEnd, 0});
	}
	for (uint8_t f = 0; f < 2; ++f) {
		const uint64_t base = f * t.field;
		frame_.push_back({base + t.render, kVStart, f});
		frame_.push_back({base + t.render + t.gs_vsync, kGsVsync, f});
		frame_.push_back({base + t.field, kVEnd, f});
	}
	std::stable_sort(frame_.begin(), frame_.end(), [](const Edge& a, const Edge& b) {
		return a.off != b.off ? a.off < b.off : a.kind < b.kind;
	});
	// next_deadline() skips HBLANK edges when none can matter; a frame holds about 1000 of them
	// per VBLANK edge, and walking them took a third of a movie's wall time.
	const size_t n = frame_.size();
	next_v_.assign(n, 0);
	size_t first_v = 0;
	while (first_v < n && (frame_[first_v].kind == kHStart || frame_[first_v].kind == kHEnd))
		++first_v;
	uint32_t nv = uint32_t(first_v);
	for (size_t j = n; j-- > 0;) {
		if (frame_[j].kind != kHStart && frame_[j].kind != kHEnd)
			nv = uint32_t(j);
		next_v_[j] = nv;
	}
}

void TimeModel::set_video_mode(VideoMode m) {
	advance_to(now_);
	if (mode_set_ && !(m == mode_))
		field_ = 1;  // [V Counters.cpp:398-401: a change of video mode sets CSR.FIELD]
	mode_ = m;
	mode_set_ = true;
	timing_ = compute_timing(m);
	build_frame();
	// The new mode starts a frame at now(): render, scanline start.
	origin_cycle_ = now_;
	origin_frac_ = 0;
	next_edge_ = 0;
	v_blank_ = false;
	h_blank_ = false;
}

uint64_t TimeModel::edge_cycle(size_t i) const {
	return origin_cycle_ + (origin_frac_ + frame_[i].off) / timing_.units_per_cycle;
}

void TimeModel::push(uint64_t cycle, EventKind k, uint8_t index, uint8_t intc, uint64_t payload) {
	heap_.push_back(Event{cycle, k, index, intc, payload, seq_++});
	std::push_heap(heap_.begin(), heap_.end(), later);
}

void TimeModel::advance_to(uint64_t cycle) {
	if (cycle < now_)
		cycle = now_;
	while (!frame_.empty()) {
		const uint64_t c = edge_cycle(next_edge_);
		if (c > cycle)
			break;
		sync_all(c);
		apply_edge(frame_[next_edge_], c);
		if (++next_edge_ == frame_.size()) {
			// Next frame: move the origin by one frame, keeping the fraction exact.
			origin_frac_ += 2 * timing_.field;
			origin_cycle_ += origin_frac_ / timing_.units_per_cycle;
			origin_frac_ %= timing_.units_per_cycle;
			next_edge_ = 0;
		}
	}
	sync_all(cycle);
	now_ = cycle;
}

void TimeModel::charge_units(uint64_t eighths) {
	eighths_ += eighths;
	const uint64_t whole = eighths_ / 8;
	eighths_ %= 8;
	advance_to(now_ + whole);
}

void TimeModel::apply_edge(const Edge& e, uint64_t cyc) {
	switch (e.kind) {
		case kHStart:
			h_blank_ = true;
			// HBLANK-clocked timers count one at HBLANK start [V Counters.cpp:837-851].
			for (int i = 0; i < 4; ++i) {
				Timer& t = t_[i];
				if ((t.mode & mode_bits::kClks) == 3 && counting(t)) {
					t.count += 1;
					after_tick(i, cyc);
				}
			}
			gate_edge(false, true, cyc);
			if (hblank_events_)
				push(cyc, EventKind::HblankStart, 0, kIntcNone, 0);
			break;
		case kHEnd:
			h_blank_ = false;
			gate_edge(false, false, cyc);
			if (hblank_events_)
				push(cyc, EventKind::HblankEnd, 0, kIntcNone, 0);
			break;
		case kVStart:
			v_blank_ = true;
			++vblank_starts_;
			gate_edge(true, true, cyc);
			push(cyc, EventKind::VblankStart, e.field, kIntcVblankStart, 0);
			break;
		case kGsVsync:
			// [V Counters.cpp:564-581]: progressive sets FIELD, interlaced toggles it.
			field_ = mode_.interlaced ? uint8_t(field_ ^ 1) : uint8_t(1);
			push(cyc, EventKind::GsVsync, field_, kIntcNone, 0);
			break;
		case kVEnd:
			v_blank_ = false;
			++vblank_ends_;
			gate_edge(true, false, cyc);
			push(cyc, EventKind::VblankEnd, e.field, kIntcVblankEnd, 0);
			break;
	}
}

// --- timers -------------------------------------------------------------------------------

bool TimeModel::counting(const Timer& t) const {
	// [V Counters.cpp:751-762, rcntCanCount]
	if (!(t.mode & mode_bits::kCue))
		return false;
	if (!(t.mode & mode_bits::kGate))
		return true;
	const bool vgate = t.mode & mode_bits::kGats;
	const uint32_t gatm = (t.mode & mode_bits::kGatm) >> 4;
	if (!vgate) {
		if ((t.mode & mode_bits::kClks) == 3)
			return false;  // HBLANK gate on an HBLANK clock turns the timer off (HW tested, :826)
		return gatm != 0 || !h_blank_;
	}
	return gatm != 0 || !v_blank_;
}

uint32_t TimeModel::rate(const Timer& t) const {
	// [V Counters.cpp:943-947]: BUSCLK, /16, /256 in EE cycles.
	switch (t.mode & mode_bits::kClks) {
		case 0: return kBusClkDivider;
		case 1: return kBusClkDivider * 16;
		case 2: return kBusClkDivider * 256;
		default: return 0;  // HBLANK: counted at the edge
	}
}

void TimeModel::after_tick(int i, uint64_t cyc) {
	Timer& t = t_[i];
	// Overflow first, then compare [V Counters.cpp:709-748, 811-817].
	if (t.count > 0xFFFF) {
		t.count -= 0x10000;
		t.future = false;
		if ((t.mode & mode_bits::kOvfe) && !(t.mode & mode_bits::kOvff)) {
			t.mode |= mode_bits::kOvff;
			push(cyc, EventKind::TimerOverflow, uint8_t(i), uint8_t(kIntcTimer0 + i), 0);
		}
	}
	if (!t.future && t.count >= t.comp) {
		if ((t.mode & mode_bits::kCmpe) && !(t.mode & mode_bits::kEquf)) {
			t.mode |= mode_bits::kEquf;
			push(cyc, EventKind::TimerCompare, uint8_t(i), uint8_t(kIntcTimer0 + i), 0);
		}
		if (t.mode & mode_bits::kZret)
			t.count -= t.comp;  // zero return (ARMSX2 resets whether or not CMPE is set)
		else
			t.future = true;    // no retrigger before the next overflow
	}
}

namespace {
// `cmp_idle`: a compare that holds already and would change nothing (ZRET with COMP = 0 subtracts
// 0, and no interrupt can be raised) is not an event; without this the search stepped one tick at
// a time (review probe R2).
uint64_t ticks_to_event(uint32_t count, uint32_t comp, bool future, bool cmp_idle) {
	const uint64_t d_ovf = 0x10000ull - count;
	uint64_t d_cmp = kNever;
	if (!future && !(cmp_idle && comp <= count))
		d_cmp = comp > count ? uint64_t(comp - count) : 1;
	return std::min(d_ovf, d_cmp);
}
bool compare_idle(uint32_t mode, uint32_t comp) {
	return comp == 0 && (mode & mode_bits::kZret) &&
	       !((mode & mode_bits::kCmpe) && !(mode & mode_bits::kEquf));
}
}  // namespace

void TimeModel::sync_timer(int i, uint64_t to) {
	Timer& t = t_[i];
	if (to <= t.synced)
		return;
	const uint32_t r = rate(t);
	if (r == 0 || !counting(t)) {
		t.synced = to;
		return;
	}
	// Ticks happen at multiples of the rate in absolute EE cycles (ARMSX2 aligns its start
	// cycle the same way, Counters.cpp:764-797, 950-951). A tick at exactly `to` counts.
	for (;;) {
		const uint64_t base = t.synced / r;
		const uint64_t edges = to / r - base;
		const uint64_t d = ticks_to_event(t.count, t.comp, t.future, compare_idle(t.mode, t.comp));
		if (edges < d) {
			t.count += uint32_t(edges);
			t.synced = to;
			return;
		}
		const uint64_t cyc = (base + d) * r;
		t.count += uint32_t(d);
		after_tick(i, cyc);
		t.synced = cyc;
	}
}

void TimeModel::sync_all(uint64_t to) {
	for (int i = 0; i < 4; ++i)
		sync_timer(i, to);
}

void TimeModel::gate_edge(bool vblank, bool rising, uint64_t cyc) {
	// [V Counters.cpp:837-934, rcntStartGate/rcntEndGate]
	(void)cyc;
	for (int i = 0; i < 4; ++i) {
		Timer& t = t_[i];
		if (!(t.mode & mode_bits::kGate))
			continue;
		if (bool(t.mode & mode_bits::kGats) != vblank)
			continue;
		const uint32_t gatm = (t.mode & mode_bits::kGatm) >> 4;
		const bool reset = rising ? (gatm == 1 || gatm == 3) : (gatm == 2 || gatm == 3);
		if (reset) {
			t.count = 0;
			t.future = false;
		}
	}
}

uint64_t TimeModel::timer_next(int i) const {
	const Timer& t = t_[i];
	const bool irq_possible = ((t.mode & mode_bits::kCmpe) && !(t.mode & mode_bits::kEquf)) ||
	                          ((t.mode & mode_bits::kOvfe) && !(t.mode & mode_bits::kOvff));
	const uint32_t r = rate(t);
	if (!irq_possible || r == 0 || !counting(t))
		return kNever;
	return (t.synced / r + ticks_to_event(t.count, t.comp, t.future, compare_idle(t.mode, t.comp))) * r;
}

uint64_t TimeModel::next_deadline() const {
	uint64_t best = heap_.empty() ? kNever : heap_.front().cycle;
	for (int i = 0; i < 4; ++i)
		best = std::min(best, timer_next(i));
	// The next video edge that can matter: VBLANK edges always; HBLANK edges when they are
	// reported or a timer with an interrupt enabled counts them.
	bool want_h = hblank_events_;
	for (const Timer& t : t_) {
		const bool irq = (t.mode & (mode_bits::kCmpe | mode_bits::kOvfe)) != 0;
		if (irq && (t.mode & mode_bits::kCue) && ((t.mode & mode_bits::kClks) == 3 ||
		                                          ((t.mode & mode_bits::kGate) && !(t.mode & mode_bits::kGats))))
			want_h = true;
	}
	const size_t n = frame_.size();
	// Without HBLANK interest, start at the first edge the loop below would accept.
	const size_t start = (!want_h && next_edge_ < n && next_v_[next_edge_] < n) ? next_v_[next_edge_] : next_edge_;
	for (size_t k = 0, j = start; k < n; ++k, j = (j + 1) % n) {
		const uint8_t kind = frame_[j].kind;
		if (want_h || (kind != kHStart && kind != kHEnd)) {
			uint64_t c;
			if (j >= next_edge_) {
				c = edge_cycle(j);
			} else {  // wrapped into the next frame
				const uint64_t frac = origin_frac_ + 2 * timing_.field;
				c = origin_cycle_ + (frac + frame_[j].off) / timing_.units_per_cycle;
			}
			best = std::min(best, c);
			break;
		}
	}
	return best;
}

int64_t TimeModel::budget_to_deadline() const {
	const uint64_t d = next_deadline();
	if (d == kNever)
		return std::numeric_limits<int64_t>::max();
	if (d <= now_)
		return 0;
	const uint64_t units = (d - now_) * 8 - eighths_;
	return units > uint64_t(std::numeric_limits<int64_t>::max()) ? std::numeric_limits<int64_t>::max()
	                                                             : int64_t(units);
}

bool TimeModel::poll(Event& out) {
	if (heap_.empty() || heap_.front().cycle > now_)
		return false;
	std::pop_heap(heap_.begin(), heap_.end(), later);
	out = heap_.back();
	heap_.pop_back();
	return true;
}

void TimeModel::schedule(uint64_t cycle, uint8_t tag, uint64_t payload) {
	push(cycle, EventKind::User, tag, kIntcNone, payload);
}

uint32_t TimeModel::count(int i) {
	sync_timer(i, now_);
	return t_[i].count & 0xFFFF;
}

void TimeModel::write_count(int i, uint32_t v) {
	// [V Counters.cpp:956-972, rcntWcount]
	sync_timer(i, now_);
	Timer& t = t_[i];
	t.count = v & 0xFFFF;
	t.future = t.count >= t.comp;
}

void TimeModel::write_mode(int i, uint32_t v) {
	// [V Counters.cpp:932-954, rcntWmode]: EQUF/OVFF clear when written with 1; bits 0-9 are
	// replaced.
	sync_timer(i, now_);
	Timer& t = t_[i];
	t.mode &= ~(v & (mode_bits::kEquf | mode_bits::kOvff));
	t.mode = (t.mode & (mode_bits::kEquf | mode_bits::kOvff)) | (v & 0x3FF);
	t.synced = now_;
}

void TimeModel::write_comp(int i, uint32_t v) {
	// [V Counters.cpp:974-990, rcntWtarget]: a COMP at or behind COUNT waits for an overflow.
	sync_timer(i, now_);
	Timer& t = t_[i];
	t.comp = v & 0xFFFF;
	t.future = t.comp <= t.count;
}

void TimeModel::write_hold(int i, uint32_t v) {
	t_[i].hold = v & 0xFFFF;
}

void TimeModel::latch_hold() {
	for (int i = 0; i < 2; ++i)
		t_[i].hold = count(i);
}

namespace {
// Register decode and 16-bit reads, HOLD on T0/T1 only [V Counters.cpp:1047-1110].
bool decode(uint32_t addr, int& idx, int& reg) {
	if (addr < kTimerBase || addr >= kTimerBase + 4 * kTimerStride)
		return false;
	idx = int((addr - kTimerBase) / kTimerStride);
	const uint32_t off = (addr - kTimerBase) % kTimerStride;
	if (off & 0xF || off > 0x30)
		return false;
	reg = int(off >> 4);
	return !(reg == 3 && idx >= 2);  // HOLD exists for T0 and T1 only
}
}  // namespace

uint32_t TimeModel::read32(uint32_t addr) {
	int i, r;
	if (!decode(addr, i, r))
		return 0;
	switch (r) {
		case 0: return count(i);
		case 1: return t_[i].mode;
		case 2: return t_[i].comp;
		default: return t_[i].hold;
	}
}

void TimeModel::write32(uint32_t addr, uint32_t value) {
	int i, r;
	if (!decode(addr, i, r))
		return;
	switch (r) {
		case 0: write_count(i, value); break;
		case 1: write_mode(i, value); break;
		case 2: write_comp(i, value); break;
		default: write_hold(i, value); break;
	}
}

}  // namespace rt::time
