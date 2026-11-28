// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_spu2: the SPU2 limb (runtime/limbs/spu2/README.md). A native model of the PS2 sound
// processor's voice path, written from public descriptions of the PlayStation SPU voice unit that
// the SPU2 keeps (the ADPCM block format and filters, the ADSR registers and envelope step; see
// src/spu2.cpp), plus a stereo
// ADPCM stream player that stands in for libspu2's SpuSt streaming (the IRX's voices 22/23 on
// core 0, as the game's RSPU2DRV.IRX uses them). Output: 48 kHz stereo, signed 16-bit, interleaved.
//
// Not modelled yet: reverb, noise, pitch modulation, the IRQ address, Gaussian interpolation
// (linear here), the volume slides (volumes are set directly), core-level DMA timing.
#ifndef RT_SPU2_SPU2_H
#define RT_SPU2_SPU2_H

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

namespace rt::host {
struct SnapAccess;
}

namespace rt::spu2 {

constexpr uint32_t kRamBytes = 2u * 1024u * 1024u;
constexpr uint32_t kVoices = 24u; // per core
constexpr uint32_t kCores = 2u;
constexpr uint32_t kRate = 48000u;
constexpr uint16_t kPitch441 = 0x0EB3u; // 44.1 kHz in SPU pitch units (0x1000 = 48 kHz)

// The envelope: ADSR1 in r1, ADSR2 in r2, the level in value (0..0x7FFF).
struct Adsr {
	enum Phase : uint8_t { Stopped = 0, Attack, Decay, Sustain, Release };
	uint16_t r1 = 0, r2 = 0;
	uint8_t phase = Stopped;
	int32_t value = 0;
	uint32_t counter = 0;
	bool step(); // one 48 kHz tick; false when the voice has gone silent
};

struct Voice {
	uint32_t ssa = 0, lsa = 0, nax = 0; // byte addresses in SPU2 RAM (16-byte blocks)
	bool lsa_set = false;               // loop address set by software (attribute LSAX)
	uint16_t pitch = 0;
	int16_t vol_l = 0, vol_r = 0;       // register values (15-bit, 0x3fff = full)
	Adsr env;
	// decode state
	std::array<int16_t, 28> buf{};
	uint32_t pos = 28;                  // sample index in buf; 28 = decode the block at nax
	int32_t prev1 = 0, prev2 = 0;
	int32_t cur = 0, last = 0;          // the two samples the interpolator blends
	uint32_t counter = 0;               // pitch accumulator, 12-bit fraction
	bool on() const { return env.phase != Adsr::Stopped; }
};

// libspu2's SpuVoiceAttr as the 0x7440 block carries it (64 bytes, as the IRX uses it).
struct VoiceAttr {
	uint32_t voice = 0, mask = 0;
	int16_t vol_l = 0, vol_r = 0;
	uint16_t pitch = 0;
	uint32_t addr = 0, loop_addr = 0;
	int32_t a_mode = 0, s_mode = 0, r_mode = 0;
	uint16_t ar = 0, dr = 0, sr = 0, rr = 0, sl = 0, adsr1 = 0, adsr2 = 0;
	static VoiceAttr parse(const uint8_t *p64);
};

// SpuVoiceAttr mask bits (libspu2 SPU_VOICE_*) [T].
namespace attr {
constexpr uint32_t VolL = 1u << 0, VolR = 1u << 1, Pitch = 1u << 4, Wdsa = 1u << 7, AMode = 1u << 8,
                   SMode = 1u << 9, RMode = 1u << 10, Ar = 1u << 11, Dr = 1u << 12, Sr = 1u << 13,
                   Rr = 1u << 14, Sl = 1u << 15, Lsax = 1u << 16, Adsr1 = 1u << 17, Adsr2 = 1u << 18;
}

// Decodes one 16-byte SPU2 ADPCM block.
void decode_block(const uint8_t *blk, int16_t out[28], int32_t &prev1, int32_t &prev2);

struct Stats {
	uint64_t frames = 0, key_ons = 0, key_offs = 0, voice_attrs = 0, stream_bytes = 0, stream_frames = 0,
	         stream_underruns = 0, stream_dropped = 0, bad_blocks = 0, clipped = 0;
	// key_ons that restarted a voice still sounding (keyed and its envelope above 0): a sound
	// cut off by the next one on the same voice.
	uint64_t restarts = 0;
	std::array<std::array<uint32_t, kVoices>, kCores> key_ons_by_voice{};
	int32_t peak = 0;
};

// A large block of bytes that machine snapshots copy often (rt-boot's rollback ring: every VBLANK of a
// round, re-run frames included) and that rarely changes (the sound RAMs: uploads before a match). Each
// content has a number of its own (taken from one counter for the process at every change: two blocks
// with the same number hold the same bytes), and an assignment copies the bytes only when the numbers
// differ. Every write goes through write() (it takes a new number); data() only reads.
class SnapBytes {
public:
	explicit SnapBytes(size_t n) : b_(n, 0), id_(next_id()) {}
	SnapBytes(const SnapBytes &) = default;
	SnapBytes &operator=(const SnapBytes &o) {
		if (this != &o && (id_ != o.id_ || b_.size() != o.b_.size())) {
			b_ = o.b_;
			id_ = o.id_;
		}
		return *this;
	}
	const uint8_t *data() const { return b_.data(); }
	size_t size() const { return b_.size(); }
	uint8_t operator[](size_t i) const { return b_[i]; }
	uint8_t *write() {
		id_ = next_id();
		return b_.data();
	}
	// The bytes as a vector (the snapshot file's reads and writes): a new number.
	std::vector<uint8_t> &vec() {
		id_ = next_id();
		return b_;
	}
	const std::vector<uint8_t> &vec() const { return b_; }
	uint64_t id() const { return id_; }

private:
	static uint64_t next_id() {
		static std::atomic<uint64_t> n{0};
		return n.fetch_add(1, std::memory_order_relaxed) + 1;
	}
	std::vector<uint8_t> b_;
	uint64_t id_;
};

// Diagnostics a machine snapshot does not carry back: a copy holds the values, an assignment keeps the
// target's own (a load leaves the counters and logs as they were: they count what ran, re-run frames
// too). Nothing the simulation reads.
template <class T> struct SnapDiag {
	T v{};
	SnapDiag() = default;
	SnapDiag(const SnapDiag &) = default;
	SnapDiag &operator=(const SnapDiag &) { return *this; }
};

class Spu2 {
	// O3g: the snapshot file (rt_snap.hpp) reads and writes the state.
	friend struct rt::host::SnapAccess;

public:
	Spu2();
	uint8_t *ram() { return ram_.write(); } // (a writable pointer: the RAM counts as changed)
	const uint8_t *ram() const { return ram_.data(); }
	void write_ram(uint32_t addr, std::span<const uint8_t> b);

