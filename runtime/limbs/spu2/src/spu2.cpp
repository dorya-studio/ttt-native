// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_spu2: the SPU2 limb's voices, envelope, stream player and mixer (runtime/limbs/spu2/README.md).
//
// Written for this project from public hardware descriptions of the PlayStation sound processor,
// whose voice unit the PS2's SPU2 keeps (24 voices per core, the same ADPCM format, the same
// envelope generator and register layout):
//   - the ADPCM block format: 16 bytes, byte 0 = shift (bits 0-3) and filter (bits 4-6), byte 1 =
//     flags (bit 0 loop end, bit 1 repeat, bit 2 loop start), 28 four-bit samples low nibble first;
//     sample = (nibble << 12) >> shift, plus (old * pos + older * neg + 32) >> 6 with the filter
//     pairs (0, 0) (60, 0) (115, -52) (98, -55) (122, -60), clamped to 16 bits;
//   - the ADSR registers (ADSR1: attack mode/shift/step, decay shift, sustain level;
//     ADSR2: sustain mode/direction/shift/step, release mode/shift) and the envelope step: the
//     step value (+7..+4 increasing, -8..-5 decreasing) shifted left by 11 - shift, one step every
//     2^(shift - 11) ticks, exponential increase slowed above 0x6000, exponential decrease scaled
//     by the level, the level saturated to 0..0x7FFF;
//   - Sony's libspu2 SpuVoiceAttr layout (as the game's RSPU2DRV.IRX uses it).
// No emulator source was consulted.

#include "rt_spu2/spu2.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rt::spu2 {

namespace {

// ADPCM prediction filters: weights of the previous and the one-before-previous sample, in 1/64.
// The filter field is 3 bits with five defined filters; 5-7 (and bit 7 of the byte) predict nothing.
constexpr int32_t kFilterPos[5] = {0, 60, 115, 98, 122};
constexpr int32_t kFilterNeg[5] = {0, 0, -52, -55, -60};
constexpr int32_t kEnvMax = 0x7FFF;
constexpr size_t kStreamCap = 48000u * 2u * 60u; // one minute of stereo samples; older ones drop

int32_t clamp16(int32_t v) { return std::clamp<int32_t>(v, -0x8000, 0x7FFF); }

uint16_t rd16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t *p) { return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24)); }

// The rate of one envelope phase, read from the two ADSR registers.
struct Rate {
	bool exponential = false;
	bool decreasing = false;
	uint32_t shift = 0; // 0..31
	int32_t step = 0;   // +7..+4 or -8..-5
};

Rate phase_rate(uint16_t r1, uint16_t r2, uint8_t phase) {
	Rate r;
	switch (phase) {
	case Adsr::Attack:
		r.exponential = (r1 >> 15) & 1;
		r.shift = (r1 >> 10) & 0x1F;
		r.step = 7 - static_cast<int32_t>((r1 >> 8) & 3);
		break;
	case Adsr::Decay: // always exponential, decreasing by 8
		r.exponential = true;
		r.decreasing = true;
		r.shift = (r1 >> 4) & 0xF;
		r.step = -8;
		break;
	case Adsr::Sustain:
		r.exponential = (r2 >> 15) & 1;
		r.decreasing = (r2 >> 14) & 1;
		r.shift = (r2 >> 8) & 0x1F;
		r.step = r.decreasing ? -8 + static_cast<int32_t>((r2 >> 6) & 3) : 7 - static_cast<int32_t>((r2 >> 6) & 3);
		break;
	default: // Release: decreasing by 8
		r.exponential = (r2 >> 5) & 1;
		r.decreasing = true;
		r.shift = r2 & 0x1F;
		r.step = -8;
		break;
	}
	return r;
}

} // namespace

