// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_time: the EE timing model of the native runtime.
//
// One deterministic clock in EE cycles (294.912 MHz), charged by the guest thread from the
// budget that generated code consumes (1/8-cycle units). On that
// clock the model derives, with exact rational arithmetic and no drift:
//   - the video timing of NTSC and PAL, interlaced and progressive: VBLANK start, the GS
//     vsync (CSR.FIELD and VSINT), VBLANK end, HBLANK start and end;
//   - the four EE timers T0-T3 (COUNT, MODE, COMP, HOLD): clock sources, gates, compare and
//     overflow flags and their INTC interrupts;
//   - one event queue, ordered by cycle, that the scheduler polls at checkpoints (events are
//     delivered only there), plus user events (DMA completion,
//     alarms, IOP) scheduled by other runtime parts.
// Nothing here knows about the host's wall clock: pacing against the host deadline is the
// shell's job.
//
// Thread rule RT3: one guest thread owns a TimeModel; nothing here locks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rt::host {
struct SnapAccess;
}

namespace rt::time {

// EE core clock in Hz [V pcsx2/Common.h:12, PS2CLK_DEFAULT = 294912000].
inline constexpr uint64_t kEeClockHz = 294912000ull;
// The timers count BUSCLK, half the EE clock, so one BUSCLK tick is 2 EE cycles
// [V Counters.cpp:943-947: "rate" 2, 32, 512 EE cycles for BUSCLK, /16, /256].
inline constexpr uint32_t kBusClkDivider = 2;

// INTC interrupt lines (EE User's Manual, INTC; [V pcsx2/Dmac.h:206-220]).
enum IntcLine : uint8_t {
	kIntcGs = 0,
	kIntcSbus = 1,
	kIntcVblankStart = 2,
	kIntcVblankEnd = 3,
	kIntcTimer0 = 9,  // T1 = 10, T2 = 11, T3 = 12
	kIntcNone = 0xff, // the event raises no INTC line by itself (the GS register file decides)
};

enum class VideoStandard : uint8_t { Ntsc, Pal };

struct VideoMode {
	VideoStandard standard = VideoStandard::Ntsc;
	// Interlaced: CSR.FIELD alternates at every GS vsync. Progressive (double-strike 240p/288p):
	// FIELD stays 1, and the field is slightly longer (more scanlines, lower rate).
	bool interlaced = true;
	friend bool operator==(const VideoMode&, const VideoMode&) = default;
};

// The video timing of one mode, in exact units of 1/units_per_cycle EE cycles.
struct VideoTiming {
	uint32_t field_rate_x100;   // 5994, 5983, 5000 or 4976 (fields per 100 s)
	uint32_t scanlines_per_frame; // 525, 526, 625 or 628
	uint64_t units_per_cycle;   // U: one EE cycle = U units
	uint64_t field;             // render + blank
	uint64_t render;            // VBLANK end -> VBLANK start
	uint64_t blank;             // VBLANK start -> VBLANK end
	uint64_t gs_vsync;          // VBLANK start -> GS vsync (CSR FIELD swap, VSINT)
	uint64_t scanline;          // HBLANK period
	uint64_t hrender;           // HBLANK end -> HBLANK start
	// Helpers in whole EE cycles (rounded down), for tests and reports.
	double field_cycles() const { return double(field) / double(units_per_cycle); }
	double scanline_cycles() const { return double(scanline) / double(units_per_cycle); }
};

VideoTiming compute_timing(const VideoMode& mode);

enum class EventKind : uint8_t {
	VblankStart,   // INTC 2; timer gates (GATS=1) rising edge
	GsVsync,       // CSR FIELD updated and VSINT raised by the GS register file; field in `index`
	VblankEnd,     // INTC 3; timer gates falling edge; frame counter +1
	HblankStart,   // CSR HSINT (GS register file); emitted only when enabled
	HblankEnd,     // emitted only when enabled
	TimerCompare,  // timer `index` reached COMP with CMPE set and EQUF clear: INTC 9 + index
	TimerOverflow, // timer `index` passed 0xFFFF with OVFE set and OVFF clear: INTC 9 + index
	User,          // scheduled by schedule(); `index` and `payload` are the caller's
};

const char* event_name(EventKind k);

struct Event {
	uint64_t cycle = 0;   // the EE cycle at which the event happened (<= the poll time)
	EventKind kind = EventKind::User;
	uint8_t index = 0;    // timer number, field (0 even, 1 odd), or the caller's tag
	uint8_t intc = kIntcNone;
	uint64_t payload = 0; // User events: the caller's value
	uint64_t seq = 0;     // insertion order, breaks ties at the same cycle
};

// The EE timers. Register addresses: T0 0x10000000, T1 0x10000800, T2 0x10001000,
// T3 0x10001800; COUNT +0x00, MODE +0x10, COMP +0x20, HOLD +0x30 (T0 and T1 only)
// (EE User's Manual, Timer; [V pcsx2/Counters.cpp:1047-1110, rcntRead32/rcntWrite32]).
inline constexpr uint32_t kTimerBase = 0x10000000u;
inline constexpr uint32_t kTimerStride = 0x800u;

// Tn_MODE bits [V pcsx2/Counters.h:8-51].
namespace mode_bits {
inline constexpr uint32_t kClks = 0x003;  // 0 BUSCLK, 1 BUSCLK/16, 2 BUSCLK/256, 3 HBLANK
inline constexpr uint32_t kGate = 0x004;  // gate enable
inline constexpr uint32_t kGats = 0x008;  // gate source: 0 HBLANK, 1 VBLANK
inline constexpr uint32_t kGatm = 0x030;  // 0 count while low, 1 reset at rise, 2 at fall, 3 both
inline constexpr uint32_t kZret = 0x040;  // zero return at COMP
inline constexpr uint32_t kCue = 0x080;   // count enable
inline constexpr uint32_t kCmpe = 0x100;  // compare interrupt enable
inline constexpr uint32_t kOvfe = 0x200;  // overflow interrupt enable
inline constexpr uint32_t kEquf = 0x400;  // compare flag, write 1 to clear
inline constexpr uint32_t kOvff = 0x800;  // overflow flag, write 1 to clear
}  // namespace mode_bits

class TimeModel {
	// The snapshot file (rt_snap.hpp) reads and writes the state.
	friend struct rt::host::SnapAccess;

public:
	explicit TimeModel(VideoMode mode = {});