	void set_voice_attr(uint32_t core, const VoiceAttr &a);
	void key_on(uint32_t core, uint32_t mask);
	void key_off(uint32_t core, uint32_t mask);
	uint32_t active_mask(uint32_t core) const;
	// libspu2's key status (SpuGetAllKeysStatus, the IRX's FUN_00005610 for 0x6418) from the
	// voice's key-on bit (set by key_on, cleared by key_off) and its envelope level (ENVX):
	// 0 off, 1 on, 2 off with the envelope still sounding (release), 3 on with the envelope at 0
	// (the sample ended). A voice just keyed on (attack, ENVX still 0 until the next render)
	// answers 1: the hardware would have started it by the time the game polls. The voices 22/23 of core 0 the stream stands in for are not voices here.
	uint8_t key_status(uint32_t core, uint32_t v) const;
	uint32_t keyed_mask(uint32_t core) const { return keyed_[core & 1]; }
	const Voice &voice(uint32_t core, uint32_t v) const { return voices_[core & 1][v % kVoices]; }

	// The stereo stream (SpuSt on voices 22/23 of core 0, the IRX's stream player): ADPCM, left
	// and right interleaved in `interleave`-byte chunks. Bytes are decoded as they arrive.
	void stream_push(std::span<const uint8_t> adpcm);
	void stream_clear();
	// mono: both voices go to both sides at vol_l (the IRX's default mode, FUN_000012f0).
	void stream_set(uint16_t pitch, int16_t vol_l, int16_t vol_r, uint32_t interleave = 0x400, bool mono = false);
	size_t stream_queued() const { return sfifo_.size() / 2; } // stereo frames at the stream rate
	bool stream_playing() const { return !sfifo_.empty(); }

	// The stream's current parameters (as stream_set left them): read-only, for a host-side copy.
	struct StreamParams {
		uint16_t pitch = kPitch441;
		int16_t vol_l = 0, vol_r = 0;
		uint32_t interleave = 0x400;
		bool mono = false;
	};
	StreamParams stream_params() const { return {s_pitch_, s_vol_l_, s_vol_r_, s_inter_, s_mono_}; }

	// An optional second view of the same output (rt-boot's host BGM player): the "bus" gets the stream
	// term (when `stream`) and the voices of core 0 in `voices0`, `rest` everything else, each clamped
	// to 16 bits; `out` stays the full mix, sample for sample as without a split. The state advances
	// exactly as without it (nothing the simulation reads differs). Either pointer may be null.
	struct Split {
		int16_t *rest = nullptr, *bus = nullptr;
		bool stream = false;
		uint32_t voices0 = 0;
	};
	// Renders `frames` stereo frames at 48 kHz into out (2 * frames int16).
	void render(int16_t *out, size_t frames, const Split *split = nullptr);
	const Stats &stats() const { return stats_; }
	// RMS of everything rendered so far, per channel, in int16 units.
	double rms(int ch) const;

private:
	int32_t voice_sample(Voice &v);
	SnapBytes ram_;
	std::array<std::array<Voice, kVoices>, kCores> voices_{};
	uint32_t keyed_[kCores] = {}; // libspu2's key-on bits per core (the IRX's 0xa1b4)
	// stream
	std::deque<int16_t> sfifo_; // interleaved L, R
	std::vector<uint8_t> spend_;
	uint32_t s_inter_ = 0x400, s_counter_ = 0;
	uint16_t s_pitch_ = kPitch441;
	int16_t s_vol_l_ = 0x3FFF, s_vol_r_ = 0x3FFF;
	bool s_mono_ = false;
	int32_t s_prev_[2][2] = {};
	int32_t s_cur_[2] = {}, s_last_[2] = {};
	double sq_[2] = {};
	Stats stats_;
};

} // namespace rt::spu2

#endif