bool Adsr::step() {
	if (phase == Stopped) return false;
	const uint8_t was = phase;
	const Rate r = phase_rate(r1, r2, phase);
	// A step of `step << (11 - shift)` every tick for shifts up to 11; above, `step` once every
	// 2^(shift - 11) ticks, counted in a 15-bit accumulator.
	// The accumulator never counts by less than 1, so shifts 26-31 all step once in 32768 ticks.
	int32_t delta = r.step * (1 << (r.shift < 11 ? 11 - r.shift : 0));
	uint32_t add = r.shift > 11 ? (0x8000u >> std::min<uint32_t>(r.shift - 11, 15)) : 0x8000u;
	// Exponential increase: four times as many ticks per step above 0x6000.
	if (r.exponential && !r.decreasing && value > 0x6000) add >>= 2;
	add = std::max<uint32_t>(add, 1);
	if (r.exponential && r.decreasing) delta = (delta * value) >> 15;
	counter += add;
	if (counter >= 0x8000u) {
		counter = 0;
		value = std::clamp<int32_t>(value + delta, 0, kEnvMax);
	}
	switch (phase) {
	case Attack:
		if (value >= kEnvMax) phase = Decay;
		break;
	case Decay:
		if (value <= static_cast<int32_t>(((r1 & 0xF) + 1u) << 11)) phase = Sustain;
		break;
	case Release:
		if (value <= 0) {
			phase = Stopped;
			value = 0;
			return false;
		}
		break;
	default:
		break;
	}
	// Silent: a level of 0 in sustain or release (attack and decay are on their way elsewhere).
	return was == Attack || was == Decay || value > 0;
}

void decode_block(const uint8_t *blk, int16_t out[28], int32_t &prev1, int32_t &prev2) {
	const uint32_t shift = blk[0] & 0xF;
	const uint32_t filter = (blk[0] >> 4) & 0xF;
	const int32_t pos = filter < 5 ? kFilterPos[filter] : 0;
	const int32_t neg = filter < 5 ? kFilterNeg[filter] : 0;
	for (int i = 0; i < 28; ++i) {
		const uint32_t nibble = (blk[2 + i / 2] >> ((i & 1) * 4)) & 0xF;
		// The nibble in the top four bits of a 32-bit word, then shifted down arithmetically by
		// 16 + shift: (nibble << 12) >> shift as a 16-bit sample.
		const int32_t top = static_cast<int32_t>(nibble << 28);
		const int32_t s = (top >> (16 + shift)) + ((pos * prev1 + neg * prev2 + 32) >> 6);
		prev2 = prev1;
		prev1 = clamp16(s);
		out[i] = static_cast<int16_t>(prev1);
	}
}


VoiceAttr VoiceAttr::parse(const uint8_t *p) {
	// libspu2 SpuVoiceAttr [T], the offsets confirmed by the IRX's own blocks (FUN_000012f0
	// builds voice +0, mask +4, volume +8/+10, pitch +20, addr +28, a/s/r_mode +36/+40/+44,
	// ar dr sr rr sl +48..+56).
	VoiceAttr a;
	a.voice = rd32(p + 0);
	a.mask = rd32(p + 4);
	a.vol_l = static_cast<int16_t>(rd16(p + 8));
	a.vol_r = static_cast<int16_t>(rd16(p + 10));
	a.pitch = rd16(p + 20);
	a.addr = rd32(p + 28);
	a.loop_addr = rd32(p + 32);
	a.a_mode = static_cast<int32_t>(rd32(p + 36));
	a.s_mode = static_cast<int32_t>(rd32(p + 40));
	a.r_mode = static_cast<int32_t>(rd32(p + 44));
	a.ar = rd16(p + 48);
	a.dr = rd16(p + 50);
	a.sr = rd16(p + 52);
	a.rr = rd16(p + 54);
	a.sl = rd16(p + 56);
	a.adsr1 = rd16(p + 58);
	a.adsr2 = rd16(p + 60);
	return a;
}

Spu2::Spu2() : ram_(kRamBytes) {}

void Spu2::write_ram(uint32_t addr, std::span<const uint8_t> b) {
	if (addr >= kRamBytes) return;
	const size_t n = std::min<size_t>(b.size(), kRamBytes - addr);
	std::memcpy(ram_.write() + addr, b.data(), n);
}

