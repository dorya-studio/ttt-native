// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot's audio output with the background music played by the host (--bgm-host, runtime/host/README.md
// "Sound"; docs/dev/research/2026-11-28-bgm-host.md):
//
//   BgmHost   a copy of the IRX's BGM player that follows the guest's (rt_rspu2 Driver::bgm_view) at
//             confirmed VBLANKs only, reads the same TEKKEN.BIN sectors from the player's own disc image
//             (D100: nothing shipped) on a worker thread, and plays them on its own SPU2 limb at the audio
//             device's clock. A stalled or re-run simulation does not stop or move it: the music goes on
//             through a wait for the peer and never jumps on a rollback. It reads nothing back into the
//             guest and the guest reads nothing of it (the simulation, the snapshots and the hashes are
//             the same with it on and off). Type 1 (streamed from the disc: the fights) and type 2 (in
//             SPU2 RAM: menus, character select) are followed; types 3/4 (staff roll, movies) stay in the
//             guest's mix.
//   AudioMix  the device's side: the guest's samples (everything but the followed BGM) in a ring the
//             guest thread fills once a VBLANK, the device callback pulls, adding the host's BGM. A ring
//             that runs dry fades its last sample out instead of stepping to silence, and fades in again
//             when samples come back (no clicks at a stall's edges); padded silence fades the same way.
//
// Thread rule: BgmHost::follow and AudioMix::push/pad on the guest thread; render/pull on the device's
// (SDL's callback, or rt-boot's headless clock thread); the worker only reads the disc. Each class holds
// one mutex around its state.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "rt_rspu2/rspu2.h"
#include "rt_spu2/spu2.h"

namespace rt::boot {

// The guest player at one VBLANK, as the host follows it.
struct BgmState {
	uint64_t vb = 0;
	rt::rspu2::Driver::BgmView v;
	bool own = false;  // the host plays this epoch (decided at its first VBLANK: --bgm-host on at that time)
	// Type 2: the guest's voices 22/23 of core 0 (start address, pitch, volumes, envelope registers).
	struct Voice {
		uint32_t ssa = 0;
		uint16_t pitch = 0, r1 = 0, r2 = 0;
		int16_t vol_l = 0, vol_r = 0;
	} voice[2];
};

class BgmHost {
public:
	// Reads n user sectors (2048 bytes each) from lsn into out; false on an error.
	using ReadFn = std::function<bool(uint32_t lsn, uint32_t n, uint8_t *out)>;
	// threaded: a worker keeps the decoded stream ahead; else pump() is the caller's (tests, the
	// headless synchronous mix).
	BgmHost(ReadFn read, bool threaded);
	~BgmHost();
	BgmHost(const BgmHost &) = delete;
	BgmHost &operator=(const BgmHost &) = delete;

	// The next confirmed VBLANK's state (in order). guest_ram: the guest limb's SPU2 RAM (type 2's start
	// copies the track from it: the EE uploaded it from the disc).
	void follow(const BgmState &s, const uint8_t *guest_ram);
	// The device's next frames (48 kHz stereo); silence when nothing plays.
	void render(int16_t *out, size_t frames);
	// One refill step (a chunk of 0x40 sectors while less than kAhead frames are decoded): true when it
	// read one. The worker calls it; without one the caller does.
	bool pump();

	struct Stats {
		uint64_t starts = 0, stops = 0, ends = 0, switches = 0, sectors = 0, loops = 0, read_errors = 0;
		uint64_t underruns = 0;  // stream frames the host's own limb ran short of (its reader was late)
		uint64_t rendered = 0;   // device frames rendered while a track played
	};
	Stats stats() const;
	// The playing track's epoch (0 none) and its position in stream frames (44.1 kHz) or, type 2, in
	// device frames, since its start.
	uint64_t epoch() const;
	uint64_t position() const;
	bool playing() const;

	static constexpr size_t kAhead = 2u * 44100u;  // decoded stream frames kept ahead (about 2 s)
	static constexpr uint32_t kRampFrames = 240;   // a stop by command fades out over 5 ms

private:
	enum class Mode : uint8_t { Idle, Cued, Playing, Ending, Stopping };
	void start_locked(const BgmState &s, const uint8_t *guest_ram);
	void stop_locked();
	void apply_volume_locked(const BgmState &s);
	void worker();

	ReadFn read_;
	mutable std::mutex m_;
	rt::spu2::Spu2 play_;
	Mode mode_ = Mode::Idle;
	uint32_t type_ = 0;
	uint64_t epoch_ = 0, gen_ = 0;
	uint32_t lsn_ = 0, left_ = 0, loop_lsn_ = 0, loop_left_ = 0;
	bool loop_ = false;
	uint32_t ramp_left_ = 0;
	uint64_t frames0_ = 0, rendered0_ = 0;  // the limb's stream frames / device frames at the start
	bool reading_ = false;  // a pump() is reading (one at a time)
	Stats st_;
	std::vector<uint8_t> buf_;
	// worker
	bool threaded_ = false, quit_ = false;
	std::condition_variable cv_;
	std::thread th_;
};

class AudioMix {
public:
	explicit AudioMix(size_t cap_frames = 2u * 48000u);
	// The guest's next frames (its mix without the host's BGM, or the whole mix with --bgm-host off).
	void push(const int16_t *lr, size_t frames);
	// Silence to rebuild the device's lead after it ran dry: what is queued fades out first, the samples
	// after it fade in.
	void pad(size_t frames);
	size_t queued() const;
	void set_bgm(BgmHost *b) { bgm_ = b; }
	void set_bgm_muted(bool m);
	// The device's next frames: the ring (or the fade of its last sample) plus the host's BGM, clamped.
	void pull(int16_t *out, size_t frames);

	struct Stats {
		uint64_t pulled = 0, underruns = 0, underrun_frames = 0, pads = 0, pad_frames = 0, fades_in = 0, dropped = 0;
	};
	Stats stats() const;
	static constexpr uint32_t kFade = 96;  // 2 ms

private:
	mutable std::mutex m_;
	std::vector<int16_t> ring_;
	size_t cap_ = 0, head_ = 0, size_ = 0;
	uint64_t rpos_ = 0, wpos_ = 0;
	std::deque<uint64_t> fade_at_;  // ring positions where samples come back after padded silence
	bool gap_ = true;
	uint32_t fade_left_ = 0;
	float tail_[2] = {0, 0};
	bool bgm_muted_ = false;
	BgmHost *bgm_ = nullptr;
	std::vector<int16_t> bgm_buf_;
	Stats st_;
};

}  // namespace rt::boot