	// --- the clock ------------------------------------------------------------------------
	uint64_t now() const { return now_; }
	// The clock in budget units (1/8 cycle): now() and the remainder charge_units keeps.
	uint64_t now_units() const { return now_ * 8 + eighths_; }
	// Charge budget units (1/8 cycle); the cycle clock advances by whole
	// cycles and keeps the remainder. Processes everything due (advance_to).
	void charge_units(uint64_t eighths);
	// Move the clock to `cycle` (never backwards) and queue every event due by then.
	void advance_to(uint64_t cycle);
	// The cycle of the next internal or user event (UINT64_MAX if none); the host caps the
	// guest's budget so that the first checkpoint at or after it calls the host.
	uint64_t next_deadline() const;
	// next_deadline() - now() in budget units (0 if due; INT64_MAX if none).
	int64_t budget_to_deadline() const;

	// --- the event queue ------------------------------------------------------------------
	// Pop the earliest queued event with cycle <= now(); false when none is due.
	bool poll(Event& out);
	size_t queued() const { return heap_.size(); }
	// A user event at an absolute cycle (cycle < now() is due at once).
	void schedule(uint64_t cycle, uint8_t tag, uint64_t payload);
	void set_hblank_events(bool on) { hblank_events_ = on; }

	// --- video ----------------------------------------------------------------------------
	// SetGsCrt: a new mode restarts the frame at now() (render start); a change of mode sets
	// FIELD to 1 [V Counters.cpp:398-401].
	void set_video_mode(VideoMode mode);
	const VideoMode& video_mode() const { return mode_; }
	const VideoTiming& timing() const { return timing_; }
	// CSR.FIELD as the GS register file holds it: 0 even, 1 odd. Toggles at each GS vsync in
	// interlaced mode; set to 1 in progressive mode [V Counters.cpp:564-581, GS.h:131-139].
	// A field-reporting sync call (libgraph's sceGsSyncV) returns this value after the wait.
	uint8_t field() const { return field_; }
	void set_field(uint8_t f) { field_ = f & 1; }
	bool in_vblank() const { return v_blank_; }
	bool in_hblank() const { return h_blank_; }
	uint64_t vblank_count() const { return vblank_starts_; }  // VBLANK starts so far
	uint64_t frame_count() const { return vblank_ends_; }     // VBLANK ends so far