void Spu2::set_voice_attr(uint32_t core, const VoiceAttr &a) {
	++stats_.voice_attrs;
	// libspu2's mode constants (SPU_VOICE_LINEARIncN 1 ... EXPDec 7) [T] to the register bits.
	auto exp_mode = [](int32_t m) { return m >= 5; };
	auto dec_mode = [](int32_t m) { return m == 3 || m == 4 || m == 7; };
	for (uint32_t v = 0; v < kVoices; ++v) {
		if (!(a.voice & (1u << v))) continue;
		Voice &vc = voices_[core & 1][v];
		const uint32_t m = a.mask;
		if (m & attr::VolL) vc.vol_l = a.vol_l;
		if (m & attr::VolR) vc.vol_r = a.vol_r;
		if (m & attr::Pitch) vc.pitch = a.pitch;
		if (m & attr::Wdsa) vc.ssa = a.addr & (kRamBytes - 1) & ~0xFu;
		if (m & attr::Lsax) {
			vc.lsa = a.loop_addr & (kRamBytes - 1) & ~0xFu;
			vc.lsa_set = true;
		}
		uint16_t r1 = vc.env.r1, r2 = vc.env.r2;
		if (m & attr::AMode) r1 = static_cast<uint16_t>((r1 & 0x7FFF) | (exp_mode(a.a_mode) ? 0x8000 : 0));
		if (m & attr::Ar) r1 = static_cast<uint16_t>((r1 & 0x80FF) | ((a.ar & 0x7F) << 8));
		if (m & attr::Dr) r1 = static_cast<uint16_t>((r1 & 0xFF0F) | ((a.dr & 0xF) << 4));
		if (m & attr::Sl) r1 = static_cast<uint16_t>((r1 & 0xFFF0) | (a.sl & 0xF));
		if (m & attr::SMode)
			r2 = static_cast<uint16_t>((r2 & 0x3FFF) | (exp_mode(a.s_mode) ? 0x8000 : 0) | (dec_mode(a.s_mode) ? 0x4000 : 0));
		if (m & attr::Sr) r2 = static_cast<uint16_t>((r2 & 0xE03F) | ((a.sr & 0x7F) << 6));
		if (m & attr::RMode) r2 = static_cast<uint16_t>((r2 & 0xFFDF) | (exp_mode(a.r_mode) ? 0x20 : 0));
		if (m & attr::Rr) r2 = static_cast<uint16_t>((r2 & 0xFFE0) | (a.rr & 0x1F));
		if (m & attr::Adsr1) r1 = a.adsr1;
		if (m & attr::Adsr2) r2 = a.adsr2;
		vc.env.r1 = r1;
		vc.env.r2 = r2;
	}
}

void Spu2::key_on(uint32_t core, uint32_t mask) {
	for (uint32_t v = 0; v < kVoices; ++v) {
		if (!(mask & (1u << v))) continue;
		Voice &vc = voices_[core & 1][v];
		if ((keyed_[core & 1] & (1u << v)) && vc.on() && vc.env.phase != Adsr::Release && vc.env.value > 0)
			++stats_.restarts;
		keyed_[core & 1] |= 1u << v;
		++stats_.key_ons_by_voice[core & 1][v];
		// Key on: the next address is the start address, the envelope attacks, the decoder resets.
		vc.nax = vc.ssa;
		if (!vc.lsa_set) vc.lsa = vc.ssa;
		vc.pos = 28;
		vc.prev1 = vc.prev2 = 0;
		vc.cur = vc.last = 0;
		vc.counter = 0;
		vc.env.phase = Adsr::Attack;
		vc.env.value = 0;
		vc.env.counter = 0;
		++stats_.key_ons;
	}
}

void Spu2::key_off(uint32_t core, uint32_t mask) {
	for (uint32_t v = 0; v < kVoices; ++v) {
		if (!(mask & (1u << v))) continue;
		Voice &vc = voices_[core & 1][v];
		if (vc.env.phase != Adsr::Stopped) { // key off: the envelope enters release
			vc.env.phase = Adsr::Release;
			vc.env.counter = 0;
		}
		vc.lsa_set = false;
		keyed_[core & 1] &= ~(1u << v);
		++stats_.key_offs;
	}
}

uint32_t Spu2::active_mask(uint32_t core) const {
	uint32_t m = 0;
	for (uint32_t v = 0; v < kVoices; ++v)
		if (voices_[core & 1][v].on()) m |= 1u << v;
	return m;
}

uint8_t Spu2::key_status(uint32_t core, uint32_t v) const {
	if (v >= kVoices) return 0;
	const bool keyed = (keyed_[core & 1] >> v) & 1;
	const Voice &vc = voices_[core & 1][v];
	// ENVX. A voice keyed on since the last render() is still at 0 in its attack; the SPU2 runs
	// beside the game and has raised it long before the game's next poll (TTT polls in the same
	// frame, right after its sounds started), so the attack counts as sounding.
	const bool env = vc.on() && (vc.env.value != 0 || vc.env.phase == Adsr::Attack);
	return keyed ? (env ? 1 : 3) : (env ? 2 : 0);
}

// The next decoded sample of a voice, following the block flags (loop start
// bit 2 sets the loop address unless software did, loop end bit 0 jumps to it, and without the
// repeat bit 1 the voice stops).
int32_t Spu2::voice_sample(Voice &v) {
	if (v.pos >= 28) {
		const uint8_t *blk = ram_.data() + (v.nax & (kRamBytes - 1) & ~0xFu);
		const uint8_t flags = blk[1];
		if ((flags & 4) && !v.lsa_set) v.lsa = v.nax & ~0xFu;
		if ((blk[0] >> 4) > 4) ++stats_.bad_blocks;
		decode_block(blk, v.buf.data(), v.prev1, v.prev2);
		v.pos = 0;
		if (flags & 1) {
			v.nax = v.lsa;
			if (!(flags & 2)) { // end without repeat: the voice goes silent at once
				v.env.phase = Adsr::Release;
				v.env.value = 0;
			}
		} else {
			v.nax = (v.nax + 16) & (kRamBytes - 1);
		}
	}
	return v.buf[v.pos++];
}

void Spu2::stream_set(uint16_t pitch, int16_t vol_l, int16_t vol_r, uint32_t interleave, bool mono) {
	s_mono_ = mono;
	s_pitch_ = pitch;
	s_vol_l_ = vol_l;
	s_vol_r_ = vol_r;
	if (interleave >= 16 && interleave % 16 == 0) s_inter_ = interleave;
}

void Spu2::stream_clear() {
	sfifo_.clear();
	spend_.clear();
	std::memset(s_prev_, 0, sizeof s_prev_);
	s_cur_[0] = s_cur_[1] = s_last_[0] = s_last_[1] = 0;
	s_counter_ = 0;
}

void Spu2::stream_push(std::span<const uint8_t> adpcm) {
	stats_.stream_bytes += adpcm.size();
	spend_.insert(spend_.end(), adpcm.begin(), adpcm.end());
	const size_t pair = 2u * s_inter_;
	size_t off = 0;
	int16_t l[28], r[28];
	while (spend_.size() - off >= pair) {
		const uint8_t *L = spend_.data() + off, *R = L + s_inter_;
		for (uint32_t b = 0; b < s_inter_; b += 16) {
			if ((L[b] >> 4) > 4 || (R[b] >> 4) > 4) ++stats_.bad_blocks;
			decode_block(L + b, l, s_prev_[0][0], s_prev_[0][1]);
			decode_block(R + b, r, s_prev_[1][0], s_prev_[1][1]);
			for (int i = 0; i < 28; ++i) {
				sfifo_.push_back(l[i]);
				sfifo_.push_back(r[i]);
			}
		}
		off += pair;
	}
	spend_.erase(spend_.begin(), spend_.begin() + static_cast<std::ptrdiff_t>(off));
	if (sfifo_.size() > kStreamCap) {
		const size_t drop = (sfifo_.size() - kStreamCap) & ~size_t(1);
		sfifo_.erase(sfifo_.begin(), sfifo_.begin() + static_cast<std::ptrdiff_t>(drop));
		stats_.stream_dropped += drop / 2;
	}
}