	// --- timers ---------------------------------------------------------------------------
	uint32_t read32(uint32_t addr);               // syncs the timer to now() first
	void write32(uint32_t addr, uint32_t value);  // syncs, writes, re-plans
	uint32_t count(int i);
	uint32_t mode(int i) const { return t_[i].mode; }
	uint32_t comp(int i) const { return t_[i].comp; }
	uint32_t hold(int i) const { return t_[i].hold; }
	void write_count(int i, uint32_t v);
	void write_mode(int i, uint32_t v);
	void write_comp(int i, uint32_t v);
	void write_hold(int i, uint32_t v);
	// SBUS interrupt latch: T0 and T1 copy COUNT into HOLD (EE User's Manual, Timer) [T].
	void latch_hold();

private:
	struct Timer {
		uint32_t count = 0;     // 0..0xFFFF
		uint32_t mode = 0;
		uint32_t comp = 0;
		uint32_t hold = 0;
		bool future = false;    // COMP behind COUNT: wait for an overflow first
		uint64_t synced = 0;    // the cycle up to which COUNT is accounted
	};
	struct Edge {
		uint64_t off;  // units from the frame origin
		uint8_t kind;  // EdgeKind
		uint8_t field;
	};
	enum EdgeKind : uint8_t { kHStart, kHEnd, kVStart, kGsVsync, kVEnd };

	void build_frame();
	uint64_t edge_cycle(size_t i) const;
	void apply_edge(const Edge& e, uint64_t cyc);
	bool counting(const Timer& t) const;
	uint32_t rate(const Timer& t) const;
	void sync_timer(int i, uint64_t to);
	void sync_all(uint64_t to);
	void step_one(int i, uint64_t cyc);  // one counted tick at `cyc`
	void after_tick(int i, uint64_t cyc);
	uint64_t timer_next(int i) const;
	void gate_edge(bool vblank, bool rising, uint64_t cyc);
	void push(uint64_t cycle, EventKind k, uint8_t index, uint8_t intc, uint64_t payload);

	VideoMode mode_{};
	VideoTiming timing_{};
	bool mode_set_ = false;
	std::vector<Edge> frame_;   // the edges of one frame (two fields), sorted
	std::vector<uint32_t> next_v_; // per edge: the first non-HBLANK edge at or after it (cyclic)
	size_t next_edge_ = 0;
	uint64_t origin_cycle_ = 0; // frame origin = origin_cycle_ + origin_frac_ / U
	uint64_t origin_frac_ = 0;
	uint64_t now_ = 0;
	uint64_t eighths_ = 0;      // remainder below one cycle
	uint8_t field_ = 0;
	bool v_blank_ = false;
	bool h_blank_ = false;
	bool hblank_events_ = false;
	uint64_t vblank_starts_ = 0;
	uint64_t vblank_ends_ = 0;
	Timer t_[4];
	std::vector<Event> heap_;
	uint64_t seq_ = 0;
};

}  // namespace rt::time