void Spu2::render(int16_t *out, size_t frames, const Split *split) {
	for (size_t f = 0; f < frames; ++f) {
		int32_t acc[2] = {0, 0};
		int32_t bus[2] = {0, 0}; // (the split's part, also in acc)
		for (uint32_t c = 0; c < kCores; ++c)
			for (uint32_t i = 0; i < kVoices; ++i) {
				Voice &v = voices_[c][i];
				if (!v.on()) continue;
				// Pitch: 0x1000 = one sample per 48 kHz tick, at most 0x3fff.
				v.counter += std::min<uint32_t>(v.pitch, 0x3FFF);
				while (v.counter >= 0x1000 && v.on()) {
					v.counter -= 0x1000;
					v.last = v.cur;
					v.cur = voice_sample(v);
				}
				const int32_t frac = static_cast<int32_t>(v.counter & 0xFFF);
				const int32_t s = v.last + (((v.cur - v.last) * frac) >> 12); // linear, not Gaussian
				v.env.step();
				const int32_t e = (s * v.env.value) >> 15;
				// A fixed register volume (15 bits) counts double: 0x3fff is unity gain.
				const int32_t l = (e * (static_cast<int32_t>(v.vol_l) * 2)) >> 15;
				const int32_t r = (e * (static_cast<int32_t>(v.vol_r) * 2)) >> 15;
				acc[0] += l;
				acc[1] += r;
				if (split && c == 0 && (split->voices0 >> i & 1u)) {
					bus[0] += l;
					bus[1] += r;
				}
			}
		// The stream: voices 22/23 of core 0 at the stream's pitch.
		if (!sfifo_.empty()) {
			s_counter_ += s_pitch_;
			while (s_counter_ >= 0x1000) {
				s_counter_ -= 0x1000;
				s_last_[0] = s_cur_[0];
				s_last_[1] = s_cur_[1];
				if (sfifo_.size() >= 2) {
					s_cur_[0] = sfifo_.front();
					sfifo_.pop_front();
					s_cur_[1] = sfifo_.front();
					sfifo_.pop_front();
					++stats_.stream_frames;
				} else {
					s_cur_[0] = s_cur_[1] = 0;
					++stats_.stream_underruns;
				}
			}
			const int32_t frac = static_cast<int32_t>(s_counter_ & 0xFFF);
			int32_t s[2];
			for (int ch = 0; ch < 2; ++ch) s[ch] = s_last_[ch] + (((s_cur_[ch] - s_last_[ch]) * frac) >> 12);
			int32_t t[2];
			if (s_mono_) {
				t[0] = t[1] = ((s[0] + s[1]) * s_vol_l_ * 2) >> 15;
			} else {
				t[0] = (s[0] * s_vol_l_ * 2) >> 15;
				t[1] = (s[1] * s_vol_r_ * 2) >> 15;
			}
			acc[0] += t[0];
			acc[1] += t[1];
			if (split && split->stream) {
				bus[0] += t[0];
				bus[1] += t[1];
			}
		}
		if (split) {
			for (int ch = 0; ch < 2; ++ch) {
				if (split->bus) split->bus[2 * f + ch] = static_cast<int16_t>(clamp16(bus[ch]));
				if (split->rest) split->rest[2 * f + ch] = static_cast<int16_t>(clamp16(acc[ch] - bus[ch]));
			}
		}
		for (int ch = 0; ch < 2; ++ch) {
			const int32_t o = clamp16(acc[ch]);
			if (o != acc[ch]) ++stats_.clipped;
			stats_.peak = std::max(stats_.peak, std::abs(o));
			sq_[ch] += double(o) * double(o);
			out[2 * f + ch] = static_cast<int16_t>(o);
		}
		++stats_.frames;
	}
}

double Spu2::rms(int ch) const {
	return stats_.frames ? std::sqrt(sq_[ch & 1] / double(stats_.frames)) : 0.0;
}

} // namespace rt::spu2
